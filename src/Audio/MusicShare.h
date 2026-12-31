#pragma once

#include "imgui.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// Music sharing (2026-12-14): online, the player who decides the stage and song (the game
// takes them from one side only) shares what they hear; the other player and the spectators
// hear the same CDs without doing anything.
//
// How it plays out:
//   - The decider's "now playing" goes to every mod player in the room (on change, and every
//     few seconds for whoever joins late). A game song goes by name (everyone has it); one of
//     the decider's own songs goes by content hash, and whoever does not have it downloads it
//     in the background over Steam (P2P channel kChannel, paced so the match's own traffic
//     always goes first) and then plays it. Received songs stay ("Shared with you" in the
//     Jukebox), so the next time is instant.
//   - In character select the song picked for the match is sent ahead, so the match usually
//     opens on it with nothing left to fetch.
//   - The room is a listening party: the decider owns it, everyone else listens along. Playing
//     something while listening along asks first (just for me, or ask the owner). A request
//     shows on the owner's in-game toast and in the Jukebox (play now, play next, no); when it
//     is played, the one who asked sends the song to everyone lacking it, so it starts in
//     moments. The owner can make players DJs (kept per player): their picks play at once.
//   - A song someone shares that this side has as its own file (the same file fingerprint) is
//     played from here, never downloaded. Pausing is shared too.
//   - Each player can stop sharing, stop listening along, and block a player (nothing of theirs
//     is used, nor sent to them), all from the Jukebox's "Shared with you" shelf.
//
// Safety: a shared song is never a file of the sender's. It is MS-ADPCM blocks
// (Audio/AdpcmCodec.h) and, optionally, the CD's picture as raw 256x128 pixels, behind a fixed
// header the receiver checks field by field (formats from a short list, sizes that must add up
// exactly, a title stripped to printable UTF-8). The receiver then writes the .pac itself with
// its own headers (CustomMusicConverter WriteAdpcmPac) after making every ADPCM block header
// valid; nothing received is parsed by a media decoder, an image decoder, the shell, or used as
// a file name (files are named by the SHA-256 of what arrived, which must match the hash the
// sender announced). Only mod players in the same room are listened to, and only for a song
// this side asked for.
namespace MusicShare
{
	constexpr int kChannel = 6;   // Steam P2P channel (the game and the mod's packets use 0)

	// Every frame on the game thread.
	void Update();

	// ---- Settings (BBCF_IM/MusicSharing.ini) ----------------------------------------------
	bool SharingOn();             // send what this side plays when it decides
	void SetSharingOn(bool on);
	bool ListenAlongOn();         // play what the deciding player shares
	void SetListenAlongOn(bool on);
	struct Player { uint64_t id = 0; std::string name; };
	std::vector<Player> Blocked();
	void Block(uint64_t id, const std::string& name);
	int BlockedCount();
	void Unblock(uint64_t id);
	bool IsBlocked(uint64_t id);

	// ---- Songs received --------------------------------------------------------------------
	struct Song
	{
		std::string hash;        // 64 hex digits
		std::string title;
		std::string fromName;
		uint64_t fromId = 0;
		int seconds = 0;
		bool art = false;
	};
	const std::vector<Song>& Songs();
	int Revision();              // changes whenever Songs() does
	std::string PacPath(const std::string& hash);          // full path of its .pac
	std::string PacRelNoExt(const std::string& hash);      // "BBCFIM_Shared/<id>", for MusicManager
	bool DrawArt(ImDrawList* draw, const std::string& hash, const ImVec2& min, const ImVec2& max);
	// A received song's picture (256x128, 0xAARRGGBB), as drawn. False when it has none.
	bool ArtPixels(const std::string& hash, std::vector<unsigned int>& out, int* w, int* h);
	void Delete(const std::string& hash);
	// How much louder than its file a received song's sharer made it (Msg_Loudness, 0..+12 dB;
	// 0 when not told). The listener's game music is turned up by it while it plays (JukeboxLibrary).
	float SharerExtraDb(const std::string& hash);

	// Bang's theme or an Astral playing per player in this match (slot 5's bank plays a buffer
	// the overlay writes): the performer's song, which is not this side's replacement of that
	// cue when the other player performs. key: a CD here ("" when the song is only in memory,
	// fetched from them: then title and fromName say what it is).
	struct OverlayNow { int side = -1; std::string key, title, fromName; double length = 0.0; };
	bool OverlayPlaying(OverlayNow& out);

	// ---- Game CDs' pictures of the party's owner (2026-12-20) ------------------------------
	// While this side listens along, a game song's CD shows the picture the owner gave it (the
	// owner's Jukebox), so everyone sees the same CDs. 0: not following anyone's (show this
	// side's own); 1: the owner has none of its own for it, or it is still on its way (show the
	// game's); 2: the owner's is here (DrawPartyArt draws it).
	int PartyArtState(const std::string& cdKey);
	bool DrawPartyArt(ImDrawList* draw, const std::string& cdKey, const ImVec2& min, const ImVec2& max);
	// Its pixels (256x128, 0xAARRGGBB) when PartyArtState is 2; `id` names the picture (its hash).
	bool PartyArtPixels(const std::string& cdKey, std::vector<unsigned int>& out, std::string* id);

