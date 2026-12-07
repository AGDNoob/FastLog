# FastLog

Log analyzer for files of any size: finds errors and warnings, searches, groups the most
frequent problems, shows where in the file they are. ~8 GB/s with full analysis on files
already in RAM (Ryzen 5 5600X), SSD speed otherwise. One small binary, as a command line
tool and as a window, for Windows and Linux.

![FastLog window](docs/screenshot.png)

```text
$ fastlog --errors server.log
2272:2026-11-30 08:16:54.325 ERROR [db-pool] failed to charge card for order 65226: gateway returned 502
3452:2026-11-30 08:25:30.576 ERROR [db-pool] unable to write session 12079: permission denied
4854:2026-11-30 08:36:08.503 ERROR [auth] unable to write session 16595: permission denied
...
```

## Installation

**Windows:** run the installer from `dist/`. It installs `fastlog-gui.exe` (the window,
in the Start menu as "FastLog") and `fastlog.exe` (command line, added to PATH). No
dependencies.

**Linux:** both programs are single static binaries -- copy them anywhere, they run on
every x86-64 distribution regardless of its glibc. `fastlog-gui` needs an X server
(Xorg, or XWayland, which every Wayland desktop has); no toolkit, no libX11.

**From source:**

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build
# Linux release binaries:  -DFASTLOG_STATIC=ON
# menu entry + icon:       cmake --install build
```

On Windows (MinGW) the runtime is linked statically, so the .exe files need only DLLs
that ship with Windows. Requires C++17 and CMake 3.16+.

## The window

`fastlog-gui [files or folders]`, or open/drop files later.

- **Overview** (left): errors and warnings at a glance, lines per level, the most
  frequent problems ("top issues", numbers replaced by `#` so `timeout after 3s` and
  `timeout after 5s` count as one), and which error keywords occur how often. Clicking
  any of them filters the list.
- **Search** with match case / whole word, combined with a level filter
  (All lines / Warnings + / Errors). Big files open on "Warnings +".
- **Timeline**: where in the file the errors (red) and warnings (yellow) are; click to
  jump there.
- **Line list**: virtual, so 2 million matching lines scroll like 20. Search hits are
  highlighted.
- **Detail**: the selected line in full, with the lines around it.
- **Folders**: every text file below, the one with the most problems first.

Keys: `Ctrl+O` open file, `Ctrl+D` open folder, `Ctrl+F` search, `F5` analyze again,
arrows / PgUp / PgDn / Home / End move the selection, `Ctrl+C` copies the selected line,
`Esc` clears the search / selection.

How it is built: a software renderer draws every frame into a pixel buffer (anti-aliased
shapes, glyph atlases of DejaVu Sans/Mono generated at build-tool time and compiled in,
100-200 % display scaling); the platform layer only shows that buffer and reports input.
On Windows that is user32/gdi32; on Linux it speaks the X11 wire protocol over the
socket itself (`src/platform/linux/window.cpp`, ~1100 lines including clipboard and
drag and drop), which is what allows a fully static Linux binary. Analysis runs on a
background thread, the window stays responsive. Release binary: ~2.2 MB (Windows),
~3 MB static (Linux), ~30 MB RAM with a 27 MB log open.

## Command line

```text
fastlog [options] <path>...

fastlog server.log                  # statistics + error/warning counts
fastlog logs/                       # all text files, recursively
fastlog -E server.log               # error lines (with line numbers)
fastlog -W logs/ -C 2               # warnings and errors, 2 lines of context
fastlog -e timeout -e refused x.log # lines containing either
fastlog -E -e disk -x tmp x.log     # error lines mentioning disk, but not tmp
fastlog -s server.log               # report: levels, keywords, top issues, timeline
fastlog -c -e "user 42" logs/       # count per file
fastlog --json -E server.log        # for scripts
```

### Options

