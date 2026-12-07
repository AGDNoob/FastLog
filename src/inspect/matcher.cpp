#include "matcher.hpp"
#include "../kernel/dispatch.hpp"

#include <algorithm>
#include <cstring>
#include <numeric>

#ifdef FASTLOG_BENCH_COUNTERS
unsigned long long g_cand = 0, g_ver = 0;
#define FL_COUNT(x) (++x)
#else
#define FL_COUNT(x) ((void)0)
#endif

namespace fastlog::inspect {

void MultiMatcher::build(std::vector<Literal> literals) {
    lits_ = std::move(literals);
    upper_.clear();
    head_pat_.clear();
    head_mask_.clear();
    for (auto& m : bucket_members_) m.clear();
    std::memset(lo_, 0, sizeof(lo_));
    std::memset(hi_, 0, sizeof(hi_));
    std::memset(byte_mask_, 0, sizeof(byte_mask_));
    std::memset(exact_, 0, sizeof(exact_));
    if (lits_.empty()) return;

    size_t shortest = SIZE_MAX;
    for (const auto& l : lits_) {
        std::string u = l.text;
        for (char& c : u) c = static_cast<char>(ascii_upper(static_cast<unsigned char>(c)));
        uint64_t pat = 0, mask = 0;
        for (size_t k = 0; k < std::min<size_t>(8, u.size()); ++k) {
            const auto c = static_cast<unsigned char>(l.case_sensitive ? l.text[k] : u[k]);
            const bool letter = !l.case_sensitive && c >= 'A' && c <= 'Z';
            pat |= uint64_t(c) << (8 * k);
            mask |= uint64_t(letter ? 0xDF : 0xFF) << (8 * k);
        }
        head_pat_.push_back(pat);
        head_mask_.push_back(mask);
        upper_.push_back(std::move(u));
        shortest = std::min(shortest, l.text.size());
    }
    prefix_ = static_cast<int>(std::min<size_t>(4, std::max<size_t>(1, shortest)));

    // Literals with similar prefixes share a bucket, which keeps each
    // bucket's nibble sets small (fewer false candidates).
    std::vector<uint32_t> order(lits_.size());
    std::iota(order.begin(), order.end(), 0u);
    std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
        return upper_[a].compare(0, prefix_, upper_[b], 0, prefix_) < 0;
    });
    const size_t buckets = std::min<size_t>(8, order.size());
    for (size_t i = 0; i < order.size(); ++i) {
        const size_t b = i * buckets / order.size();
        bucket_members_[b].push_back(order[i]);
        const std::string& u = upper_[order[i]];
        for (int k = 0; k < prefix_; ++k) {
            const auto c = static_cast<unsigned char>(u[k]);
            lo_[k][c & 15] |= static_cast<unsigned char>(1u << b);
            hi_[k][c >> 4] |= static_cast<unsigned char>(1u << b);
        }
    }
    for (int k = 0; k < prefix_; ++k) {
        std::memcpy(lo_[k] + 16, lo_[k], 16);
        std::memcpy(hi_[k] + 16, hi_[k], 16);
    }
    // Prefix hash table for verification.
    key_mask_ = prefix_ == 4 ? 0xFFFFFFFFu : ((1u << (8 * prefix_)) - 1);
    auto key_of = [&](const std::string& u) {
        uint32_t k = 0;
        for (int i = 0; i < prefix_; ++i) k |= uint32_t(static_cast<unsigned char>(u[i])) << (8 * i);
        return k;
    };
    std::vector<uint32_t> by_key(lits_.size());
    std::iota(by_key.begin(), by_key.end(), 0u);
    std::sort(by_key.begin(), by_key.end(), [&](uint32_t a, uint32_t b) { return key_of(upper_[a]) < key_of(upper_[b]); });
    by_prefix_ = by_key;
    size_t cap = 16;
    while (cap < lits_.size() * 4) cap *= 2;
    slots_.assign(cap, Slot{});
    for (size_t i = 0; i < by_key.size();) {
        const uint32_t key = key_of(upper_[by_key[i]]);
        size_t j = i;
        while (j < by_key.size() && key_of(upper_[by_key[j]]) == key) ++j;
        size_t h = ((key * 0x9E3779B1u) >> 16) & (cap - 1);
        while (slots_[h].count) h = (h + 1) & (cap - 1);
        slots_[h] = {key, static_cast<uint32_t>(i), static_cast<uint32_t>(j - i)};
        i = j;
    }

    // Exact per-byte masks (scalar path and the 0x20..0x5F AVX2 tables).
    for (size_t i = 0; i < order.size(); ++i) {
        const size_t b = i * buckets / order.size();
        const std::string& u = upper_[order[i]];
        for (int k = 0; k < prefix_; ++k) {
            const auto c = static_cast<unsigned char>(u[k]);
            for (int x = 0; x < 256; ++x) {
                if (ascii_upper(static_cast<unsigned char>(x)) == c) byte_mask_[k][x] |= static_cast<unsigned char>(1u << b);
            }
            if (c >= 0x20 && c < 0x60) {
                exact_[k][(c >> 4) - 2][c & 15] |= static_cast<unsigned char>(1u << b);
                exact_[k][(c >> 4) - 2][16 + (c & 15)] |= static_cast<unsigned char>(1u << b);
            }
        }
    }
}

