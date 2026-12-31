#include "ProfileSync.h"

#include "Core/interfaces.h"
#include "Core/Localization.h"
#include "Core/logger.h"
#include "Core/Settings.h"
#include "Core/utils.h"
#include "Core/info.h"
#include "Core/SaveDataSafety.h"
#include "Game/GhidraDefs.h"
#include "Game/NetworkStallDiagnostics.h"
#include "Game/characters.h"
#include "Hooks/HookManager.h"
#include "Network/ResultUpload.h"
#include "Network/TestLink.h"
#include "Overlay/NotificationBar/NotificationBar.h"
#include "SteamApiWrapper/SteamUserWrapper.h"

#include <Windows.h>
#include <wincrypt.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#pragma comment(lib, "advapi32.lib")

// WindowManager::Render stamps it every overlay frame: a question can only be asked while it moves.
extern unsigned int g_overlayLastRenderTick;

namespace
{
	// ---- The task object (the outer network task, `this` of FUN_004B0970) ----
	//
	// Shared by every outer network task; FUN_004A6F70 is the driver. It copies +0x0C
	// into +0x08 and clears +0x0C before each call, so +0x08 is "first tick in this
	// state" and writing +0x0C = 1 asks for that on the next tick.
	constexpr size_t kTaskState = 0x04;         // inner state, the switch below
	constexpr size_t kTaskEntering = 0x08;
	constexpr size_t kTaskReenter = 0x0C;
	constexpr size_t kTaskTimer = 0x20;         // frames left for a fetch or upload
	constexpr size_t kTaskDialogAnswer = 0xB0;  // button picked: 1 OK, 2 Cancel, 3 Create New
	constexpr size_t kTaskScreen = 0xB4;        // which "connecting" screen is up
	constexpr size_t kTaskDialogId = 0xB8;      // message id; a dialog shows while set
	constexpr size_t kTaskDialogButton1 = 0xBC;
	constexpr size_t kTaskDialogButton2 = 0xC0;
	constexpr size_t kTaskDialogButton3 = 0xC4;
	constexpr size_t kTaskDialogExtra = 0xC8;
	constexpr size_t kTaskDlcChecked = 0x414;

	// Inner states. 1, 3 and 4 do not exist in the game; 3 is the mod's own.
	enum SyncState : int32_t
	{
		State_Start = 0,
		State_InitError = 2,      // "could not connect", then leave network mode
		State_AskRollback = 3,    // [mod] the download looks wiped or rolled back; the overlay asks
		State_Fetch = 5,          // download the own profile
		State_Upload = 6,         // upload the own profile
		State_AskCreate = 7,      // the destructive vanilla prompt; never entered any more
		State_AskRetry = 8,
		State_AskRecreate = 9,
		State_AskRestore = 0xA,   // dormant in the game too
		State_AskReturn = 0xB,
		State_UploadAfterDlc = 0xC,
		State_DlcQuery = 0xD,
		State_DlcNotice = 0xE,
		State_NewDlcNotice = 0xF,
		State_Done = 0x10,
	};

	// Message ids (table 0x9DE870) and button labels (0x9DE9CC).
	constexpr int32_t kMsgInitError = 0x05;
	constexpr int32_t kMsgAskCreate = 0x30;   // "Cannot find player information. ... create a new profile?"
	constexpr int32_t kMsgAskRetry = 0x31;    // "Failed to retrieve player information. ... try again?"
	constexpr int32_t kMsgAskRecreate = 0x32; // "... the information on the server will be reset. ..."
	constexpr int32_t kMsgAskRestore = 0x33;
	constexpr int32_t kMsgAskReturn = 0x34;   // "Return to the Main Menu. ..."
	constexpr int32_t kMsgDlcNotice = 0x4F;
	constexpr int32_t kMsgNewDlcNotice = 0x50;
	constexpr int32_t kButtonOk = 1;
	constexpr int32_t kButtonCancel = 2;
	constexpr int32_t kButtonCreateNew = 3;

	constexpr int32_t kScreenNetwork = 0x44;
	constexpr int32_t kScreenFetching = 0x45;
	constexpr int32_t kScreenUploading = 0x46;

	constexpr int32_t kFetchFrames = 3000; // ~50 s, the game's budget for one attempt
	constexpr int32_t kPollPending = -100;
	constexpr int32_t kPollFailed = 100;

	// Own profile loader states (sub-object at blob+0x68A0, +0xCC).
	constexpr int32_t kLoaderReset = 0;        // reset to the default blob, nothing loaded since
	constexpr int32_t kLoaderFromServer = 3;
	constexpr int32_t kLoaderDefault = 4;
	constexpr int32_t kLoaderFailed = 6;

	// Work manager results (mgr+4) as the download leaves them.
	constexpr int32_t kWorkReadNoData = 9;
	constexpr int32_t kWorkRequestFailed = 0xB;

	constexpr size_t kProfileSize = SIZE_ProfileBlob;

	// ---- Retry policy ----
	constexpr int kMaxAutoRetries = 3;
	const ULONGLONG kRetryDelayMs[kMaxAutoRetries] = { 2000, 4000, 6000 };

	// ---- Game functions ----
	typedef void** (__cdecl* NetInterfaceHolderFn)();
	typedef void* (__thiscall* VirtualGetFn)(void* self);
	typedef void (__thiscall* VirtualVoidFn)(void* self);
	typedef void* (__cdecl* NetManagerFn)();
	typedef uint8_t* (__thiscall* GetOwnBlobFn)(void* netManager);
	typedef void (__thiscall* NetManagerVoidFn)(void* netManager);
	typedef int32_t (__thiscall* FetchPollFn)(void* netManager);
	typedef void (__fastcall* BlobFn)(uint8_t* blob);
	typedef int32_t (__fastcall* BlobIntFn)(uint8_t* blob);
	typedef int32_t (__cdecl* ChecksumFn)(const uint8_t* data, uint32_t size);
	typedef void (__fastcall* TaskFn)(uint8_t* task);
	typedef int32_t (__fastcall* TaskIntFn)(uint8_t* task);
	typedef void (__thiscall* TaskSwitchFn)(uint8_t* task, int32_t taskId);
	typedef int32_t (__thiscall* UploadFn)(uint8_t* task);
	typedef void* (__cdecl* SingletonFn)();
	typedef int32_t (__thiscall* UploadPollFn)(void* transfer, uint8_t* blob);
	typedef int32_t (__thiscall* ObjectIntFn)(void* self);
	typedef void (__thiscall* ObjectVoidFn)(void* self);
	typedef int32_t (__thiscall* MessagePostFn)(void* queue, int32_t message, int32_t target);
	typedef void (__cdecl* LogErrorFn)(const char* name);
	typedef void (__cdecl* VoidFn)();

	uintptr_t Base()
	{
		return reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
	}

	template <typename T>
	T Game(uintptr_t rva)
	{
		return reinterpret_cast<T>(Base() + rva);
	}

	int32_t& Field(uint8_t* object, size_t offset)
	{
		return *reinterpret_cast<int32_t*>(object + offset);
	}

	int32_t& TusLatch()
	{
		return *reinterpret_cast<int32_t*>(Base() + ADDR_TusLatch);
	}

	uint8_t* OwnBlob(void* netManager)
	{
		return Game<GetOwnBlobFn>(ADDR_GetOwnProfileBlob)(netManager);
	}

	// -1 when the loader is not there yet.
	int32_t LoaderState(const uint8_t* blob)
	{
		if (blob == nullptr || IsBadReadPtr(blob + OFFSET_ProfileLoaderPtr, sizeof(void*)))
		{
			return -1;
		}
		const uint8_t* const loader = *reinterpret_cast<const uint8_t* const*>(blob + OFFSET_ProfileLoaderPtr);
		if (loader == nullptr || IsBadReadPtr(loader + OFFSET_ProfileLoaderState, sizeof(int32_t)))
		{
			return -1;
		}
		return *reinterpret_cast<const int32_t*>(loader + OFFSET_ProfileLoaderState);
	}

	// FUN_004A9D20, then the driver re-enters on the next tick.
	void GoTo(uint8_t* task, int32_t state)
	{
		Field(task, kTaskState) = state;
		Field(task, kTaskReenter) = 1;
		Game<TaskFn>(ADDR_NetTaskClearRequests)(task);
	}

	void ShowDialog(uint8_t* task, int32_t message, int32_t button1, int32_t button2, int32_t button3)
	{
		Field(task, kTaskDialogId) = message;
		Field(task, kTaskDialogButton1) = button1;
		Field(task, kTaskDialogButton2) = button2;
		Field(task, kTaskDialogButton3) = button3;
		Field(task, kTaskDialogExtra) = 0;
	}

	bool DialogBusy(uint8_t* task)
	{
		return Game<TaskIntFn>(ADDR_NetTaskDialogBusy)(task) != 0;
	}

	void Notify(const std::string& text)
	{
		if (g_notificationBar != nullptr)
		{
			g_notificationBar->AddNotification("%s", text.c_str());
		}
	}

	// ---- What the own profile buffer holds ----

	enum OwnProfile : int
	{
		Own_Unknown,          // no sync this process yet: vanilla rules
		Own_Loading,          // being downloaded; the buffer is zeroed meanwhile
		Own_FromServer,
		Own_Failed,           // download failed; the buffer is the zeroed default
		Own_RestoredBackup,
		Own_CreatedByPlayer,  // Create New, confirmed twice
		Own_AwaitingChoice,   // downloaded, looks wiped or rolled back; the player is being asked
	};

	std::atomic<int> g_own{ Own_Unknown };
	bool g_installed = false;

	const char* OwnName(int own)
	{
		switch (own)
		{
		case Own_Unknown:         return "unknown";
		case Own_Loading:         return "loading";
		case Own_FromServer:      return "from server";
		case Own_Failed:          return "failed";
		case Own_RestoredBackup:  return "restored from backup";
		case Own_CreatedByPlayer: return "created by the player";
		case Own_AwaitingChoice:  return "awaiting the player's choice";
		default:                  return "?";
		}
	}

	void SetOwn(int own, const char* why)
	{
		const int previous = g_own.exchange(own);
		if (previous != own)
		{
			NetworkStallDiagnostics::IncidentLog("[ProfileSync] own profile: %s -> %s (%s)\n",
				OwnName(previous), OwnName(own), why);
		}
	}

	// ---- Local backup ----
	//
	// Same file format as the game's own (never written) Save/bbdc.dat, FUN_007791B0 /
	// FUN_00779020: 64-byte SHA-512 of the plaintext, then the 0x6800-byte profile
	// RC4-encrypted with a key derived from SHA-512({0x84A9E134, 0x7B8315F0, SteamID64}).
	// It therefore only opens for the account that wrote it. Kept in the mod's folder,
	// not Save/, so the vanilla game never finds it: its restore path would take the
	// player online with uploads off, which nobody should be able to switch on at will.

	uint64_t SteamId()
	{
		if (g_interfaces.pSteamUserWrapper == nullptr)
		{
			return 0;
		}
		return g_interfaces.pSteamUserWrapper->GetSteamID().ConvertToUint64();
	}

	std::wstring BackupPath(uint64_t steamId)
	{
		wchar_t name[64];
		swprintf_s(name, L"BBCF_IM\\ProfileBackup\\bbdc_%llu.dat", static_cast<unsigned long long>(steamId));
		return GamePathW(name);
	}

	bool Sha512(const void* data, DWORD size, uint8_t out[64])
	{
		HCRYPTPROV provider = 0;
		HCRYPTHASH hash = 0;
		bool ok = false;
		if (CryptAcquireContextW(&provider, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT) &&
			CryptCreateHash(provider, CALG_SHA_512, 0, 0, &hash) &&
			CryptHashData(hash, static_cast<const BYTE*>(data), size, 0))
		{
			DWORD length = 64;
			ok = CryptGetHashParam(hash, HP_HASHVAL, out, &length, 0) && length == 64;
		}
		if (hash != 0) CryptDestroyHash(hash);
		if (provider != 0) CryptReleaseContext(provider, 0);
		return ok;
	}

	// FUN_00778EE0 / FUN_00778E00: RC4 keyed by CryptDeriveKey over a SHA-512 of `secret`.
	bool Rc4(const uint8_t secret[64], uint8_t* data, DWORD size, bool encrypt)
	{
		HCRYPTPROV provider = 0;
		HCRYPTHASH hash = 0;
		HCRYPTKEY key = 0;
		bool ok = false;
		if (CryptAcquireContextW(&provider, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT) &&
			CryptCreateHash(provider, CALG_SHA_512, 0, 0, &hash) &&
			CryptHashData(hash, secret, 64, 0) &&
			CryptDeriveKey(provider, CALG_RC4, hash, CRYPT_EXPORTABLE, &key))
		{
			DWORD length = size;
			ok = encrypt
				? CryptEncrypt(key, 0, TRUE, 0, data, &length, size) != FALSE
				: CryptDecrypt(key, 0, TRUE, 0, data, &length) != FALSE;
		}
		if (key != 0) CryptDestroyKey(key);
		if (hash != 0) CryptDestroyHash(hash);
		if (provider != 0) CryptReleaseContext(provider, 0);
		return ok;
	}

	bool AccountSecret(uint64_t steamId, uint8_t out[64])
	{
		uint8_t material[16];
		const uint32_t salt[2] = { 0x84A9E134u, 0x7B8315F0u };
		memcpy(material, salt, 8);
		memcpy(material + 8, &steamId, 8);
		return Sha512(material, sizeof(material), out);
	}

