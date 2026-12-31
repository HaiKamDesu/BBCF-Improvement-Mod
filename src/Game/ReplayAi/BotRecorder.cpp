#include "BotRecorder.h"
#include "Palette/PaletteSlots.h"
#include "BotData.h"
#include "BotEffects.h"
#include "BotCharRules.h"
#include "ReplayDb.h"

#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/CharData.h"
#include "Game/GhidraDefs.h"
#include "Game/characters.h"
#include "Game/gamestates.h"

#include <miniz.h>

#include <Windows.h>
#include <winioctl.h>
#include <ShlObj.h>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <map>
#include <set>
#include <unordered_map>
#include <vector>

namespace BotData
{
int ReplayColour(const char* filename, int side)
{
	char name[33] = {};
	strncpy_s(name, filename, 32);
	const std::wstring path = ReplayDb::CachePath(name);
	FILE* f = nullptr;
	if (path.empty() || _wfopen_s(&f, path.c_str(), L"rb") != 0 || !f)
		return -1;
	int32_t colour = -1;
	const bool ok = fseek(f, side == 0 ? 0x3BC : 0x428, SEEK_SET) == 0 && fread(&colour, 4, 1, f) == 1;
	fclose(f);
	return ok && colour >= 0 && colour < PaletteSlots::kMaxCount ? colour : -1;
}

int RecordingVersion(const std::wstring& botFolder)
{
	return (int)GetPrivateProfileIntW(L"Bot", L"Recording", 0, (botFolder + L"\\bot.ini").c_str());
}

void ForEachSegment(const std::wstring& framesPath, const std::function<bool(const SegmentHeader&)>& fn)
{
	HANDLE file = CreateFileW(framesPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
		OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return;
	std::vector<char> buffer(8u << 20);
	unsigned long long bufferStart = 0, next = 0;
	size_t bufferLength = 0;
	for (;;)
	{
		if (next < bufferStart || next + sizeof(SegmentHeader) > bufferStart + bufferLength)
		{
			// the next header is past what was read: read on from it
			LARGE_INTEGER at;
			at.QuadPart = (LONGLONG)next;
			DWORD got = 0;
			if (!SetFilePointerEx(file, at, nullptr, FILE_BEGIN) || !ReadFile(file, buffer.data(), (DWORD)buffer.size(), &got, nullptr) ||
				got < sizeof(SegmentHeader))
				break;
			bufferStart = next;
			bufferLength = got;
		}
		SegmentHeader h;
		memcpy(&h, buffer.data() + (next - bufferStart), sizeof(h));
		if (h.magic != kSegmentMagic || !fn(h))
			break;
		next += sizeof(h) + h.compressedSize;
	}
	CloseHandle(file);
}

namespace
{
	// How many pieces a file is in on the disk (-1: could not tell).
	int FileExtents(HANDLE file)
	{
		STARTING_VCN_INPUT_BUFFER in = {};
		std::vector<char> out(64 * 1024);
		int extents = 0;
		for (;;)
		{
			DWORD got = 0;
			const BOOL ok = DeviceIoControl(file, FSCTL_GET_RETRIEVAL_POINTERS, &in, sizeof(in), out.data(), (DWORD)out.size(), &got, nullptr);
			if (!ok && GetLastError() != ERROR_MORE_DATA)
				return GetLastError() == ERROR_HANDLE_EOF ? 0 : -1;   // (an empty file has no extents)
			const RETRIEVAL_POINTERS_BUFFER* rp = (const RETRIEVAL_POINTERS_BUFFER*)out.data();
			extents += (int)rp->ExtentCount;
			if (ok || rp->ExtentCount == 0)
				return extents;
			in.StartingVcn = rp->Extents[rp->ExtentCount - 1].NextVcn;
		}
	}
}

bool DefragmentRecordings(const std::wstring& botFolder, int minExtents)
{
	const std::wstring path = botFolder + L"\\frames.bin", temp = botFolder + L"\\frames.bin.defrag";
	HANDLE in = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
		FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
	if (in == INVALID_HANDLE_VALUE)
		return false;
	const int before = FileExtents(in);
	BY_HANDLE_FILE_INFORMATION info = {};
	if (before < minExtents || !GetFileInformationByHandle(in, &info))
	{
		CloseHandle(in);
		return false;
	}
	const ULONGLONG started = GetTickCount64();
	LARGE_INTEGER size;
	size.QuadPart = ((LONGLONG)info.nFileSizeHigh << 32) | info.nFileSizeLow;
	HANDLE out = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
	bool ok = out != INVALID_HANDLE_VALUE;
	// The whole size first: the file system then finds it one run of free space where it can.
	LARGE_INTEGER zero = {};
	ok = ok && SetFilePointerEx(out, size, nullptr, FILE_BEGIN) && SetEndOfFile(out) && SetFilePointerEx(out, zero, nullptr, FILE_BEGIN);
	std::vector<char> buffer(8u << 20);
	LONGLONG copied = 0;
	while (ok && copied < size.QuadPart)
	{
		DWORD got = 0, put = 0;
		ok = ReadFile(in, buffer.data(), (DWORD)buffer.size(), &got, nullptr) && got > 0 &&
			WriteFile(out, buffer.data(), got, &put, nullptr) && put == got;
		copied += got;
	}
	ok = ok && copied == size.QuadPart;
	int after = -1;
	if (ok)
	{
		// the same times as the recordings it copies: what is keyed on them (the training cache, the bot list) stays right
		SetFileTime(out, &info.ftCreationTime, &info.ftLastAccessTime, &info.ftLastWriteTime);
		FlushFileBuffers(out);
		after = FileExtents(out);
	}
	if (out != INVALID_HANDLE_VALUE)
		CloseHandle(out);
	CloseHandle(in);
	if (ok)
	{
		// Swapped in only if nothing wrote to the recordings meanwhile (named like BotFilesLock: the recorder's writes wait).
		HANDLE lock = CreateMutexW(nullptr, FALSE, L"Local\\BBCF_IM_BotFiles");
		if (lock)
			WaitForSingleObject(lock, 30000);
		WIN32_FILE_ATTRIBUTE_DATA now = {};
		ok = GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &now) && now.nFileSizeHigh == info.nFileSizeHigh &&
			now.nFileSizeLow == info.nFileSizeLow && CompareFileTime(&now.ftLastWriteTime, &info.ftLastWriteTime) == 0 &&
			MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
		if (lock)
		{
			ReleaseMutex(lock);
			CloseHandle(lock);
		}
	}
	if (!ok)
	{
		DeleteFileW(temp.c_str());
		LOG(1, "[BotData] %s: recordings in %d pieces on the disk, not rewritten (in use or changed)\n",
			utf16_to_utf8(botFolder.substr(botFolder.find_last_of(L"\\/") + 1)).c_str(), before);
		return false;
	}
	LOG(1, "[BotData] %s: recordings rewritten in one piece (%d pieces on the disk -> %d, %lld MB, %llu ms)\n",
		utf16_to_utf8(botFolder.substr(botFolder.find_last_of(L"\\/") + 1)).c_str(), before, after, size.QuadPart >> 20,
		GetTickCount64() - started);
	return true;
}

int OldestRecordingVersion(const std::wstring& botFolder)
{
	int oldest = 0;
	ForEachSegment(botFolder + L"\\frames.bin", [&oldest](const SegmentHeader& h) {
		if (h.filename[31] != kAugmentMark && (oldest == 0 || h.version < oldest))
			oldest = h.version;
		return true;
	});
	return oldest;
}

int ModelVersion(const std::wstring& botFolder)
{
	FILE* f = nullptr;
	if (_wfopen_s(&f, (botFolder + L"\\model.bin").c_str(), L"rb") != 0 || !f)
		return 0;
	uint32_t head[2] = {};
	const bool ok = fread(head, sizeof(uint32_t), 2, f) == 2 && head[0] == 0x4E4E4242;   // "BBNN" (BotNet)
	fclose(f);
	return ok ? (int)head[1] : 0;
}

int ReplayDate(const char* filename)
{
	char name[33] = {};
	strncpy_s(name, filename, 32);
	FILE* f = nullptr;
	const std::wstring path = ReplayDb::CachePath(name);
	if (path.empty() || _wfopen_s(&f, path.c_str(), L"rb") != 0 || !f)
	{
		// or the one-time archive of the database (ReplayDb's ReadArchived)
		f = nullptr;
		const std::string n = name;
		if (path.empty() || n.size() < 2 || _wfopen_s(&f, GamePathW(L"BBCF_IM\\ReplayAI\\Archive\\raw\\" + utf8_to_utf16(n.substr(0, 2)) + L"\\" + utf8_to_utf16(n)).c_str(), L"rb") != 0 || !f)
			return 0;
	}
	int32_t ymd[3] = {};   // the replay header's first date: year, month, day (ReplayFile.h, 0x20)
	const bool ok = fseek(f, 0x20, SEEK_SET) == 0 && fread(ymd, 4, 3, f) == 3;
	fclose(f);
	return ok && ymd[0] >= 2015 && ymd[0] < 2100 && ymd[1] >= 1 && ymd[1] <= 12 && ymd[2] >= 1 && ymd[2] <= 31
		? ymd[0] * 10000 + ymd[1] * 100 + ymd[2] : 0;
}

int FillReplayDates(const std::wstring& botFolder)
{
	const std::wstring path = botFolder + L"\\dates.tsv";
	std::map<std::string, int> dates;
	{
		FILE* d = nullptr;
		if (_wfopen_s(&d, path.c_str(), L"rb") == 0 && d)
		{
			char line[96];
			while (fgets(line, sizeof(line), d))
			{
				char name[40] = {};
				int ymd = 0;
				if (sscanf_s(line, "%39s %d", name, (unsigned)sizeof(name), &ymd) == 2 && ymd > 0)
					dates[name] = ymd;
			}
			fclose(d);
		}
	}
	int added = 0, undated = 0;
	ForEachSegment(botFolder + L"\\frames.bin", [&](const SegmentHeader& sh) {
		if (sh.filename[31] == kAugmentMark)
			return true;   // not a replay
		const std::string name(sh.filename, strnlen(sh.filename, 31));
		if (name.empty() || dates.count(name))
			return true;
		if (const int ymd = ReplayDate(sh.filename))
		{
			dates[name] = ymd;
			++added;
		}
		else
			++undated;
		return true;
	});
	if (added > 0)
	{
		const std::wstring partial = path + L".part";
		FILE* d = nullptr;
		bool ok = _wfopen_s(&d, partial.c_str(), L"wb") == 0 && d;
		if (ok)
		{
			for (const auto& e : dates)
				ok = fprintf(d, "%s\t%d\n", e.first.c_str(), e.second) > 0 && ok;
			ok = fclose(d) == 0 && ok;
		}
		if (!ok || !MoveFileExW(partial.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
			DeleteFileW(partial.c_str());
	}
	LOG(1, "[BotRecorder] replay dates: %d added, %zu known, %d unknown\n", added, dates.size(), undated);
	return undated;
}

std::wstring ReadCustom(uint64_t steamId, int character, const wchar_t* key)
{
	wchar_t buf[512];
	GetPrivateProfileStringW(L"Bot", key, L"", buf, 512, (BotFolder(steamId, character) + L"\\custom.ini").c_str());
	return buf;
}

void WriteCustom(uint64_t steamId, int character, const wchar_t* key, const std::wstring& value)
{
	const std::wstring folder = BotFolder(steamId, character);
	SHCreateDirectoryExW(nullptr, folder.c_str(), nullptr);
	// A UTF-16 file (the byte order mark makes the profile functions keep it so): titles are
	// in any language.
	if (GetFileAttributesW((folder + L"\\custom.ini").c_str()) == INVALID_FILE_ATTRIBUTES)
	{
		FILE* f = nullptr;
		if (_wfopen_s(&f, (folder + L"\\custom.ini").c_str(), L"wb") == 0 && f)
		{
			fwrite("\xFF\xFE", 1, 2, f);
			fclose(f);
		}
	}
	WritePrivateProfileStringW(L"Bot", key, value.c_str(), (folder + L"\\custom.ini").c_str());
}

std::wstring BotFolder(uint64_t steamId, int character)
{
	if (IsPool(steamId))
	{
		wchar_t shard[2] = { L"0123456789abcdef"[character & 15], 0 };
		return GamePathW(std::wstring(L"BBCF_IM\\ReplayAI\\Pool\\") + shard);
	}
	const int variant = VariantOf(steamId);
	return GamePathW(L"BBCF_IM\\ReplayAI\\Bots\\" + std::to_wstring(RealSteam(steamId)) + L"_" + std::to_wstring(character) +
		(variant ? L"_v" + std::to_wstring(variant) : L""));
}

std::string BotIniName(const std::wstring& botFolder, const char* fallback)
{
	FILE* f = nullptr;
	if (_wfopen_s(&f, (botFolder + L"\\bot.ini").c_str(), L"rb") != 0 || !f)
		return fallback;
	std::string ini;
	char chunk[4096];
	size_t n;
	while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0)
		ini.append(chunk, n);
	fclose(f);
	if (ini.compare(0, 3, "\xEF\xBB\xBF") == 0)
		ini.erase(0, 3);
	ini.insert(0, "\n");
	const size_t at = ini.find("\nName=");
	if (at == std::string::npos)
		return fallback;
	const size_t start = at + 6, end = ini.find_first_of("\r\n", start);
	return ini.substr(start, end == std::string::npos ? std::string::npos : end - start);
}
}

namespace BotData
{
namespace
{
	int16_t Pos16(int v)
	{
		v /= 100;
		return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
	}

