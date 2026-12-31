#include "hooks_detours.h"
#include "Game/ReplayAi/BotFarm.h"
#include "Game/ReplayAi/BotBuilder.h"

#include "HookManager.h"

#include "Core/interfaces.h"
#include "Core/crashdump.h"
#include "Core/ExitDiagnostics.h"
#include "Core/GameFocus.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "D3D9EXWrapper/ID3D9Wrapper_Sprite.h"
#include "D3D9EXWrapper/ID3DXWrapper_Effect.h"
#include "D3D9EXWrapper/ID3D9EXWrapper.h"
#include "D3D9EXWrapper/ID3D9EXWrapper_Device.h"
#include "Game/FrameStallDiagnostics.h"
#include "Hooks/hooks_bbcf.h"
#include "Network/LobbyFixes.h"
#include "Network/LobbyTrace.h"
#include "Network/RankedListConnectionFilter.h"
#include "SteamApiWrapper/steamApiWrappers.h"
#include "SteamApiWrapper/SteamFree.h"

#include <detours.h>
#include <atomic>
#include <ctime>
#include <intrin.h>
#include <sstream>
#include <tlhelp32.h>
#include <winver.h>

#pragma intrinsic(_ReturnAddress)

#pragma comment(lib, "detours.lib")
#pragma comment(lib, "version.lib")
#pragma comment(lib, "advapi32.lib")

typedef HRESULT(__stdcall* Direct3DCreate9Ex_t)(UINT SDKVersion, IDirect3D9Ex**);
typedef IDirect3D9* (__stdcall* Direct3DCreate9_t)(UINT SDKVersion);
typedef HRESULT(APIENTRY* D3DXCreateEffect_t)(LPDIRECT3DDEVICE9, LPCVOID, UINT, CONST D3DXMACRO*, LPD3DXINCLUDE, DWORD, LPD3DXEFFECTPOOL, LPD3DXEFFECT*, LPD3DXBUFFER*);
typedef HRESULT(WINAPI* D3DXCreateSprite_t)(LPDIRECT3DDEVICE9 pDevice, LPD3DXSPRITE* ppSprite);
typedef SteamAPICall_t(__fastcall* RequestLobbyList_t)(ISteamMatchmaking*);
typedef bool (WINAPI* SteamAPI_Init_t)();
typedef void (__cdecl* SteamAPI_RunCallbacks_t)();
typedef void (__cdecl* SteamAPI_WriteMiniDump_t)(uint32 exceptionCode, void* exceptionInfo, uint32 buildId);
typedef void (__cdecl* SteamAPI_RegisterCallResult_t)(class CCallbackBase* pCallback, SteamAPICall_t hAPICall);
typedef void (__cdecl* SteamAPI_UnregisterCallResult_t)(class CCallbackBase* pCallback, SteamAPICall_t hAPICall);
typedef HWND(__stdcall* CreateWindowExW_t)(DWORD dwExStyle, LPCWSTR lpClassName, LPCWSTR lpWindowName,
	DWORD dwStyle, int X, int Y, int nWidth, int nHeight, HWND hWndParent, HMENU hMenu, HINSTANCE hInstance, LPVOID lpParam);
typedef void* (__cdecl* SteamInternal_CreateInterface_t)(const char* ver);
typedef ISteamClient* (__cdecl* SteamClient_t)();
typedef ISteamUserStats* (__cdecl* SteamUserStats_t)();
typedef ISteamUserStats* (__cdecl* SteamAPI_ISteamClient_GetISteamUserStats_t)(intptr_t instancePtr, HSteamUser hSteamUser, HSteamPipe hSteamPipe, const char* pchVersion);
typedef bool (__cdecl* SteamAPI_ISteamUserStats_StoreStats_t)(intptr_t instancePtr);
typedef SteamAPICall_t (__cdecl* SteamAPI_ISteamUserStats_FindOrCreateLeaderboard_t)(intptr_t instancePtr, const char* pchLeaderboardName, ELeaderboardSortMethod eLeaderboardSortMethod, ELeaderboardDisplayType eLeaderboardDisplayType);
typedef SteamAPICall_t (__cdecl* SteamAPI_ISteamUserStats_FindLeaderboard_t)(intptr_t instancePtr, const char* pchLeaderboardName);
typedef SteamAPICall_t (__cdecl* SteamAPI_ISteamUserStats_UploadLeaderboardScore_t)(intptr_t instancePtr, SteamLeaderboard_t hSteamLeaderboard, ELeaderboardUploadScoreMethod eLeaderboardUploadScoreMethod, int32 nScore, const int32* pScoreDetails, int cScoreDetailsCount);

Direct3DCreate9Ex_t orig_Direct3DCreate9Ex;
Direct3DCreate9_t orig_Direct3DCreate9;

// Set once a Direct3D9ExWrapper exists. The legacy-path promotion in
// hook_Direct3DCreate9 must never produce a second one: every device wrapper
// built from a factory wrapper re-runs placeHooks_bbcf / placeHooks_palette /
// placeHooks_CustomGameModes, and those re-scan for original byte signatures
// that the first run already overwrote with JMPs. One factory per process.
LONG g_d3d9ExFactoryWrapped = 0;

// Defined below; the import-table fallback needs their addresses before that point.
HRESULT __stdcall hook_Direct3DCreate9Ex(UINT sdkVers, IDirect3D9Ex** pD3DEx);
HRESULT __stdcall hook_IatDirect3DCreate9Ex(UINT sdkVers, IDirect3D9Ex** pD3DEx);
D3DXCreateEffect_t orig_D3DXCreateEffect;
D3DXCreateSprite_t orig_D3DXCreateSprite;
RequestLobbyList_t orig_RequestLobbyList;
SteamAPI_Init_t orig_SteamAPI_Init;
SteamAPI_RunCallbacks_t orig_SteamAPI_RunCallbacks;
SteamAPI_WriteMiniDump_t orig_SteamAPI_WriteMiniDump;
SteamAPI_RegisterCallResult_t orig_SteamAPI_RegisterCallResult;
SteamAPI_UnregisterCallResult_t orig_SteamAPI_UnregisterCallResult;
CreateWindowExW_t orig_CreateWindowExW;
SteamInternal_CreateInterface_t orig_SteamInternal_CreateInterface;
SteamClient_t orig_SteamClient;
SteamUserStats_t orig_SteamUserStats;
SteamAPI_ISteamClient_GetISteamUserStats_t orig_SteamAPI_ISteamClient_GetISteamUserStats;
SteamAPI_ISteamUserStats_StoreStats_t orig_SteamAPI_ISteamUserStats_StoreStats;
SteamAPI_ISteamUserStats_FindOrCreateLeaderboard_t orig_SteamAPI_ISteamUserStats_FindOrCreateLeaderboard;
SteamAPI_ISteamUserStats_FindLeaderboard_t orig_SteamAPI_ISteamUserStats_FindLeaderboard;
SteamAPI_ISteamUserStats_UploadLeaderboardScore_t orig_SteamAPI_ISteamUserStats_UploadLeaderboardScore;

namespace
{
	constexpr SteamLeaderboard_t kRankAllLeaderboardHandle = static_cast<SteamLeaderboard_t>(1759932);

	// ---------------------------------------------------------------------
	// Hook installation diagnostics.
	//
	// "Successfully hooked X" only ever meant "GetProcAddress returned an
	// address"; the DetourFunction result was never checked, so a silently
	// failed detour was indistinguishable from a working one in DEBUG.txt.
	// These helpers report which module we actually patched, what the
	// prologue looked like before and after, and whether the trampoline
	// came back non-null.
	// ---------------------------------------------------------------------

	std::string FormatBytes(const BYTE* bytes, size_t count)
	{
		static const char* kHex = "0123456789ABCDEF";
		std::string out;
		out.reserve(count * 3);
		for (size_t i = 0; i < count; ++i)
		{
			if (i)
			{
				out.push_back(' ');
			}
			out.push_back(kHex[(bytes[i] >> 4) & 0xF]);
			out.push_back(kHex[bytes[i] & 0xF]);
		}
		return out;
	}

	// Reads up to 16 bytes at addr without faulting on unreadable pages.
	bool ReadPrologue(PBYTE addr, BYTE* out, size_t count)
	{
		if (!addr)
		{
			return false;
		}

		SIZE_T read = 0;
		if (!ReadProcessMemory(GetCurrentProcess(), addr, out, count, &read) || read != count)
		{
			return false;
		}
		return true;
	}

	void LogPrologue(PBYTE addr, const char* funcName, const char* phase)
	{
		BYTE bytes[16] = {};
		if (!ReadPrologue(addr, bytes, sizeof(bytes)))
		{
			LOG(2, "[HookDiag] %s prologue %s: <unreadable at 0x%p>\n", funcName, phase, addr);
			return;
		}
		LOG(2, "[HookDiag] %s prologue %s: %s\n", funcName, phase, FormatBytes(bytes, sizeof(bytes)).c_str());
		// Someone hooked it before us: where their jump goes, and what owns that memory (2026-11-21: a
		// launch whose Direct3DCreate9Ex was already E9-patched never let the mod see the device, while
		// launches with d3d9's own bytes there all did; the target was in no module loaded at the time).
		if (bytes[0] == 0xE9)
		{
			const PBYTE target = addr + 5 + *reinterpret_cast<const int32_t*>(bytes + 1);
			MEMORY_BASIC_INFORMATION mbi = {};
			char owner[MAX_PATH] = "<no module>";
			if (VirtualQuery(target, &mbi, sizeof(mbi)) && mbi.AllocationBase)
				GetModuleFileNameA(static_cast<HMODULE>(mbi.AllocationBase), owner, sizeof(owner));
			BYTE there[16] = {};
			const bool readable = ReadPrologue(target, there, sizeof(there));
			LOG(0, "[HookDiag] %s was already hooked (%s): jump to 0x%p, allocation 0x%p (%s, protect 0x%lX, type 0x%lX), bytes there %s\n",
				funcName, phase, target, mbi.AllocationBase, owner, mbi.Protect, mbi.Type,
				readable ? FormatBytes(there, sizeof(there)).c_str() : "<unreadable>");
		}
	}

	// A stock d3d9.dll reports CompanyName "Microsoft Corporation". A wrapper
	// (dgVoodoo, DXVK, ReShade, an OEM shim) almost never does, so this one
	// line usually identifies a hijacked module without anyone having to go
	// looking through the game folder by hand.
	std::string GetFileVersionSummary(const char* path)
	{
		DWORD ignored = 0;
		const DWORD size = GetFileVersionInfoSizeA(path, &ignored);
		if (!size)
		{
			return "<no version info>";
		}

		std::string buffer(size, '\0');
		if (!GetFileVersionInfoA(path, 0, size, &buffer[0]))
		{
			return "<version info read failed>";
		}

		struct LangCodePage { WORD language; WORD codePage; };
		LangCodePage* translation = nullptr;
		UINT translationLen = 0;
		if (!VerQueryValueA(&buffer[0], "\\VarFileInfo\\Translation",
			reinterpret_cast<LPVOID*>(&translation), &translationLen) || translationLen < sizeof(LangCodePage))
		{
			return "<no translation block>";
		}

		char subBlock[64] = {};
		std::ostringstream out;
		const char* kFields[] = { "CompanyName", "ProductName", "FileVersion", "FileDescription" };
		for (const char* field : kFields)
		{
			sprintf_s(subBlock, "\\StringFileInfo\\%04x%04x\\%s",
				translation->language, translation->codePage, field);

			char* value = nullptr;
			UINT valueLen = 0;
			if (VerQueryValueA(&buffer[0], subBlock, reinterpret_cast<LPVOID*>(&value), &valueLen) && value)
			{
				out << field << "='" << value << "' ";
			}
		}

		const std::string result = out.str();
		return result.empty() ? "<no string fields>" : result;
	}

	// Names the module that owns an arbitrary code address. This is what turns
	// "the prologue jumps to 0x74EE5AF0" into an actual culprit.
	std::string DescribeAddressOwner(PBYTE addr)
	{
		if (!addr)
		{
			return "<null>";
		}

		HMODULE owner = nullptr;
		if (!GetModuleHandleExA(
			GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCSTR>(addr), &owner) || !owner)
		{
			return "<no owning module - heap/trampoline>";
		}

		char path[MAX_PATH] = {};
		if (!GetModuleFileNameA(owner, path, MAX_PATH))
		{
			strcpy_s(path, "<unknown>");
		}

		std::ostringstream out;
		out << "module='" << path << "' base=0x" << std::hex << (void*)owner
			<< " offset=+0x" << (DWORD)(addr - (PBYTE)owner);
		return out.str();
	}

	// If addr starts with a relative JMP (E9), decode it and report where it
	// actually lands and who owns that code.
	void LogJumpTarget(PBYTE addr, const char* funcName, const char* phase)
	{
		BYTE bytes[5] = {};
		if (!ReadPrologue(addr, bytes, sizeof(bytes)))
		{
			return;
		}

		if (bytes[0] != 0xE9)
		{
			LOG(0, "[HookDiag] %s (%s) does not start with a JMP - not currently hooked\n",
				funcName, phase);
			return;
		}

		LONG rel = 0;
		memcpy(&rel, &bytes[1], sizeof(rel));
		PBYTE target = addr + 5 + rel;
		LOG(0, "[HookDiag] %s (%s) JMPs to 0x%p -> %s\n",
			funcName, phase, target, DescribeAddressOwner(target).c_str());
	}

	void LogModuleIdentity(const char* moduleName)
	{
		HMODULE hModule = GetModuleHandleA(moduleName);
		if (!hModule)
		{
			LOG(0, "[HookDiag] Module '%s' is NOT loaded\n", moduleName);
			return;
		}

		char path[MAX_PATH] = {};
		if (!GetModuleFileNameA(hModule, path, MAX_PATH))
		{
			strcpy_s(path, "<GetModuleFileNameA failed>");
			LOG(0, "[HookDiag] Module '%s' base=0x%p path='%s'\n", moduleName, hModule, path);
			return;
		}

		LOG(0, "[HookDiag] Module '%s' base=0x%p path='%s'\n", moduleName, hModule, path);
		LOG(0, "[HookDiag] Module '%s' version: %s\n", moduleName, GetFileVersionSummary(path).c_str());
	}

	// Full loaded-module dump. On a stock install this is noise; on a broken
	// one it is the fastest way to spot a proxy d3d9/dxgi, an injected
	// overlay, or a translation layer sitting between the game and the
	// module we patched.
	void LogLoadedModules(const char* phase)
	{
		HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
		if (snapshot == INVALID_HANDLE_VALUE)
		{
			LOG(0, "[HookDiag] Module snapshot (%s) failed err=0x%08X\n", phase, GetLastError());
			return;
		}

		// This project builds with UNICODE defined, so MODULEENTRY32 resolves to
		// the W variant and its strings are WCHAR. Narrow-printing them yields
		// one character per field, so convert explicitly.
		MODULEENTRY32W entry = {};
		entry.dwSize = sizeof(entry);
		int count = 0;
		if (Module32FirstW(snapshot, &entry))
		{
			do
			{
				char name[MAX_PATH] = {};
				char path[MAX_PATH] = {};
				WideCharToMultiByte(CP_UTF8, 0, entry.szModule, -1, name, sizeof(name), nullptr, nullptr);
				WideCharToMultiByte(CP_UTF8, 0, entry.szExePath, -1, path, sizeof(path), nullptr, nullptr);

				LOG(2, "[HookDiag][%s] Module[%d] base=0x%p size=%u name='%s' path='%s'\n",
					phase, count, entry.modBaseAddr, entry.modBaseSize, name, path);
				count++;
			} while (Module32NextW(snapshot, &entry));
		}
		CloseHandle(snapshot);
		LOG(0, "[HookDiag][%s] Loaded module count=%d\n", phase, count);
	}

	// Filenames that, sitting next to BBCF.exe, mean something is intercepting
	// the graphics or input path before the mod ever sees it.
	bool IsKnownWrapperDll(const std::string& lowerName)
	{
		static const char* kWrappers[] = {
			"d3d9.dll", "d3d8.dll", "d3d10.dll", "d3d11.dll", "d3d12.dll",
			"dxgi.dll", "opengl32.dll", "ddraw.dll", "dsound.dll", "winmm.dll",
			"version.dll", "xinput1_3.dll", "xinput1_4.dll", "xinput9_1_0.dll",
			"reshade.dll", "reshade32.dll", "reshade64.dll",
			"dgvoodoo.dll", "dxvk.dll", "nvapi.dll", "nvapi64.dll",
		};

		for (const char* wrapper : kWrappers)
		{
			if (lowerName == wrapper)
			{
				return true;
			}
		}
		return false;
	}

