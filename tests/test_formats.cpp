// Log formats: for lines of many real-world formats, the level the line
// gets, whether it continues the entry above (stack traces), and the time
// read from it. Generated from a reviewed corpus; when a change in the
// detection alters a line here, check it is right and update the line.

#include "../src/inspect/inspector.hpp"
#include "../src/inspect/timestamp.hpp"

#include <cstdio>
#include <string>
#include <vector>

using namespace fastlog::inspect;

namespace {

struct Line {
    const char* text;
    Level level;
    bool continuation;
    const char* time; // "" = none (continuation lines take the entry's)
};

struct Case {
    const char* name;
    std::vector<Line> lines;
};

const std::vector<Case>& cases() {
    static const std::vector<Case> v = {
        {"JSON lines",
         {
             {"{\"timestamp\":\"2024-05-01T10:00:00.123Z\",\"level\":\"error\",\"message\":\"db down\"}", Level::Error, false, "2024-05-01 10:00:00"},
             {"{\"time\":\"2024-05-01T10:00:01Z\",\"severity\":\"WARNING\",\"msg\":\"slow\"}", Level::Warning, false, "2024-05-01 10:00:01"},
             {"{\"ts\":1714557602.5,\"lvl\":\"info\",\"msg\":\"ok\"}", Level::Info, false, "2024-05-01 10:00:02"},
             {"{\"@timestamp\":\"2024-05-01T10:00:03+02:00\",\"log.level\":\"ERROR\",\"message\":\"x\"}", Level::Error, false, "2024-05-01 10:00:03"},
             {"{\"@t\":\"2024-05-01T10:00:04.0000000Z\",\"@l\":\"Error\",\"@mt\":\"Failed {Thing}\"}", Level::Error, false, "2024-05-01 10:00:04"},
             {"{\"level\":30,\"time\":1714557605000,\"msg\":\"pino info\"}", Level::Info, false, "2024-05-01 10:00:05"},
             {"{\"level\":50,\"time\":1714557606000,\"msg\":\"pino error\"}", Level::Error, false, "2024-05-01 10:00:06"},
             {"{\"msg\":\"no level but error in text\",\"time\":\"2024-05-01T10:00:07Z\"}", Level::Error, false, "2024-05-01 10:00:07"},
             {"{\"level\":\"info\",\"msg\":\"request\",\"status\":500,\"error\":null}", Level::Info, false, "2024-05-01 10:00:07"},
         }},
        {"logfmt",
         {
             {"ts=2024-05-01T10:00:00Z level=error msg=\"connection reset\"", Level::Error, false, "2024-05-01 10:00:00"},
             {"time=\"2024-05-01T10:00:01Z\" level=warning msg=\"disk 90%\"", Level::Warning, false, "2024-05-01 10:00:01"},
             {"t=2024-05-01T10:00:02+0000 lvl=info msg=\"started\"", Level::Info, false, "2024-05-01 10:00:02"},
             {"level=debug caller=main.go:12 msg=\"tick\"", Level::Debug, false, "2024-05-01 10:00:02"},
         }},
        {"syslog RFC3164",
         {
             {"<34>Oct 11 22:14:15 mymachine su: 'su root' failed for lonvick on /dev/pts/8", Level::Fatal, false, "2024-10-11 22:14:15"},
             {"<13>Feb  5 17:32:18 host app[123]: started ok", Level::Info, false, "2024-02-05 17:32:18"},
             {"May  1 10:00:00 host kernel: [12345.678] Out of memory: Killed process 42", Level::Error, false, "2024-05-01 10:00:00"},
             {"May  1 10:00:01 host sshd[99]: error: PAM: Authentication failure", Level::Error, false, "2024-05-01 10:00:01"},
         }},
        {"syslog RFC5424",
         {
             {"<165>1 2003-10-11T22:14:15.003Z mymachine.example.com evntslog - ID47 [exampleSDID@32473 iut=\"3\"] An application event", Level::Info, false, "2003-10-11 22:14:15"},
             {"<11>1 2024-05-01T10:00:00.000+02:00 host app 123 - - something broke", Level::Error, false, "2024-05-01 10:00:00"},
         }},
        {"nginx/apache access",
         {
             {"127.0.0.1 - - [01/May/2024:10:00:00 +0000] \"GET /index.html HTTP/1.1\" 200 612 \"-\" \"curl/8.0\"", Level::Info, false, "2024-05-01 10:00:00"},
             {"10.0.0.2 - bob [01/May/2024:10:00:01 +0000] \"POST /api/error HTTP/1.1\" 500 12 \"-\" \"Mozilla/5.0\"", Level::Error, false, "2024-05-01 10:00:01"},
         }},
        {"nginx error",
         {
             {"2024/05/01 10:00:00 [error] 1234#1234: *1 open() \"/usr/share/nginx/html/x\" failed (2: No such file or directory)", Level::Error, false, "2024-05-01 10:00:00"},
             {"2024/05/01 10:00:01 [warn] 1234#1234: *2 an upstream response is buffered", Level::Warning, false, "2024-05-01 10:00:01"},
             {"2024/05/01 10:00:02 [notice] 1#1: start worker processes", Level::Info, false, "2024-05-01 10:00:02"},
             {"2024/05/01 10:00:03 [crit] 1#1: SSL_do_handshake() failed", Level::Fatal, false, "2024-05-01 10:00:03"},
         }},
        {"apache error",
         {
             {"[Wed May 01 10:00:00.123456 2024] [core:error] [pid 1234] [client 1.2.3.4:5678] AH00126: Invalid URI in request", Level::Error, false, "2024-05-01 10:00:00"},
             {"[Wed May 01 10:00:01.123456 2024] \x1b""[mpm_event:notice] [pid 1:tid 2] AH00489: Apache/2.4 configured", Level::Info, false, "2024-05-01 10:00:01"},
         }},
        {"Java log4j + stack trace",
         {
             {"2024-05-01 10:00:00,123 ERROR \x1b""[main] com.example.App - Unhandled", Level::Error, false, "2024-05-01 10:00:00"},
             {"java.lang.IllegalStateException: boom", Level::Error, true, ""},
             {"\tat com.example.App.run(App.java:10)", Level::Error, true, ""},
             {"\tat com.example.App.main(App.java:5)", Level::Error, true, ""},
             {"Caused by: java.io.IOException: disk", Level::Error, true, ""},
             {"\tat com.example.Io.read(Io.java:3)", Level::Error, true, ""},
             {"\t... 5 more", Level::Error, true, ""},
             {"2024-05-01 10:00:01,000 INFO  \x1b""[main] com.example.App - next", Level::Info, false, "2024-05-01 10:00:01"},
         }},
        {"Java logback",
         {
             {"10:00:00.123 \x1b""[main] WARN  c.e.Foo - low memory", Level::Warning, false, ""},
             {"10:00:01.456 [http-nio-8080-exec-1] ERROR o.a.c.c.C.[.[.[/].[dispatcherServlet] - Servlet.service() threw exception", Level::Error, false, ""},
         }},
        {"Python logging + traceback",
         {
             {"2024-05-01 10:00:00,123 - root - ERROR - failed to load", Level::Error, false, "2024-05-01 10:00:00"},
             {"Traceback (most recent call last):", Level::Error, true, ""},
             {"  File \"app.py\", line 3, in <module>", Level::Error, true, ""},
             {"    main()", Level::Error, true, ""},
             {"ValueError: bad value", Level::Error, true, ""},
             {"2024-05-01 10:00:01,123 - root - INFO - ok", Level::Info, false, "2024-05-01 10:00:01"},
             {"ERROR:root:basic config error", Level::Error, false, "2024-05-01 10:00:01"},
             {"WARNING:urllib3.connectionpool:Retrying", Level::Warning, false, "2024-05-01 10:00:01"},
             {"INFO:root:fine", Level::Info, false, "2024-05-01 10:00:01"},
         }},
        {"Go",
         {
             {"2024/05/01 10:00:00 http: panic serving 1.2.3.4: runtime error", Level::Error, false, "2024-05-01 10:00:00"},
             {"panic: runtime error: index out of range [3] with length 3", Level::Fatal, false, "2024-05-01 10:00:00"},
             {"", Level::None, false, "2024-05-01 10:00:00"},
             {"goroutine 1 [running]:", Level::None, false, "2024-05-01 10:00:00"},
             {"main.main()", Level::None, false, "2024-05-01 10:00:00"},
             {"\t/app/main.go:8 +0x1d", Level::None, false, "2024-05-01 10:00:00"},
             {"exit status 2", Level::None, false, "2024-05-01 10:00:00"},
         }},
        {"klog / glog",
         {
             {"E0501 10:00:00.123456       1 controller.go:114] error syncing 'default/x': timeout", Level::Error, false, "2024-05-01 10:00:00"},
             {"W0501 10:00:01.000000       1 reflector.go:324] watch ended", Level::Warning, false, "2024-05-01 10:00:01"},
             {"I0501 10:00:02.000000       1 main.go:12] started", Level::Info, false, "2024-05-01 10:00:02"},
             {"F0501 10:00:03.000000       1 main.go:13] fatal problem", Level::Fatal, false, "2024-05-01 10:00:03"},
         }},
        {"Rails / Ruby Logger",
         {
             {"E, [2024-05-01T10:00:00.123456 #1234] ERROR -- : boom", Level::Error, false, "2024-05-01 10:00:00"},
             {"W, [2024-05-01T10:00:01.123456 #1234]  WARN -- : careful", Level::Warning, false, "2024-05-01 10:00:01"},
             {"I, [2024-05-01T10:00:02.123456 #1234]  INFO -- : Started GET \"/\"", Level::Info, false, "2024-05-01 10:00:02"},
         }},
        {".NET console",
         {
             {"fail: Microsoft.AspNetCore.Server.Kestrel[13]", Level::Error, false, ""},
             {"      Connection id \"0HM\", Request id \"0HM:1\": An unhandled exception was thrown by the application.", Level::Error, true, ""},
             {"warn: Microsoft.AspNetCore.DataProtection[35]", Level::Warning, false, ""},
             {"      No XML encryptor configured.", Level::Warning, true, ""},
             {"info: Microsoft.Hosting.Lifetime[0]", Level::Info, false, ""},
             {"      Now listening on: http://localhost:5000", Level::Info, true, ""},
             {"crit: Program[0]", Level::Fatal, false, ""},
             {"      Host terminated unexpectedly", Level::Fatal, true, ""},
         }},
        {"Serilog",
         {
             {"[10:00:00 ERR] Unhandled exception", Level::Error, false, ""},
             {"[10:00:01 WRN] Slow", Level::Warning, false, ""},
             {"[10:00:02 INF] Started", Level::Info, false, ""},
             {"[10:00:03 FTL] Dead", Level::Fatal, false, ""},
             {"[10:00:04 DBG] tick", Level::Debug, false, ""},
         }},
        {"PHP",
         {
             {"[01-May-2024 10:00:00 UTC] PHP Fatal error:  Uncaught Error: Call to undefined function foo() in /x.php:3", Level::Error, false, "2024-05-01 10:00:00"},
             {"[01-May-2024 10:00:01 UTC] PHP Warning:  Undefined variable $x in /x.php on line 4", Level::Warning, false, "2024-05-01 10:00:01"},
             {"[01-May-2024 10:00:02 UTC] PHP Notice:  Undefined index: a", Level::Info, false, "2024-05-01 10:00:02"},
             {"[01-May-2024 10:00:03 UTC] PHP Deprecated:  Function x() is deprecated", Level::Warning, false, "2024-05-01 10:00:03"},
         }},
        {"PostgreSQL",
         {
             {"2024-05-01 10:00:00.123 UTC [123] ERROR:  relation \"foo\" does not exist at character 15", Level::Error, false, "2024-05-01 10:00:00"},
             {"2024-05-01 10:00:00.123 UTC [123] STATEMENT:  select * from foo;", Level::None, false, "2024-05-01 10:00:00"},
             {"2024-05-01 10:00:01.000 UTC [124] LOG:  checkpoint starting: time", Level::None, false, "2024-05-01 10:00:01"},
             {"2024-05-01 10:00:02.000 UTC [125] FATAL:  password authentication failed for user \"x\"", Level::Fatal, false, "2024-05-01 10:00:02"},
             {"2024-05-01 10:00:03.000 UTC [126] WARNING:  there is no transaction in progress", Level::Warning, false, "2024-05-01 10:00:03"},
         }},
        {"MySQL",
         {
             {"2024-05-01T10:00:00.123456Z 0 [ERROR] [MY-010119] [Server] Aborting", Level::Error, false, "2024-05-01 10:00:00"},
             {"2024-05-01T10:00:01.123456Z 0 [Warning] [MY-010068] [Server] CA certificate is self signed.", Level::Warning, false, "2024-05-01 10:00:01"},
             {"2024-05-01T10:00:02.123456Z 0 [Note] [MY-010120] [Server] Binlog end", Level::Info, false, "2024-05-01 10:00:02"},
             {"2024-05-01T10:00:03.123456Z 0 [System] [MY-010116] [Server] starting", Level::None, false, "2024-05-01 10:00:03"},
         }},
        {"Android logcat",
         {
             {"05-01 10:00:00.123  1234  1234 E AndroidRuntime: FATAL EXCEPTION: main", Level::Error, false, "2024-05-01 10:00:00"},
             {"05-01 10:00:00.124  1234  1234 E AndroidRuntime: Process: com.x, PID: 1234", Level::Error, false, "2024-05-01 10:00:00"},
             {"05-01 10:00:01.000  1234  1240 W System.err: warning thing", Level::Warning, false, "2024-05-01 10:00:01"},
             {"05-01 10:00:02.000  1234  1240 I ActivityManager: Start proc", Level::Info, false, "2024-05-01 10:00:02"},
             {"05-01 10:00:03.000  1234  1240 D Tag: debug", Level::Debug, false, "2024-05-01 10:00:03"},
         }},
        {"IIS W3C",
         {
             {"#Software: Microsoft Internet Information Services 10.0", Level::None, false, ""},
             {"#Fields: date time s-ip cs-method cs-uri-stem cs-uri-query s-port cs-username c-ip cs(User-Agent) sc-status sc-substatus sc-win32-status time-taken", Level::None, false, ""},
             {"2024-05-01 10:00:00 10.0.0.1 GET /default.htm - 80 - 10.0.0.2 Mozilla/5.0 200 0 0 15", Level::None, false, "2024-05-01 10:00:00"},
             {"2024-05-01 10:00:01 10.0.0.1 GET /error.aspx - 80 - 10.0.0.2 Mozilla/5.0 500 0 0 31", Level::Error, false, "2024-05-01 10:00:01"},
         }},
        {"docker json",
         {
             {"{\"log\":\"2024-05-01T10:00:00Z ERROR something\\n\",\"stream\":\"stderr\",\"time\":\"2024-05-01T10:00:00.123456789Z\"}", Level::Error, false, "2024-05-01 10:00:00"},
             {"{\"log\":\"all good\\n\",\"stream\":\"stdout\",\"time\":\"2024-05-01T10:00:01.123456789Z\"}", Level::None, false, "2024-05-01 10:00:01"},
         }},
        {"ANSI colors",
         {
             {"2024-05-01 10:00:00 \x1b""[31mERROR\x1b""[0m colored error", Level::Error, false, "2024-05-01 10:00:00"},
             {"2024-05-01 10:00:01 \x1b""[33mWARN\x1b""[0m colored warning", Level::Warning, false, "2024-05-01 10:00:01"},
             {"\x1b""[2m2024-05-01T10:00:02Z\x1b""[0m \x1b""[32m INFO\x1b""[0m colored info", Level::Info, false, "2024-05-01 10:00:02"},
         }},
        {"systemd journal short-iso",
         {
             {"2024-05-01T10:00:00+0200 host systemd[1]: Failed to start Foo Service.", Level::Error, false, "2024-05-01 10:00:00"},
             {"2024-05-01T10:00:01+0200 host systemd[1]: Started Bar.", Level::None, false, "2024-05-01 10:00:01"},
         }},
        {"Windows CBS / setupapi / CSV event export",
         {
             {"2024-05-01 10:00:00, Error                 CBS    Failed to process single phase execution. [HRESULT = 0x800f0922]", Level::Error, false, "2024-05-01 10:00:00"},
             {"2024-05-01 10:00:01, Info                  CBS    Starting TrustedInstaller", Level::Info, false, "2024-05-01 10:00:01"},
             {"\"Error\",\"01.05.2024 10:00:00\",\"Service Control Manager\",\"7000\",\"None\",\"The service failed to start.\"", Level::Error, false, "2024-05-01 10:00:00"},
             {"\"Warning\",\"01.05.2024 10:00:01\",\"Disk\",\"153\",\"None\",\"IO retried.\"", Level::Warning, false, "2024-05-01 10:00:01"},
         }},
        {"Epoch prefixed",
         {
             {"1714557600 ERROR epoch seconds", Level::Error, false, "2024-05-01 10:00:00"},
             {"1714557600123 WARN epoch millis", Level::Warning, false, "2024-05-01 10:00:00"},
             {"1714557600.123456 INFO epoch fractional", Level::Info, false, "2024-05-01 10:00:00"},
         }},
        {"Misc tricky words (should NOT be errors)",
         {
             {"2024-05-01 10:00:00 INFO errors=0 failures=0 warnings=0", Level::Info, false, "2024-05-01 10:00:00"},
             {"2024-05-01 10:00:01 INFO Error handling configured", Level::Info, false, "2024-05-01 10:00:01"},
             {"2024-05-01 10:00:02 DEBUG processed 0 errors", Level::Debug, false, "2024-05-01 10:00:02"},
             {"2024-05-01 10:00:03 INFO user \"error\" logged in", Level::Info, false, "2024-05-01 10:00:03"},
         }},
    };
    return v;
}

} // namespace

