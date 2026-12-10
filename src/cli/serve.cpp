// fastlog --agent --serve: talks wire.hpp frames over stdin/stdout (= the ssh
// connection). exits when that closes and cleans up its temp files

#include "serve.hpp"

#include "../analyzer.hpp"
#include "../inspect/line_reader.hpp"
#include "../io/temp_files.hpp"
#include "../io/wire.hpp"
#include "../platform/platform.hpp"
#include "../pool.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

namespace fastlog::cli {

namespace {

namespace fs = std::filesystem;
using namespace io::wire;

constexpr uint32_t kMaxRequest = 64u << 20;
constexpr size_t kMaxTexts = 100000;
constexpr uint32_t kMaxTextBytes = 1u << 20;
constexpr unsigned kMaxAround = 10000;
constexpr int kMaxRunning = 64; // at the same time

std::string file_name(const fs::path& p) {
    const auto u = p.filename().u8string();
    return std::string(u.begin(), u.end());
}

class Server {
public:
    explicit Server(unsigned threads) : pool_(threads), threads_(threads) {}

    int run() {
        std::string buf;
        std::vector<char> chunk(256 * 1024);
        for (;;) {
            while (buf.size() >= 9) {
                uint32_t len = 0, id = 0;
                for (int i = 0; i < 4; ++i) len |= static_cast<uint32_t>(static_cast<unsigned char>(buf[i])) << (8 * i);
                for (int i = 0; i < 4; ++i) id |= static_cast<uint32_t>(static_cast<unsigned char>(buf[4 + i])) << (8 * i);
                if (len < 5 || len > kMaxRequest) return finish(2); // not our protocol
                if (buf.size() < 4 + static_cast<size_t>(len)) break;
                const uint8_t type = static_cast<uint8_t>(buf[8]);
                std::string payload = buf.substr(9, len - 5);
                buf.erase(0, 4 + static_cast<size_t>(len));
                dispatch(id, type, std::move(payload));
            }
            const size_t n = platform::read_stdin(chunk.data(), chunk.size());
            if (n == 0) return finish(0);
            buf.append(chunk.data(), n);
        }
    }

private:
    void send(uint32_t id, uint8_t type, const std::string& payload) {
        if (payload.size() > kMaxFrame - 64) { // never seen this happen
            Writer w;
            w.str("the answer is too large");
            return send(id, kError, w.data());
        }
        const std::string f = frame(id, type, payload);
        std::lock_guard<std::mutex> lock(out_mu_);
        std::fwrite(f.data(), 1, f.size(), stdout);
        std::fflush(stdout);
    }
    void send_error(uint32_t id, const std::string& message) {
        Writer w;
        w.str(message);
        send(id, kError, w.data());
    }

    void dispatch(uint32_t id, uint8_t type, std::string payload) {
        if (type == kCancel) {
            Reader r(payload.data(), payload.size());
            const uint64_t which = r.var();
            std::lock_guard<std::mutex> lock(mu_);
            auto it = cancels_.find(static_cast<uint32_t>(which));
            if (it != cancels_.end()) *it->second = true;
            return;
        }
        auto cancel = std::make_shared<std::atomic<bool>>(false);
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (running_ >= kMaxRunning) { // the window never does that
                send_error(id, "too many requests at once");
                return;
            }
            cancels_[id] = cancel;
            ++running_;
        }
        // one thread per request so line texts still come back during a long analysis
        std::thread([this, id, type, payload = std::move(payload), cancel] {
            try {
                handle(id, type, payload, *cancel);
            } catch (const std::exception& e) {
                send_error(id, e.what());
            }
            std::lock_guard<std::mutex> lock(mu_);
            cancels_.erase(id);
            --running_;
            done_cv_.notify_all();
        }).detach();
    }

