#pragma once
#include <array>
#include <atomic>
#include <functional>
#include <mutex>
#include <memory>
#include <future>
#include <map>
#include <string>
#include <vector>

// The self-contained files the music features share with other people: a music
// replacement pack (*.bbcfim-music) and a Jukebox playlist (*.bbcfim-playlist).
//
// Both are ordinary zip archives: a "manifest.ini" saying what goes where, and the songs
// themselves under "songs/". Songs are stored, not compressed - they are already
// compressed audio, and deflating them again costs time for nothing. Archive names are
// plain ASCII ("songs/3.mp3"); a song's real file name, which can be anything, travels in
// the manifest instead, so no zip tool ever has to agree with us about Unicode names.
//
// Writing and extracting run on a worker thread: a pack of thirty songs is a few hundred
// megabytes, and the game must not freeze while it is copied.
namespace MusicPackage
{
	extern const char* const kReplacementExtension;   // "bbcfim-music"
	extern const char* const kPlaylistExtension;      // "bbcfim-playlist"

	// A manifest is a list of [Section] key=value lines, in order.
	struct Manifest
	{
		// section -> its key/value pairs, in the order written
		std::map<std::string, std::vector<std::pair<std::string, std::string>>> sections;

		void Add(const std::string& section, const std::string& key, const std::string& value);
		const std::vector<std::pair<std::string, std::string>>& Section(const std::string& name) const;
		// The value of a key, or `fallback` when the section or key is absent.
		std::string Get(const std::string& section, const std::string& key, const std::string& fallback = "") const;
	};

	// How far a background write or read has got, for a progress bar. Filled by the worker,
	// read by the UI; totals are 0 until the worker has worked them out.
	struct Progress
	{
		std::atomic<long long> doneBytes{ 0 };
		std::atomic<long long> totalBytes{ 0 };
		std::atomic<int> doneFiles{ 0 };
		std::atomic<int> totalFiles{ 0 };
		float Fraction() const;   // 0..1 by bytes
		// The file being worked on now (its name as the user knows it), for a progress line.
		void SetCurrent(const std::string& name);
		std::string Current() const;
	private:
		mutable std::mutex m_lock;
		std::string m_current;
	};

	// ---- Content identity --------------------------------------------------------------------
	// Two songs are the same song when their files hold the same bytes: the first 16 bytes of the
	// SHA-256 of the file, the same fingerprint music sharing uses to find a song a listener has
	// already (MusicShare's own copies, SharedMusic/prints.txt). Read in pieces (no whole-file copy).
	using Print = std::array<unsigned char, 16>;
	bool PrintOfFile(const std::string& path, Print& out);

	// What a file holds, read without unpacking it: its manifest, and for the entries `printsFor`
	// names, their unpacked size and fingerprint (each entry is streamed through the hash).
	struct EntryInfo { long long size = -1; bool printed = false; Print print{}; };
	struct InspectResult
	{
		bool ok = false;
		std::string error;
		Manifest manifest;
		std::map<std::string, EntryInfo> entries;   // archive name -> size / fingerprint
	};
	InspectResult Inspect(const std::string& path, const std::string& kind,
		const std::function<std::vector<std::string>(const Manifest&)>& printsFor,
		const std::shared_ptr<Progress>& progress = nullptr);

	// Unpacks the entries given (archive name, where it should go, the name shown while it is
	// unpacked) into new files: never over an existing file, "name (2).ext" when the name is
	// taken. Each entry that fails is listed with why; the others still come.
	struct ExtractJob { std::string archive, destination, label; };
	struct ExtractResult
	{
		bool ok = false;                                 // the file could be opened at all
		std::string error;
		std::map<std::string, std::string> extracted;    // archive name -> the file it became
		std::map<std::string, std::string> failed;       // archive name -> why
	};
	std::future<ExtractResult> ExtractAsync(const std::string& path, const std::vector<ExtractJob>& jobs,
		std::shared_ptr<Progress> progress = nullptr);

	struct SongFile
	{
		std::string sourcePath;    // where the song is on disk now
		std::string archiveName;   // "songs/3.mp3"
	};

	struct WriteResult
	{
		bool ok = false;
		std::string error;
		int songsWritten = 0;
		std::vector<std::string> missingSongs;   // songs that were not on disk any more
	};

	// Writes the archive. A song whose file is gone is left out and listed in the result,
	// so one deleted download does not cost the whole export.
	std::future<WriteResult> WriteAsync(const std::string& path, const Manifest& manifest,
		const std::vector<SongFile>& songs, const std::string& kind,
		std::shared_ptr<Progress> progress = nullptr);

	struct ReadResult
	{
		bool ok = false;
		std::string error;
		Manifest manifest;
		// archive name -> where it was extracted to
		std::map<std::string, std::string> extracted;
	};

	// archive name -> the full path to extract it to, worked out from the parsed manifest
	using DestinationsFor = std::function<std::map<std::string, std::string>(const Manifest&)>;

	// Reads the manifest and extracts every song to the path `destinationsFor` gives it
	// (folders are created as needed). A path already taken by a different file gets a
	// " (2)" style suffix; a file already there byte-for-byte the same size is reused
	// rather than copied again. One file can send songs to different folders - a playlist
	// puts its Jukebox songs in the custom folder and its replacement songs elsewhere.
	std::future<ReadResult> ReadAsync(const std::string& path, const std::string& kind,
		DestinationsFor destinationsFor, std::shared_ptr<Progress> progress = nullptr);

	// "My pack.bbcfim-music" -> "My pack"
	std::string StemOf(const std::string& path);
	std::string FileNameOf(const std::string& path);
	// A file name with anything Windows refuses in a file name replaced.
	std::string SafeFileName(const std::string& name);
	// "songs/<n><ext of sourcePath>"
	std::string ArchiveNameFor(int n, const std::string& sourcePath);
}
