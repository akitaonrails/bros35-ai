// The session log (2026-11-28, after msr2ds's native/runtime/log.c): one file for each play session,
// logs/bros35_<date>_<time>.log, the newest 10 kept, so a later start never overwrites the one a player reports from
// (until then each start moved bros35.log to bros35.previous.log, and a third start lost it). Everything the program
// writes to stderr (and to stdout, when nothing else takes it) goes through a pipe to a writer thread, which
//   - starts each line with the clock time and the seconds since the start: "[19:30:05.123 +12.345] [bots] ...",
//   - writes the player's home folder as %USERPROFILE% (Windows) or ~, so a player can attach the log as it is,
//   - writes each line to the file as it comes (the game's threads only fill the pipe, never wait for the disk),
//   - stops at 10 MB, after which only errors, crash reports and the last line are written.
// Whatever stderr was given before (a console, a test's redirection, RecompLauncher's capture) gets the same lines,
// unchanged and without the times. A crash (runtime/dispatch.c) first has the pipe emptied into the file
// (log_crash_sync: the rest of its report then goes straight to the file); the end of the program writes an "[exit]"
// line (log_finish), so a log without one ended in a crash or a killed process. An update's restart (plat_exec) goes
// on in the same file (BROS35_LOG_FILE).
#ifndef _WIN32
#define _GNU_SOURCE
#endif
#include "log.h"

#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#include <psapi.h>
#include <winioctl.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/utsname.h>
#include <unistd.h>
#endif
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif
#ifdef __APPLE__
#include <mach/mach.h>
#include <sys/mount.h>
#include <sys/sysctl.h>
#elif !defined(_WIN32)
#include <sys/vfs.h>
#endif

#ifndef BROS35_COMMIT
#define BROS35_COMMIT "unknown"
#endif
#ifndef BROS35_BUILD_DATE
#define BROS35_BUILD_DATE "unknown"
#endif

#define LOG_KEEP 10               // sessions kept, this one included
#define LOG_CAP (10u << 20)       // a session's lines; then only errors, crash reports and the end
#define LOG_HARD_CAP (12u << 20)  // not even those past this
#define LOG_NAME "bros35_"

static char g_path[1024];
static double g_t0;
static volatile int g_on, g_direct, g_finished, g_stdout_too;
static volatile unsigned g_sync_asked, g_sync_seen;  // (sync_writer)
static unsigned long long g_written;
static int g_capped;
static char g_home[2][512];
static size_t g_home_n[2];
static const char *g_home_as = "~";
#ifdef _WIN32
static HANDLE g_file = INVALID_HANDLE_VALUE, g_read, g_tee;
static int g_errfd = 2, g_outfd = 1;
#else
static int g_file = -1, g_read = -1, g_tee = -1;
#endif

const char *log_path(void) { return g_path; }
bool log_active(void) { return g_on; }
bool log_stderr_elsewhere(void) {
#ifdef _WIN32
    return g_tee != NULL;
#else
    return g_tee >= 0;
#endif
}

