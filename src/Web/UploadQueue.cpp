#include "UploadQueue.h"

#include "update_check.h"
#include "url_downloader.h"

#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/Settings.h"
#include "Core/utils.h"
#include "Game/gamestates.h"
#include "Game/ReplayAi/BotFarm.h"
#include "Game/ReplayAi/ReplayDb.h"
#include "Network/RoomManager.h"
#include "Network/TestLink.h"
#include "Overlay/WindowManager.h"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

namespace UploadQueue
{
namespace
{
	constexpr size_t kMaxItems = 500;
	constexpr unsigned long long kMaxBytes = 40ull * 1024 * 1024;
	constexpr unsigned long long kDay100ns = 24ull * 3600 * 10000000ull;
	constexpr unsigned long long kMaxAge100ns = 30 * kDay100ns;
	constexpr ULONGLONG kBootDelayMs = 20000;       // after the overlay is up
	constexpr ULONGLONG kFirstBackoffMs = 120000;   // after a failed try: 2 min, doubling...
	constexpr ULONGLONG kMaxBackoffMs = 1800000;    // ...up to 30 min
	constexpr DWORD kTickMs = 15000;                // how often the worker looks (no disk access)

	struct Item
	{
		std::string hash;            // file name without extension
		std::string version;         // X-BBCF-IM-Version of the build that recorded it
		std::string consent;         // "1": the upload was allowed when it was recorded
		std::string consentWhy;
		unsigned long long recorded = 0;   // FILETIME (UTC) when it was kept
		unsigned long long bytes = 0;      // .dat size
	};

	std::mutex g_mutex;            // the folder and the timers below
	ULONGLONG g_nextTryMs = 0;
	ULONGLONG g_backoffMs = 0;
	std::atomic<int> g_count{ 0 };
	std::atomic<unsigned long long> g_bytes{ 0 };
	std::atomic<bool> g_kicked{ false };
	std::atomic<bool> g_started{ false };
	std::atomic<int> g_fakeOnline{ 0 };   // dev: uploadq.fakeonline (test copies cannot go online)
	HANDLE g_wake = nullptr;

	std::wstring Dir() { return GamePathW(L"BBCF_IM\\upload_queue"); }
	std::wstring PathOf(const std::string& hash, const wchar_t* ext) { return Dir() + L"\\" + utf8_to_utf16(hash) + ext; }

