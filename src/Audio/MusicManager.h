#pragma once
#include <string>
#include <vector>
#include <map>
#include <chrono>
#include <utility>
#include <future>
#include <atomic>
#include <mutex>
#include "CustomMusicConverter.h"
#include "MusicPackage.h"

struct MusicTrack {
    int id;
    std::string name;
    std::string category;
};

enum class MusicRotationMode {
    Random,       // legacy (removed from the UI; folded into Shuffle) — kept so old
                  // RotationMode=0 config values map cleanly
    Sequential,
    Shuffle
};

// What the Jukebox does about the song a match opens on. The same three answers are
// offered for the first match of a set and for a rematch, because they are the same
// question asked at two different moments, and people want different answers to each
// (open every set on the game's pick, then rotate from the playlist on rematches - or
// never hear the game's pick at all).
//
// The order is the order the dropdowns show. It is NOT the order of the old
// RematchTrackMode config value, which had ResumeLast at 1; LoadPreferences migrates it.
enum class MatchTrackChoice {
    CharacterSelectTrack,   // leave the song the game loaded alone
    NextPlaylistTrack,      // advance through the enabled tracks, per the rotation mode
    LastPlayedTrack         // whatever the Jukebox played last
};

class MusicManager {
public:
    static MusicManager& GetInstance();

    void Initialize();
    void Update();

    void SetEnabled(bool enabled) { m_enabled = enabled; }
    bool IsEnabled() const { return m_enabled; }

    const MusicTrack* GetCurrentTrack() const { return m_currentTrack; }
    int GetCurrentTrackId() const { return m_currentTrackId; }
    bool IsModControllingBgm() const { return m_modControllingBgm; }   // false: the game's own song plays
    bool MatchStarted() const { return m_matchInitSeen; }   // OnMatchInit ran for this match (its load is done)
    // Every rendered frame, any screen: Update runs on the game-frame hook, which stands still
    // in menus and on the versus screen, so "started" is cleared here once the match is left
    // (else the next match's load reads as started: listeners followed songs into it).
    void NoteScene() { if (m_matchInitSeen && !IsInMatch()) m_matchInitSeen = false; }
    // How long this match has run (ms, JukeboxPlayer::NowClockMs time, from OnMatchInit); -1 when
    // no match has started. The same moment of the match on two PCs is the same value: a
    // spectator compares it with the decider's to know how far behind its screen runs.
    double MatchElapsedMs() const;
    int GetGameMusicId() const { return m_gameMusicId; }

    const std::vector<MusicTrack>& GetAllTracks() const { return m_tracks; }
    std::vector<MusicTrack> GetEnabledTracks() const;

    void ToggleTrackEnabled(int trackId);
    bool IsTrackEnabled(int trackId) const;

    // Enable/disable every track in a category (e.g. "btl", "vs", "old") at once.
    void SetCategoryEnabled(const std::string& category, bool enabled);
    // 1 = all enabled, 0 = all disabled, -1 = mixed (or empty category).
    int GetCategoryEnabledState(const std::string& category) const;

    // `force` reloads a track that is already playing. Normally that is skipped, but
    // after the file has been rewritten - a volume change reconverts it - the game is
    // still holding the old one and has to be made to read it again.
    // Returns false when the track could not be started at all (no such filename, or the
    // .pac behind it is missing/unreadable). Rotation uses that to move past a track it
    // cannot play instead of asking for it again forever.
    // `reason` names the caller in DEBUG.txt (user pick, rotation, queued match track...),
    // so a report can tell what changed the music and why without asking.
    bool PlayTrack(int trackId, bool force = false, const char* reason = "other");

    // One line of Jukebox state for DEBUG.txt: on/off, rotation, match-start choices, the
    // track playing and what kind it is, and how many replacements are active.
    std::string DescribeForDiagnostics() const;

    // Play an arbitrary .pac for auditioning, given a path relative to data/Sound/BGM/
    // (without the .pac extension) and the cue name inside it. Used by the replacement
    // browser to let you hear a track before and after swapping it. Only works inside a
    // match, where the audio engine is live; returns false otherwise.
    bool PreviewPac(const std::string& relPathNoExt, const std::string& cueName);
    void PlayNextTrack();
    void StartCustomMusicDiscovery();
    // Runs discovery again after a file has been added to the custom folder. Discovery is
    // otherwise once per session, so without this an imported track only appears after a
    // restart. Ignored while a scan is already running.
    void RescanCustomMusic();