static double mono_s(void) {
#ifdef _WIN32
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)f.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
#endif
}
static void clock_text(char *out, size_t n) {  // 19:30:05.123, the computer's own time (out: 32 bytes)
#ifdef _WIN32
    SYSTEMTIME st;
    GetLocalTime(&st);
    snprintf(out, n, "%02u:%02u:%02u.%03u", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    const time_t s = ts.tv_sec;
    localtime_r(&s, &tm);
    snprintf(out, n, "%02d:%02d:%02d.%03ld", tm.tm_hour, tm.tm_min, tm.tm_sec, (long)(ts.tv_nsec / 1000000));
#endif
}
static void nap_ms(int ms) {
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
#endif
}

// ---------------------------------------------------------------- writing
static void file_write(const char *s, size_t n) {
#ifdef _WIN32
    DWORD w;
    while (n) {
        if (!WriteFile(g_file, s, (DWORD)n, &w, NULL) || !w) return;
        s += w, n -= w;
    }
#else
    while (n) {
        const ssize_t w = write(g_file, s, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return;
        s += w, n -= (size_t)w;
    }
#endif
}
static void tee_write(const char *s, size_t n) {
#ifdef _WIN32
    DWORD w;
    if (!g_tee) return;
    while (n) {
        if (!WriteFile(g_tee, s, (DWORD)n, &w, NULL) || !w) { g_tee = NULL; return; }
        s += w, n -= w;
    }
#else
    if (g_tee < 0) return;
    while (n) {
        const ssize_t w = write(g_tee, s, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) { g_tee = -1; return; }
        s += w, n -= (size_t)w;
    }
#endif
}
static char tee_buf[1 << 16];  // the lines as given, for whatever stderr was before
static size_t tee_n;
static void tee_flush(void) {
    if (tee_n) tee_write(tee_buf, tee_n), tee_n = 0;
}
static void tee_put(const char *s, size_t n) {
#ifdef _WIN32
    if (!g_tee) return;
#else
    if (g_tee < 0) return;
#endif
    if (tee_n + n > sizeof tee_buf) tee_flush();
    if (n > sizeof tee_buf) { tee_write(s, n); return; }
    memcpy(tee_buf + tee_n, s, n);
    tee_n += n;
}

static char out_buf[1 << 18];
static size_t out_n;
static void out_flush(void) {
    if (out_n) file_write(out_buf, out_n), g_written += out_n, out_n = 0;
}
static void out_put(const char *s, size_t n) {
    if (out_n + n > sizeof out_buf) out_flush();
    if (n > sizeof out_buf) { file_write(s, n); g_written += n; return; }
    memcpy(out_buf + out_n, s, n);
    out_n += n;
}

// the player's home folder, as Windows (both slashes) or the system writes it, unless followed by more of a name
static void home_init(void) {
#ifdef _WIN32
    const char *h = getenv("USERPROFILE");
    g_home_as = "%USERPROFILE%";
#else
    const char *h = getenv("HOME");
    g_home_as = "~";
#endif
    if (!h || strlen(h) < 4 || strlen(h) >= sizeof g_home[0]) return;  // ("/", "/" + a short name: nothing to hide)
    snprintf(g_home[0], sizeof g_home[0], "%s", h);
    size_t n = strlen(g_home[0]);
    while (n > 1 && (g_home[0][n - 1] == '/' || g_home[0][n - 1] == '\\')) g_home[0][--n] = 0;
    g_home_n[0] = n;
    memcpy(g_home[1], g_home[0], n + 1);
    for (size_t i = 0; i < n; i++)
        if (g_home[1][i] == '\\') g_home[1][i] = '/';
    g_home_n[1] = strcmp(g_home[0], g_home[1]) ? n : 0;
}
static size_t home_at(const char *s, size_t left) {
    for (int k = 0; k < 2; k++) {
        const size_t n = g_home_n[k];
        if (!n || n > left) continue;
#ifdef _WIN32
        if (_strnicmp(s, g_home[k], n)) continue;
#else
        if (strncmp(s, g_home[k], n)) continue;
#endif
        const unsigned char c = n < left ? (unsigned char)s[n] : 0;
        if (isalnum(c) || c == '.' || c == '_' || c == '-') continue;  // (C:\Users\Lou is not C:\Users\Louise)
        return n;
    }
    return 0;
}

// after the cap: the lines that still count
static int important(const char *s, size_t n) {
    static const char *const words[] = {"crash", "error", "fail", "lost", "exception", "abort", "fatal", "[exit]",
                                        "[hang]", "***", "signal"};
    char low[512];
    const size_t m = n < sizeof low - 1 ? n : sizeof low - 1;
    for (size_t i = 0; i < m; i++) low[i] = (char)tolower((unsigned char)s[i]);
    low[m] = 0;
    for (size_t w = 0; w < sizeof words / sizeof *words; w++)
        if (strstr(low, words[w])) return 1;
    return 0;
}

static void emit_line(const char *s, size_t n) {
    while (n && (s[n - 1] == '\r' || s[n - 1] == '\n')) n--;
    if (g_capped) {
        if (g_written >= LOG_HARD_CAP || !important(s, n)) return;
    } else if (g_written + out_n + n + 64 > LOG_CAP) {
        g_capped = 1;
        static const char note[] = "[log] this session's log reached 10 MB: from here on only errors, crash reports "
                                   "and its last line";
        emit_line(note, sizeof note - 1);
        if (!important(s, n)) return;
    }
    char head[64], ts[32];
    clock_text(ts, sizeof ts);
    const int hn = snprintf(head, sizeof head, "[%s +%.3f] ", ts, mono_s() - g_t0);
    out_put(head, hn > 0 ? (size_t)hn : 0);
    size_t from = 0;
    for (size_t i = 0; i < n;) {
        const size_t h = home_at(s + i, n - i);
        if (h) {
            out_put(s + from, i - from);
            out_put(g_home_as, strlen(g_home_as));
            i += h, from = i;
        } else i++;
    }
    out_put(s + from, n - from);
#ifdef _WIN32
    out_put("\r\n", 2);
#else
    out_put("\n", 1);
#endif
}

#define SYNC_MARK "\001log-sync "  // (sync_writer: a line of its own, neither written nor passed on)
static void line_done(const char *s, size_t n) {
    if (n > sizeof SYNC_MARK - 1 && !memcmp(s, SYNC_MARK, sizeof SYNC_MARK - 1)) {
        g_sync_seen = (unsigned)strtoul(s + sizeof SYNC_MARK - 1, NULL, 10);
        return;
    }
    tee_put(s, n);
    tee_put("\n", 1);
    emit_line(s, n);
}
static void *writer(void *arg) {
    (void)arg;
    static char in[65536];
    size_t have = 0;
    for (;;) {
#ifdef _WIN32
        DWORD got = 0;
        if (!ReadFile(g_read, in + have, (DWORD)(sizeof in - have), &got, NULL) || !got) break;
        const size_t n = got;
#else
        const ssize_t r = read(g_read, in + have, sizeof in - have);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        const size_t n = (size_t)r;
#endif
        size_t start = 0;
        for (size_t i = have; i < have + n; i++)
            if (in[i] == '\n') line_done(in + start, i - start), start = i + 1;
        have += n;
        if (!start && have == sizeof in) line_done(in, have), have = 0;  // (a line longer than the buffer)
        else if (start) memmove(in, in + start, have - start), have -= start;
        out_flush();
        tee_flush();
    }
    if (have) line_done(in, have);
    out_flush();
    tee_flush();
    return NULL;
}

// Everything written so far is in the file once this returns (or `ms` have passed: a writer that cannot go on, the
// crashing thread itself). A numbered mark goes down the pipe after it, and the writer says when it reaches it.
// (Asking the pipe whether it is empty does not work on Windows: PeekNamedPipe waits behind the writer's pending
// ReadFile on the same handle, which waits for more lines - msr2ds hung at its end so.)
static void sync_writer(int ms) {
    const unsigned n = ++g_sync_asked;
    char mark[32];
    const int k = snprintf(mark, sizeof mark, SYNC_MARK "%u\n", n);
    fflush(stderr);
    if (g_stdout_too) fflush(stdout);
#ifdef _WIN32
    _write(g_errfd, mark, (unsigned)k);
#else
    for (const char *p = mark, *e = mark + k; p < e;) {
        const ssize_t w = write(2, p, (size_t)(e - p));
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) break;
        p += w;
    }
#endif
    for (int waited = 0; waited < ms && g_sync_seen < n; waited += 2) nap_ms(2);
}

// stderr (and stdout, if it went to the pipe) straight to the file, for what the crash report or the end write
static void go_direct(void) {
    if (g_direct) return;
#ifdef _WIN32
    HANDLE d;
    if (!DuplicateHandle(GetCurrentProcess(), g_file, GetCurrentProcess(), &d, 0, FALSE, DUPLICATE_SAME_ACCESS)) return;
    const int fd = _open_osfhandle((intptr_t)d, _O_WRONLY | _O_BINARY);
    if (fd < 0) { CloseHandle(d); return; }
    _dup2(fd, g_errfd);
    SetStdHandle(STD_ERROR_HANDLE, (HANDLE)_get_osfhandle(g_errfd));
    if (g_stdout_too) {
        _dup2(fd, g_outfd);
        SetStdHandle(STD_OUTPUT_HANDLE, (HANDLE)_get_osfhandle(g_outfd));
    }
    _close(fd);
#else
    dup2(g_file, 2);
    if (g_stdout_too) dup2(g_file, 1);
#endif
    g_direct = 1;
}

void log_crash_sync(void) {
    if (!g_on || g_direct) return;
    sync_writer(400);
    go_direct();
    char line[128], ts[32];
    clock_text(ts, sizeof ts);
    const int n = snprintf(line, sizeof line, "[%s +%.3f] [log] (a crash: from here on written straight to the file)\n",
                           ts, mono_s() - g_t0);
    if (n > 0) file_write(line, (size_t)n);
}

void log_finish(const char *how) {
    if (!g_on || g_finished || g_direct) return;
    g_finished = 1;
    const unsigned s = (unsigned)(mono_s() - g_t0);
    fprintf(stderr, "[exit] the session ended (%s) after %u:%02u:%02u\n", how ? how : "?", s / 3600, s / 60 % 60, s % 60);
    sync_writer(1000);
    go_direct();  // (anything the runtime's exit writes)
}
static void log_at_exit(void) { log_finish("the program ended"); }

intptr_t log_before_exec(const char *why) {
    if (!g_on || g_finished) return -1;
    fprintf(stderr, "[log] the program starts again (%s): its lines go on in this file\n", why ? why : "?");
    sync_writer(1000);
    g_finished = 1;  // (the new process writes the end)
    char env[1100];
    snprintf(env, sizeof env, "BROS35_LOG_FILE=%s", g_path);
#ifdef _WIN32
    _putenv(env);
    go_direct();
    return g_tee ? (intptr_t)g_tee : -1;
#else
    setenv("BROS35_LOG_FILE", g_path, 1);
    // (fd 2 is the pipe, whose reader goes with this process: the new one gets what stderr was before, or nothing)
    if (g_tee >= 0) dup2(g_tee, 2);
    else {
        int nul = open("/dev/null", O_WRONLY);
        if (nul >= 0) dup2(nul, 2), close(nul);
    }
    if (g_stdout_too) dup2(2, 1);
    return g_tee;
#endif
}

// ---------------------------------------------------------------- the session's file
static void make_dirs(const char *dir) {
    char p[1024];
    snprintf(p, sizeof p, "%s", dir);
    for (char *c = p + 1;; c++) {
        const char k = *c;
        if (k == '/' || k == '\\' || !k) {
            *c = 0;
#ifdef _WIN32
            _mkdir(p);
#else
            mkdir(p, 0777);
#endif
            if (!k) break;
            *c = k;
        }
    }
}
static void stamp_name(char *out, size_t n, time_t when, const char *dir, const char *suffix) {
    struct tm tm;
    memset(&tm, 0, sizeof tm);
#ifdef _WIN32
    const struct tm *p = localtime(&when);  // (the start's thread only)
    if (p) tm = *p;
#else
    localtime_r(&when, &tm);
#endif
    const char *sep = strchr(dir, '\\') ? "\\" : "/";  // (the folder's own way: Windows paths read as one)
    snprintf(out, n, "%s%s" LOG_NAME "%04d-%02d-%02d_%02d-%02d-%02d%s.log", dir, sep, tm.tm_year + 1900, tm.tm_mon + 1,
             tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, suffix);
}
// an earlier version's log (bros35.log, bros35.previous.log next to it) joins the others, named by when it was written
static void adopt_old(const char *old, const char *dir) {
    struct stat st;
    char to[1100];
    if (stat(old, &st)) return;
    stamp_name(to, sizeof to, st.st_mtime, dir, "");
    if (!stat(to, &st)) return;
    rename(old, to);
}
static int name_cmp(const void *a, const void *b) { return strcmp(*(char *const *)b, *(char *const *)a); }  // newest first
static void prune(const char *dir, int keep) {  // the newest `keep` stay
    char *names[512];
    int n = 0;
#ifdef _WIN32
    char pat[1100];
    snprintf(pat, sizeof pat, "%s/" LOG_NAME "*.log", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && n < 512) names[n++] = strdup(fd.cFileName);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(dir);
    struct dirent *e;
    if (!d) return;
    while ((e = readdir(d)) && n < 512) {
        const size_t l = strlen(e->d_name);
        if (!strncmp(e->d_name, LOG_NAME, sizeof LOG_NAME - 1) && l > 4 && !strcmp(e->d_name + l - 4, ".log"))
            names[n++] = strdup(e->d_name);
    }
    closedir(d);
#endif
    qsort(names, (size_t)n, sizeof *names, name_cmp);
    for (int i = 0; i < n; i++) {
        if (i >= keep && names[i]) {
            char p[1100];
            snprintf(p, sizeof p, "%s/%s", dir, names[i]);
            remove(p);
        }
        free(names[i]);
    }
}

#ifdef _WIN32
static void quiet_iph(const wchar_t *e, const wchar_t *f, const wchar_t *file, unsigned line, uintptr_t r) {
    (void)e, (void)f, (void)file, (void)line, (void)r;
}
static int win_useful(HANDLE h) {  // a file, a pipe or a console: worth the same lines; not NUL, not none
    if (!h || h == INVALID_HANDLE_VALUE || h == (HANDLE)(intptr_t)-2) return 0;
    const DWORD t = GetFileType(h);
    DWORD mode;
    return t == FILE_TYPE_DISK || t == FILE_TYPE_PIPE || (t == FILE_TYPE_CHAR && GetConsoleMode(h, &mode));
}
static HANDLE stream_handle(FILE *f) {
    const int fd = _fileno(f);
    return fd >= 0 ? (HANDLE)_get_osfhandle(fd) : INVALID_HANDLE_VALUE;
}
#else
static int fd_useful(int fd) {
    struct stat st, nul;
    if (fstat(fd, &st)) return 0;
    return !(S_ISCHR(st.st_mode) && !stat("/dev/null", &nul) && st.st_rdev == nul.st_rdev);
}
#endif

static bool g_continued;  // (this process goes on in the file of the one that started it again)

int log_start(const char *dir) {
    if (g_on) return 0;
    g_t0 = mono_s();
    home_init();
    const char *cont = getenv("BROS35_LOG_FILE");
    if (cont && *cont) {  // (an update's restart: the same session's file)
        snprintf(g_path, sizeof g_path, "%s", cont);
#ifdef _WIN32
        _putenv("BROS35_LOG_FILE=");
        g_file = CreateFileA(g_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        g_continued = g_file != INVALID_HANDLE_VALUE;
#else
        unsetenv("BROS35_LOG_FILE");
        g_file = open(g_path, O_WRONLY | O_APPEND | O_CLOEXEC);
        g_continued = g_file >= 0;
#endif
        struct stat st;
        if (g_continued && !stat(g_path, &st)) g_written = (unsigned long long)st.st_size;
    }
    if (!g_continued) {
        make_dirs(dir);
        {   // the folder above: an earlier version's logs
            char parent[1024];
            snprintf(parent, sizeof parent, "%s", dir);
            char *slash = strrchr(parent, '/'), *back = strrchr(parent, '\\');
            if (back > slash) slash = back;
            if (slash) *slash = 0;
            else snprintf(parent, sizeof parent, ".");
            char old[1100];
            snprintf(old, sizeof old, "%s/bros35.previous.log", parent);
            adopt_old(old, dir);
            snprintf(old, sizeof old, "%s/bros35.log", parent);
            adopt_old(old, dir);
        }
        prune(dir, LOG_KEEP - 1);
        const time_t now = time(NULL);
        for (int i = 1; i < 10; i++) {  // (two starts in the same second: _2, _3...)
            char suffix[8] = "";
            if (i > 1) snprintf(suffix, sizeof suffix, "_%d", i);
            stamp_name(g_path, sizeof g_path, now, dir, suffix);
#ifdef _WIN32
            g_file = CreateFileA(g_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                 CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
            if (g_file != INVALID_HANDLE_VALUE || GetLastError() != ERROR_FILE_EXISTS) break;
#else
            g_file = open(g_path, O_WRONLY | O_CREAT | O_EXCL | O_APPEND | O_CLOEXEC, 0644);
            if (g_file >= 0 || errno != EEXIST) break;
#endif
        }
    }
#ifdef _WIN32
    if (g_file == INVALID_HANDLE_VALUE) { g_path[0] = 0; return -1; }
    _invalid_parameter_handler iph = _set_invalid_parameter_handler(quiet_iph);
    HANDLE r = NULL, w = NULL;
    if (!CreatePipe(&r, &w, NULL, 1 << 20)) {
        _set_invalid_parameter_handler(iph);
        CloseHandle(g_file), g_file = INVALID_HANDLE_VALUE, g_path[0] = 0;
        return -1;
    }
    fflush(stdout);
    fflush(stderr);
    HANDLE cur = stream_handle(stderr);
    if (win_useful(cur)) DuplicateHandle(GetCurrentProcess(), cur, GetCurrentProcess(), &g_tee, 0, FALSE, DUPLICATE_SAME_ACCESS);
    if (cur == INVALID_HANDLE_VALUE || cur == (HANDLE)(intptr_t)-2) freopen("NUL", "w", stderr);  // (a window program: none)
    HANDLE out = stream_handle(stdout);
    g_stdout_too = !win_useful(out);
    if (g_stdout_too && (out == INVALID_HANDLE_VALUE || out == (HANDLE)(intptr_t)-2)) freopen("NUL", "w", stdout);
    const int wfd = _open_osfhandle((intptr_t)w, _O_WRONLY | _O_BINARY);
    g_errfd = _fileno(stderr), g_outfd = _fileno(stdout);
    if (wfd < 0 || g_errfd < 0 || _dup2(wfd, g_errfd)) {
        if (wfd >= 0) _close(wfd);
        else CloseHandle(w);
        CloseHandle(r);
        if (g_tee) CloseHandle(g_tee);
        g_tee = NULL;
        _set_invalid_parameter_handler(iph);
        CloseHandle(g_file), g_file = INVALID_HANDLE_VALUE, g_path[0] = 0;
        return -1;
    }
    if (g_stdout_too && (g_outfd < 0 || _dup2(wfd, g_outfd))) g_stdout_too = 0;
    _close(wfd);
    _setmode(g_errfd, _O_BINARY);
    SetStdHandle(STD_ERROR_HANDLE, (HANDLE)_get_osfhandle(g_errfd));
    if (g_stdout_too) {
        _setmode(g_outfd, _O_BINARY);
        SetStdHandle(STD_OUTPUT_HANDLE, (HANDLE)_get_osfhandle(g_outfd));
    }
    _set_invalid_parameter_handler(iph);
    g_read = r;
#else
    if (g_file < 0) { g_path[0] = 0; return -1; }
    int fds[2];
    if (pipe(fds)) { close(g_file); g_file = -1; g_path[0] = 0; return -1; }
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);
#ifdef F_SETPIPE_SZ
    fcntl(fds[1], F_SETPIPE_SZ, 1 << 20);  // (Linux: room for bursts while the writer waits for the disk)
#endif
    fflush(stdout);
    fflush(stderr);
    if (fd_useful(2)) {
        g_tee = dup(2);
        if (g_tee >= 0) fcntl(g_tee, F_SETFD, FD_CLOEXEC);
    }
    g_stdout_too = !fd_useful(1);
    dup2(fds[1], 2);
    if (g_stdout_too) dup2(fds[1], 1);
    close(fds[1]);
    g_read = fds[0];
#endif
    pthread_t th;
    if (pthread_create(&th, NULL, writer, NULL)) {  // (straight to the file, without the times)
        go_direct();
        g_on = 1;
        return 0;
    }
    pthread_detach(th);
    g_on = 1;
    atexit(log_at_exit);
    if (g_continued) fprintf(stderr, "[log] (the restarted program goes on here)\n");
    return 0;
}

// ---------------------------------------------------------------- the start's lines
static void os_text(char *out, size_t n) {
#ifdef _WIN32
    OSVERSIONINFOW v;
    memset(&v, 0, sizeof v);
    v.dwOSVersionInfoSize = sizeof v;
    HMODULE nt = GetModuleHandleA("ntdll.dll");
    typedef LONG(WINAPI * GetVersionFn)(OSVERSIONINFOW *);
    GetVersionFn get = nt ? (GetVersionFn)(void *)GetProcAddress(nt, "RtlGetVersion") : NULL;
    if (get) get(&v);
    char shown[32] = "";  // "25H2"
    DWORD size = sizeof shown;
    if (RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", "DisplayVersion",
                     RRF_RT_REG_SZ, NULL, shown, &size) != ERROR_SUCCESS)
        shown[0] = 0;
    const char *name = v.dwMajorVersion == 10 && v.dwBuildNumber >= 22000 ? "Windows 11"
                     : v.dwMajorVersion == 10                           ? "Windows 10"
                                                                        : "Windows";
    typedef const char *(*WineFn)(void);
    WineFn wine = nt ? (WineFn)(void *)GetProcAddress(nt, "wine_get_version") : NULL;
    snprintf(out, n, "%s%s%s (version %lu.%lu, build %lu)%s%s", name, shown[0] ? " " : "", shown,
             (unsigned long)v.dwMajorVersion, (unsigned long)v.dwMinorVersion, (unsigned long)v.dwBuildNumber,
             wine ? ", under Wine " : "", wine ? wine() : "");
#elif defined(__ANDROID__)
    char rel[PROP_VALUE_MAX] = "", sdk[PROP_VALUE_MAX] = "", maker[PROP_VALUE_MAX] = "", model[PROP_VALUE_MAX] = "",
         soc[PROP_VALUE_MAX] = "";
    __system_property_get("ro.build.version.release", rel);
    __system_property_get("ro.build.version.sdk", sdk);
    __system_property_get("ro.product.manufacturer", maker);
    __system_property_get("ro.product.model", model);
    if (__system_property_get("ro.soc.model", soc) <= 0) __system_property_get("ro.board.platform", soc);
    snprintf(out, n, "Android %s (API %s) on a %s %s, chip %s", rel, sdk, maker, model, soc[0] ? soc : "?");
#elif defined(__APPLE__)
    char ver[64] = "", model[64] = "";
    size_t a = sizeof ver, b = sizeof model;
    if (sysctlbyname("kern.osproductversion", ver, &a, NULL, 0)) snprintf(ver, sizeof ver, "?");
    if (sysctlbyname("hw.model", model, &b, NULL, 0)) snprintf(model, sizeof model, "?");
    snprintf(out, n, "macOS %s on a %s", ver, model);
#else
    char pretty[256] = "Linux", line[256], board[64] = "", vendor[64] = "";
    FILE *f = fopen("/etc/os-release", "r");
    while (f && fgets(line, sizeof line, f)) {
        if (strncmp(line, "PRETTY_NAME=", 12)) continue;
        char *v = line + 12;
        if (*v == '"') v++;
        v[strcspn(v, "\"\r\n")] = 0;
        snprintf(pretty, sizeof pretty, "%s", v);
        break;
    }
    if (f) fclose(f);
    struct utsname u;
    const int un = uname(&u);
    if ((f = fopen("/sys/devices/virtual/dmi/id/product_name", "r"))) {
        if (fgets(board, sizeof board, f)) board[strcspn(board, "\r\n")] = 0;
        fclose(f);
    }
    if ((f = fopen("/sys/devices/virtual/dmi/id/sys_vendor", "r"))) {
        if (fgets(vendor, sizeof vendor, f)) vendor[strcspn(vendor, "\r\n")] = 0;
        fclose(f);
    }
    const int deck = !strcmp(vendor, "Valve") && (!strcmp(board, "Jupiter") || !strcmp(board, "Galileo"));
    const char *sd = getenv("SteamDeck");
    snprintf(out, n, "%s, kernel %s%s%s", pretty, un ? "?" : u.release,
             deck ? (!strcmp(board, "Galileo") ? ", a Steam Deck OLED" : ", a Steam Deck LCD") : "",
             !deck && sd && !strcmp(sd, "1") ? ", Steam says a Steam Deck" : "");
#endif
}

// the CPU's name, its logical processors and whether it has AVX2 (the game code's x86-64-v3 build needs it)
static void cpu_text(char *out, size_t n) {
    char name[160] = "?";
    int cores = 0;
#ifdef _WIN32
    DWORD size = sizeof name;
    if (RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "ProcessorNameString",
                     RRF_RT_REG_SZ, NULL, name, &size) != ERROR_SUCCESS)
        snprintf(name, sizeof name, "?");
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    cores = (int)si.dwNumberOfProcessors;
#elif defined(__APPLE__)
    size_t a = sizeof name;
    if (sysctlbyname("machdep.cpu.brand_string", name, &a, NULL, 0)) snprintf(name, sizeof name, "?");
    cores = (int)sysconf(_SC_NPROCESSORS_ONLN);
#else
    FILE *f = fopen("/proc/cpuinfo", "r");
    char line[512];
    while (f && fgets(line, sizeof line, f)) {
        if (strncmp(line, "model name", 10) && strncmp(line, "Hardware", 8)) continue;
        const char *c = strchr(line, ':');
        if (!c) continue;
        c++;
        while (*c == ' ' || *c == '\t') c++;
        snprintf(name, sizeof name, "%.*s", (int)strcspn(c, "\r\n"), c);
        break;
    }
    if (f) fclose(f);
    cores = (int)sysconf(_SC_NPROCESSORS_ONLN);
#endif
    for (char *e = name + strlen(name); e > name && e[-1] == ' ';) *--e = 0;  // (Intel's names end in spaces)
    const char *feat = "";
#if defined(__x86_64__) || defined(_M_X64)
    __builtin_cpu_init();
    feat = __builtin_cpu_supports("avx2") ? ", AVX2" : ", no AVX2 (the game code is built for x86-64-v2)";
#endif
    snprintf(out, n, "%s, %d logical processors%s", name, cores, feat);
}

