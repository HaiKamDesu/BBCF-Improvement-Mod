#pragma once

// Reads, sets and clears the large-address-aware flag in an exe file (4 GB mode, LaaExe.h).
// Header-only: the mod uses it on BBCF.exe at start, and the uninstaller (BBCFIMUpdater) uses it
// to put BBCF.exe back exactly as Steam installed it.
//
// The flag is one bit of the PE file header. BBCF.exe's header checksum is 0 (not used), so the
// flagged file differs from Steam's in that one bit only, and clearing it gives back the
// identical file. A non-zero checksum is recomputed all the same, for any other build.

#include <Windows.h>
#include <string>
#include <vector>

namespace LaaExeFlag
{
	enum class State
	{
		Unreadable,   // missing, locked, or not a 32-bit PE
		Stock,
		Flagged,
	};

	// The NT headers inside a whole-file buffer, or null.
	inline IMAGE_NT_HEADERS32* Headers(std::vector<BYTE>& data)
	{
		if (data.size() < sizeof(IMAGE_DOS_HEADER))
			return nullptr;
		const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(data.data());
		if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 ||
			static_cast<size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS32) > data.size())
			return nullptr;
		auto* nt = reinterpret_cast<IMAGE_NT_HEADERS32*>(data.data() + dos->e_lfanew);
		if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC)
			return nullptr;
		return nt;
	}

	// The whole file, or with partialOk only its first maxBytes. A whole file over maxBytes fails.
	inline bool ReadFileBytes(const std::wstring& path, std::vector<BYTE>& out, DWORD maxBytes = 256u * 1024 * 1024, bool partialOk = false)
	{
		HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
		if (file == INVALID_HANDLE_VALUE)
			return false;
		LARGE_INTEGER size = {};
		bool ok = GetFileSizeEx(file, &size) && size.QuadPart > 0 && (partialOk || size.QuadPart <= maxBytes);
		if (ok)
		{
			const DWORD wanted = size.QuadPart > maxBytes ? maxBytes : static_cast<DWORD>(size.QuadPart);
			out.resize(wanted);
			DWORD read = 0;
			ok = ReadFile(file, out.data(), wanted, &read, nullptr) && read == wanted;
		}
		CloseHandle(file);
		return ok;
	}

	inline State Read(const std::wstring& path)
	{
		std::vector<BYTE> head;
		if (!ReadFileBytes(path, head, 4096, true))
			return State::Unreadable;
		const IMAGE_NT_HEADERS32* nt = Headers(head);
		if (!nt)
			return State::Unreadable;
		return (nt->FileHeader.Characteristics & IMAGE_FILE_LARGE_ADDRESS_AWARE) ? State::Flagged : State::Stock;
	}

	// The standard PE checksum (what imagehlp's CheckSumMappedFile computes).
	inline DWORD PeChecksum(const std::vector<BYTE>& data, size_t checksumOffset)
	{
		unsigned long long sum = 0;
		const size_t words = data.size() / 2;
		for (size_t i = 0; i < words; ++i)
		{
			if (i * 2 == checksumOffset || i * 2 == checksumOffset + 2)
				continue;
			sum += static_cast<unsigned>(data[i * 2]) | (static_cast<unsigned>(data[i * 2 + 1]) << 8);
			sum = (sum & 0xFFFF) + (sum >> 16);
		}
		if (data.size() & 1)
		{
			sum += data.back();
			sum = (sum & 0xFFFF) + (sum >> 16);
		}
		sum = (sum & 0xFFFF) + (sum >> 16);
		return static_cast<DWORD>(sum + data.size());
	}

	// Sets or clears the flag in a whole-file buffer. False when it is not a 32-bit PE.
	inline bool Apply(std::vector<BYTE>& data, bool flagged)
	{
		IMAGE_NT_HEADERS32* nt = Headers(data);
		if (!nt)
			return false;
		if (flagged)
			nt->FileHeader.Characteristics |= IMAGE_FILE_LARGE_ADDRESS_AWARE;
		else
			nt->FileHeader.Characteristics &= ~IMAGE_FILE_LARGE_ADDRESS_AWARE;
		if (nt->OptionalHeader.CheckSum != 0)
		{
			const size_t offset = reinterpret_cast<BYTE*>(&nt->OptionalHeader.CheckSum) - data.data();
			nt->OptionalHeader.CheckSum = PeChecksum(data, offset);
		}
		return true;
	}

	// Writes `data` as `path`, through a temporary file so a crash halfway never leaves a cut-off
	// exe. A running exe cannot be overwritten, but it can be renamed: when replacing fails, the
	// current file is moved aside to `asideName` (in the same folder; the caller deletes it once
	// nothing runs it any more) and the new one takes its place. Settings Windows keeps per exe
	// path (firewall rules, compatibility mode, GPU choice) stay, since the path is the same.
	inline bool WriteReplacing(const std::wstring& path, const std::vector<BYTE>& data, const std::wstring& asideName, std::string& error)
	{
		const std::wstring temp = path + L".bbcfim-tmp";
		HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file == INVALID_HANDLE_VALUE)
		{
			error = "could not create a temporary file next to BBCF.exe (Windows error " + std::to_string(GetLastError()) + ")";
			return false;
		}
		DWORD written = 0;
		bool ok = WriteFile(file, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) && written == data.size();
		const DWORD writeError = GetLastError();
		if (ok)
			FlushFileBuffers(file);
		CloseHandle(file);
		if (!ok)
		{
			DeleteFileW(temp.c_str());
			error = "could not write the temporary file (Windows error " + std::to_string(writeError) + ")";
			return false;
		}

		if (MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
			return true;

		// In use (the running game): move it aside, then put the new file in its place.
		const size_t slash = path.find_last_of(L"\\/");
		const std::wstring aside = (slash == std::wstring::npos ? std::wstring() : path.substr(0, slash + 1)) + asideName;
		DeleteFileW(aside.c_str());   // from an earlier switch; fails harmlessly while that one still runs
		std::wstring asideUsed = aside;
		if (!MoveFileExW(path.c_str(), asideUsed.c_str(), MOVEFILE_WRITE_THROUGH))
		{
			asideUsed = aside + L"." + std::to_wstring(GetCurrentProcessId());
			if (!MoveFileExW(path.c_str(), asideUsed.c_str(), MOVEFILE_WRITE_THROUGH))
			{
				const DWORD moveError = GetLastError();
				DeleteFileW(temp.c_str());
				error = "could not move BBCF.exe aside (Windows error " + std::to_string(moveError) + ")";
				return false;
			}
		}
		if (!MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH))
		{
			const DWORD moveError = GetLastError();
			MoveFileExW(asideUsed.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH);   // put it back
			DeleteFileW(temp.c_str());
			error = "could not put the new BBCF.exe in place (Windows error " + std::to_string(moveError) + ")";
			return false;
		}
		return true;
	}

	// Sets or clears the flag in the exe at `path`. True when the file ends up in that state
	// (also when it already was).
	inline bool Set(const std::wstring& path, bool flagged, const std::wstring& asideName, std::string& error)
	{
		const State now = Read(path);
		if (now == State::Unreadable)
		{
			error = "could not read BBCF.exe (Windows error " + std::to_string(GetLastError()) + ")";
			return false;
		}
		if ((now == State::Flagged) == flagged)
			return true;
		std::vector<BYTE> data;
		if (!ReadFileBytes(path, data))
		{
			error = "could not read BBCF.exe (Windows error " + std::to_string(GetLastError()) + ")";
			return false;
		}
		if (!Apply(data, flagged))
		{
			error = "BBCF.exe is not a 32-bit Windows program";
			return false;
		}
		if (!WriteReplacing(path, data, asideName, error))
			return false;
		if ((Read(path) == State::Flagged) != flagged)
		{
			error = "BBCF.exe did not keep the change";
			return false;
		}
		return true;
	}
}