    // Per-song volume for custom Jukebox tracks, in dB. Keyed by the source file name
    // rather than the track id, because ids are derived from a hash and would move if the
    // naming ever changed, while the file name is what the user actually recognises.
    //
    // The volume is baked into the converted .pac, so setting it queues a reconversion.
    float GetCustomTrackVolumeDb(int trackId) const;
    // The same by source name (the custom folder's file name, or a kept song's full path),
    // for a song not converted yet: it is converted at this volume when it is.
    float GetCustomVolumeBySource(const std::string& source) const;
    void SetCustomVolumeBySource(const std::string& source, float volumeDb);
    void SetCustomTrackVolumeDb(int trackId, float volumeDb);
    // Builds before 9.0 kept a replacement's volume per replaced track (bgm_replacements.ini
    // [Gain]), not on the song. Taken onto the songs once, for any song with no volume of its own
    // (`gains`: source name -> dB); false when that was done already. The mark lives in this
    // file, so an older build rewriting it (a downgrade) makes its gains be taken in again.
    bool AdoptOldReplacementGains(const std::vector<std::pair<std::string, float>>& gains);
    bool OldReplacementGainsAdopted() const { return m_oldGainsAdopted; }
    // A game song's own volume (a Jukebox CD "ost:<name>", 2026-12-18), kept in the same
    // section as the user's songs under that key; BgmReplacementManager makes the copy that
    // plays it. Saved at once; nothing is converted here.
    float GetGameSongVolumeDb(const std::string& cdKey) const { return GetCustomVolumeBySource(cdKey); }
    void SetGameSongVolumeDb(const std::string& cdKey, float volumeDb);
    // Game songs standing in for others could carry a volume of their own on that entry (an
    // older build's [Gain]); taken onto the game song once, like AdoptOldReplacementGains
    // (the mark, GameGainsAdopted, is in this file for the same reason).
    bool GameReplacementGainsAdopted() const { return m_gameGainsAdopted; }
    void MarkGameReplacementGainsAdopted();
    // Source file for a custom track id, or empty for a native one.
    std::string GetCustomTrackSourceName(int trackId) const;
    // The song's own ReplayGain, already applied on top of the user's offset. `found`
    // is false when the file carried no tag.
    bool GetCustomTrackTagGainDb(int trackId, float& outGainDb) const;
    // Publish completed async conversions to the live track list. Called from
    // both the game tick and Jukebox draw path so the custom category appears
    // immediately even when game logic is not advancing.
    void PollCustomMusicDiscovery();
    bool IsCustomMusicLoading() const { return m_customMusicLoading.load(); }
    bool HasStartedCustomMusicDiscovery() const { return m_customMusicStarted.load(); }
    float GetCustomMusicProgress() const;
    std::string GetCustomMusicStatus() const;
    // The scan's place: the file it is on (of all the custom songs, cached ones included).
    void GetCustomMusicCounts(int& done, int& total) const { done = m_customMusicCurrent.load(); total = m_customMusicTotal.load(); }
    // A song's volume before it is first converted (an import's new songs): no rescan of its own.
    void PresetCustomVolumeBySource(const std::string& source, float volumeDb);
    int GetCustomTrackCount() const { return m_customTrackCount.load(); }

    // True when actually in a match (Training / Challenge / local VS / online),
    // i.e. MatchState_Fight — the only time the jukebox drives music.
    bool IsInMatch() const;

    // True when the Jukebox should show playback info (current track / timer):
    // in the match scene and NOT in the middle of leaving it via the confirm
    // dialog. False at Character Select / menus and during the exit transition,
    // so the UI shows "None" / 00:00 instead of a track that stopped playing.
    bool ShouldShowPlayback() const;

    // True when the mod has taken over BGM (played a custom track via XACT) and
    // thus left non-native state in Bank[13] that scene transitions must clean up.
    bool IsControllingBgm() const { return m_modControllingBgm || m_customBgmLoaded || (m_openerLoaded && IsInMatch()); }

    void SetRotationMode(MusicRotationMode mode) { m_rotationMode = mode; }
    MusicRotationMode GetRotationMode() const { return m_rotationMode; }

    void SetRepeatSingle(bool val) { m_repeatSingle = val; }
    bool IsRepeatSingle() const { return m_repeatSingle; }

    // The song a match opens on, asked separately for the first match of a set and for a
    // rematch. Both default to the game's own track, which is what the Jukebox did before
    // either of these existed: rotation would only replace that song once it ended, which
    // is why a playlist with everything else turned off still opened on a song the user
    // had disabled. See OnMatchInit.
    void SetMatchStartTrackChoice(MatchTrackChoice choice) { m_matchStartTrackChoice = choice; }
    MatchTrackChoice GetMatchStartTrackChoice() const { return m_matchStartTrackChoice; }

