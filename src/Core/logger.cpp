#include "logger.h"

#include <array>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <thread>
#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <cstdint>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <vector>
#include <fcntl.h>
#include <io.h>

#include <ShlObj.h>

#include "utils.h" // GamePathW: log paths are absolute, never CWD-relative

static void RotateSessionLogFile(const wchar_t* logPath, const wchar_t* stem, const wchar_t* extension);

namespace
{
        FILE* g_oFile = nullptr;
        bool g_isLoggingEnabled = false;
        FILE* g_reFile = nullptr;
        bool g_isReTraceEnabled = false;
        int g_reTraceLevel = 2;
        int g_reTraceMaxFileMb = 16;
        int g_reTraceMaxBackups = 3;

        // The in-memory capture (GetLogCapture). Fixed buffers in the DLL's own image, not the
        // heap: no allocation per line (the old ring kept 2048 std::strings), nothing that can
        // fragment a 2 GB address space, and readable from the crash handler. The ring holds the
        // newest 4 MB of the session's log stream (about 15 minutes of a busy ranked session);
        // the boot buffer keeps the first 1 MB, which is where the hooks, the GPU, the D3D
        // parameters and settings are, and freezes once full.
        constexpr size_t kCaptureRingBytes = 4u << 20;
        constexpr size_t kCaptureBootBytes = 1u << 20;
        char g_captureRing[kCaptureRingBytes];
        char g_captureBoot[kCaptureBootBytes];
        uint64_t g_captureTotal = 0;      // bytes ever appended to the ring (stream offset of the next byte)
        size_t g_captureBootLen = 0;
        bool g_captureBootFrozen = false;
        // While DEBUG.txt is being written the ring is not filled: the file already has every line,
        // and a crash bundle or a report reads the file instead (GetRecentLogs, BugReport). That only
        // starts once settings have decided about the file (LogCaptureSettled): the lines before it
        // go to the ring as well, so a logs-off install still has its early startup in memory. The
        // boot buffer is filled either way (it is what a continued DEBUG.txt starts with).
        bool g_captureSettled = false;
        bool g_ringPaused = false;        // lines are currently going to DEBUG.txt only
        bool g_ringGap = false;           // the ring skipped lines at some point this session
        uint64_t g_ringValidFrom = 0;     // ring stream offset where the lines it may return start
        uint64_t g_loggedTotal = 0;       // bytes logged this session, wherever they went
        // Its own lock: g_logMutex is held by the log writer while the disk writes, and the
        // capture is appended on every thread that logs (the game thread included).
        std::mutex g_captureMutex;
        std::mutex g_logMutex;

        std::string FormatLogMessage(const char* message, va_list args)
        {
                va_list argsCopy;
                va_copy(argsCopy, args);
                const int required = std::vsnprintf(nullptr, 0, message, argsCopy);
                va_end(argsCopy);

                if (required <= 0)
                {
                        return std::string();
                }

                const size_t bufferSize = static_cast<size_t>(required) + 1; // include null terminator
                std::string buffer(bufferSize, '\0');

                const int written = std::vsnprintf(&buffer[0], buffer.size(), message, args);
                if (written < 0)
                {
                        return std::string();
                }

                buffer.resize(static_cast<size_t>(written));
                if (buffer.empty() || buffer.back() != '\n')
                {
                        buffer.push_back('\n');
                }

                return buffer;
        }

        uint64_t GetTimestampMs()
        {
                using namespace std::chrono;
                return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
        }

        std::string FormatTimestamp(uint64_t timestampMs)
        {
                using namespace std::chrono;
                const auto sec = duration_cast<seconds>(milliseconds(timestampMs));
                const auto msRemainder = timestampMs % 1000;

                const std::time_t timeT = sec.count();
                std::tm localTime{};
                localtime_s(&localTime, &timeT);

                char buffer[64];
                std::snprintf(buffer, sizeof(buffer), "%04d-%02d-%02d %02d:%02d:%02d.%03llu",
                              localTime.tm_year + 1900, localTime.tm_mon + 1, localTime.tm_mday,
                              localTime.tm_hour, localTime.tm_min, localTime.tm_sec,
                              static_cast<unsigned long long>(msRemainder));

                return buffer;
        }

        std::string FormatLogPrefix(int level, uint64_t timestampMs, DWORD threadId)
        {
                // snprintf, not an ostringstream: every LOG line pays for this now, logs on or off.
                char buffer[128];
                const int n = std::snprintf(buffer, sizeof(buffer), "[%s][T%lu][L%d] ",
                        FormatTimestamp(timestampMs).c_str(), (unsigned long)threadId, level);
                return n > 0 ? std::string(buffer, (size_t)(std::min)(n, (int)sizeof(buffer) - 1)) : std::string();
        }

        std::string BuildLogLine(int level, const char* message, va_list args, uint64_t timestampMs, DWORD threadId)
        {
                const std::string body = FormatLogMessage(message, args);
                if (body.empty())
                {
                        return std::string();
                }

                const std::string prefix = FormatLogPrefix(level, timestampMs, threadId);
                return prefix + body;
        }

