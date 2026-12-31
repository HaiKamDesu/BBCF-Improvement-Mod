#pragma once

#include "Audio/CdArt.h"

#include <set>
#include <string>
#include <vector>

// The Jukebox's CDs, replacements and playlists (2026-12-14, docs/JukeboxRedesign.md).
//
// A CD is a song by key:
//   "ost:<file stem>"   one of the game's songs ("ost:000_btl_rg"); Rebellion III is
//                       "ost:RebellionIII".
//   "song:<file name>"  one of the user's songs in data/Sound/BGM/custom (where "Add songs"
//                       copies new ones, so a song never disappears with its original).
//   "file:<full path>"  one of the user's songs kept where it is (the music packs, the old
//                       replacement songs); never moved, copied or deleted by the mod.
// A replacement puts a CD in place of one game song. A playlist is CDs in order (the same CD
// may appear more than once) that can also play in place of game songs. Any one playlist can
// be the "every match" one, the rotation (2026-12-18: until then playlist 0 was a fixed "Every
// match" playlist; an old file's becomes an ordinary playlist marked as it, or goes when it was
// empty). When a song has both a replacement and a playlist, the playlist wins (the window says so).
//
// The library sits on top of the two engines that play music:
//   - BgmReplacementManager: each replaced song, and the first CD of each playlist that plays
//     for a song, is put in that song's place in the game's file table;
//   - MusicManager: plays playlists' following CDs and the rotation, and converts the
//     user's songs (the custom folder's, and the ones kept elsewhere).
// Saved in BBCF_IM\jukebox.ini (version 2); made from the old Jukebox and Music Replacement
// settings on the first run.
namespace JukeboxLibrary
{
	enum class Order { InOrder, Shuffle };
	enum class AtEnd { Loop, Stop };

	struct Playlist
	{
		std::string name;
		std::vector<std::string> items;      // CD keys, in order
		std::vector<std::string> playsFor;   // "ost:" keys of the game songs it stands in for
		Order order = Order::InOrder;
		AtEnd atEnd = AtEnd::Loop;
		int autoKind = 0;                    // ready-made, its CDs follow the shelf: 1 all, 2 the game's, 3 the user's
	};

	struct Replacement
	{
		std::string target;   // "ost:" key of the game song
		std::string cd;       // the CD that plays in its place
	};

	struct Folder
	{
		std::string name;
		std::vector<std::string> cds;   // the user's songs in it, in order
	};

	// What the shelf shows for one CD.
	struct Cd
	{
		std::string key;
		std::string title;
		std::string category;      // the game's: "Battle", "Versus", "Boss", "Astral", "Menus", "Story", "Other"
		bool mine = false;         // the user's song (vs the game's)
		bool shared = false;       // a song another player shared (MusicShare), key "shared:<hash>"
		bool exists = true;        // the file is on disk / the game's file is installed
		int tableIndex = -1;       // the game's: its entry in the file table
		int catalogIndex = -1;     // its panel in MusicCatalog, -1 = the Auto panel
		std::string path;          // the user's file, or the shipped .pac
	};

	// What the window remembers between sessions.
	struct UiState
	{
		int shelf = 0;             // 0 All, 1 Vanilla OST, 2 Custom OST, 3 Shared with you
		int rightTab = 0;          // 0 Playlists, 1 Replacements
		int selectedPlaylist = 0;
		float split = 0.58f;       // the shelf's share of the width
		float listWidth = 160.0f;  // the playlist names column, in pixels at 1x
		std::set<std::string> collapsed;   // shelf sections closed
		bool pinned = false;       // Now playing shown at the bottom of the F1 menu, every page
	};

	// Loads jukebox.ini (or makes it from the old settings). Safe to call repeatedly.
	void Initialize();
	bool IsInitialized();

	// ---- CDs -----------------------------------------------------------------------------
	// The soundtrack in the game's order (each song's versions together), then the user's songs.
	const std::vector<Cd>& Cds();
	// Goes up each time the list is rebuilt (songs added, removed, renamed...).
	int CdsRevision();
	const Cd* FindCd(const std::string& key);
	// The Jukebox track id that plays this CD, -1 when it cannot be played yet (a song still
	// converting, or a file that is gone).
	int TrackIdOf(const std::string& cdKey);
	// The CD a Jukebox track id is, "" when it is none of them.
	std::string CdOfTrackId(int trackId);
	// Copies the user's files into the custom songs folder and adds them; returns how many.
	int AddSongs(const std::vector<std::string>& paths);
	// Removes one of the user's songs from everything; a "song:" file is deleted too, a "file:"
	// one is only forgotten (it is the user's own, where they keep it).
	void DeleteSong(const std::string& cdKey);