    void SetRematchTrackChoice(MatchTrackChoice choice) { m_rematchTrackChoice = choice; }
    MatchTrackChoice GetRematchTrackChoice() const { return m_rematchTrackChoice; }

    // Removes a custom Jukebox song for good: the converted .pac and the source file the
    // scan would otherwise find again, then rescans so the row goes away. Only valid for a
    // custom id - a replacement is removed through BgmReplacementManager::Unassign, which
    // also has a pointer to put back. False if the converted file could not be deleted.
    bool DeleteCustomTrack(int trackId);

    // Whether a Jukebox category is expanded. Categories start open; only a category the
    // user has collapsed is remembered, so a new one added later still shows up open.
    bool IsCategoryExpanded(const std::string& category) const;
    void SetCategoryExpanded(const std::string& category, bool expanded);

    void SavePreferences();
    void LoadPreferences();
    void ResetPreferences();

    // ---- Playlists (*.bbcfim-playlist) ----------------------------------------------
    // A playlist is the Jukebox as it is set up now, in one file: which tracks are ticked,
    // the rotation settings, and every custom song with its volume - the songs themselves
    // included, so it works on another PC. Loading one swaps all of that in: tracks it
    // does not mention are unticked, its custom songs are copied into the custom folder
    // (once; loading it again reuses them) and nothing else there is deleted.
    // The music replacement setup travels with it too - every replacement song, what it
    // replaces, its volume and whether it is on - and loading the playlist puts exactly that
    // setup back, so the file is the whole of your music on any PC.
    bool ExportPlaylist(const std::string& path);
    // `addOnly` (the Jukebox, 9.0): the file's replacements go on top of the user's and nothing
    // of the user's (settings, ticks) is changed; what the file ticked is kept for the Jukebox
    // to make a playlist of (LastImportedPlaylist).
    bool ImportPlaylist(const std::string& path, bool addOnly = false);
    struct ImportedPlaylist
    {
        std::string name;                   // the file's name
        bool shuffle = false;
        std::vector<int> trackIds;          // the game's songs it ticked
        std::vector<std::string> ostKeys;   // game songs it ticked in their replaced version ("ost:<file>")
        std::vector<std::string> songFiles; // its songs it ticked, by file name in the custom folder
    };
    const ImportedPlaylist& LastImportedPlaylist() const { return m_lastImported; }
    bool IsPlaylistBusy() const { return m_playlistExport.valid() || m_playlistImport.valid() || m_playlistWaitingForSongs; }
    // The outcome of the last save/load, once.
    bool ConsumePlaylistMessage(std::string& message, bool& ok);
    // Playlists saved or loaded before, newest first, for swapping between them quickly.
    const std::vector<std::string>& GetRecentPlaylists() const { return m_recentPlaylists; }
    void ForgetRecentPlaylist(const std::string& path);
    // Finishes background saves/loads. Called from the game tick and the Jukebox draw.
    void PollPlaylistJobs();
    // Where a playlist save or load has got, for a progress bar. A load goes through
    // unpacking, then converting its custom songs and its music replacements.
    struct PlaylistProgress {
        enum Stage { None, Saving, Unpacking, CustomSongs, Replacements } stage = None;
        int done = 0;
        int total = 0;
        float fraction = 0.0f;
    };
    PlaylistProgress GetPlaylistProgress() const;

    // Dynamic track id ranges. Custom Jukebox songs and BGM replacements both appear in
    // the track list, and both need ids that can never collide with a native one or be
    // written into the game's own BGM-id fields. They are separate ranges because the two
    // features own different per-track state (a custom song's volume lives here, a
    // replacement's gain lives in BgmReplacementManager) and each must be able to rebuild
    // its own rows without disturbing the other's.
    //
    // A custom song's id is NOT sequential from the base: DiscoverCustomTracks derives it
    // as 10000 + (FNV-1a of the file name % 90000) so a song keeps the same id across
    // launches, which means the custom range really is the whole of 10000..99999. The
    // replacement base has to clear all of it - anything lower and most custom songs would
    // be misread as replacements, since the hash spreads them across the entire span.
    static const int kCustomTrackIdBase = 10000;
    static const int kCustomTrackIdEnd = 100000;   // one past the last id the hash can give
    static const int kReplacementTrackIdBase = kCustomTrackIdEnd;