        void AppendToCapture(const std::string& line)
        {
                const size_t n = line.size();
                if (n == 0)
                        return;
                const std::lock_guard<std::mutex> lock(g_captureMutex);
                g_loggedTotal += n;
                const bool fileHasIt = g_captureSettled && g_isLoggingEnabled;
                if (!fileHasIt && g_ringPaused)
                {
                        // File logging was turned off mid-session: the ring starts again from here. The
                        // boot section stops too, so the two never hold the same lines.
                        g_ringPaused = false;
                        g_ringGap = true;
                        g_captureBootFrozen = true;
                        g_ringValidFrom = g_captureTotal;
                }
                if (!g_captureBootFrozen)
                {
                        if (g_captureBootLen + n <= kCaptureBootBytes)
                        {
                                memcpy(g_captureBoot + g_captureBootLen, line.data(), n);
                                g_captureBootLen += n;
                        }
                        else
                                g_captureBootFrozen = true;   // ends on a whole line
                }
                if (fileHasIt)
                {
                        g_ringPaused = true;
                        return;
                }
                const char* src = line.data();
                size_t len = n;
                if (len > kCaptureRingBytes)
                {
                        src += len - kCaptureRingBytes;
                        len = kCaptureRingBytes;
                }
                size_t at = (size_t)((g_captureTotal + (n - len)) % kCaptureRingBytes);
                const size_t first = (std::min)(len, kCaptureRingBytes - at);
                memcpy(g_captureRing + at, src, first);
                if (first < len)
                        memcpy(g_captureRing, src + first, len - first);
                g_captureTotal += n;
        }

        // Ring bytes for stream offsets [from, to); caller holds (or gave up on) the lock and
        // made sure the range is still in the ring.
        void AppendRingRange(std::string& out, uint64_t from, uint64_t to)
        {
                while (from < to)
                {
                        const size_t at = (size_t)(from % kCaptureRingBytes);
                        const size_t take = (size_t)(std::min<uint64_t>)(to - from, kCaptureRingBytes - at);
                        out.append(g_captureRing + at, take);
                        from += take;
                }
        }

        // Every log path is absolute, and has to be.
        //
        // These were all relative to the working directory, which is the game folder
        // only when the game happens to be launched that way. Settings has always
        // resolved absolutely through GamePathW - see the comment on changeSetting -
        // so a launch with a different CWD would load settings correctly and then
        // write DEBUG.txt somewhere else entirely, or nowhere at all. That asymmetry
        // is how a failing cold boot on 2026-09-06 left no log to diagnose it with:
        // the mod's own record of what went wrong is the first thing lost, and it is
        // lost exactly when something unusual is happening.
        //
        // Resolved once into function-local statics: GetGameDirectoryW caches too,
        // and these are called from the logging path, including during crash
        // handling, where allocating on every call is not wanted.
        const wchar_t* LogDirPathW()
        {
                static const std::wstring path = GamePathW(L"BBCF_IM");
                return path.c_str();
        }

        const wchar_t* DebugLogPathW()
        {
                // A Replay AI worker copy of the game (BBCF_IM_WORKER=<n>, dev) logs to its own
                // file: the main copy owns DEBUG.txt.
                static const std::wstring path = []() {
                        wchar_t worker[8] = {};
                        const DWORD len = GetEnvironmentVariableW(L"BBCF_IM_WORKER", worker, 8);
                        if (len > 0 && len < 8)
                                return GamePathW((std::wstring(L"BBCF_IM\\DEBUG_worker") + worker + L".txt").c_str());
                        return GamePathW(L"BBCF_IM\\DEBUG.txt");
                }();
                return path.c_str();
        }

        const wchar_t* HistoryDirPathW()
        {
                static const std::wstring path = GamePathW(L"BBCF_IM\\DebugHistory");
                return path.c_str();
        }

        void EnsureLogDirectory()
        {
                SHCreateDirectoryExW(nullptr, LogDirPathW(), nullptr);
        }

        // A new, empty DEBUG.txt as a CRT FILE* (the writers use fputs), or nullptr.
        FILE* OpenDebugLogFile()
        {
                HANDLE hFile = CreateFileW(
                        DebugLogPathW(),
                        GENERIC_WRITE,
                        FILE_SHARE_READ,                 // allow reading while writing
                        nullptr,
                        CREATE_ALWAYS,                   // overwrite each run like "w"
                        FILE_ATTRIBUTE_NORMAL,
                        nullptr);
                if (hFile == INVALID_HANDLE_VALUE)
                        return nullptr;
                int fd = _open_osfhandle(reinterpret_cast<intptr_t>(hFile), _O_WRONLY | _O_TEXT);
                if (fd == -1)
                {
                        CloseHandle(hFile);
                        return nullptr;
                }
                FILE* f = _fdopen(fd, "w");
                if (!f)
                        _close(fd); // this will also close the underlying handle
                return f;
        }