inline void MultiMatcher::verify(const unsigned char* p, size_t n, size_t pos, unsigned /*buckets*/,
                                 std::vector<Hit>& out) const {
    if (n - pos < static_cast<size_t>(prefix_)) return;
    uint32_t key = 0;
    for (int i = 0; i < prefix_; ++i) key |= uint32_t(ascii_upper(p[pos + i])) << (8 * i);
    const size_t cap_mask = slots_.size() - 1;
    size_t h = ((key * 0x9E3779B1u) >> 16) & cap_mask;
    while (slots_[h].count && slots_[h].key != key) h = (h + 1) & cap_mask;
    const Slot& slot = slots_[h];
    {
        for (uint32_t x = slot.first; x < slot.first + slot.count; ++x) {
            const uint32_t li = by_prefix_[x];
            FL_COUNT(g_ver);
            const std::string& u = upper_[li];
            const size_t len = u.size();
            if (len > n - pos) continue;
            size_t k = 0;
            if (n - pos >= 8) {
                uint64_t w;
                std::memcpy(&w, p + pos, 8);
                if ((w & head_mask_[li]) != head_pat_[li]) continue;
                k = std::min<size_t>(8, len);
            }
            bool eq = true;
            if (lits_[li].case_sensitive) {
                eq = std::memcmp(p + pos + k, lits_[li].text.data() + k, len - k) == 0;
            } else {
                for (; k < len; ++k) {
                    if (ascii_upper(p[pos + k]) != static_cast<unsigned char>(u[k])) { eq = false; break; }
                }
            }
            if (eq) out.push_back({static_cast<uint32_t>(pos), li});
        }
    }
}

void MultiMatcher::find_scalar(const unsigned char* p, size_t begin, size_t n, std::vector<Hit>& out) const {
    if (n < static_cast<size_t>(prefix_)) return;
    const size_t last = n - static_cast<size_t>(prefix_);
    for (size_t i = begin; i <= last; ++i) {
        unsigned m = byte_mask_[0][p[i]];
        if (!m) continue;
        for (int k = 1; k < prefix_ && m; ++k) m &= byte_mask_[k][p[i + k]];
        if (m) verify(p, n, i, m, out);
    }
}

#if FASTLOG_X86
#include <immintrin.h>

#define FASTLOG_TEDDY __attribute__((target("avx2,bmi")))

FASTLOG_TEDDY
static inline __m256i teddy_fold(__m256i v) noexcept {
    const __m256i x = _mm256_sub_epi8(v, _mm256_set1_epi8('a'));
    const __m256i is_lower = _mm256_cmpeq_epi8(_mm256_min_epu8(x, _mm256_set1_epi8(25)), x);
    return _mm256_sub_epi8(v, _mm256_and_si256(is_lower, _mm256_set1_epi8(0x20)));
}

FASTLOG_TEDDY
void MultiMatcher::find_avx2(const unsigned char* p, size_t n, std::vector<Hit>& out) const {
    const __m256i nib = _mm256_set1_epi8(0x0F);
    __m256i lo[4], hi[4], ex[4][4];
    for (int k = 0; k < prefix_; ++k) {
        lo[k] = _mm256_load_si256(reinterpret_cast<const __m256i*>(lo_[k]));
        hi[k] = _mm256_load_si256(reinterpret_cast<const __m256i*>(hi_[k]));
        for (int h = 0; h < 4; ++h) ex[k][h] = _mm256_load_si256(reinterpret_cast<const __m256i*>(exact_[k][h]));
    }
    const __m256i h4 = _mm256_set1_epi8(4), h5 = _mm256_set1_epi8(5);
    alignas(32) unsigned char cand[32];
    size_t i = 0;
    // Each step loads bytes [i, i + 32 + prefix - 1).
    const size_t pre = static_cast<size_t>(prefix_);
    while (i + 32 + pre - 1 <= n) {
        __m256i res = _mm256_set1_epi8(-1);
        for (size_t k = 0; k < pre; ++k) {
            const __m256i v = teddy_fold(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i + k)));
            const __m256i lon = _mm256_and_si256(v, nib);
            const __m256i hin = _mm256_and_si256(_mm256_srli_epi16(v, 4), nib);
            __m256i m = _mm256_and_si256(_mm256_shuffle_epi8(lo[k], lon), _mm256_shuffle_epi8(hi[k], hin));
            // Letters (0x40..0x5F after upper-casing) get exact masks; the
            // nibble AND is exact enough for everything else.
            m = _mm256_blendv_epi8(m, _mm256_shuffle_epi8(ex[k][2], lon), _mm256_cmpeq_epi8(hin, h4));
            m = _mm256_blendv_epi8(m, _mm256_shuffle_epi8(ex[k][3], lon), _mm256_cmpeq_epi8(hin, h5));
            res = _mm256_and_si256(res, m);
        }
        uint32_t any = ~static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(res, _mm256_setzero_si256())));
        if (any) {
            _mm256_store_si256(reinterpret_cast<__m256i*>(cand), res);
            while (any) {
                const unsigned j = static_cast<unsigned>(__builtin_ctz(any));
                any &= any - 1;
                FL_COUNT(g_cand); verify(p, n, i + j, cand[j], out);
            }
        }
        i += 32;
    }
    find_scalar(p, i, n, out);
}
#else
void MultiMatcher::find_avx2(const unsigned char* p, size_t n, std::vector<Hit>& out) const {
    find_scalar(p, 0, n, out);
}
#endif // FASTLOG_X86

void MultiMatcher::find(const char* p, size_t n, std::vector<Hit>& out) const {
    if (lits_.empty() || n == 0) return;
    const auto* u = reinterpret_cast<const unsigned char*>(p);
    static const bool avx2 = kernel::cpu_supports_avx2();
    if (avx2 && !force_scalar_) {
        find_avx2(u, n, out);
    } else {
        find_scalar(u, 0, n, out);
    }
}

} // namespace fastlog::inspect
