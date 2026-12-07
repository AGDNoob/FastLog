#include "app.hpp"

#include "../analyzer.hpp"
#include "../kernel/dispatch.hpp"
#include "../pool.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>

namespace fastlog::gui {

using inspect::Level;
namespace fs = std::filesystem;

namespace {

// Matches kept per file in the GUI: 24 bytes each, so ~48 MB at most.
constexpr uint64_t kMaxRowsPerFile = 2'000'000;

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

const char* kernel_name() {
    switch (kernel::active_kernel()) {
        case kernel::Kernel::AVX2: return "AVX2";
        case kernel::Kernel::SSE2: return "SSE2";
        default: return "scalar";
    }
}

} // anonymous namespace

// ===========================================================================
// Lifecycle / background analysis
// ===========================================================================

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
        }
        auto res = std::make_unique<Results>();
        res->paths = job->paths;
        res->options = job->options;
        const auto t0 = std::chrono::steady_clock::now();
        try {
            std::vector<InputEntry> entries;
            const bool multi = job->paths.size() > 1;
            for (const std::string& p : job->paths) {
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
            if (entries.size() > 1) res->directory = true;
            const inspect::Query q(job->options);
            res->files = Analyzer::analyze_files(entries, *pool_, &q);
            for (const auto& f : res->files) res->bytes += f.total_bytes;
        } catch (const std::exception& e) {
            res->error = e.what();
        }
        res->seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        {
            std::lock_guard<std::mutex> lock(mu_);
            ready_ = std::move(res);
            running_ = false;
        }
        if (win_) win_->wake();
    }
}

inspect::Options App::current_options() const {
    inspect::Options o;
    if (!search_.text.empty()) o.search.push_back(search_.text);
    o.case_mode = case_sensitive_ ? inspect::CaseMode::Sensitive : inspect::CaseMode::Insensitive;
    o.whole_word = whole_word_;
    o.min_level = level_filter_ == 1 ? Level::Warning : level_filter_ == 2 ? Level::Error : Level::None;
    o.all_lines = level_filter_ == 0 && search_.text.empty();
    o.max_stored = kMaxRowsPerFile;
    o.groups = true;
    return o;
}

void App::request_analysis() {
    if (paths_.empty()) return;
    auto_filter_ = false;
    auto job = std::make_unique<Job>();
    job->paths = paths_;
    job->options = current_options();
    requested_search_ = search_.text;
    search_pending_ = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        pending_ = std::move(job);
        started_ = std::chrono::steady_clock::now();
    }
    cv_.notify_all();
}