    static bool IsCustomTrackId(int trackId) {
        return trackId >= kCustomTrackIdBase && trackId < kCustomTrackIdEnd;
    }
    // Songs other players shared (Audio/MusicShare), numbered from here for this session.
    static const int kSharedTrackIdBase = 900000;
    static bool IsReplacementTrackId(int trackId) { return trackId >= kReplacementTrackIdBase && trackId < kSharedTrackIdBase; }
    static bool IsSharedTrackId(int trackId) { return trackId >= kSharedTrackIdBase; }
    // A .pac by path ("BBCFIM_Shared/<id>", or a game song's own file) as a track MusicManager
    // can play in a match, with the cue it plays; the same path gives the same id. Music
    // sharing plays received songs this way, and the decider's game songs from their original
    // files (a listener's own replacement of the song is not what the decider hears).
    static int RegisterSharedTrack(const std::string& pacRelNoExt, const std::string& cue = "000_btl_rg");
    // The next track played joins part way in (music sharing): it should be at `seconds` at
    // the moment `clockMs` (JukeboxPlayer::NowClockMs), so it starts that much further in.
    static void JoinNextAt(double seconds, double clockMs);
    // Music sharing's plan. The track the rotation plays when this song ends (the same one it
    // will then play: drawn once, ahead), -1 when the song just goes on (no rotation).
    int PeekNextTrack();
    // Listening along: asked when the song ends, before the rotation. -1: no say (the rotation
    // as usual), -2: the song goes on (the decider's does), else the track to play.
    static void SetFollowNext(int (*provider)());
    // Music sharing, the match's first song. The decider's: what the next match will open on
    // with the rotation (drawn now, ahead, and then the one OnMatchInit plays), -1 when the
    // match will play the game's own song. The listener's: asked at match start; a track id
    // plays instead of its own opening song (-1: its own as usual, -3: the game's song as
    // loaded, which music sharing pointed at the decider's for this match).
    int PredictOpener();
    static void SetFollowOpener(int (*provider)());
    // Listening along, before the match: what FollowOpener will answer, without using it up
    // (-3: an answer the match loader cannot act on). For the match loader hook below.
    static void SetPeekFollowOpener(int (*provider)());
    // Every frame on every screen (JukeboxLibrary::Update): the coming match's first song, for
    // the match loader to load in place of the game's song (see m_openerLoaded).
    void PublishMatchOpener();
    // True while music is shared with someone (deciding for listeners, or listening along):
    // the match's first song then starts on the first frame of the round intro on both sides
    // (a frame of the battle's own lockstep timeline online), not when each side's load is done.
    static void SetSharingNow(bool (*provider)());
    // The listener's match opens on the game's song pointed at the decider's (FollowOpener -3):
    // that track is what plays (its length from the file it points at, its clock from the cue
    // once it starts), whatever the game's own song id reads.
    void AdoptGameSong(int trackId);
    // A game song id (a slot of the BGM table 0x9DC650: engine+0x1690, the character select
    // music cells, MusicCatalog ids; 0x100/0x200 flags allowed) as a Jukebox track id (the
    // file's number); -1 when it is none. They agree only for 0-35.
    static int TrackIdOfGameSong(int gameValue);
    // Online: the match's song the game decided (netData+0x6A20, sent by the deciding side's
    // character select, or a ranked match's settings; both peers load that id at match setup,
    // never the cursor), as a game song id without its RANDOM/AUTO flags; -1 while it is not
    // decided for this match (its flag at +0x6A66; a flag left set by the last match counts only
    // once the game has cleared it) or cannot be read.
    static int OnlineMatchGameSong(int* rawOut = nullptr);
    // Watches that flag (call often, in and out of matches): set during a match, it is that
    // match's until the game clears it or stores another id. OnlineMatchSettingStale: not yet.
    static void TrackOnlineMatchSetting();
    static bool OnlineMatchSettingStale();
    // TestLink (no real online match): writes the setting and its flag as Msg16_Handler would.
    static bool TestWriteOnlineMatchSetting(int raw, bool decided);
    // The game song slot the match loader was last asked for (the hook at 0x5566E4), and when
    // (GetTickCount); -1 before any.
    static int LastMatchLoaderSlot(unsigned* tick = nullptr);
    // Streaming (music sharing): the song playing in a match is read by XACT straight from the
    // game's slot buffer, so bytes arriving after it started are written into that buffer.
    // `serial` changes with every load; Write is a no-op unless `trackId` is the one playing
    // and its buffer is still the slot's. Both on the game thread.
    static unsigned PlayingSerial(int trackId);
    static bool WritePlaying(int trackId, unsigned serial, size_t offset, const void* data, size_t size);
    // Whether the playing buffer holds these bytes there (a block the file had when it was loaded:
    // the buffer is that file, read in whole, before anything is written into it).
    static bool PlayingHolds(int trackId, unsigned serial, size_t offset, const void* data, size_t size);
    // The BgmReplacementManager table index a published replacement row came from, or -1 for
    // any other id. The mapping lives with the id scheme so no caller has to redo the
    // arithmetic and get it wrong.
    static int GetReplacementTableIndex(int trackId) {
        return IsReplacementTrackId(trackId) ? trackId - kReplacementTrackIdBase : -1;
    }

