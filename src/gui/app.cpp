#include "app.hpp"

#include "../analyzer.hpp"
#include "../kernel/dispatch.hpp"
#include "../inspect/search_syntax.hpp"
#include "../platform/platform.hpp"
#include "../pool.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>

namespace fastlog::gui {

using inspect::Level;
namespace fs = std::filesystem;

namespace {

// 32 bytes each, ~64 MB max
constexpr uint64_t kMaxRowsPerFile = 2'000'000;
constexpr unsigned kRemoteIntervalMs = 2000;
// more than we show so live updates still count the whole file
constexpr size_t kKeepGroups = 2000;

std::string fmt_num(uint64_t n) {
    std::string s = std::to_string(n);
    for (int i = static_cast<int>(s.size()) - 3; i > 0; i -= 3) s.insert(static_cast<size_t>(i), ",");
    return s;
}

std::string fmt_bytes(uint64_t b) {
    const char* u[] = {"B", "KB", "MB", "GB", "TB"};
    double v = static_cast<double>(b);
    int i = 0;
    while (v >= 1024 && i < 4) {
        v /= 1024;
        ++i;
    }
    char buf[32];
    if (i == 0) std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(b));
    else std::snprintf(buf, sizeof(buf), "%.2f %s", v, u[i]);
    return buf;
}

std::string short_count(uint64_t n) {
    char buf[32];
    if (n < 10000) return fmt_num(n);
    if (n < 1000000) std::snprintf(buf, sizeof(buf), "%.1fk", n / 1000.0);
    else std::snprintf(buf, sizeof(buf), "%.1fM", n / 1e6);
    return buf;
}

std::string to_utf8(const fs::path& p) {
    const auto u = p.u8string();
    return std::string(u.begin(), u.end());
}

inspect::SourceEncoding source_encoding(const FileStats& s) {
    switch (s.encoding) {
        case FileStats::Encoding::UTF16LE: return inspect::SourceEncoding::Utf16LE;
        case FileStats::Encoding::UTF16BE: return inspect::SourceEncoding::Utf16BE;
        case FileStats::Encoding::EightBit:
            return s.has_bom ? inspect::SourceEncoding::Utf8 : inspect::SourceEncoding::EightBit;
        default: return inspect::SourceEncoding::Utf8;
    }
}

std::string conn_key(const io::SshTarget& t) {
    return (t.user.empty() ? "" : t.user + "@") + t.host + ":" + (t.port.empty() ? "22" : t.port);
}

const char* kernel_name() {
    switch (kernel::active_kernel()) {
        case kernel::Kernel::AVX2: return "AVX2";
        case kernel::Kernel::SSE2: return "SSE2";
        default: return "scalar";
    }
}

}

App::App(unsigned threads) {
    unsigned n = threads ? threads : std::thread::hardware_concurrency();
    pool_ = std::make_unique<ThreadPool>(n ? n : 4);
    worker_ = std::thread([this] { worker_loop(); });
    ui_.get_clipboard = [this] { return win_ ? win_->clipboard() : std::string(); };
    ui_.set_clipboard = [this](const std::string& s) {
        if (win_) win_->set_clipboard(s);
    };
}

App::~App() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

void App::worker_loop() {
    for (;;) {
        std::unique_ptr<Job> job;
        {
            std::unique_lock<std::mutex> lock(mu_);
            cv_.wait(lock, [&] { return stop_ || pending_; });
            if (stop_) return;
            job = std::move(pending_);
            running_ = true;
            running_append_ = job->append;
            if (!job->append) cancel_job_ = false;
        }
        auto res = std::make_unique<Results>();
        res->paths = job->paths;
        res->options = job->options;
        res->complete_lines = job->complete_lines;
        const auto t0 = std::chrono::steady_clock::now();
        if (job->append) {
            run_append(*job, *res);
            {
                std::lock_guard<std::mutex> lock(mu_);
                ready_ = std::move(res);
                running_ = false;
                running_append_ = false;
            }
            if (win_) win_->wake();
            continue;
        }
        try {
            std::vector<InputEntry> entries;
            std::vector<FileStats> remote_files;
            const bool multi = job->paths.size() > 1;
            for (size_t k = 0; k < job->paths.size(); ++k) {
                const std::string& p = job->paths[k];
                if (k < job->ssh.size() && job->ssh[k]) {
                    const io::SshTarget& t = *job->ssh[k];
                    std::string err;
                    auto conn = connection(t, true, err);
                    if (!conn) {
                        res->error = err;
                        continue;
                    }
                    {
                        std::lock_guard<std::mutex> lock(mu_);
                        remote_status_ = "Analyzing on " + t.host;
                    }
                    remote_done_ = 0;
                    remote_total_ = 0;
                    io::RemoteLogs::Analysis a;
                    const bool ok = conn->analyze({t.path}, multi, job->options, job->complete_lines, kKeepGroups, a, err,
                                                  &cancel_job_, [this](uint64_t done, uint64_t total) {
                                                      remote_done_ = done;
                                                      remote_total_ = total;
                                                      if (win_) win_->wake();
                                                  });
                    {
                        std::lock_guard<std::mutex> lock(mu_);
                        remote_status_.clear();
                    }
                    if (!ok) {
                        if (!cancel_job_) res->error = err;
                        continue;
                    }
                    if (!a.errors.empty()) res->error = t.host + ": " + a.errors.front();
                    res->directory |= a.directory;
                    for (auto& f : a.files) {
                        f.remote = conn_key(t);
                        if (multi) f.filename = t.host + ":" + f.filename;
                        remote_files.push_back(std::move(f));
                    }
                    continue;
                }
                if (k < job->sources.size() && job->sources[k]) {
                    // stdin/remote: analyze the local copy (fetch first if needed)
                    io::Source& src = *job->sources[k];
                    {
                        std::lock_guard<std::mutex> lock(mu_);
                        downloading_ = src.name();
                    }
                    download_bytes_ = 0;
                    std::string err;
                    bool ok = true;
                    if (!src.fetched()) {
                        ok = src.fetch(err, [this](uint64_t n) {
                            download_bytes_ = n;
                            if (win_) win_->wake();
                        }, 400);
                    } else if (!src.live()) {
                        ok = src.update(err) != io::Source::Change::Failed;
                    }
                    {
                        std::lock_guard<std::mutex> lock(mu_);
                        downloading_.clear();
                    }
                    if (!ok) res->error = err;
                    if (!src.fetched()) continue;
                    if (src.is_listing()) { // folder/pattern on a server
                        res->directory = true;
                        for (const auto& part : src.parts()) {
                            if (part->fetched()) entries.push_back({part->local_path(), part->size(), multi ? part->display() : part->name()});
                        }
                        continue;
                    }
                    entries.push_back({src.local_path(), src.size(), multi ? src.display() : src.name()});
                    continue;
                }
                const fs::path path = fs::u8path(p);
                std::error_code ec;
                const auto st = fs::status(path, ec);
                if (ec || !fs::exists(st)) {
                    res->error = "Not found: " + p;
                    continue;
                }
                if (fs::is_directory(st)) {
                    res->directory = true;
                    std::string prefix;
                    if (multi) prefix = to_utf8(path.filename()) + "/";
                    auto listed = Analyzer::list_directory(path, true, prefix);
                    entries.insert(entries.end(), listed.begin(), listed.end());
                } else {
                    const uint64_t size = fs::file_size(path, ec);
                    entries.push_back({path, ec ? 0 : size, multi ? p : to_utf8(path.filename())});
                }
            }
            if (entries.size() + remote_files.size() > 1) res->directory = true;
            const inspect::Query q(job->options);
            AnalyzeOptions o;
            o.query = &q;
            o.complete_lines = job->complete_lines;
            o.keep_groups = kKeepGroups;
            o.cancel = &cancel_job_;
            res->files = Analyzer::analyze_files(entries, *pool_, o);
            for (auto& f : remote_files) res->files.push_back(std::move(f));
            for (const auto& f : res->files) res->bytes += f.total_bytes;
        } catch (const std::exception& e) {
            res->error = e.what();
        }
        res->seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        {
            std::lock_guard<std::mutex> lock(mu_);
            // cancelled for a newer one, drop it
            if (!(cancel_job_ && pending_)) ready_ = std::move(res);
            running_ = false;
        }
        if (win_) win_->wake();
    }
}

inspect::Options App::current_options() const {
    inspect::Options o;
    if (!search_.text.empty()) {
        if (regex_) o.regex.push_back(search_.text);
        else inspect::parse_search(search_.text, o);
    }
    o.case_mode = case_sensitive_ ? inspect::CaseMode::Sensitive : inspect::CaseMode::Insensitive;
    o.whole_word = whole_word_;
    o.since = range_since_;
    o.until = range_until_;
    o.min_level = level_filter_ == 1 ? Level::Warning : level_filter_ == 2 ? Level::Error : Level::None;
    // nothing selects lines (or only -word): all lines minus those
    const bool selecting = !o.regex.empty() || !o.search.empty() || !o.all_of.empty() || !o.where.empty();
    o.all_lines = level_filter_ == 0 && !selecting;
    o.max_stored = kMaxRowsPerFile;
    o.groups = true;
    o.timeline = true;
    o.match_times = true;
    return o;
}

void App::request_analysis() {
    if (paths_.empty()) return;
    requested_search_ = search_.text;
    search_pending_ = false;
    search_error_.clear();
    if (regex_ && !search_.text.empty()) {
        inspect::Regex re;
        if (!re.compile(search_.text, !case_sensitive_, search_error_)) {
            dirty_ = true;
            return; // old results stay
        }
    }
    auto_filter_ = false;
    auto job = std::make_unique<Job>();
    job->paths = paths_;
    for (const std::string& p : paths_) {
        job->sources.push_back(source_of(p));
        job->ssh.push_back(ssh_of(p));
    }
    job->options = current_options();
    job->complete_lines = live_;
    {
        std::lock_guard<std::mutex> lock(mu_);
        pending_ = std::move(job);
        started_ = std::chrono::steady_clock::now();
        if (running_ && !running_append_) cancel_job_ = true; // outdated
    }
    cv_.notify_all();
}

std::shared_ptr<io::SshTarget> App::ssh_of(const std::string& path) const {
    const auto it = ssh_paths_.find(path);
    return it == ssh_paths_.end() ? nullptr : it->second;
}

std::shared_ptr<io::RemoteLogs> App::connection(const io::SshTarget& t, bool connect, std::string& error) {
    const std::string key = conn_key(t);
    {
        std::lock_guard<std::mutex> lock(conns_mu_);
        auto it = conns_.find(key);
        if (it != conns_.end() && it->second->alive()) return it->second;
    }
    if (!connect) {
        error = t.host + ": not connected";
        return nullptr;
    }
    auto c = std::make_shared<io::RemoteLogs>();
    const bool ok = c->connect(t, error, [this](const std::string& s) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            remote_status_ = s.empty() ? s : static_cast<char>(std::toupper(static_cast<unsigned char>(s[0]))) + s.substr(1);
        }
        if (win_) win_->wake();
    });
    {
        std::lock_guard<std::mutex> lock(mu_);
        remote_status_.clear();
    }
    if (!ok) return nullptr;
    std::lock_guard<std::mutex> lock(conns_mu_);
    conns_[key] = c;
    return c;
}

std::shared_ptr<io::RemoteLogs> App::connection_of(const std::string& key) {
    std::lock_guard<std::mutex> lock(conns_mu_);
    auto it = conns_.find(key);
    return it != conns_.end() && it->second->alive() ? it->second : nullptr;
}

std::shared_ptr<io::RemoteLogs> App::reconnect(const std::string& key, std::string& error) {
    io::SshTarget t;
    {
        std::lock_guard<std::mutex> lock(conns_mu_);
        auto it = conns_.find(key);
        if (it == conns_.end()) {
            error = "not connected";
            return nullptr;
        }
        if (it->second->alive()) return it->second;
        t = it->second->target();
    }
    return connection(t, true, error);
}

std::vector<std::string> App::texts_of(const FileStats& f, const std::vector<uint64_t>& offsets, uint32_t max_bytes,
                                       std::vector<bool>* truncated) {
    std::vector<std::string> out;
    std::vector<bool> tr;
    if (f.remote.empty()) {
        ensure_reader();
        for (uint64_t o : offsets) {
            bool t = false;
            out.push_back(reader_ ? reader_->text_at(o, max_bytes, &t) : std::string());
            tr.push_back(t);
        }
    } else {
        std::string err;
        auto conn = connection_of(f.remote);
        if (!conn) err = "not connected to the server (F5 connects again)";
        if (!conn || !conn->texts(f.path_utf8, static_cast<int>(source_encoding(f)), f.data_start, offsets, max_bytes, out,
                                  tr, err, 10000)) {
            out.assign(offsets.size(), "(" + err + ")");
            tr.assign(offsets.size(), false);
        }
    }
    if (truncated) *truncated = std::move(tr);
    return out;
}

void App::lines_around(const FileStats& f, uint64_t offset, unsigned before, unsigned after, std::vector<uint64_t>& prev,
                       std::vector<uint64_t>& next) {
    prev.clear();
    next.clear();
    if (!f.remote.empty()) {
        std::string err;
        auto conn = connection_of(f.remote);
        if (conn) conn->around(f.path_utf8, static_cast<int>(source_encoding(f)), f.data_start, offset, before, after, prev, next, err);
        return;
    }
    ensure_reader();
    if (!reader_) return;
    for (uint64_t o = offset; prev.size() < before;) {
        o = reader_->prev_line_start(o);
        if (o == inspect::LineReader::kNone) break;
        prev.push_back(o);
    }
    for (uint64_t o = offset; next.size() < after;) {
        o = reader_->next_line_start(o);
        if (o == inspect::LineReader::kNone) break;
        next.push_back(o);
    }
}

void App::prefetch_rows(int64_t first, int64_t last) {
    const FileStats* f = current_file();
    const auto* m = matches();
    if (!f || f->remote.empty() || !m || m->empty()) return;
    ensure_reader();
    first = std::clamp<int64_t>(first, 0, static_cast<int64_t>(m->size()));
    last = std::clamp<int64_t>(last, first, static_cast<int64_t>(m->size()));
    std::vector<uint64_t> want;
    for (int64_t i = first; i < last; ++i) {
        const uint64_t off = (*m)[static_cast<size_t>(i)].offset;
        if (!text_cache_.count(off)) want.push_back(off);
    }
    if (want.empty()) return;
    if (text_cache_.size() + want.size() > 5000) text_cache_.clear();
    std::vector<bool> tr;
    std::vector<std::string> got = texts_of(*f, want, 16 * 1024, &tr);
    for (size_t i = 0; i < want.size() && i < got.size(); ++i) {
        if (tr[i]) got[i] += " \xE2\x80\xA6";
        text_cache_[want[i]] = std::move(got[i]);
    }
}