	// ---- What is going on, for the Jukebox ------------------------------------------------
	struct Status
	{
		bool online = false;      // in a room with at least one mod player
		bool deciding = false;    // this side decides the music
		std::string deciderName;  // who does (the other side)
		uint64_t deciderId = 0;
		bool deciderPlaying = false;
		std::string deciderTitle; // what they play
		bool synced = false;      // this side hears it
		bool overridden = false;  // this side chose something else
		bool leftByChoice = false;   // ...by leaving the party (LeaveParty): until "Listen along"
		bool downloading = false;
		std::string downloadTitle;
		float progress = 0.0f;
		int listeners = 0;        // deciding: players listening along
		bool preparing = false;   // deciding: the song is being made ready to send
		// Starting a song together: the decider waits (at most 10 s) for the listeners to be
		// ready, the song before it playing on, then both start it at once.
		bool syncing = false;
		std::string syncTitle;        // deciding: the song waiting
		std::string syncWaitingFor;   // deciding: who is not ready yet
		float syncSecondsLeft = 0.0f; // deciding: until it starts anyway
		bool syncReady = false;       // listening: this side said it is ready
		std::string mismatch;         // listening: the decider plays this game song, but this side's file of it is different
	};
	Status GetStatus();
	void ListenAlongNow();        // back in sync with the decider
	// This side picked something itself (the Jukebox: play, a playlist, next, stop). Only that
	// stops listening along; the song changing any other way (a screen, a match starting) is
	// followed again.
	void NoteOwnChoice();

	// The decider plays a CD: when someone listens along, it waits for them (the song before it
	// playing on) and `play` runs when both sides start it together. False: play it now.
	bool DeferPlay(const std::string& key, std::function<void()> play);
	void StartNow();              // the decider stops waiting

	// ---- The listening party ----------------------------------------------------------------
	// The room's mod players form a party: the decider (the owner) picks what plays, everyone
	// else listens along. Roles are this side's own: who may play for everyone when THIS side
	// owns the party (kept between sessions, for players not here too).
	// Default: not given one, so the owner's default (Listener or Listen only, a setting).
	enum class Role : uint8_t { None = 0, Dj = 1, ListenOnly = 2, Listener = 3 };
	struct Member
	{
		uint64_t id = 0;
		std::string name;
		int seat = -2;            // 0 P1, 1 P2, -1 spectating, -2 not known
		bool me = false;
		bool deciding = false;    // the owner: picks the music
		bool sharing = false, listening = false;
		bool blocked = false;
		Role role = Role::None;   // the role this side gives them (None: the default)
		Role effective = Role::Listener;   // what that means now (the default filled in)
		bool playingNow = false;  // the song playing now is their pick (or they send it to everyone)
	};
	std::vector<Member> Party();  // this side first, then the others (P1, P2, spectators)
	uint64_t SelfId();
	struct RoleEntry { uint64_t id = 0; std::string name; Role role = Role::None; };
	std::vector<RoleEntry> Roles();
	Role RoleOf(uint64_t id);          // as given (None: not given one)
	Role EffectiveRoleOf(uint64_t id); // with the default filled in
	Role DefaultRole();                // Listener or ListenOnly (MusicPartyDefaultRole)
	void SetDefaultRole(Role role);
	void ClearRoles();                 // every role given back to the default
	void SetRole(uint64_t id, const std::string& name, Role role);
	bool IAmDj();                 // the owner made this side a DJ: its picks play for everyone
	bool IAmListenOnly();         // the owner made this side listen only: no requests
	bool IsOwner();               // this side owns the party (online, and picks the music)
	void UnblockAll();

	// The other side owns the party and this side listens along: playing something should ask
	// first (play it just here, or suggest it / as a DJ play it for everyone).
	bool ShouldAskBeforePlaying();
	std::string OwnerName();
	// In someone else's party and listening along right now (not left it): an action that would
	// change the song here (Next, Stop, a CD just for this side) leaves the party, so asks first.
	bool InParty();
	// Leaves the owner's party on purpose (Kam 12-29: Next, Stop, "Play it just for me"): this side
	// plays its own music, a match start does not bring it back, until "Listen along"
	// (ListenAlongNow) or the room ends. Logged, and a notice on the toast. False (nothing done)
	// when not in someone's party (deciding, not listening along, or left already).
	bool LeaveParty(const char* why);
	bool LeftByChoice();

	// ---- Requests (suggestions) ------------------------------------------------------------
	bool CanSuggest();            // online and the other side decides
	bool CanSuggestCd(const std::string& cdKey);
	// Suggests a CD to the owner (a DJ's plays at once). When the owner plays it, this side sends
	// the song to everyone who lacks it, so it starts in moments.
	void Suggest(const std::string& cdKey);
	enum class Asked { None, Waiting, Queued, Played, Declined };
	struct MyRequest { std::string key, title, owner; Asked state = Asked::None; };
	std::vector<MyRequest> MyRequests();   // this side's requests, for the toast
	Asked SuggestionState(const std::string& cdKey);   // this side's request for that CD
	struct Suggestion
	{
		uint32_t id = 0;          // stable while it waits
		uint64_t fromId = 0;
		std::string fromName, title, key, hash;
		uint32_t size = 0;
		int seconds = 0;
		uint32_t frame = 0;       // when it came
	};
	const std::vector<Suggestion>& Suggestions();
	bool CanPlayNext();           // the owner's queue can take a song after this one
	void AcceptSuggestion(uint32_t id, bool next = false);
	void DismissSuggestion(uint32_t id);
	void DismissAll();

	// Short notices for the in-game toast ("Kam played your request"...), oldest first.
	struct Notice { std::string text; bool good = true; uint32_t frame = 0; };
	bool PopNotice(Notice& out);
	void Notify(const std::string& text, bool good);   // one more of them
	uint32_t Frame();

	// Debug: the whole path a shared song takes except Steam (made ready, checked, stored,
	// played), plus the checks refusing damaged copies. Results in DEBUG.txt.
	void SelfTest(const std::string& cdKey);
	// Debug: reads a CD ahead as starting together does, then starts it; logs how long each took.
	void SelfTestPreload(const std::string& cdKey);

	// A short line for the Jukebox's footer after something happened ("Downloaded ...").
	bool ConsumeMessage(std::string& message);
}