    static const char* GetBgmFilename(int trackId);
    // The XACT cue to play a track by, which is NOT always its filename:
    //   - a replacement .pac keeps the ORIGINAL track's base filename as its cue, which is
    //     the whole reason the pointer swap works, so its path and cue differ
    //   - a custom Jukebox .pac is built from the 000_btl_rg template and keeps that cue
    // nullptr for an id with no file.
    static const char* GetBgmCueName(int trackId);
    static int GetTrackDuration(int trackId);
    // Diagnostic: the length of what the game has loaded in its match BGM slot, in frames.
    static int GameSlotDurationFrames();

    // Publishes the BGM replacements the user has assigned as tracks of their own, so they
    // can be played from the Jukebox directly instead of only being heard when the game
    // loads the track they stand in for. Cheap to call every frame: it only rebuilds when
    // the set of active replacements has actually changed. Called from the game tick and
    // from the Jukebox draw path, for the same reason PollCustomMusicDiscovery is.
    void SyncReplacementTracks();

    // Custom track filename lookup (dynamic, parallels the static UNKNOWN_TRACK_FILES).
    // Populated once at startup by DiscoverCustomTracks(). Each entry:
    // {trackId, bgmFilename} e.g. {10000, "c10000_my_song"} (no .pac extension).
    // Custom track IDs are >= 10000 so they can never collide with a native ID
    // and can never be written into the game's own BGM-id fields.
    static std::vector<std::pair<int, std::string>> s_customTrackFiles;

    // Replacement tracks need a cue that differs from their path, so they carry more than
    // the id->filename pair a custom track does.
    struct ReplacementTrackFile {
        int id = -1;
        std::string pacPath;   // "BBCFIM_Music/008_btl_bn", relative to data/Sound/BGM
        std::string cueName;   // "008_btl_bn" - the original base filename
    };
    static std::vector<ReplacementTrackFile> s_replacementTrackFiles;
    static std::vector<ReplacementTrackFile> s_sharedTrackFiles;

    int GetSongPlaybackFrames() const { return m_songPlaybackFrames; }
    // The Jukebox paused the match's song (a real XACT pause): the song clock stands still
    // until it resumes, so the rotation does not move on during the pause.
    void SetClockPaused(bool paused);
    std::string GetSongTimeString() const;

    // Effective advance threshold: the current track's true duration (read from
    // its XACT wave bank) when known, otherwise the precomputed per-track table.
    int GetRotationThresholdFrames() const;
    int GetCurrentTrackDurationFrames() const { return m_currentTrackDurationFrames; }

    // Soft-reset the custom BGM (stop+clear the bank, null the slot, reset the
    // track-id / music-select cursors). Safe no-op if no custom BGM is loaded.
    // Called on scene exit (e.g. Training -> Character Select) so the game loads
    // its normal scene BGM instead of erroring on a non-selectable leftover track.
    void UnloadCustomBgm();

    // Force-clear the mod's BGM footprint (Bank[13] -> EMPTY, null scratch slot,
    // present the selectable anchor) so the game's own Character Select XACT-init
    // rebuilds Bank[13] natively. Unlike RestoreAnchorForSceneExit (which reloads
    // via our direct-COM pipeline and re-creates foreign bank state), this leaves
    // the bank empty. Unconditional (runs even after the dialog-open restore).
    void ClearBgmForSceneExit();

    // Restore the initially-selected "anchor" track (the one chosen at Character
    // Select) through the normal pipeline, so leaving Training for Character
    // Select presents a valid selectable track everywhere (BGM slot, Bank[13],
    // audioMgr, musicSelect) instead of the non-selectable track we were playing
    // (which otherwise errors Character Select -> red debug screen). This makes
    // Character Select show the original song as if the playlist never cycled.
    void RestoreAnchorForSceneExit();

    // Backup BGM cleanup for the match-end -> victory-screen transition, for
    // flows that don't hit the primary cleanup (UpdateMusicState clearing on
    // MatchState -> VictoryScreen). Same proven cleanup as the Character
    // Select exit (ClearBgmForSceneExit), with the scratch-slot buffer
    // orphaned first. No-op unless the mod took over BGM.
    void RestoreNativeBgmForMatchEnd();