| Option | Description |
| ------ | ----------- |
| `-e`, `--search TEXT` | Lines containing TEXT (repeatable: any of them) |
| `-x`, `--exclude TEXT` | Leave out lines containing TEXT (repeatable) |
| `-E`, `--errors` | Error lines (see below) |
| `-W`, `--warnings` | Warnings and errors |
| `--level LEVEL` | Lines at LEVEL or worse: trace, debug, info, warn, error, fatal |
| `--all` | Every line (with `-x`: every line except those) |
| `-s`, `--summary` | Report: lines per level, keyword counts, most frequent errors/warnings, where in the file |
| `-i` / `-S` | Ignore case / match case (default: smart case -- insensitive unless TEXT has capitals) |
| `-w`, `--word` | TEXT must be a whole word |
| `-c`, `--count` | Only the number of matching lines per file |
| `-l`, `--files-with-matches` | Only the names of files with matches |
| `-m`, `--max-count N` | At most N matching lines per file |
| `-A N`, `-B N`, `-C N` | Context lines after / before / around each match |
| `--top N` | Groups shown by `--summary` (default 10) |
| `--json` | JSON output |
| `--color WHEN` | auto (default), always, never |
| `--flat` | Disable recursive directory scanning |
| `-j N`, `--threads N` | Worker threads (default: all logical cores, max 256) |
| `--time` | Print elapsed time and throughput to stderr |
| `--` | Treat all following arguments as paths |
| `-h`, `--help` / `-v`, `--version` / `--update` | Help / version / check GitHub for new releases |

Short flags can be bundled (`-ic`), flags can go anywhere. Exit status like grep: 0 =
something matched (or plain statistics ran fine), 1 = nothing matched or a file could not
be read, 2 = usage error.

In directory mode, files are named by their path relative to the directory, so
`a/app.log` and `b/app.log` stay distinguishable.

### What counts as an error

1. **The level field**, if the line has one: `ERROR`, `FATAL`, `CRITICAL`, `SEVERE`,
   `PANIC`, `EMERG`, `ALERT`, `WARN(ING)`, `INFO`, `NOTICE`, `DEBUG`, `TRACE`, `VERBOSE`
   in any case, as a word of its own and in a position where log formats put it (after a
   timestamp, in brackets, `level=error`, `"level":"error"`). "error" in the middle of a
   sentence is not taken as the line's level.
2. **Lines without a level** (stack traces, output of other programs): error keywords --
   exception, traceback, fail(ed), fatal, panic, segfault, core dumped, denied, refused,
   abort, crash, corrupt, out of memory, unreachable, error -- and warning keywords --
   warn, timeout, timed out, deprecated, retry, unable to, cannot, invalid. "no error" /
   "0 errors" don't count. This is a heuristic: a level-less line like "the error handler
   was registered" counts as an error.

A line with an explicit `INFO` level stays info even if it says "exception"; the keyword
counts still show it.

## How it works

### One pass for everything

Statistics, level detection, keyword counts and the search all happen in the same pass
over each 1 MB block while it is in the CPU cache, on all cores. Matching lines are stored
only as (line number, byte offset); their text is read back from the file when it is
shown, so `--errors` on a 10 GB log needs memory only for what is printed.

### Multi-literal search

All needles at once -- the 20 level words, the 24 keywords, every `-e` / `-x` -- go
through one AVX2 matcher in the style of Teddy (Hyperscan / ripgrep): it compares the first
1-4 bytes of all needles against 32 positions per step using nibble lookup tables
(`vpshufb`), case-folded, with exact tables for letters. Candidates are verified with a
hash of the prefix and one masked 64-bit compare. 3.2 GB/s per core on the HDFS log,
independent of the number of needles. The scalar fallback uses per-byte bit masks.

### Block reads instead of mmap

Earlier versions memory-mapped the file. Measured on a 1.5 GB log that is already in the
OS cache (Ryzen 5 5600X, DDR4-3200 dual channel), that topped out at ~8 GB/s: every 4 KB
page costs a page fault on first touch (~385,000 for that file), and those serialize on
the memory manager's locks across threads.

Now each thread reads its part of the file with positional reads (`ReadFile` with an
offset / `pread`) into its own 1 MB buffer and scans it while it's hot in cache. Same
file, statistics only: ~17-19 GB/s on Windows, ~35 GB/s on Linux (mmap there: ~14 GB/s).
Files that aren't cached are limited by the SSD -- and there the old mmap version was
worse still: 12 threads faulting in pages all over the file turn one sequential read into
many small random ones.

