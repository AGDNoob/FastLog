#pragma once

#include "../inspect/inspector.hpp"
#include "../io/remote_logs.hpp"
#include "../io/source.hpp"
#include "../inspect/line_reader.hpp"
#include "../stats.hpp"
#include "ui.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fastlog {
class ThreadPool;
}

namespace fastlog::gui {

class App {
public:
    explicit App(unsigned threads = 0);
    ~App();

    void attach(Window* w) { win_ = w; }
    // also "-" and URLs, see io/source.hpp
    void open(const std::vector<std::string>& paths);
    void show_remote_dialog(const std::string& url = "");

    // true = something changed, draw again right away
    bool frame(Canvas& canvas, const Input& in, int scale_percent);
    // ms until the loop should wake up on its own, -1 = only on input
    int tick_ms() const;
    bool busy() const;
    bool analyzing() const; // full analysis, not a live update
    Cursor cursor() const { return ui_.cursor; }

    // tests / screenshots
    void wait_idle();
    void set_search(const std::string& s);
    void set_level_filter(int f); // 0 all, 1 warn+, 2 errors
    void select_row(int64_t row);
    void set_regex(bool on) { regex_ = on; }
    void bookmark_selected() { toggle_bookmark(); }
    std::string export_shown() {
        export_lines();
        return notice_;
    }
    void show_browser(const std::string& dir);
    // tests only
    void set_time_range(int64_t since, int64_t until) {
        range_since_ = since;
        range_until_ = until;
        request_analysis();
    }
    // tests only
    void set_live(bool on) {
        if (on != live_) toggle_live();
    }
    void live_check_now() {
        live_checked_ = {};
        check_live();
    }
    const FileStats* shown_file() const { return current_file(); }
    const inspect::Options* shown_options() const { return cur_ ? &cur_->options : nullptr; }

private:
    struct Results {
        std::vector<std::string> paths;
        bool directory = false;
        std::vector<FileStats> files;
        inspect::Options options;
        double seconds = 0;
        uint64_t bytes = 0;
        std::string error;
        bool complete_lines = false; // live mode
        // live update: new lines per file, or need_full if a file got replaced
        bool append = false;
        bool need_full = false;
        std::vector<std::pair<size_t, FileStats>> pieces;
    };
    struct AppendItem {
        size_t file = 0;
        std::string path;
        std::string remote;
        bool compressed = false;
        uint64_t from = 0, old_size = 0, head_hash = 0;
        uint32_t head_len = 0;
        inspect::EntryState entry;
    };
    struct Job {
        std::vector<std::string> paths;
        std::vector<std::shared_ptr<io::Source>> sources; // null if local
        std::vector<std::shared_ptr<io::SshTarget>> ssh; // null if not ssh://
        inspect::Options options;
        bool complete_lines = false;
        bool append = false;
        std::vector<AppendItem> items;
    };

    void worker_loop();
    void request_analysis();
    inspect::Options current_options() const;
    void take_results();

    void draw_welcome(const Rect& r);
    void draw_topbar(const Rect& r);
    void draw_sidebar(const Rect& r);
    void draw_toolbar(const Rect& r);
    void draw_timeline(const Rect& r);
    void draw_list(const Rect& r);
    void draw_detail(const Rect& r);
    void draw_status(const Rect& r);
    void draw_browser();
    void draw_remote();
    void open_remote();
    std::shared_ptr<io::Source> source_of(const std::string& path) const;
    // ssh:// stuff. connecting happens on the worker, can take a while
    std::shared_ptr<io::SshTarget> ssh_of(const std::string& path) const;
    std::shared_ptr<io::RemoteLogs> connection(const io::SshTarget& t, bool connect, std::string& error);
    std::shared_ptr<io::RemoteLogs> connection_of(const std::string& key); // null if not connected
    std::shared_ptr<io::RemoteLogs> reconnect(const std::string& key, std::string& error); // worker thread only!
    std::vector<std::string> texts_of(const FileStats& f, const std::vector<uint64_t>& offsets, uint32_t max_bytes,
                                      std::vector<bool>* truncated = nullptr);
    void lines_around(const FileStats& f, uint64_t offset, unsigned before, unsigned after, std::vector<uint64_t>& prev,
                      std::vector<uint64_t>& next);
    // remote: fetch uncached rows [first, last) in one go
    void prefetch_rows(int64_t first, int64_t last);
    void handle_keys();

    const FileStats* current_file() const;
    const std::vector<inspect::Match>* matches() const;
    const std::string& line_text(uint64_t offset);
    void ensure_reader();
    void scroll_to_row(int64_t row);
    void open_dialog(bool folder);
    void apply_group(const inspect::Group& g);
    void apply_keyword(const std::string& kw);
    void load_browser_dir(const std::string& dir);
    Color level_color(inspect::Level l) const;