	// Lists every DLL/ASI sitting next to BBCF.exe, flagging the ones that are
	// known proxy names. Answers "do you have ReShade or dgVoodoo installed?"
	// without having to ask the reporter to go check.
	void LogGameFolderContents()
	{
		char exePath[MAX_PATH] = {};
		if (!GetModuleFileNameA(nullptr, exePath, MAX_PATH))
		{
			LOG(0, "[HookDiag] GetModuleFileNameA(NULL) failed err=0x%08X\n", GetLastError());
			return;
		}

		std::string folder(exePath);
		const size_t slash = folder.find_last_of("\\/");
		if (slash == std::string::npos)
		{
			LOG(0, "[HookDiag] Could not derive game folder from '%s'\n", exePath);
			return;
		}
		folder.erase(slash);

		LOG(0, "[HookDiag] Game exe='%s'\n", exePath);
		LOG(0, "[HookDiag] Game folder='%s'\n", folder.c_str());

		const std::string pattern = folder + "\\*.*";
		WIN32_FIND_DATAA findData = {};
		HANDLE find = FindFirstFileA(pattern.c_str(), &findData);
		if (find == INVALID_HANDLE_VALUE)
		{
			LOG(0, "[HookDiag] Game folder enumeration failed err=0x%08X\n", GetLastError());
			return;
		}

		int wrapperCount = 0;
		do
		{
			if (findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
			{
				continue;
			}

			std::string name(findData.cFileName);
			std::string lowerName;
			lowerName.reserve(name.size());
			for (char c : name)
			{
				lowerName.push_back(static_cast<char>(tolower(static_cast<unsigned char>(c))));
			}

			const bool isDll = lowerName.size() > 4 &&
				(lowerName.compare(lowerName.size() - 4, 4, ".dll") == 0 ||
				 lowerName.compare(lowerName.size() - 4, 4, ".asi") == 0);
			if (!isDll)
			{
				continue;
			}

			const bool isWrapper = IsKnownWrapperDll(lowerName);
			const std::string fullPath = folder + "\\" + name;
			LOG(0, "[HookDiag] GameFolderDll%s name='%s' size=%u version: %s\n",
				isWrapper ? " [KNOWN WRAPPER NAME]" : "",
				name.c_str(), findData.nFileSizeLow,
				GetFileVersionSummary(fullPath.c_str()).c_str());

			if (isWrapper)
			{
				wrapperCount++;
			}
		} while (FindNextFileA(find, &findData));

		FindClose(find);
		LOG(0, "[HookDiag] Game folder wrapper-named DLL count=%d\n", wrapperCount);
	}

	// GetVersionEx lies under compatibility shims; RtlGetVersion does not,
	// which matters when the report is "my PC came with a custom mini Windows".
	void LogOsVersion()
	{
		typedef LONG(WINAPI* RtlGetVersion_t)(PRTL_OSVERSIONINFOW);

		HMODULE hNtdll = GetModuleHandleA("ntdll.dll");
		RtlGetVersion_t pRtlGetVersion = hNtdll
			? (RtlGetVersion_t)GetProcAddress(hNtdll, "RtlGetVersion")
			: nullptr;

		if (!pRtlGetVersion)
		{
			LOG(0, "[HookDiag] RtlGetVersion unavailable\n");
			return;
		}

		RTL_OSVERSIONINFOW info = {};
		info.dwOSVersionInfoSize = sizeof(info);
		if (pRtlGetVersion(&info) != 0)
		{
			LOG(0, "[HookDiag] RtlGetVersion failed\n");
			return;
		}

		LOG(0, "[HookDiag] OS version %u.%u build %u platform=%u\n",
			info.dwMajorVersion, info.dwMinorVersion, info.dwBuildNumber, info.dwPlatformId);

		BOOL isWow64 = FALSE;
		IsWow64Process(GetCurrentProcess(), &isWow64);
		LOG(0, "[HookDiag] WOW64=%d\n", isWow64 ? 1 : 0);
	}

	// GPU name via EnumDisplayDevices, driver version/date/provider straight
	// from the display class registry key. Neither needs a working D3D device,
	// which is the whole point - the D3D path is what is broken.
	void LogDisplayAdapters()
	{
		DISPLAY_DEVICEA device = {};
		device.cb = sizeof(device);
		// No EDD_GET_DEVICE_INTERFACE_NAME: for adapters that swaps DeviceID
		// from the PCI\VEN_xxxx&DEV_xxxx hardware ID to an interface path,
		// and the hardware ID is what identifies the GPU.
		for (DWORD i = 0; EnumDisplayDevicesA(nullptr, i, &device, 0); ++i)
		{
			LOG(0, "[HookDiag] DisplayAdapter[%u] name='%s' string='%s' id='%s' flags=0x%08X\n",
				i, device.DeviceName, device.DeviceString, device.DeviceID, device.StateFlags);
			device.cb = sizeof(device);
		}

		HKEY classKey = nullptr;
		const char* kDisplayClass =
			"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}";
		if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, kDisplayClass, 0, KEY_READ, &classKey) != ERROR_SUCCESS)
		{
			LOG(0, "[HookDiag] Could not open display class registry key\n");
			return;
		}

		char subKeyName[64] = {};
		DWORD subKeyLen = sizeof(subKeyName);
		for (DWORD i = 0; RegEnumKeyExA(classKey, i, subKeyName, &subKeyLen,
			nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS; ++i)
		{
			subKeyLen = sizeof(subKeyName);

			HKEY driverKey = nullptr;
			if (RegOpenKeyExA(classKey, subKeyName, 0, KEY_READ, &driverKey) != ERROR_SUCCESS)
			{
				continue;
			}

			const char* kValues[] = { "DriverDesc", "DriverVersion", "DriverDate", "ProviderName" };
			std::ostringstream out;
			bool any = false;
			for (const char* valueName : kValues)
			{
				char data[256] = {};
				DWORD dataLen = sizeof(data);
				DWORD type = 0;
				if (RegQueryValueExA(driverKey, valueName, nullptr, &type,
					reinterpret_cast<LPBYTE>(data), &dataLen) == ERROR_SUCCESS && type == REG_SZ)
				{
					out << valueName << "='" << data << "' ";
					any = true;
				}
			}
			RegCloseKey(driverKey);

			if (any)
			{
				LOG(0, "[HookDiag] DisplayDriver[%s] %s\n", subKeyName, out.str().c_str());
			}
		}
		RegCloseKey(classKey);
	}

	void LogD3DDiagnostics(const char* phase)
	{
		LOG(0, "[HookDiag] === D3D diagnostics (%s) ===\n", phase);
		LogModuleIdentity("d3d9.dll");
		LogModuleIdentity("d3dx9_43.dll");
		LogModuleIdentity("dxgi.dll");
		LogModuleIdentity("d3d11.dll");

		HMODULE hM_d3d9 = GetModuleHandleA("d3d9.dll");
		if (hM_d3d9)
		{
			PBYTE pEx = (PBYTE)GetProcAddress(hM_d3d9, "Direct3DCreate9Ex");
			PBYTE pNonEx = (PBYTE)GetProcAddress(hM_d3d9, "Direct3DCreate9");
			LOG(0, "[HookDiag] d3d9 exports: Direct3DCreate9Ex=0x%p Direct3DCreate9=0x%p\n", pEx, pNonEx);
			LogPrologue(pEx, "Direct3DCreate9Ex", phase);
			LogJumpTarget(pEx, "Direct3DCreate9Ex", phase);
			LogPrologue(pNonEx, "Direct3DCreate9", phase);
			LogJumpTarget(pNonEx, "Direct3DCreate9", phase);
		}
	}

	// ---------------------------------------------------------------------
	// Hook eviction watchdog.
	//
	// On at least one reporter's machine another resident hooker owns the
	// d3d9 create functions, we detour over it, and it then re-applies its
	// own patch - silently dropping us out of the call chain before the game
	// ever creates a device. Snapshot what we wrote, then re-check cheaply
	// from the Steam callback pump so the log captures when it happens and
	// who took over.
	// ---------------------------------------------------------------------

	// ---------------------------------------------------------------------
	// Import-table fallback hook.
	//
	// nvd3d9wrap.dll (NVIDIA Optimus) patches the Direct3DCreate9Ex prologue
	// inside d3d9.dll. Both it and us fight over the same 5 bytes, and it
	// re-applies last, so our detour stops being in the call chain. It does
	// NOT touch the game's import table, though - so redirecting the IAT slot
	// the game actually calls through is uncontested and order-independent.
	//
	// The original value we displace still routes through nvd3d9wrap, so
	// Optimus keeps doing its GPU-selection job; we just stop being evicted
	// from the front of the chain.
	// ---------------------------------------------------------------------

	void** g_iatSlotDirect3DCreate9Ex = nullptr;
	Direct3DCreate9Ex_t g_iatDisplacedDirect3DCreate9Ex = nullptr;
	bool g_iatHookInstalled = false;

	// Walks a loaded module's import directory and returns the address of the
	// IAT slot for dllName!funcName, or null if the module does not import it
	// by name (e.g. it resolves the export via GetProcAddress instead).
	void** FindImportSlot(HMODULE module, const char* dllName, const char* funcName)
	{
		if (!module || !dllName || !funcName)
		{
			return nullptr;
		}

		PBYTE base = reinterpret_cast<PBYTE>(module);
		IMAGE_DOS_HEADER* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
		if (dos->e_magic != IMAGE_DOS_SIGNATURE)
		{
			return nullptr;
		}

		IMAGE_NT_HEADERS* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
		if (nt->Signature != IMAGE_NT_SIGNATURE)
		{
			return nullptr;
		}

		const IMAGE_DATA_DIRECTORY& dir =
			nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
		if (!dir.VirtualAddress || !dir.Size)
		{
			return nullptr;
		}

		IMAGE_IMPORT_DESCRIPTOR* desc =
			reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);

