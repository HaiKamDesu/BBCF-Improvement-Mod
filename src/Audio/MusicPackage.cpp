#include "MusicPackage.h"

#include "Core/logger.h"
#include "Core/utils.h"

#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include "miniz.h"

#include <windows.h>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
#include <algorithm>
#include <sstream>

namespace MusicPackage
{
	const char* const kReplacementExtension = "bbcfim-music";
	const char* const kPlaylistExtension = "bbcfim-playlist";

	namespace
	{
		const char* const kManifestName = "manifest.ini";
		const std::vector<std::pair<std::string, std::string>> kEmptySection;

		std::string Serialize(const Manifest& manifest, const std::string& kind)
		{
			std::ostringstream out;
			out << "; BBCF Improvement Mod " << kind << ". Open it from the mod's menu to use it.\n";
			// [Package] first, whatever map order says: it is what identifies the file.
			const auto writeSection = [&](const std::string& name) {
				out << "[" << name << "]\n";
				for (const auto& entry : manifest.Section(name))
					out << entry.first << "=" << entry.second << "\n";
				out << "\n";
			};
			writeSection("Package");
			for (const auto& section : manifest.sections)
			{
				if (section.first != "Package")
					writeSection(section.first);
			}
			return out.str();
		}

		Manifest Parse(const std::string& text)
		{
			Manifest manifest;
			std::istringstream in(text);
			std::string line;
			std::string section;
			while (std::getline(in, line))
			{
				if (!line.empty() && line.back() == '\r')
					line.pop_back();
				if (line.empty() || line[0] == ';' || line[0] == '#')
					continue;
				if (line.front() == '[' && line.back() == ']')
				{
					section = line.substr(1, line.size() - 2);
					continue;
				}
				const size_t eq = line.find('=');
				if (eq == std::string::npos || section.empty())
					continue;
				manifest.Add(section, line.substr(0, eq), line.substr(eq + 1));
			}
			return manifest;
		}

		bool FileExistsW(const std::string& path)
		{
			const DWORD attributes = GetFileAttributesW(utf8_to_utf16(path).c_str());
			return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
		}

		long long FileSize(const std::string& path)
		{
			WIN32_FILE_ATTRIBUTE_DATA data = {};
			if (!GetFileAttributesExW(utf8_to_utf16(path).c_str(), GetFileExInfoStandard, &data))
				return -1;
			return (static_cast<long long>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
		}

		// Creates every missing folder of an absolute path.
		void CreateFolders(const std::string& dir)
		{
			std::wstring wide = utf8_to_utf16(dir);
			for (size_t i = 3; i <= wide.size(); ++i)
			{
				if (i == wide.size() || wide[i] == L'\\' || wide[i] == L'/')
					CreateDirectoryW(wide.substr(0, i).c_str(), NULL);
			}
		}

		// Where an archived song lands: the path asked for, unless it is taken by a
		// different file, then "name (2).ext" and so on.
		std::string ChooseDestination(const std::string& wanted, long long size)
		{
			const size_t slash = wanted.find_last_of("\\/");
			const std::string dir = slash == std::string::npos ? std::string() : wanted.substr(0, slash + 1);
			const std::string fileName = wanted.substr(dir.size());
			const size_t dot = fileName.find_last_of('.');
			const std::string stem = dot == std::string::npos ? fileName : fileName.substr(0, dot);
			const std::string ext = dot == std::string::npos ? "" : fileName.substr(dot);
			for (int n = 1; n < 1000; ++n)
			{
				const std::string candidate = dir + (n == 1 ? fileName : stem + " (" + std::to_string(n) + ")" + ext);
				if (!FileExistsW(candidate) || FileSize(candidate) == size)
					return candidate;
			}
			return wanted;
		}
	}

	void Manifest::Add(const std::string& section, const std::string& key, const std::string& value)
	{
		sections[section].emplace_back(key, value);
	}

	const std::vector<std::pair<std::string, std::string>>& Manifest::Section(const std::string& name) const
	{
		auto it = sections.find(name);
		return it == sections.end() ? kEmptySection : it->second;
	}