	// Which of the two players an entity belongs to (0 = self, 1 = opp), following the owner
	// chain; -1 for neither.
	int RootOf(const CharData* e, const CharData* selfChar, const CharData* oppChar)
	{
		for (int hops = 0; e && hops < 8; ++hops)
		{
			if (e == selfChar) return 0;
			if (e == oppChar) return 1;
			if (e->ownerEntity == e) return -1;
			e = e->ownerEntity;
		}
		return -1;
	}
}

namespace
{
	// The game's "is my Astral Heat available" (BBScript condition 0x304A), 0 when it cannot be asked.
	int AstralAvailable(const CharData* c)
	{
		typedef int(__fastcall* AstralFn)(const CharData*);
		__try
		{
			return ((AstralFn)(GetBbcfBaseAdress() + 0x001C2400))(c) & 0xFF;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return 0;
		}
	}
}

void CaptureMech(FrameMech& mech, const CharData* selfChar, const CharData* oppChar)
{
	memset(&mech, 0, sizeof(mech));
	auto clamp16 = [](int v) { return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); };
	const CharData* sides[2] = { selfChar, oppChar };
	for (int s = 0; s < 2; ++s)
	{
		const char* root = (const char*)sides[s];
		if (!root)
			continue;
		int16_t* out = mech.value + s * kMechPerSide;
		__try
		{
			for (int n = 0; n < kMechGauges; ++n)
			{
				const int32_t* entry = (const int32_t*)(root + 0x200FC + n * 0x24);
				if (entry[0] != 0 && entry[3] > 0)
					out[n] = clamp16((int)((long long)entry[4] * 1000 / entry[3]));
			}
			for (int n = 0; n < kMechRoot; ++n)
				out[kMechGauges + n] = clamp16(*(const int32_t*)(root + 0x1E9C0 + n * 4));
			for (int n = 0; n < kMechKeep; ++n)
				out[kMechGauges + kMechRoot + n] = clamp16(*(const int32_t*)(root + 0x1A0 + n * 4));
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
		}
	}
}

void CaptureVictim(FrameVictim& out, const CharData* selfChar, const CharData* oppChar)
{
	memset(&out, 0, sizeof(out));
	auto clamp16 = [](long long v) { return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); };
	const CharData* sides[2] = { selfChar, oppChar };
	for (int s = 0; s < 2; ++s)
	{
		const char* root = (const char*)sides[s];
		if (!root)
			continue;
		int16_t* v = out.value + s * kVictimPerSide;
		__try
		{
			auto at = [root](int offset) { return *(const int32_t*)(root + offset); };
			v[0] = clamp16(at(0x2178));
			v[1] = clamp16(at(0x2190));
			v[2] = clamp16(at(0x2188) / 100);
			v[3] = clamp16(at(0x218C) / 100);
			v[4] = clamp16(at(0x2180));
			v[5] = clamp16(at(0x2184));
			const uint32_t flags = (uint32_t)at(0x15C), state = (uint32_t)at(0x225C);
			v[6] = (int16_t)(((flags & 0x200) ? 1 : 0) | ((flags & 0x40) ? 2 : 0) | ((state & 4) ? 4 : 0));
			for (int n = 0; n < 8; ++n)
				v[8 + n] = clamp16(at(0x180 + n * 4));
			for (int n = 0; n < 3; ++n)
				v[16 + n] = clamp16(at(0x200FC + n * 0x24 + 16) / 100);   // as CaptureMech's entry[4]
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
		}
	}
}