        // DEBUG.txt for the crash bundle and the like: the first headBytes and the newest tailBytes
        // (whole lines), with a marker where the middle was left out.
        bool ReadDebugLogHeadTail(size_t headBytes, size_t tailBytes, std::string& out)
        {
                HANDLE h = CreateFileW(DebugLogPathW(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (h == INVALID_HANDLE_VALUE)
                        return false;
                LARGE_INTEGER sz{};
                if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0)
                {
                        CloseHandle(h);
                        return false;
                }
                const uint64_t size = (uint64_t)sz.QuadPart;
                auto readAt = [h](uint64_t at, size_t len, std::string& dst) {
                        dst.assign(len, '\0');
                        LARGE_INTEGER pos{};
                        pos.QuadPart = (LONGLONG)at;
                        DWORD got = 0;
                        if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN) || !ReadFile(h, &dst[0], (DWORD)len, &got, nullptr))
                                got = 0;
                        dst.resize(got);
                };
                if (size <= headBytes + tailBytes)
                {
                        readAt(0, (size_t)size, out);
                        CloseHandle(h);
                        return !out.empty();
                }
                std::string head, tail;
                readAt(0, headBytes, head);
                readAt(size - tailBytes, tailBytes, tail);
                CloseHandle(h);
                const size_t headEnd = head.rfind('\n');
                head.resize(headEnd == std::string::npos ? 0 : headEnd + 1);
                const size_t tailStart = tail.find('\n');
                if (tailStart != std::string::npos)
                        tail.erase(0, tailStart + 1);
                char marker[160];
                std::snprintf(marker, sizeof(marker), "\n[... %llu bytes in the middle of DEBUG.txt left out here; the file has them ...]\n\n",
                        (unsigned long long)(size - head.size() - tail.size()));
                out.reserve(head.size() + tail.size() + sizeof(marker));
                out = head;
                out += marker;
                out += tail;
                return true;
        }

        std::wstring GetReTraceBasePath()
        {
                return GamePathW(L"BBCF_IM\\URT_RE_TRACE.log");
        }

        std::wstring GetReTraceBackupPath(int index)
        {
                if (index <= 0)
                {
                        return GetReTraceBasePath();
                }

                std::wstring path = GetReTraceBasePath();
                path.append(L".");
                path.append(std::to_wstring(index));
                return path;
        }

        uint64_t GetFileSizeBytes(const std::wstring& path)
        {
                WIN32_FILE_ATTRIBUTE_DATA data{};
                if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data))
                {
                        return 0;
                }

                ULARGE_INTEGER size{};
                size.HighPart = data.nFileSizeHigh;
                size.LowPart = data.nFileSizeLow;
                return size.QuadPart;
        }

        void RotateReTraceFilesIfNeeded()
        {
                const int maxBackups = (std::max)(1, g_reTraceMaxBackups);
                const int maxMb = (std::max)(1, g_reTraceMaxFileMb);
                const uint64_t maxBytes = static_cast<uint64_t>(maxMb) * 1024ull * 1024ull;
                const std::wstring basePath = GetReTraceBasePath();
                const uint64_t currentSize = GetFileSizeBytes(basePath);
                if (currentSize < maxBytes)
                {
                        return;
                }

                for (int i = maxBackups; i >= 1; --i)
                {
                        const std::wstring srcPath = GetReTraceBackupPath(i - 1);
                        const std::wstring dstPath = GetReTraceBackupPath(i);
                        DeleteFileW(dstPath.c_str());
                        MoveFileExW(srcPath.c_str(), dstPath.c_str(), MOVEFILE_REPLACE_EXISTING);
                }
        }

        bool IsReTraceCandidate(const std::string& line)
        {
                return line.find("[URT") != std::string::npos ||
                       line.find("[Snapshot]") != std::string::npos ||
                       line.find("[Crash]") != std::string::npos ||
                       line.find("SetDumpfileCommentString") != std::string::npos ||
                       line.find("[URT-RE]") != std::string::npos;
        }

        void WriteToReTraceIfEligible(int level, const std::string& line)
        {
                if (!g_isReTraceEnabled || !g_reFile || level > g_reTraceLevel || !IsReTraceCandidate(line))
                {
                        return;
                }

                std::string outLine = "[URT-RE] ";
                outLine += line;
                fputs(outLine.c_str(), g_reFile);
                fflush(g_reFile);
        }

        // The log is written by one writer thread, not by whoever logs: a line written and
        // flushed on the game thread waited for the disk, and on a hard drive busy reading a
        // bot's recordings that was seconds - online, the match stalled and the room dropped the
        // player (2026-11-22, write_text_ansi_nolock in the stall samples). Lines queue in memory
        // and the writer, woken by each one, writes what has queued; idle, it sleeps untimed (no
        // wake-ups when nothing is logged). The crash path and closeLogger write what is queued first.
        std::mutex g_queueMutex;
        std::condition_variable g_queueWake;
        std::vector<std::pair<int, std::string>> g_queue;
        size_t g_queueBytes = 0;
        bool g_writerStarted = false;
        constexpr size_t kQueueCap = 32u << 20;   // a writer stuck that long: drop rather than grow

        // DEBUG.txt is one file per session, and a session can be very long: a busy online evening
        // writes about 10 MB an hour, and the 10 kept sessions (DebugLogSessionHistory) multiply
        // whatever one of them reaches. Past this size the file is moved into DebugHistory like a
        // finished session and a new DEBUG.txt goes on, starting with the session's boot section,
        // so no file grows past it and every DEBUG.txt still says what the session started with.
        constexpr uint64_t kDebugFileCapBytes = 32ull << 20;
        uint64_t g_fileBytes = 0;       // bytes in the current DEBUG.txt (under g_logMutex)
        int g_filePart = 1;

        // Caller holds g_logMutex; writer thread only (never the crash path).
        void ContinueInNewFile()
        {
                fprintf(g_oFile, "[... DEBUG.txt reached %llu MB: this session goes on in a new DEBUG.txt, and this part was moved to BBCF_IM\\DebugHistory ...]\n",
                        (unsigned long long)(kDebugFileCapBytes >> 20));
                fflush(g_oFile);
                FILE* old = g_oFile;
                g_oFile = nullptr;   // ForceLogRaw (crash path, does not wait for the lock) falls back to OutputDebugString
                fclose(old);
                if (GetEnvironmentVariableW(L"BBCF_IM_WORKER", nullptr, 0) > 0)
                        DeleteFileW(DebugLogPathW());   // worker copies keep no history
                else
                        RotateSessionLogFile(DebugLogPathW(), L"DEBUG", L".txt");
                FILE* f = OpenDebugLogFile();
                if (!f)
                {
                        g_isLoggingEnabled = false;
                        return;
                }
                ++g_filePart;
                std::string boot;
                {
                        const std::lock_guard<std::mutex> lock(g_captureMutex);
                        boot.assign(g_captureBoot, g_captureBootLen);
                }
                char header[512];
                const int n = std::snprintf(header, sizeof(header),
                        "BBCF_FIX CONTINUED - part %d of this session (the earlier part is the newest DEBUG_*.txt in BBCF_IM\\DebugHistory)\n"
                        "---- the session's first %zu bytes, as they were logged ----\n", g_filePart, boot.size());
                fputs(header, f);
                fputs(boot.c_str(), f);
                fputs("---- the session goes on from here ----\n", f);
                fflush(f);
                // Text mode: every '\n' of the header, the boot section and the closing line
                // (40 bytes, one '\n') reaches the disk as "\r\n". Counting the bare lengths left
                // each later part over the cap by the boot section's line count (a log.flood test
                // 12-30: part 2 ended 6097 bytes past 32 MB, 5727 of them these CRs; part 1, 251).
                const size_t headerLen = n > 0 ? (std::min)((size_t)n, sizeof(header) - 1) : 0;
                g_fileBytes = headerLen + (uint64_t)std::count(header, header + headerLen, '\n')
                        + boot.size() + (uint64_t)std::count(boot.begin(), boot.end(), '\n') + 40 + 1;
                g_oFile = f;
        }

        // Caller holds g_logMutex.
        void WriteBatch(std::vector<std::pair<int, std::string>>& batch, bool mayContinue = false)
        {
                if (!g_oFile || batch.empty())
                        return;
                for (const auto& e : batch)
                {
                        if (mayContinue && g_fileBytes >= kDebugFileCapBytes)
                        {
                                ContinueInNewFile();
                                if (!g_oFile)
                                        return;
                        }
                        fputs(e.second.c_str(), g_oFile);
                        // Text mode: each '\n' reaches the disk as "\r\n".
                        g_fileBytes += e.second.size() + (uint64_t)std::count(e.second.begin(), e.second.end(), '\n');
                        WriteToReTraceIfEligible(e.first, e.second);
                }
                fflush(g_oFile);
        }

        std::vector<std::pair<int, std::string>> TakeQueue()
        {
                std::vector<std::pair<int, std::string>> batch;
                std::lock_guard<std::mutex> lock(g_queueMutex);
                batch.swap(g_queue);
                g_queueBytes = 0;
                return batch;
        }

        void LogWriter()
        {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                for (;;)
                {
                        {
                                std::unique_lock<std::mutex> lock(g_queueMutex);
                                g_queueWake.wait(lock, [] { return !g_queue.empty(); });
                        }
                        std::vector<std::pair<int, std::string>> batch = TakeQueue();
                        if (batch.empty())
                                continue;
                        const std::lock_guard<std::mutex> lock(g_logMutex);
                        WriteBatch(batch, true);
                }
        }

        void Enqueue(int level, const std::string& line)
        {
                {
                        std::lock_guard<std::mutex> lock(g_queueMutex);
                        if (g_queueBytes < kQueueCap)
                        {
                                g_queue.emplace_back(level, line);
                                g_queueBytes += line.size();
                        }
                        if (!g_writerStarted)
                        {
                                g_writerStarted = true;
                                std::thread(LogWriter).detach();
                        }
                }
                g_queueWake.notify_one();
        }
}

