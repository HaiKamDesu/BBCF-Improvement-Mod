#include "ReplayStats.h"

#include "Core/logger.h"

#include <Windows.h>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>

namespace ReplayStats
{
namespace
{
	struct Entry
	{
		Result result;
		ULONGLONG askedMs = 0;     // when it was last asked for (0 = never)
		ULONGLONG answeredMs = 0;  // when the last good answer came
		bool queued = false;
	};

	std::mutex g_mutex;
	std::condition_variable g_wake;
	std::map<std::string, Entry> g_entries;
	std::deque<std::string> g_queue;
	unsigned g_serial = 0;
	bool g_workersStarted = false;

	// Two workers: the overview and a page can load together, without a burst of requests.
	void Worker()
	{
		for (;;)
		{
			std::string path;
			{
				std::unique_lock<std::mutex> lock(g_mutex);
				g_wake.wait(lock, [] { return !g_queue.empty(); });
				path = g_queue.front();
				g_queue.pop_front();
			}
			auto json = std::make_shared<ReplayDb::JsonValue>();
			std::string error;
			bool notFound = false;
			const bool ok = ReplayDb::V2GetJson(path, *json, error, &notFound);
			std::lock_guard<std::mutex> lock(g_mutex);
			Entry& e = g_entries[path];
			e.queued = false;
			if (ok)
			{
				e.result.json = json;
				e.result.state = Ready;
				e.result.error.clear();
				e.result.notFound = false;
				e.result.serial = ++g_serial;
				e.answeredMs = GetTickCount64();
			}
			else if (notFound)
			{
				// An answer, not a failure: kept as long as a good one would be (asked again
				// after maxAgeSeconds, not every 15 s).
				e.result.json.reset();
				e.result.state = Failed;
				e.result.error = error;
				e.result.notFound = true;
				e.answeredMs = GetTickCount64();
			}
			else
			{
				e.result.notFound = false;
				e.result.state = e.result.json ? Ready : Failed;   // keep showing the last good answer
				e.result.error = error;
			}
		}
	}
}

Result Fetch(const std::string& path, int maxAgeSeconds)
{
	std::lock_guard<std::mutex> lock(g_mutex);
	if (!g_workersStarted)
	{
		g_workersStarted = true;
		for (int i = 0; i < 2; ++i)
			std::thread(Worker).detach();
	}
	Entry& e = g_entries[path];
	const ULONGLONG now = GetTickCount64();
	const bool stale = e.answeredMs == 0 || now - e.answeredMs > (ULONGLONG)maxAgeSeconds * 1000;
	// A failure is retried after 15 s, not every frame.
	const bool retryDue = e.askedMs == 0 || now - e.askedMs > 15000;
	if (!e.queued && stale && retryDue)
	{
		e.queued = true;
		e.askedMs = now;
		if (!e.result.json && !e.result.notFound)
			e.result.state = Loading;
		g_queue.push_back(path);
		g_wake.notify_one();
	}
	Result r = e.result;
	if (e.queued && !r.json && !r.notFound)   // "not found" stays up while it is asked again
		r.state = Loading;
	return r;
}

void Clear()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	for (auto it = g_entries.begin(); it != g_entries.end();)
		it = it->second.queued ? std::next(it) : g_entries.erase(it);
}

std::string Escape(const std::string& text)
{
	static const char* const hex = "0123456789ABCDEF";
	std::string out;
	for (unsigned char c : text)
	{
		if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
			out += (char)c;
		else
		{
			out += '%';
			out += hex[c >> 4];
			out += hex[c & 15];
		}
	}
	return out;
}
}