    void OnMatchInit();

    // Playlists (JukeboxLibrary, 2026-12-14). Once set, the rotation plays `everyMatch` in its
    // own order (the same track may be in it twice) instead of the ticked tracks, and a match
    // whose song has a playlist in `forSong` (keyed by the song's Jukebox id; Rebellion III by
    // RebellionIII::kTrackId) plays that playlist from its second CD on when each song ends -
    // even with the rotation off. Its first CD is the game's own load (the library puts it in
    // the song's place in the file table).
    struct PlayList
    {
        std::vector<int> ids;
        bool shuffle = false;
        bool loop = true;      // false: the last song keeps repeating
        int opening = -1;      // a song's playlist: the CD the match opened on (the table's pick)
    };
    void SetPlayLists(const PlayList& everyMatch, const std::map<int, PlayList>& forSong);
    bool IsSongPlaylistActive() const { return m_songListActive; }
    // Plays a playlist from its start now, for the rest of this match (a match only).
    bool PlayPlayListNow(const PlayList& list);
    // Songs the Jukebox plays from where the user keeps them (full paths), converted with the
    // custom folder's. Their CustomTrackInfo/source name is the full path.
    void SetExtraSongPaths(const std::vector<std::string>& paths);
    const std::vector<std::string>& GetExtraSongPaths() const { return m_extraSongPaths; }
    void ResetRotationTimer() { m_framesSinceLastChange = 0; m_songPlaybackFrames = 0; }

    static int* s_musicSelectX;
    static int* s_musicSelectY;

    // Asynchronous cue playback fields
    bool m_pendingPlay = false;
    void* m_pendingSoundObj = nullptr;
    std::string m_pendingCueName;
    int m_pendingPlayRetries = 0;

private:
    MusicManager();
    ~MusicManager();

    void BuildTrackList();
    void DiscoverCustomTracks();
    void RegisterCustomTracks(const std::vector<CustomTrackInfo>& customTracks);
    // Re-appends the whole dynamic region (custom songs, then replacements) from the cached
    // rows below. Both features live past kCustomTrackIdBase and the Jukebox groups the list
    // by walking it in order, so a category has to stay contiguous - which means whichever
    // of the two changed, the region is rebuilt as a whole rather than patched in place.
    void RebuildDynamicTracks();
    void ChangeMusicIfNeeded(bool followOnly = false);
    void UpdateMusicState();
    void ShufflePlaylist();
    int SelectNextTrack();
    int SelectNextTrackAfter(int trackId);
    void ApplyPendingRematchTrack();
    bool IsVersusMode() const;
    // Modes the Jukebox is allowed to take the match's opening track away from: the two
    // the rematch override has always covered, plus Training. Story and Arcade are left
    // alone on purpose - their BGM is part of a scripted scene, not a match's song.
    bool IsTrackOverrideMode() const;
    // "game", "custom" (Jukebox import) or "replacement" (BBCFIM_Music/), for the logs.
    const char* TrackKind(int trackId, const char* bgmName) const;
    void DetectSceneExitAndUnload();
    bool PlayTrackPhysically(uintptr_t modBase, int trackId, const char* bgmName, int* outDurationFrames, int presentedId, const char* cueOverride = nullptr);
    // PlayTrackPhysically with every C++ exception caught: it runs on the game's main thread,
    // where one that got out would reach BBCF's WinMain catch(...) and close the game.
    bool PlayTrackPhysicallyGuarded(uintptr_t modBase, int trackId, const char* bgmName, int* outDurationFrames, int presentedId, const char* cueOverride = nullptr);

    std::vector<MusicTrack> m_tracks;
    // The dynamic rows, kept so RebuildDynamicTracks can re-append them without asking
    // either feature to rediscover anything.
    std::vector<MusicTrack> m_customTrackRows;
    std::vector<MusicTrack> m_replacementTrackRows;
    unsigned int m_replacementSignature = 0;
    bool m_replacementsSynced = false;
    std::map<int, bool> m_trackEnabled;
    const MusicTrack* m_currentTrack = nullptr;
    int m_currentTrackId = -1;
    int m_gameMusicId = -1;
    int m_framesSinceLastChange = 0;
    int m_songPlaybackFrames = 0;
    int m_sequentialIndex = 0;