// memory: the computer's total and free, and this program's own use (MB; -1 not known)
static void memory_mb(long long *total, long long *free_mb, long long *used) {
    *total = *free_mb = *used = -1;
#ifdef _WIN32
    MEMORYSTATUSEX ms = {.dwLength = sizeof ms};
    if (GlobalMemoryStatusEx(&ms)) *total = (long long)(ms.ullTotalPhys >> 20), *free_mb = (long long)(ms.ullAvailPhys >> 20);
    PROCESS_MEMORY_COUNTERS pc = {.cb = sizeof pc};
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &pc, sizeof pc)) *used = (long long)(pc.WorkingSetSize >> 20);
#elif defined(__APPLE__)
    uint64_t mem = 0;
    size_t a = sizeof mem;
    if (!sysctlbyname("hw.memsize", &mem, &a, NULL, 0)) *total = (long long)(mem >> 20);
    struct mach_task_basic_info ti;
    mach_msg_type_number_t cnt = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&ti, &cnt) == KERN_SUCCESS)
        *used = (long long)(ti.resident_size >> 20);
#else
    FILE *f = fopen("/proc/meminfo", "r");
    char line[256];
    long long kb;
    while (f && fgets(line, sizeof line, f)) {
        if (sscanf(line, "MemTotal: %lld kB", &kb) == 1) *total = kb >> 10;
        else if (sscanf(line, "MemAvailable: %lld kB", &kb) == 1) *free_mb = kb >> 10;
    }
    if (f) fclose(f);
    if ((f = fopen("/proc/self/statm", "r"))) {
        long long pages, rss;
        if (fscanf(f, "%lld %lld", &pages, &rss) == 2) *used = rss * (long long)(sysconf(_SC_PAGESIZE) >> 10) >> 10;
        fclose(f);
    }