		for (; desc->Name; ++desc)
		{
			const char* importedDll = reinterpret_cast<const char*>(base + desc->Name);
			if (_stricmp(importedDll, dllName) != 0)
			{
				continue;
			}

			// OriginalFirstThunk holds the names; FirstThunk is the live IAT.
			// A bound/stripped image can have no name table, in which case we
			// cannot match by name and must give up rather than guess.
			if (!desc->OriginalFirstThunk || !desc->FirstThunk)
			{
				LOG(0, "[HookDiag][IAT] '%s' imported but has no name thunk - cannot match by name\n",
					importedDll);
				continue;
			}

			IMAGE_THUNK_DATA* nameThunk =
				reinterpret_cast<IMAGE_THUNK_DATA*>(base + desc->OriginalFirstThunk);
			IMAGE_THUNK_DATA* addrThunk =
				reinterpret_cast<IMAGE_THUNK_DATA*>(base + desc->FirstThunk);

			for (; nameThunk->u1.AddressOfData; ++nameThunk, ++addrThunk)
			{
				if (IMAGE_SNAP_BY_ORDINAL(nameThunk->u1.Ordinal))
				{
					continue;
				}

				IMAGE_IMPORT_BY_NAME* imported =
					reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + nameThunk->u1.AddressOfData);
				if (strcmp(reinterpret_cast<const char*>(imported->Name), funcName) == 0)
				{
					return reinterpret_cast<void**>(&addrThunk->u1.Function);
				}
			}
		}

		return nullptr;
	}

	// Only accept a slot whose current value lives in a real module and is
	// executable. If it points somewhere we cannot account for, we leave it
	// alone rather than risk corrupting a call the game depends on.
	bool IsPlausibleImportTarget(void* value)
	{
		if (!value)
		{
			return false;
		}

		HMODULE owner = nullptr;
		if (!GetModuleHandleExA(
			GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCSTR>(value), &owner) || !owner)
		{
			return false;
		}

		MEMORY_BASIC_INFORMATION info = {};
		if (!VirtualQuery(value, &info, sizeof(info)) || info.State != MEM_COMMIT)
		{
			return false;
		}

		const DWORD executable = PAGE_EXECUTE | PAGE_EXECUTE_READ |
			PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
		return (info.Protect & executable) != 0;
	}

	// True when the export's prologue is already a JMP into some module other
	// than the one that exports it - i.e. somebody hooked it before we got
	// here, and we are about to patch on top of their patch. Must be called
	// BEFORE our own detour goes in, otherwise the owner is us.
	bool IsExportForeignOwned(PBYTE addr, HMODULE owningModule)
	{
		BYTE bytes[5] = {};
		if (!addr || !ReadPrologue(addr, bytes, sizeof(bytes)) || bytes[0] != 0xE9)
		{
			return false;
		}

		LONG rel = 0;
		memcpy(&rel, &bytes[1], sizeof(rel));
		PBYTE target = addr + 5 + rel;

		HMODULE targetOwner = nullptr;
		if (!GetModuleHandleExA(
			GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCSTR>(target), &targetOwner))
		{
			return false;
		}

		return targetOwner != owningModule;
	}

	bool InstallD3DIatHook(const char* reason)
	{
		if (g_iatHookInstalled)
		{
			return true;
		}

		HMODULE gameModule = GetModuleHandleA(nullptr);
		void** slot = FindImportSlot(gameModule, "d3d9.dll", "Direct3DCreate9Ex");

		// BBCF.exe is Steam-DRM wrapped, so it is not guaranteed that the
		// import we want lives in the main image's table. If it does not,
		// sweep the loaded modules for whoever actually imports it - skipping
		// d3d9 itself and our own DLL (we link d3d9.lib, and patching our own
		// slot would make the hook call itself).
		if (!slot)
		{
			LOG(0, "[HookDiag][IAT] Main image does not import d3d9.dll!Direct3DCreate9Ex by name;"
				" sweeping other modules\n");

			HMODULE selfModule = nullptr;
			GetModuleHandleExA(
				GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCSTR>(&InstallD3DIatHook), &selfModule);
			HMODULE d3d9Module = GetModuleHandleA("d3d9.dll");

			HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
			if (snapshot != INVALID_HANDLE_VALUE)
			{
				MODULEENTRY32W entry = {};
				entry.dwSize = sizeof(entry);
				if (Module32FirstW(snapshot, &entry))
				{
					do
					{
						HMODULE candidate = entry.hModule;
						if (candidate == selfModule || candidate == d3d9Module || candidate == gameModule)
						{
							continue;
						}

						void** found = FindImportSlot(candidate, "d3d9.dll", "Direct3DCreate9Ex");
						if (found)
						{
							char name[MAX_PATH] = {};
							WideCharToMultiByte(CP_UTF8, 0, entry.szExePath, -1, name, sizeof(name), nullptr, nullptr);
							LOG(0, "[HookDiag][IAT] Found slot in '%s'\n", name);
							slot = found;
							break;
						}
					} while (Module32NextW(snapshot, &entry));
				}
				CloseHandle(snapshot);
			}
		}

		if (!slot)
		{
			LOG(0, "[HookDiag][IAT] No import slot for d3d9.dll!Direct3DCreate9Ex anywhere"
				" - fallback unavailable (reason='%s')\n", reason);
			return false;
		}

		void* current = *slot;
		LOG(0, "[HookDiag][IAT] Slot at 0x%p currently -> 0x%p (%s)\n",
			slot, current, DescribeAddressOwner(reinterpret_cast<PBYTE>(current)).c_str());

		if (!IsPlausibleImportTarget(current))
		{
			LOG(0, "[HookDiag][IAT] Slot value is not a plausible code address - refusing to patch\n");
			return false;
		}

		if (current == reinterpret_cast<void*>(&hook_IatDirect3DCreate9Ex))
		{
			LOG(0, "[HookDiag][IAT] Slot already points at our hook\n");
			g_iatHookInstalled = true;
			return true;
		}

		DWORD oldProtect = 0;
		if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProtect))
		{
			LOG(0, "[HookDiag][IAT] VirtualProtect failed err=0x%08X - fallback not installed\n",
				GetLastError());
			return false;
		}

		g_iatDisplacedDirect3DCreate9Ex = reinterpret_cast<Direct3DCreate9Ex_t>(current);
		*slot = reinterpret_cast<void*>(&hook_IatDirect3DCreate9Ex);

		DWORD ignored = 0;
		VirtualProtect(slot, sizeof(void*), oldProtect, &ignored);
		FlushInstructionCache(GetCurrentProcess(), nullptr, 0);

		g_iatSlotDirect3DCreate9Ex = slot;
		g_iatHookInstalled = true;

		LOG(0, "[HookDiag][IAT] Fallback hook INSTALLED (reason='%s'); displaced target 0x%p\n",
			reason, current);
		return true;
	}

	struct WatchedHook
	{
		PBYTE target = nullptr;
		const char* name = nullptr;
		BYTE expected[5] = {};
		bool valid = false;
		bool isDirect3DCreate9Ex = false;
		int reportsRemaining = 5;
	};

	WatchedHook g_watchedD3DCreate9Ex;
	WatchedHook g_watchedD3DCreate9;

	void ArmWatchdog(WatchedHook& watch, PBYTE target, const char* name, bool isDirect3DCreate9Ex = false)
	{
		watch.target = target;
		watch.name = name;
		watch.isDirect3DCreate9Ex = isDirect3DCreate9Ex;
		watch.valid = target && ReadPrologue(target, watch.expected, sizeof(watch.expected));
		if (watch.valid)
		{
			LOG(2, "[HookDiag] Watchdog armed for %s expecting %s\n",
				name, FormatBytes(watch.expected, sizeof(watch.expected)).c_str());
		}
	}

	void CheckWatchdog(WatchedHook& watch)
	{
		if (!watch.valid || watch.reportsRemaining <= 0)
		{
			return;
		}

		BYTE current[5] = {};
		if (!ReadPrologue(watch.target, current, sizeof(current)))
		{
			return;
		}

		if (memcmp(current, watch.expected, sizeof(current)) == 0)
		{
			return;
		}

		watch.reportsRemaining--;
		LOG(0, "[HookDiag] HOOK EVICTED: %s prologue changed from %s to %s\n",
			watch.name,
			FormatBytes(watch.expected, sizeof(watch.expected)).c_str(),
			FormatBytes(current, sizeof(current)).c_str());
		LogJumpTarget(watch.target, watch.name, "evicted");

		// enum: 0 = Off, 1 = Automatic, 2 = Always (settings.def D3D9IatFallbackHook).
		// The detours go in before settings.ini is read, so until it has been the setting
		// reads 0; treat that as the default, Automatic.
		const int iatMode = Settings::settingsFileLoaded ? Settings::settingsIni.d3d9IatFallbackHook : 1;
		if (watch.isDirect3DCreate9Ex && iatMode != 0)
		{
			InstallD3DIatHook("export detour evicted");
		}

		// Track the new value so a second overwrite is reported too, rather
		// than spamming the same transition every frame.
		memcpy(watch.expected, current, sizeof(current));
	}

	void CheckD3DWatchdogs()
	{
		// Two callers now (the early eviction watch and the device watchdog) and their
		// lifetimes can overlap; each check rewrites watch.expected.
		static SRWLOCK lock = SRWLOCK_INIT;
		AcquireSRWLockExclusive(&lock);
		CheckWatchdog(g_watchedD3DCreate9Ex);
		CheckWatchdog(g_watchedD3DCreate9);
		ReleaseSRWLockExclusive(&lock);
	}

	// Catches an eviction while it can still be acted on.
	//
	// The device watchdog below only starts when the game window appears and ticks every
	// 500 ms, so it notices an eviction after the game has already created its device -
	// too late for the import-table fallback to matter. That is exactly how the Optimus
	// fix regressed (Dizarine, 8.8): b079319 moved our factory detour ahead of
	// nvd3d9wrap's, the "already foreign-owned at startup" check stopped seeing it,
	// nvd3d9wrap evicted us 86 ms later, the game window came up at +690 ms, and the
	// watchdog installed the fallback at +1200 ms, after the game had called
	// Direct3DCreate9Ex through Optimus instead of us. No device wrapper, no overlay.
	//
	// So from the moment the detour lands, poll fast until either the device exists (we
	// were called; nothing left to protect) or the fallback is in. A 5-byte compare every
	// few ms for a few seconds; it exits on its own and never runs on a machine where the
	// fallback was installed up front.
	DWORD WINAPI EarlyEvictionWatchThread(LPVOID);
	std::atomic<bool> g_earlyEvictionWatchStarted{ false };

	void StartEarlyEvictionWatch()
	{
		if (g_earlyEvictionWatchStarted.exchange(true))
			return;
		const HANDLE watcher = CreateThread(nullptr, 0, EarlyEvictionWatchThread, nullptr, 0, nullptr);
		if (watcher != nullptr)
			CloseHandle(watcher);
		else
			g_earlyEvictionWatchStarted.store(false);
	}

	DWORD WINAPI EarlyEvictionWatchThread(LPVOID)
	{
		const ULONGLONG start = GetTickCount64();
		for (;;)
		{
			const ULONGLONG elapsed = GetTickCount64() - start;
			CheckD3DWatchdogs();

			if (g_iatHookInstalled || g_interfaces.pD3D9ExWrapper != nullptr || elapsed > 20000)
			{
				LOG(2, "[HookDiag] Early eviction watch done after %llu ms (fallback=%d, device=%d)\n",
					elapsed, g_iatHookInstalled ? 1 : 0, g_interfaces.pD3D9ExWrapper != nullptr ? 1 : 0);
				return 0;
			}

			Sleep(elapsed < 3000 ? 2 : 10);
		}
	}

	// NVIDIA Optimus: nvinit.dll is the AppInit injector for CoProcManager, and
	// nvd3d9wrap.dll is the module that re-patches the d3d9 factory exports shortly after
	// process start. Either being loaded means the export detour is going to be evicted,
	// whatever its prologue happens to look like at the moment we hook it.
	// Test knob, BBCF_IM_SIMULATE_OPTIMUS (unset = off): reproduces Optimus on a machine
	// without it. 90 ms after our detour lands, the Direct3DCreate9Ex export is re-patched
	// to a stand-in for nvd3d9wrap that calls d3d9 without going back through our detour,
	// which is what the real one did on Bishamon's laptop (8.8 log: device created, our
	// hook never reached). 1 = rely on the eviction watch; 2 = also report the injector as
	// loaded, so the fallback goes in up front.
	int SimulatedOptimusMode()
	{
		static const int s_mode = []
		{
			wchar_t value[8] = {};
			return GetEnvironmentVariableW(L"BBCF_IM_SIMULATE_OPTIMUS", value, 8) ? _wtoi(value) : 0;
		}();
		return s_mode;
	}

	bool OptimusInjectorLoaded()
	{
		if (SimulatedOptimusMode() == 2)
			return true;
		return GetModuleHandleA("nvd3d9wrap.dll") != nullptr || GetModuleHandleA("nvinit.dll") != nullptr;
	}

	HRESULT __stdcall SimulatedOptimusDirect3DCreate9Ex(UINT sdkVers, IDirect3D9Ex** pD3DEx)
	{
		LOG(0, "[HookDiag][SimOptimus] Stand-in nvd3d9wrap Direct3DCreate9Ex called\n");
		return orig_Direct3DCreate9Ex(sdkVers, pD3DEx);
	}

	// BBCF_IM_SIMULATE_OPTIMUS_DELAY_MS (default 90): when the stand-in re-patches the export, counted
	// from when its thread starts. A warm Steam-free test copy calls Direct3DCreate9Ex ~40-60 ms after
	// the detour lands, before the default 90 ms, so the eviction then never precedes the device.
	DWORD SimulatedOptimusDelayMs()
	{
		wchar_t value[16] = {};
		return GetEnvironmentVariableW(L"BBCF_IM_SIMULATE_OPTIMUS_DELAY_MS", value, 16) ? (DWORD)_wtoi(value) : 90;
	}

	DWORD WINAPI SimulatedOptimusThread(LPVOID target)
	{
		const DWORD delayMs = SimulatedOptimusDelayMs();
		if (delayMs)
			Sleep(delayMs);
		BYTE* const site = static_cast<BYTE*>(target);
		DWORD oldProtect = 0;
		if (!VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &oldProtect))
			return 0;
		const intptr_t rel = reinterpret_cast<intptr_t>(&SimulatedOptimusDirect3DCreate9Ex) - reinterpret_cast<intptr_t>(site + 5);
		site[0] = 0xE9;
		memcpy(site + 1, &rel, 4);
		DWORD ignored = 0;
		VirtualProtect(site, 5, oldProtect, &ignored);
		FlushInstructionCache(GetCurrentProcess(), site, 5);
		LOG(0, "[HookDiag][SimOptimus] Export re-patched past our detour (mode=%d, %lu ms after its thread started)\n", SimulatedOptimusMode(), delayMs);
		return 0;
	}

	void StartSimulatedOptimus(PBYTE pDirect3DCreate9Ex)
	{
		if (SimulatedOptimusMode() == 0 || !pDirect3DCreate9Ex || !orig_Direct3DCreate9Ex)
			return;
		const HANDLE thread = CreateThread(nullptr, 0, SimulatedOptimusThread, pDirect3DCreate9Ex, 0, nullptr);
		if (thread != nullptr)
			CloseHandle(thread);
	}

	// ---- Late attach (2026-11-21) -------------------------------------------------------------------
	// Some launches never let the mod wrap the game's device: another hooker (Steam's overlay, in the
	// cases seen) had patched Direct3DCreate9Ex before us, the game's device came from a path that
	// reaches neither our export detour nor the import entry, and the game ran with no overlay, no
	// automation and none of the per-frame systems (intro / title screen as far as anything could tell).
	// Hooking order cannot be guaranteed, so the device is also caught by its function table: d3d9's
	// device class has one vtable for every device of the class, so a throwaway device made here (through
	// the chain below our hooks, never wrapped) gives its address. EndScene, Present, PresentEx, Reset and
	// ResetEx are patched there. A call on a device the mod already wraps goes straight on (the wrapper's
	// own calls reach these slots too, so a thread-local guard lets them through); the first call on an
	// Ex device the mod never wrapped adopts it: a Direct3DDevice9ExWrapper is built around it, which
	// places every game hook as at a normal start, and that wrapper's code runs for this and every later
	// call. The intro movie's device (quartz.dll, a non-Ex factory) is never adopted: it is not an Ex device.
	// Every adoption is logged and written to BBCF_IM\Incidents, so it never goes unnoticed again.
	namespace LateAttach
	{
		using EndSceneFn = HRESULT(__stdcall*)(IDirect3DDevice9Ex*);
		using PresentFn = HRESULT(__stdcall*)(IDirect3DDevice9Ex*, const RECT*, const RECT*, HWND, const RGNDATA*);
		using PresentExFn = HRESULT(__stdcall*)(IDirect3DDevice9Ex*, const RECT*, const RECT*, HWND, const RGNDATA*, DWORD);
		using ResetFn = HRESULT(__stdcall*)(IDirect3DDevice9Ex*, D3DPRESENT_PARAMETERS*);
		using ResetExFn = HRESULT(__stdcall*)(IDirect3DDevice9Ex*, D3DPRESENT_PARAMETERS*, D3DDISPLAYMODEEX*);
		constexpr int kReset = 16, kPresent = 17, kEndScene = 42, kPresentEx = 121, kResetEx = 132;

		// The probe devices give the addresses of d3d9's implementations of each method (their vtables are
		// per-device copies on this machine: the Steam overlay copies a device's table to hook it, so no table
		// address identifies the game's device; the function bodies they point to are shared by every device).
		// Each distinct body is detoured once, with its own trampoline (kMaxBodies per method).
		constexpr int kMaxBodies = 4;
		struct Bodies
		{
			void* target[kMaxBodies] = {};
			void* tramp[kMaxBodies] = {};
			int count = 0;
		};
		Bodies g_endScene, g_present, g_presentEx, g_reset, g_resetEx;
		void** g_vtable = nullptr;   // the adopted device's
		std::atomic<bool> g_installing{ false };
		std::string g_pendingLog;   // written after the main thread is resumed

		Direct3DDevice9ExWrapper* g_wrapper = nullptr;   // the adopted device's wrapper
		IDirect3DDevice9Ex* g_device = nullptr;          // the adopted device
		std::atomic<bool> g_installed{ false };
		thread_local bool t_inside = false;               // the wrapper's own call: straight to d3d9

		void WriteIncident(IDirect3DDevice9Ex* dev);
		Direct3DDevice9ExWrapper* For(IDirect3DDevice9Ex* dev);

		template <int K> HRESULT __stdcall EndSceneHook(IDirect3DDevice9Ex* dev)
		{
			Direct3DDevice9ExWrapper* w = For(dev);
			if (!w)
				return reinterpret_cast<EndSceneFn>(g_endScene.tramp[K])(dev);
			t_inside = true;
			const HRESULT hr = w->EndScene();
			t_inside = false;
			return hr;
		}
		template <int K> HRESULT __stdcall PresentHook(IDirect3DDevice9Ex* dev, const RECT* a, const RECT* b, HWND c, const RGNDATA* d)
		{
			Direct3DDevice9ExWrapper* w = For(dev);
			if (!w)
				return reinterpret_cast<PresentFn>(g_present.tramp[K])(dev, a, b, c, d);
			t_inside = true;
			const HRESULT hr = w->Present(a, b, c, d);
			t_inside = false;
			return hr;
		}
		template <int K> HRESULT __stdcall PresentExHook(IDirect3DDevice9Ex* dev, const RECT* a, const RECT* b, HWND c, const RGNDATA* d, DWORD e)
		{
			Direct3DDevice9ExWrapper* w = For(dev);
			if (!w)
				return reinterpret_cast<PresentExFn>(g_presentEx.tramp[K])(dev, a, b, c, d, e);
			t_inside = true;
			const HRESULT hr = w->PresentEx(a, b, c, d, e);
			t_inside = false;
			return hr;
		}
		template <int K> HRESULT __stdcall ResetHook(IDirect3DDevice9Ex* dev, D3DPRESENT_PARAMETERS* p)
		{
			Direct3DDevice9ExWrapper* w = t_inside || !g_wrapper || dev != g_device ? nullptr : g_wrapper;   // never adopt on a Reset
			if (!w)
				return reinterpret_cast<ResetFn>(g_reset.tramp[K])(dev, p);
			t_inside = true;
			const HRESULT hr = w->Reset(p);
			t_inside = false;
			return hr;
		}
		template <int K> HRESULT __stdcall ResetExHook(IDirect3DDevice9Ex* dev, D3DPRESENT_PARAMETERS* p, D3DDISPLAYMODEEX* m)
		{
			Direct3DDevice9ExWrapper* w = t_inside || !g_wrapper || dev != g_device ? nullptr : g_wrapper;
			if (!w)
				return reinterpret_cast<ResetExFn>(g_resetEx.tramp[K])(dev, p, m);
			t_inside = true;
			const HRESULT hr = w->ResetEx(p, m);
			t_inside = false;
			return hr;
		}

		// Detours one body (once) with the K-th hook of its method.
		void HookBody(Bodies& b, void* target, void* const hooks[kMaxBodies], const char* name)
		{
			for (int i = 0; i < b.count; ++i)
				if (b.target[i] == target)
					return;
			if (b.count >= kMaxBodies || !target)
				return;
			const int k = b.count;
			void* tramp = DetourFunction(static_cast<PBYTE>(target), static_cast<PBYTE>(hooks[k]));
			char line[160];
			if (!tramp)
			{
				sprintf_s(line, "[HookDiag][LateAttach] %s at %p could not be detoured\n", name, target);
				g_pendingLog += line;
				return;
			}
			b.target[k] = target;
			b.tramp[k] = tramp;
			b.count = k + 1;
			sprintf_s(line, "[HookDiag][LateAttach] %s body %p detoured (#%d)\n", name, target, k);
			g_pendingLog += line;
		}

		// DetourFunction allocates (operator new), so the main thread must not be suspended while it holds
		// the heap's lock: 2026-12-16 a test copy froze at boot for good that way, main suspended inside
		// malloc (PaletteFolderLoader_ReadSlots) and this thread waiting on the same lock in DetourFunction.
		// A helper thread allocates once with main suspended: if that returns, main holds no heap lock (and
		// cannot take one while suspended); if not, main is resumed and its allocation lets the helper finish.
		HANDLE g_probeGo = nullptr;
		HANDLE g_probeDone = nullptr;
		DWORD WINAPI HeapProbeThread(void*)
		{
			for (;;)
			{
				WaitForSingleObject(g_probeGo, INFINITE);
				void* volatile p = malloc(32);
				free(p);
				SetEvent(g_probeDone);
			}
		}
		bool StartHeapProbe()
		{
			if (g_probeGo) return true;
			g_probeGo = CreateEventW(nullptr, FALSE, FALSE, nullptr);
			g_probeDone = CreateEventW(nullptr, FALSE, FALSE, nullptr);
			if (!g_probeGo || !g_probeDone) return false;
			HANDLE t = CreateThread(nullptr, 64 * 1024, HeapProbeThread, nullptr, 0, nullptr);
			if (!t) return false;
			CloseHandle(t);
			return true;
		}
		// Called with the main thread suspended. False = the heap is held: resume main, then call
		// HeapProbeFinish before probing again.
		bool HeapIsFree()
		{
			SetEvent(g_probeGo);
			return WaitForSingleObject(g_probeDone, 50) == WAIT_OBJECT_0;
		}
		void HeapProbeFinish() { WaitForSingleObject(g_probeDone, 5000); }

		// The game's main thread suspended where it cannot be in the first bytes of any of these functions
		// (a detour rewrites them; this Detours version has no transactions to do it safely itself).
		// Nothing may log or take a lock while it is suspended: it could be holding that lock.
		HANDLE SuspendMainOutside(void* const* targets, int n)
		{
			const DWORD id = ExitDiagnostics::MainThreadId();
			if (!id || id == GetCurrentThreadId())
				return nullptr;
			if (!StartHeapProbe())
				return nullptr;
			HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, id);
			if (!th)
				return nullptr;
			for (int attempt = 0; attempt < 200; ++attempt)
			{
				if (SuspendThread(th) == (DWORD)-1)
					break;
				CONTEXT ctx = {};
				ctx.ContextFlags = CONTEXT_CONTROL;
				bool inside = false;
				if (GetThreadContext(th, &ctx))
					for (int i = 0; i < n; ++i)
						inside = inside || (targets[i] && ctx.Eip >= (DWORD)(uintptr_t)targets[i] && ctx.Eip < (DWORD)(uintptr_t)targets[i] + 16);
				if (!inside)
				{
					if (HeapIsFree())
						return th;
					ResumeThread(th);   // it holds the heap lock: let it finish that allocation
					HeapProbeFinish();
					Sleep(1);
					continue;
				}
				ResumeThread(th);
				Sleep(1);
			}
			CloseHandle(th);
			return nullptr;
		}

		void WriteIncident(IDirect3DDevice9Ex* dev)
		{
			CreateDirectoryW(L"BBCF_IM\\Incidents", nullptr);
			SYSTEMTIME t;
			GetLocalTime(&t);
			wchar_t path[MAX_PATH];
			swprintf_s(path, L"BBCF_IM\\Incidents\\late_device_%04d%02d%02d_%02d%02d%02d.txt", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
			FILE* f = nullptr;
			if (_wfopen_s(&f, path, L"w") == 0 && f)
			{
				fprintf(f, "The game's D3D device reached the mod only through d3d9's own functions (late attach).\n"
					"Device %p, vtable %p. Recent log (the [HookDiag] lines name what hooked Direct3DCreate9Ex first):\n\n%s\n",
					dev, g_vtable, GetRecentLogs().c_str());
				fclose(f);
			}
		}

		// The wrapper for this device, or nullptr when the call is not ours to take.
		Direct3DDevice9ExWrapper* For(IDirect3DDevice9Ex* dev)
		{
			if (t_inside || g_installing.load())
				return nullptr;
			if (g_wrapper)
				return dev == g_device ? g_wrapper : nullptr;
			if (g_interfaces.pD3D9ExWrapper != nullptr)
				return nullptr;   // the normal path wrapped the game's device: these hooks stay out of the way
			// only the game's own kind of device: an Ex device (the intro movie's is not)
			IDirect3DDevice9Ex* ex = nullptr;
			if (FAILED(dev->QueryInterface(__uuidof(IDirect3DDevice9Ex), reinterpret_cast<void**>(&ex))) || !ex)
				return nullptr;
			ex->Release();
			IDirect3D9* factory = nullptr;
			IDirect3D9Ex* factoryEx = nullptr;
			if (SUCCEEDED(dev->GetDirect3D(&factory)) && factory)
			{
				factory->QueryInterface(__uuidof(IDirect3D9Ex), reinterpret_cast<void**>(&factoryEx));
				factory->Release();
			}
			D3DDEVICE_CREATION_PARAMETERS cp = {};
			dev->GetCreationParameters(&cp);
			LOG(0, "[HookDiag][LateAttach] the game's device %p reached us only through d3d9's functions: adopting it "
				"(focus window %p; settings that apply at device creation wait for the next Reset)\n", dev, cp.hFocusWindow);
			if (cp.hFocusWindow)
				AdoptGameWindow(cp.hFocusWindow, true, "late attach");
			IDirect3DDevice9Ex* handle = dev;
			g_device = dev;
			g_vtable = *reinterpret_cast<void***>(dev);
			t_inside = true;   // the wrapper's construction (hook placement) may touch the device
			g_wrapper = new Direct3DDevice9ExWrapper(&handle, nullptr, factoryEx);   // places the game hooks, sets g_interfaces
			t_inside = false;
			WriteIncident(dev);
			return g_wrapper;
		}

		LRESULT CALLBACK DummyProc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }

		// Called once, from the device watchdog thread, when no wrapped device has appeared a few
		// seconds after the game window (see D3DDeviceWatchdogThread).
		void Install()
		{
			if (g_installed.exchange(true))
				return;
			if (BotFarm::IsWorker())
				return;   // hidden copies make only null devices, through our own wrapper (real ones froze the driver there)
			if (!orig_Direct3DCreate9Ex)
			{
				LOG(0, "[HookDiag][LateAttach] not installed: no Direct3DCreate9Ex chain to make the probe device with\n");
				return;
			}
			WNDCLASSW wc = {};
			wc.lpfnWndProc = DummyProc;
			wc.hInstance = GetModuleHandleW(nullptr);
			wc.lpszClassName = L"BBCF_IM_LateAttachProbe";
			RegisterClassW(&wc);
			HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPED, 0, 0, 16, 16, nullptr, nullptr, wc.hInstance, nullptr);
			IDirect3D9Ex* d3d = nullptr;
			// the chain below our detour: whatever hooked the export before us runs, our wrapping does not
			HRESULT hr = hwnd ? orig_Direct3DCreate9Ex(D3D_SDK_VERSION, &d3d) : E_FAIL;
			const DWORD kFlags[] = { D3DCREATE_HARDWARE_VERTEXPROCESSING, D3DCREATE_SOFTWARE_VERTEXPROCESSING,
				D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_MULTITHREADED, D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_MULTITHREADED,
				D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_PUREDEVICE };
			for (DWORD flags : kFlags)
			{
				if (FAILED(hr) || !d3d)
					break;
				D3DPRESENT_PARAMETERS pp = {};
				pp.Windowed = TRUE;
				pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
				pp.BackBufferFormat = D3DFMT_UNKNOWN;
				pp.BackBufferWidth = 16;
				pp.BackBufferHeight = 16;
				pp.hDeviceWindow = hwnd;
				IDirect3DDevice9Ex* dev = nullptr;
				const HRESULT made = d3d->CreateDeviceEx(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd, flags, &pp, nullptr, &dev);
				if (FAILED(made) || !dev)
				{
					LOG(1, "[HookDiag][LateAttach] probe device with flags 0x%lX not made (0x%08lX)\n", flags, (unsigned long)made);
					continue;
				}
				void** vt = *reinterpret_cast<void***>(dev);
				static void* const kEndHooks[kMaxBodies] = { &EndSceneHook<0>, &EndSceneHook<1>, &EndSceneHook<2>, &EndSceneHook<3> };
				static void* const kPresHooks[kMaxBodies] = { &PresentHook<0>, &PresentHook<1>, &PresentHook<2>, &PresentHook<3> };
				static void* const kPresExHooks[kMaxBodies] = { &PresentExHook<0>, &PresentExHook<1>, &PresentExHook<2>, &PresentExHook<3> };
				static void* const kResetHooks[kMaxBodies] = { &ResetHook<0>, &ResetHook<1>, &ResetHook<2>, &ResetHook<3> };
				static void* const kResetExHooks[kMaxBodies] = { &ResetExHook<0>, &ResetExHook<1>, &ResetExHook<2>, &ResetExHook<3> };
				LOG(1, "[HookDiag][LateAttach] probe flags 0x%lX: vtable %p, EndScene %p, PresentEx %p\n", flags, vt, vt[kEndScene], vt[kPresentEx]);
				g_installing = true;   // the probe's own Release must not run through a half-made hook
				void* const targets[5] = { vt[kEndScene], vt[kPresent], vt[kPresentEx], vt[kReset], vt[kResetEx] };
				g_pendingLog.reserve(4096);   // no heap allocation while the main thread is suspended (it may hold the heap lock)
				HANDLE mainThread = SuspendMainOutside(targets, 5);
				if (mainThread || ExitDiagnostics::MainThreadId() == 0)
				{
					HookBody(g_endScene, vt[kEndScene], kEndHooks, "EndScene");
					HookBody(g_present, vt[kPresent], kPresHooks, "Present");
					HookBody(g_presentEx, vt[kPresentEx], kPresExHooks, "PresentEx");
					HookBody(g_reset, vt[kReset], kResetHooks, "Reset");
					HookBody(g_resetEx, vt[kResetEx], kResetExHooks, "ResetEx");
				}
				else
					g_pendingLog += "[HookDiag][LateAttach] the main thread could not be stopped outside d3d9's functions: not hooked\n";
				if (mainThread)
				{
					ResumeThread(mainThread);
					CloseHandle(mainThread);
				}
				g_installing = false;
				if (!g_pendingLog.empty())
				{
					LOG(0, "%s", g_pendingLog.c_str());
					g_pendingLog.clear();
				}
				dev->Release();
			}
			if (g_endScene.count == 0)
				LOG(0, "[HookDiag][LateAttach] not installed: no probe device could be made (0x%08lX)\n", (unsigned long)hr);
			if (d3d)
				d3d->Release();
			if (hwnd)
				DestroyWindow(hwnd);
		}
	}

	// Captures the failure that has so far left no evidence at all.
	//
	// On some cold boots the game comes up with no overlay: our detour is still in
	// place, nothing crashes, and Direct3DCreate9Ex is simply never called. Nothing
	// in the log distinguishes that from a launch that had not reached device
	// creation yet, so every diagnosis of it has been inference from absence - and
	// two of those have already turned out to be wrong.
	//
	// It also finally ticks the eviction watchdogs. They are armed at startup and
	// were never once checked: CheckD3DWatchdogs had no caller anywhere in the
	// codebase, so "another module overwrote our detour" could not be detected even
	// though the code to detect it existed.
	//
	// Started when the game window appears. Read-only with respect to game state,
	// bounded, and reports at most once.
	DWORD WINAPI D3DDeviceWatchdogThread(LPVOID)
	{
		static const DWORD kTickMs = 500;
		static const ULONGLONG kDeadlineMs = 20000;   // generous: a cold boot took 31s to init
		static const ULONGLONG kGiveUpMs = 120000;

		// The late attach's probe devices (up to five, each stopping the main thread) are made only
		// when the normal path has not wrapped the game's device by then: on almost every boot it
		// already has (often before the game window is seen), and the probes cost ~300 ms of
		// device creation while the game loads - more on an integrated GPU.
		static const ULONGLONG kLateAttachGraceMs = 3000;

		const ULONGLONG start = GetTickCount64();
		bool reported = false;
		bool lateAttachAsked = false;
		if (g_interfaces.pD3D9ExWrapper != nullptr)
			LOG(1, "[HookDiag][LateAttach] not needed: the game's device is wrapped already (no probe devices made)\n");

		for (;;)
		{
			Sleep(kTickMs);

			const ULONGLONG elapsed = GetTickCount64() - start;
			CheckD3DWatchdogs();

			if (g_interfaces.pD3D9ExWrapper == nullptr && !lateAttachAsked && elapsed >= kLateAttachGraceMs)
			{
				lateAttachAsked = true;
				LOG(0, "[HookDiag][LateAttach] no wrapped device %llu ms after the game window appeared: installing the late attach\n", elapsed);
				LateAttach::Install();
			}

			if (g_interfaces.pD3D9ExWrapper != nullptr)
			{
				if (LateAttach::g_wrapper)
					LOG(0, "[HookDiag][NoDevice] the device arrived through the late attach after %llu ms\n", elapsed);
				if (reported)
				{
					LOG(0, "[HookDiag][NoDevice] Device wrapper finally appeared after %llu ms - "
					       "the game was slow, not bypassing us.\n", elapsed);
				}
				return 0;
			}

			if (!reported && elapsed >= kDeadlineMs)
			{
				reported = true;
				LOG(0, "[HookDiag][NoDevice] %llu ms after the game window was created there is "
				       "still no D3D device wrapper. The game has not called Direct3DCreate9Ex "
				       "through us. Dumping everything that could explain why.\n", elapsed);

				LogLoadedModules("noDeviceWatchdog");
				LogD3DDiagnostics("noDeviceWatchdog");

				if (g_iatSlotDirect3DCreate9Ex != nullptr)
				{
					LOG(0, "[HookDiag][NoDevice] IAT slot at 0x%p currently -> 0x%p\n",
						g_iatSlotDirect3DCreate9Ex, *g_iatSlotDirect3DCreate9Ex);
				}
				else
				{
					LOG(0, "[HookDiag][NoDevice] No IAT slot was ever located for "
					       "Direct3DCreate9Ex (fallback hook not installed).\n");
				}
			}

			if (elapsed >= kGiveUpMs)
			{
				LOG(0, "[HookDiag][NoDevice] Giving up after %llu ms; no device ever arrived.\n",
					elapsed);
				return 0;
			}
		}
	}

	// Installs a detour and reports the outcome honestly: the trampoline
	// pointer plus a before/after prologue comparison. If the prologue is
	// unchanged after the call, the hook is not live no matter what
	// DetourFunction returned.
	using SetUnhandledExceptionFilter_t = LPTOP_LEVEL_EXCEPTION_FILTER(WINAPI*)(LPTOP_LEVEL_EXCEPTION_FILTER);
	SetUnhandledExceptionFilter_t orig_SetUnhandledExceptionFilter = nullptr;

	// The filter another module asked for. Recorded rather than honoured: we stay
	// installed, and this is kept so the displaced filter is visible in the log and can be
	// chained to later if that ever turns out to be wanted.
	LPTOP_LEVEL_EXCEPTION_FILTER g_displacedTopLevelFilter = nullptr;
	bool g_loggedFilterDisplacement = false;

	LPTOP_LEVEL_EXCEPTION_FILTER WINAPI hook_SetUnhandledExceptionFilter(LPTOP_LEVEL_EXCEPTION_FILTER filter)
	{
		// Defence in depth. Re-entering this hook is the one mistake it cannot survive, and
		// the failure is silent: it eats the thread's stack instead of reporting anything.
		// If a future edit reintroduces a path back into here, this makes it finite.
		static thread_local bool s_inHook = false;
		if (s_inHook)
		{
			return g_displacedTopLevelFilter;
		}
		s_inHook = true;

		const LPTOP_LEVEL_EXCEPTION_FILTER previous = g_displacedTopLevelFilter;

		// Our own installs are not a displacement, so they are not recorded or announced.
		if (filter != &UnhandledExFilter)
		{
			g_displacedTopLevelFilter = filter;

			// One line per process, not per call: the CRT can come through here repeatedly
			// and this must not become the next thing that floods DEBUG.txt.
			if (!g_loggedFilterDisplacement)
			{
				g_loggedFilterDisplacement = true;
				LOG(1, "[Crash] Another module tried to install top-level filter %p; keeping ours.\n", filter);
			}
		}

		// Through the Detours TRAMPOLINE, never through SetUnhandledExceptionFilter itself.
		//
		// This function detours that API, so calling it from in here re-enters this
		// function. The first version did exactly that - it called a one-line helper that
		// wrapped the API, which the optimizer inlined into this frame - and recursed until
		// the thread's 1 MB stack was gone. Confirmed from two crash dumps:
		// 64,437 frames of "push UnhandledExFilter; call [SetUnhandledExceptionFilter]",
		// then a stack overflow, and then the crash handler died on the empty stack before
		// it could write a single line. Steam's own crashhandler.dll installs a top-level
		// filter, so this fired during ordinary play. See docs/CrashCapture.md.
		if (orig_SetUnhandledExceptionFilter != nullptr)
		{
			orig_SetUnhandledExceptionFilter(UnhandledExFilter);
		}

		s_inHook = false;
		return previous;
	}

	PBYTE InstallDetour(PBYTE target, PBYTE hook, const char* funcName)
	{
		if (!target)
		{
			LOG(0, "[HookDiag] %s: no target address, detour NOT installed\n", funcName);
			return nullptr;
		}

		BYTE before[16] = {};
		const bool readBefore = ReadPrologue(target, before, sizeof(before));
		LogPrologue(target, funcName, "pre-detour");

		PBYTE trampoline = (PBYTE)DetourFunction(target, hook);

		if (!trampoline)
		{
			LOG(0, "[HookDiag] DetourFunction FAILED for %s (target=0x%p) - hook is NOT installed\n",
				funcName, target);
		}
		else
		{
			LOG(0, "[HookDiag] DetourFunction OK for %s target=0x%p trampoline=0x%p\n",
				funcName, target, trampoline);
		}

		LogPrologue(target, funcName, "post-detour");

		BYTE after[16] = {};
		if (readBefore && ReadPrologue(target, after, sizeof(after)))
		{
			if (memcmp(before, after, sizeof(before)) == 0)
			{
				LOG(0, "[HookDiag] WARNING: %s prologue UNCHANGED after detour - target is not patched\n",
					funcName);
			}
		}

		return trampoline;
	}

	std::string FormatFlatDetails(const int32* details, int count)
	{
		std::ostringstream out;
		out << "[";
		for (int i = 0; i < 16; ++i)
		{
			if (i != 0)
			{
				out << ",";
			}
			if (details && i < count)
			{
				out << details[i];
			}
			else
			{
				out << "-";
			}
		}
		out << "]";
		return out.str();
	}

	std::string GetFlatLeaderboardLabel(SteamLeaderboard_t handle)
	{
		const std::string knownName = GetLeaderboardHandleName(handle);
		std::ostringstream out;
		out << "handle=" << static_cast<unsigned long long>(handle);
		if (!knownName.empty())
		{
			out << " name='" << knownName << "'";
		}
		else if (handle == kRankAllLeaderboardHandle)
		{
			out << " name='RANK_ALL'";
		}
		return out.str();
	}
}