    // line -> file offset, for the shown file
    std::map<uint64_t, uint64_t>& bookmarks();
    void toggle_bookmark();
    void jump_bookmark(int dir); // +1 next, -1 prev
    void go_to_line(uint64_t line, uint64_t offset);
    void export_lines();
    void check_live();
    void toggle_live();
    void run_append(const Job& job, Results& res); // worker
    void apply_append(Results& r);
    int64_t row_of_offset(uint64_t offset) const; // -1 if not shown
    void notify(const std::string& s, bool error = false);

    Ui ui_;
    Window* win_ = nullptr;
    Canvas* c_ = nullptr;
    std::unique_ptr<ThreadPool> pool_;
    bool dirty_ = false;

    std::thread worker_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::unique_ptr<Job> pending_;
    std::unique_ptr<Results> ready_;
    std::atomic<bool> running_{false};
    std::atomic<bool> running_append_{false};
    bool stop_ = false;
    std::chrono::steady_clock::time_point started_;

    std::vector<std::string> paths_;
    std::unique_ptr<Results> cur_;
    size_t file_idx_ = 0;
    TextField search_;
    std::string requested_search_;
    std::chrono::steady_clock::time_point search_edited_;
    bool search_pending_ = false;
    bool case_sensitive_ = false, whole_word_ = false, regex_ = false;
    std::string search_error_; // bad regex
    int level_filter_ = 0;
    bool auto_filter_ = false; // set by open(), not the user

    std::unique_ptr<inspect::Query> hl_query_;
    std::unique_ptr<inspect::Highlighter> hl_;

    // stdin + remote copies, keyed by the shown path (URL without password / "stdin")
    std::map<std::string, std::shared_ptr<io::Source>> sources_;
    std::map<std::string, std::shared_ptr<io::SshTarget>> ssh_paths_;
    std::map<std::string, std::shared_ptr<io::RemoteLogs>> conns_; // "user@host:port"
    mutable std::mutex conns_mu_;
    std::atomic<bool> cancel_job_{false};
    std::string remote_status_; // under mu_
    std::atomic<uint64_t> remote_done_{0}, remote_total_{0};
    std::map<std::string, std::string> source_errors_;
    std::string downloading_; // under mu_
    std::atomic<uint64_t> download_bytes_{0};

    bool remote_open_ = false;
    TextField remote_url_, remote_user_, remote_pass_;
    std::string remote_error_;

    bool live_ = false;
    bool keep_view_ = false; // refresh: keep scroll position
    std::chrono::steady_clock::time_point live_checked_;

    std::unordered_map<std::string, std::map<uint64_t, uint64_t>> bookmarks_;
    uint64_t jump_offset_ = UINT64_MAX;

    std::string notice_;
    bool notice_error_ = false;
    std::chrono::steady_clock::time_point notice_at_;

    double scroll_ = 0; // first visible row
    int64_t selected_ = -1;
    int visible_rows_ = 1;
    double side_scroll_ = 0;
    int side_content_h_ = 0;
    bool want_scroll_to_selection_ = false;

    std::unique_ptr<inspect::LineReader> reader_;
    std::string reader_path_;
    bool reader_stale_ = false; // file grew, reopen (cached texts are still fine)
    std::unordered_map<uint64_t, std::string> text_cache_;
    std::string empty_;

    // detail pane
    int64_t detail_row_ = -2;
    std::vector<std::pair<uint64_t, std::string>> detail_lines_;
    uint64_t detail_line_ = 0;
    uint64_t detail_entry_first_ = 0, detail_entry_last_ = 0;
    std::vector<std::pair<std::string, std::string>> detail_fields_;
    double detail_scroll_ = 0;

    // marks next to the scrollbar, one per pixel
    std::vector<uint8_t> scroll_marks_;
    const void* marks_of_ = nullptr;
    size_t marks_rows_ = 0, marks_bookmarks_ = 0;
    int marks_h_ = 0;

    // dragged in the timeline
    int64_t range_since_ = inspect::kNoTime, range_until_ = inspect::kNoTime;
    bool timeline_drag_ = false;
    int timeline_drag_x_ = 0;

    // file browser
    struct BrowserEntry {
        std::string name;
        bool dir;
        uint64_t size;
    };
    bool browser_open_ = false;
    bool browser_folder_mode_ = false;
    TextField browser_path_;
    std::string browser_dir_;
    std::vector<BrowserEntry> browser_entries_;
    std::string browser_error_;
    int browser_sel_ = -1;
    double browser_scroll_ = 0;

    std::chrono::steady_clock::time_point t0_ = std::chrono::steady_clock::now();
};

} // namespace fastlog::gui
