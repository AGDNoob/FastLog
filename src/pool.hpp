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

// the only place that creates std::threads. made once in main(). we used to
// spawn threads per big file inside a threaded dir scan -> 85 threads on a
// 12 thread box. never again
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

    // runs fn(i) for [0, count) on the pool + the calling thread, blocks until done.
    // caller helps instead of sleeping, so --threads 1 still works.
    // exceptions: first one is rethrown on the caller after the whole batch is
    // done (a throw in a worker would std::terminate everything)
    template <class F>
    void parallel_for(size_t count, F&& fn) {
        if (count == 0) return;
        // per batch, not per pool. parallel_for nests and a pool-wide slot rethrew
        // other batches' exceptions. fun bug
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
        task(); // already in run_guarded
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
            task();
        }
    }
};

} // namespace fastlog