IDirect3DDevice9Ex* LateAttachedGameDevice()
{
	return LateAttach::g_wrapper ? LateAttach::g_device : nullptr;
}

static bool HookOptionalDetour(PBYTE addr, const char* funcName)
{
	if (!addr)
	{
		LOG(2, "[STEAM][OptionalHook] Skipping missing export %s\n", funcName ? funcName : "<null>");
		return true;
	}

	// Note: this only reports that the export resolved. Whether the detour
	// actually got installed is reported separately by InstallDetour.
	LOG(2, "Resolved export %s at 0x%p\n", funcName, addr);
	return true;
}

// While the import-table entry runs the export's chain, the export detour must not wrap: the
// import entry wraps the chain's final result itself, so our wrapper is always the OUTERMOST
// object and every hooker on the export (Steam's overlay above all) gets the real d3d9 factory,
// exactly as without the mod. t_reachedInsideIatCall only records that the chain came through us.
static thread_local bool t_passThroughInsideIatCall = false;

// Test switch (BBCF_IM\\simulate_nodevice.txt, or BBCF_IM_SIMULATE_NODEVICE=1): both of our D3D factory hooks
// hand the game what the chain returned without wrapping it, as on the launches where another hooker got
// there first (2026-11-21); the late attach below must then find the device on its own.
static bool SimulateMissedDevice()
{
	static int on = -1;
	if (on < 0)
	{
		char env[8] = {};
		on = (GetEnvironmentVariableA("BBCF_IM_SIMULATE_NODEVICE", env, sizeof(env)) && env[0] == '1') ||
			GetFileAttributesW(L"BBCF_IM\\simulate_nodevice.txt") != INVALID_FILE_ATTRIBUTES ? 1 : 0;
		if (on)
			LOG(0, "[HookDiag][LateAttach] SIMULATION: the D3D factory hooks will not wrap the game's device\n");
	}
	return on == 1;
}
static thread_local bool t_reachedInsideIatCall = false;