	// The name a CD shows (any CD); "" puts the file's / the game's name back.
	void RenameCd(const std::string& cdKey, const std::string& name);
	bool HasCustomTitle(const std::string& cdKey);
	// Copies one of the user's songs into the songs folder as a new CD ("<name> (copy)") with
	// the same volume, picture and folder; returns its key ("" on failure). For trying two
	// volumes side by side and keeping one.
	std::string DuplicateSong(const std::string& cdKey);

	// A CD's volume, in dB: one number for the CD wherever it plays (as itself in menus and
	// matches, in place of another song, in playlists, in the Jukebox's player, in a listening
	// party on this side). Every playable CD has one (HasVolume): the user's songs (an offset on
	// the file's own ReplayGain, baked into its converted copy) and, since 2026-12-18, the game's
	// own songs and Rebellion III (baked into a copy of the game's file, BgmReplacementManager::
	// SetTrackVolume). Setting it makes those files again in the background; a CD playing then
	// keeps sounding at the new volume meanwhile and is started again from the new file where
	// it was. Only this side hears it: nothing about it is sent to anyone.
	bool HasVolume(const std::string& cdKey);
	float SongVolumeDb(const std::string& cdKey);
	float CdVolumeDb(const Cd& cd);   // the same, cheap enough for every tile every frame
	void SetSongVolumeDb(const std::string& cdKey, float db);
	// Why a game song could not be made at its volume ("" when it could, or is being made).
	std::string VolumeError(const std::string& cdKey);
	// While a CD's volume is being chosen (call every frame the slider shows): when that CD is
	// the one playing, what is heard follows `draftDb` at once (the music turned by the
	// difference), before anything is made again. Stops by itself when no longer called.
	void PreviewVolume(const std::string& cdKey, float draftDb);
	// The part of a volume that goes into the CD's file: a boost only as far as the song's peaks
	// allow untouched (BakeRoomDb). The rest is played: while the CD plays, the game's music is
	// turned up by it (2026-12-20), so what is heard is the whole volume, as the preview was.
	float BakedVolumeDb(const std::string& cdKey, float db);
	// The volume in the file this side shares of one of its songs (MusicShare); the rest of its
	// volume is told to listeners to play (Msg_Loudness).
	float SharedFileVolumeDb(const std::string& cdKey);
	// The same without waiting on the table of measured files (for a scan on the game thread):
	// false when its answer is not at hand yet (see FindBakeRoomNoWait).
	bool SharedFileVolumeDbNoWait(const std::string& cdKey, float& db);
	// The loudest volume a CD can be given that is heard in full (its room plus how far the
	// game's music can be turned up from the player's setting), at most `limit`.
	float MaxHeardVolumeDb(const std::string& cdKey, float limit);
	// The CD is playing right now (the Jukebox's player, the match's song, the screen's song,
	// or in place of the game song playing).
	bool CdPlayingNow(const std::string& cdKey);
	// The song is being converted right now (for any engine).
	bool IsConverting(const std::string& cdKey);

	// ---- Replacements --------------------------------------------------------------------
	const std::vector<Replacement>& Replacements();
	// Puts `cd` in place of the game song `target` (replacing any CD already there), or "" to
	// take the replacement away.
	void SetReplacement(const std::string& target, const std::string& cd);
	// The CD that plays in place of this game song ("" = none), by replacement or by the first
	// CD of a playlist that plays for it. `viaPlaylist` says which (-1 = a replacement).
	std::string PlaysInsteadOf(const std::string& target, int* viaPlaylist = nullptr);
	// The song has both a replacement and a playlist (the playlist wins).
	bool HasConflict(const std::string& target);
	// The two music-menu choices that are not songs (category "System"). Random plays one of
	// the music menu's songs, and as a replacement a new one each time the game plays the song
	// it replaces; Auto is only character select's ("the stage's song").
	extern const char* const kRandomKey;   // "sys:random"
	extern const char* const kAutoKey;     // "sys:auto"
	// The CD that was in `target`'s place when the game last loaded it ("" = its own song):
	// what plays, as opposed to what is asked for now (a change waits for the next load, or
	// for the screen to take it, and a Random or shuffled pick changes after every use).
	std::string LoadedInsteadOf(const std::string& target);
	// The CD the game will get in `target`'s place the next time it loads it ("" = its own
	// song): what the table entry holds now (a Random or shuffled pick already drawn).
	std::string NextLoadInsteadOf(const std::string& target);
	// Every game song this side has something else in place of right now, with what the game
	// would load for it (a roll's current pick): what the listening party's owner sends, so a
	// listener's game plays the same scene songs (MusicShare's scene table).
	struct InPlace { std::string target, cd, file; };   // file: the game song's file name ("204_mainmenu.pac")
	std::vector<InPlace> CurrentReplacements();
	// Whether a game song plays on its own (a screen's, a jingle, an astral, Bang's theme) rather
	// than being picked for a match (those follow the decider's match song and rotation).
	bool IsSceneSong(const std::string& ostKey);