std::shared_ptr<io::Source> App::source_of(const std::string& path) const {
    const auto it = sources_.find(path);
    return it == sources_.end() ? nullptr : it->second;
}

void App::open(const std::vector<std::string>& paths_in) {
    std::vector<std::string> paths;
    std::map<std::string, std::shared_ptr<io::Source>> keep;
    std::map<std::string, std::shared_ptr<io::SshTarget>> keep_ssh;
    for (const std::string& p : paths_in) {
        if (io::is_ssh_url(p)) {
            auto t = std::make_shared<io::SshTarget>();
            std::string err;
            if (!io::parse_ssh_url(p, *t, err)) {
                notify(err, true);
                continue;
            }
            if (auto old = ssh_of(t->display)) { // keep the old password
                if (t->password.empty()) t->password = old->password;
                if (t->user.empty()) t->user = old->user;
            }
            keep_ssh[t->display] = t;
            paths.push_back(t->display);
            continue;
        }
        if (!io::is_source(p)) {
            paths.push_back(p);
            continue;
        }
        std::shared_ptr<io::Source> src = source_of(p == "-" ? "stdin" : p);
        if (!src) {
            std::string err;
            src = io::Source::open(p, err);
            if (!src) {
                notify(err, true);
                continue;
            }
            if (src->lacks_password() && src->kind() == io::Source::Kind::Curl) {
                show_remote_dialog(src->display());
                remote_user_.text = src->user();
                remote_error_ = "Please enter the password.";
                ui_.focus = make_id("rm-pass");
                continue;
            }
        }
        keep[src->display()] = src;
        paths.push_back(src->display());
    }
    if (paths.empty()) return;
    for (auto& [k, s] : sources_) {
        if (!keep.count(k)) s->stop_live();
    }
    sources_ = std::move(keep);
    ssh_paths_ = std::move(keep_ssh);
    source_errors_.clear();
    range_since_ = range_until_ = inspect::kNoTime;
    remote_open_ = false;
    paths_ = paths;
    cur_.reset();
    file_idx_ = 0;
    selected_ = -1;
    scroll_ = 0;
    side_scroll_ = 0;
    // big inputs start on warn+errors, take_results() falls back to all if there are none
    uint64_t total = 0;
    for (const std::string& p : paths) {
        std::error_code ec;
        const fs::path fp = fs::u8path(p);
        if (source_of(p) || ssh_of(p) || fs::is_directory(fp, ec)) total += 1ull << 30; // size unknown yet
        else total += fs::file_size(fp, ec);
    }
    level_filter_ = total > (1u << 20) ? 1 : 0;
    search_.text.clear();
    search_.cursor = 0;
    text_cache_.clear();
    reader_path_.clear();
    browser_open_ = false;
    request_analysis();
    auto_filter_ = level_filter_ == 1;
    bool piped = false;
    for (auto& [k, s] : sources_) {
        if (live_) s->start_live(kRemoteIntervalMs);
        piped |= s->kind() == io::Source::Kind::Stdin;
    }
    if (piped && !live_) toggle_live();
    if (win_) {
        std::string name = to_utf8(fs::u8path(paths[0]).filename());
        if (name.empty()) name = paths[0];
        win_->set_title("FastLog - " + name);
    }
}

void App::take_results() {
    std::unique_ptr<Results> r;
    {
        std::lock_guard<std::mutex> lock(mu_);
        r = std::move(ready_);
    }
    if (!r) return;
    if (r->append) {
        apply_append(*r);
        return;
    }
    // copy failed -> back to the dialog
    if (!r->error.empty()) {
        for (const std::string& p : r->paths) {
            if (auto t = ssh_of(p)) {
                std::string e;
                if (connection(*t, false, e)) continue;
                show_remote_dialog(t->display);
                remote_user_.text = t->user;
                remote_error_ = r->error;
                break;
            }
            const auto src = source_of(p);
            if (!src || src->fetched() || src->kind() == io::Source::Kind::Stdin) continue;
            show_remote_dialog(src->display());
            remote_user_.text = src->user();
            remote_error_ = r->error;
            break;
        }
    }
    const bool same_paths = cur_ && cur_->paths == r->paths;
    std::string cur_name;
    if (same_paths && current_file()) cur_name = current_file()->filename;
    const bool first = !cur_ || !same_paths;
    // at the bottom it follows new lines
    const bool keep = keep_view_ && same_paths;
    keep_view_ = false;
    const auto* old_rows = matches();
    const bool at_end = old_rows && scroll_ + visible_rows_ >= static_cast<double>(old_rows->size());
    const double old_scroll = scroll_;
    const int64_t old_selected = selected_;
    hl_.reset();
    hl_query_.reset();
    cur_ = std::move(r);
    hl_query_ = std::make_unique<inspect::Query>(cur_->options);
    if (hl_query_->has_text_criteria() && hl_query_->error().empty()) {
        hl_ = std::make_unique<inspect::Highlighter>(*hl_query_);
    }
    file_idx_ = 0;
    if (!cur_name.empty()) {
        for (size_t i = 0; i < cur_->files.size(); ++i) {
            if (cur_->files[i].filename == cur_name) file_idx_ = i;
        }
    } else if (cur_->directory) {
        // start with the file with the most problems
        uint64_t best = 0;
        for (size_t i = 0; i < cur_->files.size(); ++i) {
            const uint64_t v = cur_->files[i].insights.errors() * 4 + cur_->files[i].insights.warnings();
            if (v > best) {
                best = v;
                file_idx_ = i;
            }
        }
    }
    text_cache_.clear();
    reader_path_.clear();
    selected_ = -1;
    scroll_ = 0;
    detail_row_ = -2;
    dirty_ = true;
    if (const auto* rows = matches()) {
        const int64_t n = static_cast<int64_t>(rows->size());
        if (keep) {
            scroll_ = at_end ? std::max(0.0, static_cast<double>(n - visible_rows_)) : old_scroll;
            selected_ = old_selected < n ? old_selected : -1;
        }
        if (jump_offset_ != UINT64_MAX) {
            selected_ = row_of_offset(jump_offset_);
            want_scroll_to_selection_ = selected_ >= 0;
        }
    }
    jump_offset_ = UINT64_MAX;
    if (first && auto_filter_) {
        auto_filter_ = false;
        uint64_t problems = 0;
        for (const auto& f : cur_->files) problems += f.insights.errors() + f.insights.warnings();
        if (problems == 0) {
            level_filter_ = 0;
            request_analysis();
        }
    }
}

bool App::busy() const {
    std::lock_guard<std::mutex> lock(mu_);
    return running_ || pending_ || ready_;
}

bool App::analyzing() const {
    std::lock_guard<std::mutex> lock(mu_);
    return (running_ && !running_append_) || (pending_ && !pending_->append);
}

int App::tick_ms() const {
    if (busy() || search_pending_) return 50;
    if (live_ && cur_) return 500;
    if (!notice_.empty()) return 1000; // hide it again
    return -1;
}

void App::wait_idle() {
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (!running_ && !pending_) {
                if (!ready_) break;
            }
        }
        take_results(); // may start another run
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

void App::set_search(const std::string& s) {
    search_.text = s;
    search_.cursor = s.size();
    request_analysis();
}

void App::set_level_filter(int f) {
    level_filter_ = f;
    request_analysis();
}

void App::select_row(int64_t row) {
    selected_ = row;
    want_scroll_to_selection_ = true;
}

void App::notify(const std::string& s, bool error) {
    notice_ = s;
    notice_error_ = error;
    notice_at_ = std::chrono::steady_clock::now();
    dirty_ = true;
}

std::map<uint64_t, uint64_t>& App::bookmarks() {
    static std::map<uint64_t, uint64_t> none;
    const FileStats* f = current_file();
    if (!f) {
        none.clear();
        return none;
    }
    return bookmarks_[f->source_path_utf8.empty() ? f->path_utf8 : f->source_path_utf8];
}

int64_t App::row_of_offset(uint64_t offset) const {
    const auto* m = matches();
    if (!m) return -1;
    auto it = std::lower_bound(m->begin(), m->end(), offset,
                               [](const inspect::Match& mm, uint64_t o) { return mm.offset < o; });
    if (it == m->end() || it->offset != offset) return -1;
    return static_cast<int64_t>(it - m->begin());
}

void App::toggle_bookmark() {
    const auto* m = matches();
    if (!m || selected_ < 0 || selected_ >= static_cast<int64_t>(m->size())) return;
    const inspect::Match& mt = (*m)[static_cast<size_t>(selected_)];
    auto& bm = bookmarks();
    if (!bm.erase(mt.line)) bm[mt.line] = mt.offset;
    dirty_ = true;
}

void App::jump_bookmark(int dir) {
    const auto* m = matches();
    auto& bm = bookmarks();
    if (!m || m->empty() || bm.empty()) return;
    const uint64_t here = selected_ >= 0 ? (*m)[static_cast<size_t>(selected_)].line : (dir > 0 ? 0 : UINT64_MAX);
    if (dir > 0) {
        for (auto it = bm.upper_bound(here); it != bm.end(); ++it) {
            const int64_t row = row_of_offset(it->second);
            if (row >= 0) return select_row(row);
        }
    } else {
        for (auto it = std::make_reverse_iterator(bm.lower_bound(here)); it != bm.rend(); ++it) {
            const int64_t row = row_of_offset(it->second);
            if (row >= 0) return select_row(row);
        }
    }
    notify("No more bookmarks among the shown lines");
}

void App::go_to_line(uint64_t line, uint64_t offset) {
    (void)line;
    const int64_t row = row_of_offset(offset);
    if (row >= 0) {
        select_row(row);
        dirty_ = true;
        return;
    }
    // filtered out: switch to all lines first
    search_.text.clear();
    search_.cursor = 0;
    level_filter_ = 0;
    jump_offset_ = offset;
    request_analysis();
}

// next to the log, or cwd if that fails
void App::export_lines() {
    const FileStats* f = current_file();
    const auto* m = matches();
    if (!f || !m || m->empty()) {
        notify("Nothing to export", true);
        return;
    }
    ensure_reader();
    const fs::path src = fs::u8path(f->source_path_utf8.empty() ? f->path_utf8 : f->source_path_utf8);
    const bool remote = !f->remote.empty();
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    char stamp[32];
    std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm);
    std::string stem = to_utf8(src.filename());
    if (stem.size() > 3 && stem.compare(stem.size() - 3, 3, ".gz") == 0) stem.resize(stem.size() - 3);
    const fs::path name = fs::u8path(stem + ".fastlog-" + stamp + ".txt");
    std::error_code ec;
    std::vector<fs::path> targets = {src.parent_path() / name, fs::current_path(ec) / name};
    if (remote) { // remote: cwd, else home
        const char* home = std::getenv(
#ifdef _WIN32
            "USERPROFILE"
#else
            "HOME"
#endif
        );
        targets = {fs::current_path(ec) / name};
        if (home && *home) targets.push_back(fs::u8path(home) / name);
    }
    platform::OutputFile out;
    fs::path written;
    for (const fs::path& t : targets) {
        if (!t.empty() && out.create(platform::native_path(t))) {
            written = t;
            break;
        }
    }
    if (written.empty()) {
        notify("Cannot write the export: " + out.describe_error(), true);
        return;
    }
    std::string buf;
    buf.reserve(1 << 20);
    bool ok = true;
    for (size_t i = 0; i < m->size() && ok; i += 4096) {
        std::vector<uint64_t> offs;
        for (size_t k = i; k < std::min(m->size(), i + 4096); ++k) offs.push_back((*m)[k].offset);
        for (const std::string& t : texts_of(*f, offs, 1 << 20)) {
            buf += t;
            buf += '\n';
            if (buf.size() >= (1 << 20)) {
                ok = ok && out.write(buf.data(), buf.size());
                buf.clear();
            }
        }
    }
    ok = ok && out.write(buf.data(), buf.size());
    ok = out.close() && ok;
    if (!ok) {
        notify("Writing the export failed: " + out.describe_error(), true);
        return;
    }
    std::string msg = "Saved " + fmt_num(m->size()) + " lines to " + to_utf8(written);
    if (f->insights.selected > m->size()) msg += " (the first " + fmt_num(m->size()) + " of " + fmt_num(f->insights.selected) + ")";
    notify(msg);
}

// live: check once a second. grown -> analyze only the new part and append,
// shrunk/replaced (rotation) -> start over. stops at the last newline because
// the line after it might still be in progress
void App::check_live() {
    if (!live_) return;
    for (auto& [k, s] : sources_) {
        const std::string e = s->last_error();
        std::string& shown = source_errors_[k];
        if (e == shown) continue;
        if (!e.empty()) notify(s->name() + ": " + e + " - still trying", true);
        else notify(s->name() + ": reachable again");
        shown = e;
    }
    if (!cur_ || busy()) return;
    const auto now = std::chrono::steady_clock::now();
    if (now - live_checked_ < std::chrono::milliseconds(1000)) return;
    live_checked_ = now;
    auto job = std::make_unique<Job>();
    job->paths = cur_->paths;
    for (const std::string& p : cur_->paths) job->sources.push_back(source_of(p));
    job->options = cur_->options;
    job->complete_lines = true;
    job->append = true;
    bool full = false;
    const size_t n = std::min<size_t>(cur_->files.size(), 2000);
    for (size_t i = 0; i < n && !full; ++i) {
        const FileStats& f = cur_->files[i];
        const std::string& p = f.source_path_utf8.empty() ? f.path_utf8 : f.source_path_utf8;
        if (!f.remote.empty()) { // worker asks the server
            if (!f.ok()) continue;
            if (!cur_->complete_lines && f.insights.open_last_line) {
                full = true;
                break;
            }
            AppendItem it;
            it.file = i;
            it.path = p;
            it.remote = f.remote;
            it.compressed = f.compressed_bytes != 0;
            it.from = f.analyzed_end;
            it.old_size = f.compressed_bytes ? f.compressed_bytes : f.total_bytes;
            it.head_hash = f.head_hash;
            it.head_len = f.head_len;
            it.entry = f.insights.end_entry;
            job->items.push_back(std::move(it));
            continue;
        }
        std::error_code ec;
        const uint64_t size = fs::file_size(fs::u8path(p), ec);
        if (ec) continue; // being rotated probably
        const uint64_t known = f.compressed_bytes ? f.compressed_bytes : f.total_bytes;
        if (size == known) continue;
        // full rerun: gz, shrunk files, files whose last line was incomplete
        if (!f.ok() || f.compressed_bytes || size < known || (!cur_->complete_lines && f.insights.open_last_line)) {
            full = true;
            break;
        }
        AppendItem it;
        it.file = i;
        it.path = p;
        it.from = f.analyzed_end;
        it.old_size = known;
        it.head_hash = f.head_hash;
        it.head_len = f.head_len;
        it.entry = f.insights.end_entry;
        job->items.push_back(std::move(it));
    }
    if (full) {
        keep_view_ = true;
        request_analysis();
        return;
    }
    if (job->items.empty()) return;
    {
        std::lock_guard<std::mutex> lock(mu_);
        pending_ = std::move(job);
    }
    cv_.notify_all();
}