HRESULT __stdcall hook_Direct3DCreate9Ex(UINT sdkVers, IDirect3D9Ex** pD3DEx)
{
	LOG(1, "Direct3DCreate9EX pD3DEx: 0x%p\n", pD3DEx);

	// Reachable two ways: the export detour, or the import-table fallback when
	// another hooker evicted that detour. Prefer the Detours trampoline - it
	// stays valid even after eviction, because it holds a copy of the bytes as
	// they were when we patched (i.e. still chaining into whoever hooked the
	// export before us). Only fall back to the displaced IAT value if the
	// export detour never got installed at all.
	Direct3DCreate9Ex_t chain = orig_Direct3DCreate9Ex
		? orig_Direct3DCreate9Ex
		: g_iatDisplacedDirect3DCreate9Ex;

	if (!chain)
	{
		LOG(0, "Direct3DCreate9Ex hook called without original function\n");
		return E_FAIL;
	}
	if (t_passThroughInsideIatCall)
	{
		// Inside the import entry's call: hand the chain's object back untouched (see above).
		t_passThroughInsideIatCall = false; // a nested call further down is not the game's
		t_reachedInsideIatCall = true;
		return chain(sdkVers, pD3DEx);
	}

	HRESULT retval = chain(sdkVers, pD3DEx); // real one

	if (SUCCEEDED(retval) && pD3DEx && *pD3DEx && !SimulateMissedDevice())
	{
		Direct3D9ExWrapper* ret = new Direct3D9ExWrapper(&*pD3DEx);
		InterlockedExchange(&g_d3d9ExFactoryWrapped, 1);
	}
	return retval;
}

// What the game's import slot points at once the fallback is in. It calls the export as it
// is NOW, so every hooker on it runs, exactly as without the mod; only then does it make sure
// the result is ours.
//
// It used to point straight at hook_Direct3DCreate9Ex, whose chain is our Detours trampoline:
// the export's bytes as they were when we patched. When we patch first (the D3D hooks go in
// before settings.ini since 937afa6), those are d3d9's own bytes, and anything that hooked the
// export after us was skipped entirely. Steam's overlay is such a hooker: it never saw the
// device and Shift+Tab stopped opening it (Kakuy, 2026-10-17).
//
// The export usually leads back to us (Steam's hook chains into our detour), but the wrap is
// always done HERE, on the chain's final result. If the export detour wrapped instead, the
// hookers above it (Steam) would receive our wrapper and hook OUR device's Present: Steam's
// IWrapIDirect3D9Ex::CreateDeviceEx inline-patches the vtable functions of whatever device its
// inner factory returns. Its overlay is then drawn before d3d9's Present, where OBS/Streamlabs
// game capture grabs the frame, so "Capture third-party overlays" off could not leave it out
// (Athena, 4 GB mode: there Steam always hooks the export after us, at SteamAPI_Init).
HRESULT __stdcall hook_IatDirect3DCreate9Ex(UINT sdkVers, IDirect3D9Ex** pD3DEx)
{
	const Direct3DCreate9Ex_t live = g_iatDisplacedDirect3DCreate9Ex;
	if (live == nullptr)
	{
		return hook_Direct3DCreate9Ex(sdkVers, pD3DEx);
	}

	t_passThroughInsideIatCall = true;
	t_reachedInsideIatCall = false;
	const HRESULT retval = live(sdkVers, pD3DEx);
	const bool reachedInside = t_reachedInsideIatCall;
	t_passThroughInsideIatCall = false;
	t_reachedInsideIatCall = false;

	if (!SUCCEEDED(retval) || !pD3DEx || !*pD3DEx)
		LOG(0, "[HookDiag][IAT] Direct3DCreate9Ex through the import returned 0x%08lX (object %p, reached our export hook %d): not wrapped\n",
			(unsigned long)retval, pD3DEx ? *pD3DEx : nullptr, reachedInside ? 1 : 0);
	if (SUCCEEDED(retval) && pD3DEx && *pD3DEx && !SimulateMissedDevice())
	{
		Direct3D9ExWrapper* ret = new Direct3D9ExWrapper(&*pD3DEx);
		InterlockedExchange(&g_d3d9ExFactoryWrapped, 1);
		if (reachedInside)
		{
			LOG(1, "[HookDiag][IAT] Direct3DCreate9Ex went through the export's current chain and reached our hook;"
			       " wrapped at the import, outside every other hooker\n");
		}
		else
		{
			LOG(0, "[HookDiag][IAT] The export's current chain did not reach our hook; wrapping at the import\n");
		}
	}
	return retval;
}

// The module a return address lies in, or null when it belongs to no loaded
// module (a heap trampoline, for instance - the exact shape a pre-existing
// hooker like Optimus's nvd3d9wrap leaves behind).
static HMODULE ModuleOwningAddress(void* returnAddress)
{
	if (returnAddress == nullptr)
	{
		return nullptr;
	}

	HMODULE owner = nullptr;
	if (!GetModuleHandleExW(
		GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		reinterpret_cast<LPCWSTR>(returnAddress), &owner))
	{
		return nullptr;
	}

	return owner;
}

// Names a module for a log line. Static buffer: the only callers are the
// once-per-process D3D factory hooks.
static const char* ModuleNameForLog(HMODULE module)
{
	if (module == nullptr)
	{
		return "<no owning module - heap/trampoline>";
	}

	static char name[MAX_PATH] = {};
	if (GetModuleFileNameA(module, name, ARRAYSIZE(name)) == 0)
	{
		return "<unnamed>";
	}

	const char* slash = strrchr(name, '\\');
	return slash ? slash + 1 : name;
}

// The mod wraps the D3D9Ex path exclusively, so a game that comes in through
// the legacy entry point used to get no factory wrapper, no device wrapper and
// no overlay - the mod loaded, hooked everything, and then had nothing to draw
// on. This hook used to only record that it happened.
//
// Measured on a cold boot on 2026-09-06: that launch's DEBUG.txt contains this
// line, zero Direct3DCreate9Ex calls, and no WindowManager::Shutdown at the end
// (the overlay was never initialized, so there was nothing to shut down). The
// very next launch took the Ex path and behaved normally. Which branch of the
// game's own renderer selection runs is still unexplained; the promotion below
// does not depend on knowing.
//
// So rather than watch it happen, hand the caller an Ex object. That is exactly
// the configuration the game already runs in on every healthy launch, which is
// what makes the promotion safe: BBCF renders correctly on an Ex device in
// every normal session, so it cannot be depending on anything D3D9Ex forbids -
// D3DPOOL_MANAGED included. The rare cold-boot launch ends up identical to the
// common one instead of being a second, untested rendering path.
//
// Only BBCF.exe's own call is promoted. Other modules ask for legacy D3D9 for
// their own reasons - both Steam's overlay and Parsec were observed calling
// this on a perfectly healthy session, after the game had already created its
// Ex device - and a module that asked for a plain IDirect3D9 still gets one.
IDirect3D9* __stdcall hook_Direct3DCreate9(UINT sdkVers)
{
	void* const caller = _ReturnAddress();
	const HMODULE callerModule = ModuleOwningAddress(caller);

	if (!orig_Direct3DCreate9)
	{
		LOG(0, "[HookDiag] Direct3DCreate9 hook called without original function\n");
		return nullptr;
	}

	// Named, not just addressed. If the game ever reaches this export through a
	// thunk in someone else's module - an Optimus wrapper, say - the promotion
	// below would silently not apply, and this line is what says so and names
	// who to add.
	if (callerModule == nullptr || callerModule != GetModuleHandleW(nullptr))
	{
		LOG(0, "[HookDiag] Direct3DCreate9 (non-Ex) called from outside the game module "
		       "(caller=0x%p module='%s'); passing it through unwrapped\n",
			caller, ModuleNameForLog(callerModule));
		IDirect3D9* result = orig_Direct3DCreate9(sdkVers);
		LOG(0, "[HookDiag] Direct3DCreate9 returned 0x%p\n", result);
		return result;
	}

	// The failure this fixes is "the game never called Direct3DCreate9Ex at
	// all". If it already did, the overlay is attached to that factory's device
	// and a second wrapper here would be actively harmful, so this stays out of
	// the way. On every healthy launch on record the Ex call comes first - the
	// non-Ex call that follows on such a session belongs to some other module -
	// which makes this branch the one that runs there, unchanged from before.
	if (InterlockedCompareExchange(&g_d3d9ExFactoryWrapped, 0, 0) != 0)
	{
		LOG(0, "[HookDiag] Direct3DCreate9 (non-Ex) called after an Ex factory was already "
		       "wrapped; passing it through unwrapped\n");
		IDirect3D9* result = orig_Direct3DCreate9(sdkVers);
		LOG(0, "[HookDiag] Direct3DCreate9 returned 0x%p\n", result);
		return result;
	}

	LOG(0, "[HookDiag] Direct3DCreate9 (non-Ex) called by the game itself (caller=0x%p) - "
	       "promoting to the Ex path so the overlay still attaches\n", caller);

	// Same chain selection as the Ex hook: prefer the Detours trampoline, which
	// stays valid even if our export detour is later evicted. Neither value is
	// our own hook, so this cannot re-enter and double-wrap.
	Direct3DCreate9Ex_t chain = orig_Direct3DCreate9Ex
		? orig_Direct3DCreate9Ex
		: g_iatDisplacedDirect3DCreate9Ex;

	if (chain)
	{
		IDirect3D9Ex* d3d9Ex = nullptr;
		const HRESULT hr = chain(sdkVers, &d3d9Ex);
		if (SUCCEEDED(hr) && d3d9Ex)
		{
			// The constructor swaps d3d9Ex to point at itself, exactly as on
			// the Ex path. Returning it as IDirect3D9* is a plain upcast:
			// Direct3D9ExWrapper derives from IDirect3D9Ex, which derives from
			// IDirect3D9.
			new Direct3D9ExWrapper(&d3d9Ex);
			InterlockedExchange(&g_d3d9ExFactoryWrapped, 1);
			LOG(0, "[HookDiag] Direct3DCreate9 promoted to Direct3DCreate9Ex; returning wrapper 0x%p\n",
				d3d9Ex);
			return d3d9Ex;
		}

		LOG(0, "[HookDiag] Direct3DCreate9 promotion failed (hr=0x%08X); falling back to the "
		       "legacy object - the overlay will NOT appear this launch\n", hr);
	}
	else
	{
		LOG(0, "[HookDiag] Direct3DCreate9 cannot promote: no Direct3DCreate9Ex chain available - "
		       "the overlay will NOT appear this launch\n");
	}

	IDirect3D9* result = orig_Direct3DCreate9(sdkVers);
	LOG(0, "[HookDiag] Direct3DCreate9 returned 0x%p\n", result);
	return result;
}

HRESULT APIENTRY hook_D3DXCreateEffect(LPDIRECT3DDEVICE9 pDevice, LPCVOID pSrcData, UINT SrcDataLen,
	CONST D3DXMACRO* pDefines, LPD3DXINCLUDE pInclude, DWORD Flags, LPD3DXEFFECTPOOL pPool, LPD3DXEFFECT* ppEffect,
	LPD3DXBUFFER* ppCompilationErrors)
{
	LOG(7, "D3DXCreateEffect\n");
	if (!orig_D3DXCreateEffect)
	{
		return E_FAIL;
	}
	HRESULT hR = orig_D3DXCreateEffect(pDevice, pSrcData, SrcDataLen, pDefines, pInclude, Flags, pPool, ppEffect, ppCompilationErrors);
	// A failed effect is used anyway: ShaderEffect::Begin (BBCF+0x4972c) reads through the null pointer. Three headless
	// test boots crashed there on 2026-11-29 (null graphics device) - say so, and in headless mode try again.
	for (int retry = 0; FAILED(hR) && BotFarm::Headless() && retry < 3; ++retry)
	{
		LOG(1, "[D3DX] D3DXCreateEffect failed (0x%08X), headless retry %d\n", (unsigned)hR, retry + 1);
		Sleep(20);
		hR = orig_D3DXCreateEffect(pDevice, pSrcData, SrcDataLen, pDefines, pInclude, Flags, pPool, ppEffect, ppCompilationErrors);
	}
	if (FAILED(hR))
		LOG(1, "[D3DX] D3DXCreateEffect failed (0x%08X) - the game will use a null effect\n", (unsigned)hR);
	if (SUCCEEDED(hR) && ppEffect && *ppEffect)
	{
		ID3DXEffectWrapper* ret = new ID3DXEffectWrapper(&ppEffect);
	}

	return hR;
}

HRESULT WINAPI hook_D3DXCreateSprite(LPDIRECT3DDEVICE9 pDevice, LPD3DXSPRITE* ppSprite)
{
	LOG(7, "D3DXCreateSprite\n");
	if (!orig_D3DXCreateSprite)
	{
		return E_FAIL;
	}
	HRESULT hR = orig_D3DXCreateSprite(pDevice, ppSprite);
	if (SUCCEEDED(hR) && ppSprite && *ppSprite)
	{
		ID3DXSpriteWrapper* ret = new ID3DXSpriteWrapper(&ppSprite);
	}
	return hR;
}

bool __cdecl hook_SteamAPI_ISteamUserStats_StoreStats(intptr_t instancePtr)
{
	LOG(2, "[STEAM][FlatUserStats] StoreStats instance=0x%p\n", reinterpret_cast<void*>(instancePtr));
	return orig_SteamAPI_ISteamUserStats_StoreStats ? orig_SteamAPI_ISteamUserStats_StoreStats(instancePtr) : false;
}

SteamAPICall_t __cdecl hook_SteamAPI_ISteamUserStats_FindOrCreateLeaderboard(intptr_t instancePtr, const char* pchLeaderboardName, ELeaderboardSortMethod eLeaderboardSortMethod, ELeaderboardDisplayType eLeaderboardDisplayType)
{
	const SteamAPICall_t call = orig_SteamAPI_ISteamUserStats_FindOrCreateLeaderboard ?
		orig_SteamAPI_ISteamUserStats_FindOrCreateLeaderboard(instancePtr, pchLeaderboardName, eLeaderboardSortMethod, eLeaderboardDisplayType) : 0;
	RegisterSteamApiCallLabel(call, std::string("FlatFindOrCreateLeaderboard:") + (pchLeaderboardName ? pchLeaderboardName : "<null>"));
	LOG(2, "[STEAM][FlatUserStats] FindOrCreateLeaderboard instance=0x%p name='%s' sort=%d display=%d call=%llu\n",
		reinterpret_cast<void*>(instancePtr),
		pchLeaderboardName ? pchLeaderboardName : "<null>",
		static_cast<int>(eLeaderboardSortMethod),
		static_cast<int>(eLeaderboardDisplayType),
		static_cast<unsigned long long>(call));
	return call;
}

void* __cdecl hook_SteamInternal_CreateInterface(const char* ver)
{
	void* const result = orig_SteamInternal_CreateInterface ? orig_SteamInternal_CreateInterface(ver) : nullptr;
	LOG(2, "[STEAM][FlatAcquire] SteamInternal_CreateInterface ver='%s' result=%p\n",
		ver ? ver : "<null>",
		result);
	if (ver && strcmp(ver, "SteamClient017") == 0)
	{
		ObserveSteamClientInterface(reinterpret_cast<ISteamClient*>(result), "SteamInternal_CreateInterface");
	}
	return result;
}

ISteamClient* __cdecl hook_SteamClient()
{
	ISteamClient* const result = orig_SteamClient ? orig_SteamClient() : nullptr;
	LOG(2, "[STEAM][FlatAcquire] SteamClient result=%p\n", result);
	ObserveSteamClientInterface(result, "SteamClient");
	return result;
}

ISteamUserStats* __cdecl hook_SteamUserStats()
{
	ISteamUserStats* const result = orig_SteamUserStats ? orig_SteamUserStats() : nullptr;
	LOG(2, "[STEAM][FlatAcquire] SteamUserStats result=%p\n", result);
	ObserveSteamUserStatsInterface(result, "SteamUserStats");
	return result;
}

ISteamUserStats* __cdecl hook_SteamAPI_ISteamClient_GetISteamUserStats(intptr_t instancePtr, HSteamUser hSteamUser, HSteamPipe hSteamPipe, const char* pchVersion)
{
	ISteamUserStats* const result = orig_SteamAPI_ISteamClient_GetISteamUserStats ?
		orig_SteamAPI_ISteamClient_GetISteamUserStats(instancePtr, hSteamUser, hSteamPipe, pchVersion) : nullptr;
	LOG(2, "[STEAM][FlatAcquire] GetISteamUserStats client=%p user=%d pipe=%d version='%s' result=%p\n",
		reinterpret_cast<void*>(instancePtr),
		static_cast<int>(hSteamUser),
		static_cast<int>(hSteamPipe),
		pchVersion ? pchVersion : "<null>",
		result);
	ObserveSteamUserStatsInterface(result, "SteamAPI_ISteamClient_GetISteamUserStats");
	return result;
}

SteamAPICall_t __cdecl hook_SteamAPI_ISteamUserStats_FindLeaderboard(intptr_t instancePtr, const char* pchLeaderboardName)
{
	const SteamAPICall_t call = orig_SteamAPI_ISteamUserStats_FindLeaderboard ?
		orig_SteamAPI_ISteamUserStats_FindLeaderboard(instancePtr, pchLeaderboardName) : 0;
	RegisterSteamApiCallLabel(call, std::string("FlatFindLeaderboard:") + (pchLeaderboardName ? pchLeaderboardName : "<null>"));
	LOG(2, "[STEAM][FlatUserStats] FindLeaderboard instance=0x%p name='%s' call=%llu\n",
		reinterpret_cast<void*>(instancePtr),
		pchLeaderboardName ? pchLeaderboardName : "<null>",
		static_cast<unsigned long long>(call));
	return call;
}

