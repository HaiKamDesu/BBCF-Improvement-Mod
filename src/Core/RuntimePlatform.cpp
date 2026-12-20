#include "RuntimePlatform.h"

#include "Settings.h"

#include <Windows.h>

namespace
{
        bool HasEnvironmentVariable(const wchar_t* name)
        {
                return GetEnvironmentVariableW(name, nullptr, 0) > 0;
        }
}

bool IsWineOrProton()
{
        static int cached = -1;
        if (cached >= 0)
        {
                return cached != 0;
        }

        // The authoritative check: Wine and Proton always export this from ntdll, even in
        // prefixes where the SOFTWARE\WINE key is absent and no Proton variable is set.
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        const bool wineNtdll = ntdll && GetProcAddress(ntdll, "wine_get_version") != nullptr;

        HKEY hKey = nullptr;
        const bool wineRegistry =
                RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WINE", 0, KEY_READ, &hKey) == ERROR_SUCCESS;
        if (hKey)
        {
                RegCloseKey(hKey);
        }

        const bool protonEnv =
                HasEnvironmentVariable(L"STEAM_COMPAT_CLIENT_INSTALL_PATH") ||
                HasEnvironmentVariable(L"STEAM_COMPAT_DATA_PATH") ||
                HasEnvironmentVariable(L"PROTON_LOG");

        cached = (wineNtdll || wineRegistry || protonEnv) ? 1 : 0;
        return cached != 0;
}

bool IsSafeToUseControllerHooks()
{
        // True everywhere since 2026-12-20. Under Wine/Proton this used to return false and switch
        // every controller feature off, a guard put in without a diagnosis. Measured in a Linux
        // Steam + Proton 11 test distro with virtual pads (docs/Research/LinuxWineCompatibility.md
        // 13.9): Xbox 360, DualShock 4, DualSense and a generic DirectInput pad were each listed once
        // (Proton exposes them through XInput and the DirectInput copy is skipped as such), hotplug,
        // P1/P2 assignment, moving a pad between sides and the device page all worked, and the game
        // starts normally with the hooks on.
        return true;
}

bool IsControllerHooksRuntimeAllowed()
{
        // The force flag has to be read BEFORE the platform check, not after it. Testing
        // the platform first made the flag unable to do the one thing it exists for -
        // turning the hooks back on under Wine - because that branch returned false before
        // the flag was ever looked at. Users setting it to 1 saw nothing happen.
        if (Settings::settingsIni.ForceEnableControllerSettingHooks)
        {
                return true;
        }

        if (!IsSafeToUseControllerHooks())
        {
                return false;
        }

        return Settings::settingsIni.EnableControllerHooks;
}

const char* EnsureWineDinput8Override()
{
        if (!IsWineOrProton())
        {
                return nullptr;
        }

        const wchar_t* keyPath = L"Software\\Wine\\AppDefaults\\BBCF.exe\\DllOverrides";
        const wchar_t* wanted = L"native,builtin";
        HKEY key = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, keyPath, 0, nullptr, 0, KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
        {
                return "could not open HKCU\\Software\\Wine\\AppDefaults\\BBCF.exe\\DllOverrides";
        }

        wchar_t current[64] = {};
        DWORD size = sizeof(current) - sizeof(wchar_t);
        DWORD type = 0;
        const bool has = RegQueryValueExW(key, L"dinput8", nullptr, &type, reinterpret_cast<BYTE*>(current), &size) == ERROR_SUCCESS && type == REG_SZ;
        const char* result;
        if (has && (current[0] == L'n' || current[0] == L'N'))
        {
                // Already native first ("native", "native,builtin", "n,b"): someone's choice, kept.
                result = "already set (native first)";
        }
        else if (RegSetValueExW(key, L"dinput8", 0, REG_SZ, reinterpret_cast<const BYTE*>(wanted),
                static_cast<DWORD>((wcslen(wanted) + 1) * sizeof(wchar_t))) == ERROR_SUCCESS)
        {
                result = has ? "replaced a builtin-first value with native,builtin" : "written: native,builtin";
        }
        else
        {
                result = "write failed";
        }
        RegCloseKey(key);
        return result;
}
