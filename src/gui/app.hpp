#pragma once

// The FastLog window: welcome screen, analysis view (overview sidebar,
// search/filter bar, timeline, line list, detail pane) and a built-in file
// browser for systems without a native open dialog.

#include "../inspect/inspector.hpp"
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
    // Opens files/folders (analysis runs in the background). Also "-"
    // (standard input) and URLs (http, https, ftp, ftps, sftp), see
    // io/source.hpp.
    void open(const std::vector<std::string>& paths);
    // The "Open from a server" dialog, filled in with `url`.
    void show_remote_dialog(const std::string& url = "");

    // Handles `in` and draws one frame. Returns true if the app changed
    // state and should be drawn again right away.
    bool frame(Canvas& canvas, const Input& in, int scale_percent);
    // How soon the main loop should wake up without input, in ms: while
    // something animates or waits (analysis, search debounce, live mode);
    // -1 = only on input.
    int tick_ms() const;
    bool busy() const; // analysis queued or running
    bool analyzing() const; // a full analysis (not a live update) is queued or running
    Cursor cursor() const { return ui_.cursor; }

    // For screenshots / tests.
    void wait_idle();
    void set_search(const std::string& s);
    void set_level_filter(int f); // 0 all, 1 warnings+, 2 errors
    void select_row(int64_t row);
    void set_regex(bool on) { regex_ = on; }
    void bookmark_selected() { toggle_bookmark(); }
    // Saves the shown lines (see export_lines); returns the status message.
    std::string export_shown() {
        export_lines();
        return notice_;
    }
    void show_browser(const std::string& dir);
    // The time range of the timeline (tests): only lines in [since, until].
    void set_time_range(int64_t since, int64_t until) {
        range_since_ = since;
        range_until_ = until;
        request_analysis();
    }
    // Live mode (tests): switch it, and look for changes now.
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
        bool complete_lines = false; // analyzed up to the last line break (live mode)
        // A live update: the lines appended to some files, to add to the
        // shown results (pieces: file index, analysis of the new part), or
        // need_full if a file was replaced and must be analyzed again.
        bool append = false;
        bool need_full = false;
        std::vector<std::pair<size_t, FileStats>> pieces;
    };
    // A file that grew: analyze it from `from` on.
    struct AppendItem {
        size_t file = 0;
        std::string path;
        uint64_t from = 0, old_size = 0, head_hash = 0;
        uint32_t head_len = 0;
        inspect::EntryState entry;
    };
    struct Job {
        std::vector<std::string> paths;
        std::vector<std::shared_ptr<io::Source>> sources; // per path: a copied (remote) file, or null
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
    void open_remote(); // the dialog's Open button
    std::shared_ptr<io::Source> source_of(const std::string& path) const;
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

    // bookmarks (line -> file offset) of the shown file
    std::map<uint64_t, uint64_t>& bookmarks();
    void toggle_bookmark();
    void jump_bookmark(int dir); // next (+1) / previous (-1) among the shown rows
    void go_to_line(uint64_t line, uint64_t offset);
    void export_lines();
    void check_live();
    void toggle_live();
    void run_append(const Job& job, Results& res); // worker thread
    void apply_append(Results& r);
    int64_t row_of_offset(uint64_t offset) const; // -1 if not among the shown rows
    void notify(const std::string& s, bool error = false);

    Ui ui_;
    Window* win_ = nullptr;
    Canvas* c_ = nullptr;
    std::unique_ptr<ThreadPool> pool_;
    bool dirty_ = false;

    // background analysis
    std::thread worker_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::unique_ptr<Job> pending_;
    std::unique_ptr<Results> ready_;
    std::atomic<bool> running_{false};
    std::atomic<bool> running_append_{false};
    bool stop_ = false;
    std::chrono::steady_clock::time_point started_;

    // what is shown
    std::vector<std::string> paths_;
    std::unique_ptr<Results> cur_;
    size_t file_idx_ = 0;
    TextField search_;
    std::string requested_search_;
    std::chrono::steady_clock::time_point search_edited_;
    bool search_pending_ = false;
    bool case_sensitive_ = false, whole_word_ = false, regex_ = false;
    std::string search_error_; // the regex doesn't compile
    int level_filter_ = 0;
    bool auto_filter_ = false; // filter was chosen by open(), not the user

    // Hits of the shown results' search, for highlighting.
    std::unique_ptr<inspect::Query> hl_query_;
    std::unique_ptr<inspect::Highlighter> hl_;

    // Standard input and remote files, by the path shown for them (a URL
    // without the password, or "stdin"). They are copied to temporary
    // files; in live mode the copies are kept up to date.
    std::map<std::string, std::shared_ptr<io::Source>> sources_;
    std::map<std::string, std::string> source_errors_; // last error shown per source
    std::string downloading_;                // name of the file being copied (worker), under mu_
    std::atomic<uint64_t> download_bytes_{0};

    // "Open from a server" dialog
    bool remote_open_ = false;
    TextField remote_url_, remote_user_, remote_pass_;
    std::string remote_error_;

    // Live mode: analyze again when the files change.
    bool live_ = false;
    bool keep_view_ = false; // the next results are a refresh: keep the position
    std::chrono::steady_clock::time_point live_checked_;

    std::unordered_map<std::string, std::map<uint64_t, uint64_t>> bookmarks_; // per file
    uint64_t jump_offset_ = UINT64_MAX; // select this line once results arrive

    std::string notice_; // status bar message (export)
    bool notice_error_ = false;
    std::chrono::steady_clock::time_point notice_at_;

    double scroll_ = 0;      // first visible row
    int64_t selected_ = -1;
    int visible_rows_ = 1;
    double side_scroll_ = 0;
    int side_content_h_ = 0;
    bool want_scroll_to_selection_ = false;

    std::unique_ptr<inspect::LineReader> reader_;
    std::string reader_path_;
    bool reader_stale_ = false; // the file grew: open it again (the cached texts stay valid)
    std::unordered_map<uint64_t, std::string> text_cache_;
    std::string empty_;

    // detail pane: the selected line's entry (with its stack trace) and the
    // lines around it; the fields of a JSON or key=value line
    int64_t detail_row_ = -2;
    std::vector<std::pair<uint64_t, std::string>> detail_lines_; // line number, text
    uint64_t detail_line_ = 0;
    uint64_t detail_entry_first_ = 0, detail_entry_last_ = 0; // line numbers
    std::vector<std::pair<std::string, std::string>> detail_fields_;
    double detail_scroll_ = 0; // first shown line of detail_lines_

    // error/warning/bookmark marks next to the list's scroll bar, one per pixel
    std::vector<uint8_t> scroll_marks_;
    const void* marks_of_ = nullptr;
    size_t marks_rows_ = 0, marks_bookmarks_ = 0;
    int marks_h_ = 0;

    // time range dragged in the timeline (selects lines by their time)
    int64_t range_since_ = inspect::kNoTime, range_until_ = inspect::kNoTime;
    bool timeline_drag_ = false;
    int timeline_drag_x_ = 0;

    // built-in file browser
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