SteamAPICall_t __cdecl hook_SteamAPI_ISteamUserStats_UploadLeaderboardScore(intptr_t instancePtr, SteamLeaderboard_t hSteamLeaderboard, ELeaderboardUploadScoreMethod eLeaderboardUploadScoreMethod, int32 nScore, const int32* pScoreDetails, int cScoreDetailsCount)
{
	LOG(2, "[RANK][UploadObserved] reason='FlatUploadLeaderboardScore' instance=0x%p %s method=%d score=%d detailsCount=%d details=%s\n",
		reinterpret_cast<void*>(instancePtr),
		GetFlatLeaderboardLabel(hSteamLeaderboard).c_str(),
		static_cast<int>(eLeaderboardUploadScoreMethod),
		nScore,
		cScoreDetailsCount,
		FormatFlatDetails(pScoreDetails, cScoreDetailsCount).c_str());

	if (hSteamLeaderboard == kRankAllLeaderboardHandle)
	{
		RankedProbeNoteUpload();
		RankedProbeDumpSummary("FlatUploadLeaderboardScore:RANK_ALL");
	}

	const SteamAPICall_t call = orig_SteamAPI_ISteamUserStats_UploadLeaderboardScore ?
		orig_SteamAPI_ISteamUserStats_UploadLeaderboardScore(instancePtr, hSteamLeaderboard, eLeaderboardUploadScoreMethod, nScore, pScoreDetails, cScoreDetailsCount) : 0;
	RegisterSteamApiCallLabel(call, std::string("FlatUploadLeaderboardScore:") + GetFlatLeaderboardLabel(hSteamLeaderboard));
	LOG(2, "[STEAM][FlatUserStats] UploadLeaderboardScore instance=0x%p %s method=%d score=%d detailsCount=%d details=%s call=%llu\n",
		reinterpret_cast<void*>(instancePtr),
		GetFlatLeaderboardLabel(hSteamLeaderboard).c_str(),
		static_cast<int>(eLeaderboardUploadScoreMethod),
		nScore,
		cScoreDetailsCount,
		FormatFlatDetails(pScoreDetails, cScoreDetailsCount).c_str(),
		static_cast<unsigned long long>(call));
	return call;
}

DWORD SteamMatchmakingFuncJmpBackAddr = 0;
void __declspec(naked)GetSteamMatchmaking()
{
	LOG_ASM(2, "GetSteamMatchmaking\n");

	__asm
	{
		call dword ptr[eax + 28h]
		/////
		pushad
		add esi, 10h
		mov g_tempVals.ppSteamMatchmaking, esi
		popad
		/////
		mov[esi + 10h], eax
		jmp[SteamMatchmakingFuncJmpBackAddr]
	}
}

DWORD SteamNetworkingFuncJmpBackAddr = 0;
void __declspec(naked)GetSteamNetworking()
{
	LOG_ASM(2, "GetSteamNetworking\n");

	__asm
	{
		call dword ptr[eax + 40h]
		/////
		pushad
		add esi, 20h
		mov g_tempVals.ppSteamNetworking, esi
		popad
		/////
		mov[esi + 20h], eax
		jmp[SteamNetworkingFuncJmpBackAddr]
	}
}

DWORD SteamUserFuncJmpBackAddr = 0;
void __declspec(naked)GetSteamUser()
{
	LOG_ASM(2, "GetSteamUser\n");

	__asm
	{
		call dword ptr[eax + 14h]
		/////
		pushad
		add esi, 4h
		mov g_tempVals.ppSteamUser, esi
		popad
		/////
		mov[esi + 4h], eax
		jmp[SteamUserFuncJmpBackAddr]
	}
}

DWORD SteamFriendsFuncJmpBackAddr = 0;
void __declspec(naked)GetSteamFriends()
{
	LOG_ASM(2, "GetSteamFriends\n");

	__asm
	{
		call dword ptr[eax + 20h]
		/////
		pushad
		add esi, 8h
		mov g_tempVals.ppSteamFriends, esi
		popad
		/////
		mov[esi + 8h], eax
		jmp[SteamFriendsFuncJmpBackAddr]
	}
}

DWORD SteamUtilsFuncJmpBackAddr = 0;
void __declspec(naked)GetSteamUtils()
{
	LOG_ASM(2, "GetSteamUtils\n");

	__asm
	{
		call dword ptr[eax + 24h]
		/////
		pushad
		add esi, 0Ch
		mov g_tempVals.ppSteamUtils, esi
		popad
		/////
		mov[esi + 0Ch], eax
		jmp[SteamUtilsFuncJmpBackAddr]
	}
}

DWORD SteamUserStatsFuncJmpBackAddr = 0;
void __declspec(naked)GetSteamUserStats()
{
	LOG_ASM(2, "GetSteamUserStats\n");

	__asm
	{
		call dword ptr[eax + 34h]
		mov[esi + 14h], eax
		/////
		pushad
		lea eax, [esi + 14h]
		mov g_tempVals.ppSteamUserStats, eax
		push eax
		call RefreshSteamUserStatsWrapperSlot
		add esp, 4
		popad
		/////
		jmp[SteamUserStatsFuncJmpBackAddr]
	}
}

bool WINAPI hook_SteamAPI_Init()
{
	LOG(1, "SteamAPI_Init\n");

	if (!orig_SteamAPI_Init)
	{
		LOG(2, "SteamAPI_Init hook called without original function\n");
		return false;
	}

	bool ret = orig_SteamAPI_Init();

	SteamMatchmakingFuncJmpBackAddr = HookManager::SetHook("SteamMatchmaking", "\xff\x50\x28\x89\x46\x10\x85\xc0", "xxxxxxxx", 6, GetSteamMatchmaking);
	
	SteamNetworkingFuncJmpBackAddr = HookManager::SetHook("SteamNetworking", "\xff\x50\x40\x89\x46\x20\x85\xc0", "xxxxxxxx", 6, GetSteamNetworking);
	
	SteamUserFuncJmpBackAddr = HookManager::SetHook("SteamUser", "\xff\x50\x14\x89\x46\x04", "xxxxxx", 6, GetSteamUser);
	
	SteamFriendsFuncJmpBackAddr = HookManager::SetHook("SteamFriends", "\xff\x50\x20\x89\x46\x08", "xxxxxx", 6, GetSteamFriends);
	
	SteamUtilsFuncJmpBackAddr = HookManager::SetHook("SteamUtils", "\xff\x50\x24\x89\x46\x0c", "xxxxxx", 6, GetSteamUtils);
	
	SteamUserStatsFuncJmpBackAddr = HookManager::SetHook("SteamUserStats", "\xff\x50\x34\x89\x46\x14", "xxxxxx", 6, GetSteamUserStats);

	return ret;
}

// BBCF's SE translator (static 0x0044E740, where hooks_bbcf's SetDumpfileCommentString sits)
// writes a Steam minidump, bbcf_<build>_crash_<time>.mdmp, into the GAME FOLDER for every crash of
// the main thread. A hidden Ghost Bots worker copy that crashes is restarted by the copy that
// started it, so a build whose workers keep crashing left one there every few seconds (Toby
// 2026-12-22: 534 files after an hour of combo routes). Workers only: the mod's own crash handling
// still runs for them (one bundle per session, see ClaimWorkerCrashBundle), and the game the
// player started keeps Steam's dump as before.
void __cdecl hook_SteamAPI_WriteMiniDump(uint32 exceptionCode, void* exceptionInfo, uint32 buildId)
{
	if (BotFarm::IsWorker())
	{
		LOG(0, "[Crash] Worker copy: Steam's minidump (code 0x%08X) not written to the game folder\n", exceptionCode);
		return;
	}
	if (orig_SteamAPI_WriteMiniDump)
		orig_SteamAPI_WriteMiniDump(exceptionCode, exceptionInfo, buildId);
}

void __cdecl hook_SteamAPI_RunCallbacks()
{
	if (!orig_SteamAPI_RunCallbacks)
	{
		return;
	}

	// This hook runs on the render thread but outside EndScene, so without
	// the timing below it lands in the frame-stall report's unattributed
	// remainder - which is exactly where report 2's ~119ms stalls ended up.
	// Steam's own callback dispatch and our added work are timed separately:
	// the former is not our cost, but it can block, so it needs its own line.
	// A bot build runs the game's frames uncapped while a battle loads, thousands a second,
	// and each one pumped Steam: the Steam client spent 1.3 cores on a single building copy
	// (2026-11-15). During a build Steam is pumped at the game's normal 60 a second.
	if (BotFarm::IsWorker() || BotBuilder::Busy())
	{
		static ULONGLONG lastPump = 0;
		const ULONGLONG now = GetTickCount64();
		if (now - lastPump < 16)
			return;
		lastPump = now;
	}
	{
		FrameStallDiagnostics::ScopedSection section(FrameStallDiagnostics::Section_SteamNative);
		orig_SteamAPI_RunCallbacks();
	}

	FrameStallDiagnostics::ScopedSection section(FrameStallDiagnostics::Section_SteamPump);

	// Cheap 5-byte compare; reports at most a handful of times.
	CheckD3DWatchdogs();

	// Post-pump tick: while the ranked-list filter holds a proxied lobby-list
	// result (probing owners behind the game's native "Searching" popup), poll
	// probe progress and deliver the count-patched result to the game's own
	// handler once settled. Bounded internally by the probe timeout.
	RankedListConnectionFilter::GetInstance().OnSteamCallbacksPump();

	LobbyTrace::Tick();
	LobbyFixes::Tick();
}

void __cdecl hook_SteamAPI_RegisterCallResult(CCallbackBase* pCallback, SteamAPICall_t hAPICall)
{
	if (!orig_SteamAPI_RegisterCallResult)
	{
		return;
	}

	// Substitute the ranked-list filter's proxy for the game's handler when this
	// registration is for the lobby-list call the filter armed; everything else
	// (including the mod's own CCallResults) passes through untouched.
	CCallbackBase* const actual = RankedListConnectionFilter::GetInstance().SubstituteRegisterCallResult(
		pCallback, static_cast<uint64_t>(hAPICall));
	// The lobby trace wraps whatever is registered for a lobby create/join/list result, so
	// it sees the outcome first and then passes it on unchanged.
	orig_SteamAPI_RegisterCallResult(LobbyTrace::WrapRegisterCallResult(actual, static_cast<uint64_t>(hAPICall)), hAPICall);
}

void __cdecl hook_SteamAPI_UnregisterCallResult(CCallbackBase* pCallback, SteamAPICall_t hAPICall)
{
	if (!orig_SteamAPI_UnregisterCallResult)
	{
		return;
	}

	CCallbackBase* const actual = RankedListConnectionFilter::GetInstance().SubstituteUnregisterCallResult(
		pCallback, static_cast<uint64_t>(hAPICall));
	orig_SteamAPI_UnregisterCallResult(LobbyTrace::MapUnregisterCallResult(actual, static_cast<uint64_t>(hAPICall)), hAPICall);
}

// Automation "nofocus=1" (in an unexpired BBCF_IM\automation.flag): unattended test runs on a PC someone
// is using. The game's window still opens (it renders and runs as usual) but the focus goes back to the
// window that had it, for the first 30 s - the game activates itself on creation and again when its
// device comes up. Steps that need keyboard focus (bbcfctl key presses) take it themselves after that.
static HWND g_noFocusReturnTo = nullptr;
static HWND g_noFocusGame = nullptr;

// Dev builds: a TestLink copy (one with BBCF_IM\testlink.ini) runs out of sight while someone uses
// the PC. Its window is born hidden, off screen and out of the taskbar, never activates (the focus
// goes back to whoever had it), and Steam's overlay is kept out of it so Steam's game recording and
// overlay stay on the user's own game. The game still renders to its window, so backbuffer shots
// (TestUi ui.shot) keep working. A file BBCF_IM\testlink_visible turns this off for that copy.
bool TestCopyHidden()
{
#ifndef BBCF_DEV_TOOLS
	return false;
#else
	static int s_cached = -1;
	if (s_cached < 0)
		s_cached = GetFileAttributesW(GamePathW(L"BBCF_IM\\testlink.ini").c_str()) != INVALID_FILE_ATTRIBUTES
			&& GetFileAttributesW(GamePathW(L"BBCF_IM\\testlink_visible").c_str()) == INVALID_FILE_ATTRIBUTES ? 1 : 0;
	return s_cached != 0;
#endif
}

typedef HMODULE(WINAPI* LoadLibraryExW_t)(LPCWSTR, HANDLE, DWORD);
static LoadLibraryExW_t orig_LoadLibraryExW = nullptr;
static HMODULE WINAPI hook_LoadLibraryExW(LPCWSTR name, HANDLE file, DWORD flags)
{
	if (name)
	{
		const wchar_t* base = wcsrchr(name, L'\\');
		const wchar_t* slash = wcsrchr(name, L'/');
		if (slash && (!base || slash > base))
			base = slash;
		base = base ? base + 1 : name;
		if (_wcsicmp(base, L"gameoverlayrenderer.dll") == 0)
		{
			LOG(1, "[GameWindow] test copy: kept Steam's overlay out (%S)\n", name);
			SetLastError(ERROR_MOD_NOT_FOUND);
			return nullptr;
		}
	}
	return orig_LoadLibraryExW(name, file, flags);
}

// The hidden-window hook (hook_CreateWindowExW) goes in with placeHooks_detours, seconds into the
// boot, and TestCopyHiddenTick runs once a frame: a window the game makes before either, and shows
// before its first frame, stayed on the user's screen (2026-12-28, a Steam-free copy that showed its
// window and then waited at boot). So the copy also checks its own top-level windows ten times a
// second, for its whole life, and hides any that shows.
static BOOL CALLBACK HideOwnWindow(HWND window, LPARAM)
{
	DWORD pid = 0;
	GetWindowThreadProcessId(window, &pid);
	if (pid != GetCurrentProcessId() || !IsWindowVisible(window) || GetWindow(window, GW_OWNER))
		return TRUE;
	const LONG_PTR ex = GetWindowLongPtrW(window, GWL_EXSTYLE);
	SetWindowLongPtrW(window, GWL_EXSTYLE, (ex | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE) & ~WS_EX_APPWINDOW);
	ShowWindow(window, SW_HIDE);
	static int s_logged = 0;
	if (s_logged < 20)
	{
		++s_logged;
		char title[128] = {}, cls[64] = {};
		GetWindowTextA(window, title, sizeof(title));
		GetClassNameA(window, cls, sizeof(cls));
		LOG(1, "[GameWindow] test copy: hid a window that showed (\"%s\", class %s)\n", title, cls);
	}
	return TRUE;
}
static DWORD WINAPI TestCopyHideWatch(LPVOID)
{
	for (;;)
	{
		EnumWindows(HideOwnWindow, 0);
		Sleep(100);
	}
}

// Called as early as the hooks go in (before SteamAPI_Init loads the overlay). Idempotent.
void ArmTestCopyHidden()
{
	static bool s_armed = false;
	if (s_armed || !TestCopyHidden())
		return;
	s_armed = true;
	if (HANDLE watch = CreateThread(nullptr, 0, TestCopyHideWatch, nullptr, 0, nullptr))
		CloseHandle(watch);
	if (GetModuleHandleW(L"gameoverlayrenderer.dll"))
		LOG(1, "[GameWindow] test copy: Steam's overlay was already loaded (launched by Steam?)\n");
	HMODULE kb = GetModuleHandleW(L"KernelBase.dll");
	PBYTE target = kb ? (PBYTE)GetProcAddress(kb, "LoadLibraryExW") : nullptr;
	if (target)
		orig_LoadLibraryExW = (LoadLibraryExW_t)InstallDetour(target, (PBYTE)hook_LoadLibraryExW, "LoadLibraryExW");
	LOG(1, "[GameWindow] test copy: hidden window, no focus, no Steam overlay (overlay block %s)\n",
		orig_LoadLibraryExW ? "on" : "FAILED");
}

// A hidden copy's sound, off: its audio session is muted in the Windows mixer, so nobody at the
// PC hears it, while level meters (tools/testlink/audiosync) still read it - they measure before
// the mute. Asked again every few seconds until it holds, then checked every 30 s (the game opens
// its audio late, and a reset device gets a new session). A file BBCF_IM\testlink_sound keeps
// that copy's sound on.
static void TestCopyMuteTick()
{
	static int s_wanted = -1;
	if (s_wanted < 0)
		s_wanted = GetFileAttributesW(GamePathW(L"BBCF_IM\\testlink_sound").c_str()) == INVALID_FILE_ATTRIBUTES ? 1 : 0;
	if (!s_wanted)
		return;
	static ULONGLONG s_next = 0;
	static bool s_logged = false;
	const ULONGLONG now = GetTickCount64();
	if (now < s_next)
		return;
	bool muted = false;
	const bool on = true;
	const bool known = BotFarm::ProcessMute(&muted, nullptr);
	if (known && !muted)
		BotFarm::ProcessMute(nullptr, &on);
	const bool holds = known && (muted || BotFarm::ProcessMute(&muted, nullptr) && muted);
	if (holds && !s_logged)
	{
		s_logged = true;
		LOG(1, "[GameWindow] test copy: sound muted in the Windows mixer (BBCF_IM\\testlink_sound keeps it on)\n");
	}
	s_next = now + (holds ? 30000 : 3000);
}