#endif
}

static int file_exists(const char *p) {
    struct stat st;
    return !stat(p, &st);
}

// What kind of drive a path is on: a cloud, network or USB drive can fail a read the game needs. A network share's or
// a volume's name is left out (it can hold a person's name).
static void drive_text(const char *path, char *out, size_t n) {
#ifdef _WIN32
    char full[MAX_PATH], root[MAX_PATH];
    if (!GetFullPathNameA(path, sizeof full, full, NULL) || !GetVolumePathNameA(full, root, sizeof root)) {
        snprintf(out, n, "a drive Windows did not name");
        return;
    }
    const UINT type = GetDriveTypeA(root);
    const char *kind = type == DRIVE_FIXED ? "a fixed drive" : type == DRIVE_REMOTE ? "a network drive"
                     : type == DRIVE_REMOVABLE ? "a removable drive" : type == DRIVE_CDROM ? "an optical drive"
                     : type == DRIVE_RAMDISK ? "a RAM disk" : "a drive of unknown type";
    char fs[64] = "";
    if (!GetVolumeInformationA(root, NULL, 0, NULL, NULL, NULL, fs, sizeof fs)) fs[0] = 0;
    char letter[8] = "";
    const char *bus = "";
    if (isalpha((unsigned char)root[0]) && root[1] == ':' && (!root[2] || (root[2] == '\\' && !root[3]))) {
        snprintf(letter, sizeof letter, " %c:", toupper((unsigned char)root[0]));
        char dev[8];
        snprintf(dev, sizeof dev, "\\\\.\\%c:", root[0]);
        HANDLE h = CreateFileA(dev, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            STORAGE_PROPERTY_QUERY q;
            memset(&q, 0, sizeof q);
            q.PropertyId = StorageDeviceProperty, q.QueryType = PropertyStandardQuery;
            STORAGE_DEVICE_DESCRIPTOR d;
            memset(&d, 0, sizeof d);
            DWORD got = 0;
            static const char *const buses[] = {"", "SCSI", "ATAPI", "ATA", "FireWire", "SSA", "Fibre Channel", "USB",
                                                "RAID", "iSCSI", "SAS", "SATA", "SD card", "MMC", "virtual",
                                                "a virtual disk file", "Storage Spaces", "NVMe", "SCM", "UFS"};
            if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q, &d, sizeof d, &got, NULL) &&
                got >= sizeof d && (unsigned)d.BusType < sizeof buses / sizeof *buses)
                bus = buses[d.BusType];
            CloseHandle(h);
        }
    }
    snprintf(out, n, "%s%s (%s%s%s)", kind, letter, fs[0] ? fs : "file system not named", bus[0] ? ", " : "", bus);