	std::string Manifest::Get(const std::string& section, const std::string& key, const std::string& fallback) const
	{
		for (const auto& entry : Section(section))
		{
			if (entry.first == key)
				return entry.second;
		}
		return fallback;
	}

	// How hard a file is squeezed: formats that are compressed already gain nothing from deflate
	// (flac, m4a: 0%; png, jpg alike) and are stored; the rest gets the strongest level (mp3
	// 1.7% on Kam's songs, from their tags and cover art; wav, bmp far more).
	static mz_uint LevelFor(const std::string& name)
	{
		const size_t dot = name.find_last_of('.');
		std::string ext = dot == std::string::npos ? std::string() : name.substr(dot + 1);
		for (char& c : ext) c = (char)tolower((unsigned char)c);
		static const char* const kStored[] = { "flac", "m4a", "aac", "ogg", "opus", "wma", "png", "jpg", "jpeg" };
		for (const char* e : kStored)
			if (ext == e) return MZ_NO_COMPRESSION;
		return MZ_UBER_COMPRESSION;
	}

	static WriteResult WriteNow(const std::string& path, const Manifest& manifest,
		const std::vector<SongFile>& songs, const std::string& kind, const std::shared_ptr<Progress>& progress)
	{
			WriteResult result;
			// Written beside the target and moved over it at the end, so a failed export
			// never leaves a half-written pack under the name the user chose.
			const std::string temp = path + ".partial";
			DeleteFileW(utf8_to_utf16(temp).c_str());

			mz_zip_archive zip = {};
			if (!mz_zip_writer_init_file_v2(&zip, temp.c_str(), 0, 0))
			{
				result.error = "Could not create the file (is the folder writable?)";
				return result;
			}
			// The kind is what an import checks first, so it is never left to the caller.
			Manifest stamped = manifest;
			if (stamped.Get("Package", "Kind").empty())
				stamped.Add("Package", "Kind", kind);
			const std::string text = Serialize(stamped, kind);
			if (progress)
			{
				long long total = 0;
				for (const SongFile& song : songs)
					total += (std::max)(0LL, FileSize(song.sourcePath));
				progress->totalBytes = total;
				progress->totalFiles = static_cast<int>(songs.size());
			}
			bool ok = mz_zip_writer_add_mem(&zip, kManifestName, text.data(), text.size(), MZ_UBER_COMPRESSION) != 0;
			for (const SongFile& song : songs)
			{
				if (!ok)
					break;
				if (!FileExistsW(song.sourcePath))
				{
					result.missingSongs.push_back(song.sourcePath);
					if (progress) ++progress->doneFiles;
					continue;
				}
				ok = mz_zip_writer_add_file(&zip, song.archiveName.c_str(), song.sourcePath.c_str(),
					nullptr, 0, LevelFor(song.archiveName)) != 0;
				if (progress)
				{
					progress->doneBytes += (std::max)(0LL, FileSize(song.sourcePath));
					++progress->doneFiles;
				}
				if (ok)
					++result.songsWritten;
				else
					result.error = "Could not add " + FileNameOf(song.sourcePath) + " (" +
						mz_zip_get_error_string(mz_zip_get_last_error(&zip)) + ")";
			}
			ok = ok && mz_zip_writer_finalize_archive(&zip);
			mz_zip_writer_end(&zip);
			if (!ok)
			{
				if (result.error.empty())
					result.error = "Could not finish writing the file (is the disk full?)";
				DeleteFileW(utf8_to_utf16(temp).c_str());
				return result;
			}
			if (!MoveFileExW(utf8_to_utf16(temp).c_str(), utf8_to_utf16(path).c_str(), MOVEFILE_REPLACE_EXISTING))
			{
				result.error = "Could not save over " + FileNameOf(path) + " (is it open somewhere?)";
				DeleteFileW(utf8_to_utf16(temp).c_str());
				return result;
			}
			result.ok = true;
			LOG(1, "[MusicPackage] Wrote %s \"%s\": %d song(s), %d missing\n", kind.c_str(), path.c_str(),
				result.songsWritten, static_cast<int>(result.missingSongs.size()));
			return result;
	}

