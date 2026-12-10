#pragma once
// window <-> fastlog --serve. frames: [len u32][id u32][type u8][payload],
// little endian, varints. the Reader checks everything, damaged frames just fail

#include "../inspect/inspector.hpp"
#include "../stats.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace fastlog::io::wire {

constexpr uint32_t kMaxFrame = 512u << 20;
constexpr uint32_t kVersion = 1;

enum Type : uint8_t {
    // window -> server
    kHello = 1, // -> version, threads, hostname
    kAnalyze = 2, // -> kProgress*, kFile*, kOk
    kSizes = 3, // UINT64_MAX = gone
    kPart = 4,
    kTexts = 5, // big answers come partial, ask again
    kAround = 6,
    kCancel = 7, // no answer
    // server -> window
    kOk = 0x81,
    kProgress = 0x82,
    kError = 0x83,
    kFile = 0x84, // one per file, for kAnalyze
};
constexpr size_t kMaxAnswer = 32u << 20; // roughly

class Writer {
public:
    void u8(uint8_t v) { b_.push_back(static_cast<char>(v)); }
    void boolean(bool v) { u8(v ? 1 : 0); }
    void var(uint64_t v); // LEB128
    void svar(int64_t v); // zigzag
    void f64(double v);
    void str(const std::string& s);
    void strs(const std::vector<std::string>& v);
    std::string& data() { return b_; }

private:
    std::string b_;
};

class Reader {
public:
    Reader(const char* p, size_t n) : p_(p), n_(n) {}
    uint8_t u8();
    bool boolean() { return u8() != 0; }
    uint64_t var();
    int64_t svar();
    double f64();
    std::string str();
    std::vector<std::string> strs();
    // more than the rest of the frame could hold -> fail
    size_t count(size_t min_bytes = 1);
    bool ok() const { return ok_; }
    bool at_end() const { return pos_ == n_; }
    void fail() { ok_ = false; }

private:
    const char* p_;
    size_t n_, pos_ = 0;
    bool ok_ = true;
};

void put(Writer& w, const inspect::Options& o);
void put(Writer& w, const inspect::EntryState& e);
void put(Writer& w, const FileStats& f);
bool get(Reader& r, inspect::Options& o);
bool get(Reader& r, inspect::EntryState& e);
bool get(Reader& r, FileStats& f);

std::string frame(uint32_t id, uint8_t type, const std::string& payload);

} // namespace fastlog::io::wire