void App::open(const std::vector<std::string>& paths) {
    if (paths.empty()) return;
    paths_ = paths;
    cur_.reset();
    file_idx_ = 0;
    selected_ = -1;
    scroll_ = 0;
    side_scroll_ = 0;
    // Big inputs open on "warnings and errors" -- that is what one looks
    // for; if there are none, take_results() switches to all lines.
    uint64_t total = 0;
    for (const std::string& p : paths) {
        std::error_code ec;
        const fs::path fp = fs::u8path(p);
        if (fs::is_directory(fp, ec)) total += 1ull << 30;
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
    const bool same_paths = cur_ && cur_->paths == r->paths;
    std::string cur_name;
    if (same_paths && current_file()) cur_name = current_file()->filename;
    const bool first = !cur_ || !same_paths;
    cur_ = std::move(r);
    file_idx_ = 0;
    if (!cur_name.empty()) {
        for (size_t i = 0; i < cur_->files.size(); ++i) {
            if (cur_->files[i].filename == cur_name) file_idx_ = i;
        }
    } else if (cur_->directory) {
        // Start with the file that has the most problems.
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

bool App::needs_tick() const {
    return busy() || search_pending_;
}

void App::wait_idle() {
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (!running_ && !pending_) {
                if (!ready_) break;
            }
        }
        take_results(); // may start another run (see auto_filter_)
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

// ===========================================================================
// Data access
// ===========================================================================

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
    if (reader_path_ == f->path_utf8) return;
    reader_ = std::make_unique<inspect::LineReader>();
    reader_->open(fs::u8path(f->path_utf8), source_encoding(*f), f->data_start);
    reader_path_ = f->path_utf8;
    text_cache_.clear();
}

const std::string& App::line_text(uint64_t offset) {
    auto it = text_cache_.find(offset);
    if (it != text_cache_.end()) return it->second;
    ensure_reader();
    if (text_cache_.size() > 5000) text_cache_.clear();
    bool truncated = false;
    std::string t = reader_->text_at(offset, 16 * 1024, &truncated);
    if (truncated) t += " \xE2\x80\xA6";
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
    // Search for the longest piece of the pattern without placeholders.
    std::string best, cur;
    for (size_t i = 0; i <= g.pattern.size(); ++i) {
        if (i == g.pattern.size() || g.pattern[i] == '#') {
            // trim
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

// ===========================================================================
// Frame
// ===========================================================================

bool App::frame(Canvas& canvas, const Input& in, int scale_percent) {
    c_ = &canvas;
    dirty_ = false;
    take_results();
    ui_.begin(canvas, in, scale_percent);
    const Theme& t = ui_.t;
    canvas.clear(t.bg);

    // Search: re-run 300 ms after the last edit.
    if (search_.text != requested_search_ && !paths_.empty()) {
        if (!search_pending_) {
            search_pending_ = true;
            search_edited_ = std::chrono::steady_clock::now();
        }
    }

    const int W = canvas.width(), H = canvas.height();
    ui_.block = browser_open_;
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
        const Rect timeline{main.x, toolbar.bottom(), main.w, ui_.sc(40)};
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
}

// ===========================================================================
// Welcome
// ===========================================================================

void App::draw_welcome(const Rect& r) {
    Canvas& c = *c_;
    const Theme& t = ui_.t;
    // soft glow
    const int cx = r.x + r.w / 2, cy = r.y + r.h / 2 - ui_.sc(40);
    {
        // radial glow behind the logo, dithered so it shows no bands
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
    const Rect b1{cx - bw - gap / 2, cy + ui_.sc(48), bw, bh};
    const Rect b2{cx + gap / 2, cy + ui_.sc(48), bw, bh};
    if (ui_.button(make_id("w-open"), b1, "Open file...", Ui::ButtonKind::Primary, icons::file)) open_dialog(false);
    if (ui_.button(make_id("w-folder"), b2, "Open folder...", Ui::ButtonKind::Normal, icons::folder)) open_dialog(true);
    const std::string hint = win_ && win_->has_native_dialogs() ? "or drop log files here  \xC2\xB7  Ctrl+O  \xC2\xB7  Ctrl+D"
                                                                 : "Ctrl+O  \xC2\xB7  Ctrl+D  \xC2\xB7  or pass files on the command line";
    c.text_in(ui_.sans(), {r.x, b1.bottom() + ui_.sc(18), r.w, ui_.sc(20)}, hint, t.faint, 1);

    char info[160];
    std::snprintf(info, sizeof(info), "%u threads  \xC2\xB7  %s  \xC2\xB7  nothing leaves this computer",
                  pool_->size(), kernel_name());
    c.text_in(ui_.sans(), {r.x, r.bottom() - ui_.sc(40), r.w, ui_.sc(20)}, info, t.faint, 1);
}

// ===========================================================================
// Top bar / status bar
// ===========================================================================

void App::draw_topbar(const Rect& r) {
    Canvas& c = *c_;
    const Theme& t = ui_.t;
    c.fill_rect(r, t.panel);
    c.fill_rect({r.x, r.bottom() - 1, r.w, 1}, t.border);
    const int logo = ui_.sc(30);
    icons::logo(c, {r.x + ui_.sc(14), r.y + (r.h - logo) / 2, logo, logo});
    int x = r.x + ui_.sc(14) + logo + ui_.sc(10);
    x = c.text_in(ui_.title(), {x, r.y, ui_.sc(120), r.h}, "FastLog", t.text) + ui_.sc(18);

    // buttons on the right
    const int bh = ui_.sc(32), by = r.y + (r.h - bh) / 2;
    int bx = r.right() - ui_.sc(14);
    const int rw = ui_.sc(36);
    bx -= rw;
    if (ui_.button(make_id("reload"), {bx, by, rw, bh}, "", Ui::ButtonKind::Ghost, icons::reload)) request_analysis();
    if (ui_.hovering({bx, by, rw, bh})) ui_.tooltip_text("Analyze again (F5)");
    bx -= ui_.sc(130) + ui_.sc(8);
    if (ui_.button(make_id("open-folder"), {bx, by, ui_.sc(130), bh}, "Open folder", Ui::ButtonKind::Normal, icons::folder))
        open_dialog(true);
    bx -= ui_.sc(116) + ui_.sc(8);
    if (ui_.button(make_id("open-file"), {bx, by, ui_.sc(116), bh}, "Open file", Ui::ButtonKind::Normal, icons::file))
        open_dialog(false);

    // path, as breadcrumb text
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
    const bool busy = this->busy();
    if (busy) {
        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0_).count();
        icons::spinner(c, {x, r.y + (r.h - ui_.sc(14)) / 2, ui_.sc(14), ui_.sc(14)}, t.accent, secs);
        x = c.text_in(ui_.sans(), {x + ui_.sc(20), r.y, ui_.sc(200), r.h}, "Analyzing\xE2\x80\xA6", t.text) + ui_.sc(16);
    }
    if (cur_) {
        char buf[256];
        const double gbs = cur_->seconds > 0 ? cur_->bytes / cur_->seconds / 1e9 : 0;
        char speed[48] = "";
        if (cur_->bytes >= (8u << 20)) std::snprintf(speed, sizeof(speed), "  \xC2\xB7  %.2f GB/s", gbs);
        std::snprintf(buf, sizeof(buf), "%s in %zu file%s  \xC2\xB7  %.0f ms%s  \xC2\xB7  %u threads  \xC2\xB7  %s",
                      fmt_bytes(cur_->bytes).c_str(), cur_->files.size(), cur_->files.size() == 1 ? "" : "s",
                      cur_->seconds * 1000, speed, pool_->size(), kernel_name());
        x = c.text_in(ui_.sans(), {x, r.y, r.w / 2, r.h}, buf, t.dim);
        if (!cur_->error.empty()) c.text_in(ui_.sans(), {x + ui_.sc(16), r.y, r.w / 3, r.h}, cur_->error, t.error);
    }
    const FileStats* f = current_file();
    if (f && f->ok() && f->insights.selected > f->insights.matches.size()) {
        const std::string s = "Showing the first " + fmt_num(f->insights.matches.size()) + " of " +
                              fmt_num(f->insights.selected) + " lines - narrow the search to see the rest";
        c.text_in(ui_.sans(), {r.x, r.y, r.w - ui_.sc(12), r.h}, s, t.warn, 2);
    }
}

// ===========================================================================
// Sidebar
// ===========================================================================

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
        if (busy()) {
            c.text_in(ui_.sans(), {x, y, w, ui_.sc(20)}, "Reading files\xE2\x80\xA6", t.dim);
        }
        c.pop_clip();
        return;
    }

    // ---- files (folder mode)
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
    // ---- file card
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

    // ---- tiles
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

    // ---- levels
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

    // ---- top issues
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

    // ---- keywords
    std::vector<std::pair<uint64_t, int>> kws;
    for (int i = 0; i < inspect::kKeywordCount; ++i) {
        if (r_in.keyword_lines[i]) kws.push_back({r_in.keyword_lines[i], i});
    }
    std::sort(kws.rbegin(), kws.rend());
    if (!kws.empty()) {
        section("KEYWORDS");
        // flow layout of chips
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

// ===========================================================================
// Toolbar: search + filters
// ===========================================================================

void App::draw_toolbar(const Rect& r) {
    Canvas& c = *c_;
    const Theme& t = ui_.t;
    c.fill_rect(r, t.bg);
    const int h = ui_.sc(36), y = r.y + (r.h - h) / 2;
    int right = r.right() - ui_.sc(14);

    // level chips (right side)
    struct ChipDef {
        const char* label;
        const char* short_label;
        int filter;
        Color dot;
    };
    ChipDef chips[] = {{"Errors", "Err", 2, t.error}, {"Warnings +", "Warn +", 1, t.warn}, {"All lines", "All", 0, 0}};
    // narrow window: short labels, so the search field keeps some room
    int need = ui_.sc(14 + 10 + 36 + 6 + 36 + 12 + 14 + 260);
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

    // match-case / whole-word toggles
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
    right -= ui_.sc(12);

    const Rect field{r.x + ui_.sc(14), y, right - r.x - ui_.sc(14), h};
    const std::string before = search_.text;
    if (ui_.text_field(make_id("search"), field, search_, "Search lines (Ctrl+F)  \xE2\x80\x94  e.g. timeout, disk, user id",
                       icons::search)) {
        request_analysis(); // Enter: now
    }
    if (search_.text != before) dirty_ = true;
}

// ===========================================================================
// Timeline: where in the file the problems are
// ===========================================================================

void App::draw_timeline(const Rect& r) {
    Canvas& c = *c_;
    const Theme& t = ui_.t;
    const FileStats* f = current_file();
    const Rect area{r.x + ui_.sc(14), r.y + ui_.sc(4), r.w - ui_.sc(28), r.h - ui_.sc(12)};
    c.fill_round_rect(area, ui_.sc(6), t.panel);
    if (!f || !f->ok() || f->total_bytes == 0) return;
    const inspect::Result& res = f->insights;
    uint64_t peak = 1;
    for (int i = 0; i < inspect::kHistogramBuckets; ++i) peak = std::max<uint64_t>(peak, res.hist_errors[i] + res.hist_warnings[i]);
    const Rect bars = area.inset(ui_.sc(6), ui_.sc(4));
    const double bw = bars.w / static_cast<double>(inspect::kHistogramBuckets);
    for (int i = 0; i < inspect::kHistogramBuckets; ++i) {
        const uint64_t e = res.hist_errors[i], w = res.hist_warnings[i];
        if (!e && !w) continue;
        const int x0 = bars.x + static_cast<int>(i * bw), x1 = bars.x + static_cast<int>((i + 1) * bw) - 1;
        // sqrt scale keeps small clusters visible next to a big one
        const int hw = static_cast<int>(bars.h * std::sqrt(static_cast<double>(e + w) / peak));
        const int he = static_cast<int>(hw * (static_cast<double>(e) / (e + w)));
        const int hmin = std::max(hw, ui_.sc(2));
        c.fill_rect({x0, bars.bottom() - hmin, std::max(1, x1 - x0), hmin - he}, with_alpha(t.warn, 200));
        if (he) c.fill_rect({x0, bars.bottom() - he, std::max(1, x1 - x0), he}, t.error);
    }
    // current view
    const auto* m = matches();
    if (m && !m->empty()) {
        const size_t a = std::min(m->size() - 1, static_cast<size_t>(scroll_));
        const size_t b = std::min(m->size() - 1, static_cast<size_t>(scroll_) + visible_rows_);
        const double fa = static_cast<double>((*m)[a].offset) / f->total_bytes;
        const double fb = static_cast<double>((*m)[b].offset) / f->total_bytes;
        const int x0 = bars.x + static_cast<int>(fa * bars.w);
        const int x1 = std::max(x0 + ui_.sc(2), bars.x + static_cast<int>(fb * bars.w));
        c.fill_rect({x0, area.y, x1 - x0, area.h}, with_alpha(t.accent, 40));
        c.fill_rect({x0, area.y, std::max(1, ui_.sc(1.5f)), area.h}, t.accent);
    }
    if (ui_.hovering(area)) {
        ui_.cursor = Cursor::Hand;
        ui_.tooltip_text("Errors (red) and warnings (yellow) from the start to the end of the file - click to jump there");
    }
    if (ui_.clicked(make_id("timeline"), area) && m && !m->empty()) {
        const double frac = std::clamp((ui_.in.mx - bars.x) / static_cast<double>(bars.w), 0.0, 1.0);
        const uint64_t off = static_cast<uint64_t>(frac * f->total_bytes);
        auto it = std::lower_bound(m->begin(), m->end(), off,
                                   [](const inspect::Match& mm, uint64_t o) { return mm.offset < o; });
        const int64_t row = std::min<int64_t>(static_cast<int64_t>(it - m->begin()), static_cast<int64_t>(m->size()) - 1);
        selected_ = row;
        scroll_ = std::max(0.0, static_cast<double>(row - visible_rows_ / 3));
        dirty_ = true;
    }
}

// ===========================================================================
// Line list
// ===========================================================================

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
        if (busy()) {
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

    // header
    const int gutter = mono.char_width() * std::max<int>(6, static_cast<int>(std::to_string(f->stats.lines).size())) + ui_.sc(16);
    const int pill_w = ui_.sc(58);
    const Rect head{panel.x, panel.y, panel.w, ui_.sc(30)};
    c.fill_rect({head.x + 1, head.bottom() - 1, head.w - 2, 1}, t.border);
    const Font& small = ui_.bold();
    c.text_in(small, {head.x, head.y, gutter - ui_.sc(8), head.h}, "LINE", t.faint, 2);
    c.text_in(small, {head.x + gutter + ui_.sc(8), head.y, pill_w, head.h}, "LEVEL", t.faint);
    std::string what = fmt_num(f->insights.selected) + " lines";
    if (!search_.text.empty()) what += " containing \"" + search_.text + "\"";
    if (level_filter_ == 1) what += ", warnings and errors";
    if (level_filter_ == 2) what += ", errors only";
    c.text_in(small, {head.x + gutter + pill_w + ui_.sc(20), head.y, head.w - gutter - pill_w - ui_.sc(40), head.h}, what, t.faint);

    const Rect body{panel.x + 1, head.bottom(), panel.w - 2 - ui_.sc(12), panel.bottom() - head.bottom() - 1};
    const Rect track{body.right(), body.y + ui_.sc(4), ui_.sc(12), body.h - ui_.sc(8)};
    visible_rows_ = std::max(1, body.h / rh);
    const int64_t n = static_cast<int64_t>(m->size());

    if (n == 0) {
        const bool busy = this->busy();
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
    ui_.scrollbar(make_id("list-scroll"), track, scroll_, static_cast<double>(n), static_cast<double>(visible_rows_));

    c.push_clip(body);
    const int64_t first = static_cast<int64_t>(scroll_);
    const std::string needle = search_.text;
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
        // line number
        c.text_in(mono, {rr.x, y, gutter - ui_.sc(8), rh}, std::to_string(mt.line), sel ? t.dim : t.faint, 2);
        // level pill
        if (mt.level != Level::None) {
            const Color col = level_color(mt.level);
            const Rect pill{rr.x + gutter + ui_.sc(8), y + (rh - ui_.sc(17)) / 2, pill_w - ui_.sc(4), ui_.sc(17)};
            c.fill_round_rect(pill, ui_.sc(4), with_alpha(col, 45));
            c.text_in(ui_.sans(), pill, inspect::level_name(mt.level), col, 1);
        }
        // text with search hits highlighted
        const std::string& text = line_text(mt.offset);
        const int tx = rr.x + gutter + pill_w + ui_.sc(20);
        const int baseline = y + (rh - (mono.ascent() + mono.descent())) / 2 + mono.ascent();
        const int text_right = rr.right() - ui_.sc(8);
        if (!needle.empty()) {
            // highlights stop where the text is cut off ("...")
            const bool cut = tx + mono.width(text) > text_right;
            const int hl_right = cut ? text_right - mono.width("\xE2\x80\xA6") : text_right;
            size_t from = 0;
            for (int k = 0; k < 16; ++k) {
                size_t pos = std::string::npos;
                for (size_t i = from; i + needle.size() <= text.size(); ++i) {
                    bool eq = true;
                    for (size_t j = 0; j < needle.size() && eq; ++j) {
                        const auto a = static_cast<unsigned char>(text[i + j]), b = static_cast<unsigned char>(needle[j]);
                        eq = case_sensitive_ ? a == b : inspect::ascii_upper(a) == inspect::ascii_upper(b);
                    }
                    if (eq) {
                        pos = i;
                        break;
                    }
                }
                if (pos == std::string::npos) break;
                const int hx = tx + mono.width(std::string_view(text).substr(0, pos));
                const int hw = mono.width(std::string_view(text).substr(pos, needle.size()));
                if (hx >= hl_right) break;
                const int hr = std::min(hx + hw, hl_right);
                c.fill_round_rect({hx - 1, y + ui_.sc(3), hr - hx + 2, rh - ui_.sc(6)}, ui_.sc(3), t.hit);
                from = pos + needle.size();
            }
        }
        const Color tc = mt.level >= Level::Error ? mix(t.text, t.error, 0.25f) : mt.level == Level::Warning ? mix(t.text, t.warn, 0.15f)
                       : mt.level == Level::Debug || mt.level == Level::Trace ? t.dim : t.text;
        c.text(mono, tx, baseline, text, tc, text_right - tx);
    }
    c.pop_clip();
}

// ===========================================================================
// Detail pane: the selected line in full, with context
// ===========================================================================

void App::draw_detail(const Rect& r) {
    Canvas& c = *c_;
    const Theme& t = ui_.t;
    const auto* m = matches();
    if (!m || selected_ < 0 || selected_ >= static_cast<int64_t>(m->size())) return;
    const inspect::Match& mt = (*m)[static_cast<size_t>(selected_)];

    if (detail_row_ != selected_) {
        detail_row_ = selected_;
        detail_line_ = mt.line;
        detail_lines_.clear();
        ensure_reader();
        // two lines before, the line, three after
        std::vector<std::pair<uint64_t, uint64_t>> offs; // line, offset
        uint64_t o = mt.offset;
        for (int k = 1; k <= 2; ++k) {
            o = reader_->prev_line_start(o);
            if (o == inspect::LineReader::kNone) break;
            offs.insert(offs.begin(), {mt.line - k, o});
        }
        offs.push_back({mt.line, mt.offset});
        o = mt.offset;
        for (int k = 1; k <= 3; ++k) {
            o = reader_->next_line_start(o);
            if (o == inspect::LineReader::kNone) break;
            offs.push_back({mt.line + k, o});
        }
        for (const auto& [ln, off] : offs) detail_lines_.push_back({ln, reader_->text_at(off, 64 * 1024)});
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
    const FileStats* f = current_file();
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
    (void)f;

    // context lines; the selected one wrapped in full
    const Font& mono = ui_.mono();
    const int lh = mono.line_height() + ui_.sc(2);
    const Rect body{panel.x + ui_.sc(14), head.bottom(), panel.w - ui_.sc(28), panel.bottom() - head.bottom() - ui_.sc(8)};
    c.push_clip(body);
    int y = body.y;
    const int numw = mono.char_width() * 8;
    for (const auto& [ln, text] : detail_lines_) {
        const bool is_sel = ln == detail_line_;
        c.text_in(mono, {body.x, y, numw - ui_.sc(10), lh}, std::to_string(ln), is_sel ? t.accent : t.faint, 2);
        const int tx = body.x + numw;
        const int tw = body.right() - tx;
        if (!is_sel) {
            c.text(mono, tx, y + mono.ascent(), text, t.faint, tw);
            y += lh;
            continue;
        }
        // wrap by characters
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

// ===========================================================================
// Built-in file browser (Linux; anywhere without a native dialog)
// ===========================================================================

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
        if (name.empty() || name[0] == '.') continue; // hidden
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

    // path row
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

    // entries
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

    // buttons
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

} // namespace fastlog::gui