Large files (>4 MB) are split into chunks whose boundaries are snapped to the next `\n`,
so every chunk holds only whole lines and the per-chunk results simply add up (line
numbers are rebased when the chunks are merged). The kernels stream: a line, a `\r\n` or
a UTF-8 sequence can straddle a buffer boundary.

### SIMD character counting

Instead of checking bytes one by one, we process 32 bytes at a time with AVX2:

```cpp
__m256i v = _mm256_loadu_si256(data + i);
__m256i cmp = _mm256_cmpeq_epi8(v, vnewline);
// cmp is 0xFF for matches, 0x00 otherwise
acc_nl = _mm256_sub_epi8(acc_nl, cmp);
```

After 255 iterations (8-bit overflow), horizontal sum with `_mm256_sad_epu8`.

### Runtime dispatch: any CPU

The SSE2 and AVX2 code is compiled into the same binary with
`__attribute__((target(...)))`; no `-march` flag is used, so the binary itself runs on
every x86-64 CPU. At startup `src/kernel/dispatch.hpp` checks CPUID for AVX2, BMI1 and
POPCNT *and* that the OS saves the AVX registers (OSXSAVE/XGETBV), then picks AVX2, SSE2
or the scalar code. On other architectures (ARM64 etc.) only the scalar code is compiled
(`src/kernel/arch.hpp`); `-DFASTLOG_PORTABLE` forces that configuration on x86 so it is
built and tested there too. `FASTLOG_KERNEL=scalar|sse2|avx2` forces a kernel for testing.

### UTF-8 / UTF-16

Pure-ASCII blocks skip validation entirely (one `movemask` tells). Blocks with non-ASCII
bytes are checked with the SIMD algorithm from Keiser & Lemire, "Validating UTF-8 In Less
Than One Instruction Per Byte" (what simdjson uses); only blocks that fail go through an
exact byte-by-byte validator. UTF-16 files (BOM or NUL pattern) get their own scanner and
are transcoded line by line for the analysis; 8-bit files are shown as Windows-1252.

### Threading

One thread pool for the whole run. Large files are processed one after another, each
split across all threads; small files are spread across the threads, biggest first.
No nested thread creation.

### Directory scanning

`std::filesystem` is slow. Multiple syscalls per file. On Windows we use
`FindFirstFileExW` with `FindExInfoBasic` and `FIND_FIRST_EX_LARGE_FETCH`; on Linux
`openat`/`getdents` via `readdir` with `d_type`. Matters when you have 5000+ files.

## What gets measured

| Metric          | How                                                     | Accuracy |
| --------------- | ------------------------------------------------------- | -------- |
| lines           | count `\n`, +1 if file doesn't end with `\n`            | exact    |
| errors/warnings | level field or keywords, see above                       | heuristic, documented rules |
| bytes           | file size from OS                                       | exact    |
| empty_lines     | lines with length 0 after CRLF strip                    | exact    |
| avg/max_line_length | in bytes, without line ending (UTF-16: characters) | exact    |
| encoding        | BOM, UTF-16 without BOM (NUL pattern), strict UTF-8 validation; otherwise "8-bit" (e.g. Windows-1252) | exact for UTF-8/16; 8-bit code page not identified |
| line_ending     | CRLF, LF, or `Mixed (n CRLF, m LF)`                     | exact    |
| top_delimiters  | count `, ; : = \t \| space`                             | exact    |
| ascii_ratio     | ASCII characters / all characters (not bytes)           | exact    |

## Performance

Ryzen 5 5600X, 2x16 GB DDR4-3200, Kingston NV1 NVMe, Windows 11, 1.47 GB HDFS log in
the OS cache, `--time` (analysis without process start):

| Run                                          | Time    | Throughput |
| -------------------------------------------- | ------- | ---------- |
| statistics only (v1.0.x, before the analyzer) | 92 ms  | ~17 GB/s   |
| default: statistics + levels + keywords      | ~190 ms | ~8.4 GB/s  |
| `-c -e <block id>` (search)                  | ~205 ms | ~7.7 GB/s  |
| `-s` (summary with grouping)                 | ~210 ms | ~7.5 GB/s  |

