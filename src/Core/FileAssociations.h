#pragma once

// The mod's file types in Windows (double-click / Open with), shared by the mod (FileImport.cpp,
// which registers them) and BBCFIM_Link.exe (BBCFIMUpdater.cpp: --import checks a file against
// this table, and --uninstall removes the registration). Header only: plain Win32, no mod code.
//
// Per user, no administrator rights: HKCU\Software\Classes. Each extension gets a ProgID
// "BBCFIM.<kind>" whose open command is BBCF_IM\BBCFIM_Link.exe --import "%1", listed under the
// extension's OpenWithProgids. The extension's default is only set when nothing else holds it,
// so a program that already owns one keeps it (.hpl, which other BlazBlue palette tools use, is
// only ever added to "Open with"). Removal deletes only what is ours.
#include <Windows.h>
#include <ShlObj.h>

#include <string>

namespace FileAssociations
{
	struct Type
	{
		const wchar_t* ext;           // with the dot, lower case
		const wchar_t* progId;
		const wchar_t* description;   // Explorer's "Type" column
		bool claimDefault;            // false: "Open with" only
		unsigned long long maxBytes;  // BBCFIM_Link.exe refuses anything larger
	};

	inline const Type* Types(size_t& count)
	{
		static const Type kTypes[] = {
			{ L".cfpl", L"BBCFIM.Palette", L"BBCF Improvement Mod palette", true, 1ull << 20 },
			{ L".hpl", L"BBCFIM.Palette", L"BBCF Improvement Mod palette", false, 1ull << 20 },
			{ L".bbcfbot", L"BBCFIM.GhostBot", L"BBCF Improvement Mod Ghost Bot", true, 4ull << 30 },
			{ L".bbcfim-jukebox", L"BBCFIM.Jukebox", L"BBCF Improvement Mod Jukebox file", true, 4ull << 30 },
			{ L".bbcfim-music", L"BBCFIM.Jukebox", L"BBCF Improvement Mod Jukebox file", true, 4ull << 30 },
			{ L".bbcfim-playlist", L"BBCFIM.Jukebox", L"BBCF Improvement Mod Jukebox file", true, 4ull << 30 },
			{ L".bbcflab", L"BBCFIM.TrainingFile", L"BBCF Improvement Mod training file", true, 256ull << 20 },
			{ L".playback", L"BBCFIM.Playback", L"BBCF Improvement Mod playback", true, 64ull << 20 },
			{ L".upl", L"BBCFIM.PlaybackLibrary", L"BBCF Improvement Mod playback library", true, 1ull << 30 },
			// (.urt, replay takeover profiles: not while that feature is off in the builds)
		};
		count = sizeof(kTypes) / sizeof(kTypes[0]);
		return kTypes;
	}