#elif defined(__APPLE__)
    struct statfs s;
    if (statfs(path, &s)) { snprintf(out, n, "a drive the system did not name (%s)", strerror(errno)); return; }
    snprintf(out, n, "a %s drive (%s)", (s.f_flags & MNT_LOCAL) ? "local" : "network", s.f_fstypename);
#else
    struct statfs s;
    if (statfs(path, &s)) { snprintf(out, n, "a drive the system did not name (%s)", strerror(errno)); return; }
    static const struct { unsigned long magic; const char *name; } kinds[] = {
        {0xEF53, "ext4"}, {0x9123683E, "Btrfs"}, {0x58465342, "XFS"}, {0xF2F52010, "F2FS"}, {0x01021994, "tmpfs"},
        {0x6969, "NFS, a network drive"}, {0xFF534D42, "CIFS, a network drive"}, {0xFE534D42, "SMB, a network drive"},
        {0x65735546, "FUSE (cloud drives, ntfs-3g, Android's shared storage)"}, {0x01021997, "9p (WSL's view of a Windows drive)"},
        {0x4D44, "FAT"}, {0x2011BAB0, "exFAT"}, {0x7366746E, "NTFS (ntfs3)"}, {0x5346544E, "NTFS"}, {0x794C7630, "overlayfs"},
        {0x73717368, "squashfs"}, {0x9660, "ISO 9660"}, {0xCA451A4E, "bcachefs"}, {0x2FC12FC1, "ZFS"},
    };
    for (size_t i = 0; i < sizeof kinds / sizeof *kinds; i++)
        if ((unsigned long)s.f_type == kinds[i].magic) { snprintf(out, n, "a drive with %s", kinds[i].name); return; }
    snprintf(out, n, "a drive with file system %#lx", (unsigned long)s.f_type);