void App::run_append(const Job& job, Results& res) {
    res.append = true;
    res.complete_lines = true;
    try {
        // remote sizes first, one request per server
        std::map<std::string, std::vector<size_t>> by_server;
        for (size_t i = 0; i < job.items.size(); ++i) {
            if (!job.items[i].remote.empty()) by_server[job.items[i].remote].push_back(i);
        }
        std::vector<uint64_t> remote_size(job.items.size(), UINT64_MAX);
        std::map<std::string, std::shared_ptr<io::RemoteLogs>> conns;
        for (const auto& [key, idx] : by_server) {
            std::string err;
            auto conn = reconnect(key, err);
            if (!conn) continue;
            std::vector<std::string> paths;
            for (size_t i : idx) paths.push_back(job.items[i].path);
            std::vector<uint64_t> sizes;
            if (!conn->sizes(paths, sizes, err)) continue;
            for (size_t k = 0; k < idx.size(); ++k) remote_size[idx[k]] = sizes[k];
            conns[key] = conn;
        }
        const inspect::Query q(job.options);
        for (size_t i = 0; i < job.items.size(); ++i) {
            const AppendItem& it = job.items[i];
            if (!it.remote.empty()) {
                const uint64_t size = remote_size[i];
                if (size == UINT64_MAX || size == it.old_size) continue;
                if (size < it.old_size || it.compressed) {
                    res.need_full = true;
                    return;
                }
                FileStats piece;
                std::string err;
                const auto r = conns[it.remote]->part(it.path, it.from, it.entry, it.head_len, it.head_hash, it.old_size,
                                                      job.options, piece, err);
                if (r == io::RemoteLogs::Part::NeedFull) {
                    res.need_full = true;
                    return;
                }
                if (r == io::RemoteLogs::Part::Failed) continue;
                piece.remote = it.remote;
                res.pieces.emplace_back(it.file, std::move(piece));
                continue;
            }
            const fs::path path = fs::u8path(it.path);
            // head hash changed = different file
            if (it.head_len) {
                std::ifstream in(path, std::ios::binary);
                std::string head(it.head_len, '\0');
                in.read(&head[0], static_cast<std::streamsize>(head.size()));
                if (!in || head_hash(head.data(), head.size()) != it.head_hash) {
                    res.need_full = true;
                    return;
                }
            }
            AnalyzeOptions o;
            o.query = &q;
            o.complete_lines = true;
            o.from = it.from;
            o.entry = &it.entry;
            o.keep_groups = kKeepGroups;
            FileStats piece = Analyzer::analyze_file(path, *pool_, o);
            if (!piece.ok() || piece.total_bytes < it.old_size) {
                res.need_full = true;
                return;
            }
            res.pieces.emplace_back(it.file, std::move(piece));
        }
    } catch (const std::exception&) {
        res.need_full = true;
    }
}

namespace {

FileStats::Encoding combine_encoding(FileStats::Encoding a, FileStats::Encoding b) {
    using E = FileStats::Encoding;
    if (a == E::UTF16LE || a == E::UTF16BE) return a;
    if (a == E::EightBit || b == E::EightBit) return E::EightBit;
    if (a == E::UTF8 || b == E::UTF8) return E::UTF8;
    return E::ASCII;
}

} // namespace

// rows only get appended so selection/bookmarks stay put
void App::apply_append(Results& r) {
    if (!cur_ || r.paths != cur_->paths) return; // stale
    if (r.need_full) {
        keep_view_ = true;
        request_analysis();
        return;
    }
    const auto* old_rows = matches();
    const bool at_end = old_rows && scroll_ + visible_rows_ >= static_cast<double>(old_rows->size());
    for (auto& [idx, piece] : r.pieces) {
        if (idx >= cur_->files.size()) continue;
        FileStats& f = cur_->files[idx];
        cur_->bytes += piece.total_bytes - std::min(piece.total_bytes, f.total_bytes);
        f.stats.merge(piece.stats);
        f.encoding = combine_encoding(f.encoding, piece.encoding);
        f.total_bytes = piece.total_bytes;
        f.analyzed_end = piece.analyzed_end;
        inspect::ResultMerger m(cur_->options.max_stored);
        m.start_from(std::move(f.insights));
        m.add(std::move(piece.insights));
        f.insights = m.finish(kKeepGroups);
    }
    cur_->complete_lines = true;
    reader_stale_ = true;
    detail_row_ = -2;
    if (const auto* rows = matches(); rows && at_end) {
        scroll_ = std::max(0.0, static_cast<double>(static_cast<int64_t>(rows->size()) - visible_rows_));
    }
    dirty_ = true;
}

void App::toggle_live() {
    live_ = !live_;
    live_checked_ = std::chrono::steady_clock::now();
    for (auto& [k, s] : sources_) {
        if (live_) s->start_live(kRemoteIntervalMs);
        else s->stop_live();
    }
    notify(live_ ? "Live: new lines are added as the file grows" : "Live mode off");
    if (live_ || !cur_ || !cur_->complete_lines) return;
    for (const FileStats& f : cur_->files) {
        if (f.ok() && !f.compressed_bytes && f.analyzed_end < f.total_bytes) {
            keep_view_ = true;
            request_analysis();
            return;
        }
    }
}

const FileStats* App::current_file() const {
    if (!cur_ || cur_->files.empty()) return nullptr;
    return &cur_->files[std::min(file_idx_, cur_->files.size() - 1)];
}

const std::vector<inspect::Match>* App::matches() const {
    const FileStats* f = current_file();
    return f && f->ok() ? &f->insights.matches : nullptr;
}

void App::ensure_reader() {
    const FileStats* f = current_file();
    if (!f) return;
    if (!f->remote.empty()) {
        const std::string id = f->remote + "|" + f->path_utf8;
        if (reader_path_ != id) text_cache_.clear();
        reader_.reset();
        reader_path_ = id;
        reader_stale_ = false;
        return;
    }
    if (reader_path_ == f->path_utf8 && !reader_stale_) return;
    reader_ = std::make_unique<inspect::LineReader>();
    reader_->open(fs::u8path(f->path_utf8), source_encoding(*f), f->data_start);
    if (reader_path_ != f->path_utf8) text_cache_.clear();
    reader_path_ = f->path_utf8;
    reader_stale_ = false;
}

const std::string& App::line_text(uint64_t offset) {
    auto it = text_cache_.find(offset);
    if (it != text_cache_.end()) return it->second;
    const FileStats* f = current_file();
    if (!f) return empty_;
    ensure_reader();
    if (text_cache_.size() > 5000) text_cache_.clear();
    std::vector<bool> truncated;
    std::vector<std::string> got = texts_of(*f, {offset}, 16 * 1024, &truncated);
    std::string t = got.empty() ? std::string() : std::move(got[0]);
    if (!truncated.empty() && truncated[0]) t += " \xE2\x80\xA6";
    return text_cache_.emplace(offset, std::move(t)).first->second;
}

Color App::level_color(Level l) const {
    switch (l) {
        case Level::Fatal: return ui_.t.fatal;
        case Level::Error: return ui_.t.error;
        case Level::Warning: return ui_.t.warn;
        case Level::Info: return ui_.t.info;
        case Level::Debug:
        case Level::Trace: return ui_.t.debug;
        default: return ui_.t.faint;
    }
}

void App::scroll_to_row(int64_t row) {
    if (row < scroll_) scroll_ = static_cast<double>(row);
    else if (row >= scroll_ + visible_rows_ - 1) scroll_ = static_cast<double>(row - visible_rows_ + 2);
    if (scroll_ < 0) scroll_ = 0;
}

void App::apply_group(const inspect::Group& g) {
    std::string best, cur;
    for (size_t i = 0; i <= g.pattern.size(); ++i) {
        if (i == g.pattern.size() || g.pattern[i] == '#') {
            size_t a = cur.find_first_not_of(" :/.-_=[](),");
            size_t b = cur.find_last_not_of(" :/.-_=[](),");
            std::string t = a == std::string::npos ? "" : cur.substr(a, b - a + 1);
            if (t.size() > best.size()) best = t;
            cur.clear();
        } else {
            cur += g.pattern[i];
        }
    }
    search_.text = best;
    search_.cursor = best.size();
    case_sensitive_ = true;
    whole_word_ = false;
    level_filter_ = g.level >= Level::Error ? 2 : 1;
    request_analysis();
}

void App::apply_keyword(const std::string& kw) {
    search_.text = kw;
    search_.cursor = kw.size();
    case_sensitive_ = false;
    level_filter_ = 0;
    request_analysis();
}

void App::open_dialog(bool folder) {
    if (win_ && win_->has_native_dialogs()) {
        const std::string p = win_->open_dialog(folder);
        if (!p.empty()) open({p});
        return;
    }
    browser_folder_mode_ = folder;
    std::string start;
    if (!paths_.empty()) {
        fs::path p = fs::u8path(paths_[0]);
        std::error_code ec;
        start = to_utf8(fs::is_directory(p, ec) ? p : p.parent_path());
    }
    if (start.empty()) {
        std::error_code ec;
        start = to_utf8(fs::current_path(ec));
    }
    show_browser(start);
}

bool App::frame(Canvas& canvas, const Input& in, int scale_percent) {
    c_ = &canvas;
    dirty_ = false;
    take_results();
    check_live();
    if (!notice_.empty() && std::chrono::steady_clock::now() - notice_at_ > std::chrono::seconds(8)) notice_.clear();
    ui_.begin(canvas, in, scale_percent);
    const Theme& t = ui_.t;
    canvas.clear(t.bg);

    // rerun 300ms after the last keystroke
    if (search_.text != requested_search_ && !paths_.empty()) {
        if (!search_pending_) {
            search_pending_ = true;
            search_edited_ = std::chrono::steady_clock::now();
        }
    }

    const int W = canvas.width(), H = canvas.height();
    ui_.block = browser_open_ || remote_open_;
    if (paths_.empty()) {
        draw_welcome({0, 0, W, H});
    } else {
        const Rect top{0, 0, W, ui_.sc(54)};
        const Rect status{0, H - ui_.sc(28), W, ui_.sc(28)};
        const int side_w = std::min(ui_.sc(310), W / 3);
        const Rect side{0, top.bottom(), side_w, status.y - top.bottom()};
        const Rect main{side.right(), top.bottom(), W - side.right(), status.y - top.bottom()};
        draw_topbar(top);
        draw_sidebar(side);
        const Rect toolbar{main.x, main.y, main.w, ui_.sc(56)};
        const Rect timeline{main.x, toolbar.bottom(), main.w, ui_.sc(54)};
        Rect list{main.x, timeline.bottom(), main.w, main.bottom() - timeline.bottom()};
        draw_toolbar(toolbar);
        draw_timeline(timeline);
        const auto* m = matches();
        if (selected_ >= 0 && m && selected_ < static_cast<int64_t>(m->size())) {
            const int dh = std::min(ui_.sc(200), list.h / 2);
            const Rect detail{list.x, list.bottom() - dh, list.w, dh};
            list.h -= dh;
            draw_list(list);
            draw_detail(detail);
        } else {
            draw_list(list);
        }
        draw_status(status);
    }
    ui_.block = false;
    if (browser_open_) draw_browser();
    if (remote_open_) draw_remote();
    handle_keys();
    ui_.end();

    if (search_pending_) {
        const double since = std::chrono::duration<double>(std::chrono::steady_clock::now() - search_edited_).count();
        if (since > 0.3) request_analysis();
    }
    return dirty_;
}

void App::handle_keys() {
    Input& in = ui_.in;
    if (in.key(static_cast<Key>('O'), kModCtrl)) open_dialog(false);
    if (in.key(static_cast<Key>('O'), kModCtrl | kModShift) || in.key(static_cast<Key>('D'), kModCtrl)) open_dialog(true);
    if (in.key(static_cast<Key>('L'), kModCtrl)) show_remote_dialog();
    if (remote_open_) {
        if (in.key(Key::Escape)) remote_open_ = false;
        return;
    }
    if (browser_open_) {
        if (in.key(Key::Escape)) browser_open_ = false;
        return;
    }
    if (in.key(Key::F5) && !paths_.empty()) request_analysis();
    if (in.key(static_cast<Key>('F'), kModCtrl)) {
        ui_.focus = make_id("search");
        search_.select_all = !search_.text.empty();
        dirty_ = true;
    }
    if (in.key(Key::Escape)) {
        if (ui_.focus == make_id("search") && !search_.text.empty()) {
            search_.text.clear();
            search_.cursor = 0;
            request_analysis();
        } else if (selected_ >= 0) {
            selected_ = -1;
        } else {
            ui_.focus = 0;
        }
        dirty_ = true;
    }
    const auto* m = matches();
    if (!m || m->empty()) return;
    const int64_t n = static_cast<int64_t>(m->size());
    int64_t sel = selected_;
    if (in.key(Key::Down)) sel = sel < 0 ? static_cast<int64_t>(scroll_) : sel + 1;
    if (in.key(Key::Up)) sel = sel < 0 ? static_cast<int64_t>(scroll_) : sel - 1;
    if (in.key(Key::PageDown)) sel = (sel < 0 ? static_cast<int64_t>(scroll_) : sel) + visible_rows_ - 1;
    if (in.key(Key::PageUp)) sel = (sel < 0 ? static_cast<int64_t>(scroll_) : sel) - (visible_rows_ - 1);
    if (in.key(Key::Home, kModCtrl) || (ui_.focus != make_id("search") && in.key(Key::Home))) sel = 0;
    if (in.key(Key::End, kModCtrl) || (ui_.focus != make_id("search") && in.key(Key::End))) sel = n - 1;
    if (sel != selected_) {
        selected_ = std::clamp<int64_t>(sel, 0, n - 1);
        scroll_to_row(selected_);
        dirty_ = true;
    }
    if (selected_ >= 0 && in.key(static_cast<Key>('C'), kModCtrl) && win_) {
        win_->set_clipboard(line_text((*m)[static_cast<size_t>(selected_)].offset));
    }
    if (in.key(static_cast<Key>('B'), kModCtrl)) toggle_bookmark();
    if (in.key(Key::F2)) jump_bookmark(+1);
    if (in.key(Key::F2, kModShift)) jump_bookmark(-1);
    if (in.key(static_cast<Key>('S'), kModCtrl)) export_lines();
}