// Every frame: the game shows and activates its window by itself (creation, device reset).
void TestCopyHiddenTick()
{
	if (!TestCopyHidden())
		return;
	TestCopyMuteTick();
	const HWND window = g_gameProc.hWndGameWindow;
	if (window && IsWindowVisible(window))
	{
		const LONG_PTR ex = GetWindowLongPtrW(window, GWL_EXSTYLE);
		SetWindowLongPtrW(window, GWL_EXSTYLE, (ex | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE) & ~WS_EX_APPWINDOW);
		ShowWindow(window, SW_HIDE);
	}
}

static bool NoFocusRequested()
{
	static int s_cached = -1;
	if (s_cached >= 0)
		return s_cached != 0;
	s_cached = 0;
	if (TestCopyHidden())
	{
		s_cached = 1;
		HWND fg = GetForegroundWindow();
		DWORD fgPid = 0;
		if (fg)
			GetWindowThreadProcessId(fg, &fgPid);
		if (fg && fgPid != GetCurrentProcessId())
			g_noFocusReturnTo = fg;
		return true;
	}
	FILE* f = nullptr;
	if (_wfopen_s(&f, GamePathW(L"BBCF_IM\\automation.flag").c_str(), L"rb") != 0 || !f)
		return false;
	char text[128] = {};
	fread(text, 1, sizeof(text) - 1, f);
	fclose(f);
	if (_atoi64(text) > (long long)time(nullptr) && strstr(text, "nofocus=1"))
	{
		s_cached = 1;
		// the user's window: still in front while the process starts (Steam starts the game in the background)
		HWND fg = GetForegroundWindow();
		DWORD fgPid = 0;
		if (fg)
			GetWindowThreadProcessId(fg, &fgPid);
		if (fg && fgPid != GetCurrentProcessId())
			g_noFocusReturnTo = fg;
	}
	return s_cached != 0;
}
static DWORD WINAPI NoFocusGuardThread(LPVOID)
{
	const DWORD pid = GetCurrentProcessId();
	int returned = 0;
	for (int i = 0; i < 600; ++i)
	{
		HWND fg = GetForegroundWindow();
		DWORD fgPid = 0;
		if (fg)
			GetWindowThreadProcessId(fg, &fgPid);
		if (fgPid == pid && g_noFocusReturnTo && IsWindow(g_noFocusReturnTo))
		{
			if (g_noFocusGame && IsWindow(g_noFocusGame))
				SetWindowPos(g_noFocusGame, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
			SetForegroundWindow(g_noFocusReturnTo);
			++returned;
		}
		Sleep(50);
	}
	LOG(1, "[GameWindow] nofocus: focus handed back %d time(s) during boot\n", returned);
	return 0;
}

void NoFocusArm()
{
	if (NoFocusRequested())
		LOG(1, "[GameWindow] nofocus: on, the focus goes back to 0x%p\n", g_noFocusReturnTo);
}

void NoFocusOnGameWindow(HWND hWnd)
{
	if (!hWnd || g_noFocusGame || !NoFocusRequested() || !g_noFocusReturnTo)
		return;
	g_noFocusGame = hWnd;
	LOG(1, "[GameWindow] nofocus: the game window 0x%p hands the focus back to 0x%p\n", hWnd, g_noFocusReturnTo);
	const HANDLE guard = CreateThread(nullptr, 0, NoFocusGuardThread, nullptr, 0, nullptr);
	if (guard)
		CloseHandle(guard);
}

HWND WINAPI hook_CreateWindowExW(DWORD dwExStyle, LPCWSTR lpClassName, LPCWSTR lpWindowName,
	DWORD dwStyle, int X, int Y, int nWidth, int nHeight, HWND hWndParent, HMENU hMenu, HINSTANCE hInstance, LPVOID lpParam)
{
	LOG(7, "CreateWindowExW\n");
	// BBCF creates its windows on its main thread, which is the thread the lifecycle window
	// hooks have to be installed from (see ExitDiagnostics::InstallWindowHooks).
	ExitDiagnostics::InstallWindowHooks();
	if (!orig_CreateWindowExW)
	{
		LOG(2, "CreateWindowExW hook called without original function\n");
		return nullptr;
	}
	static int counter = 1;
	if ((BotFarm::Headless() || TestCopyHidden()) && hWndParent == nullptr)
	{
		// A hidden Replay AI worker: its windows are born off screen, out of the taskbar and
		// never take the focus (BotFarm::HeadlessTick hides the game's once it exists).
		dwExStyle = (dwExStyle | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE) & ~WS_EX_APPWINDOW;
		dwStyle &= ~WS_VISIBLE;
		X = -32000;
		Y = -32000;
	}
	const bool noFocusGame = hWndParent == nullptr && dwStyle == 0x00CA0000 && hInstance == GetModuleHandleW(nullptr);
	HWND hWnd = orig_CreateWindowExW(dwExStyle, lpClassName, lpWindowName, dwStyle, X, Y, nWidth, nHeight, hWndParent, hMenu, hInstance, lpParam);
	if (noFocusGame && hWnd)
		NoFocusOnGameWindow(hWnd);
	if (hWnd && hWndParent == nullptr)
	{
		// Every top-level window in the process can take the activation from the game's.
		HMODULE creator = nullptr;
		GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCWSTR>(_ReturnAddress()), &creator);
		GameFocus::OnTopLevelWindowCreated(hWnd, lpClassName, dwStyle, dwExStyle, creator);
	}
	if (SUCCEEDED(hWnd))
	{
		LOG(7, "\tSuccess: 0x%p\n", hWnd);
		// "The 2nd window the process creates" is a guess, and on a cold boot it is wrong:
		// the intro movie's DirectShow stack (and the IME/audio/UI machinery that comes with
		// it) create windows of their own first, so the count lands on one of those. Kept
		// only as a stand-in until the D3D device says which window it presents to, which
		// AdoptGameWindow treats as authoritative.
		// The game's own window, matched exactly: BBCF.exe creates it in FUN_0044F060
		// (RegisterClassExW with WndProc 0x0044F2D0, then CreateWindowExW with style
		// 0x00CA0000, no parent and its own module as hInstance). Unlike the count this cannot land on a DirectShow, IME or overlay window,
		// so it corrects an earlier wrong guess. On 2026-10-14 the count latched 0x00151D30,
		// no device ever reported (the factory hook was late), and the game ran in
		// 0x050419A6 the whole session with the overlay and the keyboard pointed elsewhere.
		static bool s_gameWindowMatched = false;
		const HMODULE gameModule = GetModuleHandleW(nullptr);
		HMODULE callerModule = nullptr;
		GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCWSTR>(_ReturnAddress()), &callerModule);
		// The caller check alone would miss it if another overlay hooks CreateWindowExW on
		// top of us, hence the style as an alternative.
		const bool gameCreated = callerModule == gameModule || dwStyle == 0x00CA0000;
		if (!s_gameWindowMatched && hWndParent == nullptr && hInstance == gameModule && gameCreated)
		{
			s_gameWindowMatched = true;
			LOG(1, "[GameWindow] CreateWindowExW #%d is the game's own window 0x%p (created by BBCF.exe with its own hInstance)\n",
				counter, hWnd);
			AdoptGameWindow(hWnd, false, "CreateWindowExW (game's window class)");
		}

		if (counter == 2)
		{
			LOG(2, "Correct window: 0x%p\n", hWnd);
			if (!s_gameWindowMatched)
			{
				AdoptGameWindow(hWnd, false, "CreateWindowExW #2");
			}

			// Second sweep, now that the game is past early startup: catches a
			// d3d9/dxgi proxy loaded after placeHooks_detours ran, and shows
			// whether our Direct3DCreate9Ex patch is still in place or has been
			// overwritten by something that hooked after us.
			LogLoadedModules("gameWindow");
			LogD3DDiagnostics("gameWindow");

			// From here the game is expected to create its device within a
			// couple of seconds. If it never does, this is what says so.
			const HANDLE watchdog = CreateThread(nullptr, 0, D3DDeviceWatchdogThread, nullptr, 0, nullptr);
			if (watchdog != nullptr)
			{
				CloseHandle(watchdog);
			}
		}
	}
	counter++;
	return hWnd;
}

// The two D3D9 factory exports, and nothing else, installed as early as the init
// thread can manage.
//
// The game calls Direct3DCreate9Ex exactly once, very early, and if our detour is
// not in place by then we never see the call: no factory wrapper, no device
// wrapper, no overlay, and a mod that looks like it did not load at all.
//
// Measured on a cold boot on 2026-09-06, against the warm relaunch that followed:
//
//                       BGM init step      Ex detour installed   modules seen
//   cold (no overlay)   506 ms             530 ms after start    90
//   warm (fine)           2 ms              28 ms after start    56
//
// The cold run already had nvd3dum/nvldumd/nvgpucomp32/nvppe loaded before we
// hooked anything - the NVIDIA D3D user-mode driver, which loads only once a
// device exists. The game had already built its device while we were still
// reading .pac files. The warm run had none of them, and its Ex call arrived
// 207 ms after our detour landed.
//
// The 506 ms is BgmReplacementManager::Initialize reading and verifying every
// saved replacement from a cold disk. That work has to stay ahead of the game's
// boot audio init or Character Select's track can never be replaced (dllmain.cpp,
// commit f98a2a4) - so it is not moved later. It does not have to run *first*,
// though, and the two deadlines are nowhere near each other: the same cold log
// has nvd3dum loaded at 17.040 and XACTENGINE/XAUDIO2 only at 22.555, so D3D is
// due within about half a second while audio is over five seconds out. Hooking
// here costs the BGM step a few milliseconds against that five-second margin.
//
// Kept deliberately cheap for the same reason: no module enumeration, no version
// queries. InstallDetour's own prologue before/after logging is the evidence that
// matters, and LogD3DDiagnostics still runs later in placeHooks_detours - it now
// reports our hook as the owner rather than the pre-hook state, which is expected.
//
// Idempotent, and safe to fail: if d3d9.dll is not loaded yet there is nothing to
// hook and no device to miss, and placeHooks_detours calls this again at the point
// it always used to install them.
//
// Since 2026-12-30 this and placeSteamInitHook_detours run from DllMain (PROCESS_ATTACH), before the
// game's WinMain: from the init thread they still lost to the game on some boots. Everything they do
// must stay loader-lock safe (no LoadLibrary, no waiting on a thread).
static bool s_d3d9ExportForeignOwnedAtStartup = false;

bool placeD3D9FactoryHooks_detours()
{
	static bool s_placed = false;
	if (s_placed)
	{
		return true;
	}

	HMODULE hM_d3d9 = GetModuleHandleA("d3d9.dll");
	if (!hM_d3d9)
	{
		LOG(2, "[HookDiag] Early D3D9 factory hook skipped: d3d9.dll is not loaded yet\n");
		return false;
	}

	PBYTE pDirect3DCreate9Ex = (PBYTE)GetProcAddress(hM_d3d9, "Direct3DCreate9Ex");
	PBYTE pDirect3DCreate9 = (PBYTE)GetProcAddress(hM_d3d9, "Direct3DCreate9");
	if (!pDirect3DCreate9Ex && !pDirect3DCreate9)
	{
		LOG(0, "[HookDiag] Early D3D9 factory hook skipped: neither factory export resolved\n");
		return false;
	}

	s_placed = true;

	HookOptionalDetour(pDirect3DCreate9Ex, "Direct3DCreate9Ex");
	HookOptionalDetour(pDirect3DCreate9, "Direct3DCreate9");

	// Sampled before our own detour lands, or the answer is always "us".
	const bool foreignOwnerAtStartup = IsExportForeignOwned(pDirect3DCreate9Ex, hM_d3d9);
	s_d3d9ExportForeignOwnedAtStartup = foreignOwnerAtStartup;
	if (foreignOwnerAtStartup)
	{
		LOG(0, "[HookDiag] Direct3DCreate9Ex is already hooked by another module before we install\n");
	}

	orig_Direct3DCreate9Ex = (Direct3DCreate9Ex_t)InstallDetour(pDirect3DCreate9Ex, (LPBYTE)hook_Direct3DCreate9Ex, "Direct3DCreate9Ex");
	orig_Direct3DCreate9 = (Direct3DCreate9_t)InstallDetour(pDirect3DCreate9, (LPBYTE)hook_Direct3DCreate9, "Direct3DCreate9");
	ArmWatchdog(g_watchedD3DCreate9Ex, pDirect3DCreate9Ex, "Direct3DCreate9Ex", true);
	ArmWatchdog(g_watchedD3DCreate9, pDirect3DCreate9, "Direct3DCreate9");
	// Watched from the moment the detour lands, not once settings are loaded. Hooking this
	// early, other hookers that used to patch the export before us (a heap trampoline at
	// 0x76860C4A on the dev machine, 90 ms later) now patch it after us, and the fallback
	// policy below only runs once settings.ini has been read - up to ~400 ms on a cold disk.
	StartEarlyEvictionWatch();
	StartSimulatedOptimus(pDirect3DCreate9Ex);
	return true;
}

// The game opens every data file with no sharing (CreateFileA(path, GENERIC_READ, 0, ...,
// OPEN_EXISTING) in its file reader, 0x0044xxxx / 0x00450xxx). A second copy of the game
// loading the same .pac at the same moment gets a failed open, a null file slot, and the
// BBCF+0x57B5A crash (four Replay AI worker copies, 2026-11-13). Read-only opens of existing
// files are let through with FILE_SHARE_READ instead: nothing changes for a single copy.
namespace
{
	typedef HANDLE(WINAPI* CreateFileA_t)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
	CreateFileA_t g_gameCreateFileA = nullptr;

	HANDLE WINAPI CreateFileA_SharedRead(LPCSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES security,
		DWORD disposition, DWORD flags, HANDLE templateFile)
	{
		if (access == GENERIC_READ && share == 0 && disposition == OPEN_EXISTING)
			share = FILE_SHARE_READ;
		// The game reads its data unbuffered (FILE_FLAG_NO_BUFFERING, FileReaderThread
		// 0x44FB70, synchronous reads), so every battle load reads the characters, stage and
		// common files from the disk again. The reads go through Windows' file cache instead:
		// each file comes off the disk once and from memory on every load after it. (A
		// buffered read takes the sector-sized requests of an unbuffered one as they are; the
		// cache is system memory, not the game's 2 GB.)
		//  - A bot build loads a battle per replay in several copies of the game at once:
		//    measured 2026-11-15 on a hard disk, eight copies read 99 MB/s without pause,
		//    queued five deep, and a load took 4.9 s against 2.5 s alone. Bot builds were the
		//    only users of this until 2026-12-18.
		//  - Every player's match load: the frames the game freezes for while the VS screen
		//    comes up and while the battle starts are its own loading (the same with no mod at
		//    all). Measured 2026-12-18 on a hard disk, training from the character select:
		//    VS screen ~0.9-1.3 s and battle start ~0.7-0.9 s of frozen frames (vanilla up to
		//    3.7 s); with the files cached 0.23 s and 0.43 s - what is left is the game making
		//    its textures, not reading. The first load after the files left the cache is
		//    unchanged. D:\Temp\matchload has the runs.
		if (access == GENERIC_READ && disposition == OPEN_EXISTING && (flags & FILE_FLAG_NO_BUFFERING))
			flags &= ~FILE_FLAG_NO_BUFFERING;
		return g_gameCreateFileA(name, access, share, security, disposition, flags, templateFile);
	}
}

bool InstallSharedFileReadHook()
{
	if (g_gameCreateFileA)
		return true;
	void** slot = FindImportSlot(GetModuleHandleA(nullptr), "kernel32.dll", "CreateFileA");
	if (!slot || !IsPlausibleImportTarget(*slot))
		return false;
	DWORD oldProtect = 0;
	if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProtect))
		return false;
	g_gameCreateFileA = reinterpret_cast<CreateFileA_t>(*slot);
	*slot = reinterpret_cast<void*>(&CreateFileA_SharedRead);
	VirtualProtect(slot, sizeof(void*), oldProtect, &oldProtect);
	LOG(1, "[Hooks] game file opens are shared for reading (CreateFileA import)\n");
	return true;
}

// The import-table fallback half of the D3D9 factory hooks. Split out because it reads
// D3D9IatFallbackHook, and the detours above now go in before settings.ini is read (on a
// cold disk reading it took ~380 ms, long enough for the game to create its device first).
// Runs once settings are loaded; idempotent, and a no-op if the detours never went in.
bool applyD3D9IatFallbackPolicy_detours()
{
	static bool s_applied = false;
	if (s_applied || !orig_Direct3DCreate9Ex)
	{
		return s_applied;
	}
	s_applied = true;
	const bool foreignOwnerAtStartup = s_d3d9ExportForeignOwnedAtStartup;

	// Decide up front whether the export is contested. Waiting for the
	// watchdog to observe an eviction is a race we can lose - on the reporting
	// machine nvd3d9wrap re-hooked ~330ms after us, before the Steam callback
	// pump had even started ticking - so if someone already owned the export
	// when we got here, install the import-table fallback immediately rather
	// than hoping to notice in time.
	//
	// enum: 0 = Off, 1 = Automatic, 2 = Always (settings.def D3D9IatFallbackHook)
	const int iatMode = Settings::settingsIni.d3d9IatFallbackHook;
	if (iatMode == 2)
	{
		InstallD3DIatHook("setting = Always");
	}
	else if (iatMode == 1 && foreignOwnerAtStartup)
	{
		InstallD3DIatHook("export already owned by a foreign module at startup");
	}
	else if (iatMode == 1 && OptimusInjectorLoaded())
	{
		// Since b079319 we hook before nvd3d9wrap does, so the export is not foreign-owned
		// yet - its prologue is only NVIDIA's heap stub, which also looks like the
		// harmless overlay trampolines seen on most machines. The injector being loaded is
		// the signal that survives the ordering.
		InstallD3DIatHook("NVIDIA Optimus injector loaded (nvinit/nvd3d9wrap)");
	}
	else
	{
		LOG(2, "[HookDiag][IAT] Fallback not needed at startup (mode=%d, foreignOwner=%d)\n",
			iatMode, foreignOwnerAtStartup ? 1 : 0);
	}

	if (iatMode == 1 && !g_iatHookInstalled)
	{
		StartEarlyEvictionWatch(); // normally already running since the detours went in
	}

	return true;
}