	// ---- Playlists -----------------------------------------------------------------------
	const std::vector<Playlist>& Playlists();
	int AddPlaylist(const std::string& name);   // returns its index
	void RemovePlaylist(int index);
	void RenamePlaylist(int index, const std::string& name);
	// A copy after it ("<name> (copy)"; a ready-made one's copy is an ordinary playlist); its index.
	int DuplicatePlaylist(int index);
	// The playlist that plays every match (the rotation), -1 none; setting one takes it from any
	// other (-1: none plays every match, the game picks).
	int EveryMatchPlaylist();
	void SetEveryMatchPlaylist(int index);
	void InsertItem(int playlist, int position, const std::string& cdKey);   // position -1 = end
	void MoveItem(int playlist, int from, int to);
	// Several at once, kept in their order, landing before position `to` (positions as they are now).
	void MoveItems(int playlist, const std::vector<int>& positions, int to);
	void RemoveItem(int playlist, int position);
	void RemoveItems(int playlist, const std::vector<int>& positions);
	void SetOrder(int playlist, Order order);
	void SetAtEnd(int playlist, AtEnd atEnd);
	void SetPlaysFor(int playlist, const std::string& ostKey, bool on);
	int PlaylistFor(const std::string& ostKey);   // -1 = none
	// Plays a playlist now: in a match through the game's music, anywhere else through the
	// Jukebox's own player (JukeboxPlayer), with the game's music silenced meanwhile.
	bool PlayPlaylist(int index);

	// ---- Playing -------------------------------------------------------------------------
	// Plays one CD now, the same two ways. Out of a match the CD itself plays (a game song
	// you double-click is that song, not what replaces it).
	bool PlayCd(const std::string& cdKey);
	// The same, never waiting for listeners to start together (music sharing's own plays).
	bool PlayCdNow(const std::string& cdKey);
	bool CanPlay(const std::string& cdKey);
	// The .pac the game's player plays for a CD (the converted copy of the user's songs), "" none.
	// `checkFile` false: a user's song's converted copy is not looked for on disk (the caller does).
	std::string PacPathOf(const std::string& cdKey, bool checkFile = true);
	// The Jukebox is playing a CD outside a match (through the game's player).
	bool PlayerActive();
	void PlayerNext();
	// The next song, as the Next hotkey and the Now playing button do it, once it is settled this
	// side may change the song (PartyLeavePrompt asks first inside someone's listening party). In
	// a match the rotation's next; out of one the player's queue. After leaving someone's party
	// (menus): this side's own music (its playlist, else its "Every match" playlist, else the
	// screen's own song), never the owner's upcoming songs.
	void Next();
	// The playlist playing now (several CDs), -1 for one CD or nothing: decides whether "next"
	// and "shuffle" mean anything.
	int PlayingPlaylist();
	void PlayerStop();

	// ---- Folders of the user's songs -----------------------------------------------------
	const std::vector<Folder>& Folders();
	int AddFolder(const std::string& name);
	void RenameFolder(int index, const std::string& name);
	void RemoveFolder(int index);                 // its songs go back to no folder
	void MoveToFolder(const std::string& cdKey, int folder);   // -1 = no folder
	int FolderOf(const std::string& cdKey);       // -1 = none
	// A CD another player shared that sits in "Shared with you" (in no folder of the user's
	// and not moved out of it): that section exists only while it holds something.
	bool InSharedWithYou(const std::string& cdKey);

	// ---- Pictures ------------------------------------------------------------------------
	// A CD's own picture (Audio/CdArt: layers over the game's CD parts); without one a CD shows
	// its music-menu panel.
	bool HasArt(const std::string& cdKey);
	// Its design with full paths; false when it has none.
	bool ArtOf(const std::string& cdKey, CdArt::Design& out);
	// Keeps the design; its images (any paths) are copied into BBCF_IM\JukeboxArt first. False
	// when an image could not be copied (nothing changes then).
	bool SetArt(const std::string& cdKey, const CdArt::Design& design);
	void ClearPicture(const std::string& cdKey);
	// Draws the CD's own picture into min..max; false when it has none or it is not composed yet.
	bool DrawArt(ImDrawList* draw, const std::string& cdKey, const ImVec2& min, const ImVec2& max);