void App::draw_welcome(const Rect& r) {
    Canvas& c = *c_;
    const Theme& t = ui_.t;
    const int cx = r.x + r.w / 2, cy = r.y + r.h / 2 - ui_.sc(40);
    {
        // dithered, otherwise you see bands
        const Color glow = mix(t.accent, t.accent2, 0.4f);
        const int gy = cy - ui_.sc(40), rad = ui_.sc(300);
        const Rect box = Rect{cx - rad, gy - rad, 2 * rad, 2 * rad}.intersect(r);
        for (int y = box.y; y < box.bottom(); ++y) {
            for (int x = box.x; x < box.right(); ++x) {
                const float dx = static_cast<float>(x - cx), dy = static_cast<float>(y - gy);
                const float d = std::sqrt(dx * dx + dy * dy) / rad;
                if (d >= 1) continue;
                const float a = (1 - d) * (1 - d) * 34.0f;
                const int dither = ((x * 7 + y * 13) & 15) - 8;
                const int cov = (static_cast<int>(a * 16) + dither) / 16;
                if (cov > 0) c.blend(x, y, glow, cov);
            }
        }
    }
    const int logo = ui_.sc(72);
    icons::logo(c, {cx - logo / 2, cy - ui_.sc(110), logo, logo});
    c.text_in(ui_.title(), {r.x, cy - ui_.sc(26), r.w, ui_.sc(30)}, "FastLog", t.text, 1);
    c.text_in(ui_.sans(), {r.x, cy + ui_.sc(6), r.w, ui_.sc(20)},
              "Find errors, warnings and anything else in log files of any size.", t.dim, 1);

    const int bw = ui_.sc(170), bh = ui_.sc(40), gap = ui_.sc(14);
    const Rect b1{cx - bw - gap - bw / 2, cy + ui_.sc(48), bw, bh};
    const Rect b2{cx - bw / 2, cy + ui_.sc(48), bw, bh};
    const Rect b3{cx + bw / 2 + gap, cy + ui_.sc(48), bw, bh};
    if (ui_.button(make_id("w-open"), b1, "Open file...", Ui::ButtonKind::Primary, icons::file)) open_dialog(false);
    if (ui_.button(make_id("w-folder"), b2, "Open folder...", Ui::ButtonKind::Normal, icons::folder)) open_dialog(true);
    if (ui_.button(make_id("w-remote"), b3, "From a server...", Ui::ButtonKind::Normal, icons::server)) show_remote_dialog();
    const std::string hint = win_ && win_->has_native_dialogs()
                                 ? "or drop log files here  \xC2\xB7  Ctrl+O  \xC2\xB7  Ctrl+D  \xC2\xB7  Ctrl+L"
                                 : "Ctrl+O  \xC2\xB7  Ctrl+D  \xC2\xB7  Ctrl+L  \xC2\xB7  or pass files on the command line";
    c.text_in(ui_.sans(), {r.x, b1.bottom() + ui_.sc(18), r.w, ui_.sc(20)}, hint, t.faint, 1);

    char info[160];
    std::snprintf(info, sizeof(info), "%u threads  \xC2\xB7  %s  \xC2\xB7  your logs are never uploaded anywhere",
                  pool_->size(), kernel_name());
    c.text_in(ui_.sans(), {r.x, r.bottom() - ui_.sc(40), r.w, ui_.sc(20)}, info, t.faint, 1);
}

void App::draw_topbar(const Rect& r) {
    Canvas& c = *c_;
    const Theme& t = ui_.t;
    c.fill_rect(r, t.panel);
    c.fill_rect({r.x, r.bottom() - 1, r.w, 1}, t.border);
    const int logo = ui_.sc(30);
    icons::logo(c, {r.x + ui_.sc(14), r.y + (r.h - logo) / 2, logo, logo});
    int x = r.x + ui_.sc(14) + logo + ui_.sc(10);
    x = c.text_in(ui_.title(), {x, r.y, ui_.sc(120), r.h}, "FastLog", t.text) + ui_.sc(18);

    const int bh = ui_.sc(32), by = r.y + (r.h - bh) / 2;
    int bx = r.right() - ui_.sc(14);
    const int rw = ui_.sc(36);
    bx -= rw;
    if (ui_.button(make_id("reload"), {bx, by, rw, bh}, "", Ui::ButtonKind::Ghost, icons::reload)) request_analysis();
    if (ui_.hovering({bx, by, rw, bh})) ui_.tooltip_text("Analyze again (F5)");
    // live mode
    bx -= rw + ui_.sc(6);
    {
        const Rect lr{bx, by, rw, bh};
        if (ui_.button(make_id("live"), lr, "", live_ ? Ui::ButtonKind::Primary : Ui::ButtonKind::Ghost, icons::live)) {
            toggle_live();
        }
        if (ui_.hovering(lr)) ui_.tooltip_text(live_ ? "Live mode is on: click to stop" : "Live mode: update when the file grows");
    }
    // export
    bx -= rw + ui_.sc(6);
    if (ui_.button(make_id("export"), {bx, by, rw, bh}, "", Ui::ButtonKind::Ghost, icons::save)) export_lines();
    if (ui_.hovering({bx, by, rw, bh})) ui_.tooltip_text("Save the shown lines to a file (Ctrl+S)");
    bx -= ui_.sc(130) + ui_.sc(8);
    if (ui_.button(make_id("open-folder"), {bx, by, ui_.sc(130), bh}, "Open folder", Ui::ButtonKind::Normal, icons::folder))
        open_dialog(true);
    bx -= ui_.sc(116) + ui_.sc(8);
    if (ui_.button(make_id("open-file"), {bx, by, ui_.sc(116), bh}, "Open file", Ui::ButtonKind::Normal, icons::file))
        open_dialog(false);
    bx -= rw + ui_.sc(8);
    if (ui_.button(make_id("open-remote"), {bx, by, rw, bh}, "", Ui::ButtonKind::Normal, icons::server)) show_remote_dialog();
    if (ui_.hovering({bx, by, rw, bh})) ui_.tooltip_text("Open a log from a server: HTTP, FTP, SFTP (Ctrl+L)");

    std::string shown;
    for (size_t i = 0; i < paths_.size(); ++i) shown += (i ? "  \xC2\xB7  " : "") + paths_[i];
    const int pw = bx - x - ui_.sc(16);
    if (pw > ui_.sc(40)) {
        const Rect pr{x, by, pw, bh};
        c.fill_round_rect(pr, ui_.sc(6), t.panel2);
        icons::folder(c, {pr.x + ui_.sc(10), pr.y + (bh - ui_.sc(14)) / 2, ui_.sc(14), ui_.sc(14)}, t.faint);
        c.text_in(ui_.sans(), {pr.x + ui_.sc(32), pr.y, pr.w - ui_.sc(40), bh}, shown, t.dim);
    }
}

void App::draw_status(const Rect& r) {
    Canvas& c = *c_;
    const Theme& t = ui_.t;
    c.fill_rect(r, t.panel);
    c.fill_rect({r.x, r.y, r.w, 1}, t.border);
    int x = r.x + ui_.sc(12);
    const bool busy = analyzing();
    if (busy) {
        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0_).count();
        icons::spinner(c, {x, r.y + (r.h - ui_.sc(14)) / 2, ui_.sc(14), ui_.sc(14)}, t.accent, secs);
        std::string what = "Analyzing\xE2\x80\xA6";
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (!downloading_.empty()) {
                what = "Copying " + downloading_ + "\xE2\x80\xA6";
                if (download_bytes_ > 0) what += "  " + fmt_bytes(download_bytes_);
            } else if (!remote_status_.empty()) {
                what = remote_status_ + "\xE2\x80\xA6";
                if (remote_total_ > 0) what += "  " + fmt_bytes(remote_done_) + " of " + fmt_bytes(remote_total_);
            }
        }
        x = c.text_in(ui_.sans(), {x + ui_.sc(20), r.y, ui_.sc(360), r.h}, what, t.text) + ui_.sc(16);
    }
    if (cur_) {
        char buf[256];
        const double gbs = cur_->seconds > 0 ? cur_->bytes / cur_->seconds / 1e9 : 0;
        char speed[48] = "";
        if (cur_->bytes >= (8u << 20)) std::snprintf(speed, sizeof(speed), "  \xC2\xB7  %.2f GB/s", gbs);
        std::string where = std::to_string(pool_->size()) + " threads  \xC2\xB7  " + kernel_name();
        for (const FileStats& f : cur_->files) {
            if (f.remote.empty()) continue;
            const size_t at = f.remote.find('@'), colon = f.remote.rfind(':');
            where = "analyzed on " + f.remote.substr(at == std::string::npos ? 0 : at + 1,
                                                     colon == std::string::npos ? std::string::npos : colon - (at + 1));
            break;
        }
        std::snprintf(buf, sizeof(buf), "%s in %zu file%s  \xC2\xB7  %.0f ms%s  \xC2\xB7  %s",
                      fmt_bytes(cur_->bytes).c_str(), cur_->files.size(), cur_->files.size() == 1 ? "" : "s",
                      cur_->seconds * 1000, speed, where.c_str());
        x = c.text_in(ui_.sans(), {x, r.y, r.w / 2, r.h}, buf, t.dim);
        if (!cur_->error.empty()) c.text_in(ui_.sans(), {x + ui_.sc(16), r.y, r.w / 3, r.h}, cur_->error, t.error);
    }
    const FileStats* f = current_file();
    if (!notice_.empty()) {
        c.text_in(ui_.sans(), {r.x, r.y, r.w - ui_.sc(12), r.h}, notice_, notice_error_ ? t.error : t.info, 2);
    } else if (live_) {
        c.text_in(ui_.sans(), {r.x, r.y, r.w - ui_.sc(12), r.h}, "Live", t.info, 2);
    } else if (f && f->ok() && f->insights.selected > f->insights.matches.size()) {
        const std::string s = "Showing the first " + fmt_num(f->insights.matches.size()) + " of " +
                              fmt_num(f->insights.selected) + " lines - narrow the search to see the rest";
        c.text_in(ui_.sans(), {r.x, r.y, r.w - ui_.sc(12), r.h}, s, t.warn, 2);
    }
}