// Writes whatever is queued now, on this thread (crash handling, closing the log).
static void FlushLogQueue(bool lockHeld)
{
        std::vector<std::pair<int, std::string>> batch;
        if (g_queueMutex.try_lock())
        {
                batch.swap(g_queue);
                g_queueBytes = 0;
                g_queueMutex.unlock();
        }
        if (batch.empty())
                return;
        if (lockHeld)
        {
                WriteBatch(batch);
                return;
        }
        const bool locked = g_logMutex.try_lock();
        WriteBatch(batch);
        if (locked)
                g_logMutex.unlock();
}

bool IsLoggingEnabled()
{
        return g_isLoggingEnabled && g_oFile;
}

bool IsReTraceLoggingEnabled()
{
        return g_isReTraceEnabled && g_reFile;
}

int GetReTraceLogLevel()
{
        return g_reTraceLevel;
}

bool hookSucceeded(PBYTE addr, const char* funcName)
{
        if (!addr)
        {
                LOG(2, "FAILED to hook %s\n", funcName);
                return false;
        }

        LOG(2, "Successfully hooked %s at 0x%p\n", funcName, addr);
        return true;
}

char* getFullDate()
{
        time_t timer;
        char* buffer = (char*)malloc(sizeof(char) * 26);
        if (!buffer)
        {
                return NULL;
        }

        struct tm* tm_info;

        time(&timer);
        tm_info = localtime(&timer);

        strftime(buffer, 26, "%Y-%m-%d %H:%M:%S", tm_info);
        return buffer;
}

void logger_with_level(int level, const char* message, ...)
{
        if (!message) { return; }

        va_list args;
        va_start(args, message);

        const uint64_t timestamp = GetTimestampMs();
        const DWORD threadId = GetCurrentThreadId();
        const std::string line = BuildLogLine(level, message, args, timestamp, threadId);
        va_end(args);

        if (line.empty())
        {
                return;
        }

        // DEBUG.txt when file logging is on (g_oFile is briefly null while the writer moves to a
        // new file: the line waits in the queue), the in-memory capture when it is off.
        if (g_isLoggingEnabled)
                Enqueue(level, line);

        AppendToCapture(line);
}

