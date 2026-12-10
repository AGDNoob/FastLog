#include "remote_logs.hpp"

#include <chrono>

namespace fastlog::io {

using namespace wire;

RemoteLogs::~RemoteLogs() {
    agent_.process().kill();
    if (reader_.joinable()) reader_.join();
    agent_.process().wait();
}

bool RemoteLogs::connect(const SshTarget& t, std::string& error, const std::function<void(const std::string&)>& status) {
    target_ = t;
    if (!agent_.start(t, {"--agent", "--serve"}, false, error, status)) return false;
    alive_ = true;
    reader_ = std::thread([this] { read_loop(); });
    Writer w;
    w.var(kVersion);
    std::string answer;
    if (!call(kHello, w.data(), answer, error, nullptr, {}, 30000)) return false;
    Reader r(answer.data(), answer.size());
    const uint64_t version = r.var();
    r.var(); // threads
    server_name_ = r.str();
    if (!r.ok() || version != kVersion) {
        error = t.host + ": FastLog on the server speaks another protocol version";
        return false;
    }
    return true;
}

void RemoteLogs::read_loop() {
    std::string buf = agent_.take_pending();
    std::string why;
    std::vector<char> chunk(256 * 1024);
    for (;;) {
        while (buf.size() >= 9) {
            uint32_t len = 0, id = 0;
            for (int i = 0; i < 4; ++i) len |= static_cast<uint32_t>(static_cast<unsigned char>(buf[i])) << (8 * i);
            for (int i = 0; i < 4; ++i) id |= static_cast<uint32_t>(static_cast<unsigned char>(buf[4 + i])) << (8 * i);
            if (len < 5 || len > kMaxFrame) {
                why = target_.host + ": the server sent something FastLog doesn't understand";
                agent_.process().kill();
                buf.clear();
                break;
            }
            if (buf.size() < 4 + static_cast<size_t>(len)) break;
            const uint8_t type = static_cast<uint8_t>(buf[8]);
            std::string payload = buf.substr(9, len - 5);
            buf.erase(0, 4 + static_cast<size_t>(len));
            std::shared_ptr<Call> c;
            {
                std::lock_guard<std::mutex> lock(calls_mu_);
                auto it = calls_.find(id);
                if (it != calls_.end()) c = it->second;
            }
            if (!c) continue; // nobody waits for it anymore
            if (type == kProgress) {
                Reader r(payload.data(), payload.size());
                const uint64_t done = r.var(), total = r.var();
                if (r.ok() && c->progress) c->progress(done, total);
                continue;
            }
            std::lock_guard<std::mutex> lock(c->mu);
            if (type == kFile) {
                c->files_bytes += payload.size();
                if (c->files_bytes > (8ull << 30)) {
                    c->files.clear();
                    c->done = true;
                    c->type = kError;
                    Writer w;
                    w.str(target_.host + ": the results are too large");
                    c->payload = w.data();
                    c->cv.notify_all();
                } else if (!c->done) {
                    c->files.push_back(std::move(payload));
                }
                continue;
            }
            c->done = true;
            c->type = type;
            c->payload = std::move(payload);
            c->cv.notify_all();
        }
        const size_t n = agent_.process().read(chunk.data(), chunk.size());
        if (n == 0) break;
        buf.append(chunk.data(), n);
    }
    alive_ = false;
    agent_.process().kill();
    {
        std::lock_guard<std::mutex> lock(write_mu_);
        agent_.process().wait();
    }
    if (why.empty()) why = agent_.failure(target_.host);
    std::lock_guard<std::mutex> lock(calls_mu_);
    lost_ = why;
    for (auto& [id, c] : calls_) {
        std::lock_guard<std::mutex> l(c->mu);
        c->done = true;
        c->type = 0;
        c->cv.notify_all();
    }
}

bool RemoteLogs::call(uint8_t type, const std::string& payload, std::string& answer, std::string& error,
                      const std::atomic<bool>* cancel, const std::function<void(uint64_t, uint64_t)>& progress,
                      unsigned timeout_ms, std::vector<std::string>* files) {
    auto lost = [&] {
        std::lock_guard<std::mutex> lock(calls_mu_);
        return lost_.empty() ? target_.host + ": the connection was closed" : lost_;
    };
    if (!alive_) {
        error = lost();
        return false;
    }
    auto c = std::make_shared<Call>();
    c->progress = progress;
    uint32_t id;
    {
        std::lock_guard<std::mutex> lock(calls_mu_);
        id = next_id_++;
        calls_[id] = c;
    }
    auto forget = [&] {
        std::lock_guard<std::mutex> lock(calls_mu_);
        calls_.erase(id);
    };
    {
        std::lock_guard<std::mutex> lock(write_mu_);
        const std::string f = frame(id, type, payload);
        if (!agent_.process().write(f.data(), f.size())) {
            forget();
            error = target_.host + ": the connection was closed";
            return false;
        }
    }
    const auto start = std::chrono::steady_clock::now();
    bool cancel_sent = false;
    std::unique_lock<std::mutex> lock(c->mu);
    while (!c->done) {
        c->cv.wait_for(lock, std::chrono::milliseconds(100));
        if (c->done) break;
        if (cancel && *cancel && !cancel_sent) {
            cancel_sent = true;
            lock.unlock();
            Writer w;
            w.var(id);
            {
                std::lock_guard<std::mutex> wl(write_mu_);
                const std::string f = frame(0, kCancel, w.data());
                agent_.process().write(f.data(), f.size());
            }
            lock.lock();
        }
        if (timeout_ms && std::chrono::steady_clock::now() - start > std::chrono::milliseconds(timeout_ms)) {
            lock.unlock();
            forget();
            error = target_.host + ": no answer from the server";
            return false;
        }
    }
    const uint8_t t = c->type;
    answer = std::move(c->payload);
    if (files) *files = std::move(c->files);
    lock.unlock();
    forget();
    if (t == kOk) return true;
    if (t == kError) {
        Reader r(answer.data(), answer.size());
        error = r.str();
        if (!r.ok() || error.empty()) error = target_.host + ": the request failed";
        return false;
    }
    error = lost();
    return false;
}

bool RemoteLogs::analyze(const std::vector<std::string>& paths, bool multi, const inspect::Options& o,
                         bool complete_lines, size_t keep_groups, Analysis& out, std::string& error,
                         const std::atomic<bool>* cancel, const std::function<void(uint64_t, uint64_t)>& progress) {
    Writer w;
    w.strs(paths);
    w.boolean(multi);
    put(w, o);
    w.boolean(complete_lines);
    w.var(keep_groups);
    std::string answer;
    std::vector<std::string> files;
    if (!call(kAnalyze, w.data(), answer, error, cancel, progress, 0, &files)) return false;
    Reader r(answer.data(), answer.size());
    out = Analysis();
    out.errors = r.strs();
    out.directory = r.boolean();
    bool ok = r.ok() && r.var() == files.size();
    for (size_t i = 0; i < files.size() && ok; ++i) {
        Reader fr(files[i].data(), files[i].size());
        FileStats f;
        ok = get(fr, f) && fr.at_end();
        out.files.push_back(std::move(f));
        files[i] = std::string(); // can be big
    }
    if (!ok) {
        error = target_.host + ": a damaged answer from the server";
        return false;
    }
    return true;
}

bool RemoteLogs::sizes(const std::vector<std::string>& paths, std::vector<uint64_t>& out, std::string& error) {
    Writer w;
    w.strs(paths);
    std::string answer;
    if (!call(kSizes, w.data(), answer, error, nullptr, {}, 30000)) return false;
    Reader r(answer.data(), answer.size());
    const size_t n = r.count(1);
    out.clear();
    for (size_t i = 0; i < n && r.ok(); ++i) out.push_back(r.var());
    if (!r.ok() || out.size() != paths.size()) {
        error = target_.host + ": a damaged answer from the server";
        return false;
    }
    return true;
}

RemoteLogs::Part RemoteLogs::part(const std::string& path, uint64_t from, const inspect::EntryState& entry,
                                  uint32_t head_len, uint64_t head_hash, uint64_t old_size, const inspect::Options& o,
                                  FileStats& out, std::string& error) {
    Writer w;
    w.str(path);
    w.var(from);
    put(w, entry);
    w.var(head_len);
    w.var(head_hash);
    w.var(old_size);
    put(w, o);
    std::string answer;
    if (!call(kPart, w.data(), answer, error, nullptr, {}, 120000)) return Part::Failed;
    Reader r(answer.data(), answer.size());
    const bool need_full = r.boolean();
    if (need_full) return r.ok() ? Part::NeedFull : Part::Failed;
    get(r, out);
    if (!r.ok()) {
        error = target_.host + ": a damaged answer from the server";
        return Part::Failed;
    }
    return Part::Ok;
}

bool RemoteLogs::texts(const std::string& path, int encoding, uint64_t data_start, const std::vector<uint64_t>& offsets,
                       uint32_t max_bytes, std::vector<std::string>& out, std::vector<bool>& truncated,
                       std::string& error, unsigned timeout_ms) {
    out.clear();
    truncated.clear();
    // long lines: first answer is partial, ask for the rest
    while (out.size() < offsets.size()) {
        Writer w;
        w.str(path);
        w.u8(static_cast<uint8_t>(encoding));
        w.var(data_start);
        w.var(max_bytes);
        w.var(offsets.size() - out.size());
        for (size_t i = out.size(); i < offsets.size(); ++i) w.var(offsets[i]);
        std::string answer;
        if (!call(kTexts, w.data(), answer, error, nullptr, {}, timeout_ms)) return false;
        Reader r(answer.data(), answer.size());
        const size_t n = r.count(2);
        const size_t had = out.size();
        for (size_t i = 0; i < n && r.ok(); ++i) {
            out.push_back(r.str());
            truncated.push_back(r.boolean());
        }
        if (!r.ok() || n == 0 || out.size() > offsets.size() || out.size() == had) {
            error = target_.host + ": a damaged answer from the server";
            return false;
        }
    }
    return true;
}

bool RemoteLogs::around(const std::string& path, int encoding, uint64_t data_start, uint64_t offset, unsigned before,
                        unsigned after, std::vector<uint64_t>& prev, std::vector<uint64_t>& next, std::string& error) {
    Writer w;
    w.str(path);
    w.u8(static_cast<uint8_t>(encoding));
    w.var(data_start);
    w.var(offset);
    w.var(before);
    w.var(after);
    std::string answer;
    if (!call(kAround, w.data(), answer, error, nullptr, {}, 15000)) return false;
    Reader r(answer.data(), answer.size());
    prev.clear();
    next.clear();
    const size_t np = r.count(1);
    for (size_t i = 0; i < np && r.ok(); ++i) prev.push_back(r.var());
    const size_t nn = r.count(1);
    for (size_t i = 0; i < nn && r.ok(); ++i) next.push_back(r.var());
    if (!r.ok()) {
        error = target_.host + ": a damaged answer from the server";
        return false;
    }
    return true;
}

} // namespace fastlog::io