void App::draw_sidebar(const Rect& r) {
    Canvas& c = *c_;
    const Theme& t = ui_.t;
    c.fill_rect(r, t.panel);
    c.fill_rect({r.right() - 1, r.y, 1, r.h}, t.border);
    if (ui_.hovering(r) && ui_.in.wheel != 0) {
        side_scroll_ -= ui_.in.wheel * ui_.sc(60);
        dirty_ = true;
    }
    side_scroll_ = std::clamp(side_scroll_, 0.0, std::max(0.0, static_cast<double>(side_content_h_ - r.h)));
    c.push_clip(r);
    const int pad = ui_.sc(16);
    const int x = r.x + pad, w = r.w - 2 * pad;
    int y = r.y + pad - static_cast<int>(side_scroll_);
    const int y_start = y;

    auto section = [&](const std::string& title) {
        y += ui_.sc(10);
        c.text_in(ui_.bold(), {x, y, w, ui_.sc(18)}, title, t.faint);
        y += ui_.sc(26);
    };

    if (!cur_) {
        if (analyzing()) {
            c.text_in(ui_.sans(), {x, y, w, ui_.sc(20)}, "Reading files\xE2\x80\xA6", t.dim);
        }
        c.pop_clip();
        return;
    }

    // files (folder mode)
    if (cur_->directory) {
        section("FILES  " + fmt_num(cur_->files.size()));
        const int rh = ui_.sc(28);
        const size_t shown = std::min<size_t>(cur_->files.size(), 200);
        for (size_t i = 0; i < shown; ++i) {
            const FileStats& f = cur_->files[i];
            const Rect row{x - ui_.sc(6), y, w + ui_.sc(12), rh};
            const bool sel = i == file_idx_;
            if (y + rh >= r.y && y < r.bottom()) {
                if (ui_.clicked(make_id("file", i), row)) {
                    file_idx_ = i;
                    selected_ = -1;
                    scroll_ = 0;
                    detail_row_ = -2;
                    dirty_ = true;
                }
                if (sel || ui_.hovering(row)) c.fill_round_rect(row, ui_.sc(6), sel ? t.selection : t.hover);
                icons::file(c, {x, y + (rh - ui_.sc(14)) / 2, ui_.sc(14), ui_.sc(14)}, f.ok() ? t.faint : t.error);
                int right = row.right() - ui_.sc(8);
                if (f.ok()) {
                    auto badge = [&](uint64_t v, Color col) {
                        if (!v) return;
                        const std::string s = short_count(v);
                        const int bw = ui_.sans().width(s) + ui_.sc(12);
                        const Rect b{right - bw, y + ui_.sc(5), bw, rh - ui_.sc(10)};
                        c.fill_round_rect(b, b.h / 2.0f, with_alpha(col, 50));
                        c.text_in(ui_.sans(), b, s, col, 1);
                        right = b.x - ui_.sc(4);
                    };
                    badge(f.insights.warnings(), t.warn);
                    badge(f.insights.errors(), t.error);
                }
                c.text_in(ui_.sans(), {x + ui_.sc(22), y, right - x - ui_.sc(26), rh}, f.filename, sel ? t.text : t.dim);
            }
            y += rh;
        }
        if (cur_->files.size() > shown) {
            c.text_in(ui_.sans(), {x, y, w, ui_.sc(22)}, "+ " + fmt_num(cur_->files.size() - shown) + " more", t.faint);
            y += ui_.sc(22);
        }
        y += ui_.sc(8);
        c.fill_rect({x, y, w, 1}, t.border);
        y += ui_.sc(8);
    }

    const FileStats* f = current_file();
    if (!f) {
        c.text_in(ui_.sans(), {x, y, w, ui_.sc(20)}, cur_->error.empty() ? "No text files found." : cur_->error,
                  cur_->error.empty() ? t.dim : t.error);
        c.pop_clip();
        return;
    }
    // file card
    c.text_in(ui_.bold(), {x, y, w, ui_.sc(20)}, f->filename, t.text);
    y += ui_.sc(22);
    if (!f->ok()) {
        c.text_in(ui_.sans(), {x, y, w, ui_.sc(20)}, f->error_message, t.error);
        c.pop_clip();
        return;
    }
    const inspect::Result& r_in = f->insights;
    c.text_in(ui_.sans(), {x, y, w, ui_.sc(18)}, fmt_bytes(f->total_bytes) + "  \xC2\xB7  " + fmt_num(f->stats.lines) + " lines",
              t.dim);
    y += ui_.sc(19);
    c.text_in(ui_.sans(), {x, y, w, ui_.sc(18)}, f->encoding_str() + "  \xC2\xB7  " + f->line_ending_str(), t.faint);
    y += ui_.sc(28);

    // tiles
    {
        const int gap = ui_.sc(10), th = ui_.sc(66), tw = (w - gap) / 2;
        auto tile = [&](const Rect& tr, const char* label, uint64_t v, Color col, int filter, bool warn_icon) {
            const bool over = ui_.hovering(tr);
            const bool on = level_filter_ == filter && search_.text.empty();
            c.fill_round_rect(tr, ui_.sc(10), on ? mix(col, t.panel, 0.82f) : over ? t.raised : t.panel2);
            c.stroke_round_rect(tr, ui_.sc(10), 1.0f, on ? mix(col, t.panel, 0.4f) : t.border);
            const int isz = ui_.sc(14);
            if (warn_icon) icons::warning(c, {tr.x + ui_.sc(12), tr.y + ui_.sc(12), isz, isz}, col);
            else icons::error(c, {tr.x + ui_.sc(12), tr.y + ui_.sc(12), isz, isz}, col);
            c.text_in(ui_.sans(), {tr.x + ui_.sc(32), tr.y + ui_.sc(9), tr.w - ui_.sc(36), ui_.sc(20)}, label, t.dim);
            c.text_in(ui_.title(), {tr.x + ui_.sc(12), tr.y + ui_.sc(32), tr.w - ui_.sc(20), ui_.sc(26)}, short_count(v),
                      v ? col : t.faint);
            if (over) ui_.cursor = Cursor::Hand;
            if (ui_.clicked(make_id(label), tr)) {
                search_.text.clear();
                search_.cursor = 0;
                level_filter_ = on ? 0 : filter;
                request_analysis();
            }
        };
        tile({x, y, tw, th}, "Errors", r_in.errors(), t.error, 2, false);
        tile({x + tw + gap, y, tw, th}, "Warnings", r_in.warnings(), t.warn, 1, true);
        y += th + ui_.sc(8);
    }

    // levels
    section("LEVELS");
    {
        const Level order[] = {Level::Fatal, Level::Error, Level::Warning, Level::Info, Level::Debug, Level::Trace, Level::None};
        uint64_t total = std::max<uint64_t>(1, r_in.lines);
        for (Level l : order) {
            const uint64_t v = r_in.level_lines[static_cast<int>(l)];
            if (v == 0 && l != Level::Error && l != Level::Warning && l != Level::Info) continue;
            const Color col = level_color(l);
            c.fill_circle(x + ui_.sc(4.5f), y + ui_.sc(9), ui_.sc(4), col);
            c.text_in(ui_.sans(), {x + ui_.sc(16), y, ui_.sc(100), ui_.sc(18)}, l == Level::None ? "no level" : inspect::level_name(l),
                      t.dim);
            c.text_in(ui_.sans(), {x, y, w, ui_.sc(18)}, fmt_num(v), v ? t.text : t.faint, 2);
            const int bw = std::max(v ? 2 : 0, static_cast<int>(w * (static_cast<double>(v) / total)));
            c.fill_round_rect({x, y + ui_.sc(20), w, ui_.sc(3)}, ui_.sc(1.5f), t.panel2);
            if (bw) c.fill_round_rect({x, y + ui_.sc(20), bw, ui_.sc(3)}, ui_.sc(1.5f), col);
            y += ui_.sc(30);
        }
        const double pct = 100.0 * r_in.lines_with_level_field / static_cast<double>(total);
        char buf[96];
        std::snprintf(buf, sizeof(buf), "%.0f%% of lines have a level field", pct);
        c.text_in(ui_.sans(), {x, y, w, ui_.sc(16)}, buf, t.faint);
        y += ui_.sc(22);
    }

    // bookmarks
    {
        auto& bm = bookmarks();
        if (!bm.empty()) {
            section("BOOKMARKS  " + fmt_num(bm.size()));
            const int rh = ui_.sc(26);
            uint64_t remove = 0;
            std::pair<uint64_t, uint64_t> go{0, 0};
            for (const auto& [line, off] : bm) {
                const Rect row{x - ui_.sc(6), y, w + ui_.sc(12), rh};
                if (y + rh >= r.y && y < r.bottom()) {
                    const bool over = ui_.hovering(row);
                    if (over) {
                        c.fill_round_rect(row, ui_.sc(6), t.hover);
                        ui_.cursor = Cursor::Hand;
                        ui_.tooltip_text("Click: go to the line  \xC2\xB7  right click: remove the bookmark");
                    }
                    if (over && ui_.in.right_pressed) remove = line;
                    else if (ui_.clicked(make_id("bm", line), row)) go = {line, off};
                    const int bs = ui_.sc(12);
                    icons::bookmark(c, {x, y + (rh - bs) / 2, bs, bs}, t.accent);
                    const std::string num = fmt_num(line);
                    const int nw = ui_.mono().width(num);
                    c.text_in(ui_.mono(), {x + ui_.sc(18), y, nw + ui_.sc(4), rh}, num, t.dim);
                    c.text_in(ui_.mono(), {x + ui_.sc(26) + nw, y, w - nw - ui_.sc(26), rh}, line_text(off), t.faint);
                }
                y += rh;
            }
            if (remove) {
                bm.erase(remove);
                dirty_ = true;
            } else if (go.first) {
                go_to_line(go.first, go.second);
            }
            y += ui_.sc(6);
        }
    }

    // top issues
    if (!r_in.groups.empty()) {
        section("TOP ISSUES");
        const size_t n = std::min<size_t>(r_in.groups.size(), 12);
        for (size_t i = 0; i < n; ++i) {
            const inspect::Group& g = r_in.groups[i];
            const int rh = ui_.sc(46);
            const Rect row{x - ui_.sc(6), y, w + ui_.sc(12), rh};
            if (y + rh >= r.y && y < r.bottom()) {
                const bool over = ui_.hovering(row);
                if (over) {
                    c.fill_round_rect(row, ui_.sc(6), t.hover);
                    ui_.tooltip_text(g.pattern.size() > 90 ? g.pattern.substr(0, 90) + "\xE2\x80\xA6" : g.pattern);
                    ui_.cursor = Cursor::Hand;
                }
                if (ui_.clicked(make_id("group", i), row)) apply_group(g);
                const Color col = level_color(g.level);
                const std::string cnt = short_count(g.count);
                const int bw = ui_.sans().width(cnt) + ui_.sc(14);
                const Rect b{x, y + ui_.sc(5), bw, ui_.sc(18)};
                c.fill_round_rect(b, b.h / 2.0f, with_alpha(col, 50));
                c.text_in(ui_.sans(), b, cnt, col, 1);
                c.text_in(ui_.sans(), {b.right() + ui_.sc(8), y + ui_.sc(5), w - bw - ui_.sc(8), ui_.sc(18)},
                          std::string(inspect::level_name(g.level)) + "  \xC2\xB7  line " + fmt_num(g.first_line), t.faint);
                c.text_in(ui_.mono(), {x, y + ui_.sc(25), w, ui_.sc(18)}, g.pattern, t.dim);
            }
            y += rh + ui_.sc(4);
        }
    }

    // keywords
    std::vector<std::pair<uint64_t, int>> kws;
    for (int i = 0; i < inspect::kKeywordCount; ++i) {
        if (r_in.keyword_lines[i]) kws.push_back({r_in.keyword_lines[i], i});
    }
    std::sort(kws.rbegin(), kws.rend());
    if (!kws.empty()) {
        section("KEYWORDS");
        int cx = x;
        const int ch = ui_.sc(26);
        for (const auto& [v, i] : kws) {
            const std::string label = std::string(inspect::kKeywords[i].text) + "  " + short_count(v);
            const int cw = ui_.sans().width(label) + ui_.sc(22);
            if (cx + cw > x + w) {
                cx = x;
                y += ch + ui_.sc(6);
            }
            const Color dot = inspect::kKeywords[i].kind == inspect::KeywordKind::Error ? t.error : t.warn;
            if (ui_.chip(make_id("kw", static_cast<uint64_t>(i)), {cx, y, cw, ch}, label,
                         search_.text == inspect::kKeywords[i].text, dot)) {
                apply_keyword(inspect::kKeywords[i].text);
            }
            cx += cw + ui_.sc(6);
        }
        y += ch + ui_.sc(10);
    }
    side_content_h_ = y - y_start + pad + static_cast<int>(0);
    c.pop_clip();
}

void App::draw_toolbar(const Rect& r) {
    Canvas& c = *c_;
    const Theme& t = ui_.t;
    c.fill_rect(r, t.bg);
    const int h = ui_.sc(36), y = r.y + (r.h - h) / 2;
    int right = r.right() - ui_.sc(14);

    struct ChipDef {
        const char* label;
        const char* short_label;
        int filter;
        Color dot;
    };
    ChipDef chips[] = {{"Errors", "Err", 2, t.error}, {"Warnings +", "Warn +", 1, t.warn}, {"All lines", "All", 0, 0}};
    // narrow window: short labels so the search field doesn't get squashed
    int need = ui_.sc(14 + 10 + 36 + 6 + 36 + 6 + 36 + 12 + 14 + 260);
    for (const ChipDef& d : chips) need += ui_.sans().width(d.label) + ui_.sc(d.dot ? 42 : 32);
    if (need > r.w) {
        for (ChipDef& d : chips) d.label = d.short_label;
    }
    for (const ChipDef& d : chips) {
        const int cw = ui_.sans().width(d.label) + ui_.sc(d.dot ? 36 : 26);
        right -= cw;
        if (ui_.chip(make_id("lvl", static_cast<uint64_t>(d.filter)), {right, y + ui_.sc(2), cw, h - ui_.sc(4)}, d.label,
                     level_filter_ == d.filter, d.dot)) {
            if (level_filter_ != d.filter) {
                level_filter_ = d.filter;
                request_analysis();
            }
        }
        right -= ui_.sc(6);
    }
    right -= ui_.sc(10);

    const int tw = ui_.sc(36);
    right -= tw;
    if (ui_.chip(make_id("word"), {right, y + ui_.sc(2), tw, h - ui_.sc(4)}, "W", whole_word_)) {
        whole_word_ = !whole_word_;
        if (!search_.text.empty()) request_analysis();
    }
    if (ui_.hovering({right, y, tw, h})) ui_.tooltip_text("Whole words only");
    right -= tw + ui_.sc(6);
    if (ui_.chip(make_id("case"), {right, y + ui_.sc(2), tw, h - ui_.sc(4)}, "Aa", case_sensitive_)) {
        case_sensitive_ = !case_sensitive_;
        if (!search_.text.empty()) request_analysis();
    }
    if (ui_.hovering({right, y, tw, h})) ui_.tooltip_text("Match case");
    right -= tw + ui_.sc(6);
    if (ui_.chip(make_id("regex"), {right, y + ui_.sc(2), tw, h - ui_.sc(4)}, ".*", regex_)) {
        regex_ = !regex_;
        if (!search_.text.empty()) request_analysis();
        else search_error_.clear();
    }
    if (ui_.hovering({right, y, tw, h})) ui_.tooltip_text("Regular expression, e.g.  timeout after \\d+ ms");
    right -= ui_.sc(12);

    const Rect field{r.x + ui_.sc(14), y, right - r.x - ui_.sc(14), h};
    const std::string before = search_.text;
    const char* placeholder = regex_ ? "Regular expression (Ctrl+F)  \xE2\x80\x94  e.g. user=\\w+ .*denied"
                                     : "Search (Ctrl+F)  \xE2\x80\x94  e.g. timeout db   \"disk full\"   -debug   a | b   status>=500";
    if (ui_.text_field(make_id("search"), field, search_, placeholder, icons::search)) {
        request_analysis();
    }
    if (search_.text != before) dirty_ = true;
}

// timeline