	std::future<WriteResult> WriteAsync(const std::string& path, const Manifest& manifest,
		const std::vector<SongFile>& songs, const std::string& kind, std::shared_ptr<Progress> progress)
	{
		return std::async(std::launch::async, [path, manifest, songs, kind, progress]() {
			// Whatever this throws would come out of get() on the game's main thread.
			try
			{
				return WriteNow(path, manifest, songs, kind, progress);
			}
			catch (const std::exception& e)
			{
				WriteResult failed;
				failed.error = std::string("Could not write the file: ") + e.what();
				return failed;
			}
		});
	}

	static ReadResult ReadNow(const std::string& path, const std::string& kind,
		const DestinationsFor& destinationsFor, const std::shared_ptr<Progress>& progress)
	{
			ReadResult result;
			mz_zip_archive zip = {};
			if (!mz_zip_reader_init_file(&zip, path.c_str(), 0))
			{
				result.error = "This is not a file the mod can open";
				return result;
			}
			size_t size = 0;
			// The manifest is a few kilobytes: one that claims more is not ours (and is not
			// unpacked into memory to find out).
			{
				const int manifestIndex = mz_zip_reader_locate_file(&zip, kManifestName, nullptr, 0);
				mz_zip_archive_file_stat manifestStat = {};
				if (manifestIndex >= 0 && mz_zip_reader_file_stat(&zip, manifestIndex, &manifestStat) && manifestStat.m_uncomp_size > 4u * 1024 * 1024)
				{
					mz_zip_reader_end(&zip);
					result.error = "This file's manifest is too large to be a " + kind;
					return result;
				}
			}
			void* text = mz_zip_reader_extract_file_to_heap(&zip, kManifestName, &size, 0);
			if (!text)
			{
				mz_zip_reader_end(&zip);
				result.error = "This file has no manifest, so it is not a " + kind;
				return result;
			}
			result.manifest = Parse(std::string(static_cast<const char*>(text), size));
			mz_free(text);
			if (result.manifest.Get("Package", "Kind") != kind)
			{
				mz_zip_reader_end(&zip);
				result.error = "This file is not a " + kind;
				return result;
			}

			const std::map<std::string, std::string> destinations = destinationsFor(result.manifest);
			if (progress)
			{
				long long total = 0;
				for (const auto& entry : destinations)
				{
					const int index = mz_zip_reader_locate_file(&zip, entry.first.c_str(), nullptr, 0);
					mz_zip_archive_file_stat stat = {};
					if (index >= 0 && mz_zip_reader_file_stat(&zip, index, &stat))
						total += static_cast<long long>(stat.m_uncomp_size);
				}
				progress->totalBytes = total;
				progress->totalFiles = static_cast<int>(destinations.size());
			}
			for (const auto& entry : destinations)
			{
				const int index = mz_zip_reader_locate_file(&zip, entry.first.c_str(), nullptr, 0);
				mz_zip_archive_file_stat stat = {};
				if (index < 0 || !mz_zip_reader_file_stat(&zip, index, &stat))
				{
					LOG(1, "[MusicPackage] %s lists %s but does not contain it\n", path.c_str(), entry.first.c_str());
					continue;
				}
				// Nothing a song or a picture could need: 400 MB (a 2-hour lossless file) at most.
				if (stat.m_uncomp_size > 400ull * 1024 * 1024)
				{
					LOG(1, "[MusicPackage] %s: %s is too large, skipped\n", path.c_str(), entry.first.c_str());
					continue;
				}
				const size_t slash = entry.second.find_last_of("\\/");
				if (slash != std::string::npos)
					CreateFolders(entry.second.substr(0, slash));
				const std::string dest = ChooseDestination(entry.second, static_cast<long long>(stat.m_uncomp_size));
				if (progress)
				{
					progress->doneBytes += static_cast<long long>(stat.m_uncomp_size);
					++progress->doneFiles;
				}
				if (FileExistsW(dest) && FileSize(dest) == static_cast<long long>(stat.m_uncomp_size))
				{
					result.extracted[entry.first] = dest; // already there from an earlier import
					continue;
				}
				if (!mz_zip_reader_extract_to_file(&zip, index, dest.c_str(), 0))
				{
					result.error = "Could not extract " + FileNameOf(entry.second) + " (is the disk full?)";
					mz_zip_reader_end(&zip);
					return result;
				}
				result.extracted[entry.first] = dest;
			}
			mz_zip_reader_end(&zip);
			result.ok = true;
			LOG(1, "[MusicPackage] Opened %s \"%s\": %d song(s) extracted\n", kind.c_str(), path.c_str(),
				static_cast<int>(result.extracted.size()));
			return result;
	}