	unsigned long long NowFiletime()
	{
		FILETIME ft;
		GetSystemTimeAsFileTime(&ft);
		return ((unsigned long long)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
	}

	// The same match uploaded twice gives the same name (FNV-1a 64 of the body).
	std::string HashHex(const unsigned char* data, size_t size)
	{
		unsigned long long h = 1469598103934665603ull;
		for (size_t i = 0; i < size; ++i)
		{
			h ^= data[i];
			h *= 1099511628211ull;
		}
		char buf[17];
		sprintf_s(buf, "%016llx", h);
		return buf;
	}

	bool WriteWhole(const std::wstring& path, const void* data, size_t size)
	{
		const std::wstring tmp = path + L".tmp";
		HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (f == INVALID_HANDLE_VALUE)
			return false;
		DWORD written = 0;
		const bool ok = WriteFile(f, data, (DWORD)size, &written, nullptr) && written == size;
		CloseHandle(f);
		if (!ok || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
		{
			DeleteFileW(tmp.c_str());
			return false;
		}
		return true;
	}

	bool ReadWhole(const std::wstring& path, std::vector<unsigned char>& out)
	{
		out.clear();
		HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (f == INVALID_HANDLE_VALUE)
			return false;
		LARGE_INTEGER size{};
		bool ok = GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart < 64ll * 1024 * 1024;
		if (ok)
		{
			out.resize((size_t)size.QuadPart);
			DWORD read = 0;
			ok = ReadFile(f, out.data(), (DWORD)out.size(), &read, nullptr) && read == out.size();
		}
		CloseHandle(f);
		if (!ok)
			out.clear();
		return ok;
	}

	void ParseMeta(const std::string& text, Item& item)
	{
		size_t pos = 0;
		while (pos < text.size())
		{
			size_t end = text.find('\n', pos);
			if (end == std::string::npos)
				end = text.size();
			std::string line = text.substr(pos, end - pos);
			pos = end + 1;
			if (!line.empty() && line.back() == '\r')
				line.pop_back();
			const size_t eq = line.find('=');
			if (eq == std::string::npos)
				continue;
			const std::string key = line.substr(0, eq), value = line.substr(eq + 1);
			if (key == "version") item.version = value;
			else if (key == "consent") item.consent = value;
			else if (key == "consentWhy") item.consentWhy = value;
			else if (key == "recorded") item.recorded = _strtoui64(value.c_str(), nullptr, 10);
		}
	}

	void DeleteItem(const Item& item)
	{
		DeleteFileW(PathOf(item.hash, L".dat").c_str());
		DeleteFileW(PathOf(item.hash, L".meta").c_str());
	}

	// Every complete item, oldest first; leftovers of an interrupted write are deleted. Caller
	// holds g_mutex. Updates g_count / g_bytes.
	std::vector<Item> Scan()
	{
		std::vector<Item> items;
		std::vector<std::wstring> names;
		WIN32_FIND_DATAW fd;
		HANDLE find = FindFirstFileW((Dir() + L"\\*").c_str(), &fd);
		if (find != INVALID_HANDLE_VALUE)
		{
			do
			{
				if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
					names.push_back(fd.cFileName);
			} while (FindNextFileW(find, &fd));
			FindClose(find);
		}
		unsigned long long bytes = 0;
		for (const std::wstring& name : names)
		{
			const size_t dot = name.rfind(L'.');
			const std::wstring ext = dot == std::wstring::npos ? L"" : name.substr(dot);
			const std::wstring stem = dot == std::wstring::npos ? name : name.substr(0, dot);
			const std::wstring full = Dir() + L"\\" + name;
			if (ext == L".tmp")
			{
				DeleteFileW(full.c_str());
				continue;
			}
			if (ext == L".dat")
			{
				if (GetFileAttributesW((Dir() + L"\\" + stem + L".meta").c_str()) == INVALID_FILE_ATTRIBUTES)
					DeleteFileW(full.c_str());   // its .meta was never written
				continue;
			}
			if (ext != L".meta")
				continue;
			Item item;
			item.hash = utf16_to_utf8(stem);
			WIN32_FILE_ATTRIBUTE_DATA attr{};
			if (!GetFileAttributesExW((Dir() + L"\\" + stem + L".dat").c_str(), GetFileExInfoStandard, &attr))
			{
				DeleteFileW(full.c_str());
				continue;
			}
			item.bytes = ((unsigned long long)attr.nFileSizeHigh << 32) | attr.nFileSizeLow;
			std::vector<unsigned char> meta;
			if (ReadWhole(full, meta))
				ParseMeta(std::string(meta.begin(), meta.end()), item);
			bytes += item.bytes;
			items.push_back(item);
		}
		std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) {
			return a.recorded != b.recorded ? a.recorded < b.recorded : a.hash < b.hash;
		});
		g_count = (int)items.size();
		g_bytes = bytes;
		return items;
	}

	double DaysOld(const Item& item, unsigned long long now)
	{
		return item.recorded && now > item.recorded ? (double)(now - item.recorded) / (double)kDay100ns : 0.0;
	}

	// 30 days, 500 replays, 40 MB: the oldest go first. Caller holds g_mutex.
	void EnforceCaps(std::vector<Item>& items)
	{
		const unsigned long long now = NowFiletime();
		unsigned long long bytes = 0;
		std::vector<Item> kept;
		for (const Item& item : items)
		{
			if (item.recorded && now > item.recorded && now - item.recorded > kMaxAge100ns)
			{
				LOG(1, "[UploadQueue] dropped %s: kept %.1f days, older than 30\n", item.hash.c_str(), DaysOld(item, now));
				DeleteItem(item);
				continue;
			}
			bytes += item.bytes;
			kept.push_back(item);
		}
		size_t first = 0;
		while (kept.size() - first > kMaxItems || bytes > kMaxBytes)
		{
			const Item& item = kept[first++];
			LOG(1, "[UploadQueue] dropped %s (oldest, %.1f days): the queue is over %d replays / %llu MB\n",
				item.hash.c_str(), DaysOld(item, now), (int)kMaxItems, kMaxBytes / (1024 * 1024));
			DeleteItem(item);
			bytes -= item.bytes;
		}
		kept.erase(kept.begin(), kept.begin() + first);
		items.swap(kept);
		g_count = (int)items.size();
		g_bytes = bytes;
	}