void relog_with_level(int level, const char* message, ...)
{
        if (!message || !g_reFile || !g_isReTraceEnabled || level > g_reTraceLevel)
        {
                return;
        }

        va_list args;
        va_start(args, message);

        const uint64_t timestamp = GetTimestampMs();
        const DWORD threadId = GetCurrentThreadId();
        const std::string line = BuildLogLine(level, message, args, timestamp, threadId);
        va_end(args);

        if (line.empty())
        {
                return;
        }

        const std::lock_guard<std::mutex> lock(g_logMutex);
        std::string outLine = "[URT-RE] ";
        outLine += line;
        fputs(outLine.c_str(), g_reFile);
        fflush(g_reFile);
}

void ForceLogRaw(const char* line)
{
	if (!line || !*line)
	{
		return;
	}

	if (!g_oFile)
	{
		OutputDebugStringA(line);
		return;
	}

	// A crash can arrive on a thread that already holds this mutex - the fault can be
	// inside the logger itself. Blocking would deadlock the crash handler and lose the
	// report entirely, so take the lock if it is free and write anyway if it is not: an
	// interleaved line is a far better outcome than no crash bundle.
	const bool locked = g_logMutex.try_lock();
	FlushLogQueue(true);   // what was logged before this line goes first
	fputs(line, g_oFile);
	fflush(g_oFile);
	{
		const size_t len = strlen(line);
		g_fileBytes += len + (uint64_t)std::count(line, line + len, '\n');   // text mode: "\r\n" on disk
	}
	if (locked)
	{
		g_logMutex.unlock();
	}
}

void ForceLog(const char* message, ...)
{
	if (!message)
	{
	return;
}

	va_list args;
	va_start(args, message);

	const uint64_t timestamp = GetTimestampMs();
	const DWORD threadId = GetCurrentThreadId();
	const std::string line = BuildLogLine(0, message, args, timestamp, threadId);

	va_end(args);

	if (line.empty())
	{
	return;
}

	if (g_oFile)
	{
	const std::lock_guard<std::mutex> lock(g_logMutex);
	FlushLogQueue(true);   // in order: the queued lines first
	fputs(line.c_str(), g_oFile);
	fflush(g_oFile);
	g_fileBytes += line.size() + (uint64_t)std::count(line.begin(), line.end(), '\n');   // text mode: "\r\n" on disk
        WriteToReTraceIfEligible(0, line);
}
	else
	{
	OutputDebugStringA(line.c_str());
}

	AppendToCapture(line);
}

// Retires 'logPath' so the caller can start a fresh one, and prunes the history folder.
// 'stem' is the file's name without its extension ("DEBUG"), 'extension' includes the dot.
//
// Note the file is retired even when history is switched off - it is deleted instead of
// moved. "One file per session" is the lifecycle, independent of how many old ones are kept;
// an append-only log that is never retired is how FrameStallIncidents.log reached 57MB and
// 1.1M lines spanning months.
static void RotateSessionLogFile(const wchar_t* logPath, const wchar_t* stem, const wchar_t* extension)
{
    WIN32_FILE_ATTRIBUTE_DATA attr = {};
    if (!GetFileAttributesExW(logPath, GetFileExInfoStandard, &attr))
    {
        return; // no previous log
    }

    // settingsIni is zero-initialised until loadSettingsFile runs, and the log is now
    // opened before that so the early-startup window is captured. Reading a raw 0 here
    // would mean "history disabled" and throw away the previous session's log - destroying
    // exactly the evidence this path exists to preserve. So before settings are known, use
    // the value settings.def ships as the default.
    static const int kDefaultSessionHistory = 10; // keep in step with settings.def
    const int keep = Settings::settingsFileLoaded
        ? Settings::settingsIni.debugLogSessionHistory
        : kDefaultSessionHistory;

    if (keep <= 0)
    {
        DeleteFileW(logPath);
        return;
    }

    CreateDirectoryW(HistoryDirPathW(), nullptr);

    SYSTEMTIME stUtc = {};
    SYSTEMTIME st = {};
    FileTimeToSystemTime(&attr.ftLastWriteTime, &stUtc);
    SystemTimeToTzSpecificLocalTime(nullptr, &stUtc, &st);
    // Runs at every boot, under the user's install folder: a path past MAX_PATH must not end
    // the process in swprintf_s. MoveFileExW could not make it anyway; the old log is dropped.
    wchar_t dest[MAX_PATH];
    const int destLen = _snwprintf_s(dest, _TRUNCATE, L"%s\\%s_%04u%02u%02u_%02u%02u%02u%s",
        HistoryDirPathW(), stem, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
        extension);

    if (destLen < 0 || !MoveFileExW(logPath, dest, MOVEFILE_REPLACE_EXISTING))
    {
        // Better to lose the old copy than to keep appending to it forever.
        DeleteFileW(logPath);
    }

    // Prune oldest entries; the timestamped names sort chronologically. Each stem is pruned
    // to 'keep' on its own, so one noisy log cannot evict another's history.
    std::vector<std::wstring> entries;
    WIN32_FIND_DATAW findData = {};
    const std::wstring findPattern =
        std::wstring(HistoryDirPathW()) + L"\\" + stem + L"_*" + extension;
    const HANDLE hFind = FindFirstFileW(findPattern.c_str(), &findData);
    if (hFind != INVALID_HANDLE_VALUE)
    {
        do
        {
            entries.push_back(findData.cFileName);
        } while (FindNextFileW(hFind, &findData));
        FindClose(hFind);
    }
    std::sort(entries.begin(), entries.end());
    const size_t keepCount = static_cast<size_t>(keep);
    if (entries.size() > keepCount)
    {
        for (size_t i = 0; i < entries.size() - keepCount; ++i)
        {
            std::wstring victim = std::wstring(HistoryDirPathW()) + L"\\" + entries[i];
            DeleteFileW(victim.c_str());
        }
    }
}