	std::future<ReadResult> ReadAsync(const std::string& path, const std::string& kind,
		DestinationsFor destinationsFor, std::shared_ptr<Progress> progress)
	{
		return std::async(std::launch::async, [path, kind, destinationsFor, progress]() {
			// Whatever this throws would come out of get() on the game's main thread.
			try
			{
				return ReadNow(path, kind, destinationsFor, progress);
			}
			catch (const std::exception& e)
			{
				ReadResult failed;
				failed.error = std::string("Could not open the file: ") + e.what();
				return failed;
			}
		});
	}

	float Progress::Fraction() const
	{
		const long long total = totalBytes.load();
		if (total <= 0)
			return 0.0f;
		const float f = static_cast<float>(static_cast<double>(doneBytes.load()) / static_cast<double>(total));
		return f < 0.0f ? 0.0f : (f > 1.0f ? 1.0f : f);
	}

	std::string FileNameOf(const std::string& path)
	{
		const size_t slash = path.find_last_of("\\/");
		return slash == std::string::npos ? path : path.substr(slash + 1);
	}

	std::string StemOf(const std::string& path)
	{
		const std::string name = FileNameOf(path);
		const size_t dot = name.find_last_of('.');
		return dot == std::string::npos || dot == 0 ? name : name.substr(0, dot);
	}

	std::string SafeFileName(const std::string& name)
	{
		std::string safe = FileNameOf(name);
		for (char& c : safe)
		{
			if (c == '<' || c == '>' || c == ':' || c == '"' || c == '|' || c == '?' || c == '*' ||
				static_cast<unsigned char>(c) < 32)
				c = '_';
		}
		while (!safe.empty() && (safe.back() == '.' || safe.back() == ' '))
			safe.pop_back();
		return safe.empty() ? "song" : safe;
	}

	std::string ArchiveNameFor(int n, const std::string& sourcePath)
	{
		const std::string name = FileNameOf(sourcePath);
		const size_t dot = name.find_last_of('.');
		std::string ext = dot == std::string::npos ? "" : name.substr(dot);
		for (char& c : ext)
		{
			if (static_cast<unsigned char>(c) >= 128 || !(isalnum(static_cast<unsigned char>(c)) || c == '.'))
				c = '_';
		}
		return "songs/" + std::to_string(n) + ext;
	}

	// ---- Progress detail, content identity, inspecting and unpacking (2026-12-18) -----------

	void Progress::SetCurrent(const std::string& name)
	{
		std::lock_guard<std::mutex> g(m_lock);
		m_current = name;
	}

	std::string Progress::Current() const
	{
		std::lock_guard<std::mutex> g(m_lock);
		return m_current;
	}

	namespace
	{
		// SHA-256 fed in pieces (BCrypt, as MusicShare's fingerprints are made).
		struct Sha256Stream
		{
			BCRYPT_ALG_HANDLE alg = nullptr;
			BCRYPT_HASH_HANDLE hash = nullptr;
			bool ok = false;
			Sha256Stream()
			{
				ok = BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 &&
					BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0;
			}
			~Sha256Stream()
			{
				if (hash) BCryptDestroyHash(hash);
				if (alg) BCryptCloseAlgorithmProvider(alg, 0);
			}
			void Add(const void* p, size_t n)
			{
				if (ok && n) ok = BCryptHashData(hash, (PUCHAR)p, (ULONG)n, 0) == 0;
			}
			bool Finish(Print& out)
			{
				unsigned char full[32];
				if (!ok || BCryptFinishHash(hash, full, 32, 0) != 0) return false;
				memcpy(out.data(), full, out.size());
				return true;
			}
		};

