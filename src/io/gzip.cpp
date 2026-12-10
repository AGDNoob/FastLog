#include "gzip.hpp"
#include "../platform/platform.hpp"
#include "temp_files.hpp"

#include <cstring>
#include <vector>

namespace fastlog::io {

namespace {

// crc32, slicing by 8

struct CrcTables {
    uint32_t t[8][256];
    CrcTables() {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[0][i] = c;
        }
        for (uint32_t i = 0; i < 256; ++i) {
            for (int s = 1; s < 8; ++s) t[s][i] = (t[s - 1][i] >> 8) ^ t[0][t[s - 1][i] & 0xFF];
        }
    }
};

uint32_t crc32_update(uint32_t crc, const unsigned char* p, size_t n) {
    static const CrcTables tab;
    const auto& t = tab.t;
    crc = ~crc;
    while (n >= 8) {
        uint32_t a, b;
        std::memcpy(&a, p, 4);
        std::memcpy(&b, p + 4, 4);
        a ^= crc; // little endian
        crc = t[7][a & 0xFF] ^ t[6][(a >> 8) & 0xFF] ^ t[5][(a >> 16) & 0xFF] ^ t[4][a >> 24] ^ t[3][b & 0xFF] ^
              t[2][(b >> 8) & 0xFF] ^ t[1][(b >> 16) & 0xFF] ^ t[0][b >> 24];
        p += 8;
        n -= 8;
    }
    while (n--) crc = t[0][(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

struct Source {
    virtual ~Source() = default;
    virtual size_t read(unsigned char* buf, size_t cap) = 0;
};
struct Sink {
    virtual ~Sink() = default;
    virtual bool write(const unsigned char* p, size_t n) = 0;
};

struct FileSource : Source {
    platform::InputFile f;
    uint64_t off = 0;
    size_t read(unsigned char* buf, size_t cap) override {
        const size_t got = f.read_at(off, reinterpret_cast<char*>(buf), cap);
        off += got;
        return got;
    }
};
// checks free space every 64 MB, stops before kMinFreeBytes
struct FileSink : Sink {
    platform::OutputFile f;
    std::filesystem::path dir;
    uint64_t since_check = 0;
    bool disk_full = false;
    bool write(const unsigned char* p, size_t n) override {
        since_check += n;
        if (since_check >= (64u << 20)) {
            since_check = 0;
            if (platform::free_space(dir) < kMinFreeBytes + (64u << 20)) {
                disk_full = true;
                return false;
            }
        }
        return f.write(reinterpret_cast<const char*>(p), n);
    }
};
struct MemSource : Source {
    const unsigned char* p;
    size_t n, pos = 0;
    MemSource(const unsigned char* p_, size_t n_) : p(p_), n(n_) {}
    size_t read(unsigned char* buf, size_t cap) override {
        const size_t k = std::min(cap, n - pos);
        std::memcpy(buf, p + pos, k);
        pos += k;
        return k;
    }
};
struct MemSink : Sink {
    std::string& s;
    explicit MemSink(std::string& s_) : s(s_) {}
    bool write(const unsigned char* p, size_t n) override {
        s.append(reinterpret_cast<const char*>(p), n);
        return true;
    }
};

// inflate

constexpr int kFastBits = 10;
constexpr size_t kWindow = 32768;
constexpr size_t kOutBuf = 4u << 20;

struct Huffman {
    uint16_t count[16];
    uint16_t symbol[320];
    uint16_t fast[1 << kFastBits]; // (len << 9) | sym, 0 = longer code
};

bool build(Huffman& h, const uint8_t* lens, int n) {
    std::memset(h.count, 0, sizeof(h.count));
    for (int s = 0; s < n; ++s) h.count[lens[s]]++;
    h.count[0] = 0;
    int left = 1;
    for (int len = 1; len < 16; ++len) {
        left <<= 1;
        left -= h.count[len];
        if (left < 0) return false; // over-subscribed
    }
    uint16_t offs[16] = {};
    for (int len = 1; len < 15; ++len) offs[len + 1] = static_cast<uint16_t>(offs[len] + h.count[len]);
    for (int s = 0; s < n; ++s) {
        if (lens[s]) h.symbol[offs[lens[s]]++] = static_cast<uint16_t>(s);
    }
    std::memset(h.fast, 0, sizeof(h.fast));
    uint32_t next[16] = {};
    uint32_t code = 0;
    for (int len = 1; len < 16; ++len) {
        code = (code + h.count[len - 1]) << 1;
        next[len] = code;
    }
    for (int s = 0; s < n; ++s) {
        const int len = lens[s];
        if (!len) continue;
        const uint32_t c = next[len]++;
        if (len > kFastBits) continue;
        uint32_t rev = 0;
        for (int k = 0; k < len; ++k) rev |= ((c >> k) & 1) << (len - 1 - k);
        for (uint32_t j = rev; j < (1u << kFastBits); j += 1u << len) h.fast[j] = static_cast<uint16_t>((len << 9) | s);
    }
    return true;
}

const uint16_t kLenBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                               35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
const uint8_t kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
const uint16_t kDistBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
                                257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
const uint8_t kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

class Gunzip {
public:
    Gunzip(Source& src, Sink& dst) : src_(src), dst_(dst), in_(1u << 20), out_(kOutBuf) {}

    bool run(std::string& err, uint64_t& total) {
        bool first = true;
        for (;;) {
            if (!first && at_end()) break;
            const int id1 = byte(), id2 = byte();
            if (bad_ || id1 != 0x1F || id2 != 0x8B) {
                if (first) return fail(err, "not a gzip file");
                break; // junk after the last member, ignore
            }
            if (byte() != 8) return fail(err, "unknown compression method");
            const int flg = byte();
            for (int k = 0; k < 6; ++k) byte(); // mtime, xfl, os
            if (flg & 4) {
                const int xlen = byte() | (byte() << 8);
                for (int k = 0; k < xlen && !bad_; ++k) byte();
            }
            if (flg & 8) while (!bad_ && byte() != 0) {}
            if (flg & 16) while (!bad_ && byte() != 0) {}
            if (flg & 2) { byte(); byte(); }
            if (bad_) return fail(err, "damaged gzip header");

            crc_ = 0;
            member_bytes_ = 0;
            if (!inflate(err)) return false;
            if (!flush(0)) return fail(err, "cannot write the decompressed data");
            uint32_t crc = 0, size = 0;
            for (int k = 0; k < 4; ++k) crc |= static_cast<uint32_t>(byte()) << (8 * k);
            for (int k = 0; k < 4; ++k) size |= static_cast<uint32_t>(byte()) << (8 * k);
            if (bad_) return fail(err, "file is truncated");
            if (crc != crc_ || size != static_cast<uint32_t>(member_bytes_)) return fail(err, "checksum mismatch (damaged file)");
            total += member_bytes_;
            out_len_ = 0;
            first = false;
        }
        return true;
    }

private:
    bool fail(std::string& err, const char* m) {
        if (err.empty()) err = m;
        return false;
    }

    bool more() {
        in_len_ = src_.read(in_.data(), in_.size());
        in_pos_ = 0;
        return in_len_ > 0;
    }
    inline void refill() {
        while (bitcnt_ <= 56) {
            if (in_pos_ >= in_len_ && !more()) return;
            bitbuf_ |= static_cast<uint64_t>(in_[in_pos_++]) << bitcnt_;
            bitcnt_ += 8;
        }
    }
    inline uint32_t bits(int n) {
        if (bitcnt_ < n) refill();
        if (bitcnt_ < n) {
            bad_ = true;
            return 0;
        }
        const uint32_t v = static_cast<uint32_t>(bitbuf_ & ((1ull << n) - 1));
        bitbuf_ >>= n;
        bitcnt_ -= n;
        return v;
    }
    int byte() {
        const int drop = bitcnt_ % 8;
        bitbuf_ >>= drop;
        bitcnt_ -= drop;
        return static_cast<int>(bits(8));
    }
    bool at_end() {
        const int drop = bitcnt_ % 8;
        bitbuf_ >>= drop;
        bitcnt_ -= drop;
        refill();
        return bitcnt_ == 0;
    }

    inline int decode(const Huffman& h) {
        if (bitcnt_ < 15) refill();
        const uint16_t e = h.fast[bitbuf_ & ((1u << kFastBits) - 1)];
        if (e) {
            const int len = e >> 9;
            if (len > bitcnt_) {
                bad_ = true;
                return -1;
            }
            bitbuf_ >>= len;
            bitcnt_ -= len;
            return e & 511;
        }
        int code = 0, first = 0, index = 0;
        for (int len = 1; len < 16; ++len) {
            if (bitcnt_ == 0) {
                bad_ = true;
                return -1;
            }
            code |= static_cast<int>(bitbuf_ & 1);
            bitbuf_ >>= 1;
            --bitcnt_;
            const int count = h.count[len];
            if (code - count < first) return h.symbol[index + (code - first)];
            index += count;
            first += count;
            first <<= 1;
            code <<= 1;
        }
        bad_ = true;
        return -1;
    }

    // keeps the last `keep` bytes as the window
    bool flush(size_t keep) {
        const size_t n = out_len_ - flushed_;
        if (n) {
            crc_ = crc32_update(crc_, out_.data() + flushed_, n);
            member_bytes_ += n;
            if (!dst_.write(out_.data() + flushed_, n)) return false;
        }
        if (keep == 0) {
            out_len_ = flushed_ = 0;
        } else if (out_len_ > keep) {
            std::memmove(out_.data(), out_.data() + out_len_ - keep, keep);
            out_len_ = flushed_ = keep;
        } else {
            flushed_ = out_len_;
        }
        return true;
    }
    inline bool room(size_t n) {
        if (out_len_ + n <= out_.size()) return true;
        return flush(kWindow);
    }

    bool codes(const Huffman& lit, const Huffman& dist, std::string& err) {
        for (;;) {
            int sym = decode(lit);
            if (sym < 0) return fail(err, "damaged compressed data");
            if (sym < 256) {
                if (!room(1)) return fail(err, "cannot write the decompressed data");
                out_[out_len_++] = static_cast<unsigned char>(sym);
                continue;
            }
            if (sym == 256) return true;
            sym -= 257;
            if (sym >= 29) return fail(err, "damaged compressed data");
            const size_t len = kLenBase[sym] + bits(kLenExtra[sym]);
            const int ds = decode(dist);
            if (ds < 0 || ds >= 30) return fail(err, "damaged compressed data");
            const size_t d = kDistBase[ds] + bits(kDistExtra[ds]);
            if (bad_) return fail(err, "file is truncated");
            if (!room(len)) return fail(err, "cannot write the decompressed data");
            if (d > out_len_ || d > kWindow) return fail(err, "damaged compressed data (distance)");
            unsigned char* o = out_.data() + out_len_;
            const unsigned char* s = o - d;
            if (d >= len) {
                std::memcpy(o, s, len);
            } else {
                for (size_t k = 0; k < len; ++k) o[k] = s[k];
            }
            out_len_ += len;
        }
    }

    bool inflate(std::string& err) {
        static const struct Fixed {
            Huffman lit, dist;
            Fixed() {
                uint8_t l[288];
                for (int i = 0; i < 144; ++i) l[i] = 8;
                for (int i = 144; i < 256; ++i) l[i] = 9;
                for (int i = 256; i < 280; ++i) l[i] = 7;
                for (int i = 280; i < 288; ++i) l[i] = 8;
                build(lit, l, 288);
                uint8_t d[30];
                for (auto& x : d) x = 5;
                build(dist, d, 30);
            }
        } fixed;
        int final_block = 0;
        do {
            final_block = static_cast<int>(bits(1));
            const int type = static_cast<int>(bits(2));
            if (bad_) return fail(err, "file is truncated");
            if (type == 0) {
                const int drop = bitcnt_ % 8;
                bitbuf_ >>= drop;
                bitcnt_ -= drop;
                const uint32_t len = bits(16), nlen = bits(16);
                if (bad_ || len != (~nlen & 0xFFFF)) return fail(err, "damaged stored block");
                for (uint32_t k = 0; k < len; ++k) {
                    const uint32_t b = bits(8);
                    if (bad_) return fail(err, "file is truncated");
                    if (!room(1)) return fail(err, "cannot write the decompressed data");
                    out_[out_len_++] = static_cast<unsigned char>(b);
                }
            } else if (type == 1) {
                if (!codes(fixed.lit, fixed.dist, err)) return false;
            } else if (type == 2) {
                const int hlit = static_cast<int>(bits(5)) + 257, hdist = static_cast<int>(bits(5)) + 1;
                const int hclen = static_cast<int>(bits(4)) + 4;
                static const uint8_t kOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
                uint8_t cl[19] = {};
                for (int k = 0; k < hclen; ++k) cl[kOrder[k]] = static_cast<uint8_t>(bits(3));
                Huffman clh;
                if (bad_ || hlit > 286 || hdist > 30 || !build(clh, cl, 19)) return fail(err, "damaged block header");
                uint8_t lens[320] = {};
                int k = 0;
                while (k < hlit + hdist) {
                    const int sym = decode(clh);
                    if (sym < 0) return fail(err, "damaged block header");
                    if (sym < 16) {
                        lens[k++] = static_cast<uint8_t>(sym);
                        continue;
                    }
                    int rep = 0;
                    uint8_t val = 0;
                    if (sym == 16) {
                        if (k == 0) return fail(err, "damaged block header");
                        val = lens[k - 1];
                        rep = 3 + static_cast<int>(bits(2));
                    } else if (sym == 17) {
                        rep = 3 + static_cast<int>(bits(3));
                    } else {
                        rep = 11 + static_cast<int>(bits(7));
                    }
                    if (k + rep > hlit + hdist) return fail(err, "damaged block header");
                    while (rep--) lens[k++] = val;
                }
                Huffman lit, dist;
                if (bad_ || lens[256] == 0 || !build(lit, lens, hlit) || !build(dist, lens + hlit, hdist)) {
                    return fail(err, "damaged block header");
                }
                if (!codes(lit, dist, err)) return false;
            } else {
                return fail(err, "damaged compressed data (block type)");
            }
            if (bad_) return fail(err, "file is truncated");
        } while (!final_block);
        return true;
    }

    Source& src_;
    Sink& dst_;
    std::vector<unsigned char> in_;
    size_t in_pos_ = 0, in_len_ = 0;
    uint64_t bitbuf_ = 0;
    int bitcnt_ = 0;
    bool bad_ = false;
    std::vector<unsigned char> out_;
    size_t out_len_ = 0, flushed_ = 0;
    uint32_t crc_ = 0;
    uint64_t member_bytes_ = 0;
};

} // anonymous namespace

bool is_gzip_file(const std::filesystem::path& path) {
    platform::InputFile f;
    if (!f.open(platform::native_path(path))) return false;
    char b[2] = {};
    return f.read_at(0, b, 2) == 2 && static_cast<unsigned char>(b[0]) == 0x1F && static_cast<unsigned char>(b[1]) == 0x8B;
}

bool gunzip_file(const std::filesystem::path& in, const std::filesystem::path& out, std::string& error,
                 uint64_t* out_bytes) {
    FileSource src;
    if (!src.f.open(platform::native_path(in))) {
        error = src.f.describe_error();
        return false;
    }
    FileSink dst;
    dst.dir = out.parent_path();
    if (platform::free_space(dst.dir) < kMinFreeBytes + (64u << 20)) {
        error = "not enough free disk space to decompress it";
        return false;
    }
    if (!dst.f.create(platform::native_path(out))) {
        error = "cannot create a temporary file: " + dst.f.describe_error();
        return false;
    }
    Gunzip g(src, dst);
    uint64_t total = 0;
    const bool ok = g.run(error, total);
    if (dst.disk_full) error = "stopped decompressing: the disk would be full (less than 1 GB left)";
    if (!dst.f.close() && ok) {
        error = "cannot write a temporary file: " + dst.f.describe_error();
        return false;
    }
    if (out_bytes) *out_bytes = total;
    return ok;
}

bool gunzip_memory(const unsigned char* p, size_t n, std::string& out, std::string& error) {
    MemSource src(p, n);
    MemSink dst(out);
    Gunzip g(src, dst);
    uint64_t total = 0;
    return g.run(error, total);
}

} // namespace fastlog::io