	// ---- The window's state --------------------------------------------------------------
	UiState& Ui();
	void SaveSoon();   // something in Ui() changed

	// Brings the engines in line (replacements, rotation lists, songs to convert). Cheap when
	// nothing changed; call every frame on the main thread.
	void Update();
	// Every song back to the game's own: replacements and playlists emptied (not the songs).
	void ResetAll();
	// Makes everything again from what the engines hold now (after importing an old-format file).
	void RebuildFromEngines();
	// After an old-format file was opened (a music replacement file, or `playlistFile`: an old
	// playlist): what it brought is added to the Jukebox; nothing of the user's is removed.
	void AddFromOldFile(bool playlistFile);
	// Songs converting right now, for a progress line.
	bool Busy(std::string* status, float* fraction = nullptr);

	// ---- Files: one playlist, the replacements, or the whole Jukebox ---------------------
	// A zip (MusicPackage) with a manifest, every song of the user's it uses and every picture.
	// Importing only ever writes songs (audio extensions only) into the custom songs folder and
	// pictures (png/jpg/bmp only) into BBCF_IM\JukeboxArt, under names the mod chooses; nothing
	// in a file is run or opened by another program. What it holds is added to what you have
	// (a file's replacements take over the songs they name; its playlists are added).
	extern const char* const kFileExtension;   // "bbcfim-jukebox"
	enum class FileScope { Playlist, Replacements, Jukebox, Cd, Folder };
	// `index`: the playlist or folder; `cd`: the CD (a song of the user's, or a game song: then
	// what replaces it). Songs the file holds twice (the same file under two names) go in once.
	bool Export(const std::string& path, FileScope scope, int index = -1, const std::string& cd = std::string());
	// Any music file by its extension: a Jukebox file, an old (8.x) playlist file or an old music
	// replacement file all start an import (below: read, choose, apply). An old file is read into
	// the same plan a Jukebox file makes (its songs, its playlist, its replacements, volumes), so
	// it gets the same preview, choices, backup and progress. Finished from Update.
	bool ImportAnyFile(const std::string& path);
	bool FileBusy(float* fraction = nullptr);
	bool ConsumeFileMessage(std::string& message, bool& ok);