		struct HashSink { Sha256Stream* sha; const std::shared_ptr<Progress>* progress; };

		size_t HashWrite(void* opaque, mz_uint64, const void* buf, size_t n)
		{
			HashSink* sink = static_cast<HashSink*>(opaque);
			sink->sha->Add(buf, n);
			if (*sink->progress) (*sink->progress)->doneBytes += static_cast<long long>(n);
			return n;
		}

		// A new file next to `wanted`: itself when free, else "name (2).ext" and so on.
		std::string FreeName(const std::string& wanted)
		{
			const size_t slash = wanted.find_last_of("\\/");
			const std::string dir = slash == std::string::npos ? std::string() : wanted.substr(0, slash + 1);
			const std::string fileName = wanted.substr(dir.size());
			const size_t dot = fileName.find_last_of('.');
			const std::string stem = dot == std::string::npos ? fileName : fileName.substr(0, dot);
			const std::string ext = dot == std::string::npos ? "" : fileName.substr(dot);
			for (int n = 1; n < 1000; ++n)
			{
				const std::string candidate = dir + (n == 1 ? fileName : stem + " (" + std::to_string(n) + ")" + ext);
				const DWORD a = GetFileAttributesW(utf8_to_utf16(candidate).c_str());
				if (a == INVALID_FILE_ATTRIBUTES) return candidate;
			}
			return std::string();
		}
	}

