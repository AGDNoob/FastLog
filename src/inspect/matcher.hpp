#pragma once

// multi-literal search, "Teddy" (Hyperscan / rust regex). 8 buckets, nibble
// tables for the first 1-4 bytes, pshufb on 32 positions at once, then verify.
// input is upper-cased on the fly, case-sensitive literals get re-checked.
// no AVX2: same tables in a scalar loop

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace fastlog::inspect {

struct Literal {
    std::string text; // utf-8 for non-ascii
    bool case_sensitive = false; // false = ascii letters either case
    uint32_t tag = 0; // returned with each hit
};

struct Hit {
    uint32_t pos;
    uint32_t literal; // into literals()
};

class MultiMatcher {
public:
    // non-empty!
    void build(std::vector<Literal> literals);

    bool empty() const noexcept { return lits_.empty(); }
    const std::vector<Literal>& literals() const noexcept { return lits_; }

    // all hits (overlapping too), by position. n < 4 GiB
    void find(const char* p, size_t n, std::vector<Hit>& out) const;

    // tests compare it against AVX2
    void set_force_scalar(bool on) noexcept { force_scalar_ = on; }

private:
    void find_scalar(const unsigned char* p, size_t begin, size_t n, std::vector<Hit>& out) const;
    void find_avx2(const unsigned char* p, size_t n, std::vector<Hit>& out) const;
    void verify(const unsigned char* p, size_t n, size_t pos, unsigned buckets, std::vector<Hit>& out) const;

    std::vector<Literal> lits_;
    std::vector<std::string> upper_;
    // first 8 bytes in one 64-bit compare, mask clears 0x20 for case-insensitive letters
    std::vector<uint64_t> head_pat_, head_mask_;
    // hash on the first prefix_ bytes so we only compare literals with that prefix
    struct Slot {
        uint32_t key = 0;
        uint32_t first = 0;
        uint32_t count = 0; // 0 = empty
    };
    std::vector<Slot> slots_; // power of two
    std::vector<uint32_t> by_prefix_;
    uint32_t key_mask_ = 0;
    std::vector<uint32_t> bucket_members_[8];
    int prefix_ = 1; // 1..4
    // duplicated into both lanes, pshufb is per lane
    alignas(32) unsigned char lo_[4][32] = {};
    alignas(32) unsigned char hi_[4][32] = {};
    // exact masks for 0x20..0x5F (nearly all log text). the lo/hi AND
    // over-approximates and lets way too many letters through
    alignas(32) unsigned char exact_[4][4][32] = {};
    unsigned char byte_mask_[4][256] = {};
    bool force_scalar_ = false;
};

inline unsigned char ascii_upper(unsigned char c) noexcept {
    return (c >= 'a' && c <= 'z') ? static_cast<unsigned char>(c - 32) : c;
}

} // namespace fastlog::inspect