#endif
}

static bool exe_dir(char *out, size_t n) {
#ifdef _WIN32
    DWORD k = GetModuleFileNameA(NULL, out, (DWORD)n);
    if (!k || k >= n) return false;
#elif defined(__APPLE__)
    uint32_t size = (uint32_t)n;
    extern int _NSGetExecutablePath(char *, uint32_t *);
    if (_NSGetExecutablePath(out, &size)) return false;
#else
    ssize_t k = readlink("/proc/self/exe", out, n - 1);
    if (k <= 0) return false;
    out[k] = 0;
#endif
    char *s = strrchr(out, '/'), *b = strrchr(out, '\\');
    if (b > s) s = b;
    if (s) *s = 0;
    return true;
}

void log_start_lines(const char *how) {
    extern const char *rt_version(void);  // (runtime/ui/launcher.mm)
    char dir[1024] = "", probe[1100], package[300] = "";
    bool have_dir = exe_dir(dir, sizeof dir);
    snprintf(probe, sizeof probe, "%s/../Makefile", dir);
    bool source = have_dir && file_exists(probe);
#if defined(__ANDROID__)
    snprintf(package, sizeof package, "the APK");
#elif defined(__APPLE__)
    snprintf(package, sizeof package, "%s", source ? "built from source" : strstr(dir, ".app/") ? "the macOS app" : "a macOS build");
#elif defined(_WIN32)
    snprintf(package, sizeof package, "%s", source ? "built from source" : "the Windows release (zip)");
#else
    const char *appimage = getenv("APPIMAGE");
    if (appimage) {
        const char *b = strrchr(appimage, '/');
        snprintf(package, sizeof package, "the AppImage %s", b ? b + 1 : appimage);
    } else snprintf(package, sizeof package, "%s", source ? "built from source" : "a Linux build");
#endif
    fprintf(stderr, "[start] bros35 %s, build %s (%s), %s\n", rt_version(), BROS35_COMMIT, BROS35_BUILD_DATE, package);
    static const char *const steam_vars[] = {"SteamGameId", "SteamOverlayGameId", "SteamClientLaunch", "SteamAppId", "SteamEnv"};
    bool steam = false;
    for (size_t i = 0; i < sizeof steam_vars / sizeof *steam_vars; i++) steam |= getenv(steam_vars[i]) != NULL;
    const char *rl = getenv("RECOMPLAUNCHER"), *rlv = getenv("RECOMPLAUNCHER_VERSION");
    fprintf(stderr, "[start] started %s%s%s%s%s\n", how ? how : "?", steam ? ", through Steam" : ", not through Steam",
            rl ? ", through RecompLauncher" : "", rl && rlv ? " " : "", rl && rlv ? rlv : "");
    char drive[200];
    drive_text(have_dir ? dir : ".", drive, sizeof drive);
    fprintf(stderr, "[start] the program's folder %s, on %s\n", have_dir ? dir : "?", drive);
    if (g_on)
        fprintf(stderr, "[start] this session's log: %s (the newest %d are kept; one without an \"[exit]\" line at its "
                "end ended in a crash, or its process was ended)\n", g_path, LOG_KEEP);
    else fprintf(stderr, "[start] no log file of its own (logs/ could not be written): these lines go only where stderr goes\n");
    char os[400], cpu[300];
    os_text(os, sizeof os);
    cpu_text(cpu, sizeof cpu);
    long long total, free_mb, used;
    memory_mb(&total, &free_mb, &used);
    fprintf(stderr, "[pc] %s\n", os);
    fprintf(stderr, "[pc] CPU %s; memory %lld MB, %lld MB free\n", cpu, total, free_mb);
}