bool LoadMechRange(const std::wstring& botFolder, MechRange& range)
{
	range = MechRange();
	FILE* f = nullptr;
	if (_wfopen_s(&f, (botFolder + L"\\mech.bin").c_str(), L"rb") != 0 || !f)
		return false;
	MechRange read;
	const bool ok = fread(&read, sizeof(read), 1, f) == 1 && read.magic == MechRange().magic;
	fclose(f);
	if (ok)
		range = read;
	return ok;
}

uint8_t SideFlags(const CharData* c)
{
	if (!c)
		return 0;
	const int hit = *(const int*)((const char*)c + 0x98C);
	const uint32_t state = *(const uint32_t*)((const char*)c + 0x260);
	uint8_t flags = (uint8_t)((c->position_y > 0 ? 1 : 0) | ((hit >= 0 && hit <= 2 ? hit : 0) << 1) | ((state & 0x400) ? 8 : 0));
	const char* const scene = GetBbcfBaseAdress() + ADDR_BattleSceneSingleton;
	const int side = *(const int*)((const char*)c + 0x30);
	if (side == 0 || side == 1)
	{
		const int needed = *(const int32_t*)(scene + 0x62B80);
		const int wins = *(const int32_t*)(scene + 0x62B88 + side * 4);
		if (wins >= 0 && needed >= 1 && needed <= 9)
		{
			flags |= (uint8_t)((wins > 3 ? 3 : wins) << 4);
			if (wins + 1 >= needed)
				flags |= 0x40;
		}
		if (AstralAvailable(c))
			flags |= 0x80;
	}
	return flags;
}

void CaptureExt(FrameExt& ext, const CharData* selfChar, const CharData* oppChar,
	std::unordered_map<uint32_t, std::string>* names)
{
	memset(&ext, 0, sizeof(ext));
	ext.timer = g_gameVals.pMatchTimer ? (int16_t)*g_gameVals.pMatchTimer : 0;
	if (!g_gameVals.pEntityList || !selfChar || !oppChar)
		return;
	struct Found { const CharData* e; int key; };
	Found self[16], opp[16];
	int ns = 0, no = 0;
	for (int i = 2; i < g_gameVals.entityCount; ++i)
	{
		const CharData* e = (const CharData*)g_gameVals.pEntityList[i];
		if (!e || e->unknownStatus1 != 1 || !e->pJonbEntryBegin)
			continue;
		const int root = RootOf(e, selfChar, oppChar);
		if (root < 0)
			continue;
		const bool own = root == 0;
		const CharData* target = own ? oppChar : selfChar;
		const bool live = e->hitboxCount > 0 && (e->bitflags_for_curr_state_properties_or_smth & (0x400 | 0x200)) == 0;
		const int key = (live ? 0 : 0x40000000) + (abs(e->position_x - target->position_x) / 100 & 0x3FFFFFFF);
		if (own) { ++ext.selfHelperCount; if (ns < 16) self[ns++] = { e, key }; }
		else { ++ext.oppHelperCount; if (no < 16) opp[no++] = { e, key }; }
	}
	auto keep = [names](Found* list, int n, Helper* out, int max) {
		std::sort(list, list + n, [](const Found& a, const Found& b) { return a.key < b.key; });
		for (int k = 0; k < n && k < max; ++k)
		{
			const CharData* e = list[k].e;
			out[k].action = HashAction(e->currentAction);
			out[k].x = Pos16(e->position_x);
			out[k].y = Pos16(e->position_y);
			out[k].flags = (uint8_t)((list[k].key < 0x40000000 ? 1 : 0) | (e->facingLeft ? 2 : 0));
			if (names && names->find(out[k].action) == names->end())
				names->emplace(out[k].action, std::string(e->currentAction, strnlen(e->currentAction, 32)));
		}
	};
	keep(self, ns, ext.self, kSelfHelpers);
	keep(opp, no, ext.opp, kOppHelpers);
}

void CaptureCombo(FrameComboPacked& out, const CharData* selfChar, const CharData* oppChar)
{
	memset(&out, 0, sizeof(out));
	auto clamp16 = [](int v) { return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); };
	if (selfChar)
	{
		out.selfTime = clamp16(selfChar->comboTime);
		out.selfProration = clamp16(selfChar->comboProration);
		out.selfHits = (uint8_t)(selfChar->hitCount < 0 ? 0 : selfChar->hitCount > 255 ? 255 : selfChar->hitCount);
	}
	if (oppChar)
	{
		out.oppTime = clamp16(oppChar->comboTime);
		out.oppProration = clamp16(oppChar->comboProration);
		out.oppHits = (uint8_t)(oppChar->hitCount < 0 ? 0 : oppChar->hitCount > 255 ? 255 : oppChar->hitCount);
	}
}

bool IsEffect(uint32_t actionHash)
{
	return std::binary_search(std::begin(kEffectHashes), std::end(kEffectHashes), actionHash);
}

void ObjectTracker::Reset()
{
	m_count = 0;
	m_tick = 0;
}

int ObjectSlots(int charIndex)
{
	// Ragna Jin Noel Rachel Taokaka Tager Litchi Arakune Bang Carl Hakumen Nu Tsubaki Hazama Mu Makoto
	// Valkenhayn Platinum Relius Izayoi Amane Bullet Azrael Kagura Kokonoe Terumi Celica Lambda Hibiki
	// Nine Naoto Izanami Susanoo Es Mai Jubei (see BotData.h)
	static const uint8_t kSlots[36] = { 1, 2, 6, 8, 8, 8, 2, 5, 3, 2, 1, 6, 7, 4, 7, 2, 1, 5, 2, 6, 2, 1, 1, 1, 8, 4, 2, 7, 1, 4, 1, 5, 1, 1, 1, 2 };
	return charIndex >= 0 && charIndex < 36 ? kSlots[charIndex] : kObjects;
}