void App::draw_timeline(const Rect& r) {
    Canvas& c = *c_;
    const Theme& t = ui_.t;
    const FileStats* f = current_file();
    const Rect area{r.x + ui_.sc(14), r.y + ui_.sc(4), r.w - ui_.sc(28), r.h - ui_.sc(12)};
    c.fill_round_rect(area, ui_.sc(6), t.panel);
    if (!f || !f->ok() || f->total_bytes == 0) return;
    const inspect::Result& res = f->insights;
    const auto* m = matches();
    const Font& small = ui_.sans();
    const int label_h = small.line_height();
    Rect bars = area.inset(ui_.sc(6), ui_.sc(4));
    bars.h -= label_h;
    auto labels = [&](const std::string& left, const std::string& right) {
        const int y = bars.bottom();
        c.text_in(small, {bars.x, y, bars.w / 2, label_h}, left, t.faint);
        c.text_in(small, {bars.x + bars.w / 2, y, bars.w / 2, label_h}, right, t.faint, 2);
    };

    // sqrt scale so small clusters don't disappear next to a big one
    auto column = [&](int x0, int x1, uint64_t e, uint64_t w, uint64_t peak) {
        if (!e && !w) return;
        const int hw = static_cast<int>(bars.h * std::sqrt(static_cast<double>(e + w) / peak));
        const int he = static_cast<int>(hw * (static_cast<double>(e) / (e + w)));
        const int hmin = std::max(hw, ui_.sc(2));
        c.fill_rect({x0, bars.bottom() - hmin, std::max(1, x1 - x0), hmin - he}, with_alpha(t.warn, 200));
        if (he) c.fill_rect({x0, bars.bottom() - he, std::max(1, x1 - x0), he}, t.error);
    };
    auto view_marker = [&](double fa, double fb) {
        const int x0 = bars.x + static_cast<int>(std::clamp(fa, 0.0, 1.0) * bars.w);
        const int x1 = std::max(x0 + ui_.sc(2), bars.x + static_cast<int>(std::clamp(fb, 0.0, 1.0) * bars.w));
        const int h = bars.bottom() - area.y;
        c.fill_rect({x0, area.y, x1 - x0, h}, with_alpha(t.accent, 40));
        c.fill_rect({x0, area.y, std::max(1, ui_.sc(1.5f)), h}, t.accent);
    };
    auto jump_to_row = [&](int64_t row) {
        row = std::clamp<int64_t>(row, 0, static_cast<int64_t>(m->size()) - 1);
        selected_ = row;
        scroll_ = std::max(0.0, static_cast<double>(row - visible_rows_ / 3));
        dirty_ = true;
    };
    const double frac = std::clamp((ui_.in.mx - bars.x) / static_cast<double>(std::max(1, bars.w)), 0.0, 1.0);

    const int64_t unit = std::max<int64_t>(res.time_unit, 1);
    const bool by_time = res.time_first != inspect::kNoTime && res.time_last > res.time_first && !res.time_counts.empty() &&
                         (res.time_last - res.time_first) / unit >= 10;
    if (by_time) {
        // time axis
        const double span = static_cast<double>(res.time_last - res.time_first) + 1;
        const int64_t buckets = (res.time_last - res.time_first) / unit + 1;
        const int cols = static_cast<int>(std::clamp<int64_t>(std::min<int64_t>(bars.w / std::max(1, ui_.sc(3)), buckets), 10, 240));
        std::vector<uint64_t> ce(static_cast<size_t>(cols)), cw(static_cast<size_t>(cols));
        for (const auto& tc : res.time_counts) {
            const int k = std::clamp(static_cast<int>((std::max(tc.t, res.time_first) - res.time_first) / span * cols), 0, cols - 1);
            ce[static_cast<size_t>(k)] += tc.errors;
            cw[static_cast<size_t>(k)] += tc.warnings;
        }
        uint64_t peak = 1;
        for (int k = 0; k < cols; ++k) peak = std::max<uint64_t>(peak, ce[static_cast<size_t>(k)] + cw[static_cast<size_t>(k)]);
        const double colw = bars.w / static_cast<double>(cols);
        for (int k = 0; k < cols; ++k) {
            column(bars.x + static_cast<int>(k * colw), bars.x + static_cast<int>((k + 1) * colw) - 1, ce[static_cast<size_t>(k)],
                   cw[static_cast<size_t>(k)], peak);
        }
        labels(inspect::format_time(res.time_first), inspect::format_time(res.time_last));
        // own time or the next row that has one
        auto row_time = [&](size_t i) -> int64_t {
            for (size_t k = i; k < m->size() && k < i + 64; ++k) {
                if ((*m)[k].time != inspect::kNoTime) return (*m)[k].time;
            }
            return inspect::kNoTime;
        };
        if (m && !m->empty()) {
            const size_t ra = std::min(m->size() - 1, static_cast<size_t>(scroll_));
            const size_t rb = std::min(m->size() - 1, static_cast<size_t>(scroll_) + visible_rows_);
            const int64_t ta = row_time(ra), tb = row_time(rb);
            if (ta != inspect::kNoTime && tb != inspect::kNoTime) {
                view_marker((ta - res.time_first) / span, (tb - res.time_first) / span);
            }
        }
        auto x_time = [&](int x) {
            const double fx = std::clamp((x - bars.x) / static_cast<double>(std::max(1, bars.w)), 0.0, 1.0);
            return res.time_first + static_cast<int64_t>(span * fx);
        };
        auto time_x = [&](int64_t tm) {
            return bars.x + static_cast<int>(std::clamp((tm - res.time_first) / span, 0.0, 1.0) * bars.w);
        };
        if (range_since_ != inspect::kNoTime || range_until_ != inspect::kNoTime) {
            const int x0 = range_since_ != inspect::kNoTime ? time_x(range_since_) : bars.x;
            const int x1 = range_until_ != inspect::kNoTime ? time_x(range_until_) : bars.right();
            c.fill_rect({area.x, area.y, x0 - area.x, bars.bottom() - area.y}, with_alpha(t.bg, 150));
            c.fill_rect({x1, area.y, area.right() - x1, bars.bottom() - area.y}, with_alpha(t.bg, 150));
            c.fill_rect({x0, area.y, 1, bars.bottom() - area.y}, t.accent);
            c.fill_rect({x1, area.y, 1, bars.bottom() - area.y}, t.accent);
        }
        // click = jump, drag = filter to that range
        if (ui_.hovering(area) && ui_.in.pressed && !ui_.block) {
            timeline_drag_ = true;
            timeline_drag_x_ = ui_.in.mx;
        }
        const bool dragged = timeline_drag_ && std::abs(ui_.in.mx - timeline_drag_x_) > ui_.sc(6);
        if (dragged) {
            const int x0 = std::clamp(std::min(timeline_drag_x_, ui_.in.mx), bars.x, bars.right());
            const int x1 = std::clamp(std::max(timeline_drag_x_, ui_.in.mx), bars.x, bars.right());
            c.fill_rect({x0, area.y, x1 - x0, bars.bottom() - area.y}, with_alpha(t.accent, 60));
            ui_.tooltip_text(inspect::format_time(x_time(x0)) + "  \xE2\x80\x93  " + inspect::format_time(x_time(x1)) +
                             "  \xC2\xB7  release to show only these lines");
        } else if (ui_.hovering(area)) {
            ui_.cursor = Cursor::Hand;
            const int k = std::clamp(static_cast<int>(frac * cols), 0, cols - 1);
            const int64_t at = res.time_first + static_cast<int64_t>(span * k / cols);
            std::string tip = inspect::format_time(at) + "  \xC2\xB7  " + fmt_num(ce[static_cast<size_t>(k)]) + " errors, " +
                              fmt_num(cw[static_cast<size_t>(k)]) + " warnings  \xC2\xB7  click to jump, drag to pick a time range";
            ui_.tooltip_text(tip);
        }
        bool jump = false;
        if (timeline_drag_ && ui_.in.released) {
            timeline_drag_ = false;
            if (dragged) {
                range_since_ = x_time(std::min(timeline_drag_x_, ui_.in.mx));
                range_until_ = x_time(std::max(timeline_drag_x_, ui_.in.mx));
                request_analysis();
                return;
            }
            jump = ui_.hovering(area);
        }
        if (!ui_.in.down && !ui_.in.released) timeline_drag_ = false;
        if (jump && m && !m->empty()) {
            const int64_t at = res.time_first + static_cast<int64_t>(span * frac);
            size_t row = m->size() - 1;
            for (size_t i = 0; i < m->size(); ++i) {
                if ((*m)[i].time != inspect::kNoTime && (*m)[i].time >= at) {
                    row = i;
                    break;
                }
            }
            jump_to_row(static_cast<int64_t>(row));
        }
        return;
    }

    // position in file
    labels("start of file", "end of file");
    uint64_t peak = 1;
    const inspect::PositionHistogram h = inspect::position_histogram(res, f->total_bytes);
    for (int i = 0; i < inspect::kHistogramBuckets; ++i) peak = std::max<uint64_t>(peak, h.errors[i] + h.warnings[i]);
    const double bw = bars.w / static_cast<double>(inspect::kHistogramBuckets);
    for (int i = 0; i < inspect::kHistogramBuckets; ++i) {
        column(bars.x + static_cast<int>(i * bw), bars.x + static_cast<int>((i + 1) * bw) - 1, h.errors[i],
               h.warnings[i], peak);
    }
    if (m && !m->empty()) {
        const size_t a = std::min(m->size() - 1, static_cast<size_t>(scroll_));
        const size_t b = std::min(m->size() - 1, static_cast<size_t>(scroll_) + visible_rows_);
        view_marker(static_cast<double>((*m)[a].offset) / f->total_bytes, static_cast<double>((*m)[b].offset) / f->total_bytes);
    }
    if (ui_.hovering(area)) {
        ui_.cursor = Cursor::Hand;
        ui_.tooltip_text("Errors (red) and warnings (yellow) from the start to the end of the file - click to jump there");
    }
    if (ui_.clicked(make_id("timeline"), area) && m && !m->empty()) {
        const uint64_t off = static_cast<uint64_t>(frac * f->total_bytes);
        auto it = std::lower_bound(m->begin(), m->end(), off,
                                   [](const inspect::Match& mm, uint64_t o) { return mm.offset < o; });
        jump_to_row(static_cast<int64_t>(it - m->begin()));
    }
}

// line list