int main() {
    int failures = 0, checks = 0;
    for (const Case& c : cases()) {
        std::string text;
        for (const Line& l : c.lines) text += std::string(l.text) + "\n";
        Options o;
        o.all_lines = true;
        o.match_times = true;
        o.timeline = true;
        o.default_year = 2024;
        const Query q(o);
        ChunkInspector ci(q, text.size());
        ci.feed(text.data(), text.size(), 0);
        ci.finish();
        const Result r = ChunkInspector::merge({std::move(ci.result())}, UINT64_MAX, 1000);
        if (r.matches.size() != c.lines.size()) {
            std::printf("FAIL %s: %zu lines, %zu results\n", c.name, c.lines.size(), r.matches.size());
            ++failures;
            continue;
        }
        for (size_t i = 0; i < c.lines.size(); ++i) {
            const Line& l = c.lines[i];
            const Match& m = r.matches[i];
            ++checks;
            const bool cont = (m.flags & kMatchContinuation) != 0;
            const std::string t = m.time == kNoTime ? std::string() : format_time(m.time);
            const bool time_ok = cont || t == l.time;
            if (m.level != l.level || cont != l.continuation || !time_ok) {
                ++failures;
                std::printf("FAIL %s, line %zu: level %s (want %s), continuation %d (want %d), time '%s' (want '%s')\n  %s\n",
                            c.name, i + 1, level_name(m.level), level_name(l.level), cont, l.continuation, t.c_str(), l.time,
                            l.text);
            }
        }
    }
    std::printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