void ObjectTracker::Capture(FrameObj& out, const CharData* selfChar, const CharData* oppChar,
	std::unordered_map<uint32_t, std::string>* names, FrameObjMore* more, int keepAll)
{
	memset(&out, 0, sizeof(out));
	if (more)
		memset(more, 0, sizeof(*more));
	++m_tick;
	if (!g_gameVals.pEntityList || !selfChar || !oppChar)
	{
		m_count = 0;
		return;
	}
	struct Found { const CharData* e; int tier; int key; int age; int hp; };
	Found sides[2][32];
	int n[2] = {};
	Seen next[96];
	int nextCount = 0;
	for (int i = 2; i < g_gameVals.entityCount; ++i)
	{
		const CharData* e = (const CharData*)g_gameVals.pEntityList[i];
		if (!e || e->unknownStatus1 != 1 || !e->pJonbEntryBegin)
			continue;
		const int root = RootOf(e, selfChar, oppChar);
		// Sparks, auras, trails: nothing a player plays around, and a quarter of a recording's size.
		if (root < 0 || IsEffect(HashAction(e->currentAction)))
			continue;
		// The same object as on the tick before: it keeps the frame it appeared on.
		int first = m_tick, maxHp = 0;
		bool puppet = false;
		for (int k = 0; k < m_count; ++k)
			if (m_seen[k].entity == e && m_seen[k].last == m_tick - 1)
			{
				first = m_seen[k].first;
				maxHp = m_seen[k].maxHp;
				puppet = m_seen[k].puppet;
				break;
			}
		// The character's puppet (BotCharRules): known by its actions' names, and once it is
		// it stays so while it lives (a frame without a hurtbox does not demote it).
		if (!puppet)
		{
			const CharData* owner = root == 0 ? selfChar : oppChar;
			const CharRule* rule = RuleFor(owner->charIndex);
			puppet = rule && IsPuppetName(rule, e->currentAction) && (!rule->puppetHasHurtbox || e->hurtboxCount > 0);
		}
		const int hpNow = e->currentHP > 0 && e->currentHP < 100000 ? e->currentHP : 0;
		maxHp = (std::max)(maxHp, hpNow);
		if (nextCount < 96)
			next[nextCount++] = { e, first, m_tick, maxHp, puppet };
		if (n[root] >= 32)
			continue;
		// What matters to play first: an object that can be hit (a puppet, a summon, a graviton)
		// or one that has stayed out longer than an effect does (a trap, a stock marker, a set
		// object). The object census (the Ghost Bots development notes) found visual effects living under 60
		// frames, the objects players build their play on 100 to 3000; life says nothing
		// (every object reads 10000).
		const int age = m_tick - first;
		const bool body = e->hurtboxCount > 0 || age > kLastingObject;
		Found& f = sides[root][n[root]++];
		f.e = e;
		// (Live hitboxes had a tier of their own before effects were left out; a projectile whose
		// hitbox comes and goes then changed slots with it.)
		f.tier = puppet ? -1 : body ? 0 : 1;   // the puppet always first: slot 0 while it is out
		// Oldest first in every tier: an object keeps its slot while it lives. (Nearest first, as
		// the live hitboxes were ordered at first, swapped projectiles between slots every frame,
		// and every swap broke the frame-to-frame packing of a recording.)
		f.key = -age;
		f.age = age;
		// Life only for an object that has its own (a puppet: Nirvana 5000); every other object
		// reads the generic 10000 (object census), which says nothing and costs space.
		f.hp = maxHp > 0 && maxHp != 10000 ? hpNow * 255 / maxHp : 0;
	}
	memcpy(m_seen, next, nextCount * sizeof(Seen));
	m_count = nextCount;
	m_lastCount[0] = n[0];
	m_lastCount[1] = n[1];
	for (int side = 0; side < 2; ++side)
	{
		Found* list = sides[side];
		std::sort(list, list + n[side], [](const Found& a, const Found& b) { return a.tier != b.tier ? a.tier < b.tier : a.key < b.key; });
		Obj* slots = side == 0 ? out.self : out.opp;
		const CharData* owner = side == 0 ? selfChar : oppChar;
		const int keep = (std::min)(keepAll > 0 ? keepAll : ObjectSlots(owner->charIndex), more ? kObjectsMax : kObjects);
		Obj* moreSlots = more ? (side == 0 ? more->self : more->opp) : nullptr;
		for (int k = 0; k < n[side] && k < keep; ++k)
		{
			const CharData* e = list[k].e;
			Obj& o = k < kObjects ? slots[k] : moreSlots[k - kObjects];
			o.action = HashAction(e->currentAction);
			// whole pixels (Pos16 keeps tenths): everything that reads them works in 10 px steps
			o.x = (int16_t)(Pos16(e->position_x) / 10 * 10);
			o.y = (int16_t)(Pos16(e->position_y) / 10 * 10);
			o.age = (uint16_t)(std::min)(list[k].age, 65535);
			o.hp = (uint8_t)(std::min)((std::max)(list[k].hp, 0), 255);
			const bool live = e->hitboxCount > 0 && (e->bitflags_for_curr_state_properties_or_smth & (0x400 | 0x200)) == 0;
			o.flags = (uint8_t)((live ? Obj_Hitbox : 0) | (e->hurtboxCount > 0 ? Obj_Hurtbox : 0) | (e->facingLeft ? Obj_FacingLeft : 0));
			if (names && names->find(o.action) == names->end())
				names->emplace(o.action, std::string(e->currentAction, strnlen(e->currentAction, 32)));
		}
	}
}
}

namespace BotRecorder
{
namespace
{
	bool g_active = false;
	Target g_target;
	std::vector<BotData::Frame> g_frames;
	std::vector<BotData::FrameExt> g_ext;   // parallel to g_frames
	std::vector<BotData::FrameMech> g_mech; // parallel to g_frames
	std::vector<BotData::FrameObj> g_obj;   // parallel to g_frames
	std::vector<BotData::FrameComboPacked> g_combo;   // parallel to g_frames
	std::vector<BotData::FrameVictim> g_victim;       // parallel to g_frames (version 7)
	std::vector<BotData::FrameObjMore> g_objMore;     // parallel to g_frames (version 8)
	BotData::ObjectTracker g_objects;
	std::unordered_map<uint32_t, std::string> g_newActions;
	char* g_base = nullptr;

	void FillSide(BotData::SideState& s, const CharData* c)
	{
		memset(&s, 0, sizeof(s));
		if (!c)
			return;
		s.x = c->position_x;
		s.y = c->position_y;
		s.action = BotData::HashAction(c->currentAction);
		s.actionTime = (int16_t)c->actionTimeNoHitstop;
		s.hitstun = (int16_t)c->hitstun;
		s.blockstun = (int16_t)c->blockstun;
		s.hitstop = (int16_t)c->hitstop;
		s.hp = c->currentHP;
		s.heat = c->heatMeter;
		s.barrier = c->barrier;
		s.overdrive = c->overdriveMeter;
		// The Overdrive time left, at its real place (+0x1C0): CharData::overdriveTimeleft is not
		// there in our header's layout (its offset comment is wrong), so every recording before
		// 2026-11-24 holds 0. Measured ([OdScan]): it reaches overdriveMaxtime a few frames into
		// the Overdrive, goes down once a frame (pausing in freezes) and is 0 on the frame it ends.
		s.overdriveTime = (int16_t)(std::min)(32767, *(const int32_t*)((const char*)c + 0x1C0));
		s.facingLeft = c->facingLeft ? 1 : 0;
		s.flags = BotData::SideFlags(c);
		if (g_newActions.find(s.action) == g_newActions.end())
			g_newActions.emplace(s.action, std::string(c->currentAction, strnlen(c->currentAction, 32)));
	}

#ifdef BBCF_DEV_TOOLS
	// Object census (dev): with BBCF_IM\ReplayAI\census.on present when a recording starts, every
	// object each character puts on screen while replays are recorded is counted (by the name it
	// had when it appeared): how long it lives, how often it has hurtboxes / hitboxes / life, and
	// the names it goes through. Written to BBCF_IM\ReplayAI\census_<pid>.tsv after each replay.
	// Which objects matter to a character's play is read from it (the Ghost Bots development notes, recording v5).
	struct CensusObj
	{
		int character = -1;
		std::string spawn;
		uint32_t lastAction = 0;
		int first = 0, last = 0, hurt = 0, hit = 0, maxHp = 0, actions = 0;
	};
	struct CensusStat
	{
		int objects = 0;
		long long frames = 0, hurt = 0, hit = 0;
		int maxLife = 0, maxHp = 0, maxActions = 0, maxAlive = 0;
	};
	bool g_census = false;
	int g_censusTick = 0;
	std::unordered_map<const CharData*, CensusObj> g_censusLive;
	std::map<std::pair<int, std::string>, CensusStat> g_censusStats;
	std::map<std::pair<int, std::string>, std::set<std::string>> g_censusNames;

	void CensusClose(const CensusObj& o)
	{
		CensusStat& st = g_censusStats[{ o.character, o.spawn }];
		++st.objects;
		const int life = o.last - o.first + 1;
		st.frames += life;
		st.hurt += o.hurt;
		st.hit += o.hit;
		st.maxLife = (std::max)(st.maxLife, life);
		st.maxHp = (std::max)(st.maxHp, o.maxHp);
		st.maxActions = (std::max)(st.maxActions, o.actions);
	}