	void DropAll(const char* why)
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		std::vector<Item> items = Scan();
		for (const Item& item : items)
			DeleteItem(item);
		g_count = 0;
		g_bytes = 0;
		g_backoffMs = 0;
		LOG(1, "[UploadQueue] %s: deleted %d waiting replays\n", why, (int)items.size());
	}

	bool UploadsOn() { return Settings::settingsIni.uploadReplayData == 1; }

	// Online from character select to the victory screen (as FileImport): no uploads then.
	bool InOnlineMatchFlow()
	{
		if (!g_gameVals.pGameMode || !g_gameVals.pGameState)
			return false;
		const int state = *g_gameVals.pGameState;
		const bool flow = state == GameState_CharacterSelectionScreen || state == GameState_VersusScreen || state == GameState_InMatch ||
			(state >= GameState_VictoryScreen && state <= GameState_VictoryScreen2);
		const bool inRoom = g_interfaces.pRoomManager && g_interfaces.pRoomManager->IsRoomFunctional();
		return (flow && (g_fakeOnline || *g_gameVals.pGameMode == GameMode_Online || inRoom)) || g_fakeOnline == 2;
	}

	// Sends the waiting replays, oldest first, until one fails.
	void RunOnce()
	{
		std::vector<Item> items;
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			items = Scan();
			EnforceCaps(items);
		}
		if (items.empty())
			return;
		LOG(1, "[UploadQueue] sending %d waiting replays\n", (int)items.size());
		int sent = 0;
		for (const Item& item : items)
		{
			if (!UploadsOn())
			{
				DropAll("uploads were turned off");
				return;
			}
			if (InOnlineMatchFlow())
			{
				LOG(1, "[UploadQueue] an online match started: the rest waits (%d sent)\n", sent);
				g_kicked = true;   // carry on after the match
				return;
			}
			std::vector<unsigned char> data;
			if (item.consent != "1" || !ReadWhole(PathOf(item.hash, L".dat"), data))
			{
				LOG(1, "[UploadQueue] dropped %s: %s\n", item.hash.c_str(), item.consent != "1" ? "no saved consent" : "unreadable");
				std::lock_guard<std::mutex> lock(g_mutex);
				DeleteItem(item);
				Scan();
				continue;
			}
			int status = 0;
			const int result = SendReplayUpload(data.data(), (unsigned long)data.size(), item.version, &status);
			std::lock_guard<std::mutex> lock(g_mutex);
			if (result == 0)
			{
				DeleteItem(item);
				Scan();
				g_backoffMs = 0;
				++sent;
				LOG(1, "[UploadQueue] sent %s (version %s, kept %.1f days, HTTP %d): %d left\n",
					item.hash.c_str(), item.version.c_str(), DaysOld(item, NowFiletime()), status, g_count.load());
			}
			else if (IsServerDownUpload(status))
			{
				g_backoffMs = g_backoffMs ? (std::min)(g_backoffMs * 2, kMaxBackoffMs) : kFirstBackoffMs;
				g_nextTryMs = GetTickCount64() + g_backoffMs;
				LOG(1, "[UploadQueue] server still down (%s %d): %d sent, %d waiting, next try in %llu s\n",
					status ? "HTTP" : "no answer, error", status ? status : result, sent, g_count.load(), g_backoffMs / 1000);
				return;
			}
			else
			{
				DeleteItem(item);
				Scan();
				LOG(1, "[UploadQueue] dropped %s: the server rejected it (HTTP %d)\n", item.hash.c_str(), status);
			}
		}
	}

	void Worker()
	{
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			std::vector<Item> items = Scan();
			EnforceCaps(items);
			g_nextTryMs = GetTickCount64() + kBootDelayMs;
		}
		if (g_count > 0)
			LOG(1, "[UploadQueue] %d replays waiting to upload (%llu KB): first try in %llu s\n",
				g_count.load(), g_bytes.load() / 1024, kBootDelayMs / 1000);
		bool loggedWait = false;
		for (;;)
		{
			WaitForSingleObject(g_wake, kTickMs);
			if (g_count <= 0)
			{
				g_kicked = false;
				continue;
			}
			if (!UploadsOn())
			{
				DropAll("uploads are off (UploadReplayData is not 1)");
				continue;
			}
			bool due = false;
			{
				std::lock_guard<std::mutex> lock(g_mutex);
				due = g_kicked || GetTickCount64() >= g_nextTryMs;
			}
			if (!due)
				continue;
			if (InOnlineMatchFlow())
			{
				if (!loggedWait)
					LOG(1, "[UploadQueue] %d waiting: not during an online match\n", g_count.load());
				loggedWait = true;
				continue;
			}
			loggedWait = false;
			g_kicked = false;
			RunOnce();
		}
	}

	unsigned long long AddAt(const unsigned char* data, size_t size, const std::string& version, const std::string& consent,
		int httpStatus, unsigned long long recorded)
	{
		if (!data || !size)
			return 0;
		if (consent.empty())
		{
			LOG(1, "[UploadQueue] not kept: no consent was given with it\n");
			return 0;
		}
		const std::string hash = HashHex(data, size);
		std::lock_guard<std::mutex> lock(g_mutex);
		CreateDirectoryW(Dir().c_str(), nullptr);
		const std::wstring dat = PathOf(hash, L".dat"), meta = PathOf(hash, L".meta");
		if (GetFileAttributesW(meta.c_str()) != INVALID_FILE_ATTRIBUTES)
		{
			LOG(1, "[UploadQueue] %s is already waiting\n", hash.c_str());
			return 0;
		}
		const std::string text = "version=" + version + "\nrecorded=" + std::to_string(recorded) + "\nconsent=1\nconsentWhy=" + consent +
			"\nfirstAnswer=" + std::to_string(httpStatus) + "\nhost=" + g_modVals.uploadReplayDataHost + ":" +
			std::to_string(g_modVals.uploadReplayDataPort) + g_modVals.uploadReplayDataEndpoint + "\n";
		if (!WriteWhole(dat, data, size) || !WriteWhole(meta, text.data(), text.size()))
		{
			DeleteFileW(dat.c_str());
			LOG(1, "[UploadQueue] could not keep %s (error %lu)\n", hash.c_str(), GetLastError());
			return 0;
		}
		g_count++;
		g_bytes += size;
		if (g_count > (int)kMaxItems || g_bytes > kMaxBytes)
		{
			std::vector<Item> items = Scan();
			EnforceCaps(items);
		}
		if (!g_backoffMs)
			g_backoffMs = kFirstBackoffMs;
		const ULONGLONG now = GetTickCount64();
		if (g_nextTryMs < now + g_backoffMs)
			g_nextTryMs = now + g_backoffMs;
		LOG(1, "[UploadQueue] kept %s to send later (%s %d, version %s): %d waiting, next try in %llu s\n", hash.c_str(),
			httpStatus ? "server answered" : "no answer", httpStatus, version.c_str(), g_count.load(), (g_nextTryMs - now) / 1000);
		return size;
	}

	// Test copies only: drive the queue from BBCF_IM\testlink_cmd.txt.
	void RegisterDevCommands()
	{
		if (!TestLink::TestCopy())
			return;
		// "uploadq.upload <replay .dat>[|<version>]": the upload path for a replay file, as if the
		// game had just recorded it (same consent checks, same request). <version> pretends an
		// older build recorded it.
		TestLink::RegisterCommand("uploadq.upload", [](const std::string& args) {
			const size_t bar = args.find('|');
			const std::string path = args.substr(0, bar);
			const std::string version = bar == std::string::npos ? RunningUploadVersion() : args.substr(bar + 1);
			std::string consent;
			if (!ReplayUploadAllowed(consent))
			{
				LOG(1, "[UploadQueue] test upload: not allowed (UploadReplayData=%d)\n", Settings::settingsIni.uploadReplayData);
				return;
			}
			std::thread([path, version, consent]() {
				std::vector<unsigned char> data;
				if (!ReadWhole(utf8_to_utf16(path), data))
				{
					LOG(1, "[UploadQueue] test upload: cannot read %s\n", path.c_str());
					return;
				}
				LOG(1, "[UploadQueue] test upload of %s (%u bytes, version %s, body %s)\n", path.c_str(),
					(unsigned)data.size(), version.c_str(), HashHex(data.data(), data.size()).c_str());
				UploadReplayBytes(data.data(), (unsigned long)data.size(), version, consent);
			}).detach();
		});
		TestLink::RegisterCommand("uploadq.kick", [](const std::string&) { Kick(); });
		// "uploadq.fill <count> <days old> [<bytes>]": made-up items, for the caps.
		TestLink::RegisterCommand("uploadq.fill", [](const std::string& args) {
			int count = 0, days = 0, bytes = 0x10000;
			sscanf_s(args.c_str(), "%d %d %d", &count, &days, &bytes);
			std::thread([count, days, bytes]() {
				std::vector<unsigned char> data((size_t)(std::max)(bytes, 16));
				const unsigned long long recorded = NowFiletime() - (unsigned long long)days * kDay100ns;
				for (int i = 0; i < count; ++i)
				{
					const unsigned long long seed = recorded + i;
					memcpy(data.data(), &seed, sizeof(seed));
					AddAt(data.data(), data.size(), "0.0.0-fill", "test fill", 0, recorded + i);
				}
				LOG(1, "[UploadQueue] test fill done: %d items, %d days old -> %d waiting (%llu KB)\n", count, days, g_count.load(), g_bytes.load() / 1024);
			}).detach();
		});
		// "uploadq.fakeonline 1": the mode reads as Online (the screen still decides); 2: as in an online match anywhere.
		TestLink::RegisterCommand("uploadq.fakeonline", [](const std::string& args) {
			g_fakeOnline = atoi(args.c_str());
			LOG(1, "[UploadQueue] fake online %s\n", g_fakeOnline ? "on" : "off");
		});
		// "uploadq.hasv2": the replay database's "is it up?" check, as the replay windows ask it.
		TestLink::RegisterCommand("uploadq.hasv2", [](const std::string&) {
			std::thread([]() { ReplayDb::HasV2(); }).detach();
		});
		// "uploadq.consent 0|1": the player's answer, as the Uploads tile on the Replays page sets it.
		TestLink::RegisterCommand("uploadq.consent", [](const std::string& args) {
			const int on = atoi(args.c_str()) == 1 ? 1 : 0;
			Settings::changeSetting("UploadReplayData", std::to_string(on));
			Settings::settingsIni.uploadReplayData = on;
			g_modVals.uploadReplayData = on;
			LOG(1, "[UploadQueue] test: UploadReplayData=%d\n", on);
		});
		TestLink::RegisterCommand("uploadq.status", [](const std::string&) {
			std::lock_guard<std::mutex> lock(g_mutex);
			const ULONGLONG now = GetTickCount64();
			LOG(1, "[UploadQueue] status: %d waiting (%llu KB), next try in %lld s, backoff %llu s, online flow %d\n", g_count.load(),
				g_bytes.load() / 1024, (long long)(g_nextTryMs > now ? (g_nextTryMs - now) / 1000 : 0), g_backoffMs / 1000, (int)InOnlineMatchFlow());
		});
	}
}

void Start()
{
	if (g_started.exchange(true) || BotFarm::IsWorker())
		return;
	RegisterDevCommands();
	g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	std::thread(Worker).detach();
}

void Add(const unsigned char* data, size_t size, const std::string& version, const std::string& consent, int httpStatus)
{
	AddAt(data, size, version, consent, httpStatus, NowFiletime());
}

void Kick()
{
	if (g_count <= 0)
		return;
	g_kicked = true;
	if (g_wake)
		SetEvent(g_wake);
}

int Count()
{
	return g_count;
}
}