	// FUN_0040DF10.
	bool ChecksumValid(const uint8_t* blob)
	{
		uint32_t sum = 0;
		for (size_t i = 0; i < kProfileSize / 2; ++i)
		{
			sum += reinterpret_cast<const uint16_t*>(blob)[i];
			sum = (sum & 0xFFFF) + (sum >> 16);
		}
		return static_cast<uint16_t>(sum) == 0xFFFF;
	}

	// FUN_0040DEC0 without touching the +4 stamp: the copy is the revision the server
	// has, not a new one.
	void Reseal(uint8_t* blob)
	{
		uint16_t* const words = reinterpret_cast<uint16_t*>(blob);
		words[0] = 0;
		words[1] = 0;
		uint32_t sum = 0;
		for (size_t i = 0; i < kProfileSize / 2; ++i)
		{
			sum += words[i];
			sum = (sum & 0xFFFF) + (sum >> 16);
		}
		words[0] = static_cast<uint16_t>(~sum);
	}

	std::mutex g_backupMutex;

	// ---- Stale-backup guard ----
	//
	// The game writes the time of every save into the profile itself (+0x0C, 64-bit,
	// FUN_004A2740 just before each upload). The newest one this machine has ever confirmed
	// is kept in the registry, and a backup older than it is never restored. Without this, a
	// copy of the backup file kept aside before a losing session could be put back later.
	constexpr size_t kProfileSaveTime = 0x0C;
	const wchar_t* const kMarkKey = L"Software\\BBCF_IM\\ProfileBackup";

	uint64_t SaveTimeOf(const uint8_t* profile)
	{
		uint64_t value = 0;
		memcpy(&value, profile + kProfileSaveTime, sizeof(value));
		return value;
	}

	bool ReadMark(uint64_t steamId, uint64_t* out)
	{
		wchar_t name[32];
		swprintf_s(name, L"%llu", static_cast<unsigned long long>(steamId));
		DWORD size = sizeof(*out);
		return RegGetValueW(HKEY_CURRENT_USER, kMarkKey, name, RRF_RT_REG_QWORD, nullptr, out, &size) == ERROR_SUCCESS;
	}

	void RaiseMark(uint64_t steamId, uint64_t saveTime)
	{
		uint64_t current = 0;
		if (ReadMark(steamId, &current) && current >= saveTime)
		{
			return;
		}
		wchar_t name[32];
		swprintf_s(name, L"%llu", static_cast<unsigned long long>(steamId));
		HKEY key = nullptr;
		if (RegCreateKeyExW(HKEY_CURRENT_USER, kMarkKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) == ERROR_SUCCESS)
		{
			RegSetValueExW(key, name, 0, REG_QWORD, reinterpret_cast<const BYTE*>(&saveTime), sizeof(saveTime));
			RegCloseKey(key);
		}
	}

	// Encrypts `profile` (resealed copy) for `steamId` and replaces `path` in one step.
	bool WriteProfileFile(const std::wstring& path, const uint8_t* profile, uint64_t steamId)
	{
		std::vector<uint8_t> plain(profile, profile + kProfileSize);
		Reseal(plain.data());
		if (!ChecksumValid(plain.data()))
		{
			return false;
		}

		uint8_t header[64];
		uint8_t secret[64];
		if (!Sha512(plain.data(), static_cast<DWORD>(kProfileSize), header) || !AccountSecret(steamId, secret))
		{
			NetworkStallDiagnostics::IncidentLog("[ProfileSync] backup not written: CryptoAPI unavailable\n");
			return false;
		}
		std::vector<uint8_t> body = plain;
		if (!Rc4(secret, body.data(), static_cast<DWORD>(kProfileSize), true))
		{
			NetworkStallDiagnostics::IncidentLog("[ProfileSync] backup not written: encryption failed\n");
			return false;
		}

		const std::lock_guard<std::mutex> lock(g_backupMutex);
		CreateDirectoryW(GamePathW(L"BBCF_IM").c_str(), nullptr);
		CreateDirectoryW(GamePathW(L"BBCF_IM\\ProfileBackup").c_str(), nullptr);
		const std::wstring temp = path + L".tmp";
		HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file == INVALID_HANDLE_VALUE)
		{
			NetworkStallDiagnostics::IncidentLog("[ProfileSync] backup not written: cannot create file (error %lu)\n", GetLastError());
			return false;
		}
		DWORD written1 = 0;
		DWORD written2 = 0;
		const bool ok = WriteFile(file, header, sizeof(header), &written1, nullptr) && written1 == sizeof(header) &&
			WriteFile(file, body.data(), static_cast<DWORD>(kProfileSize), &written2, nullptr) && written2 == kProfileSize &&
			FlushFileBuffers(file);
		CloseHandle(file);
		// Replaced in one step, so a crash mid-write leaves the previous backup intact.
		if (!ok || !MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
		{
			DeleteFileW(temp.c_str());
			NetworkStallDiagnostics::IncidentLog("[ProfileSync] backup not written: write failed (error %lu)\n", GetLastError());
			return false;
		}
		return true;
	}

	bool WriteBackup(const uint8_t* profile, const char* why)
	{
		const uint64_t steamId = SteamId();
		if (!Settings::settingsIni.profileBackup || steamId == 0 || !WriteProfileFile(BackupPath(steamId), profile, steamId))
		{
			return false;
		}
		RaiseMark(steamId, SaveTimeOf(profile));
		NetworkStallDiagnostics::IncidentLog("[ProfileSync] backup refreshed (%s)\n", why);
		return true;
	}

	// The decrypted, verified profile in `path` for the current account, or false.
	bool ReadProfileFile(const std::wstring& path, std::vector<uint8_t>* out, SYSTEMTIME* savedLocal)
	{
		const uint64_t steamId = SteamId();
		if (steamId == 0)
		{
			return false;
		}
		const std::lock_guard<std::mutex> lock(g_backupMutex);
		HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file == INVALID_HANDLE_VALUE)
		{
			return false;
		}
		uint8_t header[64];
		std::vector<uint8_t> body(kProfileSize);
		DWORD read1 = 0;
		DWORD read2 = 0;
		FILETIME written = {};
		const bool ok = ReadFile(file, header, sizeof(header), &read1, nullptr) && read1 == sizeof(header) &&
			ReadFile(file, body.data(), static_cast<DWORD>(kProfileSize), &read2, nullptr) && read2 == kProfileSize &&
			GetFileTime(file, nullptr, nullptr, &written);
		CloseHandle(file);
		if (!ok)
		{
			return false;
		}

