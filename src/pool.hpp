#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace fastlog {

// Fixed-size worker pool: the ONE place in the codebase that ever creates
// std::thread objects. Created exactly once in main() and passed down by
// reference to Analyzer::analyze_file/analyze_directory. This replaces
// the pre-rewrite pattern of spawning a fresh batch of std::threads
// inside analyze_file for every file >= the split threshold: when
// analyze_directory's own (also freshly-spawned) worker threads each
// called analyze_file on a large file, the result was up to
// num_threads^2 OS threads for one directory scan (measured:
// 85 peak threads for a 12-file/12-thread run). With a single shared pool, the
// process creates at most num_threads-1 extra OS threads for its entire
// lifetime, no matter how directory- and intra-file-level parallelism are
// combined (see analyzer.cpp for how the two are kept from nesting).
class ThreadPool {
public:
    explicit ThreadPool(unsigned num_threads) {
        if (num_threads == 0) num_threads = 1;
        workers_.reserve(num_threads > 0 ? num_threads - 1 : 0);
        for (unsigned i = 1; i < num_threads; ++i) {
            workers_.emplace_back([this] { worker_loop(); });
        }
    }

    ~ThreadPool() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        for (auto& t : workers_) t.join();
    }

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    unsigned size() const noexcept { return static_cast<unsigned>(workers_.size() + 1); }

    // Runs fn(i) for every i in [0, count), distributing the work across
    // all pool threads PLUS the calling thread, and blocks the calling
    // thread until every invocation has completed. Safe to call with
    // count == 0 (no-op) or count == 1 (runs fn(0) directly, no queueing).
    //
    // The calling thread actively helps drain the task queue instead of
    // sleeping, so a single-thread pool (`--threads 1`, or a pool built
    // with hardware_concurrency() == 1) still makes progress through this
    // same code path, and the thread that called parallel_for is never
    // idle while its own batch is still running.
    //
    // fn is expected to be noexcept in spirit -- callers in this codebase
    // (see analyzer.cpp) catch their own routine failures (a file that
    // can't be opened, etc.) internally and record them in the result
    // rather than throwing, so a bad file doesn't abort the rest of a
    // batch. If fn DOES throw anyway, the exception is caught here (never
    // escapes a worker thread -- a worker thread throwing would call
    // std::terminate and kill the whole process, as the old per-file
    // std::thread workers did), the
    // first one seen is remembered, and it is rethrown on the calling
    // thread only after every task in this batch has finished (so one
    // failing task doesn't cut its siblings off mid-batch).
    template <class F>
    void parallel_for(size_t count, F&& fn) {
        if (count == 0) return;
        // Error slot is per batch, not per pool: parallel_for can nest (a
        // worker running a task may itself call parallel_for, see
        // analyze_directory), and a pool-wide slot let one batch rethrow --
        // or swallow -- an exception that belonged to another batch.
        auto error = std::make_shared<BatchError>();
        if (count == 1) {
            run_guarded(fn, 0, *error);
            error->rethrow_if_any();
            return;
        }

        auto remaining = std::make_shared<std::atomic<size_t>>(count);
        auto done_mutex = std::make_shared<std::mutex>();
        auto done_cv = std::make_shared<std::condition_variable>();

        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (size_t i = 0; i < count; ++i) {
                queue_.emplace_back([&fn, i, remaining, done_mutex, done_cv, error] {
                    run_guarded(fn, i, *error);
                    if (remaining->fetch_sub(1, std::memory_order_acq_rel) == 1) {
                        std::lock_guard<std::mutex> lk(*done_mutex);
                        done_cv->notify_all();
                    }
                });
            }
        }
        cv_.notify_all();

        while (remaining->load(std::memory_order_acquire) != 0) {
            if (!try_run_one()) {
                std::unique_lock<std::mutex> lk(*done_mutex);
                done_cv->wait_for(lk, std::chrono::milliseconds(1),
                                   [&] { return remaining->load(std::memory_order_acquire) == 0; });
            }
        }
        error->rethrow_if_any();
    }

private:
    std::deque<std::function<void()>> queue_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<std::thread> workers_;
    bool stop_ = false;

    // First exception observed by any task of ONE parallel_for batch,
    // surfaced to that call's caller once every task has finished.
    struct BatchError {
        std::mutex mutex;
        std::exception_ptr first;

        void rethrow_if_any() {
            std::exception_ptr err;
            {
                std::lock_guard<std::mutex> lock(mutex);
                err = first;
            }
            if (err) std::rethrow_exception(err);
        }
    };

    template <class F>
    static void run_guarded(F&& fn, size_t i, BatchError& error) noexcept {
        try {
            fn(i);
        } catch (...) {
            std::lock_guard<std::mutex> lock(error.mutex);
            if (!error.first) error.first = std::current_exception();
        }
    }

    bool try_run_one() {
        std::function<void()> task;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (queue_.empty()) return false;
            task = std::move(queue_.front());
            queue_.pop_front();
        }
        task(); // already wrapped in run_guarded by the lambda built in parallel_for
        return true;
    }

    void worker_loop() {
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this] { return stop_ || !queue_.empty(); });
                if (stop_ && queue_.empty()) return;
                task = std::move(queue_.front());
                queue_.pop_front();
            }
            task(); // wrapped by run_guarded already; never throws past here
        }
    }
};

} // namespace fastlog