// ---------------------------------------------------------------- [perf]
// Every 30 s of presented frames: the frame rate, the average and worst time between frames, how many took over
// 25 ms and over 100 ms, and memory. (The presenter's thread: runtime/nvn/vulkan/device.c, each frame.)
void log_frame_presented(void) {
    static double last, since, worst, sum;
    static unsigned frames, over25, over100;
    const double now = mono_s();
    if (!last) { last = since = now; return; }
    const double d = now - last;
    last = now;
    if (d > 2.0) {  // (a pause: the game stopped presenting - a loading screen, the menu - not a frame)
        since = now, worst = sum = 0, frames = over25 = over100 = 0;
        return;
    }
    frames++, sum += d;
    if (d > worst) worst = d;
    over25 += d > 0.025, over100 += d > 0.100;
    if (now - since < 30.0) return;
    long long total, free_mb, used;
    memory_mb(&total, &free_mb, &used);
    extern bool game_in_play(void);  // (runtime/hle/game.c)
    fprintf(stderr, "[perf] %.1f fps over %.0f s: frames %.1f ms on average, worst %.0f ms, %u over 25 ms, %u over "
            "100 ms; memory: bros35 %lld MB, %lld MB of %lld MB free; %s\n", frames / (now - since), now - since,
            frames ? sum / frames * 1000.0 : 0.0, worst * 1000.0, over25, over100, used, free_mb, total,
            game_in_play() ? "in a course" : "not in a course");
    since = now, worst = sum = 0, frames = over25 = over100 = 0;
}