		uint8_t secret[64];
		uint8_t check[64];
		if (!AccountSecret(steamId, secret) ||
			!Rc4(secret, body.data(), static_cast<DWORD>(kProfileSize), false) ||
			!Sha512(body.data(), static_cast<DWORD>(kProfileSize), check) ||
			memcmp(check, header, sizeof(check)) != 0 ||
			!ChecksumValid(body.data()))
		{
			NetworkStallDiagnostics::IncidentLog("[ProfileSync] %ls does not verify for this account; ignored\n", path.c_str());
			return false;
		}
		if (savedLocal != nullptr)
		{
			FILETIME local = {};
			FileTimeToLocalFileTime(&written, &local);
			FileTimeToSystemTime(&local, savedLocal);
		}
		*out = std::move(body);
		return true;
	}

	bool ReadBackup(std::vector<uint8_t>* out, SYSTEMTIME* savedLocal)
	{
		const uint64_t steamId = SteamId();
		return steamId != 0 && ReadProfileFile(BackupPath(steamId), out, savedLocal);
	}

	// ---- Unconfirmed results: pending_<steamid>.dat (see ProfileSync.h, ResultUpload.h) ----
	//
	//   header (48 bytes): "BIMP", version 1, SteamID64, serial, generation, save time (+0x0C),
	//                      flags (bit 0: holds a ranked result or a ranked pre-match charge)
	//   SHA-512 of header + plain profile (64 bytes)
	//   the 0x6800-byte profile, RC4 with the backup's account key
	//
	// The serial is mirrored in HKCU\Software\BBCF_IM\ProfileBackup under a name that carries
	// the SteamID and a hash of this install's folder (two installs on one PC, e.g. TestLink
	// copies, never see each other's value). A file whose serial is below the registry's is an
	// older copy put back and is refused; a registry value with no usable file means the file
	// was deleted or damaged.

	struct PendingHeader
	{
		char magic[4];
		uint32_t version;
		uint64_t steamId;
		uint64_t serial;
		uint64_t gen;
		uint64_t saveTime;
		uint32_t flags;
		uint32_t reserved;
	};
	static_assert(sizeof(PendingHeader) == 48, "pending header layout");
	constexpr uint32_t kPendingRanked = 1;

	std::wstring PendingPath(uint64_t steamId)
	{
		wchar_t name[64];
		swprintf_s(name, L"BBCF_IM\\ProfileBackup\\pending_%llu.dat", static_cast<unsigned long long>(steamId));
		return GamePathW(name);
	}

	// "pending_<steamid>_<install hash>"; prefix "pendingRanked_" for the flag.
	std::wstring PendingValueName(const wchar_t* prefix, uint64_t steamId)
	{
		std::wstring folder = GamePathW(L"");
		uint32_t hash = 2166136261u;
		for (wchar_t c : folder)
		{
			hash = (hash ^ static_cast<uint32_t>(towlower(c))) * 16777619u;
		}
		wchar_t name[96];
		swprintf_s(name, L"%s%llu_%08X", prefix, static_cast<unsigned long long>(steamId), hash);
		return name;
	}

	bool ReadRegQword(const std::wstring& name, uint64_t* out)
	{
		DWORD size = sizeof(*out);
		return RegGetValueW(HKEY_CURRENT_USER, kMarkKey, name.c_str(), RRF_RT_REG_QWORD, nullptr, out, &size) == ERROR_SUCCESS;
	}

	bool WriteRegQword(const std::wstring& name, uint64_t value)
	{
		HKEY key = nullptr;
		if (RegCreateKeyExW(HKEY_CURRENT_USER, kMarkKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
		{
			return false;
		}
		const bool ok = RegSetValueExW(key, name.c_str(), 0, REG_QWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value)) == ERROR_SUCCESS;
		RegFlushKey(key);
		RegCloseKey(key);
		return ok;
	}

	void DeleteRegValue(const std::wstring& name)
	{
		HKEY key = nullptr;
		if (RegOpenKeyExW(HKEY_CURRENT_USER, kMarkKey, 0, KEY_SET_VALUE, &key) == ERROR_SUCCESS)
		{
			RegDeleteValueW(key, name.c_str());
			RegFlushKey(key);
			RegCloseKey(key);
		}
	}

	bool PendingHash(const PendingHeader& header, const uint8_t* plain, uint8_t out[64])
	{
		std::vector<uint8_t> both(sizeof(header) + kProfileSize);
		memcpy(both.data(), &header, sizeof(header));
		memcpy(both.data() + sizeof(header), plain, kProfileSize);
		return Sha512(both.data(), static_cast<DWORD>(both.size()), out);
	}

	uint64_t g_lastPendingSerial = 0;

	bool WritePendingFile(const uint8_t* sealed, uint64_t gen, bool ranked)
	{
		const uint64_t steamId = SteamId();
		if (steamId == 0 || !ChecksumValid(sealed))
		{
			return false;
		}
		// Strictly increasing, and above anything the registry already holds.
		FILETIME now = {};
		GetSystemTimeAsFileTime(&now);
		uint64_t serial = (static_cast<uint64_t>(now.dwHighDateTime) << 32) | now.dwLowDateTime;
		uint64_t registered = 0;
		if (ReadRegQword(PendingValueName(L"pending_", steamId), &registered) && serial <= registered)
		{
			serial = registered + 1;
		}
		if (serial <= g_lastPendingSerial)
		{
			serial = g_lastPendingSerial + 1;
		}

		PendingHeader header = {};
		memcpy(header.magic, "BIMP", 4);
		header.version = 1;
		header.steamId = steamId;
		header.serial = serial;
		header.gen = gen;
		header.saveTime = SaveTimeOf(sealed);
		header.flags = ranked ? kPendingRanked : 0;
		uint8_t hash[64];
		uint8_t secret[64];
		std::vector<uint8_t> body(sealed, sealed + kProfileSize);
		if (!PendingHash(header, sealed, hash) || !AccountSecret(steamId, secret) ||
			!Rc4(secret, body.data(), static_cast<DWORD>(kProfileSize), true))
		{
			NetworkStallDiagnostics::IncidentLog("[ResultUpload] pending not written: CryptoAPI unavailable\n");
			return false;
		}

		const std::wstring path = PendingPath(steamId);
		const std::wstring temp = path + L".tmp";
		{
			const std::lock_guard<std::mutex> lock(g_backupMutex);
			CreateDirectoryW(GamePathW(L"BBCF_IM").c_str(), nullptr);
			CreateDirectoryW(GamePathW(L"BBCF_IM\\ProfileBackup").c_str(), nullptr);
			HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (file == INVALID_HANDLE_VALUE)
			{
				NetworkStallDiagnostics::IncidentLog("[ResultUpload] pending not written: cannot create file (error %lu)\n", GetLastError());
				return false;
			}
			DWORD w1 = 0, w2 = 0, w3 = 0;
			const bool ok = WriteFile(file, &header, sizeof(header), &w1, nullptr) && w1 == sizeof(header) &&
				WriteFile(file, hash, sizeof(hash), &w2, nullptr) && w2 == sizeof(hash) &&
				WriteFile(file, body.data(), static_cast<DWORD>(kProfileSize), &w3, nullptr) && w3 == kProfileSize &&
				FlushFileBuffers(file);
			CloseHandle(file);
			if (!ok || !MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
			{
				DeleteFileW(temp.c_str());
				NetworkStallDiagnostics::IncidentLog("[ResultUpload] pending not written: write failed (error %lu)\n", GetLastError());
				return false;
			}
		}
		// File first, then the serial: a crash in between leaves a file newer than the
		// registry, which is accepted; the other order would look like a deleted file.
		if (!WriteRegQword(PendingValueName(L"pending_", steamId), serial) ||
			!WriteRegQword(PendingValueName(L"pendingRanked_", steamId), ranked ? 1 : 0))
		{
			NetworkStallDiagnostics::IncidentLog("[ResultUpload] pending written but its registry serial was not (error %lu)\n", GetLastError());
			return false;
		}
		g_lastPendingSerial = serial;
		return true;
	}

	enum PendingRead
	{
		Pending_None,      // nothing registered, no file
		Pending_Valid,
		Pending_Missing,   // registered, but the file is gone, damaged or older than registered
		Pending_Orphan,    // a file with no registry serial (or another account's): not trusted
	};

	const char* PendingReadName(PendingRead r)
	{
		switch (r)
		{
		case Pending_None:    return "none";
		case Pending_Valid:   return "valid";
		case Pending_Missing: return "registered but missing or invalid";
		default:              return "file without a registry serial";
		}
	}

	PendingRead ReadPendingFile(std::vector<uint8_t>* out, PendingHeader* headerOut, bool* rankedRegistered)
	{
		const uint64_t steamId = SteamId();
		if (steamId == 0)
		{
			return Pending_None;
		}
		uint64_t registered = 0;
		const bool haveRegistered = ReadRegQword(PendingValueName(L"pending_", steamId), &registered);
		uint64_t rankedFlag = 0;
		ReadRegQword(PendingValueName(L"pendingRanked_", steamId), &rankedFlag);
		*rankedRegistered = haveRegistered && rankedFlag != 0;

		const std::wstring path = PendingPath(steamId);
		PendingHeader header = {};
		uint8_t hash[64];
		std::vector<uint8_t> body(kProfileSize);
		bool readOk = false;
		bool exists = false;
		{
			const std::lock_guard<std::mutex> lock(g_backupMutex);
			HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (file != INVALID_HANDLE_VALUE)
			{
				exists = true;
				DWORD r1 = 0, r2 = 0, r3 = 0;
				readOk = ReadFile(file, &header, sizeof(header), &r1, nullptr) && r1 == sizeof(header) &&
					ReadFile(file, hash, sizeof(hash), &r2, nullptr) && r2 == sizeof(hash) &&
					ReadFile(file, body.data(), static_cast<DWORD>(kProfileSize), &r3, nullptr) && r3 == kProfileSize;
				CloseHandle(file);
			}
		}
		if (!exists)
		{
			return haveRegistered ? Pending_Missing : Pending_None;
		}
		uint8_t secret[64];
		uint8_t check[64];
		const bool valid = readOk && memcmp(header.magic, "BIMP", 4) == 0 && header.version == 1 &&
			header.steamId == steamId && AccountSecret(steamId, secret) &&
			Rc4(secret, body.data(), static_cast<DWORD>(kProfileSize), false) &&
			PendingHash(header, body.data(), check) && memcmp(check, hash, sizeof(check)) == 0 &&
			ChecksumValid(body.data()) && SaveTimeOf(body.data()) == header.saveTime;
		if (!haveRegistered)
		{
			return Pending_Orphan;
		}
		if (!valid || header.serial < registered)
		{
			NetworkStallDiagnostics::IncidentLog("[ResultUpload] pending file %s (file serial %llu, registered %llu)\n",
				valid ? "is an older copy than the one registered" : "does not verify",
				static_cast<unsigned long long>(valid ? header.serial : 0), static_cast<unsigned long long>(registered));
			return Pending_Missing;
		}
		*out = std::move(body);
		*headerOut = header;
		return Pending_Valid;
	}

	void DeletePendingFiles(const char* why)
	{
		const uint64_t steamId = SteamId();
		if (steamId == 0)
		{
			return;
		}
		DeleteRegValue(PendingValueName(L"pending_", steamId));
		DeleteRegValue(PendingValueName(L"pendingRanked_", steamId));
		{
			const std::lock_guard<std::mutex> lock(g_backupMutex);
			DeleteFileW(PendingPath(steamId).c_str());
		}
		NetworkStallDiagnostics::IncidentLog("[ResultUpload] pending deleted (%s)\n", why);
	}

	// ---- Pre-update snapshot (see SaveDataSafety.h) ----
	//
	// The network profile as the server held it the first time this mod version downloaded
	// it, before this version could upload anything. Never overwritten. Restoring one is an
	// explicit rollback the player asks for from the Online page.

	std::wstring SnapshotProfilePath(const std::string& version, uint64_t steamId)
	{
		wchar_t name[64];
		swprintf_s(name, L"\\profile_%llu.dat", static_cast<unsigned long long>(steamId));
		return SaveDataSafety::SnapshotFolder(version) + name;
	}

	std::wstring PendingSnapshotMarker()
	{
		return GamePathW(L"BBCF_IM\\ProfileBackup\\preupdate\\restore_profile.pending");
	}

	void TakeSnapshotOnce(const uint8_t* profile)
	{
		const uint64_t steamId = SteamId();
		if (steamId == 0)
		{
			return;
		}
		const std::wstring path = SnapshotProfilePath(MOD_VERSION, steamId);
		if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES)
		{
			return;
		}
		CreateDirectoryW(GamePathW(L"BBCF_IM\\ProfileBackup\\preupdate").c_str(), nullptr);
		CreateDirectoryW(SaveDataSafety::SnapshotFolder(MOD_VERSION).c_str(), nullptr);
		if (WriteProfileFile(path, profile, steamId))
		{
			NetworkStallDiagnostics::IncidentLog("[ProfileSync] first download under %s: pre-update snapshot of the network profile saved\n", MOD_VERSION);
		}
	}

	std::string ReadPendingSnapshotRestore()
	{
		HANDLE file = CreateFileW(PendingSnapshotMarker().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file == INVALID_HANDLE_VALUE)
		{
			return std::string();
		}
		char buffer[64] = {};
		DWORD read = 0;
		ReadFile(file, buffer, sizeof(buffer) - 1, &read, nullptr);
		CloseHandle(file);
		std::string version(buffer, read);
		while (!version.empty() && (version.back() == '\n' || version.back() == '\r' || version.back() == ' '))
		{
			version.pop_back();
		}
		return version;
	}

	bool HaveBackup()
	{
		std::vector<uint8_t> unused;
		return Settings::settingsIni.profileBackup && ReadBackup(&unused, nullptr);
	}

	// The copy of the blob taken as an upload starts, committed once it is confirmed.
	std::mutex g_pendingMutex;
	std::vector<uint8_t> g_pendingUpload;

	// ---- Wiped / rolled-back download check ----
	//
	// The backup above (bbdc_<id>.dat) is the last profile the server confirmed, refreshed by
	// every trusted download and every confirmed upload. Each download is compared with it
	// before it may replace it. The fields compared only ever grow in the game's code (see
	// OFFSET_ProfileCharRows in GhidraDefs.h), so a lower value means the server sent a
	// wiped or rolled-back profile. Then nothing is overwritten and the player is asked.
	//
	// Besides that backup, the last three trusted downloads are kept as bbdc_<id>.1/.2/.3.dat
	// (same format; .1 newest; the file time is when it was downloaded), so a choice is left
	// even if the newest copy is itself not what the player wants.
	//
	// Nothing here sends anything. The only upload is the game's own, after the player chose to
	// restore, through State_Upload and the upload guard - the path the "server has no data"
	// restore already takes.

	using ProfileSync::RollbackDrop;
	using ProfileSync::RollbackQuestion;
	constexpr int kRingSize = 3;
	constexpr int kNoAnswer = -2;
	constexpr size_t kCompareFrom = 4; // past the checksum: the rest is the profile's content

	std::wstring RingPath(uint64_t steamId, int slot)
	{
		wchar_t name[80];
		swprintf_s(name, L"BBCF_IM\\ProfileBackup\\bbdc_%llu.%d.dat", static_cast<unsigned long long>(steamId), slot);
		return GamePathW(name);
	}

	bool SameContent(const std::vector<uint8_t>& a, const uint8_t* b)
	{
		return a.size() == kProfileSize && memcmp(a.data() + kCompareFrom, b + kCompareFrom, kProfileSize - kCompareFrom) == 0;
	}

	// A trusted download joins the ring. The same profile as the newest copy only refreshes it
	// (entering network mode three times without playing would otherwise push every older copy
	// out with three identical ones).
	void PushRing(const uint8_t* profile)
	{
		const uint64_t steamId = SteamId();
		if (!Settings::settingsIni.profileBackup || steamId == 0)
		{
			return;
		}
		std::vector<uint8_t> newest;
		if (!ReadProfileFile(RingPath(steamId, 1), &newest, nullptr) || !SameContent(newest, profile))
		{
			const std::lock_guard<std::mutex> lock(g_backupMutex);
			DeleteFileW(RingPath(steamId, kRingSize).c_str());
			for (int slot = kRingSize - 1; slot >= 1; --slot)
			{
				// A rename keeps the file time, which is the time it was downloaded.
				MoveFileExW(RingPath(steamId, slot).c_str(), RingPath(steamId, slot + 1).c_str(), MOVEFILE_REPLACE_EXISTING);
			}
		}
		WriteProfileFile(RingPath(steamId, 1), profile, steamId);
	}

	uint16_t ReadU16(const uint8_t* p, size_t offset) { uint16_t v; memcpy(&v, p + offset, sizeof(v)); return v; }
	uint32_t ReadU32(const uint8_t* p, size_t offset) { uint32_t v; memcpy(&v, p + offset, sizeof(v)); return v; }

	// Every value that only grows. perChar per character row; total = the per-character ones
	// summed (Counter_BestCharStreak has no total), then the two global values.
	struct Counters
	{
		uint64_t perChar[COUNT_ProfileCharRows][ProfileSync::Counter_PerCharacterCount] = {};
		uint64_t total[ProfileSync::Counter_Count] = {};
	};
	static_assert(OFFSET_ProfileCharRows + COUNT_ProfileCharRows * SIZE_ProfileCharRow <= SIZE_ProfileBlob, "rows inside the blob");

	void ReadCounters(const uint8_t* blob, Counters* out)
	{
		*out = Counters();
		constexpr int kOpponents = 64; // u16 [64] each, FUN_004A11F0
		for (int c = 0; c < COUNT_ProfileCharRows; ++c)
		{
			const uint8_t* const row = blob + OFFSET_ProfileCharRows + c * SIZE_ProfileCharRow;
			uint64_t* const v = out->perChar[c];
			for (int o = 0; o < kOpponents; ++o)
			{
				v[ProfileSync::Counter_RankedMatches] += ReadU16(row, OFFSET_CharRowRankedMatchesVs + o * 2);
				v[ProfileSync::Counter_RankedWins] += ReadU16(row, OFFSET_CharRowRankedWinsVs + o * 2);
			}
			v[ProfileSync::Counter_PlayerMatches] = ReadU32(row, OFFSET_CharRowPlayerMatches);
			v[ProfileSync::Counter_PlayerWins] = ReadU32(row, OFFSET_CharRowPlayerWins);
			v[ProfileSync::Counter_OtherMatches] = ReadU32(row, OFFSET_CharRowOtherMatches);
			v[ProfileSync::Counter_OtherWins] = ReadU32(row, OFFSET_CharRowOtherWins);
			v[ProfileSync::Counter_BestCharStreak] = ReadU32(row, OFFSET_CharRowBestWinStreak);
			for (int k = 0; k < ProfileSync::Counter_BestCharStreak; ++k)
			{
				out->total[k] += v[k];
			}
		}
		out->total[ProfileSync::Counter_RankedScore] = ReadU32(blob, OFFSET_ProfileRankedScore);
		out->total[ProfileSync::Counter_BestStreak] = ReadU32(blob, OFFSET_ProfileBestWinStreak);
	}

	uint64_t Played(const Counters& c, int character)
	{
		const uint64_t* const v = c.perChar[character];
		return v[ProfileSync::Counter_RankedMatches] + v[ProfileSync::Counter_PlayerMatches] + v[ProfileSync::Counter_OtherMatches];
	}

	// Everything that is lower in `after` than in `before`: the totals and global values
	// first, then per character, the most played character first.
	std::vector<RollbackDrop> FindDrops(const uint8_t* before, const uint8_t* after)
	{
		Counters b;
		Counters a;
		ReadCounters(before, &b);
		ReadCounters(after, &a);
		std::vector<RollbackDrop> drops;
		for (int k = 0; k < ProfileSync::Counter_Count; ++k)
		{
			if (k != ProfileSync::Counter_BestCharStreak && a.total[k] < b.total[k])
			{
				drops.push_back({ -1, k, b.total[k], a.total[k] });
			}
		}
		std::vector<int> order;
		for (int c = 0; c < COUNT_ProfileCharRows; ++c)
		{
			order.push_back(c);
		}
		std::stable_sort(order.begin(), order.end(), [&](int x, int y) { return Played(b, x) > Played(b, y); });
		for (int c : order)
		{
			for (int k = 0; k < ProfileSync::Counter_PerCharacterCount; ++k)
			{
				if (a.perChar[c][k] < b.perChar[c][k])
				{
					drops.push_back({ c, k, b.perChar[c][k], a.perChar[c][k] });
				}
			}
		}
		return drops;
	}

	std::string DropText(const RollbackDrop& drop)
	{
		static const char* const kNames[ProfileSync::Counter_Count] = {
			"ranked matches", "ranked wins", "player matches", "player wins", "other matches", "other wins",
			"best win streak", "ranked score", "best ranked win streak" };
		char text[160];
		snprintf(text, sizeof(text), "%s %s %llu -> %llu",
			drop.character < 0 ? "total" : getCharacterNameByIndexA(drop.character).c_str(),
			kNames[drop.counter], static_cast<unsigned long long>(drop.before), static_cast<unsigned long long>(drop.after));
		return text;
	}

	std::string FormatLocal(const SYSTEMTIME& t)
	{
		char when[32];
		snprintf(when, sizeof(when), "%04u-%02u-%02u %02u:%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute);
		return when;
	}

	// ---- Incidents: each one is asked about once ----
	//
	// An incident is this download against this backup: a hash of both. Answering records it in
	// BBCF_IM\ProfileBackup\incidents_<id>.txt ("keep" at once, "restore" once the server
	// confirmed the upload, so a restore that never arrived asks again). A later drop is a
	// different download or a different backup, so a new incident.

	std::wstring IncidentsPath(uint64_t steamId, bool test)
	{
		if (test)
		{
			return GamePathW(L"BBCF_IM\\ProfileBackup\\incidents_test.txt");
		}
		wchar_t name[80];
		swprintf_s(name, L"BBCF_IM\\ProfileBackup\\incidents_%llu.txt", static_cast<unsigned long long>(steamId));
		return GamePathW(name);
	}

	std::string IncidentId(const uint8_t* downloaded, const uint8_t* reference)
	{
		std::vector<uint8_t> both;
		both.reserve((kProfileSize - kCompareFrom) * 2);
		both.insert(both.end(), downloaded + kCompareFrom, downloaded + kProfileSize);
		both.insert(both.end(), reference + kCompareFrom, reference + kProfileSize);
		uint8_t hash[64] = {};
		Sha512(both.data(), static_cast<DWORD>(both.size()), hash);
		char hex[17];
		for (int i = 0; i < 8; ++i)
		{
			snprintf(hex + i * 2, 3, "%02x", hash[i]);
		}
		return hex;
	}

	// The answer recorded for this incident, or empty.
	std::string IncidentAnswer(const std::wstring& path, const std::string& id)
	{
		HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file == INVALID_HANDLE_VALUE)
		{
			return std::string();
		}
		std::string content;
		char buffer[4096];
		DWORD read = 0;
		while (ReadFile(file, buffer, sizeof(buffer), &read, nullptr) && read > 0 && content.size() < (1u << 20))
		{
			content.append(buffer, read);
		}
		CloseHandle(file);
		size_t at = 0;
		while (at < content.size())
		{
			size_t end = content.find('\n', at);
			if (end == std::string::npos) end = content.size();
			const std::string line = content.substr(at, end - at);
			if (line.compare(0, id.size(), id) == 0 && line.size() > id.size() && line[id.size()] == ' ')
			{
				const size_t space = line.find(' ', id.size() + 1);
				return line.substr(id.size() + 1, space == std::string::npos ? std::string::npos : space - id.size() - 1);
			}
			at = end + 1;
		}
		return std::string();
	}

	void RecordIncident(const std::wstring& path, const std::string& id, const char* answer)
	{
		CreateDirectoryW(GamePathW(L"BBCF_IM").c_str(), nullptr);
		CreateDirectoryW(GamePathW(L"BBCF_IM\\ProfileBackup").c_str(), nullptr);
		HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file == INVALID_HANDLE_VALUE)
		{
			NetworkStallDiagnostics::IncidentLog("[ProfileSync] rollback incident %s: answer not recorded (error %lu)\n", id.c_str(), GetLastError());
			return;
		}
		SYSTEMTIME now = {};
		GetLocalTime(&now);
		const std::string line = id + " " + answer + " " + FormatLocal(now) + "\r\n";
		DWORD written = 0;
		WriteFile(file, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
		CloseHandle(file);
	}

	// ---- The question ----

	struct BackupCopy
	{
		std::vector<uint8_t> profile;
		SYSTEMTIME savedLocal = {};
		const char* source = "";   // for the log
	};

	struct PendingRollback
	{
		bool active = false;
		bool test = false;
		RollbackQuestion question;
		std::vector<BackupCopy> backups;   // parallel to question.backups
		std::string incident;
		std::wstring incidentsPath;
	};

	std::mutex g_rollbackMutex;
	PendingRollback g_rollback;
	std::atomic<int> g_rollbackAnswer{ kNoAnswer };
	// A restore that was chosen and is being uploaded: recorded once the upload is confirmed.
	std::string g_restoreIncident;
	std::wstring g_restoreIncidentPath;

	ULONGLONG FileTimeValue(const SYSTEMTIME& local)
	{
		FILETIME ft = {};
		SystemTimeToFileTime(&local, &ft);
		return (static_cast<ULONGLONG>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
	}

	// Fills g_rollback for `downloaded`, which dropped against `copies[0]` (the reference).
	// The choices are the copies that hold more than the download, newest first and without
	// duplicates. Returns false when there is none (nothing sensible to offer).
	bool PrepareQuestion(const uint8_t* downloaded, std::vector<BackupCopy> copies, std::vector<RollbackDrop> drops,
		const std::string& incident, const std::wstring& incidentsPath, bool test)
	{
		static int s_serial = 0;
		PendingRollback pending;
		pending.question.referenceWhen = FormatLocal(copies[0].savedLocal);
		pending.question.serial = ++s_serial;
		std::stable_sort(copies.begin(), copies.end(), [](const BackupCopy& x, const BackupCopy& y) {
			return FileTimeValue(x.savedLocal) > FileTimeValue(y.savedLocal); });
		pending.test = test;
		pending.incident = incident;
		pending.incidentsPath = incidentsPath;
		pending.question.test = test;
		pending.question.drops = std::move(drops);
		for (BackupCopy& copy : copies)
		{
			bool duplicate = false;
			for (const BackupCopy& kept : pending.backups)
			{
				duplicate = duplicate || SameContent(kept.profile, copy.profile.data());
			}
			if (duplicate || FindDrops(copy.profile.data(), downloaded).empty())
			{
				continue;
			}
			Counters c;
			ReadCounters(copy.profile.data(), &c);
			ProfileSync::RollbackBackup entry;
			entry.when = FormatLocal(copy.savedLocal);
			entry.rankedMatches = c.total[ProfileSync::Counter_RankedMatches];
			entry.playerMatches = c.total[ProfileSync::Counter_PlayerMatches];
			entry.newest = pending.backups.empty();
			pending.question.backups.push_back(entry);
			NetworkStallDiagnostics::IncidentLog("[ProfileSync]   choice %zu: %s saved %s (%llu ranked, %llu player matches)\n",
				pending.backups.size() + 1, copy.source, entry.when.c_str(),
				static_cast<unsigned long long>(entry.rankedMatches), static_cast<unsigned long long>(entry.playerMatches));
			pending.backups.push_back(std::move(copy));
		}
		if (pending.backups.empty())
		{
			return false;
		}
		g_rollbackAnswer = kNoAnswer;
		const std::lock_guard<std::mutex> lock(g_rollbackMutex);
		pending.active = true;
		g_rollback = std::move(pending);
		return true;
	}

	void LogDrops(const std::vector<RollbackDrop>& drops)
	{
		for (const RollbackDrop& drop : drops)
		{
			NetworkStallDiagnostics::IncidentLog("[ProfileSync]   %s\n", DropText(drop).c_str());
		}
	}

	bool OverlayCanAsk()
	{
		return g_overlayLastRenderTick != 0 && GetTickCount() - g_overlayLastRenderTick < 2000;
	}

	enum DownloadCheck
	{
		Check_Trusted,   // becomes the backup and joins the ring
		Check_Accepted,  // the player already kept it: becomes the backup only
		Check_Ask,       // g_rollback is ready; the task waits for the answer
		Check_Untouched, // suspicious and nobody to ask: keep every backup as it is
	};

	DownloadCheck CheckDownload(const uint8_t* blob)
	{
		const uint64_t steamId = SteamId();
		if (!Settings::settingsIni.profileBackup || steamId == 0)
		{
			return Check_Trusted; // nothing kept, nothing to compare with
		}
		std::vector<BackupCopy> copies(1);
		copies[0].source = "backup";
		if (!ReadBackup(&copies[0].profile, &copies[0].savedLocal))
		{
			copies[0].source = "download copy 1";
			if (!ReadProfileFile(RingPath(steamId, 1), &copies[0].profile, &copies[0].savedLocal))
			{
				NetworkStallDiagnostics::IncidentLog("[ProfileSync] download not checked: no backup of this account on this PC yet\n");
				return Check_Trusted;
			}
		}
		const std::string referenceWhen = FormatLocal(copies[0].savedLocal);
		std::vector<RollbackDrop> drops = FindDrops(copies[0].profile.data(), blob);
		if (drops.empty())
		{
			NetworkStallDiagnostics::IncidentLog("[ProfileSync] download checked against the %s saved %s: nothing went down\n",
				copies[0].source, referenceWhen.c_str());
			return Check_Trusted;
		}

		const std::string incident = IncidentId(blob, copies[0].profile.data());
		NetworkStallDiagnostics::IncidentLog("[ProfileSync] !!! the downloaded profile is lower than the %s saved %s in %zu value(s), incident %s:\n",
			copies[0].source, referenceWhen.c_str(), drops.size(), incident.c_str());
		LogDrops(drops);
		const std::wstring incidentsPath = IncidentsPath(steamId, false);
		const std::string answered = IncidentAnswer(incidentsPath, incident);
		if (!answered.empty())
		{
			NetworkStallDiagnostics::IncidentLog("[ProfileSync] incident %s was already answered (%s); not asked again, the server's profile is kept\n",
				incident.c_str(), answered.c_str());
			return Check_Accepted;
		}
		if (!OverlayCanAsk())
		{
			NetworkStallDiagnostics::IncidentLog("[ProfileSync] the overlay is not drawing, so the player cannot be asked; the server's profile is used and every backup is left as it was\n");
			return Check_Untouched;
		}
		for (int slot = 1; slot <= kRingSize; ++slot)
		{
			BackupCopy copy;
			static const char* const kNames[] = { "", "download copy 1", "download copy 2", "download copy 3" };
			copy.source = kNames[slot];
			if (ReadProfileFile(RingPath(steamId, slot), &copy.profile, &copy.savedLocal))
			{
				copies.push_back(std::move(copy));
			}
		}
		if (!PrepareQuestion(blob, std::move(copies), std::move(drops), incident, incidentsPath, false))
		{
			NetworkStallDiagnostics::IncidentLog("[ProfileSync] no backup holds more than the download; the server's profile is used\n");
			return Check_Untouched;
		}
		NetworkStallDiagnostics::IncidentLog("[ProfileSync] asking the player; the sync waits on its connecting screen, uploads are held\n");
		return Check_Ask;
	}

	// The player chose a backup. Called on the task's thread, with the downloaded profile in the
	// blob. True when the backup is in the blob, validated, and the caller should upload it.
	bool RestoreChosenBackup(int index, void* netManager)
	{
		BackupCopy chosen;
		std::string incident;
		std::wstring incidentsPath;
		{
			const std::lock_guard<std::mutex> lock(g_rollbackMutex);
			if (index < 0 || index >= static_cast<int>(g_rollback.backups.size()))
			{
				return false;
			}
			chosen = g_rollback.backups[index];
			incident = g_rollback.incident;
			incidentsPath = g_rollback.incidentsPath;
		}
		const uint64_t steamId = SteamId();
		uint8_t* const blob = OwnBlob(netManager);
		const std::string when = FormatLocal(chosen.savedLocal);

		// What the server sent is kept first, as the snapshot restore does.
		SYSTEMTIME now = {};
		GetLocalTime(&now);
		wchar_t name[96];
		swprintf_s(name, L"BBCF_IM\\ProfileBackup\\replaced\\profile_%llu_%04u%02u%02u-%02u%02u%02u.dat",
			static_cast<unsigned long long>(steamId), now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
		CreateDirectoryW(GamePathW(L"BBCF_IM\\ProfileBackup\\replaced").c_str(), nullptr);
		if (steamId == 0 || !WriteProfileFile(GamePathW(name), blob, steamId))
		{
			NetworkStallDiagnostics::IncidentLog("[ProfileSync] restore of the backup saved %s not done: the server's profile could not be saved first\n", when.c_str());
			return false;
		}

		std::vector<uint8_t> downloaded(blob, blob + kProfileSize);
		memcpy(blob, chosen.profile.data(), kProfileSize);
		if (Game<BlobIntFn>(ADDR_DCodePayloadValidator)(blob) == 0 || LoaderState(blob) != kLoaderFromServer)
		{
			NetworkStallDiagnostics::IncidentLog("[ProfileSync] the backup saved %s was rejected by the game's validator; the server's profile is put back\n", when.c_str());
			memcpy(blob, downloaded.data(), kProfileSize);
			Game<BlobIntFn>(ADDR_DCodePayloadValidator)(blob);
			return false;
		}
		{
			const std::lock_guard<std::mutex> lock(g_rollbackMutex);
			g_restoreIncident = incident;
			g_restoreIncidentPath = incidentsPath;
		}
		NetworkStallDiagnostics::IncidentLog("[ProfileSync] rollback incident %s: restored the %s saved %s (the server's profile is in %ls); uploading it\n",
			incident.c_str(), chosen.source, when.c_str(), name);
		char text[512];
		snprintf(text, sizeof(text), L("Your network profile was restored from the backup saved %s and is being uploaded.").c_str(), when.c_str());
		Notify(text);
		return true;
	}

	// The player kept what the server sent (or the restore could not be done). Nothing is
	// uploaded here; the download becomes the backup only when that was the player's answer.
	void KeepServerProfile(bool chosen)
	{
		std::string incident;
		std::wstring incidentsPath;
		{
			const std::lock_guard<std::mutex> lock(g_rollbackMutex);
			incident = g_rollback.incident;
			incidentsPath = g_rollback.incidentsPath;
		}
		TusLatch() = 0;
		SetOwn(Own_FromServer, chosen ? "the player kept the server's profile" : "restore not possible");
		if (chosen)
		{
			if (g_gameVals.playerAvatarBaseAddr != 0)
			{
				WriteBackup(reinterpret_cast<const uint8_t*>(g_gameVals.playerAvatarBaseAddr), "the player kept the server's profile");
			}
			RecordIncident(incidentsPath, incident, "keep");
			NetworkStallDiagnostics::IncidentLog("[ProfileSync] rollback incident %s: the player kept the server's profile; nothing uploaded, the older download copies stay\n",
				incident.c_str());
		}
		else
		{
			Notify(L("Couldn't restore your network profile. The server's profile is used for now; you will be asked again next time."));
		}
	}

	void ClearQuestion()
	{
		const std::lock_guard<std::mutex> lock(g_rollbackMutex);
		g_rollback = PendingRollback();
	}

	// ---- Dev preview (TestLink copies only): the question with fake or file data ----
	//
	//   profilerollback.test [rollback|wipe]          a made-up profile and a damaged download
	//   profilerollback.test <download.bin> <backup.bin>  two plain 0x6800-byte profiles
	//   profilerollback.answer <choice index|keep>     answers it; only logs what would happen
	//   profilerollback.forget                         forgets the test incidents
	// Nothing reads or writes the game's blob, the backups or the network.

#ifdef BBCF_DEV_TOOLS
	void SetRow(std::vector<uint8_t>& p, int character, uint32_t ranked, uint32_t rankedWins, uint32_t player, uint32_t playerWins)
	{
		uint8_t* const row = p.data() + OFFSET_ProfileCharRows + character * SIZE_ProfileCharRow;
		for (int o = 0; o < 36; ++o)
		{
			const uint16_t m = static_cast<uint16_t>(ranked / 36 + (o < static_cast<int>(ranked % 36) ? 1 : 0));
			const uint16_t w = static_cast<uint16_t>(rankedWins / 36 + (o < static_cast<int>(rankedWins % 36) ? 1 : 0));
			memcpy(row + OFFSET_CharRowRankedMatchesVs + o * 2, &m, 2);
			memcpy(row + OFFSET_CharRowRankedWinsVs + o * 2, &w, 2);
		}
		memcpy(row + OFFSET_CharRowPlayerMatches, &player, 4);
		memcpy(row + OFFSET_CharRowPlayerWins, &playerWins, 4);
	}

	std::vector<uint8_t> FakeProfile(int lessMatches)
	{
		std::vector<uint8_t> p(kProfileSize, 0);
		const uint32_t version = 0x10001;
		memcpy(p.data() + 8, &version, 4);
		SetRow(p, CharIndex_Kokonoe, 1240 - lessMatches, 655 - lessMatches / 2, 2310, 1104);
		SetRow(p, CharIndex_Ragna, 152, 71, 402, 211);
		SetRow(p, CharIndex_Noel, 0, 0, 64, 59);
		const uint32_t score = 2450000 - lessMatches * 1000;
		const uint32_t best = 14;
		memcpy(p.data() + OFFSET_ProfileRankedScore, &score, 4);
		memcpy(p.data() + OFFSET_ProfileBestWinStreak, &best, 4);
		Reseal(p.data());
		return p;
	}

	bool ReadPlainFile(const std::string& path, std::vector<uint8_t>* out)
	{
		HANDLE file = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file == INVALID_HANDLE_VALUE)
		{
			return false;
		}
		out->assign(kProfileSize, 0);
		DWORD read = 0;
		const bool ok = ReadFile(file, out->data(), static_cast<DWORD>(kProfileSize), &read, nullptr) && read == kProfileSize;
		CloseHandle(file);
		return ok;
	}

	SYSTEMTIME HoursAgo(int hours)
	{
		FILETIME ft = {};
		GetSystemTimeAsFileTime(&ft);
		ULARGE_INTEGER v;
		v.LowPart = ft.dwLowDateTime;
		v.HighPart = ft.dwHighDateTime;
		v.QuadPart -= static_cast<ULONGLONG>(hours) * 3600ull * 10000000ull;
		ft.dwLowDateTime = v.LowPart;
		ft.dwHighDateTime = v.HighPart;
		FILETIME local = {};
		FileTimeToLocalFileTime(&ft, &local);
		SYSTEMTIME st = {};
		FileTimeToSystemTime(&local, &st);
		return st;
	}

	void TestQuestion(const std::string& args)
	{
		std::vector<uint8_t> downloaded;
		std::vector<BackupCopy> copies(1);
		copies[0].source = "test backup";
		copies[0].savedLocal = HoursAgo(2);
		const size_t space = args.find(' ');
		if (space != std::string::npos)
		{
			if (!ReadPlainFile(args.substr(0, space), &downloaded) || !ReadPlainFile(args.substr(space + 1), &copies[0].profile))
			{
				NetworkStallDiagnostics::IncidentLog("[ProfileSync] TEST: could not read %s\n", args.c_str());
				return;
			}
		}
		else
		{
			copies[0].profile = FakeProfile(0);
			BackupCopy older;
			older.source = "test download copy 2";
			older.profile = FakeProfile(25);
			older.savedLocal = HoursAgo(27);
			copies.push_back(older);
			older.source = "test download copy 3";
			older.profile = FakeProfile(61);
			older.savedLocal = HoursAgo(75);
			copies.push_back(older);
			downloaded = args == "wipe" ? std::vector<uint8_t>(kProfileSize, 0) : FakeProfile(340);
		}
		std::vector<RollbackDrop> drops = FindDrops(copies[0].profile.data(), downloaded.data());
		const std::string incident = IncidentId(downloaded.data(), copies[0].profile.data());
		NetworkStallDiagnostics::IncidentLog("[ProfileSync] TEST (%s): %zu value(s) lower than the backup, incident %s\n",
			args.empty() ? "rollback" : args.c_str(), drops.size(), incident.c_str());
		LogDrops(drops);
		if (drops.empty())
		{
			return;
		}
		const std::wstring path = IncidentsPath(0, true);
		const std::string answered = IncidentAnswer(path, incident);
		if (!answered.empty())
		{
			NetworkStallDiagnostics::IncidentLog("[ProfileSync] TEST: incident %s was already answered (%s); not asked again\n",
				incident.c_str(), answered.c_str());
			return;
		}
		if (!PrepareQuestion(downloaded.data(), std::move(copies), std::move(drops), incident, path, true))
		{
			NetworkStallDiagnostics::IncidentLog("[ProfileSync] TEST: no backup holds more than the download\n");
		}
	}

#endif

	void RegisterDevCommands()
	{
#ifdef BBCF_DEV_TOOLS
		static bool s_done = false;
		if (s_done || !TestLink::TestCopy())
		{
			return;
		}
		s_done = true;
		TestLink::RegisterCommand("profilerollback.test", [](const std::string& args) { TestQuestion(args); });
		TestLink::RegisterCommand("profilerollback.answer", [](const std::string& args) {
			ProfileSync::AnswerRollback(args == "keep" ? -1 : atoi(args.c_str()));
		});
		TestLink::RegisterCommand("profilerollback.forget", [](const std::string&) {
			DeleteFileW(IncidentsPath(0, true).c_str());
			NetworkStallDiagnostics::IncidentLog("[ProfileSync] TEST: test incidents forgotten\n");
		});
#endif
	}

	// ---- Results left over from the last session (pending_<id>.dat) ----
	//
	// Decided on the download at network entry (D), against the pending snapshot (P) and the
	// backup as it was BEFORE this download refreshed it (B, the last profile this PC saw the
	// server confirm):
	//   - D is at least as new as P and holds everything P holds: P landed after all (its
	//     confirmation was never seen). P is deleted.
	//   - D is exactly B (nobody wrote the profile since) and P only grows from D: P never
	//     landed. P goes into the profile and is uploaded (async, newest snapshot).
	//   - otherwise the server's profile moved on without P (played on another PC or without
	//     the mod): the server's profile is kept and P stays on disk, logged. There is no
	//     question to answer, so no button can throw a result away.
	//   - P registered but its file missing, damaged or an older copy: when it held a ranked
	//     result, one disconnect is charged (Profile_ApplyDisconnectPenalty, exactly what the
	//     game charges before every first ranked match) once the catalog is loaded; then the
	//     registry is cleared. A loss can therefore not be dodged by deleting the file.

	enum RecoveryAction
	{
		Rec_None,
		Rec_Landed,
		Rec_Apply,
		Rec_Diverged,
		Rec_Tampered,
	};

	struct RecoveryPlan
	{
		RecoveryAction action = Rec_None;
		std::vector<uint8_t> pending;
		bool ranked = false;
		std::vector<RollbackDrop> drops; // for the log
	};

	RecoveryPlan g_recovery;
	bool g_chargeOwed = false;
	bool g_divergedNotified = false;

	const char* RecoveryName(RecoveryAction a)
	{
		switch (a)
		{
		case Rec_None:     return "nothing pending";
		case Rec_Landed:   return "landed late (the server has it)";
		case Rec_Apply:    return "never landed: send it now";
		case Rec_Diverged: return "the server's profile moved on without it: kept on disk";
		default:           return "registered but missing or damaged";
		}
	}

	// At the download, before the backup is refreshed from it.
	void PrepareRecovery(const uint8_t* downloaded)
	{
		g_recovery = RecoveryPlan();
		std::vector<uint8_t> pending;
		PendingHeader header = {};
		bool rankedRegistered = false;
		const PendingRead read = ReadPendingFile(&pending, &header, &rankedRegistered);
		if (read == Pending_None)
		{
			return;
		}
		if (read == Pending_Orphan)
		{
			NetworkStallDiagnostics::IncidentLog("[ResultUpload] recovery: a pending file without a registry serial was found; not trusted, deleted\n");
			DeletePendingFiles("no registry serial");
			return;
		}
		if (read == Pending_Missing)
		{
			g_recovery.action = Rec_Tampered;
			g_recovery.ranked = rankedRegistered;
			NetworkStallDiagnostics::IncidentLog("[ResultUpload] recovery: decision \"%s\" (ranked %d)\n",
				RecoveryName(g_recovery.action), rankedRegistered ? 1 : 0);
			return;
		}

		const uint64_t dTime = SaveTimeOf(downloaded);
		const uint64_t pTime = SaveTimeOf(pending.data());
		std::vector<uint8_t> backup;
		const bool haveBackup = ReadBackup(&backup, nullptr);
		const bool dIsBackup = haveBackup && SameContent(backup, downloaded);
		const std::vector<RollbackDrop> pMissingFromD = FindDrops(pending.data(), downloaded);
		std::vector<RollbackDrop> dMissingFromP = FindDrops(downloaded, pending.data());
		const size_t dLacks = dMissingFromP.size(); // logged below; moved into the plan on Diverged

		if (dTime >= pTime && pMissingFromD.empty())
		{
			g_recovery.action = Rec_Landed;
		}
		else if (pTime > dTime && dMissingFromP.empty() && (!haveBackup || dIsBackup))
		{
			g_recovery.action = Rec_Apply;
		}
		else
		{
			g_recovery.action = Rec_Diverged;
			g_recovery.drops = std::move(dMissingFromP);
		}
		g_recovery.ranked = (header.flags & kPendingRanked) != 0;
		g_recovery.pending = std::move(pending);
		NetworkStallDiagnostics::IncidentLog("[ResultUpload] recovery: pending gen %llu serial %llu, save time %016llX vs download %016llX,"
			" download==backup %d (backup %s), P lacks %zu value(s) of D, D lacks %zu of P -> \"%s\"\n",
			static_cast<unsigned long long>(header.gen), static_cast<unsigned long long>(header.serial),
			static_cast<unsigned long long>(pTime), static_cast<unsigned long long>(dTime),
			dIsBackup ? 1 : 0, haveBackup ? "present" : "missing", dLacks, pMissingFromD.size(),
			RecoveryName(g_recovery.action));
		LogDrops(g_recovery.drops);
	}

	// After the download was accepted (and the backup refreshed to it).
	void ActOnRecovery(void* netManager)
	{
		RecoveryPlan plan = std::move(g_recovery);
		g_recovery = RecoveryPlan();
		switch (plan.action)
		{
		case Rec_Landed:
			DeletePendingFiles("the server already has it");
			return;
		case Rec_Tampered:
			if (plan.ranked)
			{
				g_chargeOwed = true;
				NetworkStallDiagnostics::IncidentLog("[ResultUpload] recovery: the missing pending held a ranked result; one disconnect is charged once the catalog is loaded\n");
			}
			DeletePendingFiles("registered but missing or damaged");
			return;
		case Rec_Diverged:
		{
			// Moved aside, out of the way of new results, never deleted.
			const uint64_t steamId = SteamId();
			SYSTEMTIME now = {};
			GetLocalTime(&now);
			wchar_t name[112];
			swprintf_s(name, L"BBCF_IM\\ProfileBackup\\unsent\\pending_%llu_%04u%02u%02u-%02u%02u%02u.dat",
				static_cast<unsigned long long>(steamId), now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
			CreateDirectoryW(GamePathW(L"BBCF_IM\\ProfileBackup\\unsent").c_str(), nullptr);
			{
				const std::lock_guard<std::mutex> lock(g_backupMutex);
				MoveFileExW(PendingPath(steamId).c_str(), GamePathW(name).c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED);
			}
			NetworkStallDiagnostics::IncidentLog("[ResultUpload] recovery: the unsent profile is kept as %ls\n", name);
			DeletePendingFiles("moved to ProfileBackup\\unsent");
			if (!g_divergedNotified)
			{
				g_divergedNotified = true;
				Notify(L("Your last results from this PC couldn't be sent: the server has a newer profile, played somewhere else. They are kept in BBCF_IM\\ProfileBackup\\unsent."));
			}
			return;
		}
		case Rec_Apply:
		{
			uint8_t* const blob = OwnBlob(netManager);
			const int results = static_cast<int>(ProfileSync::MatchCount(plan.pending.data()) - ProfileSync::MatchCount(blob));
			std::vector<uint8_t> downloaded(blob, blob + kProfileSize);
			memcpy(blob, plan.pending.data(), kProfileSize);
			// FUN_004A1DD0, the game's own post-download step, as for the backup restore.
			if (Game<BlobIntFn>(ADDR_DCodePayloadValidator)(blob) == 0 || LoaderState(blob) != kLoaderFromServer)
			{
				NetworkStallDiagnostics::IncidentLog("[ResultUpload] recovery: the pending profile was rejected by the game's validator; the server's profile is put back, the file stays\n");
				memcpy(blob, downloaded.data(), kProfileSize);
				Game<BlobIntFn>(ADDR_DCodePayloadValidator)(blob);
				return;
			}
			NetworkStallDiagnostics::IncidentLog("[ResultUpload] recovery: the pending profile (%d result(s) more than the server's) is in the profile; uploading it\n", results);
			ResultUpload::NoteRecoveredResults(results > 0 ? results : 0);
			// A ranked pending file stays ranked: its 0x37 charge adds no ranked match, so the
			// count against the download would not see it.
			ResultUpload::RequestSnapshot("results from the last session", plan.ranked);
			return;
		}
		default:
			return;
		}
	}

	// At the end of the sync (the catalog is loaded by then): a disconnect owed for a missing
	// pending ranked result.
	void ChargeOwedDisconnect(void* netManager)
	{
		if (!g_chargeOwed)
		{
			return;
		}
		g_chargeOwed = false;
		if (!ProfileSync::OwnProfileIsReal())
		{
			return;
		}
		uint8_t* const blob = OwnBlob(netManager);
		const int32_t before = *reinterpret_cast<const int32_t*>(blob + 0xC0);
		Game<BlobFn>(ADDR_ProfileApplyDisconnectPenalty)(blob);
		const int32_t after = *reinterpret_cast<const int32_t*>(blob + 0xC0);
		NetworkStallDiagnostics::IncidentLog("[ResultUpload] recovery: disconnect charged for a deleted or damaged pending ranked result (points %d -> %d); uploading\n",
			before, after);
		Notify(L("The saved result of your last ranked match was missing or changed on this PC, so it counts as a disconnect, the same as leaving a ranked match."));
		ResultUpload::RequestSnapshot("disconnect charged for a missing pending result", true);
	}

	// ---- The failure path ----

	enum FetchOutcome
	{
		Outcome_NoData,   // the server answered and holds nothing (result 9)
		Outcome_Refused,  // refused / HTTP error, usually a dropped session (result 0xB)
		Outcome_NoAnswer, // nothing within the download's 3 x 3 s
	};

	const char* OutcomeName(FetchOutcome outcome)
	{
		switch (outcome)
		{
		case Outcome_NoData:   return "server has no data";
		case Outcome_Refused:  return "request refused";
		default:               return "no answer";
		}
	}

	int g_testFailuresDone = 0;
	bool g_testFailureActive = false;

	FetchOutcome ClassifyFailure()
	{
		if (g_testFailureActive)
		{
			return Outcome_Refused;
		}
		const int32_t* const result = reinterpret_cast<const int32_t*>(Base() + ADDR_WorkMgrResult);
		const int32_t value = IsBadReadPtr(result, sizeof(int32_t)) ? 0 : *result;
		if (value == kWorkReadNoData) return Outcome_NoData;
		if (value == kWorkRequestFailed) return Outcome_Refused;
		return Outcome_NoAnswer;
	}

	int g_autoRetries = 0;
	ULONGLONG g_retryAtMs = 0;

	void ResetRetries()
	{
		g_autoRetries = 0;
		g_retryAtMs = 0;
	}

	void StartFetch(uint8_t* task, void* netManager)
	{
		uint8_t* const blob = OwnBlob(netManager);
		Game<BlobFn>(ADDR_ProfileLoaderReset)(blob);
		Game<NetManagerVoidFn>(ADDR_OwnProfileFetchStart)(netManager);
		Field(task, kTaskTimer) = kFetchFrames;
		SetOwn(Own_Loading, "download started");
	}

	bool RestoreBackup(void* netManager)
	{
		std::vector<uint8_t> backup;
		SYSTEMTIME saved = {};
		if (!Settings::settingsIni.profileBackup || !ReadBackup(&backup, &saved))
		{
			return false;
		}
		uint64_t mark = 0;
		if (ReadMark(SteamId(), &mark) && SaveTimeOf(backup.data()) < mark)
		{
			NetworkStallDiagnostics::IncidentLog("[ProfileSync] backup is older than a profile this machine already confirmed; not restored\n");
			return false;
		}
		uint8_t* const blob = OwnBlob(netManager);
		memcpy(blob, backup.data(), kProfileSize);
		// FUN_004A1DD0: the game's own post-download step - verifies the checksum, applies
		// its fix-ups and marks the loader as loaded from the server.
		if (Game<BlobIntFn>(ADDR_DCodePayloadValidator)(blob) == 0 || LoaderState(blob) != kLoaderFromServer)
		{
			NetworkStallDiagnostics::IncidentLog("[ProfileSync] backup rejected by the game's validator\n");
			return false;
		}
		char when[64];
		snprintf(when, sizeof(when), "%04u-%02u-%02u %02u:%02u",
			saved.wYear, saved.wMonth, saved.wDay, saved.wHour, saved.wMinute);
		NetworkStallDiagnostics::IncidentLog("[ProfileSync] restored the profile from the backup saved %s; uploading it\n", when);
		char text[512];
		snprintf(text, sizeof(text),
			L("The profile server has no profile for this account. Restored it from the local backup saved %s and uploaded it.").c_str(),
			when);
		Notify(text);
		return true;
	}

	// The player asked to go back to a pre-update snapshot. Runs once the server copy has
	// loaded, so the session is healthy; the caller then uploads it. The server copy being
	// replaced is kept first, so this can be undone the same way.
	bool RestoreSnapshot(const std::string& version, void* netManager)
	{
		DeleteFileW(PendingSnapshotMarker().c_str()); // once, even if what follows fails
		const uint64_t steamId = SteamId();
		std::vector<uint8_t> snapshot;
		if (steamId == 0 || !ReadProfileFile(SnapshotProfilePath(version, steamId), &snapshot, nullptr))
		{
			NetworkStallDiagnostics::IncidentLog("[ProfileSync] snapshot restore from before %s: no usable snapshot for this account\n", version.c_str());
			Notify(L("Couldn't restore your network profile: there is no snapshot for this Steam account."));
			return false;
		}

		uint8_t* const blob = OwnBlob(netManager);
		SYSTEMTIME now = {};
		GetLocalTime(&now);
		wchar_t name[96];
		swprintf_s(name, L"BBCF_IM\\ProfileBackup\\replaced\\profile_%llu_%04u%02u%02u-%02u%02u%02u.dat",
			static_cast<unsigned long long>(steamId), now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
		CreateDirectoryW(GamePathW(L"BBCF_IM\\ProfileBackup\\replaced").c_str(), nullptr);
		if (!WriteProfileFile(GamePathW(name), blob, steamId))
		{
			Notify(L("Couldn't restore your network profile: the current one could not be saved first."));
			return false;
		}

		memcpy(blob, snapshot.data(), kProfileSize);
		if (Game<BlobIntFn>(ADDR_DCodePayloadValidator)(blob) == 0 || LoaderState(blob) != kLoaderFromServer)
		{
			NetworkStallDiagnostics::IncidentLog("[ProfileSync] snapshot rejected by the game's validator\n");
			return false;
		}
		SetOwn(Own_RestoredBackup, "pre-update snapshot");
		TusLatch() = 0;
		// The player asked for these lower numbers: they are the new baseline of the rollback
		// check, even if the confirmation of the upload below never reaches us.
		WriteBackup(blob, "pre-update snapshot restored by the player");
		NetworkStallDiagnostics::IncidentLog("[ProfileSync] restored the network profile from the snapshot taken before %s; the replaced one is in %ls; uploading\n",
			version.c_str(), name);
		char text[512];
		snprintf(text, sizeof(text), L("Your network profile was restored to the snapshot taken before %s and is being uploaded.").c_str(), version.c_str());
		Notify(text);
		return true;
	}

	// The download failed. Vanilla jumps straight to "create a new profile?" here.
	void OnFetchFailed(uint8_t* task, void* netManager)
	{
		const FetchOutcome outcome = ClassifyFailure();
		TusLatch() = 1; // as vanilla: nothing may upload or read D-Codes meanwhile
		SetOwn(Own_Failed, OutcomeName(outcome));

		if (g_autoRetries < kMaxAutoRetries)
		{
			const ULONGLONG delay = kRetryDelayMs[g_autoRetries];
			++g_autoRetries;
			NetworkStallDiagnostics::IncidentLog("[ProfileSync] own profile download failed (%s), retry %d/%d in %llu ms\n",
				OutcomeName(outcome), g_autoRetries, kMaxAutoRetries, delay);
			// A refused request is nearly always a session the server dropped, and an
			// empty answer can be one too; a fresh sign-in costs nothing if it was not.
			NetworkStallDiagnostics::RequestRelogin("own profile download failed at network entry");
			if (g_autoRetries == 1)
			{
				Notify(L("Couldn't load your network profile from the server. Retrying..."));
			}
			g_retryAtMs = GetTickCount64() + delay;
			Field(task, kTaskScreen) = kScreenFetching;
			return;
		}

		NetworkStallDiagnostics::IncidentLog("[ProfileSync] own profile download failed (%s) after %d retries\n",
			OutcomeName(outcome), kMaxAutoRetries);

		// The one case the backup exists for: the server answers fine and has nothing.
		// Restored and uploaded, so the server has the profile again.
		if (outcome == Outcome_NoData && !g_testFailureActive && RestoreBackup(netManager))
		{
			SetOwn(Own_RestoredBackup, "server had no data");
			TusLatch() = 0;
			GoTo(task, State_Upload);
			Field(task, kTaskScreen) = kScreenFetching;
			return;
		}

		Notify(HaveBackup()
			? L("The profile server isn't returning your profile right now. Your profile is not lost and is backed up locally. Choose OK to try again.")
			: L("The profile server isn't returning your profile right now. Your profile is not lost. Choose OK to try again; only choose Create New if this account has never played online."));
		GoTo(task, State_AskRetry);
		Field(task, kTaskScreen) = kScreenFetching;
	}

	// ---- The task ----

	// FUN_004B0970, reimplemented. Identical to the game except where marked.
	void __fastcall ProfileSyncTask(uint8_t* task)
	{
		void** const holder = Game<NetInterfaceHolderFn>(ADDR_NetInterfaceHolder)();
		void* const netInterface = *holder;
		void** const vtable = *reinterpret_cast<void***>(netInterface);
		uint8_t* const netObject = static_cast<uint8_t*>(reinterpret_cast<VirtualGetFn>(vtable[0x18 / 4])(netInterface));
		reinterpret_cast<VirtualVoidFn>((*reinterpret_cast<void***>(*holder))[0x1C / 4])(*holder);
		void* const netManager = Game<NetManagerFn>(ADDR_NetManager)();

		const bool entering = Field(task, kTaskEntering) != 0;

		switch (Field(task, kTaskState))
		{
		case State_Start:
			Field(task, kTaskDlcChecked) = 0;
			ResetRetries(); // [mod]
			GoTo(task, State_Fetch);
			Field(task, kTaskScreen) = kScreenNetwork;
			return;

		case State_InitError:
			if (entering)
			{
				ShowDialog(task, kMsgInitError, kButtonOk, 0, 0);
				return;
			}
			if (!DialogBusy(task))
			{
				Game<TaskSwitchFn>(ADDR_NetTaskSwitch)(task, 0xE);
			}
			return;

		case State_Fetch:
		{
			if (entering)
			{
				StartFetch(task, netManager);
				Field(task, kTaskScreen) = kScreenFetching;
				return;
			}

			// [mod] waiting out a retry delay, then the same thing entering does.
			if (g_retryAtMs != 0)
			{
				if (GetTickCount64() >= g_retryAtMs)
				{
					g_retryAtMs = 0;
					StartFetch(task, netManager);
				}
				Field(task, kTaskScreen) = kScreenFetching;
				return;
			}

			int32_t result = Game<FetchPollFn>(ADDR_OwnProfileFetchPoll)(netManager);
			g_testFailureActive = false;
			if (result != kPollPending && g_testFailuresDone < Settings::settingsIni.profileSyncTestFailures)
			{
				// TEST ONLY: leave things exactly as the loader's own failure does.
				++g_testFailuresDone;
				g_testFailureActive = true;
				uint8_t* const blob = OwnBlob(netManager);
				Game<BlobFn>(ADDR_DCodeBlobReset)(blob);
				*reinterpret_cast<int32_t*>(*reinterpret_cast<uint8_t**>(blob + OFFSET_ProfileLoaderPtr) + OFFSET_ProfileLoaderState) = kLoaderFailed;
				result = kPollFailed;
				NetworkStallDiagnostics::IncidentLog("[ProfileSync] TEST: forced own profile download failure %d/%d\n",
					g_testFailuresDone, Settings::settingsIni.profileSyncTestFailures);
			}
			if (result == kPollPending)
			{
				if (--Field(task, kTaskTimer) >= 0)
				{
					Field(task, kTaskScreen) = kScreenFetching;
					return;
				}
				// Out of time for this attempt: vanilla gives up without touching anything.
				TusLatch() = 1;
				SetOwn(Own_Failed, "download timed out"); // [mod]
				GoTo(task, State_InitError);
				Field(task, kTaskScreen) = kScreenFetching;
				return;
			}

			if (Field(netObject, 0xC) != 0 || result < kPollFailed)
			{
				TusLatch() = 0;
				// [mod] remember where the profile came from, and back it up.
				uint8_t* const blob = OwnBlob(netManager);
				if (LoaderState(blob) == kLoaderFromServer)
				{
					SetOwn(Own_FromServer, "downloaded");
					if (g_autoRetries > 0)
					{
						NetworkStallDiagnostics::IncidentLog("[ProfileSync] own profile loaded after %d retr%s\n",
							g_autoRetries, g_autoRetries == 1 ? "y" : "ies");
						Notify(L("Your network profile loaded."));
					}
					TakeSnapshotOnce(blob);
					const std::string restoreFrom = ReadPendingSnapshotRestore();
					if (!restoreFrom.empty() && RestoreSnapshot(restoreFrom, netManager))
					{
						ResetRetries();
						GoTo(task, State_Upload);
						Field(task, kTaskScreen) = kScreenFetching;
						return;
					}
					// [mod] results the last session left unconfirmed: decided against the
					// backup as it is before this download refreshes it.
					ResultUpload::OnProfileDownloaded(blob);
					if (ResultUpload::Installed())
					{
						PrepareRecovery(blob);
					}
					// [mod] a download that went down against the backup must not replace it.
					switch (CheckDownload(blob))
					{
					case Check_Ask:
						// The question comes first; the pending file stays for the next entry.
						g_recovery = RecoveryPlan();
						TusLatch() = 1; // as while a download fails: nothing uploads meanwhile
						SetOwn(Own_AwaitingChoice, "looks wiped or rolled back");
						ResetRetries();
						GoTo(task, State_AskRollback);
						Field(task, kTaskScreen) = kScreenFetching;
						return;
					case Check_Accepted:
						WriteBackup(blob, "downloaded; the player kept this profile before");
						break;
					case Check_Untouched:
						break;
					default:
						WriteBackup(blob, "downloaded from the server");
						PushRing(blob);
						break;
					}
					// [mod] after the backup took the server's copy: the pending one may
					// now replace it in the profile (and goes up as a new snapshot).
					ActOnRecovery(netManager);
				}
				else
				{
					SetOwn(Own_Failed, "accepted without a profile");
				}
				ResetRetries();
				GoTo(task, State_Done);
				Field(task, kTaskScreen) = kScreenFetching;
				return;
			}

			// [mod] vanilla: try Save/bbdc.dat, else build a blank profile and ask
			// "create a new profile?" (state 7). See OnFetchFailed.
			OnFetchFailed(task, netManager);
			return;
		}

		case State_Upload:
		case State_UploadAfterDlc:
		{
			uint8_t* const blob = OwnBlob(netManager);
			const bool afterDlc = Field(task, kTaskState) == State_UploadAfterDlc;
			if (entering)
			{
				// FUN_004A96D0, behind the upload guard below.
				if (Game<UploadFn>(ADDR_UploadOwnProfile)(task) >= kPollFailed)
				{
					GoTo(task, afterDlc ? State_Done : State_InitError);
				}
				Field(task, kTaskTimer) = kFetchFrames;
				Field(task, kTaskScreen) = kScreenUploading;
				return;
			}

			--Field(task, kTaskTimer);
			void* const transfer = Game<SingletonFn>(ADDR_OnlineStorageTransferSingleton)();
			const int32_t result = Game<UploadPollFn>(ADDR_OwnProfileUploadPoll)(transfer, blob);
			if (afterDlc)
			{
				if (result != kPollPending || Field(task, kTaskTimer) < 0)
				{
					GoTo(task, State_Done);
				}
				Field(task, kTaskScreen) = kScreenUploading;
				return;
			}
			if (result == kPollPending)
			{
				if (Field(task, kTaskTimer) >= 0)
				{
					Field(task, kTaskScreen) = kScreenUploading;
					return;
				}
				GoTo(task, State_InitError);
			}
			else
			{
				GoTo(task, result < kPollFailed ? State_Done : State_InitError);
			}
			Field(task, kTaskScreen) = kScreenUploading;
			return;
		}

		case State_AskRollback:
		{
			// [mod] the overlay asks; ProfileSync::AnswerRollback hands the answer over.
			Field(task, kTaskScreen) = kScreenFetching;
			const int answer = g_rollbackAnswer.exchange(kNoAnswer);
			if (answer == kNoAnswer)
			{
				return;
			}
			if (answer >= 0 && RestoreChosenBackup(answer, netManager))
			{
				SetOwn(Own_RestoredBackup, "the player chose a backup over a rolled-back download");
				TusLatch() = 0;
				ClearQuestion();
				GoTo(task, State_Upload);
				return;
			}
			KeepServerProfile(answer < 0);
			ClearQuestion();
			GoTo(task, State_Done);
			return;
		}

		case State_AskCreate:
			// Unreachable from this task; kept so a state written from outside behaves
			// as the game would.
			if (entering)
			{
				ShowDialog(task, kMsgAskCreate, kButtonOk, kButtonCancel, 0);
				return;
			}
			if (!DialogBusy(task))
			{
				if (Field(task, kTaskDialogAnswer) == kButtonOk)
				{
					TusLatch() = 0;
					SetOwn(Own_CreatedByPlayer, "chose create new"); // [mod]
					GoTo(task, State_Upload);
				}
				else
				{
					GoTo(task, State_AskReturn);
				}
			}
			return;

		case State_AskRetry:
			if (entering)
			{
				ShowDialog(task, kMsgAskRetry, kButtonOk, kButtonCancel, kButtonCreateNew);
				return;
			}
			if (!DialogBusy(task))
			{
				const int32_t answer = Field(task, kTaskDialogAnswer);
				if (answer == kButtonOk)
				{
					ResetRetries(); // [mod]
					GoTo(task, State_Fetch);
				}
				else
				{
					GoTo(task, answer == kButtonCancel ? State_AskReturn : State_AskRecreate);
				}
			}
			return;

		case State_AskRecreate:
			if (entering)
			{
				ShowDialog(task, kMsgAskRecreate, kButtonOk, kButtonCancel, 0);
				return;
			}
			if (!DialogBusy(task))
			{
				if (Field(task, kTaskDialogAnswer) == kButtonOk)
				{
					// [mod] vanilla went to the upload with the latch still set and no
					// default built, so it entered online with an empty profile that the
					// mod's latch auto-clear would later upload. Do what was asked.
					uint8_t* const blob = OwnBlob(netManager);
					Game<BlobFn>(ADDR_ProfileBuildDefault)(blob);
					TusLatch() = 0;
					SetOwn(Own_CreatedByPlayer, "confirmed create new twice");
					GoTo(task, State_Upload);
				}
				else
				{
					ResetRetries(); // [mod]
					GoTo(task, State_Fetch);
				}
			}
			return;

		case State_AskRestore:
			// Dormant in the game; nothing enters it.
			if (entering)
			{
				ShowDialog(task, kMsgAskRestore, kButtonOk, kButtonCancel, kButtonCreateNew);
				return;
			}
			if (!DialogBusy(task))
			{
				const int32_t answer = Field(task, kTaskDialogAnswer);
				if (answer == kButtonOk)
				{
					GoTo(task, State_Done);
				}
				else
				{
					GoTo(task, answer == kButtonCancel ? State_AskReturn : State_AskRecreate);
				}
			}
			return;

		case State_AskReturn:
			if (entering)
			{
				ShowDialog(task, kMsgAskReturn, kButtonOk, kButtonCancel, 0);
				return;
			}
			if (!DialogBusy(task))
			{
				if (Field(task, kTaskDialogAnswer) == kButtonOk)
				{
					GoTo(task, State_InitError);
				}
				else
				{
					ResetRetries(); // [mod]
					GoTo(task, State_Fetch);
				}
			}
			return;

		case State_DlcQuery:
		{
			void* const transfer = Game<SingletonFn>(ADDR_OnlineStorageTransferSingleton)();
			if (entering)
			{
				Game<ObjectVoidFn>(ADDR_DlcQueryStart)(transfer);
				Field(task, kTaskDlcChecked) = 1;
				Field(task, kTaskScreen) = kScreenNetwork;
				return;
			}
			if (Game<ObjectIntFn>(ADDR_DlcQueryPoll)(transfer) < 0)
			{
				Field(task, kTaskScreen) = kScreenNetwork;
				return;
			}
			Game<ObjectVoidFn>(ADDR_DlcRefresh)(Game<SingletonFn>(ADDR_DlcRefreshHolder)());
			uint8_t* const save = static_cast<uint8_t*>(Game<SingletonFn>(ADDR_DlcFlagsHolder)());
			bool newDlc = false;
			if (save[0x200270] != 0 && static_cast<uint8_t*>(Game<SingletonFn>(ADDR_DlcFlagsHolder)())[0x200271] != 0)
			{
				void* const queue = Game<SingletonFn>(ADDR_MessageQueueHolder)();
				newDlc = Game<MessagePostFn>(ADDR_MessageQueuePost)(queue, 0x20, -1) != 0;
			}
			GoTo(task, newDlc ? State_NewDlcNotice : State_Done);
			Field(netObject, 0x1170) =
				*reinterpret_cast<int32_t*>(static_cast<uint8_t*>(Game<SingletonFn>(ADDR_DlcFlagsHolder)()) + 0x20026C);
			Field(task, kTaskScreen) = kScreenNetwork;
			return;
		}

		case State_DlcNotice:
			if (entering)
			{
				ShowDialog(task, kMsgDlcNotice, kButtonOk, 0, 0);
				return;
			}
			if (!DialogBusy(task))
			{
				bool newDlc = false;
				if (static_cast<uint8_t*>(Game<SingletonFn>(ADDR_DlcFlagsHolder)())[0x200270] != 0 &&
					static_cast<uint8_t*>(Game<SingletonFn>(ADDR_DlcFlagsHolder)())[0x200271] != 0)
				{
					void* const queue = Game<SingletonFn>(ADDR_MessageQueueHolder)();
					newDlc = Game<MessagePostFn>(ADDR_MessageQueuePost)(queue, 0x20, -1) != 0;
				}
				GoTo(task, newDlc ? State_NewDlcNotice : State_Done);
			}
			return;

		case State_NewDlcNotice:
			if (entering)
			{
				ShowDialog(task, kMsgNewDlcNotice, kButtonOk, 0, 0);
				return;
			}
			if (!DialogBusy(task))
			{
				GoTo(task, State_Done);
			}
			return;

		case State_Done:
		{
			uint8_t* const dlcHolder = static_cast<uint8_t*>(Game<SingletonFn>(ADDR_DCodeDlcHolder)());
			void* const dlcState = reinterpret_cast<void*>(*reinterpret_cast<uintptr_t*>(dlcHolder + 0x29C4) + 0x576A8);
			if (Game<ObjectIntFn>(ADDR_DCodeDlcCheck)(dlcState) != 0)
			{
				Game<LogErrorFn>(ADDR_NetLogError)(reinterpret_cast<const char*>(Base() + ADDR_Str_DCodeDLCCheckError));
				GoTo(task, State_UploadAfterDlc);
				Field(task, kTaskScreen) = kScreenNetwork;
				return;
			}
			if (Field(task, kTaskDlcChecked) == 0)
			{
				GoTo(task, State_DlcQuery);
				Field(task, kTaskScreen) = kScreenNetwork;
				return;
			}
			// [mod] the catalog is loaded by now (DLC query above).
			ChargeOwedDisconnect(netManager);
			uint8_t* const session = static_cast<uint8_t*>(Game<SingletonFn>(ADDR_NetSessionInfo)());
			if (Field(session, 0xA854) == 0)
			{
				Field(static_cast<uint8_t*>(Game<SingletonFn>(ADDR_NetSessionInfo)()), 0xA854) = 1;
				Game<VoidFn>(ADDR_NetSessionReady)();
			}
			Game<TaskSwitchFn>(ADDR_NetTaskSwitch)(task, 1);
			Field(task, kTaskScreen) = kScreenNetwork;
			return;
		}

		default:
			return;
		}
	}

	// ---- Upload guard: entry of FUN_004A96D0 ----

	DWORD g_uploadJmpBack = 0;
	int g_uploadBlocked = 0;
	int32_t g_uploadResult = 0;
	bool g_blockNotified = false;

	// 0: let the game's function run; 1: blocked (returns 0, nothing queued); 2: handled by
	// ResultUpload, which returned g_uploadResult. `caller` is the return address of the
	// game's call.
	int __cdecl UploadGuard(uintptr_t caller)
	{
		if (!ProfileSync::OwnProfileSafeToUpload())
		{
			NetworkStallDiagnostics::IncidentLog("[ProfileSync] !!! blocked a profile upload: own profile is %s, loader %d\n",
				OwnName(g_own.load()), LoaderState(reinterpret_cast<uint8_t*>(g_gameVals.playerAvatarBaseAddr)));
			if (!g_blockNotified)
			{
				g_blockNotified = true;
				Notify(L("Blocked an upload of an empty network profile, so it can't overwrite your real profile on the server."));
			}
			return 1;
		}

		// Async result upload: the snapshot, the submit and its confirmation are ResultUpload's.
		if (ResultUpload::Installed())
		{
			g_uploadResult = ResultUpload::OnUploadRequested(caller);
			return 2;
		}

		// The latch makes the game skip the upload by itself; only a real one is copied.
		if (TusLatch() == 0 && Settings::settingsIni.profileBackup && g_gameVals.playerAvatarBaseAddr != 0)
		{
			const uint8_t* const blob = reinterpret_cast<const uint8_t*>(g_gameVals.playerAvatarBaseAddr);
			const std::lock_guard<std::mutex> lock(g_pendingMutex);
			g_pendingUpload.assign(blob, blob + kProfileSize);
		}
		return 0;
	}

	void __declspec(naked) UploadOwnProfileHook()
	{
		__asm
		{
			pushfd
			pushad
			push dword ptr [esp + 24h] // the game's return address, above pushad + pushfd
			call UploadGuard
			add esp, 4
			mov g_uploadBlocked, eax
			popad
			popfd
			cmp g_uploadBlocked, 0
			jne notVanilla
			// the 9 bytes the JMP replaced
			push ebp
			mov ebp, esp
			sub esp, 0D0h
			jmp[g_uploadJmpBack]
		notVanilla:
			cmp g_uploadBlocked, 2
			je handled
			// what the function itself returns when the latch is set: nothing queued
			xor eax, eax
			ret
		handled:
			// the hook sits before the prologue, so a plain ret is the function's own
			mov eax, g_uploadResult
			ret
		}
	}

	// Refuses to patch anything but the exact bytes this was written against.
	bool BytesMatch(uintptr_t rva, const uint8_t* expected, size_t size)
	{
		const uint8_t* const at = reinterpret_cast<const uint8_t*>(Base() + rva);
		return !IsBadReadPtr(at, size) && memcmp(at, expected, size) == 0;
	}
}

void ProfileSync::InstallHooks()
{
	if (!Settings::settingsIni.profileSyncRewrite || g_installed)
	{
		return;
	}

	// FUN_004B0970: push ebx / push esi / push edi / mov esi,ecx / call ..., and the
	// `cmp eax,10h` of its state switch 0x29 bytes in.
	static const uint8_t kTaskHead[] = { 0x53, 0x56, 0x57, 0x8B, 0xF1, 0xE8 };
	static const uint8_t kTaskSwitch[] = { 0x83, 0xF8, 0x10, 0x0F, 0x87 };
	// FUN_004A96D0: push ebp / mov ebp,esp / sub esp,0D0h / mov eax,[__security_cookie]
	static const uint8_t kUploadHead[] = { 0x55, 0x8B, 0xEC, 0x81, 0xEC, 0xD0, 0x00, 0x00, 0x00, 0xA1 };
	if (!BytesMatch(ADDR_ProfileSyncTask, kTaskHead, sizeof(kTaskHead)) ||
		!BytesMatch(ADDR_ProfileSyncTask + 0x29, kTaskSwitch, sizeof(kTaskSwitch)) ||
		!BytesMatch(ADDR_UploadOwnProfile, kUploadHead, sizeof(kUploadHead)))
	{
		LOG(1, "[ProfileSync] game code differs from the RE'd build; profile sync left vanilla\n");
		return;
	}

	// The guard goes in first: without it the rewritten task must not run.
	g_uploadJmpBack = HookManager::SetHook("ProfileUploadGuard",
		static_cast<DWORD>(Base() + ADDR_UploadOwnProfile), static_cast<int>(SIZE_UploadOwnProfilePrologue),
		reinterpret_cast<void*>(UploadOwnProfileHook));
	if (g_uploadJmpBack == 0)
	{
		LOG(1, "[ProfileSync] upload guard not installed; profile sync left vanilla\n");
		return;
	}
	// Our function is entered by the game's own `call`, takes ecx and returns with a plain
	// `ret`, exactly like the original - so the JMP never comes back.
	if (HookManager::SetHook("ProfileSyncTask", static_cast<DWORD>(Base() + ADDR_ProfileSyncTask), 5,
		reinterpret_cast<void*>(ProfileSyncTask)) == 0)
	{
		LOG(1, "[ProfileSync] task replacement not installed; profile sync left vanilla (upload guard stays)\n");
	}
	g_installed = true;
	LOG(1, "[ProfileSync] network-entry profile sync replaced, upload guard installed\n");
	// Shares the upload hook above; only ever with the guard in place.
	ResultUpload::InstallHooks();
}

bool ProfileSync::OwnProfileSafeToUpload()
{
	if (!g_installed)
	{
		return true;
	}
	const int own = g_own.load();
	if (own == Own_Loading || own == Own_Failed || own == Own_AwaitingChoice)
	{
		return false;
	}
	const int32_t loader = LoaderState(reinterpret_cast<const uint8_t*>(g_gameVals.playerAvatarBaseAddr));
	if (loader == kLoaderFailed)
	{
		return false;
	}
	// Every network entry resets the own blob to the default profile with the loader at 0
	// (NetData_ResetAll 0x004A0C50) before signing in. When the sign-in fails the game goes
	// online without running the sync at all, so the blob stays that default while the own
	// state still reads unknown, or "from server" from an earlier entry. The game guards it
	// with the TUS latch ("online, no saves"); clearing that latch and uploading would put a
	// blank profile, rank included, over the real one (2026-12-16, crippov).
	if (loader == kLoaderReset)
	{
		return false;
	}
	if (loader == kLoaderDefault && own != Own_CreatedByPlayer)
	{
		return false;
	}
	return true;
}

void ProfileSync::OnProfileUploadConfirmed()
{
	std::vector<uint8_t> copy;
	{
		const std::lock_guard<std::mutex> lock(g_pendingMutex);
		copy.swap(g_pendingUpload);
	}
	if (copy.size() == kProfileSize)
	{
		// The copy was taken before FUN_004A2740 stamped this upload's save time into the
		// blob; carry it over, so the backup matches what the server now holds.
		if (g_gameVals.playerAvatarBaseAddr != 0)
		{
			memcpy(copy.data() + kProfileSaveTime,
				reinterpret_cast<const uint8_t*>(g_gameVals.playerAvatarBaseAddr) + kProfileSaveTime, sizeof(uint64_t));
		}
		WriteBackup(copy.data(), "upload confirmed by the server");

		// A restore the player chose over a rolled-back download has reached the server.
		std::string incident;
		std::wstring path;
		{
			const std::lock_guard<std::mutex> lock(g_rollbackMutex);
			incident.swap(g_restoreIncident);
			path.swap(g_restoreIncidentPath);
		}
		if (!incident.empty())
		{
			RecordIncident(path, incident, "restore");
			NetworkStallDiagnostics::IncidentLog("[ProfileSync] rollback incident %s: the restored profile is on the server\n", incident.c_str());
		}
	}
}

bool ProfileSync::HasSnapshot(const std::string& version)
{
	const uint64_t steamId = SteamId();
	return steamId != 0 && GetFileAttributesW(SnapshotProfilePath(version, steamId).c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool ProfileSync::ScheduleSnapshotRestore(const std::string& version)
{
	if (!g_installed || !HasSnapshot(version))
	{
		return false;
	}
	HANDLE file = CreateFileW(PendingSnapshotMarker().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE)
	{
		return false;
	}
	DWORD written = 0;
	const std::string line = version + "\n";
	const BOOL ok = WriteFile(file, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
	CloseHandle(file);
	return ok != FALSE;
}

void ProfileSync::CancelSnapshotRestore()
{
	DeleteFileW(PendingSnapshotMarker().c_str());
}

std::string ProfileSync::PendingSnapshotRestore()
{
	return ReadPendingSnapshotRestore();
}

bool ProfileSync::IsInstalled()
{
	return g_installed;
}

bool ProfileSync::PendingRollbackQuestion(RollbackQuestion* out)
{
	RegisterDevCommands();
	const std::lock_guard<std::mutex> lock(g_rollbackMutex);
	if (!g_rollback.active)
	{
		return false;
	}
	if (out != nullptr)
	{
		*out = g_rollback.question;
	}
	return true;
}

void ProfileSync::AnswerRollback(int backup)
{
	const std::lock_guard<std::mutex> lock(g_rollbackMutex);
	if (!g_rollback.active || backup >= static_cast<int>(g_rollback.backups.size()))
	{
		return;
	}
	g_rollback.active = false; // the question goes away; the task acts on its next tick
	const char* const prefix = g_rollback.test ? "TEST: " : "";
	if (backup >= 0)
	{
		NetworkStallDiagnostics::IncidentLog("[ProfileSync] %srollback incident %s: the player chose to restore the %s saved %s\n",
			prefix, g_rollback.incident.c_str(), g_rollback.backups[backup].source, FormatLocal(g_rollback.backups[backup].savedLocal).c_str());
	}
	else
	{
		NetworkStallDiagnostics::IncidentLog("[ProfileSync] %srollback incident %s: the player chose to keep the server's profile\n",
			prefix, g_rollback.incident.c_str());
	}
	if (g_rollback.test)
	{
		// What the real answer would do, without doing it.
		NetworkStallDiagnostics::IncidentLog(backup >= 0
			? "[ProfileSync] TEST: for real, the server's profile would be saved to ProfileBackup\\replaced, this backup put in the profile and uploaded by the game, and the incident recorded once the upload is confirmed. Nothing was changed or sent.\n"
			: "[ProfileSync] TEST: for real, the server's profile would become the backup and the incident be recorded. Nothing is uploaded. Nothing was changed.\n");
		RecordIncident(g_rollback.incidentsPath, g_rollback.incident, backup >= 0 ? "restore" : "keep");
		g_rollback = PendingRollback();
		return;
	}
	g_rollbackAnswer = backup;
}

std::string ProfileSync::RollbackCounterName(int counter)
{
	switch (counter)
	{
	case Counter_RankedMatches:  return L("ranked matches");
	case Counter_RankedWins:     return L("ranked wins");
	case Counter_PlayerMatches:  return L("player matches");
	case Counter_PlayerWins:     return L("player match wins");
	case Counter_OtherMatches:   return L("other online matches");
	case Counter_OtherWins:      return L("other online wins");
	case Counter_BestCharStreak: return L("best win streak");
	case Counter_RankedScore:    return L("ranked score");
	case Counter_BestStreak:     return L("best ranked win streak");
	default:                     return std::string();
	}
}

bool ProfileSync::OwnProfileIsReal()
{
	if (!g_installed || g_gameVals.playerAvatarBaseAddr == 0)
	{
		return false;
	}
	const int own = g_own.load();
	const int32_t loader = LoaderState(reinterpret_cast<const uint8_t*>(g_gameVals.playerAvatarBaseAddr));
	if (own == Own_FromServer || own == Own_RestoredBackup)
	{
		return loader == kLoaderFromServer;
	}
	if (own == Own_CreatedByPlayer)
	{
		return loader == kLoaderFromServer || loader == kLoaderDefault;
	}
	return false;
}

uint64_t ProfileSync::RankedMatchCount(const uint8_t* blob)
{
	Counters c;
	ReadCounters(blob, &c);
	return c.total[Counter_RankedMatches];
}

uint64_t ProfileSync::MatchCount(const uint8_t* blob)
{
	Counters c;
	ReadCounters(blob, &c);
	return c.total[Counter_RankedMatches] + c.total[Counter_PlayerMatches] + c.total[Counter_OtherMatches];
}

bool ProfileSync::WritePendingResult(const uint8_t* sealed, uint64_t gen, bool ranked)
{
	return WritePendingFile(sealed, gen, ranked);
}

void ProfileSync::DeletePendingResult(const char* why)
{
	DeletePendingFiles(why);
}

void ProfileSync::OnProfileUploadConfirmedSnapshot(const uint8_t* sealed)
{
	// Exactly what the server now holds, save time included.
	WriteBackup(sealed, "upload confirmed by the server");
	std::string incident;
	std::wstring path;
	{
		const std::lock_guard<std::mutex> lock(g_rollbackMutex);
		incident.swap(g_restoreIncident);
		path.swap(g_restoreIncidentPath);
	}
	if (!incident.empty())
	{
		RecordIncident(path, incident, "restore");
		NetworkStallDiagnostics::IncidentLog("[ProfileSync] rollback incident %s: the restored profile is on the server\n", incident.c_str());
	}
}
