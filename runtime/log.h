// The session log (runtime/log.c): one file for each play session in logs/, every line with the clock time and the
// seconds since the start, the player's home folder hidden, the newest 10 kept.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Starts this session's log in dir (made if missing): stderr (and stdout, when nothing else takes it) goes through a
// pipe to a writer thread. Whatever stderr was before (a console, a test's redirection, RecompLauncher) still gets
// every line, unchanged. A process started again by this one (log_before_exec) goes on in the same file. 0: started.
int log_start(const char *dir);
const char *log_path(void);  // this session's file ("": none)
bool log_active(void);
bool log_stderr_elsewhere(void);  // (stderr also goes to what it was given: a console, a script's file, a launcher's)
// The start's lines: the build, the package, how the program was started, its folder, the PC (how: the start screen
// or a direct start)
void log_start_lines(const char *how);
// A crash: everything written so far is in the file, and from here on stderr goes straight to it
void log_crash_sync(void);
// The session's end: an "[exit]" line with its length (a log without one ended in a crash or a killed process)
void log_finish(const char *how);
// The program starts itself again (an update, plat_exec): this session's file goes on in the new process. Returns
// what stderr was before the log took it (Windows: a HANDLE, -1 none; elsewhere a file descriptor, -1 none), for the
// new process.
intptr_t log_before_exec(const char *why);
// The presenter, each frame: a [perf] line every 30 s (frame rate, average and worst frame times, memory)
void log_frame_presented(void);

#ifdef __cplusplus
}
#endif
