# FastLog

FastLog reads log files of any size and tells you what is in them: how many errors and
warnings, which problems come up most often, when they happened, and which lines match
what you are looking for. It comes as a command line program (`fastlog`) and as a window
(`fastlog-gui`), for Windows and Linux. Both are single small binaries without runtime
dependencies. Besides local files they read piped input and logs on other machines
(HTTP, FTP, SFTP), also live.

On the test machine below, a 1.47 GB log that is already in RAM is analyzed in about
0.2 seconds. A log that has to come from the SSD first takes as long as the SSD needs to
deliver it.

![FastLog window](docs/screenshot.png)

```text
$ fastlog --errors server.log
2272:2026-11-30 08:16:54.325 ERROR [db-pool] failed to charge card for order 65226: gateway returned 502
3452:2026-11-30 08:25:30.576 ERROR [db-pool] unable to write session 12079: permission denied
4854:2026-11-30 08:36:08.503 ERROR [auth] unable to write session 16595: permission denied
...
```

## Contents

- [The programs](#the-programs)
- [Installation](#installation)
- [Command line](#command-line)
- [Piped input and logs on other machines](#piped-input-and-logs-on-other-machines)
- [The window](#the-window)
- [Checking for updates](#checking-for-updates)
- [Performance and test hardware](#performance-and-test-hardware)
- [How it works](#how-it-works)
- [Source files](#source-files)
- [What's planned](#whats-planned)
- [Known problems](#known-problems)

## The programs

| File | What it is |
| ---- | ---------- |
| `fastlog` / `fastlog.exe` | Command line program. Statistics, filtering, search, summaries, JSON, following a growing log. Everything below under "Command line". |
| `fastlog-gui` / `fastlog-gui.exe` | The window. Same analysis, shown as an overview with a filterable line list, timeline, bookmarks and export. |
| `FastLog_Setup_v<version>_Windows.exe` | Windows installer (on the release page). Installs both programs to `C:\Program Files\FastLog`, adds that folder to the system `PATH`, and creates Start menu entries: "FastLog" (the window), "FastLog (command line)" (a console with `fastlog --help`), "Check for Updates" (`fastlog --update`) and "Uninstall". |
| `install-linux.sh` | Linux install script. Downloads the command line binary from the latest GitHub release to `/usr/local/bin/fastlog` (needs `sudo` and curl or wget). It does not install the window. |

The command line program and the window share the analysis code (`src/analyzer.cpp`,
`src/inspect/`, `src/kernel/`), so both give the same counts for the same file.

## Installation

**Windows:** run the installer from the release page. It needs administrator rights
because it writes to `Program Files` and the system `PATH`. Open a new console afterwards
so the changed `PATH` is picked up. Without the installer, both `.exe` files can be copied
anywhere and started from there; they only need DLLs that come with Windows.

**Linux:** both programs are static binaries. Copy them anywhere (for example
`~/.local/bin` or `/usr/local/bin`) and make them executable. They run on any x86-64
distribution, independent of its glibc version. The window needs an X server: Xorg, or
XWayland, which every Wayland desktop provides. It does not use GTK, Qt or libX11.

Or with the script (command line program only):

```bash
curl -fsSL https://raw.githubusercontent.com/AGDNoob/FastLog/main/install-linux.sh | sudo bash
```

**From source:**

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

| CMake option | Effect |
| ------------ | ------ |
| `-DFASTLOG_STATIC=ON` | Linux: fully static binaries (used for releases) |
| `-DFASTLOG_PORTABLE=ON` | Build without the x86 SIMD code paths, as on ARM64. Used to test that configuration on x86. |
| `cmake --install build` | Linux: also installs a menu entry and the icon |

Requires a C++17 compiler (GCC or MinGW-w64; MSVC is not tested) and CMake 3.16 or newer.
On Windows the C++ runtime is linked statically.

## Command line

```text
fastlog [options] <path>...
```

Paths can be files or folders. Folders are searched recursively for text files; `.gz`
files are included. A path can also be `-` (standard input) or the URL of a log on
another machine (see "Piped input and logs on other machines"). Without options FastLog prints statistics and the number of errors
and warnings for each file.

### Examples

```text
fastlog server.log                          statistics, errors and warnings per file
fastlog logs/                               the same for every text file below logs/
fastlog -E server.log                       error lines, with line numbers
fastlog -W -C 2 logs/                       warnings and errors, 2 lines of context each
fastlog -e timeout -e refused app.log       lines containing "timeout" or "refused"
fastlog -e disk -a full -x tmp app.log      lines with "disk" and "full", but not "tmp"
fastlog -r "user_id=\d{4,}" app.log         regular expression
fastlog -o -r "blk_-?\d+" hdfs.log          only the matched parts, one per line
fastlog -E --since "2026-12-07 14:00" app.log      errors from 14:00 on
fastlog -W --since -2h app.log              warnings and errors of the last two hours
fastlog --where "status>=500" access.log    lines whose status field is 500 or more
fastlog --where "latency_ms>250" --where user=alice app.log
fastlog -s server.log                       report: levels, most frequent problems, timeline
fastlog -c -e "user 42" logs/               number of matching lines per file
fastlog -l -E logs/                         names of files that contain errors
fastlog -E --merge a.log b.log c.log        errors of all three files, in time order
fastlog -E app.log.3.gz                     compressed logs are read directly
fastlog --glob "*.log" --glob "!debug*" logs/      only some files of a folder
fastlog -f -E app.log                       follow: print new errors as they are written
journalctl -u nginx | fastlog -E            piped input
fastlog -f -W sftp://alice@web1/var/log/app.log    a log on another machine, live
fastlog -E ssh://alice@web1/var/log/app.log        analyzed on that machine itself
fastlog --json -E server.log                for scripts
fastlog --save-baseline known.txt yesterday.log    remember today's kinds of problems
fastlog --baseline known.txt today.log      ... and mark the ones that are new
```

### Options

**Selecting lines.** When several of these are given, a line must meet all of them.

| Option | Meaning |
| ------ | ------- |
| `-e`, `--search TEXT` | Lines containing TEXT. Repeated: any of them. |
| `-r`, `--regex RE` | Lines matching the regular expression RE (syntax below). Repeated: any of them. `-e` and `-r` can be mixed; a line then needs one hit from either. |
| `-a`, `--and TEXT` | Lines that also contain TEXT. Repeated: all of them. |
| `-x`, `--exclude TEXT` | Leave out lines containing TEXT. Repeatable. |
| `--where COND` | Field condition (below). Repeatable, all must hold. |
| `-E`, `--errors` | Error lines (see "What counts as an error"). |
| `-W`, `--warnings` | Warnings and errors. |
| `--level LEVEL` | LEVEL or worse: `trace`, `debug`, `info`, `warn`, `error`, `fatal`. |
| `--since TIME`, `--until TIME` | Only lines whose timestamp is in this range (formats below). Lines without a timestamp of their own use the one of the entry they belong to. |
| `--all` | Every line. Together with `-x`: every line except those. |

**Matching.**

| Option | Meaning |
| ------ | ------- |
| `-i`, `--ignore-case` | Ignore case. |
| `-S`, `--case-sensitive` | Match case exactly. |
| | Default without either: ignore case, unless the search text contains a capital letter. |
| `-w`, `--word` | The text must be a whole word (`-e err` then does not match "error"). |

**Output.**

| Option | Meaning |
| ------ | ------- |
| `-c`, `--count` | Only the number of selected lines per file. |
| `-l`, `--files-with-matches` | Only the names of files with selected lines. |
| `-o`, `--only-matching` | Only the matched parts of each line, one per output line. Needs `-e`, `-r` or `-a`. |
| `-m`, `--max-count N` | At most N lines per file. |
| `-A N`, `-B N`, `-C N` | N lines of context after / before / around each line. |
| `--merge` | Selected lines of all files in one list, sorted by their timestamp. Lines without a timestamp stay behind the line above them. Each line is prefixed with its file name. |
| `-s`, `--summary` | Report per file: lines per level, keyword counts, the most frequent errors and warnings (grouped, see below), and when they happened. |
| `--top N` | Number of groups shown by `--summary` (default 10). |
| `--save-baseline FILE` | Write the error/warning groups to FILE (one pattern per line, plain text). Implies `--summary`. |
| `--baseline FILE` | Compare with a stored baseline: groups that are not in FILE are listed first and marked `NEW`, and the summary says how many there are. Implies `--summary`. |
| `--json` | JSON instead of text. |
| `--color WHEN` | `auto` (default: when writing to a terminal), `always`, `never`. |
| `--no-multiline` | Treat every line on its own (see "Multi-line entries"). |

**Following a growing log.**

| Option | Meaning |
| ------ | ------- |
| `-f`, `--follow` | Print the last selected lines, then new ones as they are written, until Ctrl+C. Without a filter: every line. Works with several files at once. |
| `--tail N` | How many lines to print first (default 10). |

FastLog checks the files four times a second and keeps them open. Log rotation:

- The file is renamed and a new one started under the old name (logrotate's default,
  most logging libraries): FastLog first reads the renamed file to its end, then follows
  the new one from the beginning. No line is lost.
- The file is truncated in place (logrotate's `copytruncate`): FastLog starts again at
  the beginning. Lines written in the last quarter second before the truncation, which
  it had not read yet, are not printed (they are in the copy). `tail -F` has the same
  limit.

Both are reported on stderr. In a 5 minute test with 5,000 lines a second and a
rotation every 50 seconds, memory stayed at 24 MB and the CPU time was under 1 s.
`--follow` cannot be combined with `-c`, `-l`, `--summary`, `--json` or `--merge`, and does not take `.gz`
files.

**Logs on other machines.**

| Option | Meaning |
| ------ | ------- |
| `--user NAME` | User name for the server (instead of `user@` in the URL). |
| `--interval SECS` | With `-f`: how often to look for new lines on the server (default 2, 1 to 3600). |

**Files.**

| Option | Meaning |
| ------ | ------- |
| `--glob PATTERN` | In folders (also `sftp://` and `ftp://` ones), only files whose path (relative to the folder) matches PATTERN. `!PATTERN` leaves files out. Repeatable. `*` and `?` do not cross `/`; `**` does; `[a-z]` and `[!a-z]` are character sets. A pattern without `/` is matched against the file name alone. |
| `--flat` | Do not descend into subfolders. |

Files given directly on the command line are always read, `--glob` only filters what is
found in folders.

**General.**

| Option | Meaning |
| ------ | ------- |
| `-j`, `--threads N` | Worker threads (default: all logical cores, at most 256). |
| `--time` | Print elapsed time and throughput to stderr. |
| `-h`, `--help` | Help. |
| `-v`, `--version` | Version. |
| `--update` | Check whether a newer version has been released (see "Checking for updates"). |
| `--` | Treat all following arguments as paths. |

Short options can be bundled (`-ic`), a value can follow directly (`-C3`, `-eERROR`), and
long options also take `--option=value`. Options may stand before or after the paths.

Exit status, as with grep:

| Status | Statistics and `--summary` | Selecting lines (`-e`, `-E`, `-c`, `-l`, ...) |
| ------ | -------------------------- | --------------------------------------------- |
| 0 | all files were read | at least one line was selected, no errors |
| 1 | a file could not be read | no line was selected |
| 2 | invalid arguments | invalid arguments, or a file could not be read |

A file that cannot be read (or a damaged `.gz`) is reported on stderr; the results of
the other files are still printed.

In folder mode, files are named by their path relative to the folder, so `a/app.log` and
`b/app.log` stay apart.

### What counts as an error

1. **The level field**, if the line has one: `ERROR`, `FATAL`, `CRITICAL`, `SEVERE`,
   `PANIC`, `EMERG`, `ALERT`, `WARN`, `WARNING`, `INFO`, `NOTICE`, `DEBUG`, `TRACE`,
   `VERBOSE`, in any case, as a word of its own and in a position where log formats put
   it: after a timestamp, in brackets, as `level=error` or as `"level":"error"`. The word
   "error" in the middle of a sentence is not taken as the level. Terminal color codes
   around the level (`\x1b[31mERROR\x1b[0m`) do not matter.
   Formats that write the level differently:

   | Format | Example | Level |
   | ------ | ------- | ----- |
   | glog / klog (Kubernetes) | `E1207 10:15:30.123456 1 main.go:12] ...` | first letter: I, W, E, F |
   | Android logcat | `12-07 10:15:30.123  1234  1234 E Tag: ...` | letter after the thread id: V, D, I, W, E, F |
   | syslog priority | `<11>Dec  7 10:15:30 host app: ...` | severity = priority % 8; for notice, info and debug the keywords of the message still decide |
   | access log (Apache, nginx) | `"GET / HTTP/1.1" 500 12` | status 5xx error, 4xx warning, otherwise info |
   | JSON with numeric levels (pino, bunyan) | `{"level":50,...}` | 60 fatal, 50 error, 40 warn, 30 info, 20 debug, 10 trace |
   | Serilog, MySQL | `[10:15:30 ERR]`, `[Note]` | `ERR` `WRN` `INF` `DBG` `FTL` `VRB` `TRC` `CRT`, `Note` |
   | .NET console | `fail: Microsoft.AspNetCore[1]` | `fail`, `dbug`, `trce` (plus `crit`, `warn`, `info` as above) |
   | PostgreSQL | `... [1234] LOG:  checkpoint starting` | `LOG` info (the other levels are the usual words) |
   | IIS (W3C) | `2026-12-07 10:15:30 GET /api - 443 - 10.0.0.1 ... 500 0 0 31` | status in the fourth column from the end (the default field order): 5xx error, 4xx warning, otherwise info |

   The letters of glog and logcat take precedence over level words later in the line; the
   other forms only count for lines without a level word.
2. **Lines without a level** (stack traces, output of other programs) are classified by
   keywords. Error keywords: exception, traceback, fail(ed), fatal, panic, segfault,
   core dumped, denied, refused, abort, crash, corrupt, out of memory, unreachable,
   error. Warning keywords: warn, timeout, timed out, deprecated, retry, unable to,
   cannot, invalid. "no error" and "0 errors" do not count. This is a heuristic: a
   level-less line like "the error handler was registered" counts as an error.

A line with an explicit `INFO` level stays info even if it says "exception"; the keyword
counts in the summary still include it.

### Grouping (the "top issues")

For `--summary`, the window's overview and the baseline, error and warning lines are
grouped by their text, with every word that contains a digit replaced by `#` (numbers,
IDs, hex values, times, sizes). So `ERROR timeout after 3s on node 12` and
`ERROR timeout after 5s on node 7` are one group, `ERROR timeout after # on node #`, with
a count and the first and last line where it occurs. If the line has a level field, the
pattern starts there, so the timestamp in front is not part of it.

### Multi-line entries

A Java stack trace or a wrapped message is one log entry spread over several lines.
FastLog treats a line as the continuation of the entry above it when that line

- starts with a space or tab,
- starts with `Caused by`, `Suppressed:` or `...`,
- looks like an exception line (`java.io.IOException: ...`) and the entry above is a
  warning or error, or
- has no timestamp and no level of its own while the entry above has a timestamp, and
  does not contain error keywords that would make it worse than that entry,
- is a PostgreSQL `DETAIL:`, `HINT:`, `STATEMENT:`, `CONTEXT:` or `QUERY:` line, or
- belongs to a Go panic: `goroutine 1 [running]:`, function lines like `main.main()`,
  `created by ...` and `exit status 2`, also after the blank lines Go puts between the
  goroutines (a blank line ends any other entry).

A continuation line gets the level and the timestamp of its entry. With `--errors`, the
lines of a stack trace below an error line are therefore printed with it, and
`--since`/`--until` keep or drop them together with their first line. `--no-multiline`
turns this off.

Limit: large files are analyzed in chunks on several threads. A chunk looks back 64 KB
to find out whether it starts in the middle of an entry. An entry whose first line is
more than 64 KB before a chunk boundary is not continued across it (this needs a single
entry of over 64 KB, which is rare).

### Timestamps

Recognized anywhere in the first 64 bytes of a line, so a prefix like `[`, `<13>`, an IP
address or a JSON key does not matter:

| Format | Example |
| ------ | ------- |
| ISO 8601 / RFC 3339 | `2026-12-07T10:15:30.123Z`, `2026-12-07 10:15:30,123 +0100` |
| with slashes | `2026/12/07 10:15:30` |
| Apache / nginx | `07/Dec/2026:10:15:30 +0100` |
| PHP, Tomcat | `07-Dec-2026 10:15:30` |
| RFC 2822 | `Mon, 07 Dec 2026 10:15:30 GMT` |
| syslog (no year) | `Dec  7 10:15:30` |
| ctime, Apache error log | `Mon Dec 07 10:15:30.123456 2026` |
| Android logcat (no year) | `12-07 10:15:30.123` (only at the start of the line) |
| German date | `07.12.2026 10:15:30` |
| HDFS | `081109 203615` (yyMMdd HHmmss) |
| glog (no year) | `I1207 10:15:30.123456` |
| Unix time | `1765102530` (seconds) or `1765102530123` (milliseconds) |

Time zones are not converted: a time is taken as written. Lines of one log therefore
compare correctly, and `--since`/`--until` are in the same clock as the log. Formats
without a year get the current year. A color code in front of the time is skipped.
A time without a date at the start of a line (logback's default `10:15:30.123`, also
`[10:15:30]`) is taken as a time of day: the timeline shows times only, and
`--since`/`--until` compare such lines by their time of day (`--since 14:30` works as
expected; the date of a full value is ignored for them).

Values for `--since` and `--until`:

| Value | Meaning |
| ----- | ------- |
| `2026-12-07` | that day (`--since`: from 00:00, `--until`: up to 23:59:59) |
| `"2026-12-07 14:30"` or `2026-12-07T14:30:15` | that moment (`--until` with minutes only: up to the end of that minute) |
| `14:30` | today at that time |
| `-30m`, `-2h`, `-1d` | that long before now (local time) |

### Field conditions (`--where`)

`--where` finds a field in the line as `key=value`, `key: value` or `"key": value` (JSON),
so the same condition works for logfmt, JSON lines and most key/value formats. Values may
be quoted.

| Condition | Meaning |
| --------- | ------- |
| `status=500`, `user=alice` | equal (text: ignoring case) |
| `status!=200` | not equal |
| `latency_ms>250`, `>=`, `<`, `<=` | numeric comparison; a unit after the number is ignored, so `"250ms"` counts as 250 |
| `msg~timeout` | field value contains the text |
| `msg!~debug` | field value does not contain it |
| `trace_id` | the field is present |

A line without the field does not match (except for `!=` and `!~`, which also require the
field to be present).

### Regular expressions (`-r`)

FastLog has its own regex engine. Patterns become an automaton that runs in time linear
to the line length, so there are no patterns that take exponential time. Supported:

```text
literals, .   [abc] [^a-z] [[:digit:]]   \d \w \s \D \W \S
* + ? {n} {n,} {n,m}        (a trailing ? for lazy matching is accepted and ignored)
( )  (?: )  (?i)  (?i: )  |
^ $ (start / end of the line)  \b \B  \A \z
\t \n \r \xHH \x{HHHH} \uHHHH, any other punctuation escaped with \
```

Not supported: backreferences and lookaround. Case-insensitive matching (`-i`, `(?i)`)
folds ASCII letters only. With `-o`, the leftmost-longest match is printed.

Regexes are fast when they contain literal text: FastLog extracts strings that every
match must contain (from `connection (refused|reset)` that is `connection `), looks for
those with the multi-literal search first, and runs the automaton only on lines that
contain one. A pattern like `\d+` without any literal runs the automaton on every line.

The matching lines are printed in parallel as well: without context lines (`-A`/`-B`/
`-C`), batches of matches are read back, highlighted and formatted on up to 8 threads and
written in their order. With `-o`, the automaton first finds where the leftmost match
ends and then tries only start positions before that whose first byte can begin a match.
On the 1.5 GB HDFS log (file in RAM, output to nowhere), `-o -r '\d+\.\d+\.\d+\.\d+:\d+'`
takes about 2.1 s (ripgrep 14.1: 3.3 s) and printing the lines with
`(Served|Receiving|Deleting) block` about 0.9 s (ripgrep: 1.1 s).

### Compressed files

`.gz` files are recognized by their content (not only by the name), decompressed to a
temporary file and analyzed like any other file. FastLog has its own inflate
implementation, so no zlib is needed. Files made of several gzip members
(`cat a.gz b.gz > c.gz`) are read completely, and the checksum of each member is checked;
a damaged file gives an error message instead of wrong counts. The temporary files are
deleted when the program ends. Decompression runs on one thread: a 200 MB log
compressed to 19 MB takes about 0.28 s including the search, on the test machine.

### JSON

`--json` prints one object per run with a `files` array. Each file has its statistics
(lines, bytes, encoding, line endings, ...) and, depending on the mode, the selected
lines (`matches` with `line`, `text` and, if the line has one, `time`), the level counts,
the groups (with `"new": true/false` when a baseline is used) and the timeline. Strings
are valid UTF-8; 8-bit text is converted from Windows-1252.

## Piped input and logs on other machines

Both programs read more than local files:

```text
journalctl -u nginx --since today | fastlog -E      piped input (no path given)
kubectl logs my-pod | fastlog -s                    report of a container's log
docker logs -f app 2>&1 | fastlog -f -W             live, as the lines arrive
fastlog -E - < app.log                              "-" is standard input
fastlog -E https://example.com/logs/app.log         a log a web server serves
fastlog -c -e timeout ftp://alice@files.example.com/logs/app.log
fastlog -f -W sftp://alice@web1/var/log/nginx/error.log      live
fastlog -E --merge sftp://web1/var/log/app.log sftp://web2/var/log/app.log
fastlog -s sftp://web1/var/log/nginx/                every file in a folder
fastlog -c -e timeout "sftp://web1/var/log/app-*.log"     files matching a pattern
some-command | fastlog-gui -                        the window, in live mode
fastlog-gui sftp://alice@web1/var/log/app.log
fastlog -c -e timeout ssh://alice@web1/var/log/      searched on the server, only results come back
fastlog-gui ssh://alice@web1/var/log/app.log          the window, analysis on the server
```

**Piped input.** Without a path, `fastlog` reads standard input when something is
piped in (with nothing piped in it prints the help). `-` names standard input
explicitly. With `-f` the lines are printed as they arrive, until the input ends or
Ctrl+C. The input is kept in a temporary file, so the report, `--merge` and the line
numbers work as with a file.

**Logs on other machines.** Supported are `http://`, `https://`, `ftp://`, `ftps://`
and `sftp://` URLs. No shell access is needed: SFTP access (which many hosting plans
give without SSH login), an FTP account or a web server that serves the log folder is
enough, and nothing is installed on the server. In an `sftp://` URL the path is
absolute (`sftp://web1/var/log/app.log`); `/~/` starts in the home folder
(`sftp://web1/~/logs/app.log`).

**Folders and patterns.** With SFTP and FTP, a URL may name a folder (ending in `/`) or
contain `*` and `?` in the file name (`sftp://web1/var/log/app-*.log`; quote it in the
shell). FastLog lists the folder on the server and reads every file in it that matches,
not its subfolders, like a local folder. A web server can't list a folder, so HTTP URLs
must name a file. In live mode the files found at the start are followed; a file that
appears later is taken only when the folder is opened again.

The log is copied to a temporary file on this computer, analyzed like a local file and
deleted when the program ends. With `-f` (or live mode in the window) FastLog looks
for new lines every 2 seconds and transfers only those: an HTTP range request, an FTP
resume or an SFTP `reget`. The last 4 KB it already has are fetched again with them
and must still match; if they don't, or the file got shorter, the file was rotated or
replaced and is copied again from the start (reported like a local rotation). If the
server can't be reached for a while, FastLog says so once, keeps trying, and says when
it is reachable again.

Logins:

- The user name comes from the URL (`sftp://alice@web1/...`) or `--user`.
- A password is asked for on the terminal when the server wants one, or taken from the
  environment variable `FASTLOG_PASSWORD` (for scripts). `user:password@` in the URL
  also works, but is then visible in the shell history and the process list.
- HTTP and FTP also read `~/.netrc` (on Windows `.netrc` or `_netrc` in your user folder).
- SFTP uses your SSH setup: keys, ssh-agent and the host names in `~/.ssh/config`. If a
  password is needed, FastLog hands it to ssh itself (as an `SSH_ASKPASS` program), so
  it never appears on a command line. The server's host key is stored on the first
  connection; a changed host key is an error.

The transfer is done by programs that come with the system: `curl` for HTTP and FTP
(part of Windows 10 and 11; on Linux the `curl` package) and the OpenSSH `sftp` client
for SFTP (part of Windows 10 and 11 as "OpenSSH Client"; on Linux `openssh-client`).

**Analyzing on the server (`ssh://`).** For large logs, FastLog can do the work on the
server: it connects with the OpenSSH client, puts its own Linux program there once
(`~/.cache/fastlog/fastlog-<sha256>`, about 3 MB) and runs the same command there. Only
the results come back: the matching lines, the summary, or for the window the analysis
and the lines that are shown. Before the program is copied, the server is checked: Linux
on x86-64, `sha256sum` present, enough free space. The copy is checked by its SHA-256
every time and replaced when FastLog is updated. On the server it runs with the user's
own rights, only reads, at low priority (`nice`, `ionice`) on half of the cores, and ends
when the connection closes. `fastlog --remove-agent ssh://alice@web1` removes it again.
This needs a shell login (SFTP-only accounts: use `sftp://`). On Windows, `fastlog-linux`
must be next to `fastlog.exe` (the Linux program that is copied to servers).

**Free space.** Copies (remote logs, piped input, decompressed `.gz` files) never fill
the disk: at least 1 GB always stays free. The size is checked before the copy and the
free space while it runs; a copy that would go below that is stopped with a message.

In the window: "From a server..." on the start page, the server button at the top or
Ctrl+L opens a dialog for the address, user and password. An address without `://`
is taken as SFTP (`web1/var/log/app.log`); folders and patterns work there too. The password is used for that connection
only and not saved. While the log is copied, the status bar shows how much has
arrived.

## The window

```text
fastlog-gui [files, folders, URLs or -]
```

Files and folders can also be opened later (Ctrl+O, Ctrl+D, or by dropping them on the
window), logs on other machines with Ctrl+L (see above).

- **Overview** (left): errors and warnings, lines per level, the most frequent problems
  (the groups described above) and the error keywords with their counts. Clicking any of
  them filters the line list.
- **Search** with three switches: match case (`Aa`), whole word, and regular expression
  (`.*`). Without `.*` the search field understands a small syntax:

  | Input | Lines that ... |
  | ----- | -------------- |
  | `timeout db` | contain all the words |
  | `"disk full"` | contain the phrase |
  | `-debug`, `-"health check"` | don't contain it |
  | `refused \| reset \| timeout` | contain one of them (one such group per search) |
  | `status>=500`, `user=alice`, `msg~timeout` | have that field (the conditions of `--where`) |

  The parts can be combined (`db -debug status>=500`). The header of the line list shows
  them as chips; clicking a chip removes it from the search. An invalid regex or a second
  `|` group is reported there too. The search combines with the level filter (All lines
  / Warnings + / Errors). Inputs over 1 MB open with "Warnings +" selected; if there are
  no warnings, the window switches to all lines.
- **Timeline**: when the errors (red) and warnings (yellow) happened. If the log has
  timestamps, the bars are spread over time with a time axis below; otherwise over the
  position in the file. Clicking a bar jumps to that place. Dragging across the bars
  selects a time range: only lines of that range are shown (with the search and level
  filter), the rest of the timeline is dimmed, and the range appears as a chip in the
  header of the line list; clicking the chip shows all times again.
- **Line list**: virtual, so 2 million matching lines scroll like 20. Search hits are
  highlighted. Marks beside the scroll bar show where in the list the errors (red),
  warnings (yellow) and bookmarks (blue) are.
- **Detail** (bottom): the selected line in full and its whole entry (a stack trace below
  an error line, up to 1,000 lines), with two lines before and three after it; the mouse
  wheel scrolls it. For JSON and key=value lines the fields are listed on the right
  (`time`, `level`, `msg`, `status`, ...; nested objects as their text).
- **Folders**: every text file below the opened folder, the one with the most problems
  first.
- **Bookmarks**: Ctrl+B or the button in the detail pane marks the selected line. Marked
  lines have an icon in the list and appear in the sidebar; F2 and Shift+F2 jump to the
  next and previous one, a right click in the sidebar removes one. Bookmarks are kept per
  file while the window is open, not saved.
- **Export** (button at the top or Ctrl+S): writes the lines currently shown (after
  search and filter) to `<logname>.fastlog-<date>-<time>.txt` next to the log, or into the
  current folder if the log's folder is not writable. The status bar says where.
- **Live** (button at the top): checks once a second whether an opened file has grown.
  Only the part that was added is analyzed and joined to what is shown, so an update
  costs as much as the new lines, not the whole file: with the 1.6 GB HDFS log open, 1 MB
  of new lines is shown after about 9 ms and 10 MB after about 15 ms, while analyzing the
  whole file again takes about 330 ms, and longer the bigger the file. A stack trace
  that continues across two writes is joined correctly. A file that shrank or got
  different first bytes (log rotation) and `.gz` files are analyzed again from the
  start. While live is on, a last line without a line break is left out until it is
  complete; turning live off shows it. The selection and scroll position stay; if the
  list was scrolled to the end, it stays at the end, so new lines appear as they are
  written. In a 5 minute test with 5,000 new lines a second and log rotation, the
  window's memory stayed between 14 and 22 MB.

Keys:

| Key | Action |
| --- | ------ |
| Ctrl+O | Open file |
| Ctrl+D or Ctrl+Shift+O | Open folder |
| Ctrl+L | Open a log from a server |
| Ctrl+F | Search |
| F5 | Analyze again |
| Up / Down / PgUp / PgDn / Home / End | Move the selection |
| Ctrl+C | Copy the selected line |
| Ctrl+B | Set or remove a bookmark |
| F2 / Shift+F2 | Next / previous bookmark |
| Ctrl+S | Export the shown lines |
| Esc | Clear the search (when the search field has focus), otherwise the selection |

The window also accepts a few options that are mainly used for tests and screenshots:
`--search TEXT`, `--regex`, `--filter 0|1|2`, `--select N`, `--since TIME`, `--until TIME`
(a time range as if dragged in the timeline), `--size WxH`, `--scale PERCENT`,
`--screenshot FILE.png` (draws one frame into a PNG and exits), `--remote-dialog URL` (shows
the server dialog) and `--threads N`.

How it is built: a software renderer draws every frame into a pixel buffer (anti-aliased
shapes, glyph atlases of DejaVu Sans and DejaVu Sans Mono that are generated by
`tools/fontgen.cpp` and compiled in, 100 to 200 % display scaling). The platform layer
only shows that buffer and reports input. On Windows that is user32/gdi32. On Linux the
program speaks the X11 protocol over the socket itself (`src/platform/linux/window.cpp`,
including clipboard and drag and drop), which is what makes a fully static Linux binary
possible. The analysis runs on background threads, so the window stays responsive while
a large file is read. File sizes on Windows: about 2.5 MB for `fastlog-gui.exe` and
1.8 MB for `fastlog.exe`. With a 27 MB log open the window uses about 30 MB of RAM. The
list keeps at most 2 million lines per file (as line number and position, 32 bytes each;
the text is read from the file when it is shown). With the 1.5 GB HDFS log (below) the
window needs about 57 MB on "Warnings +" and about 185 MB on "All lines" (Linux, peak).

## Checking for updates

`fastlog --update` (on Windows also the Start menu entry "Check for Updates") asks the
GitHub API for the latest release of `AGDNoob/FastLog`
(`https://api.github.com/repos/AGDNoob/FastLog/releases/latest`) and compares its version
number with its own:

- newer release: prints the version and the download link,
- same version: says so,
- the running version is newer than the release (a development build): says so,
- no answer: prints the reason (no connection, timeout after 10 seconds, HTTP status such
  as 404 when there is no release yet or 403/429 when GitHub's rate limit is reached) and
  exits with status 1.

It only reports; it does not download or install anything. Version numbers are compared
numerically, so 1.10.0 counts as newer than 1.9.0, and a leading `v` in the release tag
does not matter. On Windows the request goes through WinINet (part of Windows, uses the
system proxy settings). On Linux it calls `curl`; if curl is not installed, the message
says so.

## Performance and test hardware

All numbers were measured on one machine:

| Part | |
| ---- | - |
| CPU | AMD Ryzen 5 5600X (6 cores, 12 threads, AVX2) |
| RAM | 2 x 16 GB DDR4-3200, dual channel |
| SSD | Kingston NV1 NVMe, 500 GB, about 1.8 GB/s sequential read |
| OS | Windows 11; Linux numbers from Ubuntu in WSL2 on the same machine |
| Test file | `HDFS.log` from the Loghub collection, 1.58 GB (1.47 GiB), 11.2 million lines |

### Two kinds of measurement: file in RAM, file on the SSD

When a file has been read once, the operating system keeps it in RAM (the file cache, on
Linux the page cache). Reading it again then costs no disk access at all. Earlier versions
of this README gave one number, "1.4 GB/s on NVMe", without saying which case it was. That
number was close to the SSD's limit, so it said more about the SSD than about FastLog.

The numbers are now split:

- **File in RAM** (warm): the file was read just before. This measures FastLog itself:
  reading from the cache, analysis, threads. This is the normal case when you look at
  the same log several times, or at a log that is still being written.
- **File on the SSD** (cold): the file is not in RAM. On Windows the file was copied
  without using the cache before each run, on Linux the page cache was dropped. Here
  the SSD is the limit, and FastLog cannot be faster than the SSD.

### File in RAM

`fastlog --time` (time of the analysis, without process start), median of 5 runs,
Windows 11, 12 threads. GB/s here means 10^9 bytes per second, as `--time` prints it:

| Command | Time | Throughput |
| ------- | ---- | ---------- |
| `fastlog HDFS.log` (statistics, levels, keywords) | 200 ms | 7.9 GB/s |
| `fastlog -c -E HDFS.log` | 184 ms | 8.6 GB/s |
| `fastlog -s HDFS.log` (summary with grouping and timeline) | 224 ms | 7.0 GB/s |
| `fastlog -c -e blk_-1608999687919862906 HDFS.log` (269 lines) | 130 ms | 12 GB/s |
| `fastlog -c -e PacketResponder -a terminating HDFS.log` (1.7 million lines) | 146 ms | 11 GB/s |
| `fastlog -c -r "blk_-?[0-9]+" HDFS.log` (11.2 million lines) | 230 ms | 6.9 GB/s |
| `fastlog -c --since 2008-11-10 --until "2008-11-10 12:00" HDFS.log` (2.3 million lines) | 210 ms | 7.5 GB/s |
| statistics only, version 1.0.x (before levels and keywords existed) | 92 ms | 17 GB/s |

The match counts were checked against `grep -c`. A search with `-e`, `-r` or `-a` and no
level filter takes a faster path: only lines containing the search text are looked at
closely, the levels of all other lines are not computed.

### File on the SSD

Wall clock including process start, median of at least 3 runs, statistics only:

| Input | OS | 1.0.x (mmap) | now | limit |
| ----- | -- | ------------ | --- | ----- |
| 1.47 GB log | Windows 11 | 1.40 s (\*) | 0.86 s | SSD, about 1.85 GB/s |
| 1.47 GB log | Linux (WSL2) | 1.55 s | 0.99 s | SSD through the WSL disk |
| 4,000 files of 100 KB | Windows 11 | 2.80 s | 2.67 s | cost of opening files |
| 4,000 files of 100 KB | Linux (WSL2) | 0.43 s | 0.42 s | |

(\*) 2 of 6 runs of the old version took about 11 s instead. With the full analysis the
times stay the same: the analysis runs at 7 to 8 GB/s, far above what the SSD delivers.

### Why the reading code changed (mmap to block reads)

Version 1.0 memory-mapped the file. With the file in RAM that stopped at about 8 GB/s:
every 4 KB page causes a page fault the first time it is touched (about 385,000 for this
file), and those page faults are handled one after another by the memory manager, no
matter how many threads there are. From the SSD it was worse: 12 threads touching pages
all over the file turn one sequential read into many small random reads.

Now each thread reads its part of the file with positional reads (`ReadFile` with an
offset on Windows, `pread` on Linux) into its own 1 MB buffer and analyzes the buffer
while it is still in the CPU cache. Same file, in RAM, statistics only: 17 to 19 GB/s on
Windows, about 35 GB/s on Linux (mmap there: about 14 GB/s).

## How it works

### One pass for everything

Statistics, level detection, keyword counts, timestamps and the search all happen in
one pass over each 1 MB block, on all cores. Selected lines are stored only as line
number, byte offset and a few flags; their text is read from the file again when it is
printed. The command line prints selected lines while the rest of the file is still
being analyzed: chunks are handed over in file order as soon as the ones before them
are done, and only a few chunks may run ahead of that. Printing all 11 million lines of
the 1.5 GB HDFS log therefore needs under 100 MB of RAM (before: 880 to 960 MB), and
statistics or counting need about 17 MB, whatever the size of the file.

Large files (over 4 MB) are split into chunks whose boundaries are moved to the next
`\n`, so every chunk holds whole lines and the results of the chunks can be added up
(line numbers are adjusted when the chunks are merged). The counting kernels handle
lines, `\r\n` pairs and UTF-8 sequences that cross a buffer boundary.

### Multi-literal search

All search strings at once (the 20 level words, 24 keywords, every `-e`, `-a`, `-x` and
the literals taken from regexes) go through one AVX2 matcher of the "Teddy" type (as in
Hyperscan and ripgrep): it compares the first 1 to 4 bytes of all strings against 32
positions per step using nibble lookup tables (`vpshufb`), case-folded, with exact
tables for letters. Candidates are confirmed with a hash of the prefix and one masked
64-bit compare. That runs at about 3.2 GB/s per core on the HDFS log, mostly independent
of the number of strings. Without AVX2 a scalar version with per-byte bit masks is used.

### Regex engine

`src/inspect/regex.cpp` compiles a pattern to a Thompson NFA over UTF-8 bytes and runs
it as a DFA that is built lazily, state by state, while lines are searched. There is no
backtracking. Two shortcuts keep it fast: the literal prefilter described above, and,
when every match starts with a fixed text (`blk_` in `blk_-?\d+`), the automaton is only
started at the positions where that text occurs.

### Counting characters with SIMD

Instead of checking bytes one by one, 32 bytes are compared at once with AVX2:

```cpp
__m256i v = _mm256_loadu_si256(data + i);
__m256i cmp = _mm256_cmpeq_epi8(v, vnewline);
// cmp is 0xFF where the byte is '\n', 0x00 elsewhere
acc_nl = _mm256_sub_epi8(acc_nl, cmp);
```

After at most 255 steps (before the 8-bit counters overflow) the counters are summed
with `_mm256_sad_epu8`.

### Any x86-64 CPU, and other architectures

The SSE2 and AVX2 code is compiled into the same binary with
`__attribute__((target(...)))`. No `-march` flag is used, so the binary runs on every
x86-64 CPU. At startup `src/kernel/dispatch.hpp` checks with CPUID for AVX2, BMI1 and
POPCNT and that the operating system saves the AVX registers (OSXSAVE/XGETBV), then
picks the AVX2, SSE2 or scalar code. On other architectures (ARM64 and so on) only the
scalar code is compiled (`src/kernel/arch.hpp`); `-DFASTLOG_PORTABLE` forces that
configuration on x86 so it is built and tested there too. The environment variable
`FASTLOG_KERNEL=scalar|sse2|avx2` forces a kernel, for tests.

### UTF-8, UTF-16 and 8-bit text

Blocks that are pure ASCII skip validation (one `movemask` shows it). Blocks with other
bytes are checked with the SIMD algorithm from Keiser and Lemire, "Validating UTF-8 In
Less Than One Instruction Per Byte" (the one simdjson uses); only blocks that fail go
through an exact byte-by-byte check. UTF-16 files (with BOM, or recognized by the
pattern of zero bytes) have their own scanner and are converted line by line for the
analysis. Lines that are not valid UTF-8 are shown as Windows-1252.

### Threads

One thread pool for the whole run. Large files are processed one after another, each
split across all threads; small files are spread across the threads, largest first.

### Folder scanning

`std::filesystem` needs several system calls per file. On Windows FastLog uses
`FindFirstFileExW` with `FindExInfoBasic` and `FIND_FIRST_EX_LARGE_FETCH`, on Linux
`readdir` with `d_type`. This matters for folders with thousands of files.

### What the statistics mean

| Value | How it is determined | Accuracy |
| ----- | -------------------- | -------- |
| lines | number of `\n`, plus 1 if the file does not end with `\n` | exact |
| errors / warnings | level field or keywords, see above | heuristic, rules documented above |
| bytes | file size from the OS (`.gz`: size after decompression) | exact |
| empty lines | lines of length 0 after removing `\r` | exact |
| average / longest line | in bytes, without line ending (UTF-16: characters) | exact |
| encoding | BOM, UTF-16 without BOM (zero-byte pattern), strict UTF-8 check; otherwise "8-bit" | exact for UTF-8/16; which 8-bit code page is not determined |
| line endings | CRLF, LF, or `Mixed (n CRLF, m LF)` | exact |
| frequent delimiters | counts of `, ; : = \t \| space` | exact |
| ASCII share | ASCII characters / all characters (not bytes) | exact |

## Source files

```text
src/
├── main.cpp            command line: options, folder scanning, baseline
├── analyzer.cpp/.hpp   file reading, chunks, encoding detection, folder listing
├── read_buffer.hpp     per-thread read buffers
├── pool.hpp            thread pool
├── stats.hpp           result structures
├── cli/
│   ├── report.cpp      output: lines with context, -o, --merge, summary, JSON, colors
│   ├── follow.cpp      --follow: polling, rotation, tail
│   ├── remote.cpp      ssh:// on the command line, --remove-agent
│   ├── serve.cpp       FastLog on a server, answering the window (--agent --serve)
│   ├── options.hpp     the options that take a value
│   └── glob.hpp        --glob patterns
├── io/
│   ├── gzip.cpp        inflate (RFC 1951/1952), multi-member files, CRC check
│   ├── source.cpp      standard input and logs on other machines (curl, sftp)
│   ├── ssh.cpp         ssh://: checks the server, copies FastLog there (SHA-256)
│   ├── wire.cpp        the protocol between the window and FastLog on a server
│   ├── remote_logs.cpp the window's connection to a server
│   ├── sha256.cpp      SHA-256
│   └── temp_files.cpp  temporary files for decompressed logs
├── inspect/
│   ├── levels.hpp      level words, error and warning keywords
│   ├── matcher.cpp     AVX2 multi-literal matcher (Teddy type) and scalar fallback
│   ├── inspector.cpp   per-line analysis: levels, keywords, search, multi-line entries,
│   │                   groups, timeline
│   ├── regex.cpp       regex parser, NFA, lazy DFA
│   ├── timestamp.cpp   timestamp formats, --since/--until values
│   ├── fields.cpp      --where conditions, fields of a line for the detail pane
│   ├── search_syntax.cpp the window's search syntax (words, "phrases", -word, a | b, fields)
│   ├── textscan.cpp    small text helpers shared by the above
│   └── line_reader.cpp reads selected lines back (UTF-8 / 8-bit / UTF-16)
├── gui/
│   ├── canvas.cpp      software renderer, PNG and ICO encoder
│   ├── font_data.inc   glyph atlases (generated by tools/fontgen.cpp)
│   ├── ui.cpp          widgets and icons
│   ├── app.cpp         the FastLog window
│   └── main_gui.cpp    entry point, event loop
├── platform/
│   ├── platform.hpp    OS interface: file reads, folder listing, console, processes,
│   │                   update check
│   ├── windows/        ReadFile, FindFirstFileExW, WinINet, Win32 window
│   └── linux/          pread, readdir, curl, X11 window (protocol, no libX11)
└── kernel/
    ├── avx2.hpp        AVX2 kernel and SIMD UTF-8 validation
    ├── sse2.hpp        SSE2 version
    ├── scalar.hpp      reference version (also used as test oracle)
    ├── utf16.hpp       UTF-16 LE/BE scanner
    ├── types.hpp       shared state, UTF-8 validator
    ├── chunking.hpp    chunk boundaries at line ends
    ├── arch.hpp        x86 or other architectures
    └── dispatch.hpp    CPU detection, kernel selection
assets/                 icon, Windows resources, Linux .desktop file
tools/fontgen.cpp       makes src/gui/font_data.inc from the DejaVu fonts
```

### How it is tested

The test suite is kept outside this repository; `CMakeLists.txt` includes it when a
`tests/tests.cmake` is present. Before a release it is run on Windows, on Linux and in a
build with AddressSanitizer and UndefinedBehaviorSanitizer (including leak checks). It
covers:

- the SIMD kernels against the scalar version on random and hand-written input, the regex
  engine against `std::regex`, the gzip reader against files made by gzip at different
  settings, and the `fastlog` binary itself with the options above;
- the search syntax of the window (121 checks: words, phrases, exclusions, groups, field
  conditions and how they are written back when a chip is removed);
- level, continuation and timestamp of 130 lines in 26 log formats (JSON, logfmt, syslog,
  Apache/nginx, Java, Python, Go, klog, Rails, .NET, Serilog, PHP, PostgreSQL, MySQL,
  logcat, IIS, Docker, systemd, Windows, color codes, ...);
- 115 damaged inputs (random binary, NUL bytes, broken UTF-8 and UTF-16, a 20 MB line
  without a line break, only CRs, broken JSON and timestamps, truncated and bit-flipped
  gzip, logs with random corruption), each analyzed with several queries on 1 and 4
  threads and opened, filtered and drawn in the window;
- the live mode of the window: a log grows in many ways (partial lines, stack traces
  across writes, CRLF split between writes, a big write, UTF-16, rotation, replacement,
  folders); after every step what is shown must equal a fresh analysis;
- piped input and logs on other machines, against local HTTP, FTP and SFTP test
  servers: the counts must equal those of the local file, and with `-f` and in the
  window's live mode a log that grows, is rotated and is replaced by a longer one must
  come out line for line, each line once; plus wrong passwords, missing files and
  Ctrl+C (no temporary files may be left);
- `ssh://` against a local SSH test server: counts equal the local ones, the window's
  live mode over SSH, wrong passwords, removing the program;
- the protocol with the server: everything written is read back the same, 12,000
  damaged frames are refused, and the real `fastlog --agent --serve` answers like a
  local analysis and refuses bad requests;
- random and damaged input (fuzzing) for every parser of outside input: regex, search
  text, timestamps, fields, `ssh://` addresses, folder listings of servers, patterns
  (long runs: 200,000 inputs per parser under the sanitizers).

## What's planned

Ideas for the next versions, not promises and in no fixed order:

- **Regex prefilter:** pick the rarest literal of a pattern (for `(POST|PUT|DELETE) /api`
  the three words instead of ` /api`).
- **`ssh://` on ARM64 servers** and several servers in one command line call.
- **A new, signed Windows installer**, so that Windows SmartScreen no longer warns
  about it.
- More log formats (see below).

## Known problems

- **SmartScreen warning on Windows.** The installer and the `.exe` files are not
  code-signed yet, so Windows SmartScreen may warn when they are started for the first
  time ("More info" → "Run anyway").
- **`--follow` and copytruncate rotation:** lines written between the last read and the
  truncation can be missed (up to about 0.25 s of log). This is inherent to copytruncate;
  rotation by renaming loses nothing.
- **IIS logs** with a field order other than the default (`#Fields` changed) get their
  level from keywords only; the `#Fields` line is not read.
- **Times without a date** (logback) can't tell days apart: in a log over several days,
  the timeline and `--since`/`--until` only see the time of day.
- **Regex limits:** no backreferences or lookaround, and case-insensitive matching folds
  ASCII letters only.
- **Logs on other machines** are copied in full the first time, which takes as long as
  the connection needs (a 1 GB log over 100 Mbit/s: about 90 s). A file that is
  rewritten in place with the same last 4 KB is not noticed as replaced.
- **SFTP passwords in the window on Linux** need OpenSSH 8.4 or newer (for
  `SSH_ASKPASS_REQUIRE`); with older versions use an SSH key.
- **`ssh://`** needs a Linux x86-64 server with a shell login; one server per command
  line call; `--baseline` doesn't work with it.
- **Platforms:** no macOS build. On Linux the window needs X11 or XWayland.

## Requirements

- Any x86-64 CPU (SSE2 is the baseline, AVX2 is used when present). Other architectures:
  the code builds without the x86 SIMD code (tested with `-DFASTLOG_PORTABLE`).
- Windows 10 or 11. Windows 7 and 8.1 need the Universal C Runtime update (KB2999226).
- Linux: any distribution (static binaries). The window needs X11 or XWayland.
- Building: C++17, CMake 3.16 or newer.

## License

MIT. The window contains glyphs of the DejaVu fonts (Bitstream Vera license, see
`third_party/dejavu/LICENSE`).

---

I wrote FastLog because the log tools I used were too slow for large files.

AGDNoob