void App::draw_list(const Rect& r) {
    Canvas& c = *c_;
    const Theme& t = ui_.t;
    const FileStats* f = current_file();
    const auto* m = matches();
    const Font& mono = ui_.mono();
    const int rh = mono.line_height() + ui_.sc(7);
    const Rect panel{r.x + ui_.sc(14), r.y, r.w - ui_.sc(28), r.h - ui_.sc(10)};
    c.fill_round_rect(panel, ui_.sc(8), t.panel);
    c.stroke_round_rect(panel, ui_.sc(8), 1.0f, t.border);

    if (!f || !m) {
        if (analyzing()) {
            const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0_).count();
            const int s = ui_.sc(28);
            icons::spinner(c, {panel.x + (panel.w - s) / 2, panel.y + panel.h / 2 - s, s, s}, t.accent, secs);
            c.text_in(ui_.sans(), {panel.x, panel.y + panel.h / 2 + ui_.sc(8), panel.w, ui_.sc(20)}, "Analyzing\xE2\x80\xA6", t.dim, 1);
        } else if (f && !f->ok()) {
            c.text_in(ui_.sans(), {panel.x, panel.y, panel.w, panel.h}, "Cannot read this file: " + f->error_message, t.error, 1);
        } else if (cur_) {
            const std::string msg = !cur_->error.empty() ? cur_->error : "There is nothing to show here.";
            c.text_in(ui_.bold(), {panel.x, panel.y + panel.h / 2 - ui_.sc(24), panel.w, ui_.sc(22)}, msg,
                      cur_->error.empty() ? t.dim : t.error, 1);
            c.text_in(ui_.sans(), {panel.x, panel.y + panel.h / 2 + ui_.sc(2), panel.w, ui_.sc(20)},
                      cur_->directory ? "The folder has no text files FastLog can read." : "Open another file or folder.",
                      t.faint, 1);
        }
        return;
    }

    const int gutter = mono.char_width() * std::max<int>(6, static_cast<int>(std::to_string(f->stats.lines).size())) + ui_.sc(16);
    const int pill_w = ui_.sc(58);
    const Rect head{panel.x, panel.y, panel.w, ui_.sc(30)};
    c.fill_rect({head.x + 1, head.bottom() - 1, head.w - 2, 1}, t.border);
    const Font& small = ui_.bold();
    c.text_in(small, {head.x, head.y, gutter - ui_.sc(8), head.h}, "LINE", t.faint, 2);
    c.text_in(small, {head.x + gutter + ui_.sc(8), head.y, pill_w, head.h}, "LEVEL", t.faint);
    // what the results ARE, not what's being typed
    const inspect::Options& shown = cur_->options;
    const Rect what_r{head.x + gutter + pill_w + ui_.sc(20), head.y, head.w - gutter - pill_w - ui_.sc(40), head.h};
    if (!search_error_.empty()) {
        c.text_in(small, what_r, "Regular expression: " + search_error_, t.error);
    } else {
        std::string what = fmt_num(f->insights.selected) + (f->insights.selected == 1 ? " line" : " lines");
        if (!shown.regex.empty()) what += " matching /" + shown.regex[0] + "/";
        int x = c.text_in(small, what_r, what, t.faint);
        std::string remove_text;
        bool remove = false;
        if (shown.regex.empty() && !requested_search_.empty()) {
            inspect::Options scratch;
            const inspect::ParsedSearch ps = inspect::parse_search(requested_search_, scratch);
            const int ch = head.h - ui_.sc(10);
            for (size_t k = 0; k < ps.terms.size() && x < what_r.right() - ui_.sc(60); ++k) {
                const inspect::SearchTerm& term = ps.terms[k];
                if (k > 0 && term.kind == inspect::SearchTerm::Kind::Any && ps.terms[k - 1].kind == term.kind &&
                    ps.terms[k - 1].group == term.group) {
                    x = c.text_in(ui_.sans(), {x + ui_.sc(6), head.y, ui_.sc(24), head.h}, "or", t.faint);
                }
                const bool inactive = term.kind == inspect::SearchTerm::Kind::Any && term.group > 0;
                const std::string label = inspect::term_label(term);
                const int w = std::min(ui_.sans().width(label) + ui_.sc(16), what_r.right() - x - ui_.sc(8));
                const Rect chip{x + ui_.sc(8), head.y + ui_.sc(5), w, ch};
                const bool hot = ui_.hovering(chip);
                c.fill_round_rect(chip, ui_.sc(6), hot ? t.hover : t.panel2);
                c.stroke_round_rect(chip, ui_.sc(6), 1.0f,
                                    term.kind == inspect::SearchTerm::Kind::Not ? with_alpha(t.error, 140) : t.border);
                c.text_in(ui_.sans(), chip, label,
                          inactive ? t.faint : term.kind == inspect::SearchTerm::Kind::Not ? t.error : t.text, 1);
                if (hot) ui_.tooltip_text("Click to remove this from the search");
                if (ui_.clicked(make_id("term", k), chip)) {
                    std::vector<inspect::SearchTerm> rest = ps.terms;
                    rest.erase(rest.begin() + static_cast<long>(k));
                    remove_text = inspect::join_search(rest);
                    remove = true;
                }
                x = chip.right();
            }
            if (!ps.error.empty()) x = c.text_in(small, {x + ui_.sc(10), head.y, what_r.right() - x, head.h}, ps.error, t.error);
        }
        std::string level;
        if (shown.min_level == Level::Warning) level = "warnings and errors";
        if (shown.min_level == Level::Error) level = "errors only";
        if (!level.empty()) x = c.text_in(small, {x + ui_.sc(10), head.y, std::max(0, what_r.right() - x), head.h}, level, t.faint);
        if (range_since_ != inspect::kNoTime || range_until_ != inspect::kNoTime) {
            const std::string label = inspect::format_time(range_since_) + " \xE2\x80\x93 " + inspect::format_time(range_until_) + "  \xC3\x97";
            const int w = std::min(ui_.sans().width(label) + ui_.sc(16), std::max(0, what_r.right() - x - ui_.sc(10)));
            const Rect chip{x + ui_.sc(10), head.y + ui_.sc(5), w, head.h - ui_.sc(10)};
            const bool hot = ui_.hovering(chip);
            c.fill_round_rect(chip, ui_.sc(6), hot ? t.hover : with_alpha(t.accent, 40));
            c.stroke_round_rect(chip, ui_.sc(6), 1.0f, t.accent);
            c.text_in(ui_.sans(), chip, label, t.text, 1);
            if (hot) ui_.tooltip_text("Time range from the timeline - click to show all times again");
            if (ui_.clicked(make_id("range-chip"), chip)) {
                range_since_ = range_until_ = inspect::kNoTime;
                request_analysis();
            }
        }
        if (remove) {
            search_.text = remove_text;
            search_.cursor = search_.text.size();
            request_analysis();
        }
    }

    const Rect body{panel.x + 1, head.bottom(), panel.w - 2 - ui_.sc(12), panel.bottom() - head.bottom() - 1};
    const Rect track{body.right(), body.y + ui_.sc(4), ui_.sc(12), body.h - ui_.sc(8)};
    visible_rows_ = std::max(1, body.h / rh);
    const int64_t n = static_cast<int64_t>(m->size());

    if (n == 0) {
        const bool busy = analyzing();
        c.text_in(ui_.sans(), {body.x, body.y + body.h / 2 - ui_.sc(30), body.w, ui_.sc(22)},
                  busy ? "Searching\xE2\x80\xA6" : "No lines match.", t.dim, 1);
        if (!busy) {
            c.text_in(ui_.sans(), {body.x, body.y + body.h / 2 - ui_.sc(6), body.w, ui_.sc(20)},
                      level_filter_ ? "Try \"All lines\", or a different search." : "Try a different search.", t.faint, 1);
        }
        return;
    }

    if (ui_.hovering(body) && ui_.in.wheel != 0) {
        scroll_ -= ui_.in.wheel * 3;
        dirty_ = true;
    }
    if (want_scroll_to_selection_ && selected_ >= 0) {
        scroll_ = std::max(0.0, static_cast<double>(selected_ - visible_rows_ / 3));
        want_scroll_to_selection_ = false;
    }
    scroll_ = std::clamp(scroll_, 0.0, std::max(0.0, static_cast<double>(n - visible_rows_)));
    // scrollbar marks: errors red, warnings yellow (only with all lines), bookmarks blue
    if (n > visible_rows_ && track.h > 0) {
        const auto& bms = bookmarks();
        if (marks_of_ != m || marks_rows_ != static_cast<size_t>(n) || marks_h_ != track.h || marks_bookmarks_ != bms.size()) {
            marks_of_ = m;
            marks_rows_ = static_cast<size_t>(n);
            marks_h_ = track.h;
            marks_bookmarks_ = bms.size();
            scroll_marks_.assign(static_cast<size_t>(track.h), 0);
            const double per = static_cast<double>(track.h) / static_cast<double>(n);
            for (size_t i = 0; i < m->size(); ++i) {
                const Level lv = (*m)[i].level;
                if (lv < Level::Warning || ((*m)[i].flags & inspect::kMatchContinuation)) continue;
                uint8_t& px = scroll_marks_[std::min(scroll_marks_.size() - 1, static_cast<size_t>(i * per))];
                px = std::max<uint8_t>(px, lv >= Level::Error ? 2 : 1);
            }
            for (const auto& [line, off] : bms) {
                auto it = std::lower_bound(m->begin(), m->end(), line,
                                           [](const inspect::Match& mm, uint64_t l) { return mm.line < l; });
                if (it == m->end() || it->line != line) continue;
                scroll_marks_[std::min(scroll_marks_.size() - 1, static_cast<size_t>((it - m->begin()) * per))] = 3;
            }
        }
        const bool warnings = level_filter_ == 0;
        for (int py = 0; py < track.h; ++py) {
            const uint8_t k = scroll_marks_[static_cast<size_t>(py)];
            if (!k || (k == 1 && !warnings) || (k == 2 && level_filter_ == 2)) continue;
            const Color col = k == 3 ? t.accent : k == 2 ? t.error : t.warn;
            c.fill_rect({track.x - ui_.sc(3), track.y + py, ui_.sc(4), std::max(1, ui_.sc(2))}, with_alpha(col, 220));
        }
    }
    ui_.scrollbar(make_id("list-scroll"), track, scroll_, static_cast<double>(n), static_cast<double>(visible_rows_));

    c.push_clip(body);
    const int64_t first = static_cast<int64_t>(scroll_);
    prefetch_rows(first - 100, first + visible_rows_ + 200);
    const auto& marks = bookmarks();
    for (int64_t row = first; row < std::min(n, first + visible_rows_ + 1); ++row) {
        const inspect::Match& mt = (*m)[static_cast<size_t>(row)];
        const int y = body.y + static_cast<int>(row - first) * rh;
        const Rect rr{body.x, y, body.w, rh};
        const bool sel = row == selected_;
        const bool over = ui_.hovering(rr);
        if (sel) c.fill_rect(rr, t.selection);
        else if (over) c.fill_rect(rr, t.hover);
        else if (mt.level >= Level::Error) c.fill_rect(rr, with_alpha(t.error, 14));
        if (sel) c.fill_rect({rr.x, rr.y, ui_.sc(3), rr.h}, t.accent);
        if (ui_.clicked(make_id("row", static_cast<uint64_t>(row)), rr)) {
            selected_ = row;
            ui_.focus = 0;
            dirty_ = true;
        }
        if (marks.count(mt.line)) {
            const int bs = ui_.sc(12);
            icons::bookmark(c, {rr.x + ui_.sc(6), y + (rh - bs) / 2, bs, bs}, t.accent);
        }
        c.text_in(mono, {rr.x, y, gutter - ui_.sc(8), rh}, std::to_string(mt.line), sel ? t.dim : t.faint, 2);
        if (mt.level != Level::None) {
            const Color col = level_color(mt.level);
            const Rect pill{rr.x + gutter + ui_.sc(8), y + (rh - ui_.sc(17)) / 2, pill_w - ui_.sc(4), ui_.sc(17)};
            c.fill_round_rect(pill, ui_.sc(4), with_alpha(col, 45));
            c.text_in(ui_.sans(), pill, inspect::level_name(mt.level), col, 1);
        }
        const std::string& text = line_text(mt.offset);
        const int tx = rr.x + gutter + pill_w + ui_.sc(20);
        const int baseline = y + (rh - (mono.ascent() + mono.descent())) / 2 + mono.ascent();
        const int text_right = rr.right() - ui_.sc(8);
        if (hl_) {
            const bool cut = tx + mono.width(text) > text_right;
            const int hl_right = cut ? text_right - mono.width("\xE2\x80\xA6") : text_right;
            int k = 0;
            for (const auto& [hb, he] : hl_->spans(text.data(), text.size())) {
                if (++k > 32 || hb >= text.size()) break;
                const int hx = tx + mono.width(std::string_view(text).substr(0, hb));
                if (hx >= hl_right) break;
                const int hw = std::max(mono.width(std::string_view(text).substr(hb, he - hb)), ui_.sc(2));
                const int hr = std::min(hx + hw, hl_right);
                c.fill_round_rect({hx - 1, y + ui_.sc(3), hr - hx + 2, rh - ui_.sc(6)}, ui_.sc(3), t.hit);
            }
        }
        const Color tc = mt.level >= Level::Error ? mix(t.text, t.error, 0.25f) : mt.level == Level::Warning ? mix(t.text, t.warn, 0.15f)
                       : mt.level == Level::Debug || mt.level == Level::Trace ? t.dim : t.text;
        c.text(mono, tx, baseline, text, tc, text_right - tx);
    }
    c.pop_clip();
}

// detail pane

void App::draw_detail(const Rect& r) {
    Canvas& c = *c_;
    const Theme& t = ui_.t;
    const auto* m = matches();
    const FileStats* f = current_file();
    if (!f || !m || selected_ < 0 || selected_ >= static_cast<int64_t>(m->size())) return;
    const inspect::Match& mt = (*m)[static_cast<size_t>(selected_)];

    if (detail_row_ != selected_) {
        detail_row_ = selected_;
        detail_line_ = mt.line;
        detail_lines_.clear();
        // entry = first line + its stacktrace lines, as far as they're in the list
        size_t head = static_cast<size_t>(selected_), last = head;
        while (head > 0 && ((*m)[head].flags & inspect::kMatchContinuation) && (*m)[head - 1].line + 1 == (*m)[head].line &&
               head + 1000 > static_cast<size_t>(selected_))
            --head;
        while (last + 1 < m->size() && ((*m)[last + 1].flags & inspect::kMatchContinuation) &&
               (*m)[last].line + 1 == (*m)[last + 1].line && last < head + 1000)
            ++last;
        detail_entry_first_ = (*m)[head].line;
        detail_entry_last_ = (*m)[last].line;
        // 2 before, the entry, 3 after
        std::vector<uint64_t> prev, next, unused, offs, lines;
        lines_around(*f, (*m)[head].offset, 2, 0, prev, unused);
        for (size_t k = prev.size(); k-- > 0;) {
            offs.push_back(prev[k]);
            lines.push_back((*m)[head].line - (k + 1));
        }
        for (size_t i = head; i <= last; ++i) {
            offs.push_back((*m)[i].offset);
            lines.push_back((*m)[i].line);
        }
        lines_around(*f, (*m)[last].offset, 0, 3, unused, next);
        for (size_t k = 0; k < next.size(); ++k) {
            offs.push_back(next[k]);
            lines.push_back((*m)[last].line + k + 1);
        }
        std::vector<std::string> texts = texts_of(*f, offs, 64 * 1024);
        for (size_t i = 0; i < offs.size() && i < texts.size(); ++i) detail_lines_.push_back({lines[i], std::move(texts[i])});
        detail_fields_.clear();
        detail_scroll_ = 0;
        for (size_t i = 0; i < detail_lines_.size(); ++i) {
            if (detail_lines_[i].first != mt.line) continue;
            detail_fields_ = inspect::line_fields(detail_lines_[i].second);
            if (i > 2) detail_scroll_ = static_cast<double>(i - 2);
        }
    }

    const Rect panel{r.x + ui_.sc(14), r.y, r.w - ui_.sc(28), r.h - ui_.sc(10)};
    c.fill_round_rect(panel, ui_.sc(8), t.panel2);
    c.stroke_round_rect(panel, ui_.sc(8), 1.0f, t.border);
    const Rect head{panel.x + ui_.sc(14), panel.y, panel.w - ui_.sc(28), ui_.sc(38)};
    int x = c.text_in(ui_.bold(), head, "Line " + fmt_num(mt.line), t.text) + ui_.sc(12);
    if (mt.level != Level::None) {
        const Color col = level_color(mt.level);
        const Rect pill{x, head.y + (head.h - ui_.sc(18)) / 2, ui_.sc(56), ui_.sc(18)};
        c.fill_round_rect(pill, ui_.sc(4), with_alpha(col, 45));
        c.text_in(ui_.sans(), pill, inspect::level_name(mt.level), col, 1);
        x = pill.right() + ui_.sc(12);
    }
    char pos[96];
    std::snprintf(pos, sizeof(pos), "row %s of %s  \xC2\xB7  byte %s", fmt_num(static_cast<uint64_t>(selected_ + 1)).c_str(),
                  fmt_num(m->size()).c_str(), fmt_num(mt.offset).c_str());
    c.text_in(ui_.sans(), {x, head.y, head.w - x, head.h}, pos, t.faint);
    const int bw = ui_.sc(32);
    if (ui_.button(make_id("detail-close"), {head.right() - bw, head.y + ui_.sc(4), bw, ui_.sc(30)}, "", Ui::ButtonKind::Ghost,
                   icons::close)) {
        selected_ = -1;
        dirty_ = true;
    }
    if (ui_.button(make_id("detail-copy"), {head.right() - bw - ui_.sc(84), head.y + ui_.sc(4), ui_.sc(80), ui_.sc(30)}, "Copy",
                   Ui::ButtonKind::Ghost, icons::copy) &&
        win_) {
        win_->set_clipboard(line_text(mt.offset));
    }
    {
        const bool marked = bookmarks().count(mt.line) > 0;
        const int mw = ui_.sc(128);
        const Rect br{head.right() - bw - ui_.sc(88) - mw, head.y + ui_.sc(4), mw, ui_.sc(30)};
        if (ui_.button(make_id("detail-mark"), br, marked ? "Bookmarked" : "Bookmark",
                       marked ? Ui::ButtonKind::Primary : Ui::ButtonKind::Ghost, icons::bookmark)) {
            toggle_bookmark();
        }
        if (ui_.hovering(br)) ui_.tooltip_text("Ctrl+B  \xC2\xB7  F2 / Shift+F2: next / previous bookmark");
    }
    (void)f;

    const Font& mono = ui_.mono();
    const int lh = mono.line_height() + ui_.sc(2);
    Rect body{panel.x + ui_.sc(14), head.bottom(), panel.w - ui_.sc(28), panel.bottom() - head.bottom() - ui_.sc(8)};
    if (!detail_fields_.empty() && body.w > ui_.sc(700)) {
        const int fw = std::min(ui_.sc(420), body.w * 2 / 5);
        const Rect fr{body.right() - fw, body.y, fw, body.h};
        body.w -= fw + ui_.sc(12);
        c.fill_rect({fr.x - ui_.sc(7), fr.y, 1, fr.h}, t.border);
        c.push_clip(fr);
        const int kw = std::min(fw / 3, mono.char_width() * 14);
        int fy = fr.y;
        for (const auto& [k, v] : detail_fields_) {
            if (fy + lh > fr.bottom()) break;
            c.text(mono, fr.x + ui_.sc(4), fy + mono.ascent(), k, t.faint, kw - ui_.sc(8));
            c.text(mono, fr.x + kw, fy + mono.ascent(), v, t.text, fr.w - kw);
            fy += lh;
        }
        c.pop_clip();
    }
    const int rows_fit = std::max(1, body.h / lh);
    if (ui_.hovering(body) && ui_.in.wheel != 0) detail_scroll_ -= ui_.in.wheel * 3;
    detail_scroll_ = std::clamp(detail_scroll_, 0.0, std::max(0.0, static_cast<double>(detail_lines_.size()) - rows_fit));
    c.push_clip(body);
    int y = body.y;
    const int numw = mono.char_width() * 8;
    for (size_t di = static_cast<size_t>(detail_scroll_); di < detail_lines_.size() && y < body.bottom(); ++di) {
        const auto& [ln, text] = detail_lines_[di];
        const bool is_sel = ln == detail_line_;
        const bool in_entry = ln >= detail_entry_first_ && ln <= detail_entry_last_;
        c.text_in(mono, {body.x, y, numw - ui_.sc(10), lh}, std::to_string(ln), is_sel ? t.accent : t.faint, 2);
        const int tx = body.x + numw;
        const int tw = body.right() - tx;
        if (!is_sel) {
            c.text(mono, tx, y + mono.ascent(), text, in_entry ? t.dim : t.faint, tw);
            y += lh;
            continue;
        }
        size_t i = 0;
        int lines = 0;
        do {
            size_t j = i;
            int w = 0;
            while (j < text.size()) {
                size_t k = j;
                next_codepoint(text, k);
                const int cw = mono.width(std::string_view(text).substr(j, k - j));
                if (w + cw > tw && j > i) break;
                w += cw;
                j = k;
            }
            c.text(mono, tx, y + mono.ascent(), std::string_view(text).substr(i, j - i), t.text);
            y += lh;
            i = j;
            ++lines;
        } while (i < text.size() && y < body.bottom() && lines < 200);
    }
    c.pop_clip();
}