    void handle(uint32_t id, uint8_t type, const std::string& payload, const std::atomic<bool>& cancel) {
        Reader r(payload.data(), payload.size());
        Writer w;
        switch (type) {
            case kHello: {
                w.var(kVersion);
                w.var(threads_);
                const char* host = std::getenv("HOSTNAME");
                w.str(host ? host : "");
                break;
            }
            case kAnalyze:
                if (!analyze(id, r, w, cancel)) return;
                break;
            case kSizes: {
                const std::vector<std::string> paths = r.strs();
                if (!r.ok()) return send_error(id, "bad request");
                w.var(paths.size());
                for (const auto& p : paths) {
                    std::error_code ec;
                    const uint64_t s = fs::file_size(fs::u8path(p), ec);
                    w.var(ec ? UINT64_MAX : s);
                }
                break;
            }
            case kPart:
                if (!part(id, r, w)) return;
                break;
            case kTexts: {
                const std::string path = r.str();
                const uint8_t enc = r.u8();
                const uint64_t data_start = r.var();
                const uint32_t max = static_cast<uint32_t>(std::min<uint64_t>(r.var(), kMaxTextBytes));
                const size_t n = r.count(1);
                if (!r.ok() || n > kMaxTexts || enc > 4) return send_error(id, "bad request");
                inspect::LineReader lr;
                if (!lr.open(fs::u8path(path), static_cast<inspect::SourceEncoding>(enc), data_start)) {
                    return send_error(id, "can't open " + path + ": " + lr.describe_error());
                }
                std::vector<uint64_t> offsets(n);
                for (uint64_t& o : offsets) o = r.var();
                if (!r.ok()) return send_error(id, "bad request");
                // as many as fit, at least one. the window asks again for the rest
                Writer texts;
                size_t done = 0;
                for (; done < n && (done == 0 || texts.data().size() < kMaxAnswer); ++done) {
                    bool truncated = false;
                    texts.str(lr.text_at(offsets[done], max, &truncated));
                    texts.boolean(truncated);
                }
                w.var(done);
                w.data() += texts.data();
                break;
            }
            case kAround: {
                const std::string path = r.str();
                const uint8_t enc = r.u8();
                const uint64_t data_start = r.var();
                const uint64_t offset = r.var();
                const uint64_t before = r.var(), after = r.var();
                if (!r.ok() || enc > 4 || before > kMaxAround || after > kMaxAround) return send_error(id, "bad request");
                inspect::LineReader lr;
                if (!lr.open(fs::u8path(path), static_cast<inspect::SourceEncoding>(enc), data_start)) {
                    return send_error(id, "can't open " + path + ": " + lr.describe_error());
                }
                std::vector<uint64_t> prev, next;
                for (uint64_t o = offset, k = 0; k < before; ++k) {
                    o = lr.prev_line_start(o);
                    if (o == inspect::LineReader::kNone) break;
                    prev.push_back(o);
                }
                for (uint64_t o = offset, k = 0; k < after; ++k) {
                    o = lr.next_line_start(o);
                    if (o == inspect::LineReader::kNone) break;
                    next.push_back(o);
                }
                w.var(prev.size());
                for (uint64_t o : prev) w.var(o);
                w.var(next.size());
                for (uint64_t o : next) w.var(o);
                break;
            }
            default:
                return send_error(id, "unknown request");
        }
        send(id, kOk, w.data());
    }

