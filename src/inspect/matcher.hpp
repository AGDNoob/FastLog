#pragma once

// Multi-literal substring search: finds every occurrence of any of up to a
// few hundred literals in one pass over the text.
//
// Algorithm: "Teddy" (from Intel's Hyperscan, also used by Rust's regex
// crate). Literals are spread over 8 buckets; for each of the first 1-4
// bytes of a literal, two 16-entry nibble tables say which buckets have that
// byte there. With AVX2, 32 positions are tested at once with pshufb
// lookups; only positions where some bucket survives all prefix bytes are
// verified against that bucket's literals. Input is ASCII-upper-cased on the
// fly, so the same tables serve case-insensitive literals; case-sensitive
// ones are re-checked exactly during verification.
//
// Without AVX2 the same tables drive a scalar loop (one lookup per byte and
// prefix position) -- slower, same results.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace fastlog::inspect {

struct Literal {
    std::string text;           // as given (bytes; UTF-8 for non-ASCII)
    bool case_sensitive = false; // false: ASCII letters match either case
    uint32_t tag = 0;           // caller's id, returned with each hit
};

struct Hit {
    uint32_t pos;     // offset of the first byte in the scanned text
    uint32_t literal; // index into MultiMatcher::literals()
};

class MultiMatcher {
public:
    // Literals must be non-empty.
    void build(std::vector<Literal> literals);

    bool empty() const noexcept { return lits_.empty(); }
    const std::vector<Literal>& literals() const noexcept { return lits_; }

    // Appends every occurrence (overlapping ones too) of every literal in
    // [p, p + n) to `out`, ordered by position. n must be < 4 GiB.
    void find(const char* p, size_t n, std::vector<Hit>& out) const;

    // Forces the scalar path (tests compare it against the AVX2 path).
    void set_force_scalar(bool on) noexcept { force_scalar_ = on; }

private:
    void find_scalar(const unsigned char* p, size_t begin, size_t n, std::vector<Hit>& out) const;
    void find_avx2(const unsigned char* p, size_t n, std::vector<Hit>& out) const;
    void verify(const unsigned char* p, size_t n, size_t pos, unsigned buckets, std::vector<Hit>& out) const;

    std::vector<Literal> lits_;
    std::vector<std::string> upper_;           // ASCII-upper-cased literal text
    // Fast verification of a literal's first (up to) 8 bytes with one
    // 64-bit compare: (input & mask) == pattern. For case-insensitive
    // letters the mask clears bit 0x20, which maps exactly the lower- and
    // upper-case form of that letter onto the pattern byte.
    std::vector<uint64_t> head_pat_, head_mask_;
    // Candidates are verified via a hash table on their first `prefix_`
    // bytes (upper-cased): only literals with exactly that prefix are
    // compared, instead of every literal of the candidate's buckets.
    struct Slot {
        uint32_t key = 0;
        uint32_t first = 0; // into by_prefix_
        uint32_t count = 0; // 0 = empty slot
    };
    std::vector<Slot> slots_; // power of two
    std::vector<uint32_t> by_prefix_;
    uint32_t key_mask_ = 0;
    std::vector<uint32_t> bucket_members_[8];  // literal indices per bucket
    int prefix_ = 1;                           // bytes tested before verifying: 1..4
    // Nibble tables per prefix position, each 16 entries duplicated into
    // both 128-bit lanes (pshufb works per lane).
    alignas(32) unsigned char lo_[4][32] = {};
    alignas(32) unsigned char hi_[4][32] = {};
    // Exact bucket masks for bytes 0x20..0x5F (after upper-casing: blanks,
    // punctuation, digits, letters -- nearly all log text), one 16-entry
    // table per high nibble 2..5. The lo/hi tables above only cover the
    // rest: their AND over-approximates (any low nibble x any high nibble),
    // which for letters lets far too many positions through.
    alignas(32) unsigned char exact_[4][4][32] = {};
    unsigned char byte_mask_[4][256] = {};     // scalar: buckets per (position, input byte)
    bool force_scalar_ = false;
};

inline unsigned char ascii_upper(unsigned char c) noexcept {
    return (c >= 'a' && c <= 'z') ? static_cast<unsigned char>(c - 32) : c;
}

} // namespace fastlog::inspect