    // Off by default: rotation advancing at a song's end is a deliberate choice, and on by
    // default it silently replaced whatever the user had put in a track's place.
    bool m_enabled = false;
    bool m_initialized = false;
    bool m_customTracksDiscovered = false; // one-shot guard for DiscoverCustomTracks
    std::atomic<bool> m_customMusicStarted{ false };
    std::atomic<bool> m_customMusicLoading{ false };
    std::atomic<int> m_customMusicCurrent{ 0 };
    std::atomic<int> m_customMusicTotal{ 0 };
    std::atomic<int> m_customTrackCount{ 0 };
    std::map<std::string, float> m_customTrackVolume;   // source file name -> dB
    bool m_oldGainsAdopted = false;   // AdoptOldReplacementGains ran ([Settings] OldGainsAdopted)
    bool m_gameGainsAdopted = false;  // game songs' entry volumes taken onto them ([Settings] GameGainsAdopted)
    std::vector<std::string> m_extraSongPaths;          // songs kept outside the custom folder
    bool m_customRescanQueued = false;                  // a rescan asked for while one ran
    std::map<std::string, bool> m_categoryExpanded;     // category -> shown open
    std::map<int, std::string> m_customTrackSource;     // track id -> source file name
    std::map<int, float> m_customTrackTagGain;          // track id -> its own ReplayGain
    std::mutex m_customMusicPollMutex;
    mutable std::mutex m_customMusicStatusMutex;
    std::string m_customMusicStatus = "Custom music loads when the Jukebox is opened";
    std::future<std::vector<CustomTrackInfo>> m_customMusicFuture;

    // Playlists
    std::future<MusicPackage::WriteResult> m_playlistExport;
    std::future<MusicPackage::ReadResult> m_playlistImport;
    std::shared_ptr<MusicPackage::Progress> m_playlistProgress;   // the save/load running now
    bool m_playlistConvertingReplacements = false;   // a load's replacements still converting
    std::string m_playlistPath;
    bool m_playlistAddOnly = false;
    ImportedPlaylist m_lastImported;
    // Set by a load, applied once the custom folder has been rescanned and the songs have
    // ids: source file name -> ticked. Every custom song not listed ends up unticked.
    std::map<std::string, bool> m_pendingPlaylistSongs;
    bool m_playlistWaitingForSongs = false;
    bool m_playlistRescanQueued = false;
    std::vector<std::string> m_recentPlaylists;
    std::string m_playlistMessage;
    bool m_playlistMessageOk = true;
    bool m_hasPlaylistMessage = false;
    std::string m_playlistSetupNote;   // what the load did to the replacements, for its message
    void RememberRecentPlaylist(const std::string& path);
    void ApplyPendingPlaylistSongs();
    void SetPlaylistMessage(const std::string& message, bool ok);

    MusicRotationMode m_rotationMode = MusicRotationMode::Sequential;
    bool m_repeatSingle = false;
    MatchTrackChoice m_matchStartTrackChoice = MatchTrackChoice::CharacterSelectTrack;
    MatchTrackChoice m_rematchTrackChoice = MatchTrackChoice::CharacterSelectTrack;

