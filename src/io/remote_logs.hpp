#pragma once
// window side of ssh:// - one connection to fastlog --serve on the server.
// thread safe, requests can come from several threads at once

#include "ssh.hpp"
#include "wire.hpp"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fastlog::io {

class RemoteLogs {
public:
    ~RemoteLogs();

    // blocks until it runs on the server or failed
    bool connect(const SshTarget& t, std::string& error, const std::function<void(const std::string&)>& status = {});
    bool alive() const { return alive_; }
    const SshTarget& target() const { return target_; }
    const std::string& server_name() const { return server_name_; }

    struct Analysis {
        std::vector<FileStats> files;
        std::vector<std::string> errors; // not found etc
        bool directory = false;
    };
    // cancel -> returns false, "stopped". progress ~4x per second
    bool analyze(const std::vector<std::string>& paths, bool multi, const inspect::Options& o, bool complete_lines,
                 size_t keep_groups, Analysis& out, std::string& error, const std::atomic<bool>* cancel = nullptr,
                 const std::function<void(uint64_t, uint64_t)>& progress = {});
    // UINT64_MAX = gone
    bool sizes(const std::vector<std::string>& paths, std::vector<uint64_t>& out, std::string& error);

    enum class Part { Ok, NeedFull, Failed };
    // NeedFull if the head changed or it got shorter
    Part part(const std::string& path, uint64_t from, const inspect::EntryState& entry, uint32_t head_len,
              uint64_t head_hash, uint64_t old_size, const inspect::Options& o, FileStats& out, std::string& error);

    bool texts(const std::string& path, int encoding, uint64_t data_start, const std::vector<uint64_t>& offsets,
               uint32_t max_bytes, std::vector<std::string>& out, std::vector<bool>& truncated, std::string& error,
               unsigned timeout_ms = 15000);
    bool around(const std::string& path, int encoding, uint64_t data_start, uint64_t offset, unsigned before, unsigned after,
                std::vector<uint64_t>& prev, std::vector<uint64_t>& next, std::string& error);

private:
    struct Call {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        uint8_t type = 0;
        std::string payload;
        std::vector<std::string> files;
        size_t files_bytes = 0;
        std::function<void(uint64_t, uint64_t)> progress;
    };
    bool call(uint8_t type, const std::string& payload, std::string& answer, std::string& error,
              const std::atomic<bool>* cancel = nullptr, const std::function<void(uint64_t, uint64_t)>& progress = {},
              unsigned timeout_ms = 0, std::vector<std::string>* files = nullptr);
    void read_loop();

    SshTarget target_;
    SshAgent agent_;
    std::thread reader_;
    std::atomic<bool> alive_{false};
    std::mutex write_mu_;
    std::mutex calls_mu_;
    std::map<uint32_t, std::shared_ptr<Call>> calls_;
    uint32_t next_id_ = 1;
    std::string server_name_;
    std::string lost_;
};

} // namespace fastlog::io
