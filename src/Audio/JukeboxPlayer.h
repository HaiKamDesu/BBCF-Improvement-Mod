#pragma once

#include <string>
#include <vector>

// The Jukebox's player outside matches: the game's own music player, used the way the game
// uses it (2026-12-14, docs/Decompilation/Bgm.md "Native Jukebox playback").
//
// Every menu screen keeps its song in the sound table's slot 4 (character select plays the
// resident slot 2). To play a CD, the mod reads the CD's .pac into a buffer of its own and
// does what the gallery does to change its song (Gallery_RestartBgm 0x50BDC0):
// SoundTable_LoadBank(4, ...) then Bgm_PlayIndex. The song goes through the game's mixer,
// its "Music" volume and its fades, so nothing of the game's has to be silenced. The buffer
// lives until the bank built on it is gone (the bank reads it in place).
//
// When the screen changes the game unloads the scene's banks (ours with them) and starts the
// new screen's song; a CD the Jukebox was playing then starts again on the new screen. Stop
// gives the screen its own song back. In a match MusicManager plays (its own path).
//
// Also reads the song playing right now on any screen, by the cue name of the live cue in the
// sound table (CurrentGameSong). Everything here runs on the game thread.
namespace JukeboxPlayer
{
	struct Source
	{
		std::string key;          // the CD, for "now playing"
		std::string title;
		std::string pacPath;      // the .pac (FPAC with an XACT sound bank + wave bank)
	};

	enum class Order { InOrder, Shuffle };

	bool Available();

	// Plays `queue` from `start` (-1 = the first, or a random one when shuffled). At the end
	// of a song the next one starts; at the end of the queue it starts over when `loop`, else
	// the last song repeats. One CD = a queue of one, repeating.
	void Play(const std::vector<Source>& queue, int start, Order order, bool loop);
	void Next();
	void Stop();

	// Music sharing's plan: the CDs that will play after this one, in order (a shuffled queue's
	// next pass drawn ahead), up to `count`. Empty: this one repeats (one CD, or nothing comes).
	std::vector<Source> Upcoming(int count);
	// A listener following someone's plan: after the CD playing now (`currentKey`), these play
	// in this order, then the last repeats. False (nothing changed) when that CD is not playing.
	bool SetUpcoming(const std::string& currentKey, const std::vector<Source>& next);
	// A listening party's request queued by the host: plays once, right after the CD playing now
	// (after any queued before it), then the queue goes on as it was. False when nothing plays.
	bool InsertNext(const Source& once);

	bool IsActive();       // playing or loading something
	bool IsLoading();
	std::string CurrentKey();
	std::string CurrentTitle();
	double PositionSeconds();
	double DurationSeconds();
	std::string LastError();

	// The song the game itself is playing (any screen): its cue name ("204_mainmenu") and,
	// when known, how far along it is. False when nothing plays. A song a replacement stands
	// in for still reports the original's cue name (the replacement keeps it).
	// playedSeconds counts from the cue's start (a song that looped is not wrapped).
	bool CurrentGameSong(std::string& cue, double& playedSeconds, double& lengthSeconds);
	// Only the song over the scene's (slot 5: an astral finish, Bang's short theme), when one plays.
	bool OverlayGameSong(std::string& cue, double& playedSeconds, double& lengthSeconds);
	// A cue of the sound table's slot plays (or is paused) now.
	bool SlotLive(int slot);
	// The slot's bank plays from memory inside [data, data + size) (built on that buffer).
	bool SlotBankUses(int slot, const void* data, size_t size);

	// The screen's song again, from what its table entry points at now: a replacement made or
	// removed for the song playing on this screen is heard at once, not on the next visit.
	// Nothing while the Jukebox plays a CD here, or in a match.
	void RefreshScreenSong();

	// Counts the screens' own songs seen loaded (each new bank of a screen's music, and each
	// one the Jukebox put back): a random replacement is picked again after each use.
	unsigned ScreenSongSerial();
	// Counts character select's resident song starting again (each visit); it is loaded once at
	// boot, so a song that must change per visit (a Random replacement) is played over it.
	unsigned ResidentSongSerial();
	// The screen's own song again, from what its table entry points at now, even when that is
	// the file it already plays (a Random pick rebuilt in place).
	void RefreshScreenSong(bool force);

	// A real pause of the song playing now (any screen, a match too), and back. While paused
	// the clocks above stand still.
	bool SetPaused(bool pause);
	bool IsPaused();
	std::string ScreenSongCue();   // the cue of the last one

	// A music .pac's length in seconds (read once in the background, 0 until known).
	double PacLength(const std::string& path);

	// Streaming (music sharing): the CD `key` playing now from a buffer of ours. Instance is
	// non-zero while it does (a new load gets a new one); Write copies into its buffer at a .pac
	// offset (as loaded: the audio is not moved by the wave bank renaming).
	unsigned StreamInstance(const std::string& key);
	bool StreamWrite(const std::string& key, unsigned instance, size_t pacOffset, const void* data, size_t size);

	// Music sharing: a .pac read into memory ahead, so that playing it (Play with a CD of that
	// path) starts it at once, the same frame. One at a time; dropped after 30 s unused.
	void Preload(const std::string& pacPath);
	bool IsPreloaded(const std::string& pacPath);
	void CancelPreload();

	// Every frame on the game thread.
	void Update();

	// The song the game starts next on this thread begins `seconds` in; it loops back to 0:00
	// as usual. Armed around one play call: StartNextAt, the call, then DisarmStart, which
	// returns the offset the engine took (0: it did not, the song starts at 0:00). False when
	// the engine could not be reached.
	bool StartNextAt(double seconds);
	double DisarmStart();

	// The next CD played (Play) joins part way in: it should be at `seconds` at the moment
	// `clockMs` (NowClockMs), so it starts that much further in, by the time it actually starts.
	void JoinAt(double seconds, double clockMs);
	double NowClockMs();
	void LogLiveCues();   // tests: every live cue the engine holds, to the log

	// A CD's volume heard before its file is made again at it (2026-12-18): the game's "Music"
	// volume turned by `db` from the player's own setting (the options menu's call, 0x4BFD10),
	// so a volume can be tried while the slider moves. 0 puts the player's setting back. Local
	// only, like the options menu.
	void SetMusicOffsetDb(float db);
	float MusicOffsetDb();
	// The most SetMusicOffsetDb can turn the music up from the player's own setting (the
	// category's cap), in dB.
	float MaxMusicOffsetDb();
	// Tests (TestLink "jukebox.gamevolume"): the player's music volume changed as the game's options
	// menu changes it (the saved setting, then the category).
	void SetPlayerMusicVolumeForTest(int volume);
	// The CD playing now (a CD or playlist out of a match) started again from `pacPath` where it
	// was: its file was made again (a new volume). False when nothing plays.
	bool ReloadCurrent(const std::string& pacPath);
	// The screen's own song started again from what its entry points at now, at `seconds`
	// (RefreshScreenSong(true), joined where it was instead of from 0:00).
	void ReloadScreenSongAt(double seconds);
}