// SteamAPI_Init, on its own, as early as the D3D factory exports.
//
// The game calls this once, within the first few hundred milliseconds, and our
// detour is the only thing that installs the game-side hooks which capture the
// Steam interface pointers into g_tempVals. Miss the call and those stay null
// forever: InitSteamApiWrappers then builds nothing, pSteamApiHelper is never
// created, and WindowManager::Render returns at its null check on every single
// frame. The mod loads, initialises, places every hook, logs "Finished
// initialization" - and never draws. That is the "mod didn't load on cold boot"
// report, and it is not a load failure at all.
//
// Measured across three launches on 2026-09-06, time from "About to place Detours
// hooks" to this detour landing, against whether SteamAPI_Init was then seen:
//
//   04:00:02  +160 ms from thread entry   missed   no overlay
//   04:00:45  +1992 ms                    missed   no overlay
//   04:01:19  +18 ms                      caught, by 70 ms   overlay fine
//
// The 1992 ms case is placeHooks_detours' own diagnostics - module enumeration
// with version queries, display adapters, game folder listing - running off a cold
// disk before it gets to installing anything. Even the good launch only won by
// 70 ms. Installing here instead moves it to roughly 20 ms after the init thread
// starts, which is as early as this thread can act.
//
// This improves the odds decisively rather than removing the race: if the game
// calls SteamAPI_Init within the first ~20 ms we still lose. Making the overlay
// survive a missed capture is a separate job - WindowManager::Render's guard
// protects roughly 78 dereferences of Steam-dependent managers spread across a
// dozen overlay files, and that audit does not belong bolted onto a timing fix.
//
// Idempotent and safe to fail, exactly like the D3D factory hooks: if
// steam_api.dll is not loaded yet there is nothing to hook and nothing to miss,
// and placeHooks_detours installs it at the point it always did.
// Test knob (dev builds), BBCF_IM_TEST_STEAMFREE_REAL_INIT_HOOK=1 on a Steam-free copy: SteamAPI_Init
// is routed to the offline fake only, and placeSteamInitHook_detours detours over it when and where it
// does on a real install. Without it a Steam-free copy catches SteamAPI_Init in DllMain whatever the
// mod's timing, so it could never show the start-up race on that call.
static bool SteamFreeTestRealInitHook()
{
#ifdef BBCF_DEV_TOOLS
	static const bool s_on = []
	{
		wchar_t value[8] = {};
		return GetEnvironmentVariableW(L"BBCF_IM_TEST_STEAMFREE_REAL_INIT_HOOK", value, 8) > 0 && _wtoi(value) != 0;
	}();
	return s_on;
#else
	return false;
#endif
}

bool placeSteamInitHook_detours()
{
	static bool s_placed = false;
	if (s_placed)
	{
		return true;
	}

	HMODULE hM_steam_api = GetModuleHandleA("steam_api.dll");
	if (!hM_steam_api)
	{
		LOG(2, "[HookDiag] Early SteamAPI_Init hook skipped: steam_api.dll is not loaded yet\n");
		return false;
	}

	PBYTE pSteamAPI_Init = (PBYTE)GetProcAddress(hM_steam_api, "SteamAPI_Init");
	if (!pSteamAPI_Init)
	{
		LOG(0, "[HookDiag] Early SteamAPI_Init hook skipped: export did not resolve\n");
		return false;
	}

	s_placed = true;
	ArmTestCopyHidden();
	// A Steam-free test copy routed SteamAPI_Init to hook_SteamAPI_Init (over the fake) in DllMain,
	// unless the test knob below left it to this detour, as on a real install.
	if (SteamFree::Active() && !SteamFreeTestRealInitHook())
		return true;

	HookOptionalDetour(pSteamAPI_Init, "SteamAPI_Init");
	orig_SteamAPI_Init = (SteamAPI_Init_t)InstallDetour(pSteamAPI_Init, (LPBYTE)hook_SteamAPI_Init, "SteamAPI_Init");
	return true;
}

#ifdef BBCF_DEV_TOOLS
// Dev builds, a TestLink copy with SteamFree=1 (SteamFree.h): from DllMain, before the game runs.
// steam_api.dll's entry points go to offline fakes; the four the mod hooks go to the mod's hooks,
// whose "original" is the fake, so the mod's Steam-side logic (interface capture, the callback
// pump's ticks) runs as usual on top of a Steam that is not there.
bool placeSteamFreeHooks_detours()
{
	if (!SteamFree::Active())
		return false;
	orig_SteamAPI_RunCallbacks = &SteamFree::RunCallbacks;
	orig_SteamAPI_RegisterCallResult = (SteamAPI_RegisterCallResult_t)&SteamFree::RegisterCallResult;
	orig_SteamAPI_UnregisterCallResult = (SteamAPI_UnregisterCallResult_t)&SteamFree::UnregisterCallResult;
	const SteamFree::Route routes[] = {
		{ "SteamAPI_RunCallbacks", (void*)&hook_SteamAPI_RunCallbacks },
		{ "SteamAPI_RegisterCallResult", (void*)&hook_SteamAPI_RegisterCallResult },
		{ "SteamAPI_UnregisterCallResult", (void*)&hook_SteamAPI_UnregisterCallResult },
		{ "SteamAPI_Init", (void*)&hook_SteamAPI_Init },
	};
	int routeCount = (int)(sizeof(routes) / sizeof(routes[0]));
	if (SteamFreeTestRealInitHook())
		--routeCount;   // SteamAPI_Init stays on the fake; placeSteamInitHook_detours detours over it
	else
		orig_SteamAPI_Init = (SteamAPI_Init_t)&SteamFree::Init;
	return SteamFree::Install(routes, routeCount);
}
#endif

bool placeHooks_detours()
{
	LOG(1, "placeHooks_detours\n");
	const bool steamFree = SteamFree::Active();
	ArmTestCopyHidden();
	NoFocusArm();

	LogOsVersion();
	LogDisplayAdapters();
	LogGameFolderContents();
	LogLoadedModules("placeHooks");
	LogD3DDiagnostics("placeHooks");

	HMODULE hM_d3d9 = GetModuleHandleA("d3d9.dll");
	HMODULE hM_d3dx9_43 = GetModuleHandleA("d3dx9_43.dll");
	HMODULE hM_steam_api = GetModuleHandleA("steam_api.dll");
	HMODULE hM_user32 = GetModuleHandleA("user32.dll");

	PBYTE pDirect3DCreate9Ex = hM_d3d9 ? (PBYTE)GetProcAddress(hM_d3d9, "Direct3DCreate9Ex") : nullptr;
	PBYTE pDirect3DCreate9 = hM_d3d9 ? (PBYTE)GetProcAddress(hM_d3d9, "Direct3DCreate9") : nullptr;
	PBYTE pD3DXCreateEffect = hM_d3dx9_43 ? (PBYTE)GetProcAddress(hM_d3dx9_43, "D3DXCreateEffect") : nullptr;
	PBYTE pD3DXCreateSprite = hM_d3dx9_43 ? (PBYTE)GetProcAddress(hM_d3dx9_43, "D3DXCreateSprite") : nullptr;
	PBYTE pSteamAPI_Init = hM_steam_api && !steamFree ? (PBYTE)GetProcAddress(hM_steam_api, "SteamAPI_Init") : nullptr;
	PBYTE pSteamAPI_RunCallbacks = hM_steam_api && !steamFree ? (PBYTE)GetProcAddress(hM_steam_api, "SteamAPI_RunCallbacks") : nullptr;
	PBYTE pSteamAPI_RegisterCallResult = hM_steam_api && !steamFree ? (PBYTE)GetProcAddress(hM_steam_api, "SteamAPI_RegisterCallResult") : nullptr;
	PBYTE pSteamAPI_UnregisterCallResult = hM_steam_api && !steamFree ? (PBYTE)GetProcAddress(hM_steam_api, "SteamAPI_UnregisterCallResult") : nullptr;
	// [DISABLED: Steam acquisition diagnostics - sections 58-65; all paths confirmed installed but zero calls observed; removing reduces injection surface]
	// PBYTE pSteamInternal_CreateInterface = (PBYTE)GetProcAddress(hM_steam_api, "SteamInternal_CreateInterface");
	// PBYTE pSteamClient = (PBYTE)GetProcAddress(hM_steam_api, "SteamClient");
	// PBYTE pSteamUserStats = (PBYTE)GetProcAddress(hM_steam_api, "SteamUserStats");
	// PBYTE pSteamAPI_ISteamClient_GetISteamUserStats = (PBYTE)GetProcAddress(hM_steam_api, "SteamAPI_ISteamClient_GetISteamUserStats");
	// PBYTE pSteamAPI_ISteamUserStats_StoreStats = (PBYTE)GetProcAddress(hM_steam_api, "SteamAPI_ISteamUserStats_StoreStats");
	// PBYTE pSteamAPI_ISteamUserStats_FindOrCreateLeaderboard = (PBYTE)GetProcAddress(hM_steam_api, "SteamAPI_ISteamUserStats_FindOrCreateLeaderboard");
	// PBYTE pSteamAPI_ISteamUserStats_FindLeaderboard = (PBYTE)GetProcAddress(hM_steam_api, "SteamAPI_ISteamUserStats_FindLeaderboard");
	PBYTE pSteamAPI_ISteamUserStats_UploadLeaderboardScore = hM_steam_api && !steamFree ? (PBYTE)GetProcAddress(hM_steam_api, "SteamAPI_ISteamUserStats_UploadLeaderboardScore") : nullptr;
	PBYTE pCreateWindowExW = hM_user32 ? (PBYTE)GetProcAddress(hM_user32, "CreateWindowExW") : nullptr;

	InstallSharedFileReadHook();
	HookOptionalDetour((PBYTE)pDirect3DCreate9Ex, "Direct3DCreate9Ex");
	HookOptionalDetour((PBYTE)pDirect3DCreate9, "Direct3DCreate9");
	HookOptionalDetour((PBYTE)pD3DXCreateEffect, "D3DXCreateEffect");
	HookOptionalDetour((PBYTE)pD3DXCreateSprite, "D3DXCreateSprite");
	if (!steamFree)
	{
		HookOptionalDetour((PBYTE)pSteamAPI_Init, "SteamAPI_Init");
		HookOptionalDetour((PBYTE)pSteamAPI_RunCallbacks, "SteamAPI_RunCallbacks");
		HookOptionalDetour((PBYTE)pSteamAPI_RegisterCallResult, "SteamAPI_RegisterCallResult");
		HookOptionalDetour((PBYTE)pSteamAPI_UnregisterCallResult, "SteamAPI_UnregisterCallResult");
	}
	// [DISABLED: acquisition diagnostic HookOptionalDetour calls - sections 58-65]
	// if (!HookOptionalDetour((PBYTE)pSteamInternal_CreateInterface, "SteamInternal_CreateInterface")) return false;
	// if (!HookOptionalDetour((PBYTE)pSteamClient, "SteamClient")) return false;
	// if (!HookOptionalDetour((PBYTE)pSteamUserStats, "SteamUserStats")) return false;
	// if (!HookOptionalDetour((PBYTE)pSteamAPI_ISteamClient_GetISteamUserStats, "SteamAPI_ISteamClient_GetISteamUserStats")) return false;
	// if (!HookOptionalDetour((PBYTE)pSteamAPI_ISteamUserStats_StoreStats, "SteamAPI_ISteamUserStats_StoreStats")) return false;
	// if (!HookOptionalDetour((PBYTE)pSteamAPI_ISteamUserStats_FindOrCreateLeaderboard, "SteamAPI_ISteamUserStats_FindOrCreateLeaderboard")) return false;
	// if (!HookOptionalDetour((PBYTE)pSteamAPI_ISteamUserStats_FindLeaderboard, "SteamAPI_ISteamUserStats_FindLeaderboard")) return false;
	if (!steamFree)
		HookOptionalDetour((PBYTE)pSteamAPI_ISteamUserStats_UploadLeaderboardScore, "SteamAPI_ISteamUserStats_UploadLeaderboardScore");
	HookOptionalDetour((PBYTE)pCreateWindowExW, "CreateWindowExW");

	// Keep our top-level filter installed no matter who tries to replace it.
	//
	// BBCF's CRT contains, at static 0x007B2533, the sequence
	//   SetUnhandledExceptionFilter(NULL); UnhandledExceptionFilter(record);
	// which exists precisely to stop the application's filter from running before WER
	// gets the fault. Since dinput8 is a static import of BBCF.exe our DllMain always
	// registers first, so we are always the filter that gets deleted. That is why 141 of
	// 147 recorded access violations produced no crash bundle. See docs/CrashCapture.md.
	orig_SetUnhandledExceptionFilter = (SetUnhandledExceptionFilter_t)InstallDetour(
		(PBYTE)&SetUnhandledExceptionFilter, (LPBYTE)hook_SetUnhandledExceptionFilter,
		"SetUnhandledExceptionFilter");

	// Normally already done from the init thread before the BGM step, in which case
	// this is a no-op. Still called here so the hooks land even if d3d9.dll had not
	// been loaded yet at that point - this is where they always used to be installed.
	placeD3D9FactoryHooks_detours();
	applyD3D9IatFallbackPolicy_detours();

	orig_D3DXCreateEffect = (D3DXCreateEffect_t)InstallDetour(pD3DXCreateEffect, (LPBYTE)hook_D3DXCreateEffect, "D3DXCreateEffect");
	orig_D3DXCreateSprite = (D3DXCreateSprite_t)InstallDetour(pD3DXCreateSprite, (LPBYTE)hook_D3DXCreateSprite, "D3DXCreateSprite");
	// Normally already installed from the init thread before the BGM step; this is
	// a no-op then. Still called here so it lands even if steam_api.dll had not been
	// loaded yet at that point - this is where it always used to be installed.
	placeSteamInitHook_detours();

	// A Steam-free copy has these routed already, with the fakes as their originals.
	if (!steamFree)
	{
		orig_SteamAPI_RunCallbacks = (SteamAPI_RunCallbacks_t)InstallDetour(pSteamAPI_RunCallbacks, (LPBYTE)hook_SteamAPI_RunCallbacks, "SteamAPI_RunCallbacks");
		orig_SteamAPI_RegisterCallResult = (SteamAPI_RegisterCallResult_t)InstallDetour(pSteamAPI_RegisterCallResult, (LPBYTE)hook_SteamAPI_RegisterCallResult, "SteamAPI_RegisterCallResult");
		orig_SteamAPI_UnregisterCallResult = (SteamAPI_UnregisterCallResult_t)InstallDetour(pSteamAPI_UnregisterCallResult, (LPBYTE)hook_SteamAPI_UnregisterCallResult, "SteamAPI_UnregisterCallResult");
	}
	// [DISABLED: acquisition diagnostic DetourFunction installs - sections 58-65]
	// if (pSteamInternal_CreateInterface) orig_SteamInternal_CreateInterface = ...
	// if (pSteamClient) orig_SteamClient = ...
	// if (pSteamUserStats) orig_SteamUserStats = ...
	// if (pSteamAPI_ISteamClient_GetISteamUserStats) orig_SteamAPI_ISteamClient_GetISteamUserStats = ...
	// if (pSteamAPI_ISteamUserStats_StoreStats) orig_SteamAPI_ISteamUserStats_StoreStats = ...
	// if (pSteamAPI_ISteamUserStats_FindOrCreateLeaderboard) orig_SteamAPI_ISteamUserStats_FindOrCreateLeaderboard = ...
	// if (pSteamAPI_ISteamUserStats_FindLeaderboard) orig_SteamAPI_ISteamUserStats_FindLeaderboard = ...
	if (!steamFree)
		orig_SteamAPI_ISteamUserStats_UploadLeaderboardScore = (SteamAPI_ISteamUserStats_UploadLeaderboardScore_t)InstallDetour(pSteamAPI_ISteamUserStats_UploadLeaderboardScore, (LPBYTE)hook_SteamAPI_ISteamUserStats_UploadLeaderboardScore, "SteamAPI_ISteamUserStats_UploadLeaderboardScore");
	orig_CreateWindowExW = (CreateWindowExW_t)InstallDetour(pCreateWindowExW, (LPBYTE)hook_CreateWindowExW, "CreateWindowExW");
	if (BotFarm::IsWorker() && hM_steam_api && !steamFree)
	{
		PBYTE pSteamAPI_WriteMiniDump = (PBYTE)GetProcAddress(hM_steam_api, "SteamAPI_WriteMiniDump");
		orig_SteamAPI_WriteMiniDump = (SteamAPI_WriteMiniDump_t)InstallDetour(pSteamAPI_WriteMiniDump, (LPBYTE)hook_SteamAPI_WriteMiniDump, "SteamAPI_WriteMiniDump");
	}

	return true;
}