// file browser (linux, no native dialog there)

void App::show_browser(const std::string& dir) {
    browser_open_ = true;
    load_browser_dir(dir);
}

void App::load_browser_dir(const std::string& dir) {
    browser_entries_.clear();
    browser_error_.clear();
    browser_sel_ = -1;
    browser_scroll_ = 0;
    std::error_code ec;
    fs::path p = fs::u8path(dir);
    p = fs::absolute(p, ec).lexically_normal();
    browser_dir_ = to_utf8(p);
    if (browser_dir_.size() > 1 && (browser_dir_.back() == '/' || browser_dir_.back() == '\\') &&
        !(browser_dir_.size() == 3 && browser_dir_[1] == ':')) {
        browser_dir_.pop_back();
    }
    browser_path_.text = browser_dir_;
    browser_path_.cursor = browser_path_.text.size();
    fs::directory_iterator it(p, fs::directory_options::skip_permission_denied, ec);
    if (ec) {
        browser_error_ = "Cannot open this folder: " + ec.message();
        return;
    }
    for (; it != fs::directory_iterator(); it.increment(ec)) {
        if (ec) break;
        const fs::directory_entry& e = *it;
        std::error_code ec2;
        const bool d = e.is_directory(ec2);
        std::string name = to_utf8(e.path().filename());
        if (name.empty() || name[0] == '.') continue;
        uint64_t size = 0;
        if (!d) {
            size = e.file_size(ec2);
            if (ec2) size = 0;
        }
        browser_entries_.push_back({name, d, size});
    }
    std::sort(browser_entries_.begin(), browser_entries_.end(), [](const BrowserEntry& a, const BrowserEntry& b) {
        if (a.dir != b.dir) return a.dir;
        std::string x = a.name, y = b.name;
        for (char& ch : x) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        for (char& ch : y) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return x < y;
    });
}

void App::draw_browser() {
    Canvas& c = *c_;
    const Theme& t = ui_.t;
    c.fill_rect({0, 0, c.width(), c.height()}, with_alpha(rgb(0x000000), 150));
    const int w = std::min(ui_.sc(720), c.width() - ui_.sc(40)), h = std::min(ui_.sc(560), c.height() - ui_.sc(40));
    const Rect r{(c.width() - w) / 2, (c.height() - h) / 2, w, h};
    c.fill_round_rect(r, ui_.sc(12), t.panel);
    c.stroke_round_rect(r, ui_.sc(12), 1.0f, t.border);
    const int pad = ui_.sc(18);
    c.text_in(ui_.title(), {r.x + pad, r.y + ui_.sc(12), w - 2 * pad, ui_.sc(30)},
              browser_folder_mode_ ? "Open folder" : "Open file", t.text);
    if (ui_.button(make_id("br-close"), {r.right() - pad - ui_.sc(32), r.y + ui_.sc(12), ui_.sc(32), ui_.sc(30)}, "",
                   Ui::ButtonKind::Ghost, icons::close)) {
        browser_open_ = false;
    }

    const int ph = ui_.sc(34);
    const Rect up_btn{r.x + pad, r.y + ui_.sc(54), ui_.sc(40), ph};
    if (ui_.button(make_id("br-up"), up_btn, "", Ui::ButtonKind::Normal, icons::up)) {
        load_browser_dir(to_utf8(fs::u8path(browser_dir_).parent_path()));
    }
    const Rect path_r{up_btn.right() + ui_.sc(8), up_btn.y, r.right() - pad - up_btn.right() - ui_.sc(8), ph};
    if (ui_.text_field(make_id("br-path"), path_r, browser_path_, "Path")) {
        std::error_code ec;
        const fs::path p = fs::u8path(browser_path_.text);
        if (fs::is_directory(p, ec)) {
            load_browser_dir(browser_path_.text);
        } else if (fs::is_regular_file(p, ec) && !browser_folder_mode_) {
            open({browser_path_.text});
            return;
        } else {
            browser_error_ = "No such file or folder.";
        }
    }

    const Rect list{r.x + pad, path_r.bottom() + ui_.sc(12), w - 2 * pad, h - ui_.sc(54) - ph - ui_.sc(12) - ui_.sc(70)};
    c.fill_round_rect(list, ui_.sc(8), t.panel2);
    const int rh = ui_.sc(30);
    const int vis = std::max(1, list.h / rh);
    const int n = static_cast<int>(browser_entries_.size());
    if (ui_.hovering(list) && ui_.in.wheel != 0) browser_scroll_ -= ui_.in.wheel * 3;
    browser_scroll_ = std::clamp(browser_scroll_, 0.0, std::max(0.0, static_cast<double>(n - vis)));
    const Rect track{list.right() - ui_.sc(12), list.y + ui_.sc(4), ui_.sc(12), list.h - ui_.sc(8)};
    ui_.scrollbar(make_id("br-scroll"), track, browser_scroll_, n, vis);
    c.push_clip(list);
    if (!browser_error_.empty()) c.text_in(ui_.sans(), list.inset(ui_.sc(12)), browser_error_, t.error, 1);
    std::string open_now;
    std::string enter_dir;
    for (int i = static_cast<int>(browser_scroll_); i < std::min(n, static_cast<int>(browser_scroll_) + vis + 1); ++i) {
        const BrowserEntry& e = browser_entries_[static_cast<size_t>(i)];
        const int y = list.y + (i - static_cast<int>(browser_scroll_)) * rh;
        const Rect row{list.x + ui_.sc(4), y + ui_.sc(2), list.w - ui_.sc(20), rh - ui_.sc(2)};
        const bool sel = i == browser_sel_;
        if (sel || ui_.hovering(row)) c.fill_round_rect(row, ui_.sc(6), sel ? t.selection : t.hover);
        if (ui_.clicked(make_id("br-row", static_cast<uint64_t>(i)), row)) {
            if (ui_.in.clicks >= 2 || (e.dir && browser_sel_ == i)) {
                if (e.dir) enter_dir = (fs::u8path(browser_dir_) / fs::u8path(e.name)).u8string().c_str();
                else if (!browser_folder_mode_) open_now = to_utf8(fs::u8path(browser_dir_) / fs::u8path(e.name));
            }
            browser_sel_ = i;
        }
        const int isz = ui_.sc(16);
        if (e.dir) icons::folder(c, {row.x + ui_.sc(8), row.y + (row.h - isz) / 2, isz, isz}, t.accent);
        else icons::file(c, {row.x + ui_.sc(8), row.y + (row.h - isz) / 2, isz, isz}, t.faint);
        c.text_in(ui_.sans(), {row.x + ui_.sc(34), row.y, row.w - ui_.sc(140), row.h}, e.name, e.dir ? t.text : t.dim);
        if (!e.dir) c.text_in(ui_.sans(), {row.x, row.y, row.w - ui_.sc(10), row.h}, fmt_bytes(e.size), t.faint, 2);
    }
    c.pop_clip();
    if (!enter_dir.empty()) {
        load_browser_dir(enter_dir);
        return;
    }
    if (!open_now.empty()) {
        open({open_now});
        return;
    }

    const int bh = ui_.sc(36), by = r.bottom() - pad - bh;
    const int bw = ui_.sc(150);
    const bool file_sel = browser_sel_ >= 0 && browser_sel_ < n && !browser_entries_[static_cast<size_t>(browser_sel_)].dir;
    if (browser_folder_mode_) {
        if (ui_.button(make_id("br-open"), {r.right() - pad - bw, by, bw, bh}, "Open this folder", Ui::ButtonKind::Primary)) {
            open({browser_dir_});
            return;
        }
    } else if (ui_.button(make_id("br-open"), {r.right() - pad - bw, by, bw, bh}, file_sel ? "Open" : "Open folder",
                          Ui::ButtonKind::Primary)) {
        if (file_sel) {
            open({to_utf8(fs::u8path(browser_dir_) / fs::u8path(browser_entries_[static_cast<size_t>(browser_sel_)].name))});
        } else {
            open({browser_dir_});
        }
        return;
    }
    if (ui_.button(make_id("br-cancel"), {r.right() - pad - bw - ui_.sc(10) - ui_.sc(100), by, ui_.sc(100), bh}, "Cancel")) {
        browser_open_ = false;
    }
    c.text_in(ui_.sans(), {r.x + pad, by, w / 2, bh},
              browser_folder_mode_ ? "Every text file below it is analyzed." : "Double-click a folder to open it.", t.faint);
}
// open from a server

void App::show_remote_dialog(const std::string& url) {
    remote_open_ = true;
    browser_open_ = false;
    remote_error_.clear();
    remote_pass_.secret = true;
    if (!url.empty()) remote_url_.text = url;
    remote_url_.cursor = remote_url_.text.size();
    ui_.focus = make_id("rm-url");
    dirty_ = true;
}

void App::open_remote() {
    std::string url = remote_url_.text;
    while (!url.empty() && url.back() == ' ') url.pop_back();
    while (!url.empty() && url.front() == ' ') url.erase(0, 1);
    if (url.empty()) {
        remote_error_ = "Enter the address of the log file.";
        return;
    }
    if (url.find("://") == std::string::npos) url = "sftp://" + url; // TODO: default should probably be ssh://
    std::string err;
    if (io::is_ssh_url(url)) {
        auto t = std::make_shared<io::SshTarget>();
        if (!io::parse_ssh_url(url, *t, err)) {
            remote_error_ = err;
            return;
        }
        if (!remote_user_.text.empty()) t->user = remote_user_.text;
        if (!remote_pass_.text.empty()) t->password = remote_pass_.text;
        {
            std::lock_guard<std::mutex> lock(conns_mu_);
            conns_.erase(conn_key(*t));
        }
        ssh_paths_[t->display] = t;
        remote_pass_.text.clear();
        remote_pass_.cursor = 0;
        remote_open_ = false;
        open({t->display});
        return;
    }
    auto src = io::Source::open(url, err);
    if (!src) {
        remote_error_ = err;
        return;
    }
    if (!remote_user_.text.empty()) src->set_user(remote_user_.text);
    if (!remote_pass_.text.empty()) src->set_password(remote_pass_.text);
    if (src->lacks_password() && src->kind() == io::Source::Kind::Curl) {
        remote_error_ = "Please enter the password.";
        ui_.focus = make_id("rm-pass");
        return;
    }
    sources_.erase(src->display());
    sources_[src->display()] = src;
    remote_pass_.text.clear();
    remote_pass_.cursor = 0;
    open({src->display()});
}

void App::draw_remote() {
    Canvas& c = *c_;
    const Theme& t = ui_.t;
    c.fill_rect({0, 0, c.width(), c.height()}, with_alpha(rgb(0x000000), 150));
    const int w = std::min(ui_.sc(640), c.width() - ui_.sc(40)), h = std::min(ui_.sc(400), c.height() - ui_.sc(40));
    const Rect r{(c.width() - w) / 2, (c.height() - h) / 2, w, h};
    c.fill_round_rect(r, ui_.sc(12), t.panel);
    c.stroke_round_rect(r, ui_.sc(12), 1.0f, t.border);
    const int pad = ui_.sc(20);
    ui_.block = false;
    const int isz = ui_.sc(20);
    icons::server(c, {r.x + pad, r.y + ui_.sc(17), isz, isz}, t.accent);
    c.text_in(ui_.title(), {r.x + pad + isz + ui_.sc(10), r.y + ui_.sc(12), w - 2 * pad, ui_.sc(30)}, "Open from a server",
              t.text);
    if (ui_.button(make_id("rm-close"), {r.right() - pad - ui_.sc(32), r.y + ui_.sc(12), ui_.sc(32), ui_.sc(30)}, "",
                   Ui::ButtonKind::Ghost, icons::close)) {
        remote_open_ = false;
        return;
    }
    const int fh = ui_.sc(36), lh = ui_.sc(20);
    int y = r.y + ui_.sc(58);
    bool submit = false;
    c.text_in(ui_.sans(), {r.x + pad, y, w - 2 * pad, lh}, "Address of the log file or folder", t.dim);
    y += lh + ui_.sc(4);
    submit |= ui_.text_field(make_id("rm-url"), {r.x + pad, y, w - 2 * pad, fh}, remote_url_,
                             "ssh://server/var/log/app.log   sftp://server/var/log/*.log   https://...", icons::server);
    y += fh + ui_.sc(14);
    const int half = (w - 2 * pad - ui_.sc(12)) / 2;
    c.text_in(ui_.sans(), {r.x + pad, y, half, lh}, "User (if not in the address)", t.dim);
    c.text_in(ui_.sans(), {r.x + pad + half + ui_.sc(12), y, half, lh}, "Password", t.dim);
    y += lh + ui_.sc(4);
    submit |= ui_.text_field(make_id("rm-user"), {r.x + pad, y, half, fh}, remote_user_, "user name");
    submit |= ui_.text_field(make_id("rm-pass"), {r.x + pad + half + ui_.sc(12), y, half, fh}, remote_pass_,
                             "empty: SSH key / none");
    y += fh + ui_.sc(14);
    const Rect info{r.x + pad, y, w - 2 * pad, ui_.sc(60)};
    if (!remote_error_.empty()) {
        c.text_in(ui_.sans(), {info.x, info.y, info.w, lh}, remote_error_, t.error);
    } else {
        c.text_in(ui_.sans(), {info.x, info.y, info.w, lh},
                  "ssh://: analyzed on the server, only results come here (needs an SSH login).", t.faint);
        c.text_in(ui_.sans(), {info.x, info.y + lh, info.w, lh},
                  "sftp://, ftp://, https://: the log is copied here (SFTP access is enough).", t.faint);
        c.text_in(ui_.sans(), {info.x, info.y + 2 * lh, info.w, lh},
                  "The password is used for this connection only and is not saved.", t.faint);
    }
    const int bh = ui_.sc(36), by = r.bottom() - pad - bh, bw = ui_.sc(120);
    if (ui_.button(make_id("rm-open"), {r.right() - pad - bw, by, bw, bh}, "Open", Ui::ButtonKind::Primary)) submit = true;
    if (ui_.button(make_id("rm-cancel"), {r.right() - pad - bw - ui_.sc(10) - ui_.sc(100), by, ui_.sc(100), bh},
                   "Cancel")) {
        remote_open_ = false;
        return;
    }
    if (submit) open_remote();
}

} // namespace fastlog::gui