	// ---- Importing a Jukebox file (2026-12-18) --------------------------------------------
	// 1. Reading: the file's manifest, and a fingerprint of each song in it (MusicPackage::Print,
	//    the identity music sharing uses), compared with the user's songs of the same size.
	// 2. Choosing: what is in it, what the user has already, what meets something of theirs, and
	//    a choice per item (or for all of them); "add to mine" or "replace mine"; a preview of
	//    the Jukebox after it.
	// 3. Applying: a backup of jukebox.ini first, then new songs and pictures unpacked (songs the
	//    user has are reused, never copied again), then the choices made.
	// 4. Done: what happened, item by item. Importing the same file again changes nothing.
	enum class ImportStage { None, Reading, Choosing, Applying, Done };
	enum class ImportChoice { Add, Skip, Replace, KeepBoth, Merge };
	struct ImportSong
	{
		std::string ref;          // "pkg:<n>" in the file
		std::string name;         // its file name
		std::string archive;      // where it is in the file
		long long size = -1;
		std::string have;         // the user's CD with the same content ("" none): reused
		bool take = true;         // a new song: brought in (false: left out, and out of what uses it)
		bool bad = false;         // cannot be brought in (not an audio file, missing, too large)
		std::string why;
		bool always = false;      // brought in even when nothing uses it (an old playlist's songs: they were all added)
		// A new song whose file name the user has already, for a different song (2026-12-20):
		// KeepBoth (it comes in as "name (2)"), Replace (it takes the place of the user's file,
		// which is kept aside in the backups folder) or Skip (the user's is used in its place).
		bool sameName = false;
		std::string own;          // the user's CD with that name
		ImportChoice choice = ImportChoice::KeepBoth;
	};
	struct ImportItem             // a playlist, a replacement or a folder in the file
	{
		std::string name;         // playlist / folder name; a replacement: the game song's key
		std::string cd;           // a replacement: the CD's reference in the file
		std::vector<std::string> items;      // playlist / folder: references in the file
		std::vector<std::string> playsFor;
		Order order = Order::InOrder;
		AtEnd atEnd = AtEnd::Loop;
		int autoKind = 0;
		bool everyMatch = false;  // the file's every-match playlist
		int own = -1;             // the user's playlist / folder it meets (-1 none); a replacement: 1 when the user has one for that song
		bool same = false;        // the same as the user's (nothing would change)
		bool sameName = false;
		ImportChoice choice = ImportChoice::Add;
	};
	struct ImportPlan
	{
		std::string path, name, scope;     // scope: "playlist", "replacements", "jukebox", "folder", "cd"
		std::vector<ImportSong> songs;
		std::vector<ImportItem> playlists, replacements, folders;
		int pictures = 0, titles = 0, volumes = 0;
		bool replaceMine = false;   // the user's playlists, replacements and folders cleared first
		bool everyMatch = false;    // the file's every-match playlist plays every match here
		bool theirLooks = false;    // their names, pictures and volumes for CDs the user has
		int oldFormat = 0;          // 0 a Jukebox file, 1 an old (8.x) replacement file, 2 an old playlist file
	};
	// One line of the preview or of the report. `tag` (English, the window translates it):
	// "new", "replaced", "merged", "kept both", "skipped", "unchanged", "cleared", "failed",
	// "" (yours, as it is).
	struct ImportPreviewRow
	{
		int kind = 0;             // 0 playlist, 1 replacement, 2 folder, 3 song
		std::string text, sub, tag;
		std::string cd;           // a replacement: the CD that plays (for its picture), "" new song
		std::string target;       // a replacement: the game song
		int count = 0;            // playlist / folder: its CDs
		int autoKind = 0;
		bool everyMatch = false;
	};
	struct ImportPreview
	{
		std::vector<ImportPreviewRow> playlists, replacements, folders, newSongs;
		int songsBefore = 0, songsAfter = 0, reused = 0, changes = 0, cleared = 0;
	};
	struct ImportReport
	{
		std::string name;
		bool replaceMine = false;
		int songsAdded = 0, songsReused = 0, songsSkipped = 0, pictures = 0, looks = 0;
		int added = 0, replaced = 0, merged = 0, keptBoth = 0, skipped = 0, unchanged = 0;
		std::vector<ImportPreviewRow> lines;  // item by item
		std::vector<std::string> failures;    // "<name>: <why>"
		std::string backup;                   // the backup made first ("" none)
	};
	struct ImportStatus
	{
		ImportStage stage = ImportStage::None;
		std::string current;                 // the file being read / unpacked now
		int done = 0, total = 0;
		long long doneBytes = 0, totalBytes = 0;
		std::string error;                   // reading failed
	};
	bool BeginImport(const std::string& path);
	ImportStatus GetImportStatus();
	// The plan while choosing (nullptr otherwise); after changing it, ImportChanged().
	ImportPlan* CurrentImport();
	void ImportChanged();
	int ImportRevision();
	// Add to mine / replace mine: the choices go back to their defaults for that mode.
	void SetImportMode(bool replaceMine);
	// One choice for every item that meets something of the user's (where it is allowed).
	void SetAllConflicts(ImportChoice choice);
	// The choices an item can take, in the order the window offers them.
	std::vector<ImportChoice> ChoicesFor(int kind, const ImportItem& item);   // kind 0 playlist, 1 replacement, 2 folder
	// A song with the name of one of the user's: keep both, replace mine, skip (use mine).
	std::vector<ImportChoice> SongChoices();
	ImportPreview PreviewImport();
	bool ApplyImport();
	const ImportReport& LastImportReport();
	void CloseImport();

	// After "Import": the songs copied out of the file, then converted for the game (the
	// Jukebox's own conversion, MusicManager's scan, measured as it goes). Times in seconds.
	struct ImportProgress
	{
		bool active = false;       // still copying or converting
		bool converting = false;   // past copying: the conversion
		int done = 0, total = 0;   // copying: files; converting: this import's new songs
		std::string current;       // the song being copied / converted now
		float fraction = 0.0f;
		double elapsed = 0.0;      // since "Import"
		double left = -1.0;        // -1: not known yet (no song timed so far)
		int otherDone = 0, otherTotal = 0;   // game songs' replacements converting too
		std::vector<std::string> failures;   // "<name>: <why>", as they are known
	};
	ImportProgress GetImportProgress();

	// Backups of jukebox.ini, made before each import (BBCF_IM\JukeboxBackups, the newest 10) and
	// by hand (kept until deleted: the automatic ones never push them out).
	struct Backup { std::string file, when, reason; int addedSongs = 0; bool manual = false; };
	// A backup made by hand (Import > Make a backup now); the file's name, "" when it failed.
	std::string MakeBackupNow();
	bool DeleteBackup(const std::string& file);
	std::vector<Backup> Backups();
	// Puts the Jukebox back as it was; `deleteAdded`: the songs that import brought in go too.
	bool RestoreBackup(const std::string& file, bool deleteAdded, std::string* message = nullptr);
}