	// The type of a path's extension, or null.
	inline const Type* Find(const std::wstring& path)
	{
		const size_t slash = path.find_last_of(L"\\/");
		const size_t dot = path.find_last_of(L'.');
		if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash))
			return nullptr;
		const std::wstring ext = path.substr(dot);
		size_t count = 0;
		const Type* types = Types(count);
		for (size_t i = 0; i < count; ++i)
			if (_wcsicmp(types[i].ext, ext.c_str()) == 0)
				return &types[i];
		return nullptr;
	}

	namespace detail
	{
		const wchar_t* const kClasses = L"Software\\Classes\\";

		// Writes a string value only when it differs; *changed set when it did.
		inline bool SetString(const std::wstring& sub, const wchar_t* name, const std::wstring& value, bool* changed)
		{
			HKEY key = nullptr;
			if (RegCreateKeyExW(HKEY_CURRENT_USER, sub.c_str(), 0, nullptr, 0, KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
				return false;
			wchar_t current[1024] = {};
			DWORD bytes = sizeof(current) - sizeof(wchar_t), type = 0;
			const bool same = RegQueryValueExW(key, name, nullptr, &type, (BYTE*)current, &bytes) == ERROR_SUCCESS && type == REG_SZ && value == current;
			const bool ok = same || RegSetValueExW(key, name, 0, REG_SZ, (const BYTE*)value.c_str(), (DWORD)((value.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
			if (!same && ok && changed)
				*changed = true;
			RegCloseKey(key);
			return ok;
		}

		inline bool SetEmpty(const std::wstring& sub, const wchar_t* name, bool* changed)
		{
			HKEY key = nullptr;
			if (RegCreateKeyExW(HKEY_CURRENT_USER, sub.c_str(), 0, nullptr, 0, KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
				return false;
			bool ok = RegQueryValueExW(key, name, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
			if (!ok)
			{
				ok = RegSetValueExW(key, name, 0, REG_NONE, nullptr, 0) == ERROR_SUCCESS;
				if (ok && changed)
					*changed = true;
			}
			RegCloseKey(key);
			return ok;
		}

		inline std::wstring GetString(const std::wstring& sub, const wchar_t* name)
		{
			wchar_t buf[1024] = {};
			DWORD bytes = sizeof(buf) - sizeof(wchar_t);
			if (RegGetValueW(HKEY_CURRENT_USER, sub.c_str(), name, RRF_RT_REG_SZ, nullptr, buf, &bytes) != ERROR_SUCCESS)
				return L"";
			return buf;
		}

		// Deletes a key only when nothing is left in it (no values, no subkeys).
		inline void DeleteIfEmpty(const std::wstring& sub)
		{
			HKEY key = nullptr;
			if (RegOpenKeyExW(HKEY_CURRENT_USER, sub.c_str(), 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS)
				return;
			DWORD subkeys = 0, values = 0;
			const bool empty = RegQueryInfoKeyW(key, nullptr, nullptr, nullptr, &subkeys, nullptr, nullptr, &values, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS &&
				subkeys == 0 && values == 0;
			RegCloseKey(key);
			if (empty)
				RegDeleteKeyW(HKEY_CURRENT_USER, sub.c_str());
		}
	}

	// Registers every type to `linkExe` (BBCF_IM\BBCFIM_Link.exe). Writes only what differs.
	inline bool Register(const std::wstring& linkExe, bool* changedOut = nullptr)
	{
		using namespace detail;
		bool changed = false, ok = true;
		const std::wstring quoted = L"\"" + linkExe + L"\"";
		size_t count = 0;
		const Type* types = Types(count);
		for (size_t i = 0; i < count; ++i)
		{
			const Type& t = types[i];
			const std::wstring prog = std::wstring(kClasses) + t.progId;
			ok &= SetString(prog, nullptr, t.description, &changed);
			ok &= SetString(prog + L"\\DefaultIcon", nullptr, quoted + L",0", &changed);
			ok &= SetString(prog + L"\\shell\\open\\command", nullptr, quoted + L" --import \"%1\"", &changed);
			const std::wstring ext = std::wstring(kClasses) + t.ext;
			ok &= SetEmpty(ext + L"\\OpenWithProgids", t.progId, &changed);
			if (t.claimDefault)
			{
				const std::wstring current = GetString(ext, nullptr);
				if (current.empty() || current == t.progId)
					ok &= SetString(ext, nullptr, t.progId, &changed);
			}
		}
		if (changed)
			SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
		if (changedOut)
			*changedOut = changed;
		return ok;
	}

	// Removes everything Register wrote (and only that). Returns how many keys/values went.
	inline int Unregister()
	{
		using namespace detail;
		int removed = 0;
		size_t count = 0;
		const Type* types = Types(count);
		for (size_t i = 0; i < count; ++i)
		{
			const Type& t = types[i];
			const std::wstring ext = std::wstring(kClasses) + t.ext;
			HKEY key = nullptr;
			if (RegOpenKeyExW(HKEY_CURRENT_USER, (ext + L"\\OpenWithProgids").c_str(), 0, KEY_SET_VALUE, &key) == ERROR_SUCCESS)
			{
				removed += RegDeleteValueW(key, t.progId) == ERROR_SUCCESS;
				RegCloseKey(key);
			}
			DeleteIfEmpty(ext + L"\\OpenWithProgids");
			if (GetString(ext, nullptr) == t.progId &&
				RegOpenKeyExW(HKEY_CURRENT_USER, ext.c_str(), 0, KEY_SET_VALUE, &key) == ERROR_SUCCESS)
			{
				removed += RegDeleteValueW(key, nullptr) == ERROR_SUCCESS;
				RegCloseKey(key);
			}
			DeleteIfEmpty(ext);
		}
		for (size_t i = 0; i < count; ++i)
			removed += RegDeleteTreeW(HKEY_CURRENT_USER, (std::wstring(kClasses) + types[i].progId).c_str()) == ERROR_SUCCESS &&
				RegDeleteKeyW(HKEY_CURRENT_USER, (std::wstring(kClasses) + types[i].progId).c_str()) == ERROR_SUCCESS;
		if (removed > 0)
			SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
		return removed;
	}
}