    std::vector<int> m_shuffledPlaylist;
    // Playlists (SetPlayLists). Positions, not ids, say where a list is: ids repeat.
    bool m_listsSet = false;
    PlayList m_everyList;
    std::map<int, PlayList> m_songLists;
    PlayList m_songList;            // the one playing for this match's song
    bool m_songListActive = false;
    bool m_songListDecided = false;
    int m_framesInMatch = 0;
    int m_everyPos = -1;
    int m_songPos = -1;
    std::vector<int> m_listDeck;    // shuffled positions still to play
    bool m_listDeckUsed = false;    // a full shuffled pass has started
    bool m_listDone = false;        // a list that does not loop has played to its end
    int m_peekedNext = -3;          // PeekNextTrack's draw (-3: none), for m_peekedFor
    int m_predictedOpener = -1;     // PredictOpener's draw, for the choice it was drawn for
    MatchTrackChoice m_predictedChoice = MatchTrackChoice::CharacterSelectTrack;
    int m_predictedLast = -1;       // m_lastPlaylistTrackId when it was drawn
    int OpenerAfter(int startFrom); // the match's opening track from the playlist (-1: the game's song)
    // Where the lists stood before PeekNextTrack's draw, put back if its song never plays.
    struct ListState {
        int everyPos = -1, songPos = -1;
        std::vector<int> deck;
        bool deckUsed = false, done = false;
        std::vector<int> shuffled;
        int shuffleIndex = 0, sequentialIndex = 0;
    };
    ListState m_prePeek;
    bool m_peekHeld = false;        // PeekNextTrack's draw has moved the list, its song not played yet
    ListState SaveListState() const;
    void UndoPeek();
    int TakeNextTrack();
    // The match's first song, loaded by the game itself: the match loader (0x555A20) reads the
    // match song's table entry at 0x5566E4, where a hook hands it this song's file instead, so the
    // song is in place before the game starts the match's music (before 2026-12-24 the game's own
    // song played first and PlayTrack replaced it up to an intro later: "music starts and then
    // swaps"). Published every frame outside a match (PublishMatchOpener, from JukeboxLibrary's
    // update: the game-frame hook does not run in menus), taken over by OnMatchInit when the
    // loader used it (AdoptLoadedOpener).
    int MatchOpenerToLoad();
    void ClearPublishedOpener();
    bool OnVictoryScreen() const;
    void AdoptLoadedOpener(int trackId, int gameSong);
    void RestoreListState(const ListState& st);
    ListState m_prePredict;
    bool m_predictHeld = false;     // PredictOpener's draw has moved the list, its match not started yet
    bool m_openerLoaded = false;    // the match plays m_currentTrackId, loaded by the game (AdoptLoadedOpener)
    bool m_followingOpener = false; // this match opens on the decider's song (listening along)
    bool m_matchInitSeen = false;   // OnMatchInit ran, cleared when the match is left
    bool m_adoptClock = false;      // AdoptGameSong: its clock taken from the cue once it plays
    double m_matchStartMs = 0.0;     // OnMatchInit, JukeboxPlayer::NowClockMs
    bool m_reclockGameSong = false; // OnMatchInit: the match's song is a new load, even with the last one's id (a rematch)
    int m_peekedFor = -1;
    void DecideSongList();
    const PlayList* ActiveList() const;
    int NextFromList(int fromTrackId);
    int m_shuffleIndex = 0;

    // Last-resort advance threshold (frames) used only if a track's length is
    // somehow unknown; every known track has a real duration (wave bank / table).
    static const int MIN_FRAMES_BETWEEN_CHANGES = 7200;
    // True length of the currently-playing track in frames (60fps), read from its
    // XACT wave bank. 0 = unknown -> use the precomputed per-track table.
    int m_currentTrackDurationFrames = 0;
    // Track id the length-from-disk probe has already been run for, so it runs once per
    // track rather than every frame. -1 means "not probed yet"; every place that clears
    // m_currentTrackDurationFrames clears this too.
    int m_durationProbedTrackId = -1;
    int m_lastGameState = -1;      // last GameState (scene); for scene-exit detection
    int m_lastMatchState = -1;     // last MatchState; for match-end (-> VictoryScreen) detection
    int m_lastPlaylistTrackId = -1; // last track successfully played by the Jukebox in the current VS/Online set
    int m_pendingRematchTrackId = -1;
    // Retries for the queued match track, so a PlayTrack that comes too early for the
    // match's audio bank is tried again instead of silently leaving the game's song.
    int m_pendingTrackAttempts = 0;
    static const int kPendingTrackMaxAttempts = 180;   // ~3 seconds at 60 fps
    bool m_rematchPending = false;
    bool m_customBgmLoaded = false; // true once we've taken over BGM (needs soft-reset on exit)
    bool m_modControllingBgm = false; // true once the mod is the authority on the current track
    int m_anchorTrackId = 0;        // supported track id presented to the game (never a vs/old/sys id)

    std::chrono::steady_clock::time_point m_songStartTime;
    bool m_clockPaused = false;
    std::chrono::steady_clock::time_point m_clockPausedAt;

    // "Return to Character Select?" confirm-dialog handling: restore the anchor
    // track while the dialog is up (so the exit sees a selectable track), suspend
    // rotation, and re-play the interrupted track if the user cancels.
    bool m_confirmDialogActive = false;
    int m_preDialogTrackId = -1;
    int m_dialogClosedTimer = 0;
    bool m_dialogSeenInRender = false; // set each render frame if the confirm dialog is visible
    bool CheckConfirmDialogUp();

    // Hysteresis for the dialog signal (render phase): overlays such as the
    // versus/online round-countdown can flash the scanned UI slots for a frame
    // or two; only a signal that persists for a short run is exposed as "seen".
    bool m_dialogSeenRunActive = false;
    std::chrono::steady_clock::time_point m_dialogSeenRunStart;
public:
    // Called from the render path (the dialog's message id is only present in the
    // render-phase UI buffer). Updates m_dialogSeenInRender for Update() to act on.
    void PollDialogRenderPhase();
};

MusicManager& GetMusicManager();
