#pragma once
#include "Settings.h"

#include "D3D9EXWrapper/d3d9.h"

#include <string>

#define DEBUG_LOG_LEVEL 5 //0 = highest, 7 = lowest priority

// Every LOG line is formatted, whether or not GenerateDebugLogs is on: with file logging on it
// goes into DEBUG.txt, with it off into the in-memory capture (the "Report a bug" button sends
// that, and a crash bundle's logs.txt is made from it). So a LOG argument runs for every player -
// never put a call with side effects in one, and keep expensive diagnostics behind
// IsLoggingEnabled() (which still means "DEBUG.txt is being written").
#define LOG(_level, ...)                                                                                                  \
        {                                                                                                                 \
                if (DEBUG_LOG_LEVEL >= _level)                                                                            \
                {                                                                                                         \
                        logger_with_level(_level, __VA_ARGS__);                                                           \
                }                                                                                                         \
        }

//Use this to log in naked asm functions
#define LOG_ASM(_level, ...)                                                                                              \
        {                                                                                                                 \
                __asm { pushad }                                                                                          \
                if (DEBUG_LOG_LEVEL >= _level)                                                                            \
                {                                                                                                         \
                        logger_with_level(_level, __VA_ARGS__);                                                           \
                }                                                                                                         \
                __asm { popad }                                                                                           \
        }

#define RELOG(_level, ...)                                                                                                 \
        {                                                                                                                  \
                if (IsReTraceLoggingEnabled() && GetReTraceLogLevel() >= _level)                                          \
                {                                                                                                          \
                        relog_with_level(_level, __VA_ARGS__);                                                            \
                }                                                                                                          \
        }

void logger_with_level(int level, const char* message, ...);
void ForceLog(const char* message, ...);

// Writes an already-formatted line for a process that is in the middle of dying.
//
// ForceLog is not safe on that path: it builds a std::string and then pushes a copy into
// the in-memory ring under the log mutex, so it allocates twice. A heap-corruption crash
// dies inside that, which cost a real crash report - the line reached disk and the crash
// handler never got another instruction. This one allocates nothing, takes no lock it is
// willing to wait for, and never touches the ring.
void ForceLogRaw(const char* line);
void openLogger();
void closeLogger();
void SetLoggingEnabled(bool enabled);

// Removes DEBUG.txt after the fact. The log is opened before settings are read so
// the early-startup window is captured; this is how an install with
// GenerateDebugLogs=0 still ends up with no log file.
void DeleteDebugLogFile();

// Appends one line to an append-only diagnostic log in BBCF_IM, giving it the same
// per-session lifecycle DEBUG.txt has: the first write of a session moves the previous
// session's file into BBCF_IM\DebugHistory as <name>_<timestamp><ext> and starts a fresh
// one, and that folder is pruned to DebugLogSessionHistory entries per prefix. The line is
// prefixed with a local timestamp; 'message' should end in its own newline.
//
// Every writer of a given file has to come through here. These logs have more than one
// writer (the frame-stall watchdog thread and the render thread both write
// FrameStallIncidents.log), and the rotation is only guaranteed to happen before the first
// line lands if nobody appends behind its back.
void AppendToSessionLog(const wchar_t* fileName, const char* message);

// One-shot record of how the process was started: game dir, working directory,
// resolved log path, command line, exe path.
void LogStartupEnvironment();
bool IsLoggingEnabled();
void relog_with_level(int level, const char* message, ...);
void ConfigureReTraceLogging(bool enabled, int level, int maxFileMb, int maxBackups);
bool IsReTraceLoggingEnabled();
int GetReTraceLogLevel();
//free it after usage!!
char* getFullDate();
void logSettingsIni();
bool hookSucceeded(PBYTE addr, const char* funcName);
void logD3DPParams(D3DPRESENT_PARAMETERS* pPresentationParameters, bool isOriginalSettings = true);

// The in-memory log capture: a fixed 4 MB ring of the newest lines plus the session's first 1 MB
// (boot: hooks, GPU, settings), which is kept. The ring is filled only while DEBUG.txt is not
// being written (from LogCaptureSettled on; before it, always): with the file on, it would only
// repeat the file, and GetRecentLogs reads the file instead.
// Returns the boot section (at most maxBootBytes) and the newest maxTailBytes, in order, with
// a marker line where something in between was dropped; whole lines only. crashPath: never
// wait for the capture's lock (the crash may be inside the logger).
std::string GetLogCapture(size_t maxTailBytes, size_t maxBootBytes, bool crashPath = false);
// Bytes logged this session (everything, not just what the capture still holds).
unsigned long long GetLogCaptureTotalBytes();

// Settings have decided whether DEBUG.txt is written: from here on the ring is skipped while it is.
void LogCaptureSettled();

// The recent log for a crash bundle's logs.txt: boot section (512 KB) + the newest 2 MB, read from
// DEBUG.txt when file logging is on, from the in-memory capture when it is off.
std::string GetRecentLogs();