	void CensusTick(const CharData* p1, const CharData* p2)
	{
		++g_censusTick;
		std::map<std::pair<int, std::string>, int> alive;
		for (int i = 2; i < g_gameVals.entityCount; ++i)
		{
			const CharData* e = (const CharData*)g_gameVals.pEntityList[i];
			if (!e || e->unknownStatus1 != 1 || !e->pJonbEntryBegin)
				continue;
			const int root = BotData::RootOf(e, p1, p2);
			if (root < 0)
				continue;
			const CharData* owner = root == 0 ? p1 : p2;
			const uint32_t action = BotData::HashAction(e->currentAction);
			auto it = g_censusLive.find(e);
			if (it != g_censusLive.end() && (it->second.last != g_censusTick - 1 || it->second.character != owner->charIndex))
			{
				CensusClose(it->second);
				g_censusLive.erase(it);
				it = g_censusLive.end();
			}
			if (it == g_censusLive.end())
			{
				CensusObj o;
				o.character = owner->charIndex;
				o.spawn.assign(e->currentAction, strnlen(e->currentAction, 32));
				o.first = g_censusTick;
				it = g_censusLive.emplace(e, o).first;
			}
			CensusObj& o = it->second;
			o.last = g_censusTick;
			if (e->hurtboxCount > 0) ++o.hurt;
			if (e->hitboxCount > 0) ++o.hit;
			o.maxHp = (std::max)(o.maxHp, (int)e->currentHP);
			if (action != o.lastAction)
			{
				o.lastAction = action;
				++o.actions;
				auto& names = g_censusNames[{ o.character, o.spawn }];
				if (names.size() < 12)
					names.emplace(e->currentAction, strnlen(e->currentAction, 32));
			}
			++alive[{ o.character, o.spawn }];
		}
		for (auto it = g_censusLive.begin(); it != g_censusLive.end();)
		{
			if (it->second.last != g_censusTick)
			{
				CensusClose(it->second);
				it = g_censusLive.erase(it);
			}
			else
				++it;
		}
		for (const auto& a : alive)
		{
			CensusStat& st = g_censusStats[a.first];
			st.maxAlive = (std::max)(st.maxAlive, a.second);
		}
	}

	void CensusWrite()
	{
		for (const auto& o : g_censusLive)
			CensusClose(o.second);
		g_censusLive.clear();
		wchar_t name[64];
		swprintf_s(name, L"BBCF_IM\\ReplayAI\\census_%lu.tsv", GetCurrentProcessId());
		FILE* f = nullptr;
		if (_wfopen_s(&f, GamePathW(name).c_str(), L"wb") != 0 || !f)
			return;
		fprintf(f, "char\tspawn\tobjects\tframes\tmax_life\thurt_frames\thit_frames\tmax_hp\tmax_actions\tmax_alive\tnames\n");
		for (const auto& e : g_censusStats)
		{
			const CensusStat& st = e.second;
			std::string names;
			for (const std::string& n : g_censusNames[e.first])
				names += (names.empty() ? "" : ",") + n;
			fprintf(f, "%d\t%s\t%d\t%lld\t%d\t%lld\t%lld\t%d\t%d\t%d\t%s\n", e.first.first, e.first.second.c_str(), st.objects, st.frames,
				st.maxLife, st.hurt, st.hit, st.maxHp, st.maxActions, st.maxAlive, names.c_str());
		}
		fclose(f);
	}
#endif

	uint16_t InputWord(int side)
	{
		return *(const uint16_t*)(g_base + ADDR_BattleSceneSingleton + OFFSET_BattleScene_InputSides + side * BATTLE_INPUT_SIDE_STRIDE);
	}

	// Several copies of the game may build one bot (BotFarm): its files are written by one
	// copy at a time.
	struct BotFilesLock
	{
		HANDLE mutex;
		BotFilesLock() : mutex(CreateMutexW(nullptr, FALSE, L"Local\\BBCF_IM_BotFiles"))
		{
			if (mutex)
				WaitForSingleObject(mutex, 30000);
		}
		~BotFilesLock()
		{
			if (mutex)
			{
				ReleaseMutex(mutex);
				CloseHandle(mutex);
			}
		}
	};

	std::set<std::string> ReadLines(const std::wstring& path)
	{
		std::set<std::string> lines;
		FILE* f = nullptr;
		if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f)
			return lines;
		char buf[512];
		while (fgets(buf, sizeof(buf), f))
		{
			size_t n = strlen(buf);
			while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
				buf[--n] = 0;
			if (n)
				lines.insert(buf);
		}
		fclose(f);
		return lines;
	}

	// A replay is added to frames.bin, then listed in replays.txt (what a build that stopped skips
	// when it goes on: AlreadyTried). The game closed or crashed between the two left a recording
	// no list had, recorded again next time: the replay twice in the bot. Cut short in the write,
	// a part of one, and the next replay written after it unreadable with every one after it
	// (each header says where the next one starts). frames.bin.end holds the size frames.bin had
	// when its last replay was listed; what is past it before the next one is written, a replay
	// not listed or not all there, goes.
	std::wstring EndMarkPath(const std::wstring& folder) { return folder + L"\\frames.bin.end"; }

	void WriteEndMark(const std::wstring& folder, unsigned long long size)
	{
		FILE* f = nullptr;
		if (_wfopen_s(&f, EndMarkPath(folder).c_str(), L"wb") == 0 && f)
		{
			fprintf(f, "%llu\n", size);
			fclose(f);
		}
	}

	// Where frames.bin's whole, listed replays end, from `from` (its size when the last replay was
	// listed) on; `size` when what is past it is not a replay at all (another writer, an older mark).
	unsigned long long ListedEnd(HANDLE file, unsigned long long from, unsigned long long size, const std::wstring& folder)
	{
		const std::set<std::string> listed = ReadLines(folder + L"\\replays.txt");
		auto isListed = [&listed](const BotData::SegmentHeader& h) {
			if (h.filename[31] == BotData::kAugmentMark)
				return true;   // not a recording (replayai_subset.py): never listed
			const std::string name(h.filename, strnlen(h.filename, 31));
			if (listed.count(name))
				return true;
			if (name.size() == 31)   // a longer name, cut to fit
				for (const std::string& line : listed)
					if (line.compare(0, name.size(), name) == 0)
						return true;
			return false;
		};
		unsigned long long at = from, keepTo = from;
		while (at < size)
		{
			BotData::SegmentHeader h = {};
			LARGE_INTEGER to;
			to.QuadPart = (LONGLONG)at;
			DWORD got = 0;
			if (!SetFilePointerEx(file, to, nullptr, FILE_BEGIN) || !ReadFile(file, &h, sizeof(h), &got, nullptr))
				return size;
			if (got < sizeof(h))
				break;   // a header cut short
			if (h.magic != BotData::kSegmentMagic)
				return size;
			const unsigned long long next = at + sizeof(h) + h.compressedSize;
			if (next > size)
				break;   // a replay cut short
			at = next;
			if (isListed(h))
				keepTo = at;
		}
		return keepTo;
	}

