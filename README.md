# FastLog

Text file analyzer. Counts lines, bytes, delimiters, validates encoding. ~17 GB/s on files already in RAM (Ryzen 5 5600X), SSD speed otherwise.

```text
$ fastlog server.log

file=server.log
lines=1,000,001
bytes=89.65 MB
empty_lines=0.0%
avg_line_length=93.0
max_line_length=96
encoding=UTF-8 (BOM)
line_ending=LF
top_delimiters: '=' ',' ':'
ascii_ratio=100.00%
```

## Installation

**Windows:** Run installer from `dist/`. Done. No dependencies.

**From source:**

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build
```

On Windows (MinGW) the runtime is linked statically, so `fastlog.exe` has no DLL
dependencies.

Requires C++17 and CMake 3.16+.

## Usage

```text
fastlog [options] <path>...

fastlog server.log                  # one file
fastlog logs/                       # all text files, recursively
fastlog logs/ --flat                # without subdirectories
fastlog a.log b.log logs/           # several paths, reported together
fastlog logs/ --time                # + elapsed time / throughput on stderr
```

### Options

| Option | Description |
| ------ | ----------- |
| `--flat` | Disable recursive directory scanning |
| `-j N`, `--threads N` | Worker threads (default: all logical cores, max 256) |
| `--time` | Print elapsed time and throughput to stderr |
| `--` | Treat all following arguments as paths |
| `-h`, `--help` | Show usage information |
| `-v`, `--version` | Show version number |
| `--update` | Check GitHub for new releases |

Flags can go anywhere. Unknown flags are an error (exit code 2). Exit code 1 if a path
doesn't exist or a file can't be read (the other files are still reported).

In directory mode, files are named by their path relative to the directory, so
`a/app.log` and `b/app.log` stay distinguishable.

## How it works

### Block reads instead of mmap

Earlier versions memory-mapped the file. Measured on a 1.5 GB log that is already in the
OS cache (Ryzen 5 5600X, DDR4-3200 dual channel), that topped out at ~8 GB/s: every 4 KB
page costs a page fault on first touch (~385,000 for that file), and those serialize on
the memory manager's locks across threads.

Now each thread reads its part of the file with positional reads (`ReadFile` with an
offset / `pread`) into its own 1 MB buffer and scans it while it's hot in cache. Same
file: ~17-19 GB/s on Windows, ~35 GB/s on Linux (mmap there: ~14 GB/s). The kernel
itself runs at ~19.5 GB/s per core, so the remaining limit is the OS copying out of its
file cache. Files that aren't cached are limited by the SSD -- and there the old mmap
version was worse still: 12 threads faulting in pages all over the file turn one
sequential read into many small random ones.

Large files (>4 MB) are split into chunks whose boundaries are snapped to the next `\n`,
so every chunk holds only whole lines and the per-chunk results simply add up. The
kernel streams: a line, a `\r\n` or a UTF-8 sequence can straddle a buffer boundary.

### SIMD character counting

Instead of checking bytes one by one, we process 32 bytes at a time with AVX2:

```cpp
__m256i v = _mm256_loadu_si256(data + i);
__m256i cmp = _mm256_cmpeq_epi8(v, vnewline);
// cmp is 0xFF for matches, 0x00 otherwise
acc_nl = _mm256_sub_epi8(acc_nl, cmp);
```

After 255 iterations (8-bit overflow), horizontal sum:

```cpp
__m256i sad = _mm256_sad_epu8(acc, _mm256_setzero_si256());
// 4x 64-bit sums, add them up
```

SSE2 fallback for older CPUs. Every x86-64 has SSE2.

### Runtime dispatch

```cpp
inline bool cpu_has_avx2() noexcept {
    static int cached = -1;
    if (cached >= 0) return cached;
    
#ifdef _WIN32
    int info[4];
    __cpuid(info, 0);
    if (info[0] >= 7) {
        __cpuidex(info, 7, 0);
        cached = (info[1] & (1 << 5)) ? 1 : 0;
    }
#else
    cached = __builtin_cpu_supports("avx2") ? 1 : 0;
#endif
    return cached;
}
```

Functions use `__attribute__((target("avx2")))` / `target("sse2")` so GCC compiles both versions into one binary.
(Simplified above: the real check in `src/kernel/dispatch.hpp` also verifies that the OS
has enabled AVX register state via OSXSAVE/XGETBV, and resolves the kernel once at startup.
`FASTLOG_KERNEL=scalar|sse2|avx2` forces a kernel for testing.)

### UTF-8 validation

Pure-ASCII blocks skip it entirely (one `movemask` tells). Blocks with non-ASCII bytes
are checked with the SIMD algorithm from Keiser & Lemire, "Validating UTF-8 In Less Than
One Instruction Per Byte" (what simdjson uses); only blocks that fail go through an exact
byte-by-byte validator, so invalid sequences are counted precisely. UTF-8-heavy text
(umlauts, CJK) runs at ~7 GB/s per core.

### Threading

One thread pool for the whole run. Large files are processed one after another, each
split across all threads; small files are spread across the threads, biggest first.
No nested thread creation.

### Directory scanning

`std::filesystem` is slow. Multiple syscalls per file. On Windows we use:

```cpp
FindFirstFileExW(
    path,
    FindExInfoBasic,           // skip 8.3 name lookup
    &find_data,
    FindExSearchNameMatch,
    nullptr,
    FIND_FIRST_EX_LARGE_FETCH  // batch fetching
);
```

Matters when you have 5000+ files.

## What gets measured

| Metric          | How                                                     | Accuracy |
| --------------- | ------------------------------------------------------- | -------- |
| lines           | count `\n`, +1 if file doesn't end with `\n`            | exact    |
| bytes           | file size from OS                                       | exact    |
| empty_lines     | lines with length 0 after CRLF strip                    | exact    |
| avg/max_line_length | in bytes, without line ending (UTF-16: characters) | exact    |
| encoding        | BOM, UTF-16 without BOM (NUL pattern), strict UTF-8 validation; otherwise "8-bit" (e.g. Windows-1252) | exact for UTF-8/16; 8-bit code page not identified |
| line_ending     | CRLF, LF, or `Mixed (n CRLF, m LF)`                     | exact    |
| top_delimiters  | count `, ; : = \t \| space`                             | exact    |
| ascii_ratio     | ASCII characters / all characters (not bytes)           | exact    |

## Performance

Ryzen 5 5600X, 2x16 GB DDR4-3200, Kingston NV1 NVMe, Windows 11, file in OS cache:

| Input                       | v1.0 (mmap) | now     |
| --------------------------- | ----------- | ------- |
| 1.47 GB log (HDFS)          | 653 ms      | 134 ms  |
| 1 GB UTF-8 text (umlauts, CJK) | 484 ms   | 124 ms  |
| 4,000 files x 100 KB        | 264 ms      | 120 ms  |

(Wall clock including ~45 ms process start. `--time` reports the analysis itself:
~92 ms for the 1.47 GB log, i.e. ~17 GB/s.)

Cold start -- program and input freshly copied without going through the cache (Windows)
or page cache dropped (Linux), so nothing is in RAM yet. Median of 3+ runs, wall clock:

| Input                  | OS                 | before (mmap)  | now     | limit            |
| ---------------------- | ------------------ | -------------- | ------- | ---------------- |
| 1.47 GB log (HDFS)     | Windows 11         | 1.40 s (\*)    | 0.86 s  | SSD, ~1.85 GB/s  |
| 1.47 GB log (HDFS)     | Linux (WSL2)       | 1.55 s         | 0.99 s  | SSD via WSL disk |
| 4,000 files x 100 KB   | Windows 11         | 2.80 s         | 2.67 s  | file open cost   |
| 4,000 files x 100 KB   | Linux (WSL2)       | 0.43 s         | 0.42 s  |                  |

(\*) 2 of 6 cold runs of the mmap version took ~11 s instead. Warm (cached), Linux:
50 ms now vs. 116 ms before for the 1.47 GB log. On Windows, opening 4,000 freshly
written files costs ~2.8 s even for a plain read loop (file system + virus scanner),
so that row is at the floor either way.

## Files

```text
src/
├── main.cpp           CLI, argument parsing, output formatting
├── analyzer.cpp       file reading, chunking, encoding detection, directory scanning
├── analyzer.hpp       public API
├── read_buffer.hpp    per-thread read buffers
├── pool.hpp           thread pool
├── stats.hpp          result structures
├── platform/
│   ├── platform.hpp   OS interface: file reads, directory listing, console, update check
│   ├── windows/       ReadFile, FindFirstFileExW, long paths, WinINet
│   └── linux/         pread, openat/readdir, curl
└── kernel/
    ├── avx2.hpp       AVX2 kernel + SIMD UTF-8 validation
    ├── sse2.hpp       SSE2 fallback
    ├── scalar.hpp     reference implementation (test oracle)
    ├── utf16.hpp      UTF-16 LE/BE scanner
    ├── types.hpp      shared state, UTF-8 validator
    ├── chunking.hpp   newline-snapped chunk boundaries
    └── dispatch.hpp   CPU detection, kernel selection
tests/                 kernel/pool tests, CLI tests (ctest)
```

## Requirements

- C++17
- CMake 3.16+
- x86-64 (SSE2 minimum, AVX2 for full speed)
- Windows or Linux (both tested)

## License

MIT

---

Built this because I got tired of waiting for slow log parsers. Turns out when you stop abstracting everything and just let the CPU do what it's good at, things get fast. Who knew.

— AGDNoob