	bool PrintOfFile(const std::string& path, Print& out)
	{
		HANDLE f = CreateFileW(utf8_to_utf16(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
			OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
		if (f == INVALID_HANDLE_VALUE) return false;
		Sha256Stream sha;
		std::vector<char> buf(1 << 20);
		DWORD got = 0;
		bool ok = sha.ok;
		while (ok && ReadFile(f, buf.data(), (DWORD)buf.size(), &got, nullptr) && got > 0)
			sha.Add(buf.data(), got);
		CloseHandle(f);
		return ok && sha.Finish(out);
	}

	InspectResult Inspect(const std::string& path, const std::string& kind,
		const std::function<std::vector<std::string>(const Manifest&)>& printsFor, const std::shared_ptr<Progress>& progress)
	{
		InspectResult result;
		try
		{
			mz_zip_archive zip = {};
			if (!mz_zip_reader_init_file(&zip, path.c_str(), 0))
			{
				result.error = "This is not a file the mod can open";
				return result;
			}
			const int manifestIndex = mz_zip_reader_locate_file(&zip, kManifestName, nullptr, 0);
			mz_zip_archive_file_stat manifestStat = {};
			if (manifestIndex < 0 || !mz_zip_reader_file_stat(&zip, manifestIndex, &manifestStat))
			{
				mz_zip_reader_end(&zip);
				result.error = "This file has no manifest, so it is not a " + kind;
				return result;
			}
			if (manifestStat.m_uncomp_size > 4u * 1024 * 1024)
			{
				mz_zip_reader_end(&zip);
				result.error = "This file's manifest is too large to be a " + kind;
				return result;
			}
			size_t size = 0;
			void* text = mz_zip_reader_extract_to_heap(&zip, manifestIndex, &size, 0);
			if (!text)
			{
				mz_zip_reader_end(&zip);
				result.error = "This file's manifest cannot be read";
				return result;
			}
			result.manifest = Parse(std::string(static_cast<const char*>(text), size));
			mz_free(text);
			if (result.manifest.Get("Package", "Kind") != kind)
			{
				mz_zip_reader_end(&zip);
				result.error = "This file is not a " + kind;
				return result;
			}
			const std::vector<std::string> wanted = printsFor ? printsFor(result.manifest) : std::vector<std::string>();
			long long total = 0;
			for (const std::string& name : wanted)
			{
				const int index = mz_zip_reader_locate_file(&zip, name.c_str(), nullptr, 0);
				mz_zip_archive_file_stat stat = {};
				if (index >= 0 && mz_zip_reader_file_stat(&zip, index, &stat))
				{
					result.entries[name].size = static_cast<long long>(stat.m_uncomp_size);
					total += static_cast<long long>(stat.m_uncomp_size);
				}
			}
			if (progress)
			{
				progress->totalBytes = total;
				progress->totalFiles = static_cast<int>(wanted.size());
			}
			for (const std::string& name : wanted)
			{
				const int index = mz_zip_reader_locate_file(&zip, name.c_str(), nullptr, 0);
				auto it = result.entries.find(name);
				if (progress) progress->SetCurrent(name);
				if (index >= 0 && it != result.entries.end() && it->second.size <= 400ll * 1024 * 1024)
				{
					Sha256Stream sha;
					HashSink sink{ &sha, &progress };
					if (mz_zip_reader_extract_to_callback(&zip, (mz_uint)index, HashWrite, &sink, 0) && sha.Finish(it->second.print))
						it->second.printed = true;
				}
				if (progress) ++progress->doneFiles;
			}
			mz_zip_reader_end(&zip);
			result.ok = true;
		}
		catch (const std::exception& e)
		{
			result.ok = false;
			result.error = std::string("Could not read the file: ") + e.what();
		}
		return result;
	}

	static ExtractResult ExtractNow(const std::string& path, const std::vector<ExtractJob>& jobs, const std::shared_ptr<Progress>& progress)
	{
		ExtractResult result;
		mz_zip_archive zip = {};
		if (!mz_zip_reader_init_file(&zip, path.c_str(), 0))
		{
			result.error = "The file cannot be opened any more (was it moved?)";
			return result;
		}
		result.ok = true;
		if (progress)
		{
			long long total = 0;
			for (const ExtractJob& job : jobs)
			{
				const int index = mz_zip_reader_locate_file(&zip, job.archive.c_str(), nullptr, 0);
				mz_zip_archive_file_stat stat = {};
				if (index >= 0 && mz_zip_reader_file_stat(&zip, index, &stat))
					total += static_cast<long long>(stat.m_uncomp_size);
			}
			progress->totalBytes = total;
			progress->totalFiles = static_cast<int>(jobs.size());
		}
		for (const ExtractJob& job : jobs)
		{
			if (progress) progress->SetCurrent(job.label.empty() ? FileNameOf(job.destination) : job.label);
			const int index = mz_zip_reader_locate_file(&zip, job.archive.c_str(), nullptr, 0);
			mz_zip_archive_file_stat stat = {};
			if (index < 0 || !mz_zip_reader_file_stat(&zip, index, &stat))
				result.failed[job.archive] = "not in the file";
			else if (stat.m_uncomp_size > 400ull * 1024 * 1024)
				result.failed[job.archive] = "too large (over 400 MB)";
			else
			{
				const size_t slash = job.destination.find_last_of("\\/");
				if (slash != std::string::npos)
					CreateFolders(job.destination.substr(0, slash));
				const std::string dest = FreeName(job.destination);
				if (dest.empty())
					result.failed[job.archive] = "no free file name";
				else if (!mz_zip_reader_extract_to_file(&zip, index, dest.c_str(), 0))
				{
					DeleteFileW(utf8_to_utf16(dest).c_str());
					result.failed[job.archive] = std::string("could not unpack it (") + mz_zip_get_error_string(mz_zip_get_last_error(&zip)) + "; is the disk full?)";
				}
				else
					result.extracted[job.archive] = dest;
			}
			if (progress)
			{
				progress->doneBytes += static_cast<long long>(stat.m_uncomp_size);
				++progress->doneFiles;
			}
		}
		mz_zip_reader_end(&zip);
		LOG(1, "[MusicPackage] Unpacked %d of %d file(s) from \"%s\"\n", (int)result.extracted.size(), (int)jobs.size(), path.c_str());
		return result;
	}

	std::future<ExtractResult> ExtractAsync(const std::string& path, const std::vector<ExtractJob>& jobs, std::shared_ptr<Progress> progress)
	{
		return std::async(std::launch::async, [path, jobs, progress]() {
			try
			{
				return ExtractNow(path, jobs, progress);
			}
			catch (const std::exception& e)
			{
				ExtractResult failed;
				failed.error = std::string("Could not unpack the file: ") + e.what();
				return failed;
			}
		});
	}
}