	// The replay into frames.bin in one write: ended part way (the process stopped), a write of
	// the CRT's buffer and then the rest could leave half of it.
	bool AppendSegment(const std::wstring& folder, const BotData::SegmentHeader& h, const unsigned char* data, size_t size,
		unsigned long long& newSize)
	{
		const std::wstring path = folder + L"\\frames.bin";
		HANDLE file = INVALID_HANDLE_VALUE;
		for (int attempt = 0; attempt < 40 && file == INVALID_HANDLE_VALUE; ++attempt)
		{
			file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
				nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (file == INVALID_HANDLE_VALUE)
				Sleep(25);
		}
		if (file == INVALID_HANDLE_VALUE)
		{
			LOG(1, "[BotRecorder] cannot open frames.bin (error %lu)\n", GetLastError());
			return false;
		}
		LARGE_INTEGER length = {};
		GetFileSizeEx(file, &length);
		unsigned long long end = 0;
		FILE* f = nullptr;
		if ((unsigned long long)length.QuadPart > 0 && _wfopen_s(&f, EndMarkPath(folder).c_str(), L"rb") == 0 && f)
		{
			if (fscanf_s(f, "%llu", &end) == 1 && end < (unsigned long long)length.QuadPart)
			{
				const unsigned long long keep = ListedEnd(file, end, length.QuadPart, folder);
				LARGE_INTEGER to;
				to.QuadPart = (LONGLONG)keep;
				if (keep < (unsigned long long)length.QuadPart && SetFilePointerEx(file, to, nullptr, FILE_BEGIN) && SetEndOfFile(file))
				{
					LOG(1, "[BotRecorder] frames.bin: %llu bytes after its last listed replay dropped (a replay the game stopped in "
						"the middle of writing, or never listed): recorded again instead\n", (unsigned long long)length.QuadPart - keep);
					length.QuadPart = (LONGLONG)keep;
				}
			}
			fclose(f);
		}
		std::vector<unsigned char> whole(sizeof(h) + size);
		memcpy(whole.data(), &h, sizeof(h));
		memcpy(whole.data() + sizeof(h), data, size);
		LARGE_INTEGER zero = {};
		DWORD wrote = 0;
		const bool ok = SetFilePointerEx(file, zero, nullptr, FILE_END) && WriteFile(file, whole.data(), (DWORD)whole.size(), &wrote, nullptr) &&
			wrote == whole.size();
		newSize = (unsigned long long)length.QuadPart + (ok ? whole.size() : 0);
		CloseHandle(file);
		return ok;
	}

	// bot.ini counts, recomputed from frames.bin so the file is always the truth.
	void WriteBotIni(const std::wstring& folder)
	{
		int replays = 0;
		long long frames = 0;
		int perOpponent[40] = {};
		int perColour[PaletteSlots::kMaxCount] = {};
		int oldest = 0;   // the oldest recording version in it (bot.ini Recording: the bot list shows it)
		FILE* f = nullptr;
		if (_wfopen_s(&f, (folder + L"\\frames.bin").c_str(), L"rb") == 0 && f)
		{
			BotData::SegmentHeader h;
			while (fread(&h, sizeof(h), 1, f) == 1 && h.magic == BotData::kSegmentMagic)
			{
				if (h.filename[31] != BotData::kAugmentMark && (oldest == 0 || h.version < oldest))
					oldest = h.version;
				++replays;
				frames += h.frameCount;
				if (h.oppChar < 40)
					++perOpponent[h.oppChar];
				if (h.colour >= 1 && h.colour <= PaletteSlots::kMaxCount)
					++perColour[h.colour - 1];
				if (fseek(f, h.compressedSize, SEEK_CUR) != 0)
					break;
			}
			fclose(f);
		}
		if (_wfopen_s(&f, (folder + L"\\bot.ini").c_str(), L"wb") != 0 || !f)
			return;
		// Opponents = "<character>:<replays>,..." : everything a bot list shows is in this file,
		// so listing bots never has to open their recordings.
		std::string opponents;
		for (int c = 0; c < 40; ++c)
			if (perOpponent[c] > 0)
				opponents += (opponents.empty() ? "" : ",") + std::to_string(c) + ":" + std::to_string(perOpponent[c]);
		// Colour = the one the player used most (-1 when no recording says).
		int colour = -1, most = 0;
		for (int c = 0; c < PaletteSlots::kMaxCount; ++c)
			if (perColour[c] > most)
			{
				most = perColour[c];
				colour = c;
			}
		fprintf(f, "[Bot]\nVersion=1\nName=%s\nSteamId=%llu\nCharacter=%d\nCharacterName=%s\nReplays=%d\nFrames=%lld\nOpponents=%s\nColour=%d\nRecording=%d\n",
			g_target.playerName.c_str(), (unsigned long long)BotData::RealSteam(g_target.steamId), g_target.character,
			getCharacterNameByIndexA(g_target.character).c_str(), replays, frames, opponents.c_str(), colour, oldest);
		fclose(f);
	}
}

void Begin(const Target& target)
{
	g_base = GetBbcfBaseAdress();
	g_target = target;
	g_frames.clear();
	g_frames.reserve(8000);
	g_ext.clear();
	g_ext.reserve(8000);
	g_mech.clear();
	g_mech.reserve(8000);
	g_obj.clear();
	g_obj.reserve(8000);
	g_combo.clear();
	g_victim.clear();
	g_objMore.clear();
	g_combo.reserve(8000);
	g_victim.clear();
	g_victim.reserve(8000);
	g_objMore.clear();
	g_objMore.reserve(8000);
	g_objects.Reset();
	g_newActions.clear();
	g_active = g_base != nullptr;
#ifdef BBCF_DEV_TOOLS
	g_census = GetFileAttributesW(GamePathW(L"BBCF_IM\\ReplayAI\\census.on").c_str()) != INVALID_FILE_ATTRIBUTES;
	g_censusLive.clear();
#endif
	LOG(1, "[BotRecorder] begin %s: steam %llu char %d as P%d vs char %d\n", target.filename.c_str(),
		(unsigned long long)target.steamId, target.character, target.selfSide + 1, target.oppChar);
}

void OnTick()
{
	if (!g_active || !g_gameVals.pMatchState || *g_gameVals.pMatchState != MatchState_Fight)
		return;
	if (g_interfaces.player1.IsCharDataNullPtr() || g_interfaces.player2.IsCharDataNullPtr())
		return;
	const CharData* sides[2] = { g_interfaces.player1.GetData(), g_interfaces.player2.GetData() };
	const int self = g_target.selfSide, opp = 1 - g_target.selfSide;
	BotData::Frame fr;
	fr.round = (uint16_t)*(const int*)(g_base + ADDR_BattleSceneSingleton + OFFSET_BattleScene_RoundNumber);
	fr.frame = (uint16_t)*(const int*)(g_base + ADDR_ReplayManagerSingleton + OFFSET_ReplayManager_PlaybackFrame);
	fr.selfInput = InputWord(self);
	fr.oppInput = InputWord(opp);
	FillSide(fr.self, sides[self]);
	FillSide(fr.opp, sides[opp]);
	g_frames.push_back(fr);
	BotData::FrameExt ext;
	BotData::CaptureExt(ext, sides[self], sides[opp], &g_newActions);
	g_ext.push_back(ext);
	BotData::FrameMech mech;
	BotData::CaptureMech(mech, sides[self], sides[opp]);
	g_mech.push_back(mech);
	BotData::FrameObj obj;
	BotData::FrameObjMore objMore;
	g_objects.Capture(obj, sides[self], sides[opp], &g_newActions, &objMore);
	g_objMore.push_back(objMore);
	g_obj.push_back(obj);
	BotData::FrameComboPacked combo;
	BotData::CaptureCombo(combo, sides[self], sides[opp]);
	g_combo.push_back(combo);
	BotData::FrameVictim victim;
	BotData::CaptureVictim(victim, sides[self], sides[opp]);
	victim.value[7] = (int16_t)g_objects.Count(0);
	victim.value[BotData::kVictimPerSide + 7] = (int16_t)g_objects.Count(1);
	g_victim.push_back(victim);
#ifdef BBCF_DEV_TOOLS
	if (g_census)
		CensusTick(sides[0], sides[1]);
#endif
}