Cold start -- program and input freshly copied without going through the cache (Windows)
or page cache dropped (Linux), so nothing is in RAM yet. Median of 3+ runs, wall clock,
statistics only:

| Input                  | OS                 | before (mmap)  | now     | limit            |
| ---------------------- | ------------------ | -------------- | ------- | ---------------- |
| 1.47 GB log (HDFS)     | Windows 11         | 1.40 s (\*)    | 0.86 s  | SSD, ~1.85 GB/s  |
| 1.47 GB log (HDFS)     | Linux (WSL2)       | 1.55 s         | 0.99 s  | SSD via WSL disk |
| 4,000 files x 100 KB   | Windows 11         | 2.80 s         | 2.67 s  | file open cost   |
| 4,000 files x 100 KB   | Linux (WSL2)       | 0.43 s         | 0.42 s  |                  |

(\*) 2 of 6 cold runs of the mmap version took ~11 s instead. With the analysis the cold
numbers stay at SSD speed: 8 GB/s of analysis is far above what the disk delivers.

## Files

```text
src/
├── main.cpp           CLI: argument parsing
├── cli/report.cpp     CLI output: lines with context, summary, JSON, colors
├── analyzer.cpp       file reading, chunking, encoding detection, directory scanning
├── analyzer.hpp       public API
├── read_buffer.hpp    per-thread read buffers
├── pool.hpp           thread pool
├── stats.hpp          result structures
├── inspect/
│   ├── levels.hpp     level words, error/warning keywords
│   ├── matcher.cpp    AVX2 multi-literal matcher (Teddy-style) + scalar fallback
│   ├── inspector.cpp  per-line analysis: levels, keywords, search, grouping, histogram
│   └── line_reader.cpp  reads matched lines back (UTF-8 / 8-bit / UTF-16)
├── gui/
│   ├── canvas.cpp     software renderer, PNG/ICO encoder
│   ├── font_data.inc  glyph atlases (generated by tools/fontgen.cpp)
│   ├── ui.cpp         immediate-mode widgets, icons
│   ├── app.cpp        the FastLog window
│   └── main_gui.cpp   entry point, event loop
├── platform/
│   ├── platform.hpp   OS interface: file reads, directory listing, console, update check
│   ├── windows/       ReadFile, FindFirstFileExW, WinINet, Win32 window
│   └── linux/         pread, readdir, curl, X11 window (wire protocol, no libX11)
└── kernel/
    ├── avx2.hpp       AVX2 kernel + SIMD UTF-8 validation
    ├── sse2.hpp       SSE2 fallback
    ├── scalar.hpp     reference implementation (test oracle)
    ├── utf16.hpp      UTF-16 LE/BE scanner
    ├── types.hpp      shared state, UTF-8 validator
    ├── chunking.hpp   newline-snapped chunk boundaries
    ├── arch.hpp       x86 / other architectures
    └── dispatch.hpp   CPU detection, kernel selection
assets/                icon, Windows resources, Linux .desktop file
tools/fontgen.cpp      makes src/gui/font_data.inc from the DejaVu fonts
tests/                 kernel, matcher and analysis tests, CLI tests (ctest)
```

## Requirements

- Any x86-64 CPU (SSE2 is the baseline; AVX2 is used when present). Other architectures:
  the code builds without the x86 SIMD paths (tested via `-DFASTLOG_PORTABLE`).
- Windows 10/11 (Windows 7/8.1 need the Universal C Runtime update, KB2999226)
- Linux: any distribution (static binaries); the window needs X11 or XWayland
- Building: C++17, CMake 3.16+

## License

MIT. The window embeds glyphs of the DejaVu fonts (Bitstream Vera license, see
`third_party/dejavu/LICENSE`).

---

Built this because I got tired of waiting for slow log parsers. Turns out when you stop abstracting everything and just let the CPU do what it's good at, things get fast. Who knew.

— AGDNoob