    // folders recursive, like local folders in the window
    bool analyze(uint32_t id, Reader& r, Writer& w, const std::atomic<bool>& cancel) {
        const std::vector<std::string> paths = r.strs();
        const bool multi = r.boolean();
        inspect::Options opt;
        get(r, opt);
        const bool complete_lines = r.boolean();
        const uint64_t keep_groups = r.var();
        if (!r.ok()) {
            send_error(id, "bad request");
            return false;
        }
        std::vector<std::string> errors;
        std::vector<InputEntry> entries;
        bool directory = false;
        uint64_t total = 0;
        for (const std::string& p : paths) {
            const fs::path path = fs::u8path(p);
            std::error_code ec;
            const auto st = fs::status(path, ec);
            if (ec || !fs::exists(st)) {
                errors.push_back("Not found: " + p);
                continue;
            }
            if (fs::is_directory(st)) {
                directory = true;
                auto listed = Analyzer::list_directory(path, true, multi ? file_name(path) + "/" : "");
                for (const auto& e : listed) total += e.size;
                entries.insert(entries.end(), listed.begin(), listed.end());
            } else {
                const uint64_t size = fs::file_size(path, ec);
                total += ec ? 0 : size;
                entries.push_back({path, ec ? 0 : size, multi ? p : file_name(path)});
            }
        }
        const inspect::Query q(opt);
        if (!q.error().empty()) {
            send_error(id, q.error());
            return false;
        }
        std::atomic<uint64_t> progress{0};
        AnalyzeOptions o;
        o.query = &q;
        o.complete_lines = complete_lines;
        o.keep_groups = static_cast<size_t>(std::min<uint64_t>(keep_groups, 100000));
        o.cancel = &cancel;
        o.progress = &progress;
        std::vector<FileStats> files;
        {
            std::lock_guard<std::mutex> lock(pool_mu_); // one analysis at a time
            std::atomic<bool> done{false};
            std::thread reporter([&] {
                while (!done) {
                    for (int k = 0; k < 5 && !done; ++k) platform::sleep_ms(50);
                    if (done) break;
                    Writer pw;
                    pw.var(progress.load());
                    pw.var(total);
                    send(id, kProgress, pw.data());
                }
            });
            files = Analyzer::analyze_files(entries, pool_, o);
            done = true;
            reporter.join();
        }
        if (cancel) {
            send_error(id, "stopped");
            return false;
        }
        // one frame per file, a folder of big logs wouldn't fit in one
        for (const auto& f : files) {
            Writer fw;
            put(fw, f);
            send(id, kFile, fw.data());
        }
        w.strs(errors);
        w.boolean(directory || entries.size() > 1);
        w.var(files.size());
        return true;
    }

    bool part(uint32_t id, Reader& r, Writer& w) {
        const std::string path = r.str();
        const uint64_t from = r.var();
        inspect::EntryState entry;
        get(r, entry);
        const uint32_t head_len = static_cast<uint32_t>(r.var());
        const uint64_t hash = r.var();
        const uint64_t old_size = r.var();
        inspect::Options opt;
        get(r, opt);
        if (!r.ok() || head_len > (1u << 20)) {
            send_error(id, "bad request");
            return false;
        }
        const fs::path p = fs::u8path(path);
        if (head_len) {
            platform::InputFile f;
            std::string head(head_len, '\0');
            if (!f.open(platform::native_path(p)) || f.read_at(0, head.data(), head_len) != head_len ||
                head_hash(head.data(), head.size()) != hash) {
                w.boolean(true);
                return true;
            }
        }
        const inspect::Query q(opt);
        AnalyzeOptions o;
        o.query = &q;
        o.complete_lines = true;
        o.from = from;
        o.entry = &entry;
        FileStats piece;
        {
            std::lock_guard<std::mutex> lock(pool_mu_);
            piece = Analyzer::analyze_file(p, pool_, o);
        }
        if (!piece.ok() || piece.total_bytes < old_size) {
            w.boolean(true);
            return true;
        }
        w.boolean(false);
        put(w, piece);
        return true;
    }

    int finish(int code) {
        {
            std::unique_lock<std::mutex> lock(mu_);
            for (auto& [id, c] : cancels_) *c = true;
            // don't wait forever on chunks that are still running
            done_cv_.wait_for(lock, std::chrono::seconds(10), [&] { return running_ == 0; });
        }
        io::remove_all_temp_files();
        std::fflush(stdout);
        std::_Exit(code); // don't let a slow read hold up the exit
    }

    ThreadPool pool_;
    unsigned threads_;
    std::mutex out_mu_, pool_mu_, mu_;
    std::condition_variable done_cv_;
    std::map<uint32_t, std::shared_ptr<std::atomic<bool>>> cancels_;
    int running_ = 0;
};

} // namespace

int serve_main(unsigned threads) {
#ifdef _WIN32
    _setmode(_fileno(stdout), _O_BINARY); // servers are linux, this is just for the tests
#endif
    Server s(threads);
    return s.run();
}

} // namespace fastlog::cli