int Finish()
{
	if (!g_active)
		return 0;
	g_active = false;
#ifdef BBCF_DEV_TOOLS
	if (g_census)
		CensusWrite();
#endif
	const int count = (int)g_frames.size();
	if (count == 0)
	{
		LOG(1, "[BotRecorder] %s: no fight frames, nothing written\n", g_target.filename.c_str());
		return 0;
	}

	const std::wstring folder = BotData::BotFolder(g_target.steamId, g_target.character);
	SHCreateDirectoryExW(nullptr, folder.c_str(), nullptr);

	// Body: every Frame, then every FrameExt, every FrameMech and every FrameObj, each stored by columns
	// (BotData::PackColumns), in one deflate stream.
	const size_t framesBytes = count * sizeof(BotData::Frame), extBytes = count * sizeof(BotData::FrameExt);
	const size_t mechBytes = count * sizeof(BotData::FrameMech), objBytes = count * sizeof(BotData::FrameObj);
	const size_t comboBytes = count * sizeof(BotData::FrameComboPacked), victimBytes = count * sizeof(BotData::FrameVictim);
	const size_t objMoreBytes = count * sizeof(BotData::FrameObjMore);
	std::vector<unsigned char> raw(framesBytes + extBytes + mechBytes + objBytes + comboBytes + victimBytes + objMoreBytes);
	BotData::PackColumns((const unsigned char*)g_frames.data(), count, sizeof(BotData::Frame), raw.data());
	BotData::PackColumns((const unsigned char*)g_ext.data(), count, sizeof(BotData::FrameExt), raw.data() + framesBytes);
	BotData::PackColumns((const unsigned char*)g_mech.data(), count, sizeof(BotData::FrameMech), raw.data() + framesBytes + extBytes);
	BotData::PackColumns((const unsigned char*)g_obj.data(), count, sizeof(BotData::FrameObj), raw.data() + framesBytes + extBytes + mechBytes);
	BotData::PackColumns((const unsigned char*)g_combo.data(), count, sizeof(BotData::FrameComboPacked),
		raw.data() + framesBytes + extBytes + mechBytes + objBytes);
	BotData::PackColumns((const unsigned char*)g_victim.data(), count, sizeof(BotData::FrameVictim),
		raw.data() + framesBytes + extBytes + mechBytes + objBytes + comboBytes);
	BotData::PackColumns((const unsigned char*)g_objMore.data(), count, sizeof(BotData::FrameObjMore),
		raw.data() + framesBytes + extBytes + mechBytes + objBytes + comboBytes + victimBytes);
	const mz_ulong rawSize = (mz_ulong)raw.size();
	mz_ulong packedSize = mz_compressBound(rawSize);
	std::vector<unsigned char> packed(packedSize);
	if (mz_compress2(packed.data(), &packedSize, raw.data(), rawSize, 9) != MZ_OK)
	{
		LOG(1, "[BotRecorder] %s: compression failed\n", g_target.filename.c_str());
		return 0;
	}

	const BotFilesLock filesLock;
	// The other copies of the game wait for the lock, but anything else reading the bot's files
	// (a progress counter, an antivirus scan, the search indexer) can hold one open for a moment:
	// a single failed open lost the line in replays.txt (the replay recorded but never counted,
	// 2026-11-20, 1 in 600 while a bench read the lists every 2 s) or the whole recording.
	auto openRetry = [](const std::wstring& path, const wchar_t* mode) {
		FILE* file = nullptr;
		for (int attempt = 0; attempt < 40; ++attempt)
		{
			if (_wfopen_s(&file, path.c_str(), mode) == 0 && file)
				return file;
			file = nullptr;
			Sleep(25);
		}
		return file;
	};
	BotData::SegmentHeader h = {};
	h.magic = BotData::kSegmentMagic;
	h.version = BotData::kSegmentVersion;
	h.selfSide = (uint8_t)g_target.selfSide;
	{
		// The colour the player picked in that match, from the replay file.
		const int colour = BotData::ReplayColour(g_target.filename.c_str(), g_target.selfSide);
		h.colour = colour >= 0 && colour < PaletteSlots::kMaxCount ? (uint8_t)(colour + 1) : 0;
		h.pad[0] = h.colour ? 1 : 0;   // the colour is the file's (older recordings: not to be trusted)
	}
	h.oppChar = (uint8_t)g_target.oppChar;
	h.pad[1] = g_target.selfChar >= 0 ? (uint8_t)(g_target.selfChar + 1) : 0;
	h.frameCount = (uint32_t)count;
	h.compressedSize = (uint32_t)packedSize;
	h.winner = (int8_t)g_target.winner;
	strncpy_s(h.filename, g_target.filename.c_str(), _TRUNCATE);

	unsigned long long framesSize = 0;
	const bool ok = AppendSegment(folder, h, packed.data(), packedSize, framesSize);
	FILE* f = nullptr;
	if (ok)
	{
		// mech.bin: the lowest and highest value every mechanics column has had in this bot's
		// recordings, so loading knows which columns are in use and their range.
		BotData::MechRange range;
		BotData::LoadMechRange(folder, range);
		for (const BotData::FrameMech& m : g_mech)
			for (int c = 0; c < BotData::kMechColumns; ++c)
			{
				range.low[c] = (std::min)(range.low[c], m.value[c]);
				range.high[c] = (std::max)(range.high[c], m.value[c]);
			}
		FILE* mf = openRetry(folder + L"\\mech.bin", L"wb");
		if (mf)
		{
			fwrite(&range, sizeof(range), 1, mf);
			fclose(mf);
		}
	}
	if (!ok)
	{
		LOG(1, "[BotRecorder] writing frames.bin failed\n");
		return 0;
	}

	if ((f = openRetry(folder + L"\\replays.txt", L"ab")) != nullptr)
	{
		fprintf(f, "%s\n", g_target.filename.c_str());
		fclose(f);
		WriteEndMark(folder, framesSize);
	}
	else
		LOG(1, "[BotRecorder] %s: recorded, but replays.txt could not be opened (error %lu)\n", g_target.filename.c_str(), GetLastError());

	const std::wstring actionsPath = folder + L"\\actions.txt";
	const std::set<std::string> known = ReadLines(actionsPath);
	if ((f = openRetry(actionsPath, L"ab")) != nullptr)
	{
		for (const auto& kv : g_newActions)
		{
			char line[64];
			sprintf_s(line, "%08X\t%s", kv.first, kv.second.c_str());
			if (known.find(line) == known.end())
				fprintf(f, "%s\n", line);
		}
		fclose(f);
	}

	if (!BotData::IsPool(g_target.steamId))   // (it reads every header of frames.bin: too slow for a pool, which has no card to show)
		WriteBotIni(folder);
	LOG(1, "[BotRecorder] %s: %d frames, %lu -> %lu bytes, %zu actions\n", g_target.filename.c_str(), count,
		(unsigned long)rawSize, (unsigned long)packedSize, g_newActions.size());
	g_frames.clear();
	g_ext.clear();
	g_mech.clear();
	g_obj.clear();
	g_combo.clear();
	g_victim.clear();
	g_objMore.clear();
	return count;
}

void Abort()
{
	if (g_active)
		LOG(1, "[BotRecorder] %s: aborted with %zu frames\n", g_target.filename.c_str(), g_frames.size());
	g_active = false;
	g_frames.clear();
	g_ext.clear();
	g_mech.clear();
	g_obj.clear();
	g_combo.clear();
	g_victim.clear();
	g_objMore.clear();
}

namespace
{
	// Mark / Restart: the collected frames and the object tracker at the mark
	struct Marked
	{
		std::vector<BotData::Frame> frames;
		std::vector<BotData::FrameExt> ext;
		std::vector<BotData::FrameMech> mech;
		std::vector<BotData::FrameObj> obj;
		std::vector<BotData::FrameComboPacked> combo;
		std::vector<BotData::FrameVictim> victim;
		std::vector<BotData::FrameObjMore> objMore;
		BotData::ObjectTracker objects;
		Target target;
	} g_marked;
}

void Mark()
{
	g_marked.frames = g_frames;
	g_marked.ext = g_ext;
	g_marked.mech = g_mech;
	g_marked.obj = g_obj;
	g_marked.combo = g_combo;
	g_marked.victim = g_victim;
	g_marked.objMore = g_objMore;
	g_marked.objects = g_objects;
	g_marked.target = g_target;
}

int Restart(const std::string& filename)
{
	const int written = Finish();
	g_target = g_marked.target;
	g_target.filename = filename;
	g_frames = g_marked.frames;
	g_ext = g_marked.ext;
	g_mech = g_marked.mech;
	g_obj = g_marked.obj;
	g_combo = g_marked.combo;
	g_victim = g_marked.victim;
	g_objMore = g_marked.objMore;
	g_objects = g_marked.objects;
	g_active = g_base != nullptr;
	return written;
}

bool Active() { return g_active; }
int FramesCollected() { return (int)g_frames.size(); }