// Preserve the previous session's DEBUG.txt before CREATE_ALWAYS truncates it.
static void RotatePreviousSessionLog()
{
    if (GetEnvironmentVariableW(L"BBCF_IM_WORKER", nullptr, 0) > 0)
        return;   // worker copies keep no history
    RotateSessionLogFile(DebugLogPathW(), L"DEBUG", L".txt");
}

void AppendToSessionLog(const wchar_t* fileName, const char* message)
{
    if (fileName == nullptr || message == nullptr)
    {
        return;
    }

    // Serialises the writers as well as the rotation. These are low-rate diagnostic lines,
    // and holding the lock across the append is what stops two threads interleaving halves
    // of a line into the file.
    static std::mutex sessionLogMutex;
    static std::set<std::wstring> rotated;

    const std::lock_guard<std::mutex> lock(sessionLogMutex);

    const std::wstring name(fileName);
    const std::wstring fullPath = GamePathW(std::wstring(L"BBCF_IM\\") + name);

    if (rotated.insert(name).second)
    {
        EnsureLogDirectory();

        const std::wstring::size_type dot = name.rfind(L'.');
        const std::wstring stem = dot == std::wstring::npos ? name : name.substr(0, dot);
        const std::wstring extension = dot == std::wstring::npos ? std::wstring() : name.substr(dot);

        RotateSessionLogFile(fullPath.c_str(), stem.c_str(), extension.c_str());
    }

    const HANDLE hFile = CreateFileW(fullPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ,
        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE)
    {
        return;
    }

    SYSTEMTIME st;
    GetLocalTime(&st);

    // Big enough for the largest caller (the watchdog's stall block, 2400 bytes) plus the
    // timestamp, and _TRUNCATE rather than sprintf_s because these messages interpolate
    // unbounded strings - the per-module breakdowns grow with however many modules a stall
    // touched. sprintf_s would hand an overlong diagnostic line to the invalid parameter
    // handler and take the process down; a truncated line loses the tail of one report.
    char line[2560];
    const int len = _snprintf_s(line, sizeof(line), _TRUNCATE,
        "[%04u-%02u-%02u %02u:%02u:%02u.%03u] %s",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, message);
    if (len > 0)
    {
        DWORD written = 0;
        WriteFile(hFile, line, static_cast<DWORD>(len), &written, nullptr);
    }
    CloseHandle(hFile);
}

// Builds before 2025-12-23 (ac5bcfa7) wrote DEBUG.txt in the game folder itself; since then it
// is BBCF_IM\DEBUG.txt and nothing touched the old one again. It stayed in the game folder with
// its last date forever, and it is the DEBUG.txt players find first, so bug reports kept arriving
// with a log from 2023 or 2025. Delete it when it is one of ours (our header).
static void RemoveStaleRootDebugLog()
{
    if (GetEnvironmentVariableW(L"BBCF_IM_WORKER", nullptr, 0) > 0)
        return;
    const std::wstring root = GamePathW(L"DEBUG.txt");
    if (_wcsicmp(root.c_str(), DebugLogPathW()) == 0)
        return;
    HANDLE h = CreateFileW(root.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return;
    char head[16] = {};
    DWORD got = 0;
    const BOOL ok = ReadFile(h, head, sizeof(head) - 1, &got, nullptr);
    CloseHandle(h);
    if (ok && got >= 14 && strncmp(head, "BBCF_FIX START", 14) == 0)
        DeleteFileW(root.c_str());
}

void openLogger()
{
    if (g_oFile)
    {
        return;
    }

    RemoveStaleRootDebugLog();
    EnsureLogDirectory();

    RotatePreviousSessionLog();

    FILE* f = OpenDebugLogFile();
    if (!f)
    {
        g_isLoggingEnabled = false;
        return;
    }

    {
        const std::lock_guard<std::mutex> lock(g_logMutex);
        g_fileBytes = 0;
        g_filePart = 1;
    }
    g_oFile = f;
    g_isLoggingEnabled = true;

    // --- existing header writing, unchanged ---
    char* time = getFullDate();

    fprintf(g_oFile, "\n\n\n\n");

    if (time)
    {
        fprintf(g_oFile, "BBCF_FIX START - %s\n", time);
        free(time);
    }
    else
    {
        fprintf(g_oFile, "BBCF_FIX START - {Couldn't get the current time}\n");
    }

    fprintf(g_oFile, "/////////////////////////////////////\n");
    fprintf(g_oFile, "/////////////////////////////////////\n\n");

    // What was logged before the file existed: DllMain runs before this thread and logs into
    // the in-memory capture only (its D3D9 factory and SteamAPI_Init hooks, the process start
    // time). Once per process, at the first open - those lines are the start of the boot
    // buffer, which nothing after this open has reached yet.
    static bool s_earlyLinesWritten = false;
    if (!s_earlyLinesWritten)
    {
        s_earlyLinesWritten = true;
        std::string early;
        {
            const std::lock_guard<std::mutex> lock(g_captureMutex);
            early.assign(g_captureBoot, g_captureBootLen);
        }
        if (!early.empty())
        {
            fputs(early.c_str(), g_oFile);
            const std::lock_guard<std::mutex> lock(g_logMutex);
            g_fileBytes += early.size() + (uint64_t)std::count(early.begin(), early.end(), '\n');   // text mode: "\r\n" on disk
        }
    }
    fflush(g_oFile);
}

void ConfigureReTraceLogging(bool enabled, int level, int maxFileMb, int maxBackups)
{
        if (g_reFile)
        {
                fclose(g_reFile);
                g_reFile = nullptr;
        }

        g_reTraceLevel = (std::max)(0, (std::min)(level, DEBUG_LOG_LEVEL));
        g_reTraceMaxFileMb = (std::max)(1, maxFileMb);
        g_reTraceMaxBackups = (std::max)(1, maxBackups);
        g_isReTraceEnabled = enabled;

        if (!enabled)
        {
                return;
        }

        EnsureLogDirectory();
        RotateReTraceFilesIfNeeded();

        HANDLE hFile = CreateFileW(
                GetReTraceBasePath().c_str(),
                GENERIC_WRITE,
                FILE_SHARE_READ,
                nullptr,
                OPEN_ALWAYS,
                FILE_ATTRIBUTE_NORMAL,
                nullptr);

        if (hFile == INVALID_HANDLE_VALUE)
        {
                g_isReTraceEnabled = false;
                return;
        }

        int fd = _open_osfhandle(reinterpret_cast<intptr_t>(hFile), _O_WRONLY | _O_TEXT);
        if (fd == -1)
        {
                CloseHandle(hFile);
                g_isReTraceEnabled = false;
                return;
        }

        FILE* f = _fdopen(fd, "a");
        if (!f)
        {
                _close(fd);
                g_isReTraceEnabled = false;
                return;
        }

        g_reFile = f;
        g_isReTraceEnabled = true;

        const uint64_t timestamp = GetTimestampMs();
        const DWORD threadId = GetCurrentThreadId();
        const std::string prefix = FormatLogPrefix(0, timestamp, threadId);
        std::ostringstream sessionHeader;
        sessionHeader << "[URT-RE][RE0001] Trace session start level=" << g_reTraceLevel
                << " maxFileMb=" << g_reTraceMaxFileMb
                << " maxBackups=" << g_reTraceMaxBackups
                << " debugLogs=" << (g_isLoggingEnabled ? 1 : 0)
                << "\n";
        std::string line = "[URT-RE] " + prefix + sessionHeader.str();
        fputs(line.c_str(), g_reFile);
        fflush(g_reFile);
}


void closeLogger()
{
        FlushLogQueue(false);
        if (g_oFile)
        {
                char* time = getFullDate();
                if (time)
                {
                        fprintf(g_oFile, "BBCF_FIX STOP - %s\n", time);
                        free(time);
                }
                else
                {
                        fprintf(g_oFile, "BBCF_FIX STOP - {Couldn't get the current time}\n");
                }

                fclose(g_oFile);
                g_oFile = nullptr;
                g_isLoggingEnabled = false;
        }

        if (g_reFile)
        {
                const uint64_t timestamp = GetTimestampMs();
                const DWORD threadId = GetCurrentThreadId();
                const std::string prefix = FormatLogPrefix(0, timestamp, threadId);
                std::string stopLine = "[URT-RE] " + prefix + "[URT-RE][RE0002] Trace session stop\n";
                fputs(stopLine.c_str(), g_reFile);
                fflush(g_reFile);
                fclose(g_reFile);
                g_reFile = nullptr;
        }

        g_isReTraceEnabled = false;
}

void SetLoggingEnabled(bool enabled)
{
        if (enabled)
        {
                openLogger();
                g_isLoggingEnabled = g_oFile != nullptr;
        }
        else
        {
                closeLogger();
        }
}

// The log is opened before settings are read, so an install with
// GenerateDebugLogs=0 would otherwise be left holding a stub DEBUG.txt from the
// early-startup window. Called once the setting is known and says no.
void DeleteDebugLogFile()
{
        closeLogger();
        DeleteFileW(DebugLogPathW());
}

// Answers "how was this process actually started", which nothing recorded before.
//
// The working directory matters because it used to decide where the log went, and
// the command line says whether the game was launched by Steam, a shortcut, or
// something else entirely - a question that came up when two failed launches
// produced no log and a third-party overlay was crashing alongside them.
void LogStartupEnvironment()
{
        wchar_t cwd[MAX_PATH * 2] = {};
        const DWORD cwdLen = GetCurrentDirectoryW(ARRAYSIZE(cwd), cwd);

        ForceLog("[Init][Env] gameDir='%ls'\n", GetGameDirectoryW().c_str());
        ForceLog("[Init][Env] cwd='%ls'%s\n",
                 cwdLen ? cwd : L"<unavailable>",
                 (cwdLen && GetGameDirectoryW() == cwd) ? "" : "  <-- DIFFERS FROM GAME DIR");
        ForceLog("[Init][Env] logPath='%ls'\n", DebugLogPathW());

        const wchar_t* const cmdLine = GetCommandLineW();
        ForceLog("[Init][Env] commandLine='%ls'\n", cmdLine ? cmdLine : L"<unavailable>");

        wchar_t exePath[MAX_PATH * 2] = {};
        if (GetModuleFileNameW(nullptr, exePath, ARRAYSIZE(exePath)))
        {
                ForceLog("[Init][Env] exe='%ls'\n", exePath);
        }
}

void logSettingsIni()
{
        LOG(1, "settings.ini config:\n");

        std::ostringstream oss;

        //X-Macro
#define SETTING(_type, _var, _inistring, _defaultval) \
        oss << "\t- " << _inistring << " = " << Settings::settingsIni.##_var << "\n";
#include "settings.def"
#undef SETTING

        LOG(1, oss.str().c_str());
}

void logD3DPParams(D3DPRESENT_PARAMETERS* pPresentationParameters, bool isOriginalSettings)
{
        if (isOriginalSettings)
        {
                LOG(1, "Original D3D PresentationParameters:\n");
        }
        else
        {
                LOG(1, "Modified D3D PresentationParameters:\n");
        }

        LOG(1, "\t- BackBufferWidth: %u\n", pPresentationParameters->BackBufferWidth);
        LOG(1, "\t- BackBufferHeight: %u\n", pPresentationParameters->BackBufferHeight);
        LOG(1, "\t- BackBufferFormat: %u\n", pPresentationParameters->BackBufferFormat);
        LOG(1, "\t- BackBufferCount: %u\n", pPresentationParameters->BackBufferCount);
        LOG(1, "\t- SwapEffect: %u\n", pPresentationParameters->SwapEffect);
        LOG(1, "\t- MultiSampleType: %u\n", pPresentationParameters->MultiSampleType);
        LOG(1, "\t- MultiSampleQuality: %d\n", pPresentationParameters->MultiSampleQuality);
        LOG(1, "\t- EnableAutoDepthStencil: %d\n", pPresentationParameters->EnableAutoDepthStencil);
        LOG(1, "\t- FullScreen_RefreshRateInHz: %u\n", pPresentationParameters->FullScreen_RefreshRateInHz);
        LOG(1, "\t- hDeviceWindow: 0x%p\n", pPresentationParameters->hDeviceWindow);
        LOG(1, "\t- Windowed: %d\n", pPresentationParameters->Windowed);
        LOG(1, "\t- Flags: 0x%p\n", pPresentationParameters->Flags);
        LOG(1, "\t- PresentationInterval: 0x%p\n", pPresentationParameters->PresentationInterval);
}

std::string GetLogCapture(size_t maxTailBytes, size_t maxBootBytes, bool crashPath)
{
        std::string out;
        // Allocated before the lock, so no thread that logs waits on the heap.
        out.reserve((std::min)(maxTailBytes, kCaptureRingBytes) + (std::min)(maxBootBytes, kCaptureBootBytes) + 256);

        std::unique_lock<std::mutex> lock(g_captureMutex, std::defer_lock);
        if (!crashPath)
                lock.lock();
        else
        {
                // The crash can be inside AppendToCapture on this very thread; a torn line is
                // better than a crash handler that never finishes.
                for (int i = 0; i < 50 && !lock.try_lock(); ++i)
                        Sleep(2);
        }

        const uint64_t total = g_captureTotal;
        const size_t bootLen = g_captureBootLen;
        const uint64_t inRing = (std::min<uint64_t>)(total - g_ringValidFrom, kCaptureRingBytes);
        const uint64_t tailLen = (std::min<uint64_t>)(inRing, maxTailBytes);
        uint64_t tailStart = total - tailLen;

        // The boot section, cut back to a whole line when it has to be shorter.
        size_t bootTake = (std::min)(bootLen, maxBootBytes);
        if (bootTake < bootLen)
        {
                while (bootTake > 0 && g_captureBoot[bootTake - 1] != '\n')
                        --bootTake;
        }

        if (g_ringPaused || g_ringGap)
        {
                // File logging was on for part of the session: those lines are in DEBUG.txt, not here.
                out.append(g_captureBoot, bootTake);
                char gap[200];
                std::snprintf(gap, sizeof(gap), "\n[... the lines logged while GenerateDebugLogs was on went to DEBUG.txt only; %s ...]\n\n",
                        g_ringPaused ? "it is still on" : "below is what was logged since it was turned off");
                out.append(gap);
                uint64_t from = tailStart;
                if (from > g_ringValidFrom)
                {
                        while (from < total && g_captureRing[from % kCaptureRingBytes] != '\n')
                                ++from;
                        if (from < total)
                                ++from;
                }
                AppendRingRange(out, from, total);
                return out;
        }

        if (tailStart <= bootTake)
        {
                // Nothing was dropped: the whole stream, boot section then ring.
                out.append(g_captureBoot, (size_t)tailStart);
                AppendRingRange(out, tailStart, total);
                return out;
        }

        out.append(g_captureBoot, bootTake);
        // The tail starts on a whole line.
        uint64_t lineStart = tailStart;
        while (lineStart < total && g_captureRing[lineStart % kCaptureRingBytes] != '\n')
                ++lineStart;
        if (lineStart < total)
                ++lineStart;
        tailStart = lineStart;
        char marker[160];
        std::snprintf(marker, sizeof(marker), "\n[... %llu bytes of log between the start of the session and the newest %llu bytes are not kept ...]\n\n",
                (unsigned long long)(tailStart - bootTake), (unsigned long long)(total - tailStart));
        out.append(marker);
        AppendRingRange(out, tailStart, total);
        return out;
}

unsigned long long GetLogCaptureTotalBytes()
{
        const std::lock_guard<std::mutex> lock(g_captureMutex);
        return g_loggedTotal;
}

void LogCaptureSettled()
{
        const std::lock_guard<std::mutex> lock(g_captureMutex);
        g_captureSettled = true;
}

std::string GetRecentLogs()
{
        // File logging on: DEBUG.txt has every line (the ring is not filled then), so read it.
        if (g_captureSettled && IsLoggingEnabled())
        {
                FlushLogQueue(false);
                std::string fromFile;
                if (ReadDebugLogHeadTail(512u << 10, 2u << 20, fromFile))
                        return "GenerateDebugLogs is on: the first 512 KB and the newest 2 MB of BBCF_IM\\DEBUG.txt, which has the whole session.\n\n" + fromFile;
        }
        return GetLogCapture(2u << 20, 512u << 10, true);
}