void DropFromRound(int round)
{
	const size_t before = g_frames.size();
	size_t kept = 0;
	for (size_t i = 0; i < g_frames.size(); ++i)
		if (g_frames[i].round < round)
		{
			g_frames[kept] = g_frames[i];
			g_ext[kept] = g_ext[i];
			g_mech[kept] = g_mech[i];
			g_obj[kept] = g_obj[i];
			g_combo[kept] = g_combo[i];
			g_victim[kept] = g_victim[i];
			g_objMore[kept] = g_objMore[i];
			++kept;
		}
	g_frames.resize(kept);
	g_ext.resize(kept);
	g_mech.resize(kept);
	g_obj.resize(kept);
	g_combo.resize(kept);
	g_victim.resize(kept);
	g_objMore.resize(kept);
	LOG(1, "[BotRecorder] %s: dropped rounds %d+ (%zu of %zu frames kept)\n", g_target.filename.c_str(), round,
		g_frames.size(), before);
}

bool AlreadyTried(uint64_t steamId, int character, const std::string& filename)
{
	const std::wstring folder = BotData::BotFolder(steamId, character);
	if (ReadLines(folder + L"\\replays.txt").count(filename))
		return true;
	for (const std::string& line : ReadLines(folder + L"\\rejected.txt"))
		if (line.compare(0, filename.size(), filename) == 0 && (line.size() == filename.size() || line[filename.size()] == '\t'))
			return true;
	return false;
}

void MarkRejected(uint64_t steamId, int character, const std::string& filename, const char* reason)
{
	const std::wstring folder = BotData::BotFolder(steamId, character);
	SHCreateDirectoryExW(nullptr, folder.c_str(), nullptr);
	const BotFilesLock filesLock;
	FILE* f = nullptr;
	if (_wfopen_s(&f, (folder + L"\\rejected.txt").c_str(), L"ab") == 0 && f)
	{
		fprintf(f, "%s\t%s\n", filename.c_str(), reason);
		fclose(f);
	}
}

bool ReadRecorded(uint64_t steamId, int character, std::vector<Recorded>& out)
{
	// (8 MB at a time: a seek per segment was tens of seconds for a big bot on a hard drive)
	out.clear();
	const std::wstring path = BotData::BotFolder(steamId, character) + L"\\frames.bin";
	if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
		return false;
	BotData::ForEachSegment(path, [&out](const BotData::SegmentHeader& sh) {
		Recorded r;
		r.id.assign(sh.filename, strnlen(sh.filename, 31));
		r.side = sh.selfSide;
		r.selfChar = sh.pad[1] ? (int)sh.pad[1] - 1 : -1;
		r.oppChar = sh.oppChar;
		r.winner = sh.winner;
		r.frames = sh.frameCount;
		r.foreign = sh.filename[31] == BotData::kForeignMark;
		out.push_back(r);
		return true;
	});
	return true;
}

bool RemoveRecorded(uint64_t steamId, int character, const std::set<std::string>& ids, std::string& error)
{
	if (ids.empty())
		return true;
	const std::wstring folder = BotData::BotFolder(steamId, character);
	const std::wstring path = folder + L"\\frames.bin", temp = folder + L"\\frames.bin.new";
	const BotFilesLock filesLock;
	FILE* in = nullptr;
	FILE* out = nullptr;
	if (_wfopen_s(&in, path.c_str(), L"rb") != 0 || !in)
	{
		error = "the bot's recordings could not be opened";
		return false;
	}
	if (_wfopen_s(&out, temp.c_str(), L"wb") != 0 || !out)
	{
		fclose(in);
		error = "could not write the bot's new recordings";
		return false;
	}
	// Segment by segment: the kept ones are copied as they are.
	int kept = 0, removed = 0, perOpponent[40] = {}, oldest = 0;
	long long frames = 0;
	std::vector<char> buffer;
	BotData::SegmentHeader sh;
	bool ok = true;
	while (fread(&sh, sizeof(sh), 1, in) == 1 && sh.magic == BotData::kSegmentMagic)
	{
		const std::string id(sh.filename, strnlen(sh.filename, 31));
		if (ids.count(id))
		{
			++removed;
			if (_fseeki64(in, sh.compressedSize, SEEK_CUR) != 0) { ok = false; break; }
			continue;
		}
		buffer.resize(sh.compressedSize);
		if ((sh.compressedSize && fread(buffer.data(), 1, sh.compressedSize, in) != sh.compressedSize) ||
			fwrite(&sh, sizeof(sh), 1, out) != 1 || (sh.compressedSize && fwrite(buffer.data(), 1, sh.compressedSize, out) != sh.compressedSize))
		{
			ok = false;
			break;
		}
		++kept;
		frames += sh.frameCount;
		if (sh.oppChar < 40)
			++perOpponent[sh.oppChar];
		if (sh.filename[31] != BotData::kAugmentMark && (oldest == 0 || sh.version < oldest))
			oldest = sh.version;
	}
	fclose(in);
	if (fclose(out) != 0)
		ok = false;
	if (!ok || !MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
	{
		DeleteFileW(temp.c_str());
		error = "could not rewrite the bot's recordings (is the bot in use?)";
		return false;
	}
	// The lists: replays.txt and list.txt lose them, rejected.txt remembers them.
	auto rewrite = [&](const std::wstring& file) {
		FILE* r = nullptr;
		if (_wfopen_s(&r, file.c_str(), L"rb") != 0 || !r)
			return;
		std::vector<std::string> lines;
		char line[512];
		while (fgets(line, sizeof(line), r))
		{
			const std::string id(line, strcspn(line, " \t\r\n"));
			if (!ids.count(id))
				lines.push_back(line);
		}
		fclose(r);
		FILE* w = nullptr;
		if (_wfopen_s(&w, file.c_str(), L"wb") == 0 && w)
		{
			for (const std::string& l : lines)
				fputs(l.c_str(), w);
			fclose(w);
		}
	};
	rewrite(folder + L"\\replays.txt");
	rewrite(folder + L"\\list.txt");
	FILE* rj = nullptr;
	if (_wfopen_s(&rj, (folder + L"\\rejected.txt").c_str(), L"ab") == 0 && rj)
	{
		for (const std::string& id : ids)
			fprintf(rj, "%s\tremoved by you\n", id.c_str());
		fclose(rj);
	}
	std::wstring opponents;
	for (int c = 0; c < 40; ++c)
		if (perOpponent[c] > 0)
			opponents += (opponents.empty() ? L"" : L",") + std::to_wstring(c) + L":" + std::to_wstring(perOpponent[c]);
	const std::wstring ini = folder + L"\\bot.ini";
	WritePrivateProfileStringW(L"Bot", L"Replays", std::to_wstring(kept).c_str(), ini.c_str());
	WritePrivateProfileStringW(L"Bot", L"Frames", std::to_wstring(frames).c_str(), ini.c_str());
	WritePrivateProfileStringW(L"Bot", L"Opponents", opponents.empty() ? L"-" : opponents.c_str(), ini.c_str());
	WritePrivateProfileStringW(L"Bot", L"Recording", std::to_wstring(oldest).c_str(), ini.c_str());
	LOG(1, "[BotRecorder] removed %d replays from bot %llu_%d (%d kept)\n", removed, (unsigned long long)steamId, character, kept);
	return true;
}

void Unremove(uint64_t steamId, int character, const std::set<std::string>& ids)
{
	const std::wstring file = BotData::BotFolder(steamId, character) + L"\\rejected.txt";
	const BotFilesLock filesLock;
	FILE* r = nullptr;
	if (_wfopen_s(&r, file.c_str(), L"rb") != 0 || !r)
		return;
	std::vector<std::string> lines;
	char line[512];
	while (fgets(line, sizeof(line), r))
	{
		const std::string id(line, strcspn(line, "\t\r\n"));
		const bool removedByUser = strstr(line, "\tremoved by you") != nullptr;
		if (!(removedByUser && ids.count(id)))
			lines.push_back(line);
	}
	fclose(r);
	FILE* w = nullptr;
	if (_wfopen_s(&w, file.c_str(), L"wb") == 0 && w)
	{
		for (const std::string& l : lines)
			fputs(l.c_str(), w);
		fclose(w);
	}
}
}
