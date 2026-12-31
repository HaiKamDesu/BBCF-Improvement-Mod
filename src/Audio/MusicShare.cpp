#include "MusicShare.h"
#include "Overlay/OverlayProfile.h"
#include "MusicShareIndex.h"

#include "Audio/AdpcmCodec.h"
#include "Audio/BgmReplacementManager.h"
#include "Audio/AudioDecode.h"
#include "Audio/CustomMusicConverter.h"
#include "Audio/JukeboxLibrary.h"
#include "Audio/JukeboxPlayer.h"
#include "Audio/MusicCatalog.h"
#include "Audio/MusicManager.h"
#include "Audio/RebellionIII.h"
#include "Audio/VanillaBgmPrints.h"
#include "Core/interfaces.h"
#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/GhidraDefs.h"
#include "Game/SpectatorSyncDiagnostics.h"
#include "Game/gamestates.h"
#include "Game/Room/RoomMemberEntry.h"
#include "Network/RoomManager.h"
#include "Network/LobbyLinkManager.h"
#include "SteamApiWrapper/SteamMatchmakingWrapper.h"
#include "Network/TestLink.h"
#include "Overlay/Widget/JukeboxNowPlaying.h"
#include "Palette/PaletteThumbnails.h"
#include "SteamApiWrapper/SteamFriendsWrapper.h"
#include "SteamApiWrapper/SteamNetworkingWrapper.h"
#include "SteamApiWrapper/SteamUserWrapper.h"

#include <Windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cctype>
#include <cstddef>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <set>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>

#pragma comment(lib, "bcrypt.lib")

namespace MusicShare
{
namespace
{
	// ---- The shared song as it travels --------------------------------------------------------
	constexpr uint32_t kBlobMagic = 0x53534D49;      // "IMSS"
	// 2 (2026-12-18): the picture travels as a small JPEG and its see-through mask (CdArt::
	// EncodeShare, at most 24 KB) instead of 128 KB of raw pixels; however many layers and
	// images a CD's picture is made of, only that one flat picture is sent.
	constexpr uint8_t kBlobVersion = 2;
	constexpr uint32_t kShareRate = 32000;           // 32 kHz stereo ADPCM: ~32 KB a second of music
	constexpr uint32_t kMaxAudioBytes = 40u << 20;   // ~21 minutes
	constexpr uint32_t kMaxSeconds = 20 * 60;
	constexpr int kArtW = MusicCatalog::kShareArtW, kArtH = MusicCatalog::kShareArtH;
	constexpr size_t kArtBytes = (size_t)kArtW * kArtH * 4;   // as kept on disk (raw), not as sent
	constexpr size_t kArtWireMax = CdArt::kShareMaxBytes;        // as sent: [jpeg size][mask size][jpeg][mask]

#pragma pack(push, 1)
	struct BlobHeader
	{
		uint32_t magic;
		uint8_t version;
		uint8_t channels;
		uint16_t blockPerChannel;
		uint32_t rate;
		uint32_t durationSamples;
		uint32_t audioBytes;
		uint16_t artW, artH;
		char title[64];
	};
#pragma pack(pop)
	static_assert(sizeof(BlobHeader) == 88, "wire format");
	constexpr size_t kMaxBlob = sizeof(BlobHeader) + kMaxAudioBytes + kArtWireMax;

	// ---- Messages (channel kChannel, reliable) ------------------------------------------------
	constexpr uint32_t kMsgMagic = FourCC("OCMS");   // was "IMSM" in 9.0 test builds (see "Wire framing")
	constexpr uint8_t kMsgVersion = 7;   // 7: songs' pictures sent compressed (blob version 2). 6: scene tables, roles in context (room host / match decider), resumable fetches.
	//   // 2: game songs carry a fingerprint of their file; 3: where the song is; 4: how long the match has run;
	                                     // 5: who sends a song's bytes, its source file's fingerprint, roles, request replies
	enum MsgType : uint8_t { Msg_Hello = 1, Msg_Now = 2, Msg_Want = 3, Msg_Chunk = 4, Msg_Suggest = 5, Msg_Cancel = 6,
		Msg_Ready = 7, /* 8: unused (was a "go") */ Msg_Ping = 9, Msg_Pong = 10,
		Msg_CannotPlay = 11,
		Msg_Plan = 12,
		Msg_Opener = 13,
		Msg_Reply = 14,
		Msg_Scene = 15,   // a player's scene table: what plays in place of each game song that plays on its own   // the owner's answer to a request       // before a match: the song it will open on (so both start it at once)         // the decider's next songs, in order (so playlists change together)   // the opponent will never be ready for this song (its file differs): do not wait
		Msg_Astral = 16,   // the astral set the sender's game loads (AstralMsg); only to peers whose Hello has kHelloAstral
		// Game CDs' own pictures (see "Game CDs' pictures" below); only with peers whose Hello has kHelloCdArt.
		Msg_ArtList = 17, Msg_ArtWant = 18, Msg_ArtChunk = 19,
		// Overlay songs (Bang's theme, the Astrals) fetched beside the match's song, on a lane of
		// their own (see "Overlay songs" below); only with peers whose Hello has kHelloOverlay.
		Msg_OvWant = 20, Msg_OvCancel = 21, Msg_OvChunk = 22,
		Msg_Loudness = 40,   // a shared song's loudness beyond its file (see "Loudness beyond the file"); only with kHelloLoudness
		Msg_Caps = 41,       // what else the sender's build does (CapsMsg), beside its Hello
		Msg_Named = 42 };    // a song announced while it was still being made ready: its real hash (NamedMsg); only with kCapEarly
	// NowMsg flags: the song is not playing yet, both sides get ready and start it together.
	constexpr uint8_t kNowPending = 1;
	// NowMsg flags: the decider paused it (Kam 2026-12-15: pausing is shared too). Part of the
	// song's identity bytes, so a pause or a resume is said at once.
	constexpr uint8_t kNowPaused = 2;
	// NowMsg flags: an overlay song (an astral finish, Bang's short theme: slot 5, over the match's
	// song). Each side's game starts its own at the same moment; a listener does not play it
	// itself (it would play twice) - it hears the decider's through the decider's scene songs.
	constexpr uint8_t kNowOverlay = 4;
	// NowMsg flags, bits 3-5 (2026-12-24): the screen the decider's song belongs to (Screen). Both
	// sides change screens on their own, each when its own load is done, and the decider says its
	// new screen's song half a second after it starts plus a one-way trip. Until then a listener
	// that got there first still held the old screen's song as the decider's, and played it over
	// its own new screen: the character select song on the versus screen, the versus jingle or the
	// victory song in the match (EdgeLink 12-23, a streamer in Kam's room 12-23). A build without
	// these bits sends 0 and ignores them (bit tests only), so no protocol change is needed.
	constexpr uint8_t kNowScreenShift = 3, kNowScreenMask = 0x38;
	// NowMsg flags (2026-12-28): the song is still being made ready on the sender's side (decoded,
	// then compressed in order) and is sent as it is made. Its hash is not known until the last
	// block is, so `hash` is an early name for it (Out::temp): the sender serves pieces under it,
	// and says the real hash with Msg_Named once it is made. Only ever sent to builds with
	// kCapEarly (the others are told Kind_Preparing, as before); the same marker in an OpenerMsg is
	// have == kOpenerEarly.
	constexpr uint8_t kNowEarly = 0x40;
	enum Screen : uint8_t
	{
		Screen_Unknown = 0,       // a build that does not say (9.0)
		Screen_Changing = 1,      // its screen changed and the song is still the last screen's
		Screen_Other = 2,         // menus, the room
		Screen_Css = 3,
		Screen_Versus = 4,
		Screen_MatchLoading = 5,  // never followed (the match's first song comes with the opener)
		Screen_Match = 6,
		Screen_Results = 7,       // the victory screen, in the match scene or after it
	};
	// The longest a listener keeps its own screen's song for a decider whose build does not say
	// its screen, when the decider's song was heard of before this side's screen changed.
	constexpr uint32_t kOldScreenHoldFrames = 60 * 5;
	// The longest a song waits for the listeners before the decider starts it anyway.
	constexpr uint32_t kSyncTimeoutFrames = 60 * 10;
	enum Kind : uint8_t { Kind_None = 0, Kind_Game = 1, Kind_Shared = 2, Kind_Preparing = 3 };
	constexpr size_t kChunkData = 1100;

#pragma pack(push, 1)
	// ---- Wire framing (2026-12-20, see Network/Packet.h "WHY TAGS") ----------------------------
	// On the wire a message is named by a four-character tag, not by its MsgType number: a fork
	// that appends a Msg_16 of its own and a build of ours that appends a Msg_16 would otherwise
	// read each other's bytes, the very collision that hit PacketType 12. Inside this file the
	// MsgType numbers stay (they are never sent). A new message: a MsgType AND a tag here.
	struct MsgHead { uint32_t magic; uint32_t tag; uint8_t version; uint8_t reserved; uint16_t len; };
	struct MsgWireTag { uint8_t type; uint32_t tag; };
	constexpr MsgWireTag kMsgWireTags[] = {
		{ Msg_Hello, FourCC("MSHe") }, { Msg_Now, FourCC("MSNo") }, { Msg_Want, FourCC("MSWa") },
		{ Msg_Chunk, FourCC("MSCh") }, { Msg_Suggest, FourCC("MSSu") }, { Msg_Cancel, FourCC("MSCa") },
		{ Msg_Ready, FourCC("MSRe") }, { Msg_Ping, FourCC("MSPi") }, { Msg_Pong, FourCC("MSPo") },
		{ Msg_CannotPlay, FourCC("MSCp") }, { Msg_Plan, FourCC("MSPl") }, { Msg_Opener, FourCC("MSOp") },
		{ Msg_Reply, FourCC("MSRp") }, { Msg_Scene, FourCC("MSSc") }, { Msg_Astral, FourCC("MSAs") },
		{ Msg_ArtList, FourCC("MSAl") }, { Msg_ArtWant, FourCC("MSAw") }, { Msg_ArtChunk, FourCC("MSAc") },
		{ Msg_OvWant, FourCC("MSOw") }, { Msg_OvCancel, FourCC("MSOx") }, { Msg_OvChunk, FourCC("MSOc") },
		{ Msg_Loudness, FourCC("MSLo") }, { Msg_Caps, FourCC("MSFe") }, { Msg_Named, FourCC("MSNm") },
	};
	uint32_t WireTagOf(uint8_t type)
	{
		for (const MsgWireTag& t : kMsgWireTags) if (t.type == type) return t.tag;
		return 0;
	}
	uint8_t MsgTypeOfWireTag(uint32_t tag)   // 0: not a message of ours
	{
		for (const MsgWireTag& t : kMsgWireTags) if (t.tag == tag) return t.type;
		return 0;
	}
	// ---- end of wire framing --------------------------------------------------------------------
	struct HelloMsg { uint8_t flags; uint8_t role; };
	// Hello flags beyond 1 (sharing) and 2 (listening along).
	constexpr uint8_t kHelloOwns = 4;    // owns a party now (decides its match, or hosts the room it is in)
	constexpr uint8_t kHelloBusy = 8;    // in a match (character select to the victory screen)         // 1 sharing, 2 listening along; role: what the sender gives the receiver (Role)
	// Understands Msg_Astral (2026-12-20). Older builds keep the Hello's flags byte as it is and test
	// only the bits they know, and they are never sent Msg_Astral.
	constexpr uint8_t kHelloAstral = 16;
	// Plays Bang's theme and the Astrals per player (each performance is its performer's theme) and
	// understands Msg_OvWant / Msg_OvCancel / Msg_OvChunk (2026-12-20). Without it on both match
	// players, the decider's scene table decides those songs, as before.
	constexpr uint8_t kHelloOverlay = 64;
	// Understands Msg_Loudness (2026-12-20): a shared song's loudness beyond its file.
	constexpr uint8_t kHelloLoudness = 128;
	struct NowMsg
	{
		uint32_t seq;
		uint8_t kind;
		uint8_t flags;
		uint16_t seconds;
		char key[64];                                          // Kind_Game: "ost:<file>"
		uint8_t hash[32];                                      // Kind_Shared
		uint32_t size;
		char title[64];
		uint8_t nextHash[32];                                  // character select: the match's song, to fetch ahead
		uint32_t nextSize;
		char nextTitle[64];
		uint8_t gameHash[16];                                  // Kind_Game: the first half of the SHA-256 of its file
		// Timing, not identity (left out when telling whether the song changed): where the song
		// was on the decider's side when this was sent, and its length; 0 while not playing yet.
		uint32_t posMs;
		uint32_t lengthMs;
		uint32_t matchMs;                                      // 0: not in a match; 1: loading one; else how long it has run, + 2
		// Kind_Shared: who has the song's bytes to send (0: the decider; else the player who asked
		// for it, so it reaches everyone without going through the decider first), and the first
		// half of the SHA-256 of the file it was made from (a listener with the same song plays
		// its own; zeros when not known).
		uint64_t source;
		uint8_t srcPrint[16];
	};
	constexpr size_t kNowIdentity = offsetof(NowMsg, posMs);   // the bytes that say which song
	// The plan: what the decider plays after the song now, in order. Both sides started the song
	// together, so both reach its end together: each moves on to the next by itself, on the
	// same frame, with nothing to wait for (the next songs were fetched and read ahead). A new
	// plan replaces the old one; the song changing any other way leaves it behind (nowSeq).
	struct PlanEntry
	{
		uint8_t kind;          // Kind_Game / Kind_Shared, as in NowMsg
		char key[64];
		uint8_t hash[32];
		uint32_t size;
		char title[48];
		uint8_t gameHash[16];
		uint64_t source;       // as in NowMsg
		uint8_t srcPrint[16];
	};
	constexpr int kPlanMax = 2;   // enough: it is sent again each time the song changes
	enum PlanWhere : uint8_t { Plan_Menus = 1, Plan_Match = 2 };
	// SuggestMsg.kind (2026-12-29): a request for a song still being made on the asker's side, `hash`
	// its early name (kNowEarly): the owner fetches it as it is made and plays it as it arrives,
	// rather than waiting for the asker to finish making it first (~19 s in a Debug build). Only
	// sent to an owner with kCapEarly (a build without it would drop the request: unknown kind).
	constexpr uint8_t kSuggestEarly = 0x80;
	constexpr uint8_t kOpenerEarly = 2;   // OpenerMsg.have: e.hash is an early name (kNowEarly); kCapEarly builds only
	struct OpenerMsg
	{
		uint8_t have;          // 0: nothing to follow (the game's own song, as it is); 1; kOpenerEarly
		PlanEntry e;
		char forGame[64];      // "": the rotation's first song; else the game song ("ost:<file>") it plays as
	};
	struct PlanMsg
	{
		uint32_t nowSeq;       // the song it follows (NowMsg.seq)
		uint8_t where;         // Plan_Menus: the Jukebox's queue; Plan_Match: the match's rotation
		uint8_t count;         // 0: the song now just goes on (repeats)
		PlanEntry e[kPlanMax];
	};
	struct WantMsg { uint8_t hash[32]; uint32_t size; uint32_t offset; };   // offset: resume a fetch cut short
	struct ChunkHead { uint8_t hash[32]; uint32_t offset; uint32_t total; };
	struct SuggestMsg { uint8_t kind; char key[64]; uint8_t hash[32]; uint32_t size; char title[64]; uint8_t srcPrint[16]; uint16_t seconds; };
	enum ReplyResult : uint8_t { Reply_Played = 1, Reply_Queued = 2, Reply_Declined = 3, Reply_NotAllowed = 4, Reply_Slow = 5 };
	struct ReplyMsg { uint8_t result; uint8_t kind; char key[64]; uint8_t hash[32]; };
	struct CancelMsg { uint8_t hash[32]; };
	// A song sent under an early name (kNowEarly) is made: its hash. The early name stays served.
	struct NamedMsg { uint8_t temp[32]; uint8_t hash[32]; uint32_t size; };
	// An overlay song asked for (its own lane: the match's song keeps its own). flags: kOvWantUrgent
	// (send it before the match's song: it plays now, or Bang's head start is missing and the match's
	// song is not arriving), kOvWantUpdate (only the urgency changed: the offset is not moved).
	struct OvWantMsg { uint8_t hash[32]; uint32_t size; uint32_t offset; uint8_t flags; uint8_t reserved[3]; };
	constexpr uint8_t kOvWantUrgent = 1, kOvWantUpdate = 2;
	// The scene table (Kam 2026-12-15): the screens' songs, the jingles, the astrals and Bang's
	// themes are started by each side's own game at the same moment. Following "now playing"
	// cannot cover them; pointing the listener's game at the owner's songs for them does.
	struct SceneEntry
	{
		char target[40];       // the game song ("ost:252_winner")
		uint8_t kind;          // Kind_Game: another game song plays (key); Kind_Shared: a song of theirs (hash)
		char key[40];
		uint8_t hash[32];
		uint32_t size;
		uint8_t srcPrint[16];
		uint8_t gameHash[16];  // Kind_Game: the fingerprint of their file of it
	};
	constexpr int kScenePerPage = 7;
	struct SceneMsg { uint32_t version; uint8_t page, pages, count; SceneEntry e[kScenePerPage]; };
	// Which of the game's three astral sets the sender's game loads into a match (its Astral Heat
	// BGM option): 0 = 603-605, 1 = 600-602, 2 = 606-608, 0xFF = unknown.
	struct AstralMsg { uint8_t set; uint8_t reserved[3]; };
	struct ReadyMsg { uint32_t seq; };
	// Msg_CannotPlay with a reason (2026-12-24). A bare ReadyMsg (9.0, and still for a file that
	// differs) means "my file of that game song differs"; this longer one is sent only to owners
	// whose build reads it (kCapRoomReady: 9.0 takes Msg_CannotPlay only at exactly 4 bytes and
	// drops it), so an owner stops waiting for a listener that will not say ready for another reason.
	struct CannotPlayMsg { uint32_t seq; uint8_t reason; uint8_t reserved[3]; };
	constexpr uint8_t kCannotFileDiffers = 0;   // its file of the game song differs (send ours)
	constexpr uint8_t kCannotOwnSong = 1;       // it plays a song of its own (chose something else)
	constexpr uint8_t kCannotOtherScreen = 2;   // it is on another screen than the song was picked for
	// Capabilities (2026-12-22). The Hello's flags byte is full and older builds take a Hello only
	// at its exact size, so the new ones travel in a message of their own; older builds drop its
	// unknown tag and are treated as before. Read at any length >= 4 (later builds may add).
	struct CapsMsg { uint32_t caps; uint32_t reserved; };
	// Says "ready" for a song the owner waits on in a room too, not only as a match's opponent
	// (the owner waits there only for players with this).
	constexpr uint32_t kCapRoomReady = 1;
	// Asks for a song where it is needed first (the header, then the decider's position on); any
	// build's sender serves that, this only says so in DEBUG.txt.
	constexpr uint32_t kCapRanges = 2;
	// Its game loads the match's first song itself (MusicManager's match loader hook), so that song
	// starts with the round intro rather than after it. A listener loads the decider's opening song
	// the same way only for a decider with this; an older decider starts its own after the intro,
	// over its game's song, and the listener then follows it as before.
	constexpr uint32_t kCapNativeOpener = 4;
	// Takes a song announced while it is still being made ready (kNowEarly, kOpenerEarly,
	// Msg_Named): fetched and played as it is made, rather than seconds later once it is whole
	// (2026-12-28, Kam: "all of our music sharing should be streamed if it doesnt arrive fully in time").
	constexpr uint32_t kCapEarly = 8;
	constexpr uint32_t kCapsMine = kCapRoomReady | kCapRanges | kCapNativeOpener | kCapEarly;
	struct PingMsg { uint32_t ms; };
#pragma pack(pop)

	using Hash = std::array<uint8_t, 32>;

	// ---- Game songs: the same name is not the same song --------------------------------------
	// A game song goes by name (everyone has the game), but a player's game files can differ
	// (edited, another version). So it also carries a fingerprint of the file it plays from, and
	// the listener counts it as the same song only when its own file has the same one. Hashed
	// once per file in the background (a few MB), kept while the file stays the same.
	struct Fingerprint { std::shared_ptr<std::atomic<int>> state; std::shared_ptr<std::array<uint8_t, 16>> hash; unsigned long long stamp = 0; };
	std::map<std::string, Fingerprint> g_prints;
	bool Sha256(const uint8_t* p, size_t n, Hash& out);

	// One worker hashes the files in turn (a whole library at once would read every song in
	// parallel from the disk); known fingerprints are kept on disk (SharedMusic/prints.txt), so a
	// file is read once, not once a session.
	struct PrintJob { std::string path; std::shared_ptr<std::atomic<int>> state; std::shared_ptr<std::array<uint8_t, 16>> hash; };
	std::mutex g_printLock;
	std::deque<PrintJob> g_printJobs;
	bool g_printWorker = false;              // a worker is running (under g_printLock)
	std::atomic<int> g_printsMade{ 0 };      // fingerprints made this session (saved when it changes)
	int g_printsSaved = 0;
	bool g_printsLoaded = false;
	std::string PrintsPath();

	void PrintWorker()
	{
		for (;;)
		{
			PrintJob job;
			{
				std::lock_guard<std::mutex> g(g_printLock);
				if (g_printJobs.empty()) { g_printWorker = false; return; }
				job = g_printJobs.front();
				g_printJobs.pop_front();
			}
			try
			{
				std::ifstream in(utf8_to_utf16(job.path), std::ios::binary | std::ios::ate);
				const std::streamoff n = in ? (std::streamoff)in.tellg() : 0;
				if (n <= 0 || n > (std::streamoff)(200 << 20)) { *job.state = 2; continue; }
				std::vector<uint8_t> bytes((size_t)n);
				in.seekg(0);
				Hash full;
				if (!in.read((char*)bytes.data(), n) || !Sha256(bytes.data(), bytes.size(), full)) { *job.state = 2; continue; }
				memcpy(job.hash->data(), full.data(), 16);
				*job.state = 1;
				++g_printsMade;
			}
			catch (...) { *job.state = 2; }
		}
	}

	// ---- File details for the per-frame scans (2026-12-29) ---------------------------------------
	// The scans over the library and the replacements (SceneOwnerTick, LoudnessOwnerTick,
	// SceneListenerTick, DiskBuildTick) look at files: a song's size and date (its fingerprint,
	// the name of its made-ready copy), whether that copy exists, a converted .pac. Each such look
	// is one small file call, but on the game thread it could take hundreds of ms with the hard
	// disk busy (Steam recording to it, say): 667 ms in one frame of SceneOwnerTick on a test copy
	// (12-29), and a time slice (ScanSlice) cannot cut one call short. So in a scan (FactsScope)
	// they are answered from here: a thread of its own looks at each file asked for and looks at
	// them all again every 2 s, so a file replaced or deleted is seen within about 2 s (the scans
	// looked once a pass, every 0.5-2 s, before); one the mod writes itself (a song made ready,
	// RecordReady) is looked at afresh at once (ForgetFacts). A file not known yet
	// marks the song "waiting" (g_factsMissing): the scan does not use what it found for that
	// song and asks again next frame (FactsWait), so what the scans find is what they found
	// before, a few frames later the first time. Outside a scan nothing changes: the file is
	// looked at there and then, as before.
	// The decider's ticks (what it says it plays, its plan, its match's first song) answer from
	// the table the same way (2026-12-29: each looked at the playing song's file and the coming
	// match's song every 6 frames, 20-90 ms a frame with the disk slow); a message that needs a
	// file not known yet waits a few frames for it (FactsHold). The listener's ticks answer from
	// the table too, but look at a file never asked for before there and then (kFactsLookFirst):
	// what they decide on a song is unchanged, they only stop looking at the same file again.
	struct FileFacts { bool exists = false; WIN32_FILE_ATTRIBUTE_DATA fa = {}; };
	struct FactsEntry { bool known = false, queued = false; uint32_t gen = 0; FileFacts f; ULONGLONG asked = 0; };
	std::mutex g_factsLock;
	std::condition_variable g_factsWake;
	std::unordered_map<std::string, FactsEntry> g_facts;   // by path, as the scans name it (under g_factsLock)
	std::deque<std::string> g_factsQueue;                  // asked for, not looked at yet (under g_factsLock)
	bool g_factsWorker = false;                            // under g_factsLock
	uint32_t g_factsGen = 0;                               // under g_factsLock
	bool g_factsFromCache = false;   // a scan runs (FactsScope); only for the thread that runs it
	DWORD g_factsThread = 0;
	bool g_factsMissing = false;     // the song being looked at needs a file not known yet
	bool g_factsLookFirst = false;   // (FactsScope(kFactsLookFirst)) a file not known yet is looked at now

	bool FactsFromCache() { return g_factsFromCache && GetCurrentThreadId() == g_factsThread; }
	bool FactsMayWait() { return FactsFromCache() && !g_factsLookFirst; }
	constexpr bool kFactsLookFirst = true;
	struct FactsScope
	{
		bool on = true;
		explicit FactsScope(bool lookFirst = false) { g_factsThread = GetCurrentThreadId(); g_factsFromCache = true; g_factsLookFirst = lookFirst; g_factsMissing = false; }
		void End() { if (on) { g_factsFromCache = false; g_factsLookFirst = false; g_factsMissing = false; on = false; } }
		~FactsScope() { End(); }
	};

	FileFacts StatNow(const std::string& path)
	{
		FileFacts f;
		f.exists = GetFileAttributesExW(utf8_to_utf16(path).c_str(), GetFileExInfoStandard, &f.fa) != 0;
		if (!f.exists) f.fa = WIN32_FILE_ATTRIBUTE_DATA();
		return f;
	}

	void FactsWorker()
	{
		std::unique_lock<std::mutex> lock(g_factsLock);
		ULONGLONG lastSweep = GetTickCount64();
		// Looks at one file without the lock held; kept only if nobody forgot it meanwhile.
		auto look = [&lock](const std::string& path) {
			auto it = g_facts.find(path);
			if (it == g_facts.end()) return;
			const uint32_t gen = it->second.gen;
			lock.unlock();
			const FileFacts f = StatNow(path);
			lock.lock();
			it = g_facts.find(path);
			if (it == g_facts.end() || it->second.gen != gen) return;
			it->second.f = f;
			it->second.known = true;
			it->second.queued = false;
		};
		auto drain = [&]() {
			while (!g_factsQueue.empty())
			{
				const std::string path = g_factsQueue.front();
				g_factsQueue.pop_front();
				look(path);
			}
		};
		for (;;)
		{
			drain();
			const ULONGLONG now = GetTickCount64();
			if (now - lastSweep >= 2000)
			{
				lastSweep = now;
				std::vector<std::string> paths;
				for (auto it = g_facts.begin(); it != g_facts.end();)
				{
					if (now - it->second.asked > 60000) it = g_facts.erase(it);   // not asked for in a minute
					else { if (it->second.known) paths.push_back(it->first); ++it; }
				}
				if (paths.empty() && g_factsQueue.empty()) { g_factsWorker = false; return; }
				for (const std::string& path : paths)
				{
					look(path);
					drain();   // a scan waiting for a new one goes first
				}
			}
			g_factsWake.wait_for(lock, std::chrono::milliseconds(200), [] { return !g_factsQueue.empty(); });
		}
	}

	// From the scans' table: true with `out` when known; false when it is not yet (asked for: the
	// answer comes within a few ms, unless the disk is that slow).
	bool CachedFacts(const std::string& path, FileFacts& out)
	{
		std::lock_guard<std::mutex> g(g_factsLock);
		FactsEntry& e = g_facts[path];
		e.asked = GetTickCount64();
		if (e.known) { out = e.f; return true; }
		if (!e.queued)
		{
			e.queued = true;
			e.gen = ++g_factsGen;
			try
			{
				g_factsQueue.push_back(path);
				if (!g_factsWorker)
				{
					std::thread(FactsWorker).detach();
					g_factsWorker = true;
				}
				g_factsWake.notify_one();
			}
			catch (...) { e.queued = false; }
		}
		return false;
	}

	// A file's details: from the table in a scan (false when not known yet: the song waits),
	// else looked at now.
	void StoreFacts(const std::string& path, const FileFacts& f)
	{
		std::lock_guard<std::mutex> g(g_factsLock);
		auto it = g_facts.find(path);
		if (it == g_facts.end() || it->second.known) return;
		it->second.f = f;
		it->second.known = true;
	}
	bool Facts(const std::string& path, FileFacts& out)
	{
		if (!FactsFromCache()) { out = StatNow(path); return true; }
		if (CachedFacts(path, out)) return true;
		if (g_factsLookFirst) { out = StatNow(path); StoreFacts(path, out); return true; }   // (asked for above: kept fresh from now on)
		g_factsMissing = true;
		out = FileFacts();
		return false;
	}
	void AskFacts(const std::string& path) { FileFacts f; if (!path.empty()) CachedFacts(path, f); }

	// A file just written (or deleted) by the mod: looked at afresh the next time a scan asks.
	void ForgetFacts(const std::string& path)
	{
		std::lock_guard<std::mutex> g(g_factsLock);
		g_facts.erase(path);
	}

	// A decider's message whose files are not all known yet (g_factsMissing, in a FactsScope)
	// waits for them a tick (6 frames) at a time, at most 1 s; then it goes out with what is
	// known, as it does while a song's fingerprint is still being made.
	struct FactsHold
	{
		int ticks = 0;
		bool Hold() { if (!g_factsMissing) { ticks = 0; return false; } return ++ticks <= 10; }
	};

	// The whole of a small file (a background thread reads the scans' index files with it).
	std::string ReadWhole(const std::string& path)
	{
		std::ifstream f(utf8_to_utf16(path), std::ios::binary);
		std::ostringstream ss;
		if (f) ss << f.rdbuf();
		return ss.str();
	}
	bool PostFileJob(std::function<void()> job);
	// ---- end of file details for the scans --------------------------------------------------------

	unsigned long long FileStamp(const std::string& path)
	{
		FileFacts f;
		if (!Facts(path, f) || !f.exists) return 0;
		const WIN32_FILE_ATTRIBUTE_DATA& fa = f.fa;
		return ((((unsigned long long)fa.ftLastWriteTime.dwHighDateTime << 32) | fa.ftLastWriteTime.dwLowDateTime) ^ fa.nFileSizeLow) | 1;
	}

	// The fingerprints kept on disk, read once. In a scan the file is read by a background thread
	// (false until it has been: the song waits).
	std::string g_printsText;
	std::atomic<int> g_printsTextState{ 0 };   // 0 not asked, 1 being read, 2 read (g_printsText)
	bool LoadPrints()
	{
		if (g_printsLoaded) return true;
		std::string text;
		if (FactsMayWait())
		{
			if (g_printsTextState == 0)
			{
				g_printsTextState = 1;
				const std::string path = PrintsPath();
				if (!PostFileJob([path]() { g_printsText = ReadWhole(path); g_printsTextState = 2; })) g_printsTextState = 0;
			}
			if (g_printsTextState != 2) { g_factsMissing = true; return false; }
			text.swap(g_printsText);
		}
		else if (g_printsTextState == 1) text = ReadWhole(PrintsPath());   // (the background read's text is dropped)
		else if (g_printsTextState == 2) text.swap(g_printsText);
		else text = ReadWhole(PrintsPath());
		g_printsLoaded = true;
		std::istringstream f(text);
		std::string line;
		while (f && std::getline(f, line))
		{
			if (!line.empty() && line.back() == '\r') line.pop_back();
			const size_t a = line.find('|'), b = a == std::string::npos ? a : line.find('|', a + 1);
			if (b == std::string::npos || b - a - 1 != 32) continue;
			Fingerprint fp;
			fp.stamp = _strtoui64(line.substr(0, a).c_str(), nullptr, 10);
			fp.state = std::make_shared<std::atomic<int>>(1);
			fp.hash = std::make_shared<std::array<uint8_t, 16>>();
			bool ok = fp.stamp != 0;
			for (int i = 0; ok && i < 16; ++i)
			{
				auto v = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
				const int hi = v(line[a + 1 + i * 2]), lo = v(line[a + 2 + i * 2]);
				ok = hi >= 0 && lo >= 0;
				(*fp.hash)[i] = (uint8_t)(hi * 16 + lo);
			}
			if (ok) g_prints[line.substr(b + 1)] = fp;
		}
		return true;
	}

	std::string Hex(const uint8_t* h, size_t n);

	void SavePrints()
	{
		g_printsSaved = g_printsMade;
		const std::string path = PrintsPath(), tmp = path + ".tmp";
		{
			std::ofstream f(utf8_to_utf16(tmp), std::ios::binary | std::ios::trunc);
			if (!f) return;
			for (const auto& kv : g_prints)
				if (*kv.second.state == 1)
					f << kv.second.stamp << "|" << Hex(kv.second.hash->data(), 16) << "|" << kv.first << "\n";
		}
		MoveFileExW(utf8_to_utf16(tmp).c_str(), utf8_to_utf16(path).c_str(), MOVEFILE_REPLACE_EXISTING);
	}

	// True with `out` once known; false while it is being made (or the file cannot be read).
	bool GameFingerprint(const std::string& path, uint8_t out[16])
	{
		if (path.empty() || !LoadPrints()) return false;
		const unsigned long long stamp = FileStamp(path);
		if (!stamp) return false;
		auto it = g_prints.find(path);
		if (it != g_prints.end() && it->second.stamp == stamp)
		{
			if (*it->second.state != 1) return false;
			memcpy(out, it->second.hash->data(), 16);
			return true;
		}
		Fingerprint f;
		f.state = std::make_shared<std::atomic<int>>(0);
		f.hash = std::make_shared<std::array<uint8_t, 16>>();
		f.stamp = stamp;
		g_prints[path] = f;
		try
		{
			std::lock_guard<std::mutex> g(g_printLock);
			g_printJobs.push_back({ path, f.state, f.hash });
			if (!g_printWorker)
			{
				g_printWorker = true;
				std::thread(PrintWorker).detach();
			}
		}
		catch (...) { *f.state = 2; }
		return false;
	}

	// This side's own songs by the fingerprint of their file (made in the background while
	// online), so a song someone shares that is here already is played from here.
	std::string OwnKeyForPrint(const uint8_t print[16])
	{
		for (const JukeboxLibrary::Cd& cd : JukeboxLibrary::Cds())
		{
			if (!cd.mine || !cd.exists) continue;
			auto it = g_prints.find(cd.path);
			if (it != g_prints.end() && *it->second.state == 1 && memcmp(it->second.hash->data(), print, 16) == 0)
				return cd.key;
		}
		return "";
	}

	bool g_ownIndexAsked = false;
	bool g_ownIndexWaiting = false;   // some songs' files not looked at yet: IndexOwnSongs again

	// The library's fingerprints are all known (made, or failed): only then can "is this song
	// here already" be answered, so fetching for the scene table waits for it.
	bool OwnIndexDone()
	{
		if (!g_ownIndexAsked || g_ownIndexWaiting) return false;
		std::lock_guard<std::mutex> g(g_printLock);
		return g_printJobs.empty() && !g_printWorker;
	}

	// Each song's file is looked at in the background (FactsScope), not all in one frame: false
	// while some are not known yet (called again until it is true).
	bool IndexOwnSongs()
	{
		g_ownIndexAsked = true;
		FactsScope facts;
		uint8_t dummy[16];
		for (const JukeboxLibrary::Cd& cd : JukeboxLibrary::Cds())
			if (cd.mine && cd.exists) GameFingerprint(cd.path, dummy);
		g_ownIndexWaiting = g_factsMissing;
		return !g_ownIndexWaiting;
	}

	bool Known(const uint8_t h[16])
	{
		for (int i = 0; i < 16; ++i) if (h[i]) return true;
		return false;
	}

	std::string g_gameMismatch;   // listening: the decider's game song, a different file here

	double NowMs()
	{
		static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
		LARGE_INTEGER c;
		QueryPerformanceCounter(&c);
		return c.QuadPart * 1000.0 / f.QuadPart;
	}

	std::string Hex(const uint8_t* h, size_t n = 32)
	{
		static const char* d = "0123456789abcdef";
		std::string s;
		for (size_t i = 0; i < n; ++i) { s += d[h[i] >> 4]; s += d[h[i] & 15]; }
		return s;
	}

	bool Unhex(const std::string& s, Hash& out)
	{
		if (s.size() != 64) return false;
		auto v = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
		for (size_t i = 0; i < 32; ++i)
		{
			const int a = v(s[i * 2]), b = v(s[i * 2 + 1]);
			if (a < 0 || b < 0) return false;
			out[i] = (uint8_t)(a * 16 + b);
		}
		return true;
	}

	bool Sha256(const uint8_t* p, size_t n, Hash& out)
	{
		BCRYPT_ALG_HANDLE alg = nullptr;
		BCRYPT_HASH_HANDLE h = nullptr;
		bool ok = false;
		if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0)
		{
			if (BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0)
			{
				ok = BCryptHashData(h, (PUCHAR)p, (ULONG)n, 0) == 0 && BCryptFinishHash(h, out.data(), 32, 0) == 0;
				BCryptDestroyHash(h);
			}
			BCryptCloseAlgorithmProvider(alg, 0);
		}
		return ok;
	}

	// Printable UTF-8 only: control characters, invalid sequences and the characters a file
	// system or a format string cares about are dropped. At most 63 bytes, whole characters.
	std::string CleanTitle(const char* raw, size_t cap)
	{
		std::string in(raw, strnlen(raw, cap));
		std::string out;
		for (size_t i = 0; i < in.size();)
		{
			const unsigned char c = (unsigned char)in[i];
			size_t n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
			bool ok = n > 0 && i + n <= in.size();
			for (size_t k = 1; ok && k < n; ++k) ok = ((unsigned char)in[i + k] >> 6) == 2;
			if (!ok) { ++i; continue; }
			if (n == 1 && (c < 0x20 || c == 0x7F || c == '%' || c == '|' || c == '\\' || c == '/')) { ++i; continue; }
			if (out.size() + n > 63) break;
			out.append(in, i, n);
			i += n;
		}
		while (!out.empty() && out.back() == ' ') out.pop_back();
		return out.empty() ? std::string("Shared song") : out;
	}

	void PutString(char* dst, size_t cap, const std::string& s)
	{
		memset(dst, 0, cap);
		memcpy(dst, s.data(), (std::min)(s.size(), cap - 1));
	}

	// ---- Paths ---------------------------------------------------------------------------------
	std::string ShortId(const std::string& hash) { return hash.substr(0, 32); }
	std::string DirRel() { return "BBCF_IM/SharedMusic"; }
	std::string ArtPath(const std::string& hash) { return GamePath(DirRel() + "/" + ShortId(hash) + ".art"); }
	// The picture as it was sent (to send it on byte for byte: the song's hash covers it).
	std::string ArtWirePath(const std::string& hash) { return GamePath(DirRel() + "/" + ShortId(hash) + ".artz"); }
	std::string IndexPath() { return GamePath(DirRel() + "/index.txt"); }
	std::string SettingsPath() { return GamePath("BBCF_IM/MusicSharing.ini"); }
	std::string PrintsPath() { return GamePath(DirRel() + "/prints.txt"); }

	// ---- State ---------------------------------------------------------------------------------
	struct Entry : Song
	{
		uint32_t rate = 0, channels = 0, duration = 0, audioBytes = 0;
		bool streaming = false;   // still arriving: playing from what is here (not saved, not passed on)
		bool nameMerged = false;  // read from a line an older build may have merged (RepairNames)
	};
	std::vector<Entry> g_entries;
	std::vector<Song> g_songs;       // what Songs() hands out (g_entries without the format)
	int g_revision = 0;
	bool g_loaded = false;
	bool g_share = true, g_listen = true;
	std::vector<Player> g_blocked;
	std::vector<RoleEntry> g_roles;   // what this side gives others when it owns the party
	std::string g_message;
	uint32_t g_frame = 0;
	std::string g_selfTestPlay;   // the self test's song, played once the library has it
	std::shared_ptr<std::vector<uint8_t>> g_selfFeed;   // the self test's song arriving
	bool g_selfFeedPlayed = false;
	size_t g_selfFeedAt = 0;          // where its next piece comes from
	double g_selfJoinAt = -1.0;       // where it plays from (as if the decider were that far in)

	void SaveSettings()
	{
		std::ofstream f(utf8_to_utf16(SettingsPath()), std::ios::binary | std::ios::trunc);
		if (!f) return;
		f << "[Blocked]\n";   // (the two switches are in settings.ini since 12-15)
		for (const Player& p : g_blocked) f << "Block=" << p.id << "|" << p.name << "\n";
		f << "\n[Roles]\n";
		for (const RoleEntry& r : g_roles)
			f << (r.role == Role::Dj ? "Dj=" : r.role == Role::ListenOnly ? "ListenOnly=" : "Listener=") << r.id << "|" << r.name << "\n";
	}

	void SaveIndex()
	{
		CreateDirectoryW(utf8_to_utf16(GamePath(DirRel())).c_str(), nullptr);
		std::ofstream f(utf8_to_utf16(IndexPath()), std::ios::binary | std::ios::trunc);
		if (!f) return;
		for (const Entry& e : g_entries)
			if (!e.streaming)
			f << e.hash << "|" << e.rate << "|" << e.channels << "|" << e.duration << "|" << e.audioBytes << "|" << (e.art ? 1 : 0)
			  << "|" << e.fromId << "|" << MusicShareIndex::EncodeField(e.fromName) << "|" << e.title << "\n";   // a name may hold '|'
	}

	void Publish()
	{
		g_songs.assign(g_entries.begin(), g_entries.end());
		++g_revision;
	}

	void LoadAll()
	{
		if (g_loaded) return;
		g_loaded = true;
		g_share = Settings::settingsIni.musicShareOn;
		g_listen = Settings::settingsIni.musicListenAlong;
		std::ifstream s(utf8_to_utf16(SettingsPath()), std::ios::binary);
		std::string line;
		while (s && std::getline(s, line))
		{
			if (!line.empty() && line.back() == '\r') line.pop_back();
			// Before 12-15 the two switches lived here; settings.ini has them now (moved once:
			// an "off" here wins over the setting's default "on").
			if (line.rfind("Share=", 0) == 0 && line.substr(6) == "0" && Settings::settingsIni.musicShareOn)
			{ Settings::settingsIni.musicShareOn = false; Settings::changeSetting("MusicShareOn", "0"); }
			else if (line.rfind("Listen=", 0) == 0 && line.substr(7) == "0" && Settings::settingsIni.musicListenAlong)
			{ Settings::settingsIni.musicListenAlong = false; Settings::changeSetting("MusicListenAlong", "0"); }
			else if (line.rfind("Block=", 0) == 0)
			{
				const size_t bar = line.find('|', 6);
				Player p;
				p.id = _strtoui64(line.substr(6, bar == std::string::npos ? std::string::npos : bar - 6).c_str(), nullptr, 10);
				p.name = bar == std::string::npos ? std::string() : line.substr(bar + 1);
				if (p.id) g_blocked.push_back(p);
			}
			else if (line.rfind("Dj=", 0) == 0 || line.rfind("ListenOnly=", 0) == 0 || line.rfind("Listener=", 0) == 0)
			{
				const size_t eq = line.find('=');
				const size_t bar = line.find('|', eq + 1);
				RoleEntry r;
				r.id = _strtoui64(line.substr(eq + 1, bar == std::string::npos ? std::string::npos : bar - eq - 1).c_str(), nullptr, 10);
				r.name = bar == std::string::npos ? std::string() : line.substr(bar + 1);
				r.role = line[0] == 'D' ? Role::Dj : line.rfind("ListenOnly=", 0) == 0 ? Role::ListenOnly : Role::Listener;
				if (r.id) g_roles.push_back(r);
			}
		}
		std::ifstream f(utf8_to_utf16(IndexPath()), std::ios::binary);
		while (f && std::getline(f, line))
		{
			if (!line.empty() && line.back() == '\r') line.pop_back();
			// The name is the field before the LAST '|' (MusicShareIndex.h): a name holding '|'.
			MusicShareIndex::Line split;
			if (!MusicShareIndex::Split(line, split)) continue;
			const std::vector<std::string>& parts = split.fixed;
			Entry e;
			Hash h;
			if (!Unhex(parts[0], h)) continue;
			e.hash = parts[0];
			e.rate = (uint32_t)std::atoi(parts[1].c_str());
			e.channels = (uint32_t)std::atoi(parts[2].c_str());
			e.duration = (uint32_t)std::strtoul(parts[3].c_str(), nullptr, 10);
			e.audioBytes = (uint32_t)std::strtoul(parts[4].c_str(), nullptr, 10);
			e.art = parts[5] == "1";
			e.fromId = _strtoui64(parts[6].c_str(), nullptr, 10);
			e.fromName = split.fromName;
			e.title = CleanTitle(split.title.c_str(), split.title.size());
			e.nameMerged = split.maybeMerged;   // maybe cut at its own '|' by an older build
			e.seconds = e.rate ? (int)(e.duration / e.rate) : 0;
			if (GetFileAttributesW(utf8_to_utf16(PacPath(e.hash)).c_str()) != INVALID_FILE_ATTRIBUTES)
				g_entries.push_back(e);
		}
		Publish();
	}

	// Songs whose sender's name an older build cut at its own '|' (MusicShareIndex.h), put
	// right once the real name is known: from a player in the room, or from Steam (asked once
	// per sender; Steam knows the names of players met lately and fetches the others). Tried
	// every few seconds while any is left; the index is saved when one was repaired.
	std::set<uint64_t> g_nameAsked;
	void RepairNames(const std::map<uint64_t, std::string>& known)
	{
		bool any = false, changed = false;
		for (Entry& e : g_entries)
		{
			if (!e.nameMerged) continue;
			any = true;
			std::string real;
			auto k = known.find(e.fromId);
			if (k != known.end()) real = k->second;
			if (real.find('|') == std::string::npos && e.fromId && g_interfaces.pSteamFriendsWrapper && !TestLink::Active())
			{
				const char* persona = g_interfaces.pSteamFriendsWrapper->GetFriendPersonaName(CSteamID(e.fromId));
				if (persona && strchr(persona, '|')) real = persona;
				else if (g_nameAsked.insert(e.fromId).second)
					g_interfaces.pSteamFriendsWrapper->RequestUserInformation(CSteamID(e.fromId), true);
			}
			if (real.find('|') == std::string::npos) continue;
			std::string name = e.fromName, title = e.title;
			if (!MusicShareIndex::RepairMerged(name, title, real)) continue;
			LOG(1, "[MusicShare] kept song's sender name put right: \"%s\" from %s (was \"%s\" from %s)\n",
				title.c_str(), name.c_str(), e.title.c_str(), e.fromName.c_str());
			e.fromName = name;
			e.title = CleanTitle(title.c_str(), title.size());
			e.nameMerged = false;
			changed = true;
		}
		if (changed) { SaveIndex(); Publish(); }
		if (!any) g_nameAsked.clear();
	}
	bool AnyNameMerged()
	{
		for (const Entry& e : g_entries) if (e.nameMerged) return true;
		return false;
	}

	const Entry* FindEntry(const std::string& hash)
	{
		for (const Entry& e : g_entries) if (e.hash == hash) return &e;
		return nullptr;
	}

	// ---- Early names (2026-12-28) -----------------------------------------------------------------
	// A song the sender is still making is sent under an early name (kNowEarly); once it is made
	// the sender says its real hash (Msg_Named), and once it is all here this side works it out
	// too. Here it is kept under the early name while it may still play (the name it plays by),
	// then renamed to its real hash (PromoteTick), so the cache stays addressed by content.
	std::set<std::string> g_earlyNames;          // hashes said to be early names
	std::map<std::string, std::string> g_named;  // early name -> real hash
	std::string OtherName(const std::string& hex)
	{
		auto it = g_named.find(hex);
		if (it != g_named.end()) return it->second;
		for (const auto& kv : g_named) if (kv.second == hex) return kv.first;
		return "";
	}
	bool SameSong(const std::string& a, const std::string& b) { return a == b || (!a.empty() && OtherName(a) == b); }
	// The name a song is kept under here, by either of its names ("" when it is not here).
	std::string LocalHex(const std::string& hex)
	{
		if (FindEntry(hex)) return hex;
		const std::string other = OtherName(hex);
		return !other.empty() && FindEntry(other) ? other : std::string();
	}
	void NoteEarlyName(const uint8_t* hash)
	{
		g_earlyNames.insert(Hex(hash));
		while (g_earlyNames.size() > 64) g_earlyNames.erase(g_earlyNames.begin());
	}

	// The size of a kept song's picture as it was sent, 0 when there is none (a song kept by a
	// build before blob version 2).
	size_t ArtWireSize(const std::string& hash)
	{
		FileFacts f;
		if (!Facts(ArtWirePath(hash), f) || !f.exists || f.fa.nFileSizeHigh) return 0;
		const WIN32_FILE_ATTRIBUTE_DATA& fa = f.fa;
		return fa.nFileSizeLow >= 8 && fa.nFileSizeLow <= kArtWireMax ? fa.nFileSizeLow : 0;
	}

	// ---- Checking what arrived ---------------------------------------------------------------
	// Everything a received song must be. On success `h` is its header (title cleaned) and the
	// ADPCM block headers in `blob` are valid.
	bool Validate(std::vector<uint8_t>& blob, BlobHeader& h, std::string& why)
	{
		if (blob.size() < sizeof(BlobHeader) || blob.size() > kMaxBlob) { why = "wrong size"; return false; }
		memcpy(&h, blob.data(), sizeof(h));
		if (h.magic != kBlobMagic || h.version != kBlobVersion) { why = "not a shared song"; return false; }
		if (h.channels != 1 && h.channels != 2) { why = "channels"; return false; }
		if (h.blockPerChannel != Adpcm::kBlockPerChannel) { why = "block size"; return false; }
		if (h.rate != 22050 && h.rate != 32000 && h.rate != 44100 && h.rate != 48000) { why = "sample rate"; return false; }
		const uint32_t block = Adpcm::kBlockPerChannel * h.channels;
		if (h.audioBytes == 0 || h.audioBytes > kMaxAudioBytes || h.audioBytes % block != 0) { why = "audio size"; return false; }
		const uint64_t blocks = h.audioBytes / block, spb = Adpcm::SamplesPerBlock(Adpcm::kBlockPerChannel);
		if (h.durationSamples == 0 || h.durationSamples > blocks * spb || h.durationSamples <= (blocks - 1) * spb) { why = "length"; return false; }
		if (h.durationSamples / h.rate > kMaxSeconds) { why = "too long"; return false; }
		const bool art = h.artW != 0 || h.artH != 0;
		if (art && (h.artW != kArtW || h.artH != kArtH)) { why = "picture size"; return false; }
		if (blob.size() < sizeof(BlobHeader) + (size_t)h.audioBytes) { why = "sizes do not add up"; return false; }
		const size_t artBytes = blob.size() - sizeof(BlobHeader) - (size_t)h.audioBytes;
		if (art ? (artBytes < 8 || artBytes > kArtWireMax) : artBytes != 0) { why = "sizes do not add up"; return false; }
		if (art)
		{
			uint32_t jl = 0, ml = 0;
			memcpy(&jl, blob.data() + sizeof(BlobHeader) + h.audioBytes, 4);
			memcpy(&ml, blob.data() + sizeof(BlobHeader) + h.audioBytes + 4, 4);
			if ((size_t)jl + ml + 8 != artBytes) { why = "picture sizes do not add up"; return false; }
		}
		const std::string title = CleanTitle(h.title, sizeof(h.title));
		PutString(h.title, sizeof(h.title), title);
		Adpcm::Sanitize(blob.data() + sizeof(BlobHeader), h.audioBytes, h.channels);
		return true;
	}

	// Writes a checked song into the cache (any thread). False with `why` on failure.
	bool Store(const std::string& hash, std::vector<uint8_t>& blob, Entry& out, std::string& why)
	{
		BlobHeader h;
		if (!Validate(blob, h, why))
			return false;
		CreateDirectoryW(utf8_to_utf16(GamePath(DirRel())).c_str(), nullptr);
		CreateDirectoryW(utf8_to_utf16(GamePath("data/Sound/BGM/BBCFIM_Shared")).c_str(), nullptr);
		std::vector<unsigned char> audio(blob.begin() + sizeof(BlobHeader), blob.begin() + sizeof(BlobHeader) + h.audioBytes);
		std::string err;
		if (!WriteAdpcmPac(PacPath(hash), "shr_" + hash.substr(0, 24), audio, h.rate, h.channels, h.durationSamples, &err))
		{
			why = err;
			return false;
		}
		// The picture: decoded once for drawing (.art, raw), and kept as it came to pass on (.artz).
		// One that does not decode is left out; the song stays.
		bool art = false;
		if (h.artW != 0)
		{
			const unsigned char* wire = blob.data() + sizeof(BlobHeader) + h.audioBytes;
			const size_t wireBytes = blob.size() - sizeof(BlobHeader) - h.audioBytes;
			std::vector<unsigned int> px;
			if (CdArt::DecodeShare(wire, wireBytes, kArtW, kArtH, px))
			{
				std::ofstream a(utf8_to_utf16(ArtPath(hash)), std::ios::binary | std::ios::trunc);
				a.write((const char*)px.data(), kArtBytes);
				std::ofstream z(utf8_to_utf16(ArtWirePath(hash)), std::ios::binary | std::ios::trunc);
				z.write((const char*)wire, wireBytes);
				art = a.good() && z.good();
			}
			else
				LOG(1, "[MusicShare] %s: its picture could not be read, kept without it\n", h.title);
		}
		out.hash = hash;
		out.title = h.title;
		out.rate = h.rate;
		out.channels = h.channels;
		out.duration = h.durationSamples;
		out.audioBytes = h.audioBytes;
		out.art = art;
		out.seconds = (int)(h.durationSamples / h.rate);
		return true;
	}

	// ---- Making a song ready to send (the sender's side) --------------------------------------
	struct Out
	{
		// 0 building, 1 ready, 2 failed; 3 being made, sendable as it is (2026-12-28): the header
		// and the picture are in `blob` (sized for the whole song, never resized after), the audio
		// up to `avail`, made in order. Its hash is not known yet: it goes by `temp`.
		std::atomic<int> state{ 0 };
		std::atomic<size_t> avail{ 0 };   // state 3: blob bytes [0, avail) are made
		size_t artStart = 0;              // state 3: the picture's bytes, from here to the end, are made
		Hash temp{};                      // the early name (state 3, and served under it after)
		bool hasTemp = false;
		bool toldEarly = false;           // announced under it (Msg_Named is owed once it is made)
		bool named = false;               // Msg_Named sent
		double askedMs = 0.0;             // when it was asked for (the logs)
		Hash hash{};
		std::string hex;
		std::vector<uint8_t> blob;
		std::string title;
		int seconds = 0;
		uint32_t lastUsed = 0;
		bool pinned = false;   // a request of ours: kept, and sent to whoever asks even with sharing off
	};
	std::map<std::string, std::shared_ptr<Out>> g_outbox;   // CD key -> its blob

	// A blob from a received song kept in the cache (passing it on).
	bool BlobFromCache(const std::string& hash, std::vector<uint8_t>& blob)
	{
		const Entry* e = FindEntry(hash);
		if (!e || e->streaming) return false;
		HANDLE f = CreateFileW(utf8_to_utf16(PacPath(hash)).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
		if (f == INVALID_HANDLE_VALUE) return false;
		LARGE_INTEGER size = {};
		GetFileSizeEx(f, &size);
		bool ok = size.QuadPart >= (LONGLONG)e->audioBytes;
		BlobHeader h = {};
		h.magic = kBlobMagic; h.version = kBlobVersion; h.channels = (uint8_t)e->channels; h.blockPerChannel = Adpcm::kBlockPerChannel;
		h.rate = e->rate; h.durationSamples = e->duration; h.audioBytes = e->audioBytes;
		PutString(h.title, sizeof(h.title), e->title);
		std::vector<uint8_t> art;
		if (e->art)
		{
			// As it came (the hash covers it). A song kept by an older build has none: it
			// cannot be passed on as the same song.
			const size_t wire = ArtWireSize(hash);
			std::ifstream a(utf8_to_utf16(ArtWirePath(hash)), std::ios::binary);
			art.resize(wire);
			if (!wire || !a.read((char*)art.data(), wire)) { CloseHandle(f); return false; }
			h.artW = kArtW; h.artH = kArtH;
		}
		if (ok)
		{
			blob.resize(sizeof(h) + e->audioBytes + art.size());
			memcpy(blob.data(), &h, sizeof(h));
			LARGE_INTEGER at; at.QuadPart = size.QuadPart - e->audioBytes;   // the audio is the file's tail
			DWORD read = 0;
			ok = SetFilePointerEx(f, at, nullptr, FILE_BEGIN) && ReadFile(f, blob.data() + sizeof(h), e->audioBytes, &read, nullptr) && read == e->audioBytes;
			if (!art.empty()) memcpy(blob.data() + sizeof(h) + e->audioBytes, art.data(), art.size());
		}
		CloseHandle(f);
		return ok;
	}

	// Builds what is sent for one of this side's CDs (a background thread).
	// Songs of ours made ready to send are kept on disk (BBCF_IM/SharedMusic/out), named by what
	// they were made from (the CD, its file's size and date, its volume and picture), so a song is
	// only ever decoded and compressed once: the next time it is ready at once.
	// A CD's own picture, as handed to the thread that makes a song ready.
	struct ArtArg { bool has = false; CdArt::Design design; };
	ArtArg ArtFor(const std::string& key) { ArtArg a; a.has = JukeboxLibrary::ArtOf(key, a.design); return a; }

	std::string OutCachePath(const std::string& key, const std::string& path, float gainDb, const ArtArg& art)
	{
		FileFacts source;
		Facts(path, source);   // (zeros when it cannot be looked at, as before)
		const WIN32_FILE_ATTRIBUTE_DATA& fa = source.fa;
		// The key is not in the fixed buffer: a "file:" key is a whole path, and a long one (Japanese
		// names are 3 bytes a character) overflowed 256 bytes, which sprintf_s ends with a fast fail.
		char stamp[96];
		_snprintf_s(stamp, _TRUNCATE, "|%lu|%lu|%lu|%.2f|", fa.nFileSizeLow, fa.ftLastWriteTime.dwLowDateTime,
			fa.ftLastWriteTime.dwHighDateTime, gainDb);
		std::string sig = key + stamp;
		if (art.has)
		{
			sig += art.design.Serialize();
			for (const std::string& image : art.design.Images())
			{
				FileFacts picture;
				Facts(image, picture);
				sig += "|" + std::to_string(picture.fa.ftLastWriteTime.dwLowDateTime);
			}
		}
		sig += "|v3";
		uint64_t h = 1469598103934665603ull;
		for (const char* c = sig.c_str(); *c; ++c) h = (h ^ (uint8_t)*c) * 1099511628211ull;
		char name[64];
		sprintf_s(name, "%016llx.out", (unsigned long long)h);
		return GamePath(DirRel() + "/out/" + name);
	}

	bool ReadOutCache(const std::string& file, std::vector<uint8_t>& blob)
	{
		std::ifstream f(utf8_to_utf16(file), std::ios::binary | std::ios::ate);
		if (!f) return false;
		const std::streamoff n = f.tellg();
		if (n < (std::streamoff)sizeof(BlobHeader) || n > (std::streamoff)kMaxBlob) return false;
		blob.resize((size_t)n);
		f.seekg(0);
		if (!f.read((char*)blob.data(), n)) return false;
		BlobHeader h;
		std::string why;
		return Validate(blob, h, why);
	}

	void WriteOutCache(const std::string& file, const std::vector<uint8_t>& blob)
	{
		const std::string dir = GamePath(DirRel() + "/out");
		CreateDirectoryW(utf8_to_utf16(GamePath(DirRel())).c_str(), nullptr);
		CreateDirectoryW(utf8_to_utf16(dir).c_str(), nullptr);
		// At most 16 kept (~10 MB each): the oldest goes.
		WIN32_FIND_DATAW fd;
		std::vector<std::pair<unsigned long long, std::wstring>> files;
		HANDLE h = FindFirstFileW(utf8_to_utf16(dir + "/*.out").c_str(), &fd);
		if (h != INVALID_HANDLE_VALUE)
		{
			do files.push_back({ ((unsigned long long)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime, fd.cFileName });
			while (FindNextFileW(h, &fd));
			FindClose(h);
		}
		std::sort(files.begin(), files.end());
		for (size_t i = 0; i + 47 < files.size(); ++i)   // 48 kept (a scene table can name a dozen songs)
			DeleteFileW((utf8_to_utf16(dir) + L"\\" + files[i].second).c_str());
		const std::string tmp = file + ".tmp";
		{
			std::ofstream o(utf8_to_utf16(tmp), std::ios::binary | std::ios::trunc);
			if (!o.write((const char*)blob.data(), blob.size())) return;
		}
		MoveFileExW(utf8_to_utf16(tmp).c_str(), utf8_to_utf16(file).c_str(), MOVEFILE_REPLACE_EXISTING);
	}

	// What each song made ready to send is (its hash and size), by its file in the out cache: a
	// scene table names a dozen songs, which are not all kept in memory; one is read from disk
	// when someone asks for it. SharedMusic/out/ready.txt.
	struct ReadyInfo { std::string hex; uint32_t size = 0; int seconds = 0; };
	std::mutex g_readyLock;
	std::map<std::string, ReadyInfo> g_ready;   // out-cache file name -> what is in it
	bool g_readyLoaded = false;
	std::atomic<bool> g_readyRead{ false };   // g_ready is filled from the file (a scan waits until then)

	std::string ReadyIndexPath() { return GamePath(DirRel() + "/out/ready.txt"); }

	void LoadReady()
	{
		std::lock_guard<std::mutex> g(g_readyLock);
		if (g_readyLoaded) return;
		g_readyLoaded = true;
		struct Read { ~Read() { g_readyRead = true; } } read;
		std::ifstream f(utf8_to_utf16(ReadyIndexPath()));
		std::string line;
		while (std::getline(f, line))
		{
			const size_t a = line.find('|'), b = a == std::string::npos ? a : line.find('|', a + 1), c = b == std::string::npos ? b : line.find('|', b + 1);
			if (c == std::string::npos) continue;
			ReadyInfo r;
			r.hex = line.substr(a + 1, b - a - 1);
			r.size = (uint32_t)std::strtoul(line.substr(b + 1, c - b - 1).c_str(), nullptr, 10);
			r.seconds = std::atoi(line.substr(c + 1).c_str());
			if (r.hex.size() == 64) g_ready[line.substr(0, a)] = r;
		}
	}

	void RecordReady(const std::string& cacheFile, const std::string& hex, uint32_t size, int seconds)
	{
		ForgetFacts(cacheFile);   // written just now: a scan looks at it afresh
		LoadReady();
		std::lock_guard<std::mutex> g(g_readyLock);
		const size_t slash = cacheFile.find_last_of("\\/");
		const std::string name = slash == std::string::npos ? cacheFile : cacheFile.substr(slash + 1);
		auto it = g_ready.find(name);
		if (it != g_ready.end() && it->second.hex == hex) return;
		g_ready[name] = { hex, size, seconds };
		std::ofstream f(utf8_to_utf16(ReadyIndexPath()), std::ios::trunc);
		for (const auto& kv : g_ready) f << kv.first << "|" << kv.second.hex << "|" << kv.second.size << "|" << kv.second.seconds << "\n";
	}

	// Bytes of a song of ours that can go from `off` on now (0: none yet, or none left).
	size_t SendableFrom(const Out& o, size_t off)
	{
		const int st = o.state;
		if (st == 1) return off < o.blob.size() ? o.blob.size() - off : 0;
		if (st != 3) return 0;
		const size_t avail = o.avail.load(std::memory_order_acquire);
		if (off < avail) return avail - off;
		if (off >= o.artStart && off < o.blob.size()) return o.blob.size() - off;
		return 0;
	}
	bool Sendable(const Out& o) { return o.state == 1 || o.state == 3; }
	bool Building(const Out& o) { return o.state == 0 || o.state == 3; }
	// The name a song goes by on the wire: its hash, or its early name while it is made.
	// Still told by its early name: being made, or made and its hash not said yet (Msg_Named goes
	// first: a listener told the hash before it knows it is the same song would fetch it again).
	bool TellEarly(const Out& o)
	{
		const int st = o.state;   // first: the build thread sets temp before state 3
		return (st == 3 || (st == 1 && o.toldEarly && !o.named)) && o.hasTemp;
	}
	bool OutIs(const Out& o, const Hash& h) { return (o.state == 1 && o.hash == h) || ((o.state == 1 || o.state == 3) && o.hasTemp && o.temp == h); }

	void BuildOut(std::shared_ptr<Out> out, std::string key, std::string path, std::string title, float gainDb, ArtArg picture)
	{
		try
		{
			std::vector<uint8_t> blob;
			const std::string cacheFile = key.rfind("shared:", 0) == 0 ? std::string() : OutCachePath(key, path, gainDb, picture);
			if (!cacheFile.empty() && ReadOutCache(cacheFile, blob))
			{
				LOG(1, "[MusicShare] %s: made ready before, read from disk\n", title.c_str());
			}
			else if (key.rfind("shared:", 0) == 0)
			{
				if (!BlobFromCache(key.substr(7), blob)) { out->state = 2; return; }
			}
			else
			{
				// Made here for the first time: decoded whole (its length gives the song's size),
				// then compressed block by block, in order, straight into the blob, which can be
				// sent as it is made (state 3; 2026-12-28: a 212 s song took 9.6 s to compress in a
				// Debug build, after 3.6 s of decoding, and the opponent of a ranked match, told of
				// it 13 s before, heard the game's song first).
				const double t0 = NowMs();
				std::vector<unsigned char> pcm;
				std::string err;
				if (!AudioDecode::DecodeFile(path, kShareRate, 2, pcm, &err))
				{
					LOG(1, "[MusicShare] cannot share %s: %s\n", title.c_str(), err.c_str());
					out->state = 2;
					return;
				}
				if (gainDb != 0.0f)
					AudioDecode::ApplyGainDb(pcm, gainDb, 2, kShareRate);
				const size_t frames = pcm.size() / 4;
				if (frames == 0 || frames / kShareRate > kMaxSeconds) { out->state = 2; return; }
				const size_t audioBytes = Adpcm::EncodedBytes(frames, 2);
				if (audioBytes > kMaxAudioBytes) { out->state = 2; return; }
				std::vector<unsigned int> art;
				std::vector<unsigned char> wire;
				const bool hasArt = picture.has && CdArt::ComposeShare(picture.design, art) && art.size() == (size_t)kArtW * kArtH
					&& CdArt::EncodeShare(art, kArtW, kArtH, wire) && wire.size() <= kArtWireMax;
				if (picture.has)
					LOG(1, "[MusicShare] %s: picture of %u layer(s) sent as %u bytes (raw %u)\n", title.c_str(), (unsigned)picture.design.layers.size(),
						hasArt ? (unsigned)wire.size() : 0u, (unsigned)kArtBytes);
				BlobHeader h = {};
				h.magic = kBlobMagic; h.version = kBlobVersion; h.channels = 2; h.blockPerChannel = Adpcm::kBlockPerChannel;
				h.rate = kShareRate; h.durationSamples = (uint32_t)frames; h.audioBytes = (uint32_t)audioBytes;
				if (hasArt) { h.artW = kArtW; h.artH = kArtH; }
				PutString(h.title, sizeof(h.title), CleanTitle(title.c_str(), title.size()));
				// Nobody reads the blob before state 3 says so; it is never resized after.
				out->blob.assign(sizeof(h) + audioBytes + (hasArt ? wire.size() : 0), 0);
				memcpy(out->blob.data(), &h, sizeof(h));
				if (hasArt) memcpy(out->blob.data() + sizeof(h) + audioBytes, wire.data(), wire.size());
				out->artStart = sizeof(h) + audioBytes;
				out->seconds = (int)(frames / kShareRate);
				// The early name: anything unique to this making of it (a listener never takes it
				// for the content's hash: it is told it is early, and checks the real one).
				{
					std::string sig = "IMSS early name|" + key + "|" + cacheFile + "|" + std::to_string(GetTickCount64()) + "|";
					sig.append((const char*)&h, sizeof(h));
					if (!Sha256((const uint8_t*)sig.data(), sig.size(), out->temp)) { out->state = 2; return; }
					out->hasTemp = true;
				}
				const double t1 = NowMs();
				out->avail.store(sizeof(h), std::memory_order_release);
				out->state = 3;
				LOG(1, "[MusicShare] %s: decoded in %.1f s (%.1f s after it was asked for); sendable from now on, as it is made (%u KB, early name %s)\n",
					title.c_str(), (t1 - t0) / 1000.0, out->askedMs > 0.0 ? (t1 - out->askedMs) / 1000.0 : -1.0, (unsigned)(out->blob.size() / 1024),
					Hex(out->temp.data()).substr(0, 12).c_str());
				const size_t blockBytes = (size_t)Adpcm::kBlockPerChannel * 2;
				const size_t blocks = audioBytes / blockBytes;
				constexpr size_t kPiece = 64;   // ~1 s of music a piece
				int lastBest[2] = { 0, 0 };
				for (size_t b = 0; b < blocks; b += kPiece)
				{
					const size_t n = (std::min)(kPiece, blocks - b);
					if (!Adpcm::EncodeBlocks((const int16_t*)pcm.data(), frames, 2, b, n, out->blob.data() + sizeof(h) + b * blockBytes, lastBest))
					{
						out->state = 2;
						return;
					}
					out->avail.store(sizeof(h) + (b + n) * blockBytes, std::memory_order_release);
				}
				std::vector<unsigned char>().swap(pcm);
				const double t2 = NowMs();
				Hash full;
				if (!Sha256(out->blob.data(), out->blob.size(), full)) { out->state = 2; return; }
				out->hash = full;
				out->hex = Hex(out->hash.data());
				WriteOutCache(cacheFile, out->blob);
				RecordReady(cacheFile, out->hex, (uint32_t)out->blob.size(), out->seconds);
				LOG(1, "[MusicShare] ready to share %s (%u KB, %s): compressed in %.1f s, %.1f s after it was asked for\n", title.c_str(),
					(unsigned)(out->blob.size() / 1024), out->hex.substr(0, 12).c_str(), (t2 - t1) / 1000.0,
					out->askedMs > 0.0 ? (t2 - out->askedMs) / 1000.0 : -1.0);
				out->state = 1;
				return;
			}
			BlobHeader h;
			memcpy(&h, blob.data(), sizeof(h));
			out->seconds = (int)(h.durationSamples / (h.rate ? h.rate : 1));
			if (!Sha256(blob.data(), blob.size(), out->hash)) { out->state = 2; return; }
			out->hex = Hex(out->hash.data());
			if (!cacheFile.empty()) RecordReady(cacheFile, out->hex, (uint32_t)blob.size(), out->seconds);
			out->blob = std::move(blob);
			LOG(1, "[MusicShare] ready to share %s (%u KB, %s)\n", title.c_str(), (unsigned)(out->blob.size() / 1024), out->hex.substr(0, 12).c_str());
			out->state = 1;
		}
		catch (...)
		{
			out->state = 2;
		}
	}

	std::shared_ptr<Out> EnsureOut(const std::string& key)
	{
		auto it = g_outbox.find(key);
		if (it != g_outbox.end())
		{
			it->second->lastUsed = g_frame;
			return it->second;
		}
		const JukeboxLibrary::Cd* cd = JukeboxLibrary::FindCd(key);
		if (!cd || !cd->exists) return nullptr;
		// At most four kept besides requests waiting (each is a whole song in memory): the least
		// recently used goes.
		for (;;)
		{
			auto oldest = g_outbox.end();
			int unpinned = 0;
			for (auto o = g_outbox.begin(); o != g_outbox.end(); ++o)
			{
				if (o->second->pinned || Building(*o->second)) continue;   // (one being made is being sent as it is)
				++unpinned;
				if (oldest == g_outbox.end() || o->second->lastUsed < oldest->second->lastUsed) oldest = o;
			}
			if (unpinned < 4 || oldest == g_outbox.end()) break;
			g_outbox.erase(oldest);
		}
		auto out = std::make_shared<Out>();
		out->title = cd->title;
		out->lastUsed = g_frame;
		out->askedMs = NowMs();
		g_outbox[key] = out;
		const float gain = cd->mine ? JukeboxLibrary::SharedFileVolumeDb(key) : 0.0f;   // the part in its file (Msg_Loudness)
		try
		{
			std::thread(BuildOut, out, key, cd->path, cd->title, gain, ArtFor(key)).detach();
		}
		catch (...)
		{
			out->state = 2;
		}
		return out;
	}

	std::shared_ptr<Out> FindOutByHash(const Hash& h)
	{
		for (auto& kv : g_outbox)
			if (OutIs(*kv.second, h)) return kv.second;
		return nullptr;
	}

	bool Shareable(const JukeboxLibrary::Cd* cd);

	// The part of a song's volume in its shared file (JukeboxLibrary::SharedFileVolumeDb). In a
	// scan, without waiting on music_headroom.ini: when its answer for the file is not at hand
	// (the file not read yet, or the song's entry not checked against its file this session),
	// a background job settles it and the song waits.
	std::set<std::string> g_bakeSettling;
	float SharedVolumeDb(const std::string& key)
	{
		if (!FactsMayWait()) return JukeboxLibrary::SharedFileVolumeDb(key);
		float db = 0.0f;
		if (JukeboxLibrary::SharedFileVolumeDbNoWait(key, db)) return db;
		g_factsMissing = true;
		const JukeboxLibrary::Cd* cd = JukeboxLibrary::FindCd(key);
		if (cd && !cd->path.empty() && !g_bakeSettling.count(cd->path))
		{
			const std::string path = cd->path;
			if (PostFileJob([path]() { SettleBakeRoom(path); })) g_bakeSettling.insert(path);
		}
		return db;
	}

	// A song of ours made ready before (in the out cache, not in memory): its hash and size,
	// without reading it. False when it has not been made ready yet.
	bool ReadyOnDisk(const std::string& key, Hash& hash, uint32_t& size)
	{
		const JukeboxLibrary::Cd* cd = JukeboxLibrary::FindCd(key);
		if (!cd || cd->shared || !Shareable(cd)) return false;
		const std::string file = OutCachePath(key, cd->path, SharedVolumeDb(key), ArtFor(key));
		if (FactsMayWait() && g_factsMissing) return false;   // (a scan: its name is not known yet)
		FileFacts f;
		if (!Facts(file, f) || !f.exists) return false;
		std::unique_lock<std::mutex> g(g_readyLock, std::defer_lock);
		if (FactsMayWait())
		{
			// In a scan: the index read in the background, and not waited for while a song made
			// ready just now rewrites it.
			static bool s_asked = false;
			if (!g_readyRead && !s_asked) s_asked = PostFileJob([]() { LoadReady(); });
			if (!g_readyRead || !g.try_lock()) { g_factsMissing = true; return false; }
		}
		else
		{
			LoadReady();
			g.lock();
		}
		const size_t slash = file.find_last_of("\\/");
		auto it = g_ready.find(file.substr(slash + 1));
		if (it == g_ready.end() || !Unhex(it->second.hex, hash)) return false;
		size = it->second.size;
		return true;
	}

	// Makes a song of ours ready on disk only (one at a time, in the background, freed after).
	std::deque<std::string> g_diskBuilds;
	bool g_diskBuilding = false;
	// Songs that could not be made ready (a wave bank format this side cannot decode, say): not
	// tried again every second for the rest of the session (Heythan 12-20: CF VS and CF winner
	// decoded and failed on two new threads every second, 1,600 times). Keyed by the file and its
	// write time, so a file replaced since is tried again.
	std::set<std::string> g_diskFailed;
	std::string DiskBuildId(const JukeboxLibrary::Cd* cd)
	{
		FileFacts f;
		Facts(cd->path, f);
		const WIN32_FILE_ATTRIBUTE_DATA& fa = f.fa;
		char t[40];
		sprintf_s(t, "|%08X%08X|%08X", fa.ftLastWriteTime.dwHighDateTime, fa.ftLastWriteTime.dwLowDateTime, fa.nFileSizeLow);
		return cd->key + "|" + cd->path + t;
	}
	void BuildToDisk(const std::string& key)
	{
		if (const JukeboxLibrary::Cd* cd = JukeboxLibrary::FindCd(key))
			if (g_diskFailed.count(DiskBuildId(cd))) return;
		if (std::find(g_diskBuilds.begin(), g_diskBuilds.end(), key) != g_diskBuilds.end()) return;
		g_diskBuilds.push_back(key);
	}
	std::shared_ptr<Out> g_diskOut;
	std::string g_diskOutId;
	void DiskBuildTick()
	{
		if (g_diskOut)
		{
			if (Building(*g_diskOut)) return;
			if (g_diskOut->state == 2 && !g_diskOutId.empty()) g_diskFailed.insert(g_diskOutId);
			g_diskOut.reset();   // written to the out cache (or failed); not kept in memory
			g_diskOutId.clear();
		}
		if (g_diskBuilds.empty()) return;
		FactsScope scope;
		const std::string key = g_diskBuilds.front();
		const JukeboxLibrary::Cd* cd = JukeboxLibrary::FindCd(key);
		const bool use = cd && cd->exists && !cd->shared && Shareable(cd);
		const std::string id = use ? DiskBuildId(cd) : std::string();
		const float volume = use ? SharedVolumeDb(key) : 0.0f;
		if (g_factsMissing) return;   // a file's details on their way: this one again next frame
		scope.End();
		g_diskBuilds.pop_front();
		if (!use) return;
		g_diskOut = std::make_shared<Out>();
		g_diskOut->title = cd->title;
		g_diskOutId = id;
		try { std::thread(BuildOut, g_diskOut, key, cd->path, cd->title, volume, ArtFor(key)).detach(); }
		catch (...) { g_diskOut->state = 2; }
	}

	// A song someone asked for that is not in memory: one of ours made ready before (read from
	// the out cache in the background), or one received before. nullptr when it is neither.
	std::map<std::string, Hash> g_madeNames;   // early names of songs of ours made since (Msg_Named): their hashes

	std::shared_ptr<Out> OutForWant(const Hash& asked, uint32_t size)
	{
		if (std::shared_ptr<Out> o = FindOutByHash(asked)) return o;
		// An early name of a song of ours no longer in memory: the song by its hash, still served
		// under that name (the one asking checks it against the hash it was told).
		Hash h = asked;
		const bool byEarlyName = g_madeNames.count(Hex(asked.data())) != 0;
		if (byEarlyName) h = g_madeNames[Hex(asked.data())];
		if (byEarlyName)
			if (std::shared_ptr<Out> o = FindOutByHash(h)) return o;
		const std::string hex = Hex(h.data());
		const std::string local = LocalHex(hex);   // kept under its early name still (PromoteTick)
		if (const Entry* e = local.empty() ? nullptr : FindEntry(local))
			if (!e->streaming) return EnsureOut("shared:" + local);
		std::string file;
		{
			LoadReady();
			std::lock_guard<std::mutex> g(g_readyLock);
			for (const auto& kv : g_ready) if (kv.second.hex == hex && kv.second.size == size) { file = kv.first; break; }
		}
		if (file.empty()) return nullptr;
		auto out = std::make_shared<Out>();
		out->hash = h;
		out->hex = hex;
		out->lastUsed = g_frame;
		if (byEarlyName) { out->temp = asked; out->hasTemp = true; }   // before the thread starts (it sets state)
		const std::string path = GamePath(DirRel() + "/out/" + file);
		try
		{
			std::thread([out, path]() {
				std::vector<uint8_t> blob;
				Hash got;
				if (ReadOutCache(path, blob) && Sha256(blob.data(), blob.size(), got) && got == out->hash)
				{
					BlobHeader hd; memcpy(&hd, blob.data(), sizeof(hd));
					out->title = CleanTitle(hd.title, sizeof(hd.title));
					out->seconds = (int)(hd.durationSamples / (hd.rate ? hd.rate : 1));
					out->blob = std::move(blob);
					out->state = 1;
				}
				else out->state = 2;
			}).detach();
		}
		catch (...) { return nullptr; }
		g_outbox["disk:" + hex] = out;
		return out;
	}

	// One of this side's songs made ready to send has this hash: its CD.
	std::string OwnKeyForHash(const uint8_t hash[32])
	{
		// By either name: a request of ours is announced back under its early name while it is
		// still being made here.
		Hash h;
		memcpy(h.data(), hash, 32);
		for (auto& kv : g_outbox)
			if (OutIs(*kv.second, h)) return kv.first;
		return "";
	}

	// A game song whose file on this side is not the game's own (an older music mod swapped it),
	// or one a listener said its own file of differs: this side sends its version (decoded from
	// the file, like one of its songs), not the song's name (Kam 2026-12-15).
	std::set<std::string> g_shareGameSongs;

	bool ModdedGameFile(const JukeboxLibrary::Cd* cd)
	{
		if (!cd || cd->mine || cd->shared || cd->tableIndex < 0 || cd->path.empty() || !cd->exists) return false;
		const size_t slash = cd->path.find_last_of("\\/");
		std::string name = slash == std::string::npos ? cd->path : cd->path.substr(slash + 1);
		std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return (char)std::tolower(c); });
		for (const VanillaBgmPrints::Print& v : VanillaBgmPrints::kPrints)
			if (name == v.file)
			{
				uint8_t mine[16];
				return GameFingerprint(cd->path, mine) && memcmp(mine, v.sha, 16) != 0;   // unknown until hashed: not yet
			}
		return false;
	}

	// The game song the coming match will load, as a CD key ("ost:<file>", or Rebellion III's);
	// "" when not known. Online the game loads the id its deciding side sent
	// (MusicManager::OnlineMatchGameSong), never this side's cursor: AUTO and RANDOM resolve
	// there, and a ranked match never moves the cursor at all. Otherwise the cursor's cell -
	// a game song SLOT, which is a Jukebox track id only for 0-35 (until 2026-12-26 it was
	// used as one: slot 52, the mirror theme 082_btl_douchara, was announced as track 52,
	// 052_btl_rcvsrg; Rags-96 12-26). `source` says which one answered (for the log).
	bool g_testNetSong = false;   // TestLink "share.netsong <hex id> <decided>": the online setting is used
	std::string ComingMatchGameSong(const char** source)
	{
		*source = "nothing";
		int slot = -1;
		if (TestLink::Active() ? g_testNetSong : RebellionIII::OnlineNow())
		{
			slot = MusicManager::OnlineMatchGameSong();
			if (slot >= 0) *source = "the game's online match settings";
		}
		if (slot < 0 && MusicCatalog::MenuReady())
		{
			const int raw = MusicCatalog::RawSelectedId();
			if (raw >= 0 && !(raw & 0x300))   // AUTO / RANDOM: the game decides later
			{
				slot = raw;
				*source = "the music cursor";
			}
		}
		if (slot < 0) return std::string();
		const int track = slot == RebellionIII::kBaseTrackId && RebellionIII::Chosen() ? RebellionIII::kTrackId : MusicManager::TrackIdOfGameSong(slot);
		if (track < 0) return std::string();
		return JukeboxLibrary::CdOfTrackId(track);
	}

	bool Shareable(const JukeboxLibrary::Cd* cd)
	{
		return cd && cd->exists && (cd->mine || cd->shared || ModdedGameFile(cd) || (cd->tableIndex >= 0 && g_shareGameSongs.count(cd->key)));
	}

	// ---- Peers and the wire ------------------------------------------------------------------
	struct Sending
	{
		std::shared_ptr<Out> out;
		uint32_t offset = 0;
		Hash wire{};   // the name they asked for it by (its hash, or its early name: Out::temp)
	};
	struct Peer
	{
		std::string name;
		uint8_t flags = 0;          // their Hello
		uint8_t roleFromThem = 0;   // the role their Hello gives this side (when they own the party)
		bool helloSent = false;
		double rttMs = 0.0;         // round trip: the median of the last pings (0 = not measured yet)
		std::vector<double> rtts;   // a resent (lost) ping is an outlier the median ignores
		Sending send;
		Sending sendOv;             // an overlay song they asked for (Msg_OvWant), beside `send`
		bool ovUrgent = false;      // ...to go before `send` (they said so)
		double credit = 0.0;        // in a match: bytes this player may still be sent (matchRate), both lanes
		double inRate = 0.0;        // bytes a second the last song from them arrived at (measured)
		uint32_t caps = 0;          // their Msg_Caps (0: an older build)
		// In a match, how fast their song goes (2026-12-22): from kMatchSendRate up while Steam's
		// queue to them stays empty and the round trip stays flat, down at once when either grows.
		double matchRate = 0.0;
		double rateWinMs = 0.0;     // the current half-second judged
		int queueMax = 0;           // the most queued to them in it
		bool sendLimited = false;   // it had more to send than its rate allowed
		double rateLogMs = 0.0;
		std::deque<double> rttRecent;   // the last round trips, newest last
		// How long their pings took to get here (2026-12-24), as GetTickCount here minus theirs in
		// the ping (NowMs, that difference). The two clocks differ by a constant, so the least of
		// the last kTripWindowMs is that constant plus the quickest trip, and the newest above it is how
		// long what they send waits on the way now: behind the song pieces they send this side
		// (see TheirQueueMs).
		std::deque<std::pair<double, uint32_t>> pingClocks;
		std::deque<std::pair<double, double>> rttWindow;   // (NowMs, round trip) of the last kTripWindowMs
		// What has surely reached them (2026-12-24). Toward a slow player Steam's queue reads near
		// empty while megabytes wait on the way, so out of a match the bytes on the way are counted
		// here instead: a ping goes in order behind every piece sent before it, so its pong says
		// all of those arrived (see OnTheWayCap).
		uint64_t sentTotal = 0;     // song bytes sent to them, both lanes
		uint64_t delivered = 0;     // sentTotal when the last answered ping went: arrived
		bool pongSeen = false;      // they answer pings (every build that shares music does)
		std::deque<std::pair<uint32_t, uint64_t>> pingsOut;   // unanswered pings (GetTickCount, sentTotal then), oldest first
		double lastPongMs = 0.0;
		uint64_t lastPongDelivered = 0;
		std::deque<std::pair<double, uint64_t>> deliveredAt;   // (NowMs, delivered) at each pong, the last 3 s
		double capNow = 1e18;       // OnTheWayCap, worked out once a Pump
		// The link's queue, judged from the round trip (2026-12-26, see kQueueTargetMenuMs).
		double capScale = 1.0;      // cut while the round trip says a queue builds, back up when it drains
		double capJudgeMs = 0.0;
		bool paused = false;        // nothing new goes: the round trip is far over its lowest
		bool menuPaused = false;    // ...it happened out of a match: kOnTheWayMinMenu is too much for this link
		double linkRate = 0.0;      // the last arrival rate measured (B/s; ArriveRate reads 0 after a pause)
		double pauseLogMs = 0.0;
		double pausedSinceMs = 0.0;
		double paceLogMs = 0.0;     // the last pacing line, and what had gone by then
		uint64_t paceLogSent = 0;
		bool capLimited = false;    // out of a match: held back by OnTheWayCap since the last log
		double capLogMs = 0.0;
		std::string lastSentHex;    // the last song sent whole to them, and when (NowMs)
		double lastSentMs = 0.0;
	};
	std::map<uint64_t, Peer> g_peers;

	// Out of a match, how much may be on the way to a player at once (2026-12-24). Steam's queue
	// to a slow player can read near empty while everything sent waits on the way: a song went
	// out at 1.5 MB/s to a player whose link took ~150 KB/s (round trip 3-4 s), so any song asked
	// for next arrived behind a minute of the last one. A 9.0 listener gives up on a song after
	// 20 s with nothing new and asks for it again, which sent all of it again behind the rest:
	// Kam's room 12-23 sent one song to one player every 20 s for 7 minutes. The pongs say what
	// arrived (each ping goes behind what was sent before it), and from them how fast it arrives
	// there; on the way stayed under 1 s of that (the most it arrived at in the last
	// 3 s), never under 256 KB (a fast link starts at full speed at once: as it arrives
	// faster the cap grows with it) nor over kOnTheWayMax. A round trip is not used: toward a
	// player already behind there is no clean one to measure from.
	//
	// 2026-12-26 (Kam vs Omelini 12-25, a ranked match lost to it): the rate was the most of the
	// last 3 s measured between two pongs 50 ms apart. Pongs come in bunches (they wait behind
	// what the other side sends, and its game reads them a frame at a time), so that read
	// 1390 KB/s while 8.5 MB went out in 10 s, the round trip reached 3.5 s, and the next
	// match's own packets (6 a second instead of 62) sat behind it until the opponent left.
	// Now: the rate is what arrived over the last 0.5 s (at least 0.2 s of pongs: shorter and a
	// growing rate is under-read, which held a fast link at half speed), and on the way
	// stays under that rate times the link's lowest round trip plus a queue target (the
	// bandwidth-delay product, as TCP Vegas): the link stays full - a song arrives as fast as
	// the link takes it - while what waits in its queue stays near the target. The target is
	// small from the versus screen until the match runs (the game's packets must not wait) and
	// in a match; the round trip itself (the oldest unanswered ping included) cuts the cap at
	// once when a queue builds anyway, and above kPause* stops sending until it drains.
	constexpr double kQueueTargetMenuMs = 150.0;   // menus, rooms, character select
	constexpr double kQueueTargetQuietMs = 30.0;   // versus screen, match load, intro
	constexpr double kQueueTargetMatchMs = 40.0;   // the match
	constexpr double kPauseMenuMs = 1000.0;        // round trip over its lowest: stop until it drains
	constexpr double kPauseQuietMs = 150.0;
	constexpr double kPauseMatchMs = 250.0;
	constexpr double kOnTheWayMinMenu = 256.0 * 1024;  // as before: a fast link starts at full speed at once
	// ...but once a link paused out of a match, 256 KB is seconds of queue on it: after each pause
	// nothing has arrived for 3 s, the rate reads 0, and the floor sent 256 KB again (Kam vs Creigh
	// 12-28, ~110 KB/s: round trip 1.9 s and 3.8 s in menus). From then the floor is the last rate
	// measured times the round trip and target (the same window as the rate itself would give,
	// which keeps the link full), never under this.
	constexpr double kOnTheWayMinSlowMenu = 32.0 * 1024;
	// What "on the way" counts that has arrived already: it only moves on with a pong, and pings
	// go every 50 ms (100 ms in a match) while a song goes out, read by each game once a frame.
	// Without it the window stays short of the link and a fast link fills at half speed.
	constexpr double kPongLagMs = 120.0;
	constexpr double kOnTheWayMinQuiet = 6.0 * 1024;
	constexpr double kOnTheWayMinMatch = 8.0 * 1024;
	constexpr double kOnTheWayMax = 8.0 * 1024 * 1024;

	uint64_t OnTheWay(const Peer& p) { return p.sentTotal - p.delivered; }

	// How fast what is sent to them arrives there: what arrived over the last 0.5 s of pongs
	// (B/s, 0 = not known yet).
	double ArriveRate(const Peer& p, double nowMs)
	{
		if (p.deliveredAt.size() < 2) return 0.0;
		const auto& newest = p.deliveredAt.back();
		if (nowMs - newest.first > 3000.0) return 0.0;
		const std::pair<double, uint64_t>* from = nullptr;
		for (const auto& d : p.deliveredAt)
			if (newest.first - d.first <= 500.0) { from = &d; break; }
		if (!from || newest.first - from->first < 200.0) return 0.0;
		return (newest.second - from->second) * 1000.0 / (newest.first - from->first);
	}

	// ---- Trip times for timing a song (review 12-24) ---------------------------------------------
	// rttMs (the median of the last pings) paces sending; it is no good for timing a song while
	// one arrives: the pongs then wait behind the song's pieces, and so does the decider's "now".
	// A message from them takes the link's own one-way trip (half the quickest round trip lately)
	// plus however long it waits behind what they send this side (TheirQueueMs); one to them, the
	// trip plus what this side has on the way to them.
	// Long enough to hold a moment with nothing on the way (a song takes a minute or two to arrive
	// on a slow link); short enough that two PCs' clocks do not drift apart in it (tens of ppm).
	constexpr double kTripWindowMs = 150000.0;
	double LinkOneWayMs(const Peer& p)
	{
		if (p.rttWindow.empty()) return p.rttMs * 0.5;
		double least = p.rttWindow.front().second;
		for (const auto& r : p.rttWindow) least = (std::min)(least, r.second);
		return least * 0.5;
	}
	double TheirQueueMs(const Peer& p)
	{
		if (p.pingClocks.empty()) return 0.0;
		const uint32_t newest = p.pingClocks.back().second;
		// How much later than the quickest the newest came (differences between the clock values
		// only, so a GetTickCount wrap or two clocks far apart do not matter).
		int32_t most = 0;
		for (const auto& c : p.pingClocks)
			most = (std::max)(most, (int32_t)(newest - c.second));
		return (std::min)(5000.0, (double)most);
	}
	double OneWayToThemMs(const Peer& p, double nowMs)
	{
		double ms = LinkOneWayMs(p);
		const double rate = ArriveRate(p, nowMs);
		if (OnTheWay(p) > 0 && rate > 0.0) ms += (std::min)(5000.0, OnTheWay(p) * 1000.0 / rate);
		return ms;
	}

	// The link's own round trip: the lowest of the last kTripWindowMs (a moment with nothing
	// queued), 0 = not measured yet.
	// GetTickCount moves in ~16 ms steps, so a round trip shorter than one step reads 0 (a LAN,
	// two games on one PC). That is a measured round trip, not "not measured": JudgeQueue took
	// it for the latter and returned early, so a pause it had set never lifted while a 0 stayed
	// in the window (two-account test 12-30: paused at the versus screen, then nothing sent for
	// the whole match, "cap 0 KB, round trip 16 ms (lowest 0)", the listener's opening song
	// stuck at 370 KB). At least 1 ms once anything was measured.
	double BaseRttMs(const Peer& p) { return p.rttWindow.empty() ? p.rttMs : (std::max)(1.0, LinkOneWayMs(p) * 2.0); }

	// The round trip now: the middle of the last three, or longer when the oldest ping still
	// unanswered has been out longer than that (a queue grows before any pong can say so).
	double RttNowMs(const Peer& p)
	{
		double r = 0.0;
		const size_t n = p.rttRecent.size();
		if (n >= 3)
		{
			double last[3] = { p.rttRecent[n - 3], p.rttRecent[n - 2], p.rttRecent[n - 1] };
			std::sort(last, last + 3);
			r = last[1];
		}
		else if (n) r = p.rttRecent.back();
		if (p.pongSeen && !p.pingsOut.empty())
			r = (std::max)(r, (double)(uint32_t)(GetTickCount() - p.pingsOut.front().first));
		return r;
	}

	enum class SendPhase { Menus, Quiet, Match };

	// Out of a match the menus; from the versus screen until the match's first frames have run
	// (its load and the intro's first seconds) quiet; then the match.
	SendPhase PhaseNow();

	// Judged every 200 ms: the queue on the way (the round trip over its lowest) against the
	// phase's target; the cap scaled down at once (x0.5) when it is well over, back up (x1.25)
	// when under, and sending stopped while it is over the pause line.
	void JudgeQueue(Peer& p, SendPhase phase, double nowMs)
	{
		if (!p.pongSeen) return;
		if (p.capJudgeMs != 0.0 && nowMs - p.capJudgeMs < 200.0 && nowMs >= p.capJudgeMs) return;
		p.capJudgeMs = nowMs;
		const double base = BaseRttMs(p);
		if (base <= 0.0) return;
		const double target = phase == SendPhase::Menus ? kQueueTargetMenuMs : phase == SendPhase::Quiet ? kQueueTargetQuietMs : kQueueTargetMatchMs;
		const double pauseAt = phase == SendPhase::Menus ? kPauseMenuMs : phase == SendPhase::Quiet ? kPauseQuietMs : kPauseMatchMs;
		const double excess = RttNowMs(p) - base;
		const double rate = ArriveRate(p, nowMs);
		if (rate > 0.0) p.linkRate = rate;
		if (excess > 2.0 * target + 40.0) p.capScale = (std::max)(0.05, p.capScale * 0.5);
		else if (excess < target) p.capScale = (std::min)(1.0, p.capScale * 1.25);
		const bool pause = excess > pauseAt;
		if (pause != p.paused)
		{
			p.paused = pause;
			if (pause) p.pausedSinceMs = nowMs;
			if (pause && phase == SendPhase::Menus && !p.menuPaused && p.linkRate > 0.0)
			{
				p.menuPaused = true;
				LOG(1, "[MusicShare] %s: the link paused in menus at %.0f KB/s; its least on the way follows that rate now (was %.0f KB)\n",
					p.name.c_str(), p.linkRate / 1024.0, kOnTheWayMinMenu / 1024.0);
			}
			if (pause || nowMs - p.pauseLogMs > 2000.0 || nowMs - p.pausedSinceMs > 500.0)
			{
				LOG(1, "[MusicShare] %s sending to %s: round trip %.0f ms, its lowest %.0f ms (%s; %u KB on the way)\n",
					pause ? "paused" : "resumed", p.name.c_str(), RttNowMs(p), base,
					phase == SendPhase::Menus ? "menus" : phase == SendPhase::Quiet ? "versus screen / match start: the game's packets first" : "in a match: the game's packets first",
					(unsigned)(OnTheWay(p) / 1024));
				p.pauseLogMs = nowMs;
			}
		}
	}

	double OnTheWayCap(const Peer& p, SendPhase phase, double nowMs)
	{
		if (!p.pongSeen) return 1e18;   // never answered a ping: as before (Steam's queue alone)
		if (p.paused) return 0.0;
		const double target = phase == SendPhase::Menus ? kQueueTargetMenuMs : phase == SendPhase::Quiet ? kQueueTargetQuietMs : kQueueTargetMatchMs;
		double least = phase == SendPhase::Menus ? kOnTheWayMinMenu : phase == SendPhase::Quiet ? kOnTheWayMinQuiet : kOnTheWayMinMatch;
		double base = BaseRttMs(p);
		if (base <= 0.0) base = 100.0;
		if (phase == SendPhase::Menus && p.menuPaused)
			least = (std::min)(kOnTheWayMinMenu, (std::max)(kOnTheWayMinSlowMenu, p.linkRate * (base + target + kPongLagMs) / 1000.0));
		const double bdp = ArriveRate(p, nowMs) * (base + target + kPongLagMs) / 1000.0;
		return (std::min)(kOnTheWayMax, (std::max)(least, bdp) * p.capScale);
	}

	// A pong: everything sent before its ping has arrived; how fast it arrived since the last one.
	void NotePong(Peer& p, uint32_t pingMs)
	{
		const double nowMs = NowMs();
		bool found = false;
		while (!p.pingsOut.empty())
		{
			const std::pair<uint32_t, uint64_t> e = p.pingsOut.front();
			if ((int32_t)(e.first - pingMs) > 0) break;   // a later ping: still on the way
			p.pingsOut.pop_front();
			if (e.first == pingMs) { if (e.second > p.delivered) p.delivered = e.second; found = true; break; }
		}
		if (!found) return;
		p.pongSeen = true;
		p.deliveredAt.emplace_back(nowMs, p.delivered);
		while (!p.deliveredAt.empty() && nowMs - p.deliveredAt.front().first > 3000.0) p.deliveredAt.pop_front();
		if (p.lastPongMs == 0.0 || nowMs - p.lastPongMs >= 50.0)
		{
			p.lastPongMs = nowMs;
			p.lastPongDelivered = p.delivered;
		}
	}
	uint64_t g_me = 0;

	bool AnyoneListening()
	{
		for (const auto& kv : g_peers)
			if ((kv.second.flags & 2) && !IsBlocked(kv.first)) return true;
		return false;
	}

	SteamNetworkingWrapper* Net() { return g_interfaces.pSteamNetworkingWrapper; }

	bool Send(uint64_t to, uint8_t type, const void* payload, size_t len)
	{
		if (!Net() || len > 1200) return false;
		uint8_t buf[1300];
		const uint32_t tag = WireTagOf(type);
		if (!tag) return false;
		MsgHead h{ kMsgMagic, tag, kMsgVersion, 0, (uint16_t)len };
		memcpy(buf, &h, sizeof(h));
		if (len) memcpy(buf + sizeof(h), payload, len);
		return Net()->SendP2PPacket(CSteamID(to), buf, (uint32)(sizeof(h) + len), k_EP2PSendReliable, kChannel);
	}

	// Bytes waiting in Steam's queue to that player (what the match's own packets would wait behind).
	int Queued(uint64_t to)
	{
		P2PSessionState_t st = {};
		if (!Net() || !Net()->GetP2PSessionState(CSteamID(to), &st)) return 0;
		return st.m_nBytesQueuedForSend;
	}

	// The room: the game's, or in a test between copies of the game on one PC, TestLink's.
	bool Online(std::vector<IMPlayer>* room)
	{
		if (TestLink::Active())
		{
			std::vector<IMPlayer> players;
			int index = 0;
			for (const TestLink::Player& p : TestLink::Peers())
				players.push_back(IMPlayer(index++, p.id, p.name.c_str()));
			if (room) *room = players;
			return !players.empty();
		}
		RoomManager* rm = g_interfaces.pRoomManager;
		// Not a local match played while a ranked entry keeps a room up (Kam 12-18).
		if (!rm || !RebellionIII::OnlineNow()) return false;
		std::vector<IMPlayer> players = rm->GetIMPlayersInCurrentRoom();
		if (room) *room = players;
		for (const IMPlayer& p : players)
			if (p.steamID.ConvertToUint64() != g_me) return true;
		return false;
	}

	// A room where members sit outside any match (player rooms, free-for-all): there, match id 0
	// is "not in a match" and everyone idle shares it. A ranked room only ever holds its pair.
	bool RoomWithIdleMembers()
	{
		RoomManager* rm = g_interfaces.pRoomManager;
		RoomType type;
		return rm && rm->IsRoomFunctional() && rm->TryGetRoomType(&type) && (type == RoomType_MatchSpectate || type == RoomType_FFA);
	}

	bool IsMatchPlayer(uint64_t id)
	{
		if (TestLink::Active())
		{
			for (const TestLink::Player& p : TestLink::Peers())
				if (p.id == id) return p.seat >= 0 && p.match == TestLink::Self().match && p.match != 0;
			return false;
		}
		RoomManager* rm = g_interfaces.pRoomManager;
		// Outside a match every room member not in one shares match id 0 and would count as
		// "in this side's match" (review 12-16; the test link already required a real match).
		if (!rm || (RoomWithIdleMembers() && !rm->IsThisPlayerInMatch())) return false;
		for (const IMPlayer& p : rm->GetIMPlayersInCurrentMatchNonSpec())
			if (p.steamID.ConvertToUint64() == id) return true;
		return false;
	}

	bool ThisSideSpectates()
	{
		if (TestLink::Active()) return TestLink::ThisSeat() < 0;
		RoomManager* rm = g_interfaces.pRoomManager;
		return !rm || rm->IsThisPlayerSpectator();
	}

	int State();

	// ---- Whose party: the context (Kam 2026-12-15) ------------------------------------------------
	// From joining a room until leaving it, everyone hears one owner's music: in a match (from
	// character select to the victory screen, playing or watching) the match's decider; in the
	// room the room's host - unless the host is busy in a match this side is not in, when this
	// side's game plays the host's room songs (their replacements, the scene table) by itself.
	bool MatchContext()
	{
		const int st = State();
		return st == GameState_CharacterSelectionScreen || st == GameState_VersusScreen || st == GameState_InMatch
			|| st == GameState_VictoryScreen || st == GameState_VictoryScreen1 || st == GameState_VictoryScreen2;
	}

	// The room's host: its first member (every side reads the same room, so all agree).
	uint64_t RoomHostId()
	{
		if (TestLink::Active())
		{
			if (!TestLink::AnyHost()) return 0;
			if (TestLink::Self().host) return TestLink::Self().id;
			for (const TestLink::Player& p : TestLink::Peers()) if (p.host) return p.id;
			return 0;
		}
		RoomManager* rm = g_interfaces.pRoomManager;
		if (!rm || !rm->IsRoomFunctional()) return 0;
		// A room someone made (a player room, a free-for-all room) has a host; ranked and the
		// other kinds do not: the match's decider owns the party there, as before.
		RoomType type;
		if (!rm->TryGetRoomType(&type) || (type != RoomType_MatchSpectate && type != RoomType_FFA)) return 0;
		// The game's own host is the Steam lobby's owner (joiners send their join request to
		// GetLobbyOwner, Lobby_D_SteamLobby.md), and Steam hands ownership on when the owner leaves,
		// the same answer on every side. The first member slot is only the fallback: once the host
		// leaves, a newcomer can take that slot (review 12-16).
		uint64_t first = 0;
		bool ownerHere = false;
		uint64_t owner = 0;
		const uint64_t lobby = LobbyLinkManager::GetInstance().GetCurrentLobbyId();
		ISteamMatchmaking* mm = g_interfaces.pSteamMatchmakingWrapper ? g_interfaces.pSteamMatchmakingWrapper->m_SteamMatchmaking : nullptr;
		if (lobby && mm)
			owner = mm->GetLobbyOwner(CSteamID(lobby)).ConvertToUint64();
		for (uint16_t i = 0; i < 8; ++i)
			if (const RoomMemberEntry* e = rm->GetRoomMemberEntryByIndex(i))
				if (e->steamId)
				{
					if (!first) first = e->steamId;
					if (e->steamId == owner) ownerHere = true;
				}
		return ownerHere ? owner : first;
	}

	bool MatchDecider()
	{
		if (TestLink::Active()) return TestLink::Decides();
		RoomManager* rm = g_interfaces.pRoomManager;
		return rm && !rm->IsThisPlayerSpectator() && RebellionIII::ThisSideDecides();
	}

	// This side owns the party right now.
	bool Deciding()
	{
		if (MatchContext()) return MatchDecider();
		const uint64_t host = RoomHostId();
		return host ? host == g_me : MatchDecider();   // no host known: the old rule (the decider)
	}

	// Whose music this side follows now (0: nobody). In a match, the player of this match who
	// says it owns it; in the room, the host while the host is in the room too.
	uint64_t PartyOwner()
	{
		if (Deciding()) return 0;
		if (MatchContext())
		{
			for (const auto& kv : g_peers)
				if ((kv.second.flags & kHelloOwns) && IsMatchPlayer(kv.first)) return kv.first;
			return 0;
		}
		uint64_t host = RoomHostId();
		if (!host)
			for (const auto& kv : g_peers)
				if (kv.second.flags & kHelloOwns) { host = kv.first; break; }   // no host known: whoever owns
		auto p = g_peers.find(host);
		if (p == g_peers.end() || (p->second.flags & kHelloBusy)) return 0;   // busy in a match: not followed live
		return host;
	}

	// The room's host is busy in a match this side is not in: their room songs (the scene table)
	// are what this side's game plays in the room.
	bool HostBusy()
	{
		if (MatchContext()) return false;
		const uint64_t host = RoomHostId();
		auto p = g_peers.find(host);
		return p != g_peers.end() && (p->second.flags & kHelloBusy);
	}

	// ---- The decider's side -------------------------------------------------------------------
	uint32_t g_seq = 1;
	NowMsg g_lastNow = {};
	uint32_t g_lastNowFrame = 0;
	std::string g_lastNowKey;
	bool g_preparing = false;

	// Someone listens along (their Hello): only then is a song of ours made ready to send.
	bool AnyoneListening();

	// A request the owner played or queued, of a song only the one who asked has: they send it
	// to everyone (the owner too), so it starts after a few seconds, not after a whole download.
	struct Relay
	{
		std::string hex;
		Hash hash{};
		uint32_t size = 0;
		std::string title;
		uint64_t source = 0;
		uint8_t print[16] = {};
		int seconds = 0;
		std::string localKey;   // this side plays it from its own copy (the same song): announced as theirs all the same
	};
	std::vector<Relay> g_relays;

	const Relay* FindRelay(const std::string& hex)
	{
		for (const Relay& r : g_relays) if (r.hex == hex) return &r;
		return nullptr;
	}

	const Entry* FindEntry(const std::string& hash);

	// Who sends a relayed song now: the one who asked while they are here, else this side (once
	// it has the song whole).
	uint64_t RelaySource(const Relay& r)
	{
		return r.source && r.source != g_me && g_peers.count(r.source) && !IsBlocked(r.source) ? r.source : 0;
	}

	// True when `key` is a relayed song to announce as the one who asked has it (filled in).
	bool FillRelay(const std::string& key, uint8_t& kind, uint8_t hash[32], uint32_t& size, uint64_t& source, uint8_t print[16], int* seconds)
	{
		const Relay* r = key.rfind("shared:", 0) == 0 ? FindRelay(key.substr(7)) : nullptr;
		if (!r)
			for (const Relay& o : g_relays) if (!o.localKey.empty() && o.localKey == key) { r = &o; break; }
		if (!r) return false;
		const Entry* e = FindEntry(r->hex);
		const uint64_t src = RelaySource(*r);
		if (!src && !(e && e->streaming)) return false;   // the one who asked is gone: sent from here like any other
		kind = Kind_Shared;
		memcpy(hash, r->hash.data(), 32);
		size = r->size;
		source = src;
		memcpy(print, r->print, 16);
		if (seconds) *seconds = r->seconds;
		return true;
	}

	uint8_t SongScreen(const std::string& key);

	void FillNow(NowMsg& m, const std::string& key)
	{
		const bool wanted = AnyoneListening();
		memset(&m, 0, sizeof(m));
		const JukeboxLibrary::Cd* cd = key.empty() ? nullptr : JukeboxLibrary::FindCd(key);
		g_preparing = false;
		int relaySeconds = 0;
		if (FillRelay(key, m.kind, m.hash, m.size, m.source, m.srcPrint, &relaySeconds))
		{
			const Relay* r = key.rfind("shared:", 0) == 0 ? FindRelay(key.substr(7)) : nullptr;
			const JukeboxLibrary::Cd* own = r ? nullptr : JukeboxLibrary::FindCd(key);
			PutString(m.title, sizeof(m.title), r ? r->title : own ? own->title : std::string());
			m.seconds = (uint16_t)relaySeconds;
		}
		else if (!cd)
			m.kind = Kind_None;
		else if (!Shareable(cd))
		{
			m.kind = Kind_Game;   // the game's own songs (and Rebellion III): everyone has them...
			PutString(m.key, sizeof(m.key), key);
			PutString(m.title, sizeof(m.title), cd->title);
			GameFingerprint(cd->path, m.gameHash);   // ...if their file is this one (zeros until known)
		}
		else if (!wanted)
		{
			m.kind = Kind_None;   // nobody to send it to: not worth decoding a whole song
			PutString(m.title, sizeof(m.title), cd->title);
		}
		else if (std::shared_ptr<Out> out = EnsureOut(key))
		{
			PutString(m.title, sizeof(m.title), cd->title);
			if (out->state == 1 && !TellEarly(*out))
			{
				m.kind = Kind_Shared;
				memcpy(m.hash, out->hash.data(), 32);
				m.size = (uint32_t)out->blob.size();
				m.seconds = (uint16_t)out->seconds;
				if (cd->mine) GameFingerprint(cd->path, m.srcPrint);   // zeros until known
			}
			else
			{
				m.kind = out->state == 0 ? Kind_Preparing : Kind_None;
				g_preparing = out->state == 0;
				// Being made, sendable as it is (kNowEarly): told under its early name. SendNow
				// tells a build without kCapEarly Kind_Preparing, as before.
				if (TellEarly(*out))
				{
					m.kind = Kind_Shared;
					m.flags |= kNowEarly;
					memcpy(m.hash, out->temp.data(), 32);
					m.size = (uint32_t)out->blob.size();
					m.seconds = (uint16_t)out->seconds;
					if (cd->mine) GameFingerprint(cd->path, m.srcPrint);
					out->toldEarly = true;
				}
			}
		}
		// Character select: the song the match will open on, fetched ahead.
		if (wanted && MusicCatalog::MenuReady())
		{
			const char* from = nullptr;
			const std::string picked = ComingMatchGameSong(&from);
			std::string opens = picked.empty() ? std::string() : JukeboxLibrary::PlaysInsteadOf(picked);
			if (opens.empty()) opens = picked;
			const JukeboxLibrary::Cd* next = opens.empty() ? nullptr : JukeboxLibrary::FindCd(opens);
			if (Shareable(next))
				if (std::shared_ptr<Out> out = EnsureOut(opens))
					if (out->state == 1 && !TellEarly(*out))
					{
						memcpy(m.nextHash, out->hash.data(), 32);
						m.nextSize = (uint32_t)out->blob.size();
						PutString(m.nextTitle, sizeof(m.nextTitle), next->title);
					}
		}
		// Which screen this song is the decider's for (listeners hold a song of another screen).
		m.flags |= (uint8_t)(SongScreen(key) << kNowScreenShift);
	}

	int Mode();
	int State();

	// A song the decider chose that waits for the listeners before it starts, so both sides
	// begin it at the same moment (DeferPlay). The song before it plays on meanwhile.
	struct Pending
	{
		bool active = false;
		uint32_t seq = 0;
		std::string key, title;
		std::function<void()> play;
		uint32_t startFrame = 0;
		uint32_t announceFrame = 0;   // when the listeners were told (ready here)
		bool announced = false, forced = false;
		int mode = -1, state = -1;
		std::set<uint64_t> declined;   // waited-for listeners who said they cannot play it
	};
	Pending g_pending;
	// Once announced, the longest a song waits for the listeners' "ready" (2026-12-22: was 10 s
	// from the pick; a listener late for it now joins where the song is within a second or two,
	// so the owner no longer stands still for a slow one).
	constexpr uint32_t kSyncWaitFrames = 60 * 3;
	std::string g_holdKey;          // just started: hold the old song's announcements a moment
	uint32_t g_holdUntil = 0;

	// ---- Reading ahead (starting together means starting at once) ---------------------------
	// In the menus the Jukebox's player reads the .pac into memory ahead (JukeboxPlayer::Preload);
	// in a match the game reads the file itself when the song changes, so it is read once ahead
	// and Windows has it in memory by then.
	struct Warm { std::shared_ptr<std::atomic<int>> state; DWORD tick = 0; };   // 0 reading, 1 read, 2 failed
	std::map<std::string, Warm> g_warm;

	bool WarmFile(const std::string& path)
	{
		auto it = g_warm.find(path);
		if (it != g_warm.end()) return *it->second.state == 1;
		if (g_warm.size() > 8) g_warm.clear();
		Warm w;
		w.state = std::make_shared<std::atomic<int>>(0);
		w.tick = GetTickCount();
		g_warm[path] = w;
		auto state = w.state;
		try
		{
			std::thread([path, state]() {
				HANDLE f = CreateFileW(utf8_to_utf16(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
				if (f == INVALID_HANDLE_VALUE) { *state = 2; return; }
				std::vector<char> chunk(1 << 20);
				DWORD got = 0;
				while (ReadFile(f, chunk.data(), (DWORD)chunk.size(), &got, nullptr) && got > 0) {}
				CloseHandle(f);
				*state = 1;
			}).detach();
		}
		catch (...) { *state = 2; }
		return false;
	}

	// `key` can start on this side at once.
	std::string PacPathHere(const std::string& key);
	bool ReadyToStart(const std::string& key)
	{
		const std::string path = PacPathHere(key);
		if (path.empty()) return false;
		if (GetMusicManager().IsInMatch())
			return WarmFile(path);
		JukeboxPlayer::Preload(path);
		return JukeboxPlayer::IsPreloaded(path);
	}

	// The opponent, when they listen along: whose "ready" starts the song (spectators follow it).
	uint64_t Opponent()
	{
		for (const auto& kv : g_peers)
			if ((kv.second.flags & 2) && !IsBlocked(kv.first) && IsMatchPlayer(kv.first)) return kv.first;
		return 0;
	}

	bool MatchContext();

	// Whose "ready" starts a song the owner waits on: the opponent in a match; in a room (no
	// opponent), every listener whose build says ready there (kCapRoomReady), the first one ready
	// starting it (a listener starts one one-way trip after its ready, which only works if the
	// owner starts on that ready; the others join where it is, which is quick now).
	bool WaitedFor(uint64_t id)
	{
		if (const uint64_t opp = Opponent()) return id == opp;
		if (MatchContext()) return false;
		// Not one busy in a match: it follows its match's decider, never this song (review 12-24:
		// the owner stood 3 s on every pick for a listener off in a match).
		auto p = g_peers.find(id);
		return p != g_peers.end() && (p->second.flags & 2) && !(p->second.flags & kHelloBusy) && (p->second.caps & kCapRoomReady) && !IsBlocked(id);
	}
	// A listener in the room whose build (9.0) does not say ready there the way this one waits for:
	// told a song is on hold, it says ready and starts it on its own one one-way trip later, while
	// this side goes on waiting for the others (review 12-24: up to 3 s ahead of everyone).
	bool OldListenerInRoom()
	{
		if (MatchContext()) return false;
		for (const auto& kv : g_peers)
			if ((kv.second.flags & 2) && !(kv.second.flags & kHelloBusy) && kv.second.caps == 0 && !IsBlocked(kv.first)) return true;
		return false;
	}
	std::vector<uint64_t> Waited()
	{
		std::vector<uint64_t> out;
		for (const auto& kv : g_peers) if (WaitedFor(kv.first)) out.push_back(kv.first);
		return out;
	}

	// Every listener waited for said it cannot play the pending song: nobody left to wait for.
	bool AllWaitedDeclined()
	{
		const std::vector<uint64_t> waited = Waited();
		if (waited.empty()) return false;
		for (uint64_t id : waited) if (!g_pending.declined.count(id)) return false;
		return true;
	}

	void StartPending(const char* why)
	{
		if (!g_pending.active) return;
		LOG(1, "[MusicShare] starting %s (%s, %.1f s after it was picked)\n", g_pending.title.c_str(), why, (g_frame - g_pending.startFrame) / 60.0);
		std::function<void()> play = std::move(g_pending.play);
		g_lastNowKey = g_pending.key;
		g_holdKey = g_pending.key;
		g_holdUntil = g_frame + 120;
		g_pending = Pending();
		if (play) play();
	}

	std::vector<uint64_t> Listeners()
	{
		std::vector<uint64_t> out;
		for (const auto& kv : g_peers)
			if ((kv.second.flags & 2) && !IsBlocked(kv.first)) out.push_back(kv.first);
		return out;
	}

	// A "now" to one player: a song still being made (kNowEarly) is Kind_Preparing to a build
	// without kCapEarly, as it was before (it would fetch the early name, find the hash wrong and
	// drop the song).
	void SendNow(uint64_t id, const NowMsg& m)
	{
		if (m.flags & kNowEarly)
		{
			auto peer = g_peers.find(id);
			if (peer == g_peers.end() || !(peer->second.caps & kCapEarly))
			{
				NowMsg old = m;
				old.kind = Kind_Preparing;
				old.flags &= ~kNowEarly;
				memset(old.hash, 0, sizeof(old.hash));
				old.size = 0;
				old.seconds = 0;
				memset(old.srcPrint, 0, sizeof(old.srcPrint));
				Send(id, Msg_Now, &old, sizeof(old));
				return;
			}
		}
		Send(id, Msg_Now, &m, sizeof(m));
	}

	void Broadcast(const std::vector<IMPlayer>& room, uint8_t type, const void* p, size_t n)
	{
		for (const IMPlayer& pl : room)
		{
			const uint64_t id = pl.steamID.ConvertToUint64();
			if (id != g_me && !IsBlocked(id)) Send(id, type, p, n);
		}
	}

	// The decider's chosen song, waiting: made ready here first (sent ready, read ahead), then
	// announced; the opponent says "ready" when it can start at once and starts one one-way trip
	// later, which is when their "ready" reaches this side and this side starts it (Receive).
	void PendingTick(const std::vector<IMPlayer>& room)
	{
		// The screen changed under it (a match started...): that choice belonged to the last one.
		if (g_pending.mode != Mode() || g_pending.state != State())
		{
			LOG(1, "[MusicShare] %s: dropped, the screen changed while it waited\n", g_pending.title.c_str());
			g_pending = Pending();
			JukeboxPlayer::CancelPreload();
			return;
		}
		if (Waited().empty()) { StartPending("nobody to wait for"); return; }
		// A 9.0 listener here: started at once, as a 9.0 owner does in a room (everyone joins it
		// where it is), so nobody runs ahead of the rest.
		if (OldListenerInRoom()) { StartPending("a 9.0 listener is in the room"); return; }
		if (AllWaitedDeclined()) { StartPending("every listener waited for said it cannot play it"); return; }
		if (g_pending.forced) { StartPending("started by hand"); return; }
		if (g_frame - g_pending.startFrame > kSyncTimeoutFrames) { StartPending("10 s passed"); return; }
		if (g_pending.announced && g_frame - g_pending.announceFrame > kSyncWaitFrames) { StartPending("3 s passed since it was announced"); return; }
		NowMsg m;
		{
			FactsScope facts;   // files: from the scans' table (not known yet: it waits)
			static FactsHold s_hold;
			FillNow(m, g_pending.key);
			if (s_hold.Hold()) return;
			const bool ownReady = ((m.kind == Kind_Game && Known(m.gameHash)) || m.kind == Kind_Shared) && ReadyToStart(g_pending.key);
			if (!ownReady)
				return;   // not announced before this side can start it at once
		}
		if (!g_pending.announced)
		{
			LOG(1, "[MusicShare] %s ready here (%.1f s): waiting for %d listener(s)' ready\n", g_pending.title.c_str(), (g_frame - g_pending.startFrame) / 60.0,
				(int)Waited().size());
			g_pending.announceFrame = g_frame;
		}
		g_pending.announced = true;
		m.seq = g_pending.seq;
		m.flags |= kNowPending;
		if (memcmp(&m, &g_lastNow, kNowIdentity) != 0 || g_frame - g_lastNowFrame >= 60)
		{
			g_lastNow = m;
			g_lastNowFrame = g_frame;
			for (const IMPlayer& pl : room)
			{
				const uint64_t id = pl.steamID.ConvertToUint64();
				if (id != g_me && !IsBlocked(id)) SendNow(id, m);
			}
		}
	}

	void DeciderTick(const std::vector<IMPlayer>& room)
	{
		if (g_pending.active)
		{
			PendingTick(room);
			return;
		}
		const JukeboxUi::NowState nowState = JukeboxUi::NowPlayingState();
		// Bang's theme or an Astral played per player: each side's game plays the performer's
		// song itself (the overlay), so it is not a song of the decider's to follow. Said as it
		// was (it read as the decider's own replacement of that theme before: "Kam plays MUST
		// DIE" while the opponent's Bang played HEAVY DAY, Kam/Heythan 12-20 19:52).
		if (nowState.overlay)
			return;
		const std::string key = nowState.key;
		// A song just started together still loading: not a change back to the old one.
		if (g_frame < g_holdUntil && key != g_holdKey)
			return;
		// A song only goes out once it has played for half a second: what "now playing" reads
		// while a screen changes its song can flicker through another for a few frames, and each
		// announced song costs both sides (made ready here, fetched there).
		static std::string s_candidate;
		static uint32_t s_since = 0;
		if (key != s_candidate)
		{
			s_candidate = key;
			s_since = g_frame;
			// Its file looked at now, in the background, so its fingerprint is at hand when it goes out.
			if (const JukeboxLibrary::Cd* cd = key.empty() ? nullptr : JukeboxLibrary::FindCd(key))
				if (!cd->path.empty()) { FactsScope facts; AskFacts(cd->path); LoadPrints(); }
		}
		if (key != g_lastNowKey && g_frame - s_since < 30)
			return;
		NowMsg m;
		{
			FactsScope facts;   // files: from the scans' table (not known yet: it waits)
			static FactsHold s_hold;
			FillNow(m, key);
			if (s_hold.Hold()) return;
		}
		m.seq = g_lastNow.seq;
		// Where it is: a listener joining now (or a spectator) starts it there, not at 0:00.
		{
			const JukeboxUi::NowState st = JukeboxUi::NowPlayingState();
			if (st.key == key && st.length > 0.0)
			{
				m.posMs = (uint32_t)(std::fmod((std::max)(0.0, st.played), st.length) * 1000.0);
				m.lengthMs = (uint32_t)(st.length * 1000.0);
			}
		}
		if (!key.empty() && JukeboxUi::NowPlayingState().key == key && JukeboxPlayer::IsPaused())
			m.flags |= kNowPaused;
		{
			std::string cue; double a = 0, b = 0;
			if (GetMusicManager().IsInMatch() && JukeboxPlayer::OverlayGameSong(cue, a, b)) m.flags |= kNowOverlay;
		}
		{
			const double match = GetMusicManager().MatchElapsedMs();
			m.matchMs = match >= 0.0 ? (uint32_t)match + 2 : GetMusicManager().IsInMatch() ? 1 : 0;
		}
		// A match starting is said at once: a spectator measures its screen against it.
		const bool changed = key != g_lastNowKey || memcmp(((char*)&m) + 4, ((char*)&g_lastNow) + 4, kNowIdentity - 4) != 0
			|| (std::min)(m.matchMs, 2u) != (std::min)(g_lastNow.matchMs, 2u);
		if (key != g_lastNowKey) m.seq = ++g_seq;
		if (!changed && g_frame - g_lastNowFrame < 120)
			return;
		g_lastNowKey = key;
		g_lastNow = m;
		g_lastNowFrame = g_frame;
		for (const IMPlayer& p : room)
		{
			const uint64_t id = p.steamID.ConvertToUint64();
			if (id != g_me && !IsBlocked(id))
				SendNow(id, m);
		}
	}

	// ---- The plan (decider) -------------------------------------------------------------------
	PlanMsg g_lastPlan = {};
	uint32_t g_lastPlanFrame = 0;

	// early: may a song still being made be named by its early name (kOpenerEarly)? Set when it is.
	bool FillEntry(PlanEntry& e, const std::string& key, bool* early = nullptr)
	{
		const bool allowEarly = early != nullptr;
		if (early) *early = false;
		memset(&e, 0, sizeof(e));
		if (FillRelay(key, e.kind, e.hash, e.size, e.source, e.srcPrint, nullptr))
		{
			const Relay* r = key.rfind("shared:", 0) == 0 ? FindRelay(key.substr(7)) : nullptr;
			const JukeboxLibrary::Cd* own = r ? nullptr : JukeboxLibrary::FindCd(key);
			PutString(e.title, sizeof(e.title), r ? r->title : own ? own->title : std::string());
			return true;
		}
		const JukeboxLibrary::Cd* cd = JukeboxLibrary::FindCd(key);
		if (!cd) return false;
		PutString(e.title, sizeof(e.title), cd->title);
		if (!Shareable(cd))
		{
			e.kind = Kind_Game;
			PutString(e.key, sizeof(e.key), key);
			return GameFingerprint(cd->path, e.gameHash);
		}
		std::shared_ptr<Out> out = EnsureOut(key);
		if (out && TellEarly(*out) && allowEarly)
		{
			e.kind = Kind_Shared;
			memcpy(e.hash, out->temp.data(), 32);
			e.size = (uint32_t)out->blob.size();
			if (cd->mine) GameFingerprint(cd->path, e.srcPrint);
			out->toldEarly = true;
			*early = true;
			return true;
		}
		if (!out || out->state != 1 || TellEarly(*out)) return false;   // still being made ready: told once it is
		e.kind = Kind_Shared;
		memcpy(e.hash, out->hash.data(), 32);
		e.size = (uint32_t)out->blob.size();
		if (cd->mine) GameFingerprint(cd->path, e.srcPrint);
		return true;
	}

	void PlanTick(const std::vector<IMPlayer>& room)
	{
		if (!AnyoneListening() || g_pending.active || g_lastNowKey.empty() || g_lastNow.kind == Kind_None) return;
		if (JukeboxUi::NowPlayingState().key != g_lastNowKey) return;
		std::vector<std::string> keys;
		PlanMsg plan = {};
		plan.nowSeq = g_lastNow.seq;
		if (GetMusicManager().IsInMatch())
		{
			plan.where = Plan_Match;
			const int next = GetMusicManager().PeekNextTrack();
			if (next >= 0)
			{
				const std::string k = JukeboxLibrary::CdOfTrackId(next);
				if (k.empty()) return;   // a track the Jukebox has no CD for: say nothing
				keys.push_back(k);
			}
		}
		else
		{
			if (!JukeboxPlayer::IsActive() || JukeboxPlayer::CurrentKey() != g_lastNowKey) return;
			plan.where = Plan_Menus;
			for (const JukeboxPlayer::Source& src : JukeboxPlayer::Upcoming(kPlanMax)) keys.push_back(src.key);
		}
		{
			FactsScope facts;   // files: from the scans' table (not known yet: it waits)
			static FactsHold s_hold;
			for (const std::string& k : keys)
			{
				if (plan.count >= kPlanMax || !FillEntry(plan.e[plan.count], k)) break;
				++plan.count;
			}
			if (s_hold.Hold()) return;
		}
		if (!keys.empty() && plan.count == 0) return;   // the next one is not ready to tell yet
		if (memcmp(&plan, &g_lastPlan, sizeof(plan)) == 0 && g_frame - g_lastPlanFrame < 120) return;
		if (memcmp(&plan, &g_lastPlan, sizeof(plan)) != 0)
			LOG(1, "[MusicShare] plan after %s: %d song(s)%s\n", g_lastNowKey.c_str(), plan.count, plan.count ? "" : " (it repeats)");
		g_lastPlan = plan;
		g_lastPlanFrame = g_frame;
		for (const IMPlayer& p : room)
		{
			const uint64_t id = p.steamID.ConvertToUint64();
			if (id != g_me && !IsBlocked(id))
				Send(id, Msg_Plan, &plan, sizeof(plan));
		}
	}

	// ---- The match's first song (decider) ------------------------------------------------------
	std::string g_testOpenerFor;   // TestLink "share.openerfor <ost key>": the match's game song
	OpenerMsg g_lastOpener = {};
	uint32_t g_lastOpenerFrame = 0;

	void OpenerTick(const std::vector<IMPlayer>& room)
	{
		if (!AnyoneListening() || GetMusicManager().IsInMatch()) return;
		std::string key, forGame;
		const int pick = GetMusicManager().PredictOpener();
		if (pick >= 0)
			key = JukeboxLibrary::CdOfTrackId(pick);
		else
		{
			// No rotation: the game's song for the match, as this side hears it (its
			// replacement, or the song itself).
			const char* from = "nothing";
			if (!g_testOpenerFor.empty())
				forGame = g_testOpenerFor, from = "a test command";   // TestLink: no character select on a teleport
			else
				forGame = ComingMatchGameSong(&from);
			static std::string s_lastFor;
			if (forGame != s_lastFor)
			{
				s_lastFor = forGame;
				int raw = -1;
				const int online = MusicManager::OnlineMatchGameSong(&raw);
				LOG(1, "[MusicShare] the coming match's game song: %s, from %s (online setting 0x%X%s, music cursor %d)\n",
					forGame.empty() ? "not known" : forGame.c_str(), from, raw,
					online >= 0 ? " decided" : MusicManager::OnlineMatchSettingStale() ? " left from the last match" : "", MusicCatalog::RawSelectedId());
			}
			if (forGame.rfind("ost:", 0) != 0) forGame.clear();
			if (!forGame.empty())
			{
				key = JukeboxLibrary::NextLoadInsteadOf(forGame);   // what the game will load, not what is asked for
				if (key.empty()) key = forGame;
			}
		}
		OpenerMsg o = {};
		bool early = false;
		if (!key.empty())
		{
			FactsScope facts;   // files: from the scans' table (not known yet: it waits)
			static FactsHold s_hold;
			const bool filled = FillEntry(o.e, key, &early);
			if (s_hold.Hold()) return;
			if (!filled) return;   // not ready to tell yet
			o.have = early ? kOpenerEarly : 1;
			PutString(o.forGame, sizeof(o.forGame), forGame);
		}
		if (memcmp(&o, &g_lastOpener, sizeof(o)) == 0 && g_frame - g_lastOpenerFrame < 120) return;
		if (memcmp(&o, &g_lastOpener, sizeof(o)) != 0)
			LOG(1, "[MusicShare] the next match opens on %s%s\n", o.have ? key.c_str() : "the game's own song",
				early ? " (still being made ready: sent as it is made, to the builds that take that)" : "");
		g_lastOpener = o;
		g_lastOpenerFrame = g_frame;
		for (const IMPlayer& p : room)
		{
			const uint64_t id = p.steamID.ConvertToUint64();
			if (id == g_me || IsBlocked(id)) continue;
			// An early name only to builds that know it is one (an older build would fetch it, find
			// its hash wrong and drop it): they are told once it is made, as before.
			auto peer = g_peers.find(id);
			if (early && (peer == g_peers.end() || !(peer->second.caps & kCapEarly))) continue;
			Send(id, Msg_Opener, &o, sizeof(o));
		}
	}

	// A song told under its early name is made: its real hash, to the builds that take early names
	// (they check the song against it once it is all there, and know it by either name).
	void NamedTick(const std::vector<IMPlayer>& room)
	{
		for (auto& kv : g_outbox)
		{
			Out& o = *kv.second;
			if (!o.toldEarly || o.named || o.state != 1 || !o.hasTemp) continue;
			o.named = true;
			g_madeNames[Hex(o.temp.data())] = o.hash;
			NamedMsg n;
			memcpy(n.temp, o.temp.data(), 32);
			memcpy(n.hash, o.hash.data(), 32);
			n.size = (uint32_t)o.blob.size();
			int told = 0;
			for (const IMPlayer& p : room)
			{
				const uint64_t id = p.steamID.ConvertToUint64();
				auto peer = g_peers.find(id);
				if (id == g_me || IsBlocked(id) || peer == g_peers.end() || !(peer->second.caps & kCapEarly)) continue;
				if (Send(id, Msg_Named, &n, sizeof(n))) ++told;
			}
			LOG(1, "[MusicShare] %s is made: its hash %s (early name %s) told to %d player(s)\n", o.title.c_str(), o.hex.substr(0, 12).c_str(),
				Hex(o.temp.data()).substr(0, 12).c_str(), told);
		}
	}

	// ---- The listener's side ------------------------------------------------------------------
	struct DeciderView
	{
		uint64_t id = 0;
		std::string name;
		NowMsg now = {};
		bool have = false;
		uint32_t frame = 0;
		uint32_t posMs = 0, lengthMs = 0;   // the last position heard, and when (NowClockMs)
		double posClock = 0.0;
		double posTripMs = 0.0;             // how long that "now" took to get here (estimated)
		double heardMs = 0.0;               // when this song of theirs was first heard of (NowMs)
		double screenSinceMs = 0.0;         // when they last said another screen (kNowScreenMask; NowMs)
	};
	DeciderView g_decider;
	// The song the room's host played in the room, kept while they are off in a match: this side
	// plays it then (the game's own pick of room song may not be the host's), once (review 12-15).
	NowMsg g_hostRoomNow = {};
	bool g_haveHostRoomNow = false;
	uint32_t g_hostRoomPlayedSeq = 0;

	// Byte ranges [a, b) held, sorted and merged: a song arrives where it is needed first (the
	// decider's position, 2026-12-22), not from its start, so what is here has holes.
	struct Ranges
	{
		std::map<size_t, size_t> r;   // start -> end
		void Add(size_t a, size_t b)
		{
			if (a >= b) return;
			auto it = r.upper_bound(a);
			if (it != r.begin())
			{
				auto p = std::prev(it);
				if (p->second >= a) { a = p->first; b = (std::max)(b, p->second); it = r.erase(p); }
			}
			while (it != r.end() && it->first <= b) { b = (std::max)(b, it->second); it = r.erase(it); }
			r[a] = b;
		}
		// The end of the run held from x (x itself when x is not held).
		size_t RunEnd(size_t x) const
		{
			auto it = r.upper_bound(x);
			if (it == r.begin()) return x;
			--it;
			return it->second > x ? it->second : x;
		}
		bool Has(size_t x) const { return RunEnd(x) > x; }
		bool Covers(size_t a, size_t b) const { return a >= b || RunEnd(a) >= b; }
		// The first byte not held at or after x (limit when everything up to limit is).
		size_t GapFrom(size_t x, size_t limit) const { const size_t e = RunEnd(x); return e < limit ? e : limit; }
		size_t Total() const { size_t n = 0; for (const auto& kv : r) n += kv.second - kv.first; return n; }
	};

	// Calls fn(a, b) for every stretch held in `have` and not in `done`.
	template <class F> void ForEachMissing(const Ranges& have, const Ranges& done, F fn)
	{
		for (const auto& run : have.r)
		{
			size_t at = run.first;
			while (at < run.second)
			{
				const size_t heldTo = done.RunEnd(at);
				if (heldTo > at) { at = heldTo; continue; }
				auto next = done.r.upper_bound(at);
				const size_t to = next == done.r.end() ? run.second : (std::min)(run.second, next->first);
				fn(at, to);
				at = to;
			}
		}
	}

	struct Incoming
	{
		bool active = false;
		uint64_t from = 0;
		Hash hash{};
		uint32_t size = 0;
		// The whole song's size from the start; `got` says which bytes are here.
		std::shared_ptr<std::vector<uint8_t>> data = std::make_shared<std::vector<uint8_t>>();
		std::string title;
		uint32_t lastFrame = 0;
		bool forPlay = false;   // false: fetched ahead
		// Streaming: the header checked as soon as it is here, each ADPCM block made valid as
		// soon as it is whole, and playback started once enough is buffered.
		bool headerOk = false;
		BlobHeader header{};
		Ranges got;                             // blob bytes here
		Ranges clean;                           // whole ADPCM blocks here and checked (blob offsets)
		std::vector<std::pair<size_t, size_t>> fresh;   // arrived since the blocks were last looked at
		// Where the sender's pieces go on from (the range it is working through), the last ask.
		size_t cursor = 0, wantAt = 0;
		double wantMs = 0.0;
		bool arrivedSinceWant = false;
		double askedMs = 0.0;                   // when this fetch began
		double rateMs = 0.0;
		size_t rateBytes = 0;
		double rate = 0.0;                      // bytes a second arriving
		uint32_t gen = 0;                       // which fetch this is (a worker's answer for an older one is stale)
		// Asked for by an early name (kNowEarly): the sender is still making it. Its hash is
		// checked against the real one the sender says (Msg_Named), or worked out here.
		bool early = false;
		// Underruns: playback reached a stretch not here yet (it plays silent there and keeps time).
		bool starved = false;
		double starvedAt = 0.0, starvedSince = 0.0, starvedTotal = 0.0;
		int starvedCount = 0;
	};
	Incoming g_in;
	uint32_t g_inGenNext = 0;


	// A song playing while it arrives: the bytes after what its .pac held when playback started
	// are written into the playing buffer (JukeboxPlayer's in the menus, the game's slot buffer
	// in a match) as they come. Lives on a little after the last byte, for a player still loading.
	struct Stream
	{
		bool active = false;
		std::string key, hex;
		std::shared_ptr<std::vector<uint8_t>> data;
		Ranges ready;              // blob bytes checked and ready to copy (whole blocks)
		size_t audioBytes = 0;
		Ranges provisional;        // what the .pac had when it was written
		size_t pacAudioStart = 0;  // where the audio starts in the .pac
		unsigned jbInstance = 0; Ranges jbPushed;
		unsigned mmSerial = 0; Ranges mmPushed;
		uint32_t endFrame = 0;     // after the last byte: give up pushing after a while
	};
	Stream g_stream;

	// Songs checked and written on a worker, handed back to the game thread.
	struct Done { bool ok = false; bool hashBad = false; std::string hex, title; Entry entry; std::string why; std::string real; };
	std::mutex g_doneLock;
	std::vector<Done> g_done;
	std::atomic<int> g_storing{ 0 };
	bool g_publishLater = false;   // TakeDone: a song finished in a match, published once it is over
	std::set<std::string> g_finishing;   // songs whole and being checked and stored (by hash)

	// A song starting to play while it arrives, its provisional .pac written on the worker.
	struct Started { std::string hex; uint32_t gen = 0; Ranges have; size_t pacSize = 0; bool ok = false; std::string err; };
	std::vector<Started> g_started;      // under g_doneLock
	std::string g_startPending;          // the song whose provisional .pac is being written

	// One worker writes and checks received songs, in the order asked: a provisional .pac (a
	// song playing while it arrives) is written before the same song's whole .pac, and a few MB
	// written or hashed never hold up a frame. Normal I/O priority: a song about to play waits
	// on it.
	std::mutex g_fileLock;
	std::deque<std::function<void()>> g_fileJobs;
	bool g_fileWorker = false;           // under g_fileLock

	void FileWorker()
	{
		for (;;)
		{
			std::function<void()> job;
			{
				std::lock_guard<std::mutex> g(g_fileLock);
				if (g_fileJobs.empty()) { g_fileWorker = false; return; }
				job = std::move(g_fileJobs.front());
				g_fileJobs.pop_front();
			}
			try { job(); }
			catch (...) {}
		}
	}

	bool PostFileJob(std::function<void()> job)
	{
		try
		{
			std::lock_guard<std::mutex> g(g_fileLock);
			g_fileJobs.push_back(std::move(job));
			if (!g_fileWorker)
			{
				std::thread(FileWorker).detach();
				g_fileWorker = true;
			}
			return true;
		}
		catch (...) { return false; }
	}

	std::string g_syncTarget;         // what listening along plays now
	uint32_t g_readySeq = 0;          // the decider's song this side said it is ready to start
	uint32_t g_startSeq = 0;          // ...and starts at g_startAt (one one-way trip after saying so)
	double g_startAt = 0.0;           // ms (QueryPerformanceCounter): frames would round it up
	std::string g_startTarget;
	uint8_t g_startScreen = 0;        // this side's screen when it said ready (the start needs it still)
	uint32_t g_appliedSeq = 0;
	uint32_t g_lastTry = 0;
	int g_tries = 0;
	bool g_override = false;          // the listener picked something else
	// ...because it left the party on purpose (LeaveParty: Next, Stop, "just for me", Kam 12-29).
	// Unlike a guessed override it lasts until "Listen along" (or the room ends): a match start
	// does not bring it back, nor does the owner's next song.
	bool g_leftByChoice = false;
	bool g_ownPause = false;          // this side paused the song itself while listening along (stays in the party)
	uint32_t g_ownChoiceFrame = 0;    // when this side last picked something itself (NoteOwnChoice)
	uint32_t g_syncedFrame = 0;       // ...and when it was last in sync
	bool g_wasSynced = false;
	uint32_t g_syncedSeq = 0;
	int g_syncedMode = -1, g_syncedState = -1;

	int Mode() { return g_gameVals.pGameMode ? *g_gameVals.pGameMode : -1; }
	int State() { return g_gameVals.pGameState ? *g_gameVals.pGameState : -1; }

	// ---- Which screen a song belongs to (see kNowScreenMask) -------------------------------------
	uint8_t ScreenHere()
	{
		const int st = State();
		if (st == GameState_CharacterSelectionScreen) return Screen_Css;
		if (st == GameState_VersusScreen) return Screen_Versus;
		if (st == GameState_InMatch)
		{
			if (g_gameVals.pMatchState && *g_gameVals.pMatchState == MatchState_VictoryScreen) return Screen_Results;
			return GetMusicManager().MatchStarted() ? Screen_Match : Screen_MatchLoading;
		}
		if (st == GameState_VictoryScreen || st == GameState_VictoryScreen1 || st == GameState_VictoryScreen2) return Screen_Results;
		return Screen_Other;
	}

	const char* ScreenName(uint8_t s)
	{
		static const char* const names[8] = { "unknown", "changing screens", "menus", "character select", "versus screen", "match loading", "match", "victory screen" };
		return names[s & 7];
	}

	uint8_t g_screen = Screen_Unknown;   // this side's screen, as of the last NoteScreen
	uint32_t g_screenFrame = 0;          // when it changed to it
	double g_screenMs = 0.0;             // the same, NowMs
	double g_screenLeftMs[8] = {};       // when this side last left each screen (NowMs)
	std::string g_screenKey;             // the song playing here...
	uint32_t g_screenKeyFrame = 0;       // ...since

	// Each update (before the decider's and the listener's ticks).
	void NoteScreen()
	{
		const uint8_t s = ScreenHere();
		if (s != g_screen)
		{
			g_screenLeftMs[g_screen & 7] = NowMs();
			g_screen = s;
			g_screenFrame = g_frame;
			g_screenMs = NowMs();
		}
		const std::string key = JukeboxUi::NowPlayingState().key;
		if (key != g_screenKey)
		{
			g_screenKey = key;
			g_screenKeyFrame = g_frame;
		}
	}

	// The decider's side: the screen `key` is this side's song for. A song still playing from the
	// screen before says "changing screens" until this screen starts its own (or keeps it 10 s).
	uint8_t SongScreen(const std::string& key)
	{
		const uint8_t here = ScreenHere();
		if (here != g_screen || here == Screen_MatchLoading) return here == Screen_MatchLoading ? here : (uint8_t)Screen_Changing;
		if (key.empty() || key != g_screenKey) return here;   // not what plays here: picked on this screen (a pending pick)
		if (g_screenKeyFrame >= g_screenFrame) return here;   // started on this screen
		const uint32_t onScreen = g_frame - g_screenFrame;
		const JukeboxUi::NowState st = JukeboxUi::NowPlayingState();
		if (st.key == key && st.length > 0.0 && st.played >= 0.0 && st.played * 60.0 <= onScreen + 15.0)
			return here;                                       // the same song, started again by this screen
		if (onScreen >= 600) return here;                      // this screen kept it
		return Screen_Changing;
	}

	// The listener's side: whether the decider's "now" is a song of the screen this side is on.
	bool NowForThisScreen(const NowMsg& m, std::string* why)
	{
		const uint8_t theirs = (uint8_t)((m.flags & kNowScreenMask) >> kNowScreenShift);
		const uint8_t here = g_screen;
		// This side's song just stopped by itself: the game tears a screen down (and stops its
		// song) a few frames before it says the next one (TestLink 12-24: the menu song ended,
		// the decider's menu song was played again at once, then the versus screen came).
		if (g_screenKey.empty() && g_frame - g_screenKeyFrame < 45)
		{
			if (why) *why = "this side's song just stopped (a screen may be loading)";
			return false;
		}
		if (theirs != Screen_Unknown)
		{
			// The same screen, but the one this side already left: their last match while this
			// side is in the rematch (TestLink 12-24: the rematch joined the last match's song
			// 63 s in). The room is one screen for as long as it lasts.
			if (theirs == here && here != Screen_Other && g_decider.screenSinceMs < g_screenLeftMs[here])
			{
				if (why) *why = FormatText("theirs is the %s this side already left", ScreenName(theirs));
				return false;
			}
			if (theirs == here) return true;
			if (why) *why = FormatText("theirs is for the %s, this side is on the %s", ScreenName(theirs), ScreenName(here));
			return false;
		}
		// A build that does not say its screen (9.0): what it does say of the match, ...
		if (here == Screen_Match && m.matchMs < 2)
		{
			if (why) *why = "this side's match has started, theirs has not";
			return false;
		}
		if ((here == Screen_Other || here == Screen_Css || here == Screen_Versus) && m.matchMs >= 1)
		{
			if (why) *why = "they are still in the match";
			return false;
		}
		// ... and a song heard of before this side's screen changed is the last screen's, for a while.
		if (g_decider.heardMs < g_screenMs && g_frame - g_screenFrame < kOldScreenHoldFrames)
		{
			if (why) *why = FormatText("heard of before this side reached the %s", ScreenName(here));
			return false;
		}
		return true;
	}

	void RemoveProvisional(const std::string& hex);

	struct Partial { std::shared_ptr<std::vector<uint8_t>> data; uint32_t size = 0; uint64_t from = 0; Ranges got; };
	std::map<std::string, Partial> g_partials;   // fetches set aside for a song needed now, by hash

	void CancelIncoming()
	{
		if (!g_in.active) return;
		// A song playing while it arrived and now never will: off the shelf (what played stays).
		const std::string hex = Hex(g_in.hash.data());
		if (g_stream.active && g_stream.hex == hex && !g_stream.endFrame)
		{
			g_stream = Stream();
			RemoveProvisional(hex);
		}
		if (g_in.from)
		{
			CancelMsg c;
			memcpy(c.hash, g_in.hash.data(), 32);
			Send(g_in.from, Msg_Cancel, &c, sizeof(c));
		}
		g_in = Incoming();
	}

	// Asks the sender for the song from `offset` on. Every build's sender takes a Want for the
	// song it is sending as "go on from there" (to the song's end), so the listener steers what
	// comes next with it, old senders included (SteerIncoming).
	void SendWant(size_t offset)
	{
		WantMsg w;
		memcpy(w.hash, g_in.hash.data(), 32);
		w.size = g_in.size;
		w.offset = (uint32_t)offset;
		g_in.cursor = g_in.wantAt = offset;
		g_in.wantMs = NowMs();
		g_in.arrivedSinceWant = false;
		if (g_in.from) Send(g_in.from, Msg_Want, &w, sizeof(w));
	}

	void Want(uint64_t from, const uint8_t* hash, uint32_t size, const std::string& title, bool forPlay)
	{
		if (size < sizeof(BlobHeader) || size > kMaxBlob) return;
		// Whole and being checked and stored (a file job): asking for it again fetched all of it
		// a second time, the frames between "all of it here" and "stored" (12-23 TestLink: an
		// 11 MB song sent twice, 77 s of the link; in a match at 40 KB/s, four and a half minutes).
		const std::string other = OtherName(Hex(hash));
		if (g_finishing.count(Hex(hash)) || (!other.empty() && g_finishing.count(other))) return;
		if (g_in.active)
		{
			// The same song by its other name (its early name, or the real hash said since).
			if (SameSong(Hex(g_in.hash.data()), Hex(hash))) { g_in.forPlay = g_in.forPlay || forPlay; return; }
			if (g_in.forPlay && !forPlay) return;   // a song to play goes before one fetched ahead
			// Set aside, kept, to go on from what is here the next time it is wanted (a song that
			// was to play too: nothing that came is fetched twice).
			if (g_in.got.Total() > sizeof(BlobHeader))
			{
				g_partials[Hex(g_in.hash.data())] = { g_in.data, g_in.size, g_in.from, g_in.got };
				while (g_partials.size() > 6) g_partials.erase(g_partials.begin());
			}
			CancelIncoming();
		}
		Incoming in;
		// A fetch set aside under its other name goes on under that name (the sender serves both).
		Hash wire;
		memcpy(wire.data(), hash, 32);
		if (!other.empty() && !g_partials.count(Hex(hash)) && g_partials.count(other)) Unhex(other, wire);
		hash = wire.data();
		{
			auto part = g_partials.find(Hex(hash));
			if (part != g_partials.end())
			{
				if (part->second.size == size && part->second.data && part->second.data->size() == size)
				{
					in.data = part->second.data;
					in.got = part->second.got;
					for (const auto& run : in.got.r) in.fresh.push_back(run);   // its blocks looked at again
				}
				g_partials.erase(part);
			}
		}
		if (in.data->size() != size)
		{
			try { in.data->assign(size, 0); }
			catch (...) { return; }
		}
		in.active = true;
		in.gen = ++g_inGenNext;
		in.from = from;
		memcpy(in.hash.data(), hash, 32);
		in.size = size;
		in.title = title;
		in.forPlay = forPlay;
		in.lastFrame = g_frame;
		in.askedMs = NowMs();
		in.early = g_earlyNames.count(Hex(hash)) != 0;
		g_in = std::move(in);
		// The header first (one piece: the song's format), then where it is needed (SteerIncoming).
		const size_t at = g_in.got.Covers(0, sizeof(BlobHeader)) ? g_in.got.GapFrom(0, size) : 0;
		if (at) LOG(1, "[MusicShare] %s: going on from what is here (%u of %u KB)\n", title.c_str(), (unsigned)(g_in.got.Total() / 1024), size / 1024);
		SendWant(at);
		auto src = g_peers.find(from);
		LOG(1, "[MusicShare] fetching %s (%u KB)%s from %s%s\n", title.c_str(), size / 1024, forPlay ? "" : " ahead",
			src != g_peers.end() ? src->second.name.c_str() : "?", g_in.early ? " (still being made there: as it is made)" : "");
	}

	void Finished();

	// A piece of the song arriving (from its sender, or the self test), kept where it belongs. Only
	// bytes not here yet are taken: a block already checked is never written again.
	void AcceptBytes(size_t offset, const uint8_t* p, size_t n)
	{
		if (!g_in.active || offset >= g_in.size || n > g_in.size - offset || g_in.data->size() != g_in.size) return;
		uint8_t* dst = g_in.data->data();
		const size_t end = offset + n;
		size_t at = offset;
		while (at < end)
		{
			const size_t held = g_in.got.RunEnd(at);
			if (held > at) { at = (std::min)(held, end); continue; }
			auto next = g_in.got.r.upper_bound(at);
			const size_t to = next == g_in.got.r.end() ? end : (std::min)(end, next->first);
			memcpy(dst + at, p + (at - offset), to - at);
			g_in.got.Add(at, to);
			g_in.fresh.push_back({ at, to });
			at = to;
		}
		if (offset == g_in.cursor) { g_in.cursor = end; g_in.arrivedSinceWant = true; }
		g_in.lastFrame = g_frame;
		if (g_in.got.Covers(0, g_in.size)) Finished();
	}

	// The header, as soon as it is here: everything Validate checks but the total hash.
	bool HeaderOk(const BlobHeader& h, uint32_t total)
	{
		if (h.magic != kBlobMagic || h.version != kBlobVersion || (h.channels != 1 && h.channels != 2) || h.blockPerChannel != Adpcm::kBlockPerChannel)
			return false;
		if (h.rate != 22050 && h.rate != 32000 && h.rate != 44100 && h.rate != 48000)
			return false;
		const uint32_t block = Adpcm::kBlockPerChannel * h.channels;
		if (h.audioBytes == 0 || h.audioBytes > kMaxAudioBytes || h.audioBytes % block != 0)
			return false;
		const uint64_t blocks = h.audioBytes / block, spb = Adpcm::SamplesPerBlock(Adpcm::kBlockPerChannel);
		if (h.durationSamples == 0 || h.durationSamples > blocks * spb || h.durationSamples <= (blocks - 1) * spb || h.durationSamples / h.rate > kMaxSeconds)
			return false;
		const bool art = h.artW != 0 || h.artH != 0;
		if (art && (h.artW != kArtW || h.artH != kArtH))
			return false;
		const size_t base = sizeof(BlobHeader) + (size_t)h.audioBytes;
		return art ? (total >= base + 8 && total <= base + kArtWireMax) : total == base;
	}

	void RemoveProvisional(const std::string& hex)
	{
		auto it = std::find_if(g_entries.begin(), g_entries.end(), [&](const Entry& e) { return e.hash == hex && e.streaming; });
		if (it == g_entries.end()) return;
		g_entries.erase(it);
		DeleteFileW(utf8_to_utf16(PacPath(hex)).c_str());
		Publish();
	}

	// ---- Where a song is needed (2026-12-22) ----------------------------------------------------
	// Kam 12-22: "his plays at 10 s and theirs 20 s later". A listener joins a song where the
	// decider is, but the song came from its start, so joining waited for everything before that
	// point (at a match's 40 KB/s, barely faster than the song plays, a minute). Now the header
	// comes first, then the song from where playback will start, then the rest after it, then
	// what is before it (the loop), and playback starts once a little is ready there, as much as
	// the measured rate needs.
	double AudioBytesPerSecond(const BlobHeader& h)
	{
		return (double)Adpcm::kBlockPerChannel * h.channels * h.rate / Adpcm::SamplesPerBlock(Adpcm::kBlockPerChannel);
	}
	size_t BlockBytes(const BlobHeader& h) { return (size_t)Adpcm::kBlockPerChannel * h.channels; }

	// The block holding that moment of the song, as a blob offset.
	size_t ByteAt(const BlobHeader& h, double seconds)
	{
		const size_t block = BlockBytes(h);
		if (seconds <= 0.0 || !h.rate || !block) return sizeof(BlobHeader);
		const uint64_t blocks = h.audioBytes / block;
		uint64_t n = (uint64_t)(seconds * h.rate / Adpcm::SamplesPerBlock(Adpcm::kBlockPerChannel));
		if (n >= blocks) n = blocks ? blocks - 1 : 0;
		return sizeof(BlobHeader) + (size_t)n * block;
	}

	// Bytes held within [a, b).
	size_t HeldWithin(const Ranges& r, size_t a, size_t b)
	{
		size_t n = 0;
		for (const auto& run : r.r)
		{
			const size_t x = (std::max)(a, run.first), y = (std::min)(b, run.second);
			if (y > x) n += y - x;
		}
		return n;
	}

	// Seconds of the song checked and ready from that moment on without a hole (a lot when the
	// rest of the song is here).
	double ReadyAhead(const BlobHeader& h, const Ranges& clean, double seconds)
	{
		const size_t audioEnd = sizeof(BlobHeader) + (size_t)h.audioBytes;
		const size_t at = ByteAt(h, seconds);
		const size_t end = (std::min)(clean.RunEnd(at), audioEnd);
		if (end <= at) return 0.0;
		if (end >= audioEnd) return 1e9;
		return (double)(end - sizeof(BlobHeader)) / AudioBytesPerSecond(h) - seconds;
	}

	double RttMs(uint64_t id)
	{
		auto p = g_peers.find(id);
		return p != g_peers.end() ? p->second.rttMs : 0.0;
	}

	// How much must be ready ahead of where playback starts before a song still arriving plays:
	// arriving well faster than it plays, under a second (plus the link's jitter); barely faster,
	// a little more; slower than it plays, enough that the rest still keeps ahead of playback to
	// the end (what the download needs beyond the music left).
	double BufferNeeded(double rate, double need, double leftBytes, double rttMs)
	{
		if (rate <= 0.0 || need <= 0.0) return 1e9;
		const double k = rate / need;
		double base = 0.6 + (std::min)(1.0, rttMs / 1000.0 * 2.0);
		if (k < 1.5) base += 0.5;
		if (k < 1.15) base += 0.5;
		const double deficit = leftBytes / rate - leftBytes / need;   // > 0 only when slower than it plays
		return base + (std::max)(0.0, deficit);
	}

	// The rate a fetch will arrive at: measured on it, else the last measured from that player,
	// else a guess (a match sends at least kMatchSendRate; elsewhere Steam takes far more).
	double ExpectedRate()
	{
		if (g_in.rate > 0.0) return g_in.rate;
		auto p = g_peers.find(g_in.from);
		if (p != g_peers.end() && p->second.inRate > 0.0) return p->second.inRate;
		return GetMusicManager().IsInMatch() ? 40000.0 : 150000.0;
	}

	// How far past the decider's position to ask from, so that by the time playback reaches it
	// enough is ready there: the buffer at the expected rate, plus a round trip.
	double LeadSeconds(const BlobHeader& h)
	{
		const double need = AudioBytesPerSecond(h), rate = ExpectedRate(), rtt = RttMs(g_in.from);
		const double k = rate / need, buffer = BufferNeeded(rate, need, 0.0, rtt);
		const double lead = (k > 1.05 ? buffer / k : buffer) + rtt / 1000.0 + 0.15;
		return (std::min)(10.0, (std::max)(0.3, lead));
	}

	double DeciderPositionNow();

	// Where a song arriving would start playing: where the decider is in it (joining), or its
	// start (starting together). -1 when the decider does not play it now (fetched ahead).
	double PlayFromSeconds(const std::string& hex)
	{
		if (g_selfFeed && !g_in.from) return g_selfJoinAt;   // the self test
		if (!g_decider.have || g_decider.now.kind != Kind_Shared || !SameSong(Hex(g_decider.now.hash), hex)) return -1.0;
		if (g_decider.now.flags & kNowPending) return 0.0;
		const double pos = DeciderPositionNow();
		return pos >= 0.0 ? pos : 0.0;
	}

	// Each frame: the sender is asked again from where the song is needed next when what it sends
	// now is not that (it reached the end, it sends what is here, playback is further on, or a
	// hole before it is needed sooner). Steered only after the sender answered the last ask, so
	// pieces of the old range still on their way (kept: they are the song too) never cause another.
	void SteerIncoming()
	{
		if (!g_in.active || !g_in.from || !g_in.headerOk) return;
		const BlobHeader& h = g_in.header;
		const std::string hex = Hex(g_in.hash.data());
		const size_t size = g_in.size;
		const bool streaming = g_stream.active && g_stream.hex == hex;
		double pos = -1.0;
		// Not while the player loads it again (a join): the cue still playing is the last start of
		// it, whose clock said 80 s for a join at 62.7 s (12-23 TestLink), and the ask went there.
		if (streaming && !JukeboxPlayer::IsLoading())
		{
			const JukeboxUi::NowState st = JukeboxUi::NowPlayingState();
			if (st.key == g_stream.key && st.length > 0.0) pos = std::fmod((std::max)(0.0, st.played), st.length);
		}
		if (pos < 0.0 && g_in.forPlay) pos = PlayFromSeconds(hex);
		// Playing it and run out: from a round trip past playback (asked from playback itself, what
		// comes first is behind it by the time it lands).
		const double lead = !streaming ? LeadSeconds(h) : g_in.starved ? RttMs(g_in.from) / 1000.0 + 0.2 : 0.0;
		const size_t from = pos > 0.0 ? ByteAt(h, pos + lead) : sizeof(BlobHeader);
		size_t target = g_in.got.GapFrom(from, size);
		const bool wrapped = target >= size;
		if (wrapped) target = g_in.got.GapFrom(0, size);   // the rest is here: then what is before it
		if (target >= size) return;
		const double now = NowMs();
		if (!g_in.arrivedSinceWant && now - g_in.wantMs < 3000.0) return;   // the sender has not started on the last ask
		if (now - g_in.wantMs < 100.0) return;
		const size_t slack = (size_t)(std::max)(32768.0, ExpectedRate() * RttMs(g_in.from) / 1000.0 * 1.5);
		const bool stale = g_in.cursor >= size || g_in.got.Has(g_in.cursor);
		const bool early = !wrapped && pos > 0.0 && g_in.cursor < from && from - g_in.cursor > slack;
		const bool late = g_in.cursor > target && g_in.cursor - target > slack;
		if (!stale && !early && !late) return;
		LOG(1, "[MusicShare] %s: asking for it from %.1f s on (%s; playback at %.1f s%s; %u of %u KB here)\n", g_in.title.c_str(),
			target > sizeof(BlobHeader) ? (target - sizeof(BlobHeader)) / AudioBytesPerSecond(h) : 0.0,
			stale ? "what comes is here already" : early ? "playback is further on" : "a hole is needed sooner",
			pos, streaming ? ", playing it" : "", (unsigned)(g_in.got.Total() / 1024), size / 1024);
		SendWant(target);
	}

	// Copies what has arrived since into whatever plays the song now.
	void PushStream()
	{
		if (!g_stream.active) return;
		const uint8_t* blob = g_stream.data->data();
		std::vector<std::pair<size_t, size_t>> pieces;
		auto pacAt = [](size_t blobOffset) { return g_stream.pacAudioStart + (blobOffset - sizeof(BlobHeader)); };
		if (unsigned inst = JukeboxPlayer::StreamInstance(g_stream.key))
		{
			if (inst != g_stream.jbInstance) { g_stream.jbInstance = inst; g_stream.jbPushed = g_stream.provisional; }
			pieces.clear();
			ForEachMissing(g_stream.ready, g_stream.jbPushed, [&](size_t a, size_t b) { pieces.push_back({ a, b }); });
			for (const auto& pc : pieces)
				if (JukeboxPlayer::StreamWrite(g_stream.key, inst, pacAt(pc.first), blob + pc.first, pc.second - pc.first))
					g_stream.jbPushed.Add(pc.first, pc.second);
		}
		const int id = MusicManager::RegisterSharedTrack(PacRelNoExt(g_stream.hex));
		unsigned serial = MusicManager::PlayingSerial(id);
		if (serial && serial != g_stream.mmSerial)
		{
			// The buffer is this song's provisional .pac, read in whole (the match loader's slot is
			// filled while the match loads): one block it had is there. Else nothing is written.
			bool holds = true;
			for (const auto& run : g_stream.provisional.r)
			{
				const size_t a = (std::max)(run.first, sizeof(BlobHeader));
				if (run.second <= a) continue;
				const size_t n = (std::min)((size_t)64, run.second - a);
				holds = MusicManager::PlayingHolds(id, serial, pacAt(a), blob + a, n);
				break;
			}
			static unsigned s_refused = 0;
			if (!holds)
			{
				if (s_refused != serial) { s_refused = serial; LOG(1, "[MusicShare] %s: the match's song buffer is not its file (yet): not written\n", g_stream.key.c_str()); }
				serial = 0;
			}
			else
			{
				g_stream.mmSerial = serial;
				g_stream.mmPushed = g_stream.provisional;
				LOG(1, "[MusicShare] %s: what arrives goes into the match's song buffer as it comes (%u of %u KB here)\n", g_stream.key.c_str(),
					(unsigned)(g_stream.ready.Total() / 1024), (unsigned)(g_stream.audioBytes / 1024));
			}
		}
		if (serial)
		{
			pieces.clear();
			ForEachMissing(g_stream.ready, g_stream.mmPushed, [&](size_t a, size_t b) { pieces.push_back({ a, b }); });
			for (const auto& pc : pieces)
				if (MusicManager::WritePlaying(id, serial, pacAt(pc.first), blob + pc.first, pc.second - pc.first))
					g_stream.mmPushed.Add(pc.first, pc.second);
		}
		if (g_stream.endFrame && g_frame - g_stream.endFrame > 60 * 15)
			g_stream = Stream();
	}

	// Enough is ready where playback starts to play while the rest arrives: a provisional .pac
	// (what is here, silence for the rest), written on the file worker; StreamStarted then puts
	// the song on the shelf, which listening along then plays.
	void StartStream(double from, double ahead, double needed)
	{
		const std::string hex = Hex(g_in.hash.data());
		if (g_startPending == hex) return;   // being written already
		const BlobHeader h = g_in.header;
		// The song's buffer as it is filled (never reallocated): the worker copies only the blocks
		// checked by now, which are never written again (AcceptBytes takes only bytes not here),
		// so a whole song is not copied on the game thread (12-28: ~90 ms frames in a Debug build).
		const std::shared_ptr<const std::vector<uint8_t>> src = g_in.data;
		const Ranges have = g_in.clean;
		const uint32_t gen = g_in.gen;
		g_startPending = hex;
		const double need = AudioBytesPerSecond(h);
		LOG(1, "[MusicShare] %s: playable from %.1f s, %.1f s ready there (needs %.1f s at %.0f KB/s, %.2fx its rate), %.2f s after asking\n",
			g_in.title.c_str(), from, (std::min)(ahead, 999.0), needed, g_in.rate / 1024.0, g_in.rate / need, (NowMs() - g_in.askedMs) / 1000.0);
		if (!PostFileJob([h, hex, have, src, gen]() {
			Started st;
			st.hex = hex;
			st.gen = gen;
			st.have = have;
			try
			{
				auto audio = std::make_shared<std::vector<unsigned char>>(h.audioBytes, 0);
				const size_t block = BlockBytes(h);
				const size_t audioEnd = sizeof(BlobHeader) + (size_t)h.audioBytes;
				for (const auto& run : have.r)
				{
					const size_t a = (std::max)(run.first, sizeof(BlobHeader)), b = (std::min)(run.second, audioEnd);
					if (b > a && b <= src->size()) memcpy(audio->data() + (a - sizeof(BlobHeader)), src->data() + a, b - a);
				}
				// Blocks not here yet: silent (predictor 0, step 16) until they come.
				for (size_t o = 0; o + block <= audio->size(); o += block)
					if (!have.Covers(sizeof(BlobHeader) + o, sizeof(BlobHeader) + o + block))
					{
						memset(audio->data() + o, 0, block);
						for (int c = 0; c < h.channels; ++c) (*audio)[o + h.channels + c * 2] = 16;
					}
				CreateDirectoryW(utf8_to_utf16(GamePath("data/Sound/BGM/BBCFIM_Shared")).c_str(), nullptr);
				st.ok = WriteAdpcmPac(PacPath(hex), "shr_" + hex.substr(0, 24), *audio, h.rate, h.channels, h.durationSamples, &st.err);
				if (st.ok)
				{
					WIN32_FILE_ATTRIBUTE_DATA fa = {};
					GetFileAttributesExW(utf8_to_utf16(PacPath(hex)).c_str(), GetFileExInfoStandard, &fa);
					st.pacSize = fa.nFileSizeHigh ? (size_t)-1 : (size_t)fa.nFileSizeLow;   // songs are far under 4 GB
				}
			}
			catch (...) { st.ok = false; st.err = "out of memory"; }
			std::lock_guard<std::mutex> g(g_doneLock);
			g_started.push_back(st);
		}))
			g_startPending.clear();
	}

	// The provisional .pac is written: the song goes on the shelf and plays as the rest arrives
	// (if it is still the song arriving).
	void StreamStarted(const Started& st)
	{
		if (g_startPending == st.hex) g_startPending.clear();
		const bool current = g_in.active && g_in.gen == st.gen && Hex(g_in.hash.data()) == st.hex;
		if (!current)
		{
			// Cancelled while it was written: the file goes too, unless the song is here whole by
			// now (its .pac rewritten after this one) or arriving again.
			const bool arriving = g_in.active && Hex(g_in.hash.data()) == st.hex;
			if (st.ok && !arriving && !g_finishing.count(st.hex) && !FindEntry(st.hex))
			{
				const std::string path = PacPath(st.hex);
				PostFileJob([path]() { DeleteFileW(utf8_to_utf16(path).c_str()); });
			}
			return;
		}
		if (!st.ok)
		{
			LOG(1, "[MusicShare] cannot start %s while it arrives: %s\n", g_in.title.c_str(), st.err.c_str());
			g_in.forPlay = false;
			return;
		}
		const BlobHeader& h = g_in.header;
		const std::string& hex = st.hex;
		if (st.pacSize == (size_t)-1 || st.pacSize < h.audioBytes) { g_in.forPlay = false; return; }
		Entry e;
		e.hash = hex;
		e.title = CleanTitle(h.title, sizeof(h.title));
		e.rate = h.rate; e.channels = h.channels; e.duration = h.durationSamples; e.audioBytes = h.audioBytes;
		e.seconds = (int)(h.durationSamples / h.rate);
		e.streaming = true;
		e.fromId = g_in.from;
		auto peer = g_peers.find(g_in.from);
		if (peer != g_peers.end()) e.fromName = peer->second.name;
		if (!FindEntry(hex)) g_entries.push_back(e);
		Publish();
		g_stream = Stream();
		g_stream.active = true;
		g_stream.key = "shared:" + hex;
		g_stream.hex = hex;
		g_stream.data = g_in.data;
		g_stream.ready = g_in.clean;   // what came while it was written is pushed next
		g_stream.audioBytes = h.audioBytes;
		g_stream.provisional = st.have;
		g_stream.pacAudioStart = st.pacSize - h.audioBytes;
		g_tries = 0;
		LOG(1, "[MusicShare] playing %s while it arrives (%u of %u KB here, %.0f KB/s)\n", e.title.c_str(),
			(unsigned)(g_in.got.Total() / 1024), g_in.size / 1024, g_in.rate / 1024.0);
	}

	void AddNotice(const std::string& text, bool good);

	// A link too slow for the song (Kam 2026-12-29): the stream is not changed, but the player is
	// told once per song, so their own music going on, or a silence, reads as their connection
	// and not as the mod. Only on this side, only for a song it would play now. Measured on
	// TestLink at 16 KB/s (a 126 s song at 32 KB/s): the listener keeps what it was playing for the
	// whole song (the sender sends from playback on and playback outruns it), follows the decider
	// to its next song, and the download goes on behind and is stored, so the song plays normally
	// the next time (with repeat-one on, as soon as it is whole).
	std::set<std::string> g_slowStartTold, g_slowDryTold;

	std::string SlowSenderName()
	{
		auto peer = g_peers.find(g_in.from);
		return peer != g_peers.end() && !peer->second.name.empty() ? peer->second.name : std::string("-");
	}

	void TellSlow(const std::string& text)
	{
		AddNotice(text, false);
		g_message = text;   // the Jukebox's own line too (the toast hides while it is open)
	}

	// Not playable yet where playback would start: a link measured slower than the song plays,
	// for a few seconds, and still far from enough, will not start live.
	void CheckTooSlowToStart(const BlobHeader& h, const std::string& hex, double ahead, double needed)
	{
		if (g_slowStartTold.count(hex)) return;
		const double need = AudioBytesPerSecond(h);
		if (need <= 0.0 || g_in.rate <= 0.0 || g_in.rate >= need * 0.97) return;
		if (NowMs() - g_in.askedMs < 4000.0 || needed - ahead < 3.0) return;
		g_slowStartTold.insert(hex);
		LOG(1, "[MusicShare] %s: too slow to play live (%.0f KB/s arriving, it plays at %.0f KB/s; %.1f s ready, %.1f s needed): the player is told\n",
			g_in.title.c_str(), g_in.rate / 1024.0, need / 1024.0, (std::min)(ahead, 999.0), (std::min)(needed, 9999.0));
		TellSlow(FormatText(L("\"%s\" is downloading too slowly to play live (%d KB/s from %s, it needs %d KB/s), so you keep hearing your own music. Once it has finished downloading it plays normally.").c_str(),
			g_in.title.c_str(), (int)(g_in.rate / 1024.0 + 0.5), SlowSenderName().c_str(), (int)(need / 1024.0 + 0.5)));
	}

	// Playing as it arrives and run dry for over a second: silent, in time, until the rest comes.
	void CheckRanDry(const BlobHeader& h, const std::string& hex)
	{
		if (!g_in.starved || g_slowDryTold.count(hex) || NowMs() - g_in.starvedSince < 1200.0) return;
		g_slowDryTold.insert(hex);
		const double need = AudioBytesPerSecond(h);
		LOG(1, "[MusicShare] %s: silent %.1f s at %.1f s, arriving at %.0f KB/s (it plays at %.0f KB/s): the player is told\n",
			g_in.title.c_str(), (NowMs() - g_in.starvedSince) / 1000.0, g_in.starvedAt, g_in.rate / 1024.0, need / 1024.0);
		TellSlow(FormatText(L("\"%s\" went quiet: it is downloading too slowly (%d KB/s from %s, it needs %d KB/s). The sound comes back, in time, as soon as the rest arrives.").c_str(),
			g_in.title.c_str(), (int)(g_in.rate / 1024.0 + 0.5), SlowSenderName().c_str(), (int)(need / 1024.0 + 0.5)));
	}

	// Each frame while a song arrives: check what came, measure the rate, and start playing it
	// once enough is ready where playback would start (BufferNeeded).
	void IncomingTick()
	{
		if (!g_in.active) return;
		std::vector<uint8_t>& buf = *g_in.data;
		if (!g_in.headerOk && g_in.got.Covers(0, sizeof(BlobHeader)))
		{
			memcpy(&g_in.header, buf.data(), sizeof(BlobHeader));
			if (!HeaderOk(g_in.header, g_in.size))
			{
				LOG(1, "[MusicShare] %s: not a valid shared song, dropped\n", g_in.title.c_str());
				CancelIncoming();
				return;
			}
			g_in.headerOk = true;
		}
		if (!g_in.headerOk) return;
		const BlobHeader& h = g_in.header;
		const size_t block = BlockBytes(h);
		const size_t audioEnd = sizeof(BlobHeader) + h.audioBytes;
		// Each block whole now is made valid, once.
		for (const auto& f : g_in.fresh)
		{
			const size_t a = (std::max)(f.first, sizeof(BlobHeader)), b = (std::min)(f.second, audioEnd);
			if (a >= b) continue;
			for (size_t blk = sizeof(BlobHeader) + (a - sizeof(BlobHeader)) / block * block; blk < b && blk + block <= audioEnd; blk += block)
			{
				if (g_in.clean.Has(blk) || !g_in.got.Covers(blk, blk + block)) continue;
				Adpcm::Sanitize(buf.data() + blk, block, h.channels);
				g_in.clean.Add(blk, blk + block);
			}
		}
		g_in.fresh.clear();
		// The rate, by the clock (a frame-rate drop does not read as a slow link).
		{
			const double now = NowMs();
			const size_t total = g_in.got.Total();
			if (g_in.rateMs == 0.0) { g_in.rateMs = now; g_in.rateBytes = total; }
			else if (now - g_in.rateMs >= 250.0)
			{
				const double r = (double)(total - (std::min)(total, g_in.rateBytes)) * 1000.0 / (now - g_in.rateMs);
				g_in.rate = g_in.rate > 0.0 ? g_in.rate * 0.6 + r * 0.4 : r;
				g_in.rateMs = now;
				g_in.rateBytes = total;
				auto peer = g_peers.find(g_in.from);
				if (peer != g_peers.end() && g_in.rate > 0.0) peer->second.inRate = g_in.rate;
			}
		}
		const std::string hex = Hex(g_in.hash.data());
		if (g_stream.active && g_stream.hex == hex)
		{
			g_stream.ready = g_in.clean;
			// Underruns (2026-12-28): playback reached a stretch not here yet. It plays silent there
			// and keeps its time (the listener stays with the decider), and the sender is asked from
			// a little past where playback is (SteerIncoming): the sound comes back, in sync, as
			// soon as the link catches up. Pausing would put it behind the decider, and the game's
			// song between two swaps would be worse than a moment of silence.
			const JukeboxUi::NowState st = JukeboxUi::NowPlayingState();
			if (st.key == g_stream.key && st.length > 0.0 && !JukeboxPlayer::IsLoading())
			{
				const double pos = std::fmod((std::max)(0.0, st.played), st.length);
				const bool hole = pos < st.length - 0.5 && ReadyAhead(h, g_in.clean, pos) < 0.05;
				const double now = NowMs();
				if (hole && !g_in.starved)
				{
					g_in.starved = true;
					g_in.starvedSince = now;
					g_in.starvedAt = pos;
					++g_in.starvedCount;
					LOG(1, "[MusicShare] %s: playback at %.1f s ran out of what is here (%u of %u KB, %.0f KB/s): silent there, in time, until it comes\n",
						g_in.title.c_str(), pos, (unsigned)(g_in.got.Total() / 1024), g_in.size / 1024, g_in.rate / 1024.0);
				}
				else if (!hole && g_in.starved)
				{
					g_in.starved = false;
					g_in.starvedTotal += now - g_in.starvedSince;
					LOG(1, "[MusicShare] %s: sound again at %.1f s, %.1f s after it ran out (at %.1f s)\n", g_in.title.c_str(), pos,
						(now - g_in.starvedSince) / 1000.0, g_in.starvedAt);
				}
				CheckRanDry(h, hex);
			}
		}
		else if (g_in.forPlay && (g_listen || Deciding()) && g_in.rate > 0.0)
		{
			const double from = (std::max)(0.0, PlayFromSeconds(hex));
			const double ahead = ReadyAhead(h, g_in.clean, from);
			const size_t at = ByteAt(h, from);
			const double left = (double)(audioEnd - at) - (double)HeldWithin(g_in.got, at, audioEnd);
			const double needed = BufferNeeded(g_in.rate, AudioBytesPerSecond(h), left, RttMs(g_in.from));
			if (ahead >= needed)
				StartStream(from, ahead, needed);
			else
				CheckTooSlowToStart(h, hex, ahead, needed);
		}
	}

	// The last piece is in: the rest goes into whatever plays it now, and the file worker checks
	// it whole (its hash) and stores it; TakeDone takes the answer (or drops a song that did not
	// arrive whole, and what played of it).
	void Finished()
	{
		const std::string hex = Hex(g_in.hash.data());
		if (g_stream.active && g_stream.hex == hex)
		{
			IncomingTick();
			if (!g_in.active) return;
			g_stream.ready = g_in.clean;
			g_stream.endFrame = g_frame;
			PushStream();
		}
		// A sender filling the holes would go on past them to the song's end.
		if (g_in.from)
		{
			CancelMsg c;
			memcpy(c.hash, g_in.hash.data(), 32);
			Send(g_in.from, Msg_Cancel, &c, sizeof(c));
		}
		const double secs = (NowMs() - g_in.askedMs) / 1000.0;
		char starvedNote[96] = "";
		if (g_in.starvedCount)
			_snprintf_s(starvedNote, _TRUNCATE, "; playback ran out of it %d time(s), %.1f s silent in all", g_in.starvedCount,
				(g_in.starvedTotal + (g_in.starved ? NowMs() - g_in.starvedSince : 0.0)) / 1000.0);
		LOG(1, "[MusicShare] all of %s here: %u KB in %.1f s (%.0f KB/s)%s\n", g_in.title.c_str(), g_in.size / 1024, secs,
			secs > 0.0 ? g_in.size / 1024.0 / secs : 0.0, starvedNote);
		std::shared_ptr<const std::vector<uint8_t>> buf = g_in.data;   // read-only from here on (the stream reads it too)
		const Hash want = g_in.hash;
		// Asked for by an early name: checked against the real hash the sender said, else kept
		// under the hash worked out here (its content's: nothing can be passed off as another song).
		const bool early = g_in.early;
		Hash expect{};
		bool haveExpect = !early;
		if (early)
		{
			auto named = g_named.find(hex);
			haveExpect = named != g_named.end() && Unhex(named->second, expect);
		}
		else expect = want;
		const std::string title = g_in.title;
		const uint64_t from = g_in.from;
		std::string fromName;
		auto peer = g_peers.find(from);
		if (peer != g_peers.end()) fromName = peer->second.name;
		g_in = Incoming();
		++g_storing;
		g_finishing.insert(hex);
		if (!PostFileJob([buf, expect, haveExpect, early, hex, title, from, fromName]() {
			Done d;
			d.hex = hex;
			d.title = title;
			try
			{
				Hash got;
				if (!Sha256(buf->data(), buf->size(), got) || (haveExpect && got != expect))
					d.hashBad = true;
				else
				{
					if (early) d.real = Hex(got.data());
					std::vector<uint8_t> copy(*buf);   // Store checks a copy (the stream keeps reading this one)
					d.ok = Store(hex, copy, d.entry, d.why);
					d.entry.fromId = from;
					d.entry.fromName = fromName;
				}
			}
			catch (...) { d.ok = false; d.why = "out of memory"; }
			std::lock_guard<std::mutex> g(g_doneLock);
			g_done.push_back(d);
		}))
		{
			--g_storing;
			g_finishing.erase(hex);
		}
	}

	void TakeDone()
	{
		std::vector<Done> done;
		std::vector<Started> started;
		{
			std::lock_guard<std::mutex> g(g_doneLock);
			done.swap(g_done);
			started.swap(g_started);
		}
		for (const Started& st : started)
			StreamStarted(st);
		for (Done& d : done)
		{
			--g_storing;
			g_finishing.erase(d.hex);
			if (d.hashBad)
			{
				LOG(1, "[MusicShare] %s did not arrive whole (hash mismatch): dropped\n", d.title.c_str());
				g_message = FormatText("\"%s\" did not arrive correctly, so it was dropped.", d.title.c_str());
				if (g_stream.active && g_stream.hex == d.hex)
				{
					if (JukeboxPlayer::CurrentKey() == g_stream.key) JukeboxPlayer::Stop();
					g_stream = Stream();
				}
				RemoveProvisional(d.hex);
				continue;
			}
			if (!d.ok)
			{
				LOG(1, "[MusicShare] a shared song was refused: %s\n", d.why.c_str());
				continue;
			}
			if (!d.real.empty())
			{
				// Kept under its early name for now (it may be playing by it): renamed to its hash by
				// PromoteTick once it is not.
				auto named = g_named.find(d.hex);
				if (named == g_named.end()) g_named[d.hex] = d.real;
				else if (named->second != d.real)
					LOG(1, "[MusicShare] %s: its hash here (%s) is not the one its sender said (%s)\n", d.title.c_str(), d.real.substr(0, 12).c_str(),
						named->second.substr(0, 12).c_str());
				LOG(1, "[MusicShare] %s arrived under its early name %s; its hash is %s\n", d.title.c_str(), d.hex.substr(0, 12).c_str(), d.real.substr(0, 12).c_str());
			}
			auto had = std::find_if(g_entries.begin(), g_entries.end(), [&](const Entry& e) { return e.hash == d.entry.hash; });
			const bool wasListed = had != g_entries.end();
			if (!wasListed) g_entries.push_back(d.entry);
			else *had = d.entry;   // a song that played while it arrived is whole now
			// In a match a song already on the shelf (it played while it arrived) is only marked
			// whole: the Jukebox's list is rebuilt and the index written after the match (a list
			// rebuild cost ~100 ms frames in a Debug build, and more songs finish arriving in
			// matches since they play as they come).
			if (wasListed && GetMusicManager().IsInMatch())
				g_publishLater = true;
			else
			{
				SaveIndex();
				Publish();
			}
			g_message = FormatText("Got \"%s\" from %s.", d.entry.title.c_str(), d.entry.fromName.c_str());
			LOG(1, "[MusicShare] stored %s from %s (%d s)\n", d.entry.title.c_str(), d.entry.fromName.c_str(), d.entry.seconds);
			g_tries = 0;   // play it now if it is the one to
		}
	}

	// Songs kept under an early name get their real hash as their name once nothing plays or uses
	// them by the old one (out of a match: no table, loader or stream points at the file then). The
	// files are renamed on the file worker.
	struct Promoted { std::string temp, real; bool ok = false; };
	std::vector<Promoted> g_promoted;   // under g_doneLock
	std::set<std::string> g_promoting;
	bool OpenerUses(const std::string& key);
	void PromoteTick()
	{
		{
			std::vector<Promoted> done;
			{
				std::lock_guard<std::mutex> g(g_doneLock);
				done.swap(g_promoted);
			}
			for (const Promoted& pr : done)
			{
				g_promoting.erase(pr.temp);
				auto it = std::find_if(g_entries.begin(), g_entries.end(), [&](const Entry& e) { return e.hash == pr.temp; });
				if (it == g_entries.end()) continue;
				if (!pr.ok) { LOG(1, "[MusicShare] %s: could not be renamed to its hash, kept under its early name\n", it->title.c_str()); continue; }
				it->hash = pr.real;
				SaveIndex();
				Publish();
				LOG(1, "[MusicShare] %s: kept under its hash %s now (was its early name %s)\n", it->title.c_str(), pr.real.substr(0, 12).c_str(), pr.temp.substr(0, 12).c_str());
			}
		}
		if (g_publishLater && !GetMusicManager().IsInMatch())
		{
			g_publishLater = false;
			SaveIndex();
			Publish();
		}
		if (g_frame % 60 != 0 || GetMusicManager().IsInMatch() || g_storing > 0) return;
		for (const auto& kv : g_named)
		{
			const std::string& temp = kv.first;
			const std::string& real = kv.second;
			const Entry* e = FindEntry(temp);
			if (!e || e->streaming || g_promoting.count(temp)) continue;
			const std::string key = "shared:" + temp;
			if (JukeboxUi::NowPlayingState().key == key || JukeboxPlayer::CurrentKey() == key || g_syncTarget == key || g_startTarget == key
				|| (g_stream.active && g_stream.hex == temp) || (g_in.active && Hex(g_in.hash.data()) == temp) || OpenerUses(key))
				continue;
			if (FindEntry(real))
			{
				LOG(1, "[MusicShare] %s: here already under its hash, the copy under its early name goes\n", e->title.c_str());
				Delete(temp);
				return;   // the list changed
			}
			g_promoting.insert(temp);
			const std::string t = temp, r = real;
			if (!PostFileJob([t, r]() {
				Promoted pr{ t, r, false };
				const bool art = GetFileAttributesW(utf8_to_utf16(ArtPath(t)).c_str()) != INVALID_FILE_ATTRIBUTES;
				pr.ok = MoveFileExW(utf8_to_utf16(PacPath(t)).c_str(), utf8_to_utf16(PacPath(r)).c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
				if (pr.ok && art)
				{
					MoveFileExW(utf8_to_utf16(ArtPath(t)).c_str(), utf8_to_utf16(ArtPath(r)).c_str(), MOVEFILE_REPLACE_EXISTING);
					MoveFileExW(utf8_to_utf16(ArtWirePath(t)).c_str(), utf8_to_utf16(ArtWirePath(r)).c_str(), MOVEFILE_REPLACE_EXISTING);
				}
				std::lock_guard<std::mutex> g(g_doneLock);
				g_promoted.push_back(pr);
			}))
				g_promoting.erase(temp);
			return;   // one at a time
		}
	}

	std::string TargetOf(const NowMsg& m, bool note = true)
	{
		if (m.kind == Kind_Game)
		{
			const std::string key(m.key, strnlen(m.key, sizeof(m.key)));
			const JukeboxLibrary::Cd* cd = key.rfind("ost:", 0) == 0 ? JukeboxLibrary::FindCd(key) : nullptr;
			if (!cd || !Known(m.gameHash)) return "";
			// The same song only if this side's file is the same file.
			uint8_t mine[16];
			if (!GameFingerprint(cd->path, mine)) return "";   // still hashing (or unreadable)
			if (memcmp(mine, m.gameHash, 16) != 0)
			{
				if (!note) return "";
				if (g_gameMismatch != cd->title)
				{
					LOG(1, "[MusicShare] %s: this side's file of it differs from the decider's: asking for theirs\n", cd->title.c_str());
					// The owner then sends its version of it, decoded, like a song of its own.
					ReadyMsg r{ 0 };
					Send(g_decider.id, Msg_CannotPlay, &r, sizeof(r));
				}
				g_gameMismatch = cd->title;
				return "";
			}
			if (note) g_gameMismatch.clear();
			return key;
		}
		if (m.kind == Kind_Shared)
		{
			const std::string hex = Hex(m.hash);
			const std::string local = LocalHex(hex);   // by either name (an early name, its hash)
			if (!local.empty()) return "shared:" + local;
			// Here already as one of this side's own songs: made ready to send (the one who asked
			// for it), or the same file (a song both players have).
			std::string own = OwnKeyForHash(m.hash);
			if (own.empty() && Known(m.srcPrint)) own = OwnKeyForPrint(m.srcPrint);
			return own;
		}
		return "";
	}

	// The match track that plays a CD the way the decider hears it: a game song from its own
	// file (the game's player would load whatever this side put in its place).
	int MatchTrackOf(const std::string& key)
	{
		const JukeboxLibrary::Cd* cd = JukeboxLibrary::FindCd(key);
		if (cd && key.rfind("ost:", 0) == 0 && key != "ost:RebellionIII")
		{
			const std::string base = GamePath("data/Sound/BGM/");
			// This side's own file of it: the copy at this side's volume for it, when it has one
			// (a CD's volume is only ever this side's).
			std::string rel = JukeboxLibrary::PacPathOf(key);
			if (rel.empty()) rel = cd->path;
			if (rel.size() > base.size() + 4 && _strnicmp(rel.c_str(), base.c_str(), base.size()) == 0)
			{
				rel = rel.substr(base.size(), rel.size() - base.size() - 4);   // no folder, no .pac
				std::replace(rel.begin(), rel.end(), '\\', '/');
				const size_t slash = rel.find_last_of('/');
				const std::string cue = slash == std::string::npos ? rel : rel.substr(slash + 1);
				return MusicManager::RegisterSharedTrack(rel, cue);
			}
			return -1;
		}
		return JukeboxLibrary::TrackIdOf(key);
	}

	// ---- The plan (listener) ------------------------------------------------------------------
	PlanMsg g_plan = {};
	uint64_t g_planFrom = 0;
	bool g_havePlan = false;
	std::vector<std::string> g_planApplied;   // the keys handed to the Jukebox's queue last
	std::string g_expectedNext;               // the plan's next song, noted while in sync

	NowMsg AsNow(const PlanEntry& e)
	{
		NowMsg m = {};
		m.kind = e.kind;
		memcpy(m.key, e.key, sizeof(e.key));
		memcpy(m.hash, e.hash, 32);
		m.size = e.size;
		memcpy(m.title, e.title, sizeof(e.title));
		memcpy(m.gameHash, e.gameHash, 16);
		m.source = e.source;
		memcpy(m.srcPrint, e.srcPrint, 16);
		return m;
	}

	bool PlanFollows(uint32_t nowSeq)
	{
		return g_havePlan && g_planFrom == g_decider.id && g_plan.nowSeq == nowSeq && g_plan.count <= kPlanMax;
	}

	// Called by MusicManager when the match's song ends (listening along).
	int FollowNext()
	{
		if (!g_listen || g_override || !g_wasSynced || !g_decider.have || !PlanFollows(g_decider.now.seq) || g_plan.where != Plan_Match)
		{
			if (g_listen && g_decider.have)
				LOG(1, "[MusicShare] song end: no plan to follow (override %d synced %d plan %d/%u where %d)\n", g_override, g_wasSynced,
					g_havePlan, g_plan.nowSeq, g_plan.where);
			return -1;
		}
		if (g_plan.count == 0) return -2;
		const std::string key = TargetOf(AsNow(g_plan.e[0]), false);
		if (key.empty()) return -1;   // not here (yet): the decider's "now" brings it a moment later
		const int track = MatchTrackOf(key);
		if (track >= 0) LOG(1, "[MusicShare] the song ended: the decider's next, %s, together\n", key.c_str());
		return track;
	}

	OpenerMsg g_opener = {};
	bool g_haveOpener = false;
	std::string g_openerKey;     // the decider's opening song this side started, waiting for its "now"
	uint32_t g_openerSeq = 0, g_openerFrame = 0;

	// The game's own song for the match, as the decider hears it: the listener's game is pointed
	// at that song for this match (a copy under the game song's cue, BuildReplacementPacFromPac,
	// the way Rebellion III stands in for Rebellion II), so its game loads it itself, at the
	// same moment the decider's game loads the decider's. Cleared when the match is over.
	struct OpenerFile
	{
		std::string forGame, key;           // the game song, the CD it plays as
		std::string fileName, relPath;      // the table entry, what it points at for the match
		std::shared_ptr<std::atomic<int>> state;   // 0 building, 1 built, 2 failed
		bool set = false;                   // the override is in the table
		bool used = false;                  // a match loaded it
	};
	OpenerFile g_openerFile;

	void ClearOpenerFile()
	{
		if (g_openerFile.set) BgmReplacementManager::GetInstance().ClearOverride(g_openerFile.fileName);
		g_openerFile = OpenerFile();
	}

	// Before a match: the override made ready and set for the decider's announced game song.
	void PrepareOpenerFile()
	{
		if (g_leftByChoice)
		{
			if (g_openerFile.set || !g_openerFile.key.empty()) ClearOpenerFile();
			return;
		}
		if (!g_listen || !g_haveOpener || !g_opener.have || !g_opener.forGame[0] || GetMusicManager().IsInMatch()) return;
		const std::string forGame(g_opener.forGame, strnlen(g_opener.forGame, sizeof(g_opener.forGame)));
		const std::string key = TargetOf(AsNow(g_opener.e), false);
		// The decider's song for the match changed since the file here was made: its game song
		// was announced first and its replacement once that was ready to send (two-account
		// test 12-30: the listener opened on the plain game song, made for the first
		// announcement, and joined the decider's streamed song only 13 s into the match). The
		// earlier file must not open the match, whether the new song is here, arriving or not
		// here yet.
		if (!g_openerFile.key.empty() && (g_openerFile.forGame != forGame || g_openerFile.key != key))
		{
			LOG(1, "[MusicShare] the next match's song changed (%s -> %s): the file made for the earlier one is dropped\n",
				g_openerFile.key.c_str(), key.empty() ? "not here yet" : key.c_str());
			ClearOpenerFile();
		}
		if (key.empty()) return;   // not here yet (being fetched)
		// Still arriving (playing from what is here): no copy of a file with holes. The match
		// loader loads the song itself then, and it is filled in as it plays (OpenerStreamTrack).
		if (key.rfind("shared:", 0) == 0)
			if (const Entry* e = FindEntry(key.substr(7)))
				if (e->streaming) return;
		if (g_openerFile.forGame == forGame && g_openerFile.key == key)
		{
			if (!g_openerFile.set && g_openerFile.state && *g_openerFile.state == 1)
			{
				g_openerFile.set = BgmReplacementManager::GetInstance().SetOverride(g_openerFile.fileName, g_openerFile.relPath);
				LOG(1, "[MusicShare] the next match's %s plays %s here, like on %s's side%s\n", forGame.c_str(), key.c_str(),
					g_decider.name.c_str(), g_openerFile.set ? "" : " - could not be set");
			}
			return;
		}
		ClearOpenerFile();
		const JukeboxLibrary::Cd* target = JukeboxLibrary::FindCd(forGame);
		const std::string source = JukeboxLibrary::PacPathOf(key);
		if (!target || target->path.empty() || source.empty()) return;
		OpenerFile f;
		f.forGame = forGame;
		f.key = key;
		const size_t slash = target->path.find_last_of("\\/");
		f.fileName = slash == std::string::npos ? target->path : target->path.substr(slash + 1);
		f.state = std::make_shared<std::atomic<int>>(0);
		if (key == forGame)
		{
			// The song itself (the decider has no replacement for it): this side's own file of it
			// (the shipped one, or its copy at this side's volume for it).
			const std::string base = GamePath("data/Sound/BGM/");
			std::string rel = source;
			if (rel.size() > base.size() && _strnicmp(rel.c_str(), base.c_str(), base.size()) == 0) rel = rel.substr(base.size());
			std::replace(rel.begin(), rel.end(), '\\', '/');
			f.relPath = rel;
			*f.state = 1;
		}
		else
		{
			f.relPath = "BBCFIM_Shared/opener_" + f.fileName;
			const std::string out = GamePath("data/Sound/BGM/" + f.relPath);
			const std::string original = target->path;
			auto state = f.state;
			try
			{
				std::thread([source, original, out, state]() {
					std::string err;
					const std::string tmp = out + ".tmp";
					const bool ok = BuildReplacementPacFromPac(source, original, tmp, &err) &&
						MoveFileExW(utf8_to_utf16(tmp).c_str(), utf8_to_utf16(out).c_str(), MOVEFILE_REPLACE_EXISTING);
					if (!ok) LOG(1, "[MusicShare] the match's first song could not be made ready: %s\n", err.c_str());
					*state = ok ? 1 : 2;
				}).detach();
			}
			catch (...) { *f.state = 2; }
		}
		g_openerFile = f;
	}

	bool OpenerUses(const std::string& key) { return !key.empty() && g_openerFile.key == key && !g_openerFile.forGame.empty(); }

	// How much of the decider's opening song must be here, from its start, to load it for the match
	// while it still arrives: the match's first seconds send slowly (the versus screen and the first
	// 3 s after the load are kept quiet for the game's packets: kQuietAfterStartMs), so what is short
	// then must be here already; plus a second and the link's jitter.
	double OpenerBufferNeeded(const BlobHeader& h)
	{
		const double need = AudioBytesPerSecond(h);
		const double rate = g_in.rate > 0.0 ? g_in.rate : 0.0;
		const double quietSecs = 3.0;
		const double shortfall = quietSecs * (std::max)(0.0, 1.0 - rate / need);
		return (std::min)(10.0, 1.0 + (std::min)(1.0, RttMs(g_in.from) / 1000.0 * 2.0) + shortfall);
	}

	// The decider's opening song is still arriving and is playing from what is here (its
	// provisional .pac on the shelf): may the match load it as it is? (2026-12-28, Kam: "if we use
	// them before they're fully ready then they're streamed anyway".) Then the match loader loads
	// that file in place of the game's song, both sides start on the same frame, and the rest is
	// written into the match's song buffer as it comes (PushStream, MusicManager's slot 0x3F).
	// Too little here: the game's song plays, and the decider's takes over in time where the
	// decider is once enough has come (ListenerTick's join), as before.
	// 1: yes; 0: streaming, not enough yet (*why); -1: not a song arriving here.
	int OpenerStreamState(std::string* why, double* aheadOut)
	{
		if (aheadOut) *aheadOut = 0.0;
		if (!g_haveOpener || !g_opener.have || g_opener.e.kind != Kind_Shared) return -1;
		const std::string key = TargetOf(AsNow(g_opener.e), false);
		if (key.rfind("shared:", 0) != 0) return -1;
		const std::string hex = key.substr(7);
		const Entry* e = FindEntry(hex);
		if (!e || !e->streaming) return -1;
		if (!g_opener.forGame[0])
		{
			// The rotation's first song: the decider's own game must load it at the start too.
			const auto p = g_peers.find(g_decider.id);
			if (p == g_peers.end() || !(p->second.caps & kCapNativeOpener)) { if (why) *why = "the decider's build starts it after the intro"; return 0; }
		}
		if (!g_stream.active || g_stream.hex != hex) { if (why) *why = "not playing as it arrives"; return 0; }
		if (g_finishing.count(hex)) { if (aheadOut) *aheadOut = 1e9; return 1; }   // all here, being stored
		if (!g_in.active || Hex(g_in.hash.data()) != hex || !g_in.headerOk) { if (why) *why = "not arriving now"; return 0; }
		const double ahead = ReadyAhead(g_in.header, g_in.clean, 0.0);
		const double needed = OpenerBufferNeeded(g_in.header);
		if (aheadOut) *aheadOut = ahead;
		if (ahead < needed)
		{
			if (why) { char b[96]; _snprintf_s(b, _TRUNCATE, "%.1f s of it here, %.1f s needed at %.0f KB/s", ahead, needed, g_in.rate / 1024.0); *why = b; }
			return 0;
		}
		return 1;
	}
	int g_streamOpenerTrack = -1;   // what PeekFollowOpener last said the loader should load (a song still arriving)

	// MusicManager: is music shared right now (the match's first song starts on a shared cue).
	bool SharingNow()
	{
		if (g_peers.empty()) return false;
		if (Deciding()) return g_share && AnyoneListening();
		return g_listen && g_decider.have && !g_override && !IsBlocked(g_decider.id);
	}

	// Called by MusicManager at match start (listening along).
	int FollowOpener()
	{
		if (g_leftByChoice) return -1;   // left the party: this side's own match songs
		// The game's own song, pointed at the decider's for this match: it already plays it -
		// if the match loaded that song. Both sides load the song the game decided, so when the
		// loader took another one the decider's guess was wrong and its game plays that other
		// song (or its replacement of it), which this side follows once its "now" comes.
		if (g_listen && g_openerFile.set && !g_openerFile.used && g_decider.have)
		{
			unsigned tick = 0;
			const int loaded = MusicManager::LastMatchLoaderSlot(&tick);
			const JukeboxLibrary::Cd* target = JukeboxLibrary::FindCd(g_openerFile.forGame);
			if (loaded >= 0 && GetTickCount() - tick < 60000 && target && target->tableIndex >= 0 && target->tableIndex != loaded)
			{
				LOG(1, "[MusicShare] %s said the match plays %s, but the game loaded game song %d (%s): following %s's song once it says\n",
					g_decider.name.c_str(), g_openerFile.forGame.c_str(), loaded, JukeboxLibrary::CdOfTrackId(MusicManager::TrackIdOfGameSong(loaded)).c_str(),
					g_decider.name.c_str());
				g_haveOpener = false;
				ClearOpenerFile();
				return -1;
			}
		}
		if (g_listen && g_openerFile.set && !g_openerFile.used && g_decider.have)
		{
			g_openerFile.used = true;
			g_haveOpener = false;
			g_override = false;
			g_openerKey = g_openerFile.key;
			g_openerSeq = g_decider.now.seq;
			g_openerFrame = g_frame;
			LOG(1, "[MusicShare] the match opens on %s (the game's song, as %s hears it)\n", g_openerFile.key.c_str(), g_decider.name.c_str());
			const int track = JukeboxLibrary::TrackIdOf(g_openerFile.forGame);
			if (track >= 0) GetMusicManager().AdoptGameSong(track);
			return -3;
		}
		// Still arriving, and the loader was handed it (PeekFollowOpener): it opens the match here
		// too, filled in as it plays.
		if (g_listen && g_decider.have && !IsBlocked(g_decider.id) && g_haveOpener && g_opener.have && g_streamOpenerTrack >= 0)
		{
			const int track = g_streamOpenerTrack;
			g_streamOpenerTrack = -1;
			double ahead = 0.0;
			OpenerStreamState(nullptr, &ahead);
			g_haveOpener = false;
			g_override = false;
			g_openerKey = TargetOf(AsNow(g_opener.e), false);
			g_openerSeq = g_decider.now.seq;
			g_openerFrame = g_frame;
			LOG(1, "[MusicShare] the match opens on %s, together with %s, while it still arrives (%.1f s of it here from its start, %u of %u KB, %.0f KB/s)\n",
				g_openerKey.c_str(), g_decider.name.c_str(), (std::min)(ahead, 999.0), g_in.active ? (unsigned)(g_in.got.Total() / 1024) : 0u,
				g_in.active ? g_in.size / 1024 : 0u, g_in.rate / 1024.0);
			return track;
		}
		if (g_listen && g_decider.have && g_haveOpener && g_opener.have && g_opener.e.kind == Kind_Shared)
		{
			std::string why;
			if (OpenerStreamState(&why, nullptr) == 0)
			{
				// Arriving, too little here for the match's start: the game's song first, the
				// decider's joined in time once enough has come.
				LOG(1, "[MusicShare] the match opens on the decider's song, still arriving (%s): this side's own until enough of it is here\n", why.c_str());
				g_haveOpener = false;
				return -1;
			}
			if (TargetOf(AsNow(g_opener.e), false).empty())
			{
				const bool arriving = g_in.active && SameSong(Hex(g_in.hash.data()), Hex(g_opener.e.hash));
				LOG(1, "[MusicShare] the match opens on the decider's %s, %s: this side's own until enough of it is here\n",
					CleanTitle(g_opener.e.title, sizeof(g_opener.e.title)).c_str(),
					arriving ? FormatText("still arriving and not playable yet (%u of %u KB here, %.0f KB/s)", (unsigned)(g_in.got.Total() / 1024), g_in.size / 1024,
						g_in.rate / 1024.0).c_str() : "none of it here yet");
			}
		}
		if (!g_listen || !g_decider.have || IsBlocked(g_decider.id) || !g_haveOpener || !g_opener.have || g_opener.forGame[0]) return -1;
		g_haveOpener = false;   // one match
		const std::string key = TargetOf(AsNow(g_opener.e), false);
		if (key.empty())
		{
			LOG(1, "[MusicShare] the match opens on the decider's song, not here (yet): this side's own until it comes\n");
			return -1;
		}
		const int track = MatchTrackOf(key);
		if (track < 0) return -1;
		g_override = false;
		g_openerKey = key;
		g_openerSeq = g_decider.now.seq;
		g_openerFrame = g_frame;
		LOG(1, "[MusicShare] the match opens on %s, together with %s\n", key.c_str(), g_decider.name.c_str());
		return track;
	}

	// Before a match (MusicManager's match loader hook): the decider's opening song, for this
	// side's game to load in place of its own song for the match. -1: none (this side's own
	// opening song as usual); -3: none the game can load (the game's song is pointed at the
	// decider's already, or the decider's build starts its opening song only after the intro,
	// over its game's song, which this side then follows as before). Nothing is used up.
	int PeekFollowOpener()
	{
		const int last = g_streamOpenerTrack;
		g_streamOpenerTrack = -1;
		if (g_leftByChoice) return -1;
		if (g_listen && g_openerFile.set && !g_openerFile.used) return -3;
		if (!g_listen || !g_decider.have || IsBlocked(g_decider.id) || !g_haveOpener || !g_opener.have) return -1;
		{
			// Still arriving: loaded as it is when enough of it is here from its start.
			std::string why;
			double ahead = 0.0;
			const int st = OpenerStreamState(&why, &ahead);
			if (st == 1)
			{
				const std::string key = TargetOf(AsNow(g_opener.e), false);
				const int track = MatchTrackOf(key);
				if (track >= 0)
				{
					if (last != track)
						LOG(1, "[MusicShare] the next match loads %s as it arrives (%.1f s of it here from its start)\n", key.c_str(), (std::min)(ahead, 999.0));
					g_streamOpenerTrack = track;
					return track;
				}
			}
			if (st == 0) return g_opener.forGame[0] ? -3 : -1;   // this side's own song, for now
		}
		if (g_opener.forGame[0]) return -3;
		const auto p = g_peers.find(g_decider.id);
		if (p == g_peers.end() || !(p->second.caps & kCapNativeOpener)) return -3;
		const std::string key = TargetOf(AsNow(g_opener.e), false);
		if (key.empty()) return -1;
		return MatchTrackOf(key);
	}

	// Menus: the Jukebox's queue gets the decider's next songs (those here, in order).
	void ApplyPlan()
	{
		if (!PlanFollows(g_decider.now.seq) || g_plan.where != Plan_Menus || GetMusicManager().IsInMatch()) return;
		std::vector<JukeboxPlayer::Source> next;
		std::vector<std::string> keys;
		for (int i = 0; i < g_plan.count; ++i)
		{
			const std::string key = TargetOf(AsNow(g_plan.e[i]), false);
			const std::string pac = key.empty() ? std::string() : JukeboxLibrary::PacPathOf(key);
			if (pac.empty()) break;   // the order matters: nothing after a song not here yet
			const JukeboxLibrary::Cd* cd = JukeboxLibrary::FindCd(key);
			next.push_back({ key, cd ? cd->title : key, pac });
			keys.push_back(key);
		}
		if (keys == g_planApplied) return;
		if (JukeboxPlayer::SetUpcoming(g_syncTarget, next))
		{
			g_planApplied = keys;
			LOG(1, "[MusicShare] the decider's next %d song(s) queued after %s\n", (int)keys.size(), g_syncTarget.c_str());
		}
	}

	bool g_joinOff = false;   // a test: join from 0:00 (TestLink "share.join 0")

	// Where the decider's song is right now (seconds), or -1 when not known: the position it
	// sent, plus the time since it arrived, plus the one-way trip it took to get here.
	double DeciderPositionNow()
	{
		// Known when it came with the song's length (a position of 0 is a real one: a spectator
		// hears of a song as it starts, and starting it at 0:00 then is a trip late).
		if (!g_decider.have || g_decider.lengthMs == 0 || (g_decider.now.flags & kNowPending)) return -1.0;
		if (g_decider.now.flags & kNowPaused) return g_decider.posMs / 1000.0;   // it stands where it was paused
		double pos = (g_decider.posMs + g_decider.posTripMs + (JukeboxPlayer::NowClockMs() - g_decider.posClock)) / 1000.0;
		if (g_decider.lengthMs > 0) pos = std::fmod(pos, g_decider.lengthMs / 1000.0);
		return pos;
	}

	// Whether a song still arriving can be joined at `seconds`: enough ready there for the rate it
	// arrives at (what IncomingTick asks before it starts one). A song here whole always can.
	// aheadOut: the seconds ready there (-1: all of it).
	bool ReadyToJoin(const std::string& key, double seconds, double* aheadOut)
	{
		if (aheadOut) *aheadOut = -1.0;
		if (key.rfind("shared:", 0) != 0) return true;
		const Entry* e = FindEntry(key.substr(7));
		if (!e || !e->streaming) return true;
		if (!g_in.active || Hex(g_in.hash.data()) != key.substr(7)) return true;   // whole, being stored
		if (!g_in.headerOk) return false;
		const BlobHeader& h = g_in.header;
		const double at = (std::max)(0.0, seconds);
		const double ahead = ReadyAhead(h, g_in.clean, at);
		if (aheadOut) *aheadOut = ahead;
		const size_t from = ByteAt(h, at), end = sizeof(BlobHeader) + (size_t)h.audioBytes;
		const double left = (double)(end - from) - (double)HeldWithin(g_in.got, from, end);
		return ahead >= BufferNeeded(g_in.rate, AudioBytesPerSecond(h), left, RttMs(g_in.from));
	}

	// Once per song of the decider's: how late this side's first sound of it came (its position
	// when this side started it: 0 when both started it together) and how long after this side
	// heard of it, for DEBUG.txt (Kam 12-22: "theirs 20 s later").
	uint32_t g_firstSoundSeq = 0;
	void LogFirstSound(const std::string& key, double joinAt, double ahead)
	{
		if (!g_decider.have || g_decider.now.seq == g_firstSoundSeq) return;
		g_firstSoundSeq = g_decider.now.seq;
		const bool arriving = g_in.active && key == "shared:" + Hex(g_in.hash.data());
		char extra[96] = "";
		if (arriving && ahead >= 0.0)
			_snprintf_s(extra, _TRUNCATE, "; arriving at %.0f KB/s, %.1f s ready ahead", g_in.rate / 1024.0, (std::min)(ahead, 999.0));
		else if (arriving)   // started together: what was ready is in the "playable from" line
			_snprintf_s(extra, _TRUNCATE, "; arriving at %.0f KB/s", g_in.rate / 1024.0);
		LOG(1, "[MusicShare] first sound of %s: %.2f s into %s's song, %.2f s after hearing of it%s\n",
			CleanTitle(g_decider.now.title, sizeof(g_decider.now.title)).c_str(), (std::max)(0.0, joinAt), g_decider.name.c_str(),
			g_decider.heardMs > 0.0 ? (NowMs() - g_decider.heardMs) / 1000.0 : -1.0, extra);
	}

	// Plays what the decider hears. A game song in a match is played from its own file: the
	// game's player would load whatever this side put in its place, and the point is to hear
	// what the decider hears. Joining a song already playing there starts it where it is now.
	void PlayTarget(const std::string& key, double joinAt = -1.0)
	{
		static const bool s_noJoinFile = TestLink::Active() && GetFileAttributesW(utf8_to_utf16(GamePath("BBCF_IM/testlink_nojoin")).c_str()) != INVALID_FILE_ATTRIBUTES;
		if (g_joinOff || s_noJoinFile) joinAt = -1.0;
		if (joinAt > 0.05)   // three frames: anything later is heard
		{
			auto peer = g_peers.find(g_decider.id);
			LOG(1, "[MusicShare] joining %s %.2f s in, where %s is (its \"now\" took ~%.0f ms to get here; median round trip %.0f ms)\n", key.c_str(), joinAt,
				g_decider.name.c_str(), g_decider.posTripMs, peer != g_peers.end() ? peer->second.rttMs : -1.0);
			if (GetMusicManager().IsInMatch()) MusicManager::JoinNextAt(joinAt, JukeboxPlayer::NowClockMs());
			else JukeboxPlayer::JoinAt(joinAt, JukeboxPlayer::NowClockMs());
		}
		if (GetMusicManager().IsInMatch() && key.rfind("ost:", 0) == 0 && key != "ost:RebellionIII")
		{
			const int track = MatchTrackOf(key);
			if (track >= 0) { GetMusicManager().PlayTrack(track, true, "listen along (the decider's game song)"); return; }
		}
		JukeboxLibrary::PlayCdNow(key);
	}

	// Who to ask for a song: the player the decider says has it, else the decider.
	uint64_t SourceOf(uint64_t source)
	{
		return source && source != g_me && g_peers.count(source) && !IsBlocked(source) ? source : g_decider.id;
	}

	void ListenerTick()
	{
		if (!g_decider.have || IsBlocked(g_decider.id) || g_decider.id != PartyOwner())
		{
			g_syncTarget.clear();
			return;
		}
		const NowMsg& m = g_decider.now;
		// Fetch what is missing: the song playing, else the one the match will open on.
		if (g_listen)
		{
			bool fetching = false;
			if (m.kind == Kind_Shared && TargetOf(m, false).empty())
			{
				Want(SourceOf(m.source), m.hash, m.size, CleanTitle(m.title, sizeof(m.title)), true);
				fetching = true;
			}
			// Then the plan's songs, in the order they play.
			for (int i = 0; !fetching && !g_in.active && PlanFollows(m.seq) && i < g_plan.count; ++i)
			{
				const PlanEntry& e = g_plan.e[i];
				if (e.kind == Kind_Shared && e.size && TargetOf(AsNow(e), false).empty())
				{
					Want(SourceOf(e.source), e.hash, e.size, CleanTitle(e.title, sizeof(e.title)), false);
					fetching = true;
				}
			}
			// Then the next match's first song, fetched and read ahead (it starts at once). It goes
			// before anything else fetched that the decider does not play now (2026-12-28: it is
			// what will play next, in seconds), and as a song to play: whatever of it is here when
			// the match loads plays from its first moment while the rest comes (OpenerStreamTrack).
			if (!fetching && g_haveOpener && g_opener.have && !GetMusicManager().IsInMatch())
			{
				const PlanEntry& e = g_opener.e;
				if (e.kind == Kind_Shared && e.size && TargetOf(AsNow(e), false).empty())
				{
					const std::string arriving = g_in.active ? Hex(g_in.hash.data()) : std::string();
					const bool decidersNow = g_in.active && m.kind == Kind_Shared && SameSong(arriving, Hex(m.hash));
					if (!g_in.active || (!SameSong(arriving, Hex(e.hash)) && !decidersNow))
						Want(SourceOf(e.source), e.hash, e.size, CleanTitle(e.title, sizeof(e.title)), true);
					else if (SameSong(arriving, Hex(e.hash)))
						g_in.forPlay = true;
					fetching = true;
				}
				else
				{
					const std::string key = TargetOf(AsNow(e), false);
					if (!key.empty()) WarmFile(PacPathHere(key));
				}
			}
			if (fetching) {}
			else if (!g_in.active && m.nextSize && LocalHex(Hex(m.nextHash)).empty())
				Want(g_decider.id, m.nextHash, m.nextSize, CleanTitle(m.nextTitle, sizeof(m.nextTitle)), false);
		}
		// An overlay song (astral, Bang's theme): this side's game plays its own over the match.
		if (m.flags & kNowOverlay)
		{
			g_syncTarget.clear();
			return;
		}
		g_syncTarget = TargetOf(m);
		// Before a match: its first song made ready here; after one: this side's own songs back.
		if (!GetMusicManager().IsInMatch())
		{
			if (g_openerFile.used) ClearOpenerFile();
			PrepareOpenerFile();
		}
		// The decider waits for this side before starting it: say so once it can start at once
		// (a game song, a song here already, or enough of one arrived to play while the rest comes).
		if (m.flags & kNowPending)
		{
			// The opponent: once it can start at once, say ready and start it one one-way trip
			// later, when the decider gets the ready and starts it too. Spectators follow the
			// decider's "now playing" once it has started.
			// In a room (no match) every listener is waited for, by an owner whose build does so.
			const bool opponent = !MatchContext() || !ThisSideSpectates();
			// Its file of a game song differs: it never will be ready, so the decider need not wait.
			if (opponent && g_syncTarget.empty() && !g_gameMismatch.empty() && g_readySeq != m.seq)
			{
				ReadyMsg r{ m.seq };
				Send(g_decider.id, Msg_CannotPlay, &r, sizeof(r));
				g_readySeq = m.seq;
			}
			// Playing a song of its own: it will not say ready, so the owner need not wait for it
			// (review 12-24: the room's host stood 3 s on every pick). Only to a build that reads
			// the reason; 9.0 would take a bare one as "its file differs" (and 9.0 owners never
			// wait in a room).
			if (opponent && g_listen && g_override && g_readySeq != m.seq)
			{
				auto owner = g_peers.find(g_decider.id);
				if (owner != g_peers.end() && (owner->second.caps & kCapRoomReady))
				{
					CannotPlayMsg c{ m.seq, kCannotOwnSong, {} };
					Send(g_decider.id, Msg_CannotPlay, &c, sizeof(c));
				}
				g_readySeq = m.seq;
			}
			// Only for a song of the screen this side is on (review 12-24: the start together path
			// never asked, so a pick made as this side left the screen played on the next one).
			// Surely another screen (both say which, and they differ): the owner need not wait.
			const bool thisScreen = NowForThisScreen(m, nullptr);
			{
				const uint8_t theirs = (uint8_t)((m.flags & kNowScreenMask) >> kNowScreenShift);
				const bool otherScreen = theirs != Screen_Unknown && theirs != Screen_Changing && g_screen != Screen_Unknown && g_screen != Screen_Changing && theirs != g_screen;
				if (opponent && g_listen && !g_override && g_readySeq != m.seq && !thisScreen && otherScreen)
				{
					auto owner = g_peers.find(g_decider.id);
					if (owner != g_peers.end() && (owner->second.caps & kCapRoomReady))
					{
						CannotPlayMsg c{ m.seq, kCannotOtherScreen, {} };
						Send(g_decider.id, Msg_CannotPlay, &c, sizeof(c));
					}
					g_readySeq = m.seq;
					LOG(1, "[MusicShare] not ready for %s's %s: it is for the %s, this side is on the %s\n", g_decider.name.c_str(),
						CleanTitle(m.title, sizeof(m.title)).c_str(), ScreenName(theirs), ScreenName(g_screen));
				}
			}
			if (opponent && g_listen && !g_override && g_readySeq != m.seq && !g_syncTarget.empty() && thisScreen && ReadyToStart(g_syncTarget))
			{
				ReadyMsg r{ m.seq };
				Send(g_decider.id, Msg_Ready, &r, sizeof(r));
				g_readySeq = m.seq;
				// The ready reaches the decider one trip from here to there; the median round trip ran
				// long while a song arrives (its pongs wait behind the pieces), and this side started late.
				auto peer = g_peers.find(g_decider.id);
				const double oneWayMs = peer != g_peers.end() ? OneWayToThemMs(peer->second, NowMs()) : 0.0;
				g_startSeq = m.seq;
				g_startTarget = g_syncTarget;
				g_startScreen = g_screen;
				g_startAt = NowMs() + (std::min)(500.0, oneWayMs);
				LOG(1, "[MusicShare] ready: starting %s in %.0f ms, when the decider gets this\n", g_syncTarget.c_str(), oneWayMs);
			}
			return;   // the song before it plays on meanwhile
		}
		// This side's game plays an astral finish or Bang's short theme over the match's song.
		// The decider's game starts its own on the same frame, but its "now" only says so half a
		// second later (a song goes out after 30 frames). Until then the overlay would read as
		// "not the decider's song" and the match's song would be loaded again under it.
		if (GetMusicManager().IsInMatch())
		{
			std::string cue; double played = 0, length = 0;
			if (JukeboxPlayer::OverlayGameSong(cue, played, length))
				return;
		}
		std::string audible = JukeboxUi::NowPlayingState().key;
		// The game's song, pointed at the decider's for this match: that is what is heard (the
		// Jukebox names it after this side's own replacement).
		if (g_openerFile.used && GetMusicManager().IsInMatch() && !g_openerFile.forGame.empty() && !GetMusicManager().IsModControllingBgm())
			audible = g_openerFile.key;
		// The match opened on the decider's song here: wait for the decider to say what it opened
		// on (a new "now"), rather than go back to the song before the match.
		if (!g_openerKey.empty())
		{
			// (What it is heard as may not be known yet on the first frames of the match.)
			if (m.seq == g_openerSeq && g_frame - g_openerFrame < 600) return;
			g_openerKey.clear();
		}
		// This side moved on to the plan's next song by itself, at the end of the one before:
		// the decider did too, and says so a moment later (its "now" takes half a second).
		// That is following, not choosing something else; three seconds without the decider
		// saying so, and the plan is treated as gone.
		static std::string s_aheadKey;
		static uint32_t s_aheadFrame = 0;
		if (g_listen && !g_override && g_wasSynced && audible != g_syncTarget && !g_expectedNext.empty() && audible == g_expectedNext)
		{
			if (s_aheadKey != audible) { s_aheadKey = audible; s_aheadFrame = g_frame; }
			if (g_frame - s_aheadFrame < 180) return;
		}
		else
			s_aheadKey.clear();
		const bool synced = !g_syncTarget.empty() && audible == g_syncTarget;
		// This side paused the song itself (not with the decider): it stays in the party, paused
		// (Kam 12-29). Nothing pulls it back meanwhile (the drift check read a song standing still as
		// "off" and joined again, which unpaused it); unpaused, it joins the decider where it is now.
		static bool s_pausedWithDecider = false;
		static uint32_t s_lastCheck = 0, s_lastFix = 0;
		{
			const bool pausedHere = JukeboxPlayer::IsPaused() && !s_pausedWithDecider && g_listen && !g_override;
			if (pausedHere && !g_ownPause)
			{
				g_ownPause = true;
				LOG(1, "[MusicShare] paused here (%s): still in %s's listening party, not pulled back while paused\n", audible.c_str(), g_decider.name.c_str());
			}
			else if (!pausedHere && g_ownPause)
			{
				g_ownPause = false;
				if (!JukeboxPlayer::IsPaused() && g_listen && !g_override)
				{
					// The drift check below joins again at once (it waits 10 s after a fix otherwise).
					s_lastCheck = 0;
					s_lastFix = g_frame - 600;
					g_tries = 0;
					LOG(1, "[MusicShare] unpaused: back in sync with %s\n", g_decider.name.c_str());
				}
			}
			if (g_ownPause) return;
		}
		// The listener chose something else (not the screen changing under both of them).
		if (g_wasSynced && !synced && m.seq == g_syncedSeq && audible != g_syncTarget && g_ownChoiceFrame >= g_syncedFrame && g_ownChoiceFrame != 0)
		{
			g_override = true;
			LOG(1, "[MusicShare] not synced: this side chose %s\n", audible.c_str());
		}
		g_wasSynced = synced;
		if (synced)
		{
			g_syncedSeq = m.seq;
			g_syncedFrame = g_frame + 1;
			g_syncedMode = Mode();
			g_syncedState = State();
			if (g_listen && !g_override) ApplyPlan();
			// The decider paused (or went on): so does this side. Only a pause made this way is
			// undone this way; one of this side's own stays.
			const bool theirPause = (m.flags & kNowPaused) != 0;
			if (g_listen && !g_override && theirPause && !JukeboxPlayer::IsPaused())
			{
				if (JukeboxPlayer::SetPaused(true))
				{
					s_pausedWithDecider = true;
					LOG(1, "[MusicShare] %s paused: paused here too\n", g_decider.name.c_str());
				}
			}
			else if (!theirPause && s_pausedWithDecider)
			{
				s_pausedWithDecider = false;
				if (JukeboxPlayer::IsPaused() && JukeboxPlayer::SetPaused(false))
					LOG(1, "[MusicShare] %s went on: so does this side\n", g_decider.name.c_str());
			}
			if (theirPause) return;   // nothing to check against a song standing still
			// What this side moves on to by itself when this song ends (the plan's next).
			g_expectedNext = PlanFollows(m.seq) && g_plan.count > 0 ? TargetOf(AsNow(g_plan.e[0]), false) : std::string();
			// The same song is not the same moment of it: this side may have been playing it
			// already (its own queue, a song it had on), or drifted. Off by more than 0.3 s:
			// joined again where the decider is (at most every 10 s). Not while the decider's is
			// still the last screen's: a rematch on the same song played the last match's moment
			// of it, 168 s in (TestLink 12-24).
			if (g_listen && !g_override && g_frame - s_lastCheck >= 120 && g_frame - s_lastFix >= 600 && NowForThisScreen(m, nullptr))
			{
				s_lastCheck = g_frame;
				const JukeboxUi::NowState st = JukeboxUi::NowPlayingState();
				const double there = DeciderPositionNow();
				if (there > 1.0 && st.length > 1.0 && there < st.length - 1.0)
				{
					const double here = std::fmod((std::max)(0.0, st.played), st.length);
					double off = here - there;
					if (off > st.length / 2) off -= st.length;
					if (off < -st.length / 2) off += st.length;
					// Once a match: how far this side's song (started by its own screen) is from
					// the decider's. On a spectator that is how far behind its screen runs.
					static bool s_offLogged = false;
					const bool inMatch = GetMusicManager().IsInMatch() && GetMusicManager().MatchStarted();
					if (!inMatch) s_offLogged = false;
					else if (!s_offLogged)
					{
						s_offLogged = true;
						LOG(1, "[MusicShare] in this match, %s: %+.0f ms from %s's song (+: behind)\n",
							ThisSideSpectates() ? "a spectator" : "the opponent", -off * 1000.0, g_decider.name.c_str());
					}
					if (std::fabs(off) > 0.3)
					{
						s_lastFix = g_frame;
						LOG(1, "[MusicShare] %s is %.2f s off from %s: joining again\n", g_syncTarget.c_str(), off, g_decider.name.c_str());
						PlayTarget(g_syncTarget, there);
					}
				}
			}
		}
		else
			g_planApplied.clear();
		if (!g_listen || g_override || g_syncTarget.empty() || synced)
			return;
		// A match still loading (the versus screen): playing through MusicManager now writes its
		// stand-in song id where the game keeps the match's song, so the match's own song is
		// then never recognised (no length, no song end). The match's first song is made ready
		// for its start instead (the opener).
		if (GetMusicManager().IsInMatch() && !GetMusicManager().MatchStarted())
			return;
		// The match is over (its victory screen): the game is tearing its sound down; the next
		// scene's song is followed once it plays (MusicManager::PlayTrack refuses it here too).
		if (GetMusicManager().IsInMatch() && g_gameVals.pMatchState && *g_gameVals.pMatchState == MatchState_VictoryScreen)
			return;
		// A song of another screen: the decider is not on this one yet (or left it first), and its
		// song for it is said once it plays there. Until then this screen's own song plays here.
		{
			static uint32_t s_heldSeq = 0;
			static uint8_t s_heldScreen = 0xFF;
			std::string why;
			if (!NowForThisScreen(m, &why))
			{
				if (s_heldSeq != m.seq || s_heldScreen != g_screen)
				{
					s_heldSeq = m.seq;
					s_heldScreen = g_screen;
					LOG(1, "[MusicShare] not following %s's %s yet: %s\n", g_decider.name.c_str(), CleanTitle(m.title, sizeof(m.title)).c_str(), why.c_str());
				}
				return;
			}
		}
		if (g_appliedSeq != m.seq) { g_appliedSeq = m.seq; g_tries = 0; }
		if (g_tries >= 3 || (g_tries > 0 && g_frame - g_lastTry < 180))
			return;
		// Joining it part way in: a song still arriving waits until enough is ready at that
		// point (it is asked for from there first), rather than play a stretch not here yet.
		const double joinAt = DeciderPositionNow();
		double ahead = -1.0;
		if (!ReadyToJoin(g_syncTarget, joinAt, &ahead))
			return;
		// A song that just started playing while it arrives is in the Jukebox's list (and, in a
		// match, has a track id) only from its next update: played now, PlayCdNow failed without a
		// word and the next try came 3 s later (TestLink 12-23, in a match: "first sound" logged
		// 2.4 s after hearing of it, the song heard at 5.4 s; the next song 0.1 s, heard at 3.1 s).
		if (g_syncTarget.rfind("shared:", 0) == 0 &&
			(!JukeboxLibrary::FindCd(g_syncTarget) || (GetMusicManager().IsInMatch() && JukeboxLibrary::TrackIdOf(g_syncTarget) < 0)))
			return;
		++g_tries;
		g_lastTry = g_frame;
		LOG(1, "[MusicShare] listening along with %s: %s\n", g_decider.name.c_str(), g_syncTarget.c_str());
		LogFirstSound(g_syncTarget, joinAt, ahead);
		PlayTarget(g_syncTarget, joinAt);
	}

	// ---- The scene table ---------------------------------------------------------------------------
	// Owner's side: its replacements for the songs that play on their own, sent to the room.
	uint32_t g_sceneVersion = 0;
	uint32_t g_sceneSentFrame = 0;

	// ---- Astral sets ----------------------------------------------------------------------------
	// The match loader (0x555A20) puts three astral themes in file slots 0x41-0x43, picked by the
	// player's own Astral Heat BGM option (optData+0xBBB0): 0 -> 603-605, 1 -> 600-602, 2 -> 606-608.
	// The game picks variant A, B or C by slot (the character's script), the same on both sides,
	// but the set is each player's own. A listener whose option differs from the decider's then
	// loaded its own set, so the decider's astral replacements (keyed by file name) never reached
	// it. Each side says which set it loads (Msg_Astral); a listener points its own set's three
	// file names at what the decider hears for the same variant.
	constexpr uint8_t kAstralUnknown = 0xFF;
	const char* const kAstralFiles[3][3] = {
		{ "603_cs_astral_a", "604_cs_astral_b", "605_cs_astral_c" },
		{ "600_astral_a", "601_astral_b", "602_astral_c" },
		{ "606_v2_astral_a", "607_v2_astral_b", "608_v2_astral_c" } };
	std::map<uint64_t, uint8_t> g_astralSets;   // peer -> the set it says its game loads
	uint32_t g_astralSentFrame = 0;

	// This side's Astral Heat BGM option, read only (never written).
	uint8_t AstralSetHere()
	{
		char* base = GetBbcfBaseAdress();
		if (!base) return kAstralUnknown;
		__try
		{
			const unsigned char* opt = reinterpret_cast<GAME_GetOptionData_t>(base + ADDR_GetOptionData)();
			if (!opt) return kAstralUnknown;
			const int v = *reinterpret_cast<const int*>(opt + 0xBBB0);
			return v >= 0 && v <= 2 ? (uint8_t)v : kAstralUnknown;
		}
		__except (EXCEPTION_EXECUTE_HANDLER) { return kAstralUnknown; }
	}

#ifdef _DEBUG
	uint32_t ReadU32Safe(uintptr_t at)
	{
		__try { return *(const uint32_t*)at; }
		__except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
	}
#endif

	// Every two seconds, to the players whose build understands it (their Hello says so).
	void AstralOwnerTick()
	{
		if (!AnyoneListening() || g_frame - g_astralSentFrame < 120) return;
		g_astralSentFrame = g_frame;
		AstralMsg m = {};
		m.set = AstralSetHere();
		static uint8_t s_logged = 0xFE;
		if (m.set != s_logged)
		{
			s_logged = m.set;
			LOG(1, "[MusicShare] astral: this side's game loads set %d (%s...)\n", (int)m.set, m.set <= 2 ? kAstralFiles[m.set][0] : "unknown");
		}
		for (const auto& kv : g_peers)
			if ((kv.second.flags & kHelloAstral) && !IsBlocked(kv.first))
				Send(kv.first, Msg_Astral, &m, sizeof(m));
	}

	// ---- Loudness beyond the file (2026-12-20) --------------------------------------------------
	// A song made louder than its file can hold untouched (JukeboxLibrary::BakedVolumeDb) is shared
	// with only the part in its file; the rest is told in Msg_Loudness, so a listener hears it at
	// the sharer's level relative to the file, on top of its own game music volume (which stays its
	// control; JukeboxLibrary turns the music up while it plays). Only to peers whose Hello has
	// kHelloLoudness; a listener clamps it to 0..+12 dB. Sent again every 10 s and on any change.
	struct LoudnessMsg { uint8_t hash[32]; int16_t centiDb; };
	std::map<std::string, float> g_sharerExtraDb;                        // received: song hash (hex) -> dB
	std::map<std::pair<uint64_t, std::string>, int16_t> g_loudnessSent;  // (peer, hash hex) -> what it was told
	// A scan of the whole music library (or of every replacement) does per-song work that can touch
	// the disk; done in one frame it cost 12-30 ms every second or two on a big library (Kam
	// 2026-12-28: frames dropped while spectating, worse the more players in the room listened
	// along). Such scans go through it in slices instead: about this long per frame, then they
	// carry on in the next one, and act once they are through.
	constexpr double kScanSliceMs = 1.0;
	struct ScanSlice
	{
		LARGE_INTEGER start;
		double tickMs;
		ScanSlice()
		{
			static double s_tickMs = 0.0;
			if (s_tickMs == 0.0) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_tickMs = 1000.0 / (double)f.QuadPart; }
			tickMs = s_tickMs;
			QueryPerformanceCounter(&start);
		}
		bool Over() const { LARGE_INTEGER t; QueryPerformanceCounter(&t); return (t.QuadPart - start.QuadPart) * tickMs >= kScanSliceMs; }
	};
	// A scan whose song needs a file's details not known yet (g_factsMissing, FactsScope) leaves
	// that song for the next frame, by then answered. Held() says to wait; after 10 s on one song
	// (a disk that slow) it gives up on it for this pass, as if its file could not be read.
	struct FactsWait
	{
		int phase = -1;
		size_t at = 0;
		uint32_t since = 0;
		bool Held(const char* scan, int ph, size_t i)
		{
			if (ph != phase || i != at) { phase = ph; at = i; since = g_frame; }
			if (g_frame - since < 600) return true;
			LOG(1, "[MusicShare] %s: a file's details took over 10 s; song %d of the pass skipped\n", scan, (int)i);
			phase = -1;
			return false;
		}
	};

	void LoudnessOwnerTick()
	{
		// Every 2 s a pass over the library (in slices, ScanSlice), then what changed is told.
		static bool s_running = false, s_refresh = false;
		static size_t s_next = 0, s_count = 0;
		static std::vector<std::pair<Hash, int16_t>> s_songs;
		static FactsWait s_wait;
		const std::vector<JukeboxLibrary::Cd>& cds = JukeboxLibrary::Cds();
		FactsScope scope;   // files: from the scans' table (a song whose file is not known yet waits)
		if (!s_running)
		{
			if (g_frame % 120 != 0) return;
			s_running = true;
			s_refresh = g_frame % 600 == 0;
			s_next = 0;
			s_count = cds.size();
			s_songs.clear();
			for (const JukeboxLibrary::Cd& cd : cds) if (cd.mine && cd.exists) AskFacts(cd.path);
		}
		if (cds.size() != s_count) { s_running = false; return; }   // the library changed under the pass: the next one starts over
		const ScanSlice slice;
		for (; s_next < cds.size(); ++s_next)
		{
			if (slice.Over()) return;
			const JukeboxLibrary::Cd& cd = cds[s_next];
			if (!cd.mine || !cd.exists) continue;
			g_factsMissing = false;
			const float extra = JukeboxLibrary::SongVolumeDb(cd.key) - SharedVolumeDb(cd.key);
			Hash h{};
			uint32_t size = 0;
			bool use = extra >= 0.05f;
			if (use)
			{
				auto o = g_outbox.find(cd.key);
				if (o != g_outbox.end() && o->second->state == 1) h = o->second->hash;
				else use = ReadyOnDisk(cd.key, h, size);
			}
			if (g_factsMissing) { if (s_wait.Held("loudness", 0, s_next)) return; continue; }
			if (use) s_songs.push_back({ h, (int16_t)std::lround(extra * 100.0f) });
		}
		s_running = false;
		scope.End();
		const bool refresh = s_refresh;
		const std::vector<std::pair<Hash, int16_t>>& songs = s_songs;
		for (const auto& kv : g_peers)
		{
			if (!(kv.second.flags & kHelloLoudness) || IsBlocked(kv.first)) continue;
			for (const auto& song : songs)
			{
				const auto sent = std::make_pair(kv.first, Hex(song.first.data()));
				auto was = g_loudnessSent.find(sent);
				if (!refresh && was != g_loudnessSent.end() && was->second == song.second) continue;
				LoudnessMsg m = {};
				memcpy(m.hash, song.first.data(), sizeof(m.hash));
				m.centiDb = song.second;
				if (Send(kv.first, Msg_Loudness, &m, sizeof(m)))
				{
					if (was == g_loudnessSent.end() || was->second != song.second)
						LOG(1, "[MusicShare] loudness: %s is %+.2f dB beyond its file, told %llu\n", sent.second.substr(0, 12).c_str(), song.second / 100.0, (unsigned long long)kv.first);
					g_loudnessSent[sent] = song.second;
				}
			}
		}
	}
	void ReceiveLoudness(const uint8_t* p, size_t len)
	{
		if (len != sizeof(LoudnessMsg)) return;
		const LoudnessMsg* m = (const LoudnessMsg*)p;
		const float db = (std::max)(0.0f, (std::min)(12.0f, m->centiDb / 100.0f));   // nobody blasts anyone
		const std::string hex = Hex(m->hash);
		auto it = g_sharerExtraDb.find(hex);
		if (it == g_sharerExtraDb.end() || it->second != db)
			LOG(1, "[MusicShare] loudness: %s plays %+.2f dB beyond its file (its sharer's level)\n", hex.substr(0, 12).c_str(), db);
		g_sharerExtraDb[hex] = db;
	}
	// ---- end of loudness beyond the file ---------------------------------------------------------

	uint32_t Fnv(const void* p, size_t n, uint32_t h = 2166136261u)
	{
		const uint8_t* b = (const uint8_t*)p;
		for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 16777619u;
		return h;
	}

	void SceneOwnerTick(const std::vector<IMPlayer>& room)
	{
		// Every second a pass over the replacements, then the library (in slices, ScanSlice), then
		// the table is sent if it changed.
		static bool s_running = false;
		static int s_phase = 0;
		static size_t s_next = 0, s_count = 0;
		static std::vector<JukeboxLibrary::InPlace> s_replacements;
		static std::vector<SceneEntry> s_entries;
		static FactsWait s_wait;
		FactsScope scope;   // files: from the scans' table (a song whose file is not known yet waits)
		if (!s_running)
		{
			if (!AnyoneListening() || g_frame % 60 != 0) return;
			s_running = true;
			s_phase = 0;
			s_next = 0;
			s_replacements = JukeboxLibrary::CurrentReplacements();
			s_entries.clear();
		}
		std::vector<SceneEntry>& entries = s_entries;
		const ScanSlice slice;
		for (; s_phase == 0 && s_next < s_replacements.size(); ++s_next)
		{
			if (slice.Over()) return;
			const JukeboxLibrary::InPlace& r = s_replacements[s_next];
			if (!JukeboxLibrary::IsSceneSong(r.target)) continue;
			const JukeboxLibrary::Cd* cd = JukeboxLibrary::FindCd(r.cd);
			if (!cd) continue;
			// What this replacement adds to the table (`use`), and a song to make ready on disk.
			g_factsMissing = false;
			SceneEntry e = {};
			bool use = true;
			bool build = false;
			PutString(e.target, sizeof(e.target), r.target);
			if (cd->shared)
			{
				// A song received before: its own hash; the blob is rebuilt from the cache when asked.
				const Entry* en = FindEntry(r.cd.substr(7));
				Hash h;
				if (!en || en->streaming || !Unhex(en->hash, h)) use = false;
				else
				{
					e.kind = Kind_Shared;
					memcpy(e.hash, h.data(), 32);
					const size_t art = en->art ? ArtWireSize(en->hash) : 0;
					if (en->art && !art) use = false;   // kept by an older build: not passed on
					e.size = (uint32_t)(sizeof(BlobHeader) + en->audioBytes + art);
				}
			}
			else if (Shareable(cd))
			{
				// Made ready on disk (once; never all kept in memory): until then, left out.
				Hash h;
				uint32_t size = 0;
				if (!ReadyOnDisk(r.cd, h, size)) { use = false; build = true; }
				else
				{
					e.kind = Kind_Shared;
					memcpy(e.hash, h.data(), 32);
					e.size = size;
					if (cd->mine) GameFingerprint(cd->path, e.srcPrint);
				}
			}
			else
			{
				e.kind = Kind_Game;
				PutString(e.key, sizeof(e.key), r.cd);
				GameFingerprint(cd->path, e.gameHash);
			}
			if (g_factsMissing) { if (s_wait.Held("scene table", 0, s_next)) return; continue; }
			if (build) BuildToDisk(r.cd);
			if (use) entries.push_back(e);
		}
		// Scene songs not replaced but whose file here is not the game's own: this side's version.
		const std::vector<JukeboxLibrary::Cd>& cds = JukeboxLibrary::Cds();
		if (s_phase == 0) { s_phase = 1; s_next = 0; s_count = cds.size(); }
		if (cds.size() != s_count) { s_running = false; return; }   // the library changed under the pass: the next one starts over
		for (; s_next < cds.size(); ++s_next)
		{
			if (slice.Over()) return;
			const JukeboxLibrary::Cd& cd = cds[s_next];
			if (!JukeboxLibrary::IsSceneSong(cd.key)) continue;
			g_factsMissing = false;
			const bool modded = ModdedGameFile(&cd);
			if (g_factsMissing) { if (s_wait.Held("scene table", 1, s_next)) return; continue; }
			if (!modded) continue;
			if (std::any_of(entries.begin(), entries.end(), [&](const SceneEntry& o) { return cd.key == o.target; })) continue;
			Hash h;
			uint32_t size = 0;
			const bool ready = ReadyOnDisk(cd.key, h, size);
			if (g_factsMissing) { if (s_wait.Held("scene table", 1, s_next)) return; continue; }
			if (!ready) { BuildToDisk(cd.key); continue; }
			SceneEntry e = {};
			PutString(e.target, sizeof(e.target), cd.key);
			e.kind = Kind_Shared;
			memcpy(e.hash, h.data(), 32);
			e.size = size;
			entries.push_back(e);
		}
		s_running = false;
		scope.End();
		const uint32_t version = entries.empty() ? 1u : (Fnv(entries.data(), entries.size() * sizeof(SceneEntry)) | 1u);
		if (version == g_sceneVersion && g_frame - g_sceneSentFrame < 60 * 10) return;
		if (version != g_sceneVersion)
			LOG(1, "[MusicShare] scene table: %d song(s) of this side's play in place of the game's\n", (int)entries.size());
		g_sceneVersion = version;
		g_sceneSentFrame = g_frame;
		const int pages = (std::max)(1, (int)((entries.size() + kScenePerPage - 1) / kScenePerPage));
		for (int page = 0; page < pages; ++page)
		{
			SceneMsg m = {};
			m.version = version;
			m.page = (uint8_t)page;
			m.pages = (uint8_t)pages;
			for (int k = 0; k < kScenePerPage && page * kScenePerPage + k < (int)entries.size(); ++k)
				m.e[m.count++] = entries[page * kScenePerPage + k];
			Broadcast(room, Msg_Scene, &m, sizeof(m));
		}
	}

	// Listener's side: everyone's tables, and the game pointed at the owner's songs.
	struct SceneTable
	{
		uint32_t version = 0;
		std::vector<std::vector<SceneEntry>> got;
		std::vector<bool> have;
		std::vector<SceneEntry> whole;   // the last complete table
	};
	std::map<uint64_t, SceneTable> g_scenes;
	std::map<std::string, std::string> g_sceneApplied;   // game file -> the path it is pointed at
	struct SceneBuild { std::shared_ptr<std::atomic<int>> state; };   // 0 building, 1 built, 2 failed
	std::map<std::string, SceneBuild> g_sceneBuilds;   // pac (relative) -> its build

	void ReceiveScene(uint64_t from, const SceneMsg& m)
	{
		if (m.pages == 0 || m.pages > 20 || m.page >= m.pages || m.count > kScenePerPage) return;
		SceneTable& t = g_scenes[from];
		if (t.version != m.version || (int)t.got.size() != m.pages)
		{
			t.version = m.version;
			t.got.assign(m.pages, {});
			t.have.assign(m.pages, false);
		}
		std::vector<SceneEntry> page;
		for (int k = 0; k < m.count; ++k)
		{
			SceneEntry e = m.e[k];
			e.target[sizeof(e.target) - 1] = 0;
			e.key[sizeof(e.key) - 1] = 0;
			if ((e.kind != Kind_Game && e.kind != Kind_Shared) || strncmp(e.target, "ost:", 4) != 0) continue;
			if (e.kind == Kind_Shared && (e.size < sizeof(BlobHeader) || e.size > kMaxBlob)) continue;
			if (e.kind == Kind_Game && strncmp(e.key, "ost:", 4) != 0) continue;
			page.push_back(e);
		}
		t.got[m.page] = page;
		t.have[m.page] = true;
		if (std::all_of(t.have.begin(), t.have.end(), [](bool b) { return b; }))
		{
			std::vector<SceneEntry> whole;
			for (const auto& g : t.got) whole.insert(whole.end(), g.begin(), g.end());
			t.whole = whole;
		}
	}

	// Whose scene table applies: in a match the decider's; in the room the host's (even busy:
	// then that is all this side hears of their party).
	uint64_t SceneOwner()
	{
		if (Deciding()) return 0;
		if (MatchContext()) return PartyOwner();
		const uint64_t host = RoomHostId();
		return host && host != g_me ? host : PartyOwner();
	}

	std::string BgmRel(const std::string& path)
	{
		const std::string base = GamePath("data/Sound/BGM/");
		std::string rel = path;
		if (rel.size() > base.size() && _strnicmp(rel.c_str(), base.c_str(), base.size()) == 0) rel = rel.substr(base.size());
		std::replace(rel.begin(), rel.end(), '\\', '/');
		return rel;
	}

	std::string FileOf(const std::string& path)
	{
		const size_t slash = path.find_last_of("\\/");
		return slash == std::string::npos ? path : path.substr(slash + 1);
	}

	// The song this side plays for a scene entry: here already, or "" (to fetch).
	std::string SceneLocal(const SceneEntry& e)
	{
		if (e.kind == Kind_Game)
		{
			const JukeboxLibrary::Cd* cd = JukeboxLibrary::FindCd(e.key);
			if (!cd || cd->path.empty()) return "";
			uint8_t mine[16];
			if (Known(e.gameHash) && GameFingerprint(cd->path, mine) && memcmp(mine, e.gameHash, 16) != 0) return "";   // a different file
			return e.key;
		}
		const std::string hex = Hex(e.hash);
		if (const Entry* en = FindEntry(hex)) return en->streaming ? std::string() : "shared:" + hex;
		std::string own = OwnKeyForHash(e.hash);
		if (own.empty() && Known(e.srcPrint)) own = OwnKeyForPrint(e.srcPrint);
		return own;
	}

	// JukeboxLibrary::PacPathOf; in a scan a user's song's converted copy is looked for in the
	// scans' table (FactsScope) instead of on disk.
	std::string PacPathHere(const std::string& key)
	{
		if (!FactsFromCache()) return JukeboxLibrary::PacPathOf(key);
		const std::string pac = JukeboxLibrary::PacPathOf(key, false);
		const JukeboxLibrary::Cd* cd = pac.empty() ? nullptr : JukeboxLibrary::FindCd(key);
		if (!cd || !cd->mine) return pac;   // only a user's song's copy is looked for (SourceFor)
		FileFacts f;
		return Facts(pac, f) && f.exists ? pac : std::string();
	}

	// A pac that plays `local` under the target's cue (built once, kept on disk), or "" while it builds.
	std::string ScenePac(const std::string& local, const JukeboxLibrary::Cd& target)
	{
		const std::string source = PacPathHere(local);
		if (local == target.key) return BgmRel(source.empty() ? target.path : source);   // the game's own song (at this side's volume)
		if (source.empty()) return "";
		// Named after the CD and its volume here: a new volume is a new file, not the old one again.
		char volume[24];
		_snprintf_s(volume, _TRUNCATE, "|%.2f", JukeboxLibrary::SongVolumeDb(local));
		const std::string named = local + volume;
		char tag[16];
		sprintf_s(tag, "%08x", Fnv(named.data(), named.size()));
		const std::string rel = "BBCFIM_Shared/scene_" + std::string(tag) + "_" + FileOf(target.path);
		const std::string out = GamePath("data/Sound/BGM/" + rel);
		auto it = g_sceneBuilds.find(rel);
		if (it == g_sceneBuilds.end())
		{
			FileFacts made;
			if (!Facts(out, made)) return std::string();   // (a scan: not known yet)
			SceneBuild b;
			b.state = std::make_shared<std::atomic<int>>(made.exists ? 1 : 0);
			g_sceneBuilds[rel] = b;
			if (*b.state == 0)
			{
				auto state = b.state;
				const std::string original = target.path;
				try
				{
					std::thread([source, original, out, state]() {
						CreateDirectoryW(utf8_to_utf16(GamePath("data/Sound/BGM/BBCFIM_Shared")).c_str(), nullptr);
						std::string err;
						const std::string tmp = out + ".tmp";
						const bool ok = BuildReplacementPacFromPac(source, original, tmp, &err) &&
							MoveFileExW(utf8_to_utf16(tmp).c_str(), utf8_to_utf16(out).c_str(), MOVEFILE_REPLACE_EXISTING);
						if (!ok) LOG(1, "[MusicShare] a scene song could not be made ready: %s\n", err.c_str());
						*state = ok ? 1 : 2;
					}).detach();
				}
				catch (...) { *b.state = 2; }
			}
			it = g_sceneBuilds.find(rel);
		}
		return *it->second.state == 1 ? rel : std::string();
	}

	void ClearSceneOverrides()
	{
		BgmReplacementManager& brm = BgmReplacementManager::GetInstance();
		for (const auto& kv : g_sceneApplied) brm.ClearOverride(kv.first);
		if (!g_sceneApplied.empty()) LOG(1, "[MusicShare] scene songs back to this side's own\n");
		g_sceneApplied.clear();
	}

	// Lower is sooner: what the screen this side is on (or comes to next) plays.
	int SceneRank(const std::string& target)
	{
		const bool room = target.find("Lobby") != std::string::npos || target.find("lobby") != std::string::npos;
		const bool css = target.find("201_") != std::string::npos || target.find("250_") != std::string::npos || target.find("251_") != std::string::npos;
		if (MatchContext()) return css ? 0 : room ? 3 : 1;
		return room ? 0 : css ? 1 : 2;
	}

	bool OverlayOn();
	bool OverlayTarget(const std::string& key);
	bool OverlayFile(const std::string& file);
	bool OverlayApplies(const std::string& file);

	struct SceneMissing { int rank; uint64_t from; SceneEntry e; };
	void SceneListenerTick()
	{
		// Every half second a pass over the owner's table and this side's replacements, in slices
		// (ScanSlice: on a big library each entry's lookups added up to ~16 ms in one frame), then
		// the game is pointed at what it found.
		static bool s_running = false;
		static int s_phase = 0;
		static size_t s_next = 0;
		static uint64_t s_owner = 0;
		static bool s_haveTable = false;
		static std::vector<SceneEntry> s_whole;
		static std::vector<JukeboxLibrary::InPlace> s_replacements;
		static std::map<std::string, std::string> s_want;
		static std::vector<SceneMissing> s_missing;
		static std::set<std::string> s_handled;
		static FactsWait s_wait;
		FactsScope scope;   // files: from the scans' table (an entry whose file is not known yet waits)
		if (!s_running)
		{
			if (g_frame % 30 != 15) return;
			s_running = true;
			s_phase = 0;
			s_next = 0;
			s_owner = SceneOwner();
			s_want.clear();
			s_missing.clear();
			s_handled.clear();
			s_whole.clear();
			s_replacements.clear();
			auto t = g_scenes.find(s_owner);
			s_haveTable = t != g_scenes.end();
			if (g_listen && !g_leftByChoice && s_owner && !IsBlocked(s_owner) && s_haveTable)
			{
				s_whole = t->second.whole;
				s_replacements = JukeboxLibrary::CurrentReplacements();
			}
			for (const SceneEntry& e : s_whole)
				if (e.kind == Kind_Game)
					if (const JukeboxLibrary::Cd* cd = JukeboxLibrary::FindCd(e.key)) AskFacts(cd->path);
		}
		if (SceneOwner() != s_owner) { s_running = false; return; }   // another owner: the next pass starts over
		const uint64_t owner = s_owner;
		typedef SceneMissing Missing;
		std::vector<Missing>& missing = s_missing;
		const ScanSlice slice;
		{
			std::set<std::string>& handled = s_handled;
			for (; s_phase == 0 && s_next < s_whole.size(); ++s_next)
				{
					if (slice.Over()) return;
					const SceneEntry& e = s_whole[s_next];
					const JukeboxLibrary::Cd* target = JukeboxLibrary::FindCd(e.target);
					if (!target || target->path.empty() || !JukeboxLibrary::IsSceneSong(e.target)) continue;
					if (OverlayOn() && OverlayTarget(e.target)) continue;   // each player's own (overlay songs)
					g_factsMissing = false;
					const std::string local = SceneLocal(e);
					const std::string rel = local.empty() ? std::string() : ScenePac(local, *target);
					if (g_factsMissing) { if (s_wait.Held("scene songs", 0, s_next)) return; continue; }
					handled.insert(e.target);
					if (local.empty())
					{
						if (e.kind == Kind_Shared) missing.push_back({ SceneRank(e.target), owner, e });
						continue;
					}
					if (!rel.empty()) s_want[FileOf(target->path)] = rel;
				}
			// This side's own scene replacements the owner does not have: the game's song, as theirs.
			if (s_phase == 0) { s_phase = 1; s_next = 0; }
			for (; s_phase == 1 && s_next < s_replacements.size(); ++s_next)
				{
					if (slice.Over()) return;
					const JukeboxLibrary::InPlace& r = s_replacements[s_next];
					if (handled.count(r.target) || !JukeboxLibrary::IsSceneSong(r.target) || (OverlayOn() && OverlayTarget(r.target))) continue;
					const JukeboxLibrary::Cd* target = JukeboxLibrary::FindCd(r.target);
					if (target && !target->path.empty())
					{
						g_factsMissing = false;
						const std::string own = PacPathHere(r.target);   // at this side's volume for it
						if (g_factsMissing) { if (s_wait.Held("scene songs", 1, s_next)) return; continue; }
						s_want[r.file] = BgmRel(own.empty() ? target->path : own);
					}
				}
		}
		// Through: the rest of the pass runs now, in this frame (small). On a copy of what was
		// found, so that if a file is not known yet it runs again next frame from the same start.
		s_phase = 2;
		g_factsMissing = false;
		std::map<std::string, std::string> want = s_want;   // game file name -> relative path to point it at
		// The owner's game loads another astral set than this side's: this side's three astral
		// files play what the owner hears for the same variant (its replacement, else its game's).
		// (Not when the Astrals play per player: the overlay songs below.)
		static std::string s_astralLogged;
		std::string astralLog;
		const bool astral = g_listen && !g_leftByChoice && owner && !IsBlocked(owner) && !OverlayOn();
		if (astral)
		{
			auto theirs = g_astralSets.find(owner);
			const uint8_t mine = AstralSetHere();
			if (theirs != g_astralSets.end() && mine != kAstralUnknown && theirs->second != mine)
			{
				auto t = g_scenes.find(owner);
				for (int v = 0; v < 3; ++v)
				{
					const std::string theirKey = std::string("ost:") + kAstralFiles[theirs->second][v];
					const JukeboxLibrary::Cd* here = JukeboxLibrary::FindCd(std::string("ost:") + kAstralFiles[mine][v]);
					if (!here || here->path.empty() || !JukeboxLibrary::FindCd(theirKey)) continue;
					std::string local = theirKey;   // not in their table: their game's own song
					if (t != g_scenes.end())
						for (const SceneEntry& e : t->second.whole)
							if (theirKey == e.target) { local = SceneLocal(e); break; }
					// Theirs still on its way (fetched above) or being made ready: this side's own
					// meanwhile, not whatever their table says for this file (they do not hear it).
					const std::string rel = local.empty() ? std::string() : ScenePac(local, *here);
					if (rel.empty()) { want.erase(FileOf(here->path)); continue; }
					want[FileOf(here->path)] = rel;
					astralLog += FormatText(" %s=%s", FileOf(here->path).c_str(), local.c_str());
				}
				astralLog = FormatText("set %d here, set %d theirs:", (int)mine, (int)theirs->second) + astralLog;
			}
		}
		if (g_factsMissing && s_wait.Held("scene songs", 2, 0)) return;
		s_running = false;
		scope.End();
		if (astral && astralLog != s_astralLogged)
		{
			s_astralLogged = astralLog;
			if (!astralLog.empty()) LOG(1, "[MusicShare] astral: %s\n", astralLog.c_str());
		}
		// Everyone else's character select, versus and intro songs too, after the owner's: one of
		// them may decide this side's next match.
		if (g_listen)
			for (const auto& kv : g_scenes)
			{
				if (kv.first == owner || IsBlocked(kv.first)) continue;
				for (const SceneEntry& e : kv.second.whole)
					if (e.kind == Kind_Shared && SceneRank(e.target) <= 1 && SceneLocal(e).empty() && !(OverlayOn() && OverlayTarget(e.target)))
						missing.push_back({ 10 + SceneRank(e.target), kv.first, e });
			}
		// Point the game at them (what changed only).
		BgmReplacementManager& brm = BgmReplacementManager::GetInstance();
		// Overlay songs playing per player: their files are the overlay's now (cleared here only if
		// the overlay does not point them anywhere itself).
		if (OverlayOn())
			for (auto it = g_sceneApplied.begin(); it != g_sceneApplied.end();)
			{
				if (!OverlayFile(it->first)) { ++it; continue; }
				if (!OverlayApplies(it->first)) brm.ClearOverride(it->first);
				want.erase(it->first);
				it = g_sceneApplied.erase(it);
			}
		for (auto it = g_sceneApplied.begin(); it != g_sceneApplied.end();)
		{
			if (!want.count(it->first))
			{
				if (!(g_openerFile.set && g_openerFile.fileName == it->first)) brm.ClearOverride(it->first);   // (not the opener's)
				it = g_sceneApplied.erase(it);
			}
			else ++it;
		}
		// The match's first song has its own override for its match: it wins for that one file.
		if (g_openerFile.set) want.erase(g_openerFile.fileName);
		for (const auto& kv : want)
		{
			auto had = g_sceneApplied.find(kv.first);
			// (Also checked against the table itself: something else may have cleared it, such as
			// the match's first song putting its own entry back after the match.)
			if (had != g_sceneApplied.end() && had->second == kv.second && brm.OverrideOf(kv.first) == kv.second) continue;
			if (brm.SetOverride(kv.first, kv.second))
			{
				g_sceneApplied[kv.first] = kv.second;
				LOG(1, "[MusicShare] scene: %s plays %s here, like the owner's\n", kv.first.c_str(), kv.second.c_str());
			}
		}
		// Fetch what is missing, the soonest needed first; only while nothing else arrives.
		if (!g_in.active && !missing.empty() && OwnIndexDone())
		{
			std::stable_sort(missing.begin(), missing.end(), [](const Missing& a, const Missing& b) { return a.rank < b.rank; });
			const Missing& m = missing.front();
			Want(m.from, m.e.hash, m.e.size, std::string(m.e.target + 4), false);
		}
	}

	// ---- Overlay songs: Bang's theme and the Astrals, each player's own (Kam 2026-12-20) --------
	// "each player should have their own theme ... the decider doesnt matter, what matters is who
	// is doing it": when a player performs Bang's Fu-Rin-Ka-Zan or an Astral, both games play that
	// player's theme (their replacement of the game file, else the game's own).
	//
	// The game does all the playing, as in vanilla (docs/Decompilation/Bgm.md "Match"): the match
	// loader (0x555A20) reads file slot 0x40 = 088_btl_bangthem2_short and 0x41-0x43 = the Astral
	// set of this side's option into resident buffers (pointer and size at 0x88E4C8 + slot * 8),
	// and 0x56B850 builds sound slot 5 on them (cues 0-2 Astral A-C, cue 3 Bang). This side points
	// those files at provisional .pacs of its own (the file's own sound bank, an ADPCM wave bank of
	// silence as long as the longest candidate), and at the moment the game starts a cue writes the
	// performer's song into the buffer that cue plays from, then the rest as it arrives (as
	// PushStream does for the match's song). Trigger, volume, slot 4's mute and ramp back, stops,
	// pause: the game's own. Nothing of the game's state is written: audio buffers only.
	//
	// The performer, proven from the code (2026-12-20):
	// - Bang: 0x55F780 loops over both sides; a side whose character is Bang (+0x34 == 8) in
	//   Overdrive (FUN_00571BB0: its player object's +0x1C0 != 0) starts cue 3 by the call at
	//   0x55FF65 (when the flag 0x4000000 is clear). That call is redirected here (BangThemePlay):
	//   the performer is the Bang whose +0x1C0 is not 0 at that moment.
	// - Astral: the script function 0x58D9C0 (stdcall(variant), entity vtable slot 1032 in the
	//   base (0x9509E4) and player (0x9565F4) vtables, its only two references) calls 0x561DB0,
	//   which plays cue `variant`. Its `this` (ecx) is the object whose script ran it; its root
	//   player (+0x1E8, players own themselves) is the performer. The two vtable entries are
	//   wrapped (AstralBgm).
	//
	// Bandwidth: the other player's songs come on a lane of their own (Msg_OvWant/OvChunk), each
	// only as far as needed: the first 15 s of each first (character select, at the fast rate),
	// Bang's only when a Bang is in the match; in a match after the match's song (it never waits),
	// unless the overlay song is heard (slot 5 plays: the match's song is muted) or Bang's head
	// start is still missing while no match song arrives.
	constexpr int kOvSlots = 4;                       // file slot 0x40 + i: 0 Bang's theme, 1-3 Astral A-C
	constexpr int kOvBang = 0;
	constexpr const char* kBangFile = "088_btl_bangthem2_short";
	constexpr uint32_t kOvBlock = Adpcm::kBlockPerChannel * 2;   // one stereo ADPCM block
	constexpr uint32_t kOvSpb = (uint32_t)Adpcm::SamplesPerBlock(Adpcm::kBlockPerChannel);
	constexpr uint32_t kOvMaxSeconds = 300;           // longer is never heard (an Astral ends the match)
	constexpr uint32_t kOvMaxAudio = (kOvMaxSeconds * kShareRate + kOvSpb - 1) / kOvSpb * kOvBlock;
	constexpr uint32_t kOvPrefixAudio = (15 * kShareRate + kOvSpb - 1) / kOvSpb * kOvBlock;   // the head start
	constexpr size_t kOvSyncWrite = 64 * kOvBlock;    // written in the trigger itself (2 s)
	constexpr size_t kOvFrameWrite = 2048 * kOvBlock; // then each frame (1 MB, 64 s of music)
	constexpr uintptr_t kFileSlotTable = 0x0088E4C8;  // file slots: {data, size} x n (RVA)
	constexpr uintptr_t kCharSelBlocks = 0x1648;      // engine + side * 0x20: the side's character id at +0
	constexpr uintptr_t kPlayerObjects = 0x25E8;      // engine + side * 4: the side's player object

	// One side's theme for one slot: a song of this side's (a CD) or one of theirs to fetch.
	struct OvSource
	{
		std::string id;          // "L:<cd>|<volume>" / "R:<hash>": a new id is a new plan
		std::string localKey;    // here: the CD that plays
		Hash hash{};             // theirs: the song as sent
		uint32_t size = 0;
		uint64_t from = 0;
		std::string title;
	};
	struct OvLocal { std::shared_ptr<Out> out; bool failed = false; uint32_t lastUse = 0; };
	std::map<std::string, OvLocal> g_ovLocal;         // CD key -> its song made ready here
	struct OvFetch
	{
		Hash hash{};
		uint32_t size = 0;
		uint64_t from = 0;
		std::string title;
		std::shared_ptr<std::vector<uint8_t>> data = std::make_shared<std::vector<uint8_t>>();
		bool asked = false, urgent = false, failed = false, headerOk = false, logged = false;
		BlobHeader header{};
		uint32_t lastFrame = 0, lastUse = 0;
	};
	std::map<std::string, OvFetch> g_ovFetch;         // hash -> what is here of another player's song
	struct OvSlot
	{
		OvSource src[2];         // each side's theme
		std::string fileName;    // the game file the match loader reads ("088_btl_bangthem2_short.pac")
		std::string original;    // its path: the sound bank the provisional .pac reuses
		uint32_t audioBytes = 0; // the provisional .pac's audio
		std::string plan;        // what it was made for
		int pac = 0;             // 0 none, 1 being written, 2 ready, 3 failed
		uint32_t pacGen = 0;
		std::string rel, path;
		size_t pacSize = 0, audioStart = 0;
		uint8_t head[64] = {};
		// In the match: the buffer the game read it into, whose song is in it, how far.
		uint8_t* buf = nullptr;
		size_t bufSize = 0;
		int writer = -1;
		size_t filled = 0, pushed = 0;
		bool playing = false;
		bool missLogged = false;
	};
	OvSlot g_ov[kOvSlots];
	bool g_ovActive = false;
	bool OverlayOn() { return g_ovActive; }
	bool g_ovHooks = false;
	uint32_t g_ovGen = 0;
	std::map<std::string, std::string> g_ovApplied;   // game file -> what the overlay points it at
	bool OverlayApplies(const std::string& file) { return g_ovApplied.count(file) != 0; }
	struct OvBuilt { int slot = 0; uint32_t gen = 0; bool ok = false; std::string err, path; size_t pacSize = 0; uint8_t head[64] = {}; };
	std::vector<OvBuilt> g_ovBuilt;                   // under g_doneLock

	const char* OvName(int f)
	{
		static const char* const kNames[kOvSlots] = { "Bang's theme", "Astral A", "Astral B", "Astral C" };
		return f >= 0 && f < kOvSlots ? kNames[f] : "?";
	}

	// The match players by side (this side included): 0 when not known.
	uint64_t SidePlayer(int side)
	{
		if (TestLink::Active())
		{
			if (TestLink::Self().seat == side) return g_me;
			for (const TestLink::Player& p : TestLink::Peers())
				if (p.seat == side && p.match == TestLink::Self().match && p.match != 0) return p.id;
			return 0;
		}
		RoomManager* rm = g_interfaces.pRoomManager;
		if (!rm) return 0;
		for (const IMPlayer& p : rm->GetIMPlayersInCurrentMatchNonSpec())
			if (p.matchPlayerIndex == side) return p.steamID.ConvertToUint64();
		if (!rm->IsThisPlayerSpectator() && rm->GetThisPlayerMatchPlayerIndex() == side) return g_me;
		return 0;
	}

	uintptr_t EngineAddr()
	{
		char* base = GetBbcfBaseAdress();
		return base ? (uintptr_t)base + ADDR_EngineSingleton : 0;
	}

	// The side's character (character select's pick, the match's in a match), -1 unknown.
	int CharOfSide(int side)
	{
		const uintptr_t engine = EngineAddr();
		if (!engine) return -1;
		__try { return *(const int*)(engine + kCharSelBlocks + side * 0x20); }
		__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
	}

	bool BangInMatch() { return CharOfSide(0) == 8 || CharOfSide(1) == 8; }

	uintptr_t PlayerObject(int side)
	{
		const uintptr_t engine = EngineAddr();
		if (!engine) return 0;
		__try { return *(const uintptr_t*)(engine + kPlayerObjects + side * 4); }
		__except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
	}

	// The side whose object (or whose root player, +0x1E8) this is; -1 neither.
	int SideOfEntity(void* self)
	{
		__try
		{
			uintptr_t root = *(const uintptr_t*)((uintptr_t)self + 0x1E8);
			for (int s = 0; s < 2; ++s)
			{
				const uintptr_t p = PlayerObject(s);
				if (p && (p == (uintptr_t)self || p == root)) return s;
			}
		}
		__except (EXCEPTION_EXECUTE_HANDLER) {}
		return -1;
	}

	// Bang's theme starts: the Bang in Overdrive (FUN_00571BB0: +0x1C0 != 0), else the only Bang.
	int BangPerformer()
	{
		int only = -1, od = -1, bangs = 0;
		for (int s = 0; s < 2; ++s)
		{
			const uintptr_t p = PlayerObject(s);
			if (!p) continue;
			__try
			{
				if (*(const int*)(p + 0x34) != 8) continue;
				++bangs;
				only = s;
				if (od < 0 && *(const int*)(p + 0x1C0) != 0) od = s;
			}
			__except (EXCEPTION_EXECUTE_HANDLER) {}
		}
		return od >= 0 ? od : bangs == 1 ? only : -1;
	}

	bool OverlayPeerOk(uint64_t id)
	{
		if (id == g_me) return true;
		auto p = g_peers.find(id);
		return p != g_peers.end() && (p->second.flags & kHelloOverlay) && !IsBlocked(id);
	}

	// Both match players play overlay songs per player (this side listening along).
	bool OverlayWanted()
	{
		if (!g_ovHooks || !g_listen || !MatchContext()) return false;
		const uint64_t a = SidePlayer(0), b = SidePlayer(1);
		return a && b && a != b && OverlayPeerOk(a) && OverlayPeerOk(b);
	}

	std::string OvTargetKey(int f, uint8_t set)
	{
		if (f == kOvBang) return std::string("ost:") + kBangFile;
		return set <= 2 ? std::string("ost:") + kAstralFiles[set][f - 1] : std::string();
	}

	// A game song an overlay slot plays from (the legacy scene table leaves these to the overlay).
	bool OverlayTarget(const std::string& key)
	{
		if (key == std::string("ost:") + kBangFile) return true;
		for (int set = 0; set < 3; ++set)
			for (int v = 0; v < 3; ++v)
				if (key == std::string("ost:") + kAstralFiles[set][v]) return true;
		return false;
	}

	bool OverlayFile(const std::string& file)
	{
		std::string f = file;
		std::transform(f.begin(), f.end(), f.begin(), [](unsigned char c) { return (char)std::tolower(c); });
		if (f == std::string(kBangFile) + ".pac") return true;
		for (int set = 0; set < 3; ++set)
			for (int v = 0; v < 3; ++v)
				if (f == std::string(kAstralFiles[set][v]) + ".pac") return true;
		return false;
	}

	uint8_t AstralSetOf(uint64_t id)
	{
		if (id != g_me)
		{
			auto t = g_astralSets.find(id);
			if (t != g_astralSets.end()) return t->second;
		}
		return AstralSetHere();   // not said: assumed to be this side's
	}

	// What `id` plays for the game song `target`: their replacement (here already, or to fetch),
	// else the game's own.
	OvSource OvSourceOf(uint64_t id, const std::string& target)
	{
		OvSource s;
		if (id == g_me)
		{
			s.localKey = target;
			for (const JukeboxLibrary::InPlace& r : JukeboxLibrary::CurrentReplacements())
				if (r.target == target) { s.localKey = r.cd; break; }
		}
		else
		{
			const SceneEntry* e = nullptr;
			auto t = g_scenes.find(id);
			if (t != g_scenes.end())
				for (const SceneEntry& x : t->second.whole)
					if (target == x.target) { e = &x; break; }
			if (!e) s.localKey = target;   // not replaced: their game's own
			else
			{
				const std::string local = SceneLocal(*e);
				if (!local.empty()) s.localKey = local;
				else if (e->kind == Kind_Shared) { memcpy(s.hash.data(), e->hash, 32); s.size = e->size; s.from = id; }
				else s.localKey = e->key;   // their game song, another file here: this side's of it
			}
		}
		if (!s.localKey.empty())
		{
			const JukeboxLibrary::Cd* cd = JukeboxLibrary::FindCd(s.localKey);
			if (!cd || !cd->exists) { s.localKey = target; cd = JukeboxLibrary::FindCd(target); }
			s.title = cd ? cd->title : s.localKey;
			char volume[24];
			_snprintf_s(volume, _TRUNCATE, "|%.2f", cd && cd->mine ? JukeboxLibrary::SongVolumeDb(s.localKey) : 0.0f);
			s.id = "L:" + s.localKey + volume;
		}
		else
		{
			s.id = "R:" + Hex(s.hash.data());
			s.title = "their song " + Hex(s.hash.data()).substr(0, 8);
		}
		return s;
	}

	// A source's audio as far as it is here: whole ADPCM blocks from `audio`, `have` of them here,
	// `total` in all (capped at kOvMaxAudio; a bound until its header is here). False: not usable.
	bool OvAudio(const OvSource& s, const uint8_t*& audio, size_t& have, uint32_t& total)
	{
		audio = nullptr; have = 0; total = 0;
		const uint8_t* blob = nullptr;
		size_t bytes = 0;
		uint32_t bound = 0;
		if (!s.localKey.empty())
		{
			auto l = g_ovLocal.find(s.localKey);
			if (l == g_ovLocal.end() || l->second.failed || !l->second.out || l->second.out->state != 1) return false;
			blob = l->second.out->blob.data();
			bytes = l->second.out->blob.size();
		}
		else
		{
			auto f = g_ovFetch.find(Hex(s.hash.data()));
			if (s.size > sizeof(BlobHeader)) bound = (std::min)((uint32_t)((s.size - sizeof(BlobHeader)) / kOvBlock * kOvBlock), kOvMaxAudio);
			if (f == g_ovFetch.end() || f->second.failed) { total = bound; return false; }
			if (!f->second.headerOk) { total = bound; return true; }
			blob = f->second.data->data();
			bytes = f->second.data->size();
		}
		if (bytes < sizeof(BlobHeader)) { total = bound; return !bound ? false : true; }
		BlobHeader h;
		memcpy(&h, blob, sizeof(h));
		if (h.rate != kShareRate || h.channels != 2 || h.blockPerChannel != Adpcm::kBlockPerChannel) return false;   // another format: not playable here
		total = (std::min)(h.audioBytes / kOvBlock * kOvBlock, kOvMaxAudio);
		audio = blob + sizeof(BlobHeader);
		have = (std::min)((bytes - sizeof(BlobHeader)) / kOvBlock * kOvBlock, (size_t)total);
		return true;
	}

	// The song of a CD of this side's, made ready as it would be sent (32 kHz stereo ADPCM).
	void OvEnsureLocal(const std::string& key)
	{
		OvLocal& l = g_ovLocal[key];
		l.lastUse = g_frame;
		if (l.out || l.failed) return;
		l.out = EnsureOut(key);
		if (!l.out) l.failed = true;
	}

	// ---- The provisional .pacs ---------------------------------------------------------------
	void OvDeleteLater(const std::string& path)
	{
		if (!path.empty()) PostFileJob([path]() { DeleteFileW(utf8_to_utf16(path).c_str()); });
	}

	void OvClearSlot(int f, bool deleteFile)
	{
		OvSlot& o = g_ov[f];
		auto had = g_ovApplied.find(o.fileName);
		if (had != g_ovApplied.end())
		{
			BgmReplacementManager::GetInstance().ClearOverride(o.fileName);
			g_ovApplied.erase(had);
		}
		if (deleteFile) OvDeleteLater(o.path);
		o = OvSlot();
	}

	void OvBuildPac(int f)
	{
		OvSlot& o = g_ov[f];
		o.pac = 1;
		o.pacGen = ++g_ovGen;
		o.rel = "BBCFIM_Shared/overlay_" + std::to_string(o.pacGen) + "_" + o.fileName;
		o.path = GamePath("data/Sound/BGM/" + o.rel);
		const std::string original = o.original, path = o.path;
		const uint32_t audioBytes = o.audioBytes, gen = o.pacGen;
		if (!PostFileJob([f, gen, original, path, audioBytes]() {
			OvBuilt b;
			b.slot = f;
			b.gen = gen;
			b.path = path;
			try
			{
				std::vector<unsigned char> audio(audioBytes);
				for (size_t at = 0; at + kOvBlock <= audio.size(); at += kOvBlock) { audio[at + 2] = 16; audio[at + 4] = 16; }   // silent blocks
				CreateDirectoryW(utf8_to_utf16(GamePath("data/Sound/BGM/BBCFIM_Shared")).c_str(), nullptr);
				b.ok = WriteAdpcmReplacementPac(original, path, audio, kShareRate, 2, (unsigned long long)(audioBytes / kOvBlock) * kOvSpb, &b.err);
				if (b.ok)
				{
					HANDLE h = CreateFileW(utf8_to_utf16(path).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
					LARGE_INTEGER size = {};
					DWORD got = 0;
					b.ok = h != INVALID_HANDLE_VALUE && GetFileSizeEx(h, &size) && ReadFile(h, b.head, sizeof(b.head), &got, nullptr) && got == sizeof(b.head);
					if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
					b.pacSize = (size_t)size.QuadPart;
					if (!b.ok) b.err = "cannot read it back";
				}
			}
			catch (...) { b.ok = false; b.err = "out of memory"; }
			std::lock_guard<std::mutex> g(g_doneLock);
			g_ovBuilt.push_back(b);
		}))
			o.pac = 3;
	}

	void OvTakeBuilt()
	{
		std::vector<OvBuilt> built;
		{
			std::lock_guard<std::mutex> g(g_doneLock);
			built.swap(g_ovBuilt);
		}
		for (const OvBuilt& b : built)
		{
			OvSlot& o = g_ov[b.slot];
			if (o.pac != 1 || o.pacGen != b.gen)
			{
				// Replaced (or stopped) while it was written.
				OvDeleteLater(b.path);
				continue;
			}
			if (!b.ok)
			{
				LOG(1, "[MusicShare] overlay: %s could not be made ready: %s\n", OvName(b.slot), b.err.c_str());
				o.pac = 3;
				continue;
			}
			o.pac = 2;
			o.pacSize = b.pacSize;
			o.audioStart = b.pacSize - o.audioBytes;
			memcpy(o.head, b.head, sizeof(o.head));
			if (BgmReplacementManager::GetInstance().SetOverride(o.fileName, o.rel))
				g_ovApplied[o.fileName] = o.rel;
			LOG(1, "[MusicShare] overlay: %s ready (%s, %u KB of audio): P1 %s, P2 %s\n", OvName(b.slot), o.rel.c_str(),
				o.audioBytes / 1024, o.src[0].title.c_str(), o.src[1].title.c_str());
		}
	}

	// Character select: what each slot plays for each side, and the .pacs made for it.
	void OvPlan()
	{
		const uint64_t ids[2] = { SidePlayer(0), SidePlayer(1) };
		const uint8_t mine = AstralSetHere();
		for (int f = 0; f < kOvSlots; ++f)
		{
			OvSlot& o = g_ov[f];
			const std::string slotKey = OvTargetKey(f, mine);
			const JukeboxLibrary::Cd* slotCd = slotKey.empty() ? nullptr : JukeboxLibrary::FindCd(slotKey);
			if (!slotCd || slotCd->path.empty()) { if (o.pac || !o.plan.empty()) OvClearSlot(f, true); continue; }
			OvSource src[2];
			for (int s = 0; s < 2; ++s)
			{
				const std::string target = OvTargetKey(f, AstralSetOf(ids[s]));
				src[s] = target.empty() ? OvSource() : OvSourceOf(ids[s], target);
			}
			const OvSource base = OvSourceOf(g_me, slotKey);
			if (src[0].id.empty() || src[1].id.empty() || (src[0].id == base.id && src[1].id == base.id))
			{
				// Both play what this side's game plays anyway: nothing to do.
				if (o.pac || !o.plan.empty()) OvClearSlot(f, true);
				continue;
			}
			// The buffer holds the longest of them.
			uint32_t audioBytes = 0;
			bool known = true;
			for (int s = 0; s < 2; ++s)
			{
				if (!src[s].localKey.empty()) OvEnsureLocal(src[s].localKey);
				const uint8_t* a; size_t have; uint32_t total;
				const bool usable = OvAudio(src[s], a, have, total);
				if (src[s].localKey.empty())   // theirs: the bound from its size (the header would change the plan)
					total = src[s].size > sizeof(BlobHeader) ? (std::min)((uint32_t)((src[s].size - sizeof(BlobHeader)) / kOvBlock * kOvBlock), kOvMaxAudio) : 0;
				else
				{
					auto l = g_ovLocal.find(src[s].localKey);
					if (!l->second.failed && (!l->second.out || Building(*l->second.out))) known = false;   // still being made ready
					else if (!usable) total = 0;
				}
				audioBytes = (std::max)(audioBytes, total);
			}
			if (!known) continue;   // next time
			audioBytes = (std::max)(audioBytes, kOvBlock);
			const std::string plan = src[0].id + "|" + src[1].id + "|" + std::to_string(audioBytes) + "|" + slotCd->path;
			o.src[0] = src[0];
			o.src[1] = src[1];
			if (plan == o.plan)
			{
				// Something else may have cleared it (the scene table, the match's first song).
				if (o.pac == 2 && BgmReplacementManager::GetInstance().OverrideOf(o.fileName) != o.rel &&
						BgmReplacementManager::GetInstance().SetOverride(o.fileName, o.rel))
					g_ovApplied[o.fileName] = o.rel;
				continue;
			}
			const std::string oldPath = o.path;
			const OvSource keep[2] = { src[0], src[1] };
			OvClearSlot(f, false);
			OvDeleteLater(oldPath);
			o.src[0] = keep[0];
			o.src[1] = keep[1];
			o.plan = plan;
			o.fileName = FileOf(slotCd->path);
			o.original = slotCd->path;
			o.audioBytes = audioBytes;
			LOG(1, "[MusicShare] overlay: %s plays P1's %s, P2's %s (%u KB buffer)\n", OvName(f), src[0].title.c_str(), src[1].title.c_str(), audioBytes / 1024);
			OvBuildPac(f);
		}
	}

	// ---- Fetching the other player's overlay songs ------------------------------------------------
	void OvSendWant(OvFetch& fe, uint8_t flags)
	{
		OvWantMsg w = {};
		memcpy(w.hash, fe.hash.data(), 32);
		w.size = fe.size;
		w.offset = (uint32_t)fe.data->size();
		w.flags = flags;
		Send(fe.from, Msg_OvWant, &w, sizeof(w));
	}

	void OvCancelFetch(OvFetch& fe)
	{
		if (!fe.asked) return;
		CancelMsg c;
		memcpy(c.hash, fe.hash.data(), 32);
		Send(fe.from, Msg_OvCancel, &c, sizeof(c));
		fe.asked = false;
		fe.urgent = false;
	}

	// How much of a fetched song is wanted at most (its audio up to kOvMaxAudio).
	size_t OvFetchCap(const OvFetch& fe)
	{
		if (fe.headerOk) return sizeof(BlobHeader) + (std::min)((size_t)fe.header.audioBytes, (size_t)kOvMaxAudio);
		return (std::min)((size_t)fe.size, sizeof(BlobHeader) + (size_t)kOvMaxAudio);
	}

	void OvFetchTick()
	{
		struct Need { int rank = 1 << 30; std::string hex; bool urgent = false; };
		std::map<uint64_t, Need> best;   // per player: the most needed of their songs
		const bool bang = BangInMatch();
		const bool slot5 = JukeboxPlayer::SlotLive(5);
		const bool inMatch = GetMusicManager().IsInMatch();
		const bool matchSongArriving = g_stream.active && !g_stream.endFrame;
		for (int f = 0; f < kOvSlots; ++f)
			for (int s = 0; s < 2; ++s)
			{
				const OvSource& src = g_ov[f].src[s];
				if (src.id.rfind("R:", 0) != 0 || !src.from || g_ov[f].plan.empty()) continue;
				if (f == kOvBang && !bang) continue;   // no Bang in this match: his theme never plays
				const std::string hex = Hex(src.hash.data());
				OvFetch& fe = g_ovFetch[hex];
				if (!fe.size) { fe.hash = src.hash; fe.size = src.size; fe.from = src.from; fe.title = src.title; }
				fe.lastUse = g_frame;
				if (fe.failed || fe.from != src.from) continue;
				const size_t have = fe.data->size(), cap = OvFetchCap(fe);
				if (have >= cap) continue;
				const bool headStart = have < (std::min)(cap, sizeof(BlobHeader) + (size_t)kOvPrefixAudio);
				const bool heardNow = slot5 && g_ov[f].playing && g_ov[f].writer == s;
				const int rank = heardNow ? 0 : (headStart ? 10 : 20) + (f == kOvBang ? 0 : 1);
				Need& n = best[src.from];
				if (rank < n.rank)
				{
					n.rank = rank;
					n.hex = hex;
					n.urgent = heardNow || (f == kOvBang && headStart && inMatch && !matchSongArriving);
				}
			}
		// One song a player at a time: what is asked of them changes with what is needed most.
		for (auto& kv : g_ovFetch)
		{
			OvFetch& fe = kv.second;
			if (!fe.asked) continue;
			auto b = best.find(fe.from);
			if (b == best.end() || b->second.hex != kv.first || !g_peers.count(fe.from)) OvCancelFetch(fe);
		}
		for (const auto& kv : best)
		{
			if (!g_peers.count(kv.first)) continue;
			OvFetch& fe = g_ovFetch[kv.second.hex];
			if (!fe.asked)
			{
				fe.asked = true;
				fe.urgent = kv.second.urgent;
				fe.lastFrame = g_frame;
				OvSendWant(fe, fe.urgent ? kOvWantUrgent : 0);
				LOG(1, "[MusicShare] overlay: fetching %s from %u KB%s\n", fe.title.c_str(), (unsigned)(fe.data->size() / 1024), fe.urgent ? " (urgent)" : "");
			}
			else if (fe.urgent != kv.second.urgent)
			{
				fe.urgent = kv.second.urgent;
				OvSendWant(fe, (uint8_t)(kOvWantUpdate | (fe.urgent ? kOvWantUrgent : 0)));
			}
			else if (g_frame - fe.lastFrame > 60 * 10)
			{
				fe.lastFrame = g_frame;   // nothing came for 10 s: asked again from where it is
				OvSendWant(fe, fe.urgent ? kOvWantUrgent : 0);
			}
		}
		// Kept for rematches, up to ~64 MB: the least recently needed go first.
		size_t bytes = 0;
		for (const auto& kv : g_ovFetch) bytes += kv.second.data->size();
		while (bytes > (64u << 20))
		{
			auto oldest = g_ovFetch.end();
			for (auto it = g_ovFetch.begin(); it != g_ovFetch.end(); ++it)
				if (!it->second.asked && it->second.lastUse != g_frame && (oldest == g_ovFetch.end() || it->second.lastUse < oldest->second.lastUse)) oldest = it;
			if (oldest == g_ovFetch.end()) break;
			bytes -= oldest->second.data->size();
			g_ovFetch.erase(oldest);
		}
	}

	void OvReceiveChunk(uint64_t from, const uint8_t* p, size_t len)
	{
		if (len <= sizeof(ChunkHead) || len > sizeof(ChunkHead) + kChunkData) return;
		const ChunkHead* c = (const ChunkHead*)p;
		auto it = g_ovFetch.find(Hex(c->hash));
		if (it == g_ovFetch.end()) return;
		OvFetch& fe = it->second;
		std::vector<uint8_t>& buf = *fe.data;
		if (!fe.asked || fe.from != from || c->total != fe.size || c->offset != buf.size()) return;
		const size_t n = len - sizeof(ChunkHead);
		if (buf.size() + n > fe.size) { fe.failed = true; OvCancelFetch(fe); return; }
		buf.insert(buf.end(), p + sizeof(ChunkHead), p + len);
		fe.lastFrame = g_frame;
		if (!fe.headerOk && buf.size() >= sizeof(BlobHeader))
		{
			memcpy(&fe.header, buf.data(), sizeof(BlobHeader));
			if (!HeaderOk(fe.header, fe.size) || fe.header.rate != kShareRate || fe.header.channels != 2)
			{
				LOG(1, "[MusicShare] overlay: %s is not a song this side can play over the match, dropped\n", fe.title.c_str());
				fe.failed = true;
				OvCancelFetch(fe);
				return;
			}
			fe.headerOk = true;
			fe.title = CleanTitle(fe.header.title, sizeof(fe.header.title));
		}
		const size_t prefix = sizeof(BlobHeader) + kOvPrefixAudio;
		if (!fe.logged && buf.size() >= (std::min)(prefix, OvFetchCap(fe)))
		{
			fe.logged = true;
			LOG(1, "[MusicShare] overlay: %s has its head start here (%u KB)\n", fe.title.c_str(), (unsigned)(buf.size() / 1024));
		}
		if (buf.size() >= OvFetchCap(fe))
		{
			LOG(1, "[MusicShare] overlay: %s is here (%u KB)\n", fe.title.c_str(), (unsigned)(buf.size() / 1024));
			OvCancelFetch(fe);   // (a picture may follow: not needed)
		}
	}

	// ---- In the match: the buffers --------------------------------------------------------------
	bool ReadFileSlot(int slot, uint8_t*& data, uint32_t& size)
	{
		char* base = GetBbcfBaseAdress();
		data = nullptr; size = 0;
		if (!base) return false;
		__try
		{
			data = *(uint8_t* const*)(base + kFileSlotTable + slot * 8);
			size = *(const uint32_t*)(base + kFileSlotTable + slot * 8 + 4);
			return data != nullptr;
		}
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	bool SafeEqual(const uint8_t* game, const uint8_t* ours, size_t n)
	{
		__try { return memcmp(game, ours, n) == 0; }
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	bool SafeCopy(uint8_t* dst, const uint8_t* src, size_t n)
	{
		__try { memcpy(dst, src, n); return true; }
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	const uint8_t* SilentBlocks()
	{
		static std::vector<uint8_t> s_silence;
		if (s_silence.empty())
		{
			s_silence.assign(kOvSyncWrite, 0);
			for (size_t at = 0; at < s_silence.size(); at += kOvBlock) { s_silence[at + 2] = 16; s_silence[at + 4] = 16; }
		}
		return s_silence.data();
	}

	// The slot's buffer is the provisional .pac this side made, and slot 5's bank plays from it:
	// only then is it written (a buffer of the next match, or another file, never is).
	bool OvBufferLive(int f)
	{
		OvSlot& o = g_ov[f];
		uint8_t* data = nullptr;
		uint32_t size = 0;
		// (The slot's size is the file's rounded up to whole 512-byte sectors: 8279148 -> 8279552.)
		const bool ours = o.pac == 2 && ReadFileSlot(0x40 + f, data, size) && size >= o.pacSize && size - o.pacSize < 4096
			&& SafeEqual(data, o.head, sizeof(o.head))
			&& JukeboxPlayer::SlotBankUses(5, data, size);
		if (!ours)
		{
			if (o.buf) { o.buf = nullptr; o.writer = -1; o.playing = false; }
			if (o.pac == 2 && GetMusicManager().IsInMatch() && !o.missLogged && JukeboxPlayer::SlotBankUses(5, data, size))
			{
				o.missLogged = true;
				LOG(1, "[MusicShare] overlay: %s: file slot 0x%X holds %u bytes, not this side's .pac (%u): left alone\n",
					OvName(f), 0x40 + f, size, (unsigned)o.pacSize);
			}
			return false;
		}
		if (o.buf != data) { o.buf = data; o.bufSize = size; o.writer = -1; o.filled = o.pushed = 0; o.playing = false; }
		return true;
	}

	// The writer's song into the buffer: what is here (made valid block by block), silence after it,
	// `dataBudget` bytes of song and the silence up to `upto` at most.
	void OvWrite(int f, size_t upto, size_t dataBudget)
	{
		OvSlot& o = g_ov[f];
		if (!o.buf || o.writer < 0 || o.audioStart + o.audioBytes > o.bufSize) return;
		uint8_t* dst = o.buf + o.audioStart;
		const uint8_t* audio = nullptr;
		size_t have = 0;
		uint32_t total = 0;
		if (!OvAudio(o.src[o.writer], audio, have, total) || !audio) have = 0;
		have = (std::min)(have, (size_t)o.audioBytes);
		if (have > o.pushed)
		{
			const size_t n = (std::min)(have - o.pushed, dataBudget);
			if (!SafeCopy(dst + o.pushed, audio + o.pushed, n)) { o.writer = -1; return; }
			Adpcm::Sanitize(dst + o.pushed, n, 2);
			o.pushed += n;
			if (o.filled < o.pushed) o.filled = o.pushed;
		}
		upto = (std::min)(upto, (size_t)o.audioBytes);
		while (o.filled < upto)
		{
			const size_t n = (std::min)(upto - o.filled, kOvSyncWrite);
			if (!SafeCopy(dst + o.filled, SilentBlocks(), n)) { o.writer = -1; return; }
			o.filled += n;
		}
	}

	uint32_t OvPrint(const uint8_t* p, size_t n)
	{
		__try { return Fnv(p, n); }
		__except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
	}

	// The game starts slot f's cue for `side`'s performance (game thread, inside the game's call).
	void OvTrigger(int f, int side, const char* what)
	{
		if (!g_ovActive || f < 0 || f >= kOvSlots) return;
		OvSlot& o = g_ov[f];
		if (side < 0 || side > 1)
		{
			LOG(1, "[MusicShare] overlay: %s starts, performer not known: left as it is\n", OvName(f));
			return;
		}
		if (!OvBufferLive(f)) return;
		if (o.playing && JukeboxPlayer::SlotLive(5))
		{
			LOG(1, "[MusicShare] overlay: %s starts again while it plays: left as it is\n", OvName(f));
			return;
		}
		o.writer = side;
		o.filled = o.pushed = 0;
		o.playing = true;
		OvWrite(f, kOvSyncWrite, kOvSyncWrite);
		const uint8_t* audio = nullptr;
		size_t have = 0;
		uint32_t total = 0;
		OvAudio(o.src[side], audio, have, total);
		const size_t printBytes = (std::min)((size_t)(32 * 1024), (std::min)(have, (size_t)o.audioBytes));
		std::vector<uint8_t> clean(audio && printBytes ? audio : nullptr, audio && printBytes ? audio + printBytes : nullptr);
		if (!clean.empty()) Adpcm::Sanitize(clean.data(), clean.size(), 2);
		const uint32_t heard = o.buf ? OvPrint(o.buf + o.audioStart, printBytes) : 0;
		LOG(1, "[MusicShare] overlay: %s by P%d (%s): plays %s [%s], %u of %u KB here (buffer %08x, song %08x)\n",
			OvName(f), side + 1, what, o.src[side].title.c_str(), o.src[side].id.c_str(), (unsigned)(have / 1024), total / 1024,
			heard, clean.empty() ? 0u : Fnv(clean.data(), clean.size()));
	}

	// Each frame in a match: the rest of the writer's song (and silence) into its buffer.
	void OverlayFrame()
	{
		if (!g_ovActive) return;
		if (!GetMusicManager().IsInMatch())
		{
			for (OvSlot& o : g_ov) { o.buf = nullptr; o.writer = -1; o.playing = false; o.missLogged = false; }
			return;
		}
		const bool slot5 = JukeboxPlayer::SlotLive(5);
		for (int f = 0; f < kOvSlots; ++f)
		{
			OvSlot& o = g_ov[f];
			if (o.pac != 2 || !OvBufferLive(f)) continue;
			if (!slot5) o.playing = false;
			if (o.writer >= 0) OvWrite(f, o.filled + kOvFrameWrite, kOvFrameWrite);
		}
	}

	void OverlayStop(const char* why)
	{
		if (g_ovActive) LOG(1, "[MusicShare] overlay songs back to the decider's way (%s)\n", why);
		for (auto& kv : g_ovFetch) OvCancelFetch(kv.second);
		for (int f = 0; f < kOvSlots; ++f) OvClearSlot(f, true);
		for (const auto& kv : g_ovApplied) BgmReplacementManager::GetInstance().ClearOverride(kv.first);
		g_ovApplied.clear();
		g_ovActive = false;
	}

	void OverlayTick()
	{
		OvTakeBuilt(); OverlayProfile::Mark("Ov:TakeBuilt");
		if (g_frame % 15 != 7) return;
		const bool ctx = MatchContext();
		const bool css = State() == GameState_CharacterSelectionScreen;
		OverlayProfile::Mark("Ov:MatchContext");
		if (!ctx) { if (g_ovActive) OverlayStop("out of the match"); return; }
		// Planned in character select (before the match loader reads the files); kept from then on
		// through the match and its rematches, even if a player leaves part way (theirs stops coming).
		if (css && !OverlayWanted()) { if (g_ovActive) OverlayStop("not both players play them per player"); return; }
		if (!g_ovActive)
		{
			if (!css) return;
			g_ovActive = true;
			LOG(1, "[MusicShare] overlay: Bang's theme and the Astrals play per player in this match\n");
		}
		OverlayProfile::Mark("Ov:Wanted");
		if (css) OvPlan();
		OverlayProfile::Mark("Ov:Plan");
		OvFetchTick();
		OverlayProfile::Mark("Ov:FetchTick");
		// The songs of this side's no slot needs any more (a new plan) are let go.
		for (auto it = g_ovLocal.begin(); it != g_ovLocal.end();)
		{
			bool used = false;
			for (const OvSlot& o : g_ov) used = used || o.src[0].localKey == it->first || o.src[1].localKey == it->first;
			if (!used && g_frame - it->second.lastUse > 60 * 60) it = g_ovLocal.erase(it);
			else { if (used) it->second.lastUse = g_frame; ++it; }
		}
	}

	// ---- The two patch sites ---------------------------------------------------------------------
	typedef bool(__cdecl* Slot5Play_t)(int* index, int* bankOut, int* cueOut, int flags, int volume);
	typedef int(__fastcall* AstralBgm_t)(void* self, void* edx, int variant);
	Slot5Play_t g_slot5Play = nullptr;   // 0x4BEF10
	AstralBgm_t g_astralBgm = nullptr;   // 0x58D9C0
	constexpr uintptr_t kBangCallSite = 0x0015FF5E;      // "mov [ebp-0x7C], 3; call Slot5_PlayIndex" in 0x55F780
	constexpr uintptr_t kSlot5PlayIndex = 0x000BEF10;
	constexpr uintptr_t kAstralBgm = 0x0018D9C0;
	constexpr uintptr_t kAstralVtableSlots[2] = { 0x00551A04, 0x00557614 };   // 0x9509E4 / 0x9565F4 + 1032 * 4

	bool __cdecl BangThemePlay(int* index, int* bankOut, int* cueOut, int flags, int volume)
	{
		try { if (index && *index == 3) OvTrigger(kOvBang, BangPerformer(), "Fu-Rin-Ka-Zan"); }
		catch (...) {}
		return g_slot5Play(index, bankOut, cueOut, flags, volume);
	}

	int __fastcall AstralBgm(void* self, void* edx, int variant)
	{
		try { if (variant >= 0 && variant < 3) OvTrigger(1 + variant, SideOfEntity(self), "Astral Heat"); }
		catch (...) {}
		return g_astralBgm(self, edx, variant);
	}

	bool WritePatch(void* at, const void* bytes, size_t n)
	{
		DWORD old = 0;
		if (!VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old)) return false;
		memcpy(at, bytes, n);
		VirtualProtect(at, n, old, &old);
		FlushInstructionCache(GetCurrentProcess(), at, n);
		return true;
	}

	// Byte-checked: the Bang call site, the Astral function and both vtable entries are what the
	// decompile says, or nothing is patched and overlay songs stay the decider's (no Hello bit).
	bool CheckOverlaySites(uint8_t* base)
	{
		__try
		{
			static const uint8_t kSite[] = { 0xC7, 0x45, 0x84, 0x03, 0x00, 0x00, 0x00, 0xE8 };
			const uint8_t* site = base + kBangCallSite;
			if (memcmp(site, kSite, sizeof(kSite)) != 0) return false;
			if (site + 12 + *(const int32_t*)(site + 8) != base + kSlot5PlayIndex) return false;
			static const uint8_t kAstral[] = { 0x55, 0x8B, 0xEC, 0xFF, 0x75, 0x08, 0xE8, 0x75, 0xEB, 0xFC, 0xFF, 0x8D, 0x88, 0x7C, 0x2B,
				0x06, 0x00, 0xE8, 0xDA, 0x43, 0xFD, 0xFF, 0x5D, 0xC2, 0x04, 0x00 };
			if (memcmp(base + kAstralBgm, kAstral, sizeof(kAstral)) != 0) return false;
			static const uint8_t kPlay[] = { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x24, 0x56 };
			if (memcmp(base + kSlot5PlayIndex, kPlay, sizeof(kPlay)) != 0) return false;
			for (uintptr_t v : kAstralVtableSlots)
				if (*(uint8_t* const*)(base + v) != base + kAstralBgm) return false;
			return true;
		}
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	void InstallOverlayHooks()
	{
		static bool s_tried = false;
		if (s_tried) return;
		uint8_t* base = (uint8_t*)GetBbcfBaseAdress();
		if (!base) return;
		s_tried = true;
		if (!CheckOverlaySites(base))
		{
			LOG(1, "[MusicShare] overlay: the game's code is not what was expected; Bang's theme and the Astrals stay the decider's\n");
			return;
		}
		g_slot5Play = (Slot5Play_t)(base + kSlot5PlayIndex);
		g_astralBgm = (AstralBgm_t)(base + kAstralBgm);
		uint8_t* call = base + kBangCallSite + 7;
		const int32_t rel = (int32_t)((uint8_t*)&BangThemePlay - (call + 5));
		bool ok = WritePatch(call + 1, &rel, 4);
		void* hook = (void*)&AstralBgm;
		for (uintptr_t v : kAstralVtableSlots) ok = WritePatch(base + v, &hook, sizeof(hook)) && ok;
		g_ovHooks = ok;
		// Provisional .pacs a session that ended in a match left behind.
		PostFileJob([]() {
			const std::wstring dir = utf8_to_utf16(GamePath("data/Sound/BGM/BBCFIM_Shared/"));
			WIN32_FIND_DATAW fd;
			HANDLE h = FindFirstFileW((dir + L"overlay_*.pac*").c_str(), &fd);
			if (h == INVALID_HANDLE_VALUE) return;
			do DeleteFileW((dir + fd.cFileName).c_str()); while (FindNextFileW(h, &fd));
			FindClose(h);
		});
		LOG(1, "[MusicShare] overlay: Bang's theme and Astral starts %s\n", ok ? "followed (per-player themes)" : "NOT followed (a patch failed)");
	}

	// The room's host is off in a match and this side is in the room: their room song plays here.
	void HostRoomSongTick()
	{
		if (g_frame % 30 != 5) return;
		if (Deciding() || MatchContext() || !HostBusy()) { g_hostRoomPlayedSeq = 0; return; }   // once per time the host is away
		if (!g_listen || !g_haveHostRoomNow || g_override) return;   // playing their own: it stands
		const uint64_t host = RoomHostId();
		if (IsBlocked(host) || g_hostRoomPlayedSeq == g_hostRoomNow.seq) return;
		const std::string target = TargetOf(g_hostRoomNow, false);
		if (target.empty())
		{
			if (g_hostRoomNow.kind == Kind_Shared && !g_in.active)
				Want(SourceOf(g_hostRoomNow.source) ? SourceOf(g_hostRoomNow.source) : host, g_hostRoomNow.hash, g_hostRoomNow.size,
					CleanTitle(g_hostRoomNow.title, sizeof(g_hostRoomNow.title)), true);
			return;
		}
		g_hostRoomPlayedSeq = g_hostRoomNow.seq;   // once: what this side picks afterwards stands
		if (JukeboxUi::NowPlayingState().key == target) return;
		LOG(1, "[MusicShare] the host is in a match: playing their room song here, %s\n", target.c_str());
		PlayTarget(target);
	}

	// ---- Game CDs' pictures ------------------------------------------------------------------------
	// (Kam 2026-12-20: "a friend made a custom HAKAISHIN image, I'd like that to appear in his
	// char select ... and see it like that online, synced".) A game song's CD can have a picture
	// of the player's own (the Jukebox's CD composer). The party's owner says which game CDs have
	// one (Msg_ArtList: the CD and the SHA-256 of its picture as sent); a listener asks for each
	// it does not have yet (Msg_ArtWant) and gets it in pieces (Msg_ArtChunk): the same flat
	// 256x128 picture a shared song carries (CdArt::EncodeShare, at most 24 KB), kept on disk by
	// its hash so it travels once. Shown in place of the game's picture in character select and
	// in Now playing while this side listens along to that owner. Pictures only: no game state.
	//
	// Protocol (one place, so it can be renumbered): only between builds whose Hello has
	// kHelloCdArt; an older build never gets these, and its dispatcher ignores unknown types.
	constexpr uint8_t kHelloCdArt = 32;
#pragma pack(push, 1)
	struct ArtEntry { char key[40]; uint8_t hash[32]; uint32_t size; };
	constexpr int kArtPerPage = 12;
	struct ArtListMsg { uint32_t version; uint8_t page, pages, count; ArtEntry e[kArtPerPage]; };
	struct ArtWantMsg { uint8_t hash[32]; };
	struct ArtChunkHead { uint8_t hash[32]; uint32_t offset; uint32_t total; };
#pragma pack(pop)
	static_assert(sizeof(ArtListMsg) <= 1000, "one message");
	constexpr size_t kArtChunkData = 1024;
	constexpr int kArtMaxListed = 60;

	// Owner's side: each game CD's picture as it is sent, made once per design (background).
	struct ArtBuild { std::atomic<int> state{ 0 }; std::vector<uint8_t> wire; Hash hash{}; };   // 0 making, 1 made, 2 failed
	struct OwnArt { std::string design; std::shared_ptr<ArtBuild> build; };
	std::map<std::string, OwnArt> g_ownArts;   // CD key -> its picture
	uint32_t g_artListVersion = 0, g_artListSentFrame = 0;

	bool ArtListener(const Peer& p) { return (p.flags & kHelloCdArt) && (p.flags & 2); }

	void ArtOwnerTick()
	{
		if (g_frame % 60 != 30) return;
		bool anyone = false;
		for (const auto& kv : g_peers) if (ArtListener(kv.second) && !IsBlocked(kv.first)) anyone = true;
		if (!anyone) return;
		std::vector<ArtEntry> entries;
		std::set<std::string> seen;
		for (const JukeboxLibrary::Cd& cd : JukeboxLibrary::Cds())
		{
			if (cd.mine || cd.shared || cd.key.rfind("ost:", 0) != 0 || cd.key.size() >= sizeof(ArtEntry::key)) continue;
			if (cd.catalogIndex < 0 && cd.key != "ost:RebellionIII") continue;   // only what character select can show
			CdArt::Design design;
			if (!JukeboxLibrary::ArtOf(cd.key, design)) continue;
			seen.insert(cd.key);
			OwnArt& own = g_ownArts[cd.key];
			const std::string text = design.Serialize();
			if (!own.build || own.design != text)
			{
				own.design = text;
				own.build = std::make_shared<ArtBuild>();
				auto build = own.build;
				try
				{
					std::thread([build, design]() {
						std::vector<unsigned int> px;
						std::vector<unsigned char> wire;
						const bool ok = CdArt::ComposeShare(design, px) && px.size() == (size_t)kArtW * kArtH
							&& CdArt::EncodeShare(px, kArtW, kArtH, wire) && wire.size() <= kArtWireMax && Sha256(wire.data(), wire.size(), build->hash);
						if (ok) build->wire.assign(wire.begin(), wire.end());
						build->state = ok ? 1 : 2;
					}).detach();
				}
				catch (...) { own.build->state = 2; }
			}
			if (own.build->state != 1 || (int)entries.size() >= kArtMaxListed) continue;
			ArtEntry e = {};
			PutString(e.key, sizeof(e.key), cd.key);
			memcpy(e.hash, own.build->hash.data(), 32);
			e.size = (uint32_t)own.build->wire.size();
			entries.push_back(e);
		}
		for (auto it = g_ownArts.begin(); it != g_ownArts.end();)
			it = seen.count(it->first) ? std::next(it) : g_ownArts.erase(it);
		const uint32_t version = entries.empty() ? 1u : (Fnv(entries.data(), entries.size() * sizeof(ArtEntry)) | 1u);
		if (version == g_artListVersion && g_frame - g_artListSentFrame < 60 * 10) return;
		if (version != g_artListVersion)
			LOG(1, "[MusicShare] CD pictures: %d game CD(s) of this side's have their own\n", (int)entries.size());
		g_artListVersion = version;
		g_artListSentFrame = g_frame;
		const int pages = (std::max)(1, (int)((entries.size() + kArtPerPage - 1) / kArtPerPage));
		for (int page = 0; page < pages; ++page)
		{
			ArtListMsg m = {};
			m.version = version;
			m.page = (uint8_t)page;
			m.pages = (uint8_t)pages;
			for (int k = 0; k < kArtPerPage && page * kArtPerPage + k < (int)entries.size(); ++k)
				m.e[m.count++] = entries[page * kArtPerPage + k];
			for (const auto& kv : g_peers)
				if (ArtListener(kv.second) && !IsBlocked(kv.first))
					Send(kv.first, Msg_ArtList, &m, sizeof(m));
		}
	}

	void SendArt(uint64_t to, const ArtWantMsg& want)
	{
		for (const auto& kv : g_ownArts)
		{
			const auto& b = kv.second.build;
			if (!b || b->state != 1 || memcmp(b->hash.data(), want.hash, 32) != 0) continue;
			const uint32_t total = (uint32_t)b->wire.size();
			for (uint32_t off = 0; off < total; off += (uint32_t)kArtChunkData)
			{
				const uint32_t n = (std::min)((uint32_t)kArtChunkData, total - off);
				uint8_t buf[sizeof(ArtChunkHead) + kArtChunkData];
				ArtChunkHead h = {};
				memcpy(h.hash, want.hash, 32);
				h.offset = off;
				h.total = total;
				memcpy(buf, &h, sizeof(h));
				memcpy(buf + sizeof(h), b->wire.data() + off, n);
				if (!Send(to, Msg_ArtChunk, buf, sizeof(h) + n)) return;
			}
			LOG(1, "[MusicShare] CD pictures: sent the one of %s (%u bytes)\n", kv.first.c_str(), total);
			return;
		}
	}

	// Listener's side: each owner's list, the pictures here, the one arriving.
	struct PeerArts
	{
		uint32_t version = 0;
		std::vector<std::vector<ArtEntry>> got;
		std::vector<bool> have;
		bool complete = false;
		std::map<std::string, ArtEntry> byKey;   // the last complete list
	};
	std::map<uint64_t, PeerArts> g_peerArts;
	struct ArtPic { std::atomic<int> state{ 0 }; std::vector<unsigned int> pixels; };   // 0 reading, 1 ready, 2 bad
	std::map<std::string, std::shared_ptr<ArtPic>> g_artPics;   // hash (hex) -> its picture
	struct ArtIn { bool active = false; uint64_t from = 0; Hash hash{}; uint32_t total = 0; std::vector<uint8_t> bytes; uint32_t frame = 0; };
	ArtIn g_artIn;

	std::string CdArtPath(const std::string& hex) { return GamePath(DirRel() + "/cdart_" + ShortId(hex) + ".artz"); }

	// Decodes the picture's bytes (background: GDI+), read from disk first when not given.
	void StartArtPic(const std::string& hex, std::vector<uint8_t> wire)
	{
		auto pic = std::make_shared<ArtPic>();
		g_artPics[hex] = pic;
		const std::string path = CdArtPath(hex);
		try
		{
			std::thread([pic, path, wire]() mutable {
				if (wire.empty())
				{
					std::ifstream f(utf8_to_utf16(path), std::ios::binary);
					wire.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
				}
				std::vector<unsigned int> px;
				const bool ok = !wire.empty() && wire.size() <= kArtWireMax && CdArt::DecodeShare(wire.data(), wire.size(), kArtW, kArtH, px)
					&& px.size() == (size_t)kArtW * kArtH;
				if (ok) pic->pixels = std::move(px);
				pic->state = ok ? 1 : 2;
			}).detach();
		}
		catch (...) { pic->state = 2; }
	}

	void ReceiveArtList(uint64_t from, const ArtListMsg& m)
	{
		if (m.pages == 0 || m.pages > (kArtMaxListed + kArtPerPage - 1) / kArtPerPage || m.page >= m.pages || m.count > kArtPerPage) return;
		PeerArts& t = g_peerArts[from];
		if (t.version != m.version || (int)t.got.size() != m.pages)
		{
			t.version = m.version;
			t.got.assign(m.pages, {});
			t.have.assign(m.pages, false);
		}
		std::vector<ArtEntry> page;
		for (int k = 0; k < m.count; ++k)
		{
			ArtEntry e = m.e[k];
			e.key[sizeof(e.key) - 1] = 0;
			if (strncmp(e.key, "ost:", 4) != 0 || e.size == 0 || e.size > kArtWireMax) continue;
			page.push_back(e);
		}
		t.got[m.page] = page;
		t.have[m.page] = true;
		if (std::all_of(t.have.begin(), t.have.end(), [](bool b) { return b; }))
		{
			std::map<std::string, ArtEntry> byKey;
			for (const auto& g : t.got) for (const ArtEntry& e : g) byKey[e.key] = e;
			if (!t.complete || byKey.size() != t.byKey.size())
				LOG(1, "[MusicShare] CD pictures: %d game CD(s) of theirs have their own\n", (int)byKey.size());
			t.byKey = byKey;
			t.complete = true;
		}
	}

	void ReceiveArtChunk(uint64_t from, const uint8_t* p, size_t len)
	{
		if (len <= sizeof(ArtChunkHead) || !g_artIn.active || from != g_artIn.from) return;
		ArtChunkHead h;
		memcpy(&h, p, sizeof(h));
		const size_t n = len - sizeof(h);
		if (memcmp(h.hash, g_artIn.hash.data(), 32) != 0 || h.total != g_artIn.total || h.offset != g_artIn.bytes.size()
			|| h.offset + n > h.total)
			return;
		g_artIn.bytes.insert(g_artIn.bytes.end(), p + sizeof(h), p + len);
		g_artIn.frame = g_frame;
		if (g_artIn.bytes.size() < g_artIn.total) return;
		g_artIn.active = false;
		Hash got;
		const std::string hex = Hex(g_artIn.hash.data());
		if (!Sha256(g_artIn.bytes.data(), g_artIn.bytes.size(), got) || got != g_artIn.hash)
		{
			LOG(1, "[MusicShare] CD pictures: one arrived damaged, dropped\n");
			return;
		}
		CreateDirectoryW(utf8_to_utf16(GamePath(DirRel())).c_str(), nullptr);
		{
			std::ofstream f(utf8_to_utf16(CdArtPath(hex)), std::ios::binary | std::ios::trunc);
			f.write((const char*)g_artIn.bytes.data(), g_artIn.bytes.size());
		}
		LOG(1, "[MusicShare] CD pictures: got %s (%u bytes)\n", hex.substr(0, 12).c_str(), (unsigned)g_artIn.bytes.size());
		StartArtPic(hex, std::move(g_artIn.bytes));
		g_artIn.bytes.clear();
	}

	// Asks the owner for the pictures of theirs not here yet, one at a time.
	void ArtListenerTick()
	{
		if (g_artIn.active && g_frame - g_artIn.frame > 60 * 10) g_artIn.active = false;   // never came
		if (g_frame % 30 != 20 || g_artIn.active || !g_listen) return;
		const uint64_t owner = SceneOwner();
		if (!owner || IsBlocked(owner)) return;
		auto peer = g_peers.find(owner);
		auto list = g_peerArts.find(owner);
		if (peer == g_peers.end() || !(peer->second.flags & kHelloCdArt) || list == g_peerArts.end() || !list->second.complete) return;
		for (const auto& kv : list->second.byKey)
		{
			const std::string hex = Hex(kv.second.hash);
			if (g_artPics.count(hex)) continue;
			if (GetFileAttributesW(utf8_to_utf16(CdArtPath(hex)).c_str()) != INVALID_FILE_ATTRIBUTES)
			{
				StartArtPic(hex, {});   // kept from before
				continue;
			}
			g_artIn = ArtIn();
			g_artIn.active = true;
			g_artIn.from = owner;
			memcpy(g_artIn.hash.data(), kv.second.hash, 32);
			g_artIn.total = kv.second.size;
			g_artIn.frame = g_frame;
			ArtWantMsg w = {};
			memcpy(w.hash, kv.second.hash, 32);
			Send(owner, Msg_ArtWant, &w, sizeof(w));
			return;
		}
	}

	// ---- Requests (suggestions) ------------------------------------------------------------------
	// The owner's side: requests waiting for an answer, and the ones queued to play next whose
	// song is still on its way here.
	std::vector<Suggestion> g_suggestions;
	uint32_t g_suggestionIds = 0;
	std::string g_acceptHash;           // a request played now, its song still arriving
	std::vector<std::string> g_queueWait;   // "shared:<hash>" queued next, waiting for the song
	// The asking side: this side's requests and their answers.
	struct AskedFor { std::string key, hex, title; Asked state = Asked::Waiting; uint32_t frame = 0; uint32_t clicked = 0, sent = 0; };
	std::vector<AskedFor> g_asked;
	std::vector<std::string> g_pendingSuggest;   // CDs of ours being made ready to request
	uint32_t g_suggestFrame = 0;
	std::deque<Notice> g_notices;

	// Requests from one player, for keeping a spammer down without getting in anyone's way
	// (Kam 2026-12-15: request > no > request > no...). On the owner's side, so a modified
	// client cannot skip it: at most 3 waiting at once, 6 a minute, and not the same song again
	// within 5 minutes of a no. DJs are not limited.
	struct AskerLog { std::deque<uint32_t> asked; std::vector<std::pair<std::string, uint32_t>> declined; };
	std::map<uint64_t, AskerLog> g_askers;
	constexpr uint32_t kAskWindow = 60 * 60, kDeclineMemory = 60 * 60 * 5;
	constexpr int kMaxWaiting = 3, kMaxPerMinute = 6;

	void AddNotice(const std::string& text, bool good)
	{
		g_notices.push_back({ text, good, g_frame });
		while (g_notices.size() > 8) g_notices.pop_front();
	}

	// A request for a song of ours still being made can go out now (its early name) rather than
	// once it is made: the owner's build takes early names, and the song is sendable as it is made.
	bool CanAskEarly(const Out& o, int state, uint64_t to)
	{
		auto peer = g_peers.find(to);
		return state == 3 && o.hasTemp && peer != g_peers.end() && (peer->second.caps & kCapEarly);
	}

	void SendSuggestion(uint64_t to, const std::string& key)
	{
		const JukeboxLibrary::Cd* cd = JukeboxLibrary::FindCd(key);
		if (!cd) return;
		SuggestMsg s = {};
		PutString(s.title, sizeof(s.title), cd->title);
		AskedFor a;
		a.key = key;
		a.title = cd->title;
		a.frame = g_frame;
		a.clicked = g_frame;
		a.sent = g_frame;
		for (const AskedFor& o : g_asked) if (o.key == key && o.clicked) a.clicked = o.clicked;   // asked before it was ready
		if (!Shareable(cd))
		{
			s.kind = Kind_Game;
			PutString(s.key, sizeof(s.key), key);
		}
		else
		{
			std::shared_ptr<Out> out = EnsureOut(key);
			if (!out) return;
			// Still being made: asked for by its early name, to an owner that takes one.
			const int state = out->state;   // once: the build thread may finish it meanwhile
			const bool early = state != 1;
			if (early && !CanAskEarly(*out, state, to)) return;
			out->pinned = true;   // whoever needs it gets it from here once it is played
			s.kind = (uint8_t)(Kind_Shared | (early ? kSuggestEarly : 0));
			memcpy(s.hash, early ? out->temp.data() : out->hash.data(), 32);
			s.size = (uint32_t)out->blob.size();
			s.seconds = (uint16_t)out->seconds;
			if (cd->mine) GameFingerprint(cd->path, s.srcPrint);
			a.hex = early ? Hex(out->temp.data()) : out->hex;
			if (early) out->toldEarly = true;   // its real hash (Msg_Named) goes out once it is made
		}
		Send(to, Msg_Suggest, &s, sizeof(s));
		// The time from the click to here is the song being made ready to send (decoded and
		// packed the first time it is shared; read from disk after that).
		LOG(1, "[MusicShare] asked %s to play %s (%.1f s after asking)%s\n", g_decider.name.c_str(), cd->title.c_str(), (g_frame - a.clicked) / 60.0,
			(s.kind & kSuggestEarly) ? ": still being made, sent as it is made" : "");
		g_asked.erase(std::remove_if(g_asked.begin(), g_asked.end(), [&](const AskedFor& o) { return o.key == key; }), g_asked.end());
		g_asked.push_back(a);
		while (g_asked.size() > 12) g_asked.erase(g_asked.begin());
		g_message = FormatText("Asked to play \"%s\".", cd->title.c_str());
	}

	// The owner plays or queues `key` (one that is here). Next: after the song playing now.
	bool QueueNext(const std::string& key)
	{
		const JukeboxLibrary::Cd* cd = JukeboxLibrary::FindCd(key);
		const std::string pac = JukeboxLibrary::PacPathOf(key);
		if (!cd || pac.empty()) return false;
		if (JukeboxPlayer::InsertNext({ key, cd->title, pac }))
		{
			LOG(1, "[MusicShare] %s queued next\n", cd->title.c_str());
			return true;
		}
		return false;
	}

	// ---- A spectator's screen -------------------------------------------------------------------
	// A spectator sees the match later than the players (by the time its game took to load it,
	// and the trip the players' inputs take to it). Kam 2026-12-15: its music follows its own
	// screen, not the players' real time. So in a match, a spectator acts on the decider's "now"
	// and plan that much later: songs change, are joined and checked as its screen reaches them.
	uint32_t g_deciderMatchMs = 0;        // the decider's last NowMsg::matchMs
	double g_deciderMatchClock = 0.0;     // when it came
	double g_screenDelayMs = 0.0;         // in effect for this match (0: none)
	struct Delayed { uint64_t from; uint8_t type; std::vector<uint8_t> bytes; double arrived, due; };
	std::vector<Delayed> g_delayed;
	constexpr double kHeld = 1e300;       // due once this side's match starts (arrived + the delay)

	// The decider's match has started and this spectator's has not yet: its versus screen or the
	// load. What the decider says waits until this screen reaches the match too.
	bool HoldForScreen()
	{
		if (!ThisSideSpectates() || g_deciderMatchMs == 0 || !g_decider.have) return false;
		const int state = State();
		return state == GameState_VersusScreen || (state == GameState_InMatch && !GetMusicManager().MatchStarted());
	}

	// How far behind the decider's match this side's screen runs now, ms; -1 when not known.
	double ScreenBehindMs()
	{
		const double mine = GetMusicManager().MatchElapsedMs();
		if (!ThisSideSpectates() || mine < 0.0 || !g_decider.have || g_deciderMatchMs < 2) return -1.0;
		auto peer = g_peers.find(g_decider.id);
		const double oneWayMs = peer != g_peers.end() ? peer->second.rttMs * 0.5 : 0.0;
		const double theirs = (g_deciderMatchMs - 2) + oneWayMs + (JukeboxPlayer::NowClockMs() - g_deciderMatchClock);
		return theirs - mine;
	}

	void ReceiveNow(uint64_t from, uint8_t type, const uint8_t* p, size_t len);

	void Receive(uint64_t from, uint8_t type, const uint8_t* p, size_t len)
	{
		if (type == Msg_Now && len == sizeof(NowMsg))
		{
			g_deciderMatchMs = ((const NowMsg*)p)->matchMs;
			g_deciderMatchClock = JukeboxPlayer::NowClockMs();
		}
		if ((type == Msg_Now || type == Msg_Plan) && (g_screenDelayMs > 0.0 || !g_delayed.empty() || HoldForScreen()))
		{
			const double now = JukeboxPlayer::NowClockMs();
			double due = g_screenDelayMs > 0.0 ? now + g_screenDelayMs : kHeld;
			if (!g_delayed.empty()) due = (std::max)(due, g_delayed.back().due);
			g_delayed.push_back({ from, type, std::vector<uint8_t>(p, p + len), now, due });
			return;
		}
		ReceiveNow(from, type, p, len);
	}

	// Every frame: starts or ends following this screen, and hands over what is due.
	void ScreenDelayTick()
	{
		const bool inMatchHere = GetMusicManager().MatchElapsedMs() >= 0.0;
		static bool s_decided = false;   // this match's delay is settled
		if (!inMatchHere)
		{
			s_decided = false;
			if (g_screenDelayMs > 0.0) g_screenDelayMs = 0.0;   // the match is over here
			// Not on the way into a match (any more): what waits is handed over now.
			if (!HoldForScreen()) for (Delayed& d : g_delayed) d.due = (std::min)(d.due, 0.0);
		}
		else if (!s_decided)
		{
			s_decided = true;
			const double behind = ScreenBehindMs();
			if (behind > 50.0)
			{
				// From now on what the decider said is heard as this screen reaches it, the last
				// word too (as if it had come that much later).
				g_screenDelayMs = behind;
				g_decider.posClock += behind;
				for (Delayed& d : g_delayed) if (d.due == kHeld) d.due = d.arrived + behind;
				LOG(1, "[MusicShare] spectating %.0f ms behind %s: the music follows this screen\n", behind, g_decider.name.c_str());
			}
			else
				for (Delayed& d : g_delayed) if (d.due == kHeld) d.due = 0.0;
		}
		const double now = JukeboxPlayer::NowClockMs();
		size_t n = 0;
		while (n < g_delayed.size() && g_delayed[n].due <= now) ++n;
		if (n == 0) return;
		std::vector<Delayed> due(g_delayed.begin(), g_delayed.begin() + n);
		g_delayed.erase(g_delayed.begin(), g_delayed.begin() + n);
		for (const Delayed& d : due)
		{
			ReceiveNow(d.from, d.type, d.bytes.data(), d.bytes.size());
			// Where the decider was is counted from when it was due here, not from this frame.
			if (d.type == Msg_Now && d.due > 0.0 && d.due < kHeld && g_decider.posClock > d.due) g_decider.posClock = d.due;
		}
	}

	// ---- Receiving -----------------------------------------------------------------------------
	void ReceiveNow(uint64_t from, uint8_t type, const uint8_t* p, size_t len)
	{
		auto peer = g_peers.find(from);
		if (peer == g_peers.end() || IsBlocked(from))
			return;
		switch (type)
		{
		case Msg_Hello:
			if (len == sizeof(HelloMsg))
			{
				peer->second.flags = ((const HelloMsg*)p)->flags;
				peer->second.roleFromThem = ((const HelloMsg*)p)->role;
			}
			break;
		case Msg_Caps:
			if (len >= sizeof(uint32_t))
			{
				uint32_t caps;
				memcpy(&caps, p, sizeof(caps));
				if (caps != peer->second.caps)
					LOG(1, "[MusicShare] %s's build: caps %u\n", peer->second.name.c_str(), caps);
				peer->second.caps = caps;
			}
			break;
		case Msg_Ping:
			if (len == sizeof(PingMsg))
			{
				Send(from, Msg_Pong, p, len);
				const double nowMs = NowMs();
				auto& clocks = peer->second.pingClocks;
				clocks.emplace_back(nowMs, GetTickCount() - ((const PingMsg*)p)->ms);
				while (!clocks.empty() && nowMs - clocks.front().first > kTripWindowMs) clocks.pop_front();
				while (clocks.size() > 2000) clocks.pop_front();
			}
			break;
		case Msg_Pong:
			if (len == sizeof(PingMsg))
			{
				const double rtt = (double)(GetTickCount() - ((const PingMsg*)p)->ms);
				if (rtt >= 0.0 && rtt < 5000.0)
				{
					std::vector<double>& r = peer->second.rtts;
					r.push_back(rtt);
					if (r.size() > 9) r.erase(r.begin());
					std::vector<double> sorted = r;
					std::sort(sorted.begin(), sorted.end());
					peer->second.rttMs = sorted[sorted.size() / 2];
					const double nowMs = NowMs();
					auto& window = peer->second.rttWindow;
					window.emplace_back(nowMs, rtt);
					while (!window.empty() && nowMs - window.front().first > kTripWindowMs) window.pop_front();
					while (window.size() > 2000) window.pop_front();
					std::deque<double>& recent = peer->second.rttRecent;
					recent.push_back(rtt);
					while (recent.size() > 20) recent.pop_front();
				}
				NotePong(peer->second, ((const PingMsg*)p)->ms);
			}
			break;
		case Msg_CannotPlay:
		{
			if (len < sizeof(ReadyMsg)) break;
			const uint8_t reason = len >= sizeof(CannotPlayMsg) ? ((const CannotPlayMsg*)p)->reason : kCannotFileDiffers;
			if (g_pending.active && g_pending.announced && ((const ReadyMsg*)p)->seq == g_pending.seq && WaitedFor(from))
			{
				g_pending.declined.insert(from);
				if (AllWaitedDeclined())
					StartPending(reason == kCannotOwnSong ? "the listener plays a song of its own" : reason == kCannotOtherScreen ? "the listener is on another screen"
						: "the listener cannot play the same song");
			}
			// A listener's file of the game song playing differs: send ours from now on.
			if (reason == kCannotFileDiffers && Deciding() && !g_lastNowKey.empty() && g_lastNowKey.rfind("ost:", 0) == 0 && !g_shareGameSongs.count(g_lastNowKey))
			{
				g_shareGameSongs.insert(g_lastNowKey);
				g_lastNowFrame = 0;   // said again soon, as a song of ours
				LOG(1, "[MusicShare] %s's file of %s differs: sending this side's\n", peer->second.name.c_str(), g_lastNowKey.c_str());
			}
			break;
		}
		case Msg_Ready:
			// The listener starts it one one-way trip after sending this, which is now.
			if (len == sizeof(ReadyMsg) && g_pending.active && g_pending.announced && ((const ReadyMsg*)p)->seq == g_pending.seq && WaitedFor(from))
			{
				LOG(1, "[MusicShare] %s is ready for %s %.2f s after it was announced\n", peer->second.name.c_str(), g_pending.title.c_str(),
					(g_frame - g_pending.announceFrame) / 60.0);
				StartPending("a listener is ready");
			}
			break;
		case Msg_Opener:
		{
			// Only from this side's own match's decider, in that match (character select): in a
			// room everyone not in a match shares match id 0, so the room's host counted as "in
			// this side's match" and its next match's song was set up here (review 12-15).
			if (len != sizeof(OpenerMsg) || Deciding() || !MatchContext() || !IsMatchPlayer(from) || !g_decider.have || from != g_decider.id) break;
			OpenerMsg o;
			memcpy(&o, p, sizeof(o));
			if (o.have && o.e.kind != Kind_Game && o.e.kind != Kind_Shared) break;
			if (o.have == kOpenerEarly && o.e.kind == Kind_Shared) NoteEarlyName(o.e.hash);
			if (!g_haveOpener || memcmp(&o, &g_opener, sizeof(o)) != 0)
				LOG(1, "[MusicShare] %s's next match opens on %s\n", g_decider.name.c_str(), o.have ? CleanTitle(o.e.title, sizeof(o.e.title)).c_str() : "the game's own song");
			if (!GetMusicManager().IsInMatch())
			{
				g_opener = o;
				g_haveOpener = true;
				if ((!o.have || !o.forGame[0]) && !g_openerFile.forGame.empty()) ClearOpenerFile();
			}
			break;
		}
		case Msg_Plan:
		{
			if (len != sizeof(PlanMsg) || Deciding() || from != PartyOwner() || !g_decider.have || from != g_decider.id) break;
			PlanMsg plan;
			memcpy(&plan, p, sizeof(plan));
			if (plan.count > kPlanMax || (plan.where != Plan_Menus && plan.where != Plan_Match)) break;
			bool ok = true;
			for (int i = 0; i < plan.count; ++i)
				ok = ok && (plan.e[i].kind == Kind_Game || plan.e[i].kind == Kind_Shared);
			if (!ok) break;
			if (!g_havePlan || memcmp(&plan, &g_plan, sizeof(plan)) != 0)
				LOG(1, "[MusicShare] %s's plan: %d song(s) after this one\n", g_decider.name.c_str(), plan.count);
			g_plan = plan;
			g_planFrom = from;
			g_havePlan = true;
			break;
		}
		case Msg_Now:
		{
			if (len != sizeof(NowMsg) || Deciding() || from != PartyOwner()) break;
			NowMsg m;
			memcpy(&m, p, sizeof(m));
			if (m.kind > Kind_Preparing) break;
			if ((m.flags & kNowEarly) && m.kind == Kind_Shared) NoteEarlyName(m.hash);
			g_decider.posMs = m.posMs;
			g_decider.lengthMs = m.lengthMs;
			g_decider.posClock = JukeboxPlayer::NowClockMs();
			g_decider.posTripMs = LinkOneWayMs(peer->second) + TheirQueueMs(peer->second);
			if (!g_decider.have || g_decider.id != from || g_decider.now.seq != m.seq || memcmp(&g_decider.now, &m, kNowIdentity) != 0)
			{
				const bool newSong = !g_decider.have || g_decider.id != from || g_decider.now.seq != m.seq;
				if (!g_decider.have || g_decider.id != from || ((g_decider.now.flags ^ m.flags) & kNowScreenMask))
					g_decider.screenSinceMs = NowMs();
				g_decider.id = from;
				g_decider.name = peer->second.name;
				g_decider.now = m;
				g_decider.have = true;
				if (newSong) g_decider.heardMs = NowMs();
				if (!MatchContext() && from == RoomHostId() && m.kind != Kind_None && !(m.flags & (kNowOverlay | kNowPending)))
				{
					g_hostRoomNow = m;
					g_haveHostRoomNow = true;
				}
				if (newSong && m.kind != Kind_None)
					LOG(1, "[MusicShare] %s plays %s\n", g_decider.name.c_str(), CleanTitle(m.title, sizeof(m.title)).c_str());
			}
			g_decider.frame = g_frame;
			break;
		}
		case Msg_Want:
		{
			if (len != sizeof(WantMsg)) break;
			const WantMsg* w = (const WantMsg*)p;
			Hash h;
			memcpy(h.data(), w->hash, 32);
			std::shared_ptr<Out> out = OutForWant(h, w->size);
			if (!out || (Sendable(*out) && out->blob.size() != w->size)) break;
			if (!g_share && !out->pinned) break;   // a request of ours goes to whoever needs it
			// A build that asks once (no kCapRanges) asks again only when nothing came for 20 s:
			// what was sent did not get there (DEBUG.txt says so, with what is still on the way).
			const bool again = !(peer->second.caps & kCapRanges) && ((peer->second.send.out && peer->second.send.out->hex == out->hex) ||
				(peer->second.lastSentHex == out->hex && NowMs() - peer->second.lastSentMs < 120000.0));
			peer->second.send.out = out;
			peer->second.send.wire = h;
			peer->second.send.offset = w->offset < w->size ? w->offset : 0;   // going on from there (checked again once read)
			LOG(1, "[MusicShare] sending %s to %s%s (from %u KB; %u KB still on the way there)\n", out->title.empty() ? out->hex.substr(0, 12).c_str() : out->title.c_str(),
				peer->second.name.c_str(), again ? " again: it did not arrive" : "", peer->second.send.offset / 1024,
				peer->second.pongSeen ? (unsigned)((peer->second.sentTotal - peer->second.delivered) / 1024) : 0u);
			break;
		}
		case Msg_Named:
		{
			// A song sent under its early name is made: its hash (checked once it is all here).
			if (len != sizeof(NamedMsg)) break;
			const NamedMsg* n = (const NamedMsg*)p;
			const std::string temp = Hex(n->temp), real = Hex(n->hash);
			if (!g_earlyNames.count(temp) || temp == real) break;
			auto had = g_named.find(temp);
			if (had != g_named.end() && had->second != real)
			{
				LOG(1, "[MusicShare] %s says %s is %s, but it arrived here as %s: kept as it is\n", peer->second.name.c_str(), temp.substr(0, 12).c_str(),
					real.substr(0, 12).c_str(), had->second.substr(0, 12).c_str());
				break;
			}
			g_named[temp] = real;
			while (g_named.size() > 64) g_named.erase(g_named.begin());
			LOG(1, "[MusicShare] %s: the song sent as %s is made: %s\n", peer->second.name.c_str(), temp.substr(0, 12).c_str(), real.substr(0, 12).c_str());
			break;
		}
		case Msg_Cancel:
			if (len == sizeof(CancelMsg) && peer->second.send.out && memcmp(peer->second.send.wire.data(), ((const CancelMsg*)p)->hash, 32) == 0)
				peer->second.send = Sending();
			break;
		case Msg_Chunk:
		{
			// Only the song this side asked this player for, never past its size. Pieces come
			// where they were asked from (SteerIncoming), not only in order.
			if (len <= sizeof(ChunkHead) || len > sizeof(ChunkHead) + kChunkData || !g_in.active || g_in.from != from) break;
			const ChunkHead* c = (const ChunkHead*)p;
			if (memcmp(c->hash, g_in.hash.data(), 32) != 0 || c->total != g_in.size) break;
			const size_t n = len - sizeof(ChunkHead);
			if (c->offset >= g_in.size || n > g_in.size - c->offset) { CancelIncoming(); break; }
			AcceptBytes(c->offset, p + sizeof(ChunkHead), n);
			break;
		}
		case Msg_Suggest:
		{
			if (len != sizeof(SuggestMsg) || !Deciding()) break;
			SuggestMsg msg;
			memcpy(&msg, p, sizeof(msg));
			const SuggestMsg* m = &msg;
			// A song the asker is still making: `hash` is its early name (fetched as it is made).
			const bool earlyName = (msg.kind & kSuggestEarly) != 0;
			msg.kind &= (uint8_t)~kSuggestEarly;
			// Too many, too fast, or a song just turned down: answered "slow down", not shown.
			if (EffectiveRoleOf(from) != Role::Dj)
			{
				AskerLog& log = g_askers[from];
				while (!log.asked.empty() && g_frame - log.asked.front() > kAskWindow) log.asked.pop_front();
				log.declined.erase(std::remove_if(log.declined.begin(), log.declined.end(), [](const std::pair<std::string, uint32_t>& d) {
					return g_frame - d.second > kDeclineMemory; }), log.declined.end());
				const std::string what = m->kind == Kind_Game ? std::string(m->key, strnlen(m->key, sizeof(m->key))) : Hex(m->hash);
				int waiting = 0;
				for (const Suggestion& o : g_suggestions) if (o.fromId == from) ++waiting;
				const bool again = std::any_of(log.declined.begin(), log.declined.end(), [&](const std::pair<std::string, uint32_t>& d) { return d.first == what; });
				if (waiting >= kMaxWaiting || (int)log.asked.size() >= kMaxPerMinute || again)
				{
					ReplyMsg r = {};
					r.result = Reply_Slow;
					r.kind = m->kind;
					memcpy(r.key, m->key, sizeof(r.key));
					memcpy(r.hash, m->hash, 32);
					Send(from, Msg_Reply, &r, sizeof(r));
					LOG(1, "[MusicShare] %s: request held back (%s)\n", peer->second.name.c_str(),
						again ? "turned down a moment ago" : waiting >= kMaxWaiting ? "3 already waiting" : "too many this minute");
					break;
				}
				log.asked.push_back(g_frame);
			}
			if (EffectiveRoleOf(from) == Role::ListenOnly)
			{
				// Listen only: no requests from them (their side knows, this is in case it did not).
				ReplyMsg r = {};
				r.result = Reply_NotAllowed;
				r.kind = m->kind;
				memcpy(r.key, m->key, sizeof(r.key));
				memcpy(r.hash, m->hash, 32);
				Send(from, Msg_Reply, &r, sizeof(r));
				break;
			}
			Suggestion sg;
			sg.fromId = from;
			sg.fromName = peer->second.name;
			sg.title = CleanTitle(m->title, sizeof(m->title));
			sg.seconds = m->seconds;
			sg.frame = g_frame;
			uint8_t print[16];
			memcpy(print, m->srcPrint, 16);
			if (m->kind == Kind_Game)
			{
				sg.key = std::string(m->key, strnlen(m->key, sizeof(m->key)));
				if (sg.key.rfind("ost:", 0) != 0 || !JukeboxLibrary::FindCd(sg.key)) break;
			}
			else if (m->kind == Kind_Shared)
			{
				if (m->size < sizeof(BlobHeader) || m->size > kMaxBlob) break;
				if (earlyName) NoteEarlyName(m->hash);
				sg.hash = Hex(m->hash);
				sg.size = m->size;
				// Kept so playing it later knows where it comes from.
				Relay r;
				r.hex = sg.hash;
				memcpy(r.hash.data(), m->hash, 32);
				r.size = m->size;
				r.title = sg.title;
				r.source = from;
				memcpy(r.print, print, 16);
				r.seconds = m->seconds;
				g_relays.erase(std::remove_if(g_relays.begin(), g_relays.end(), [&](const Relay& o) { return o.hex == r.hex; }), g_relays.end());
				g_relays.push_back(r);
				while (g_relays.size() > 24) g_relays.erase(g_relays.begin());
			}
			else break;
			// The same request again replaces the old one; several different ones wait together.
			g_suggestions.erase(std::remove_if(g_suggestions.begin(), g_suggestions.end(), [&](const Suggestion& o) {
				return o.fromId == from && o.key == sg.key && o.hash == sg.hash; }), g_suggestions.end());
			sg.id = ++g_suggestionIds;
			g_suggestions.push_back(sg);
			while (g_suggestions.size() > 32)
			{
				ReplyMsg r = {};
				r.result = Reply_Declined;
				const Suggestion& old = g_suggestions.front();
				PutString(r.key, sizeof(r.key), old.key);
				Hash h;
				if (Unhex(old.hash, h)) memcpy(r.hash, h.data(), 32);
				Send(old.fromId, Msg_Reply, &r, sizeof(r));
				g_suggestions.erase(g_suggestions.begin());
			}
			if (RoleOf(from) == Role::Dj)
			{
				LOG(1, "[MusicShare] %s (DJ) plays %s\n", sg.fromName.c_str(), sg.title.c_str());
				AddNotice(FormatText("%s (DJ) plays \"%s\".", sg.fromName.c_str(), sg.title.c_str()), true);
				AcceptSuggestion(sg.id, false);
			}
			else
				LOG(1, "[MusicShare] %s suggests %s%s\n", sg.fromName.c_str(), sg.title.c_str(), earlyName ? " (still being made there: fetched as it is made)" : "");
			break;
		}
		case Msg_Scene:
			if (len == sizeof(SceneMsg)) ReceiveScene(from, *(const SceneMsg*)p);
			break;
		case Msg_ArtList:
			if (len == sizeof(ArtListMsg)) ReceiveArtList(from, *(const ArtListMsg*)p);
			break;
		case Msg_ArtWant:
			if (len == sizeof(ArtWantMsg) && g_share && ArtListener(peer->second)) SendArt(from, *(const ArtWantMsg*)p);
			break;
		case Msg_ArtChunk:
			ReceiveArtChunk(from, p, len);
			break;
		case Msg_Loudness:
			ReceiveLoudness(p, len);
			break;
		case Msg_OvWant:
		{
			if (len != sizeof(OvWantMsg)) break;
			const OvWantMsg* w = (const OvWantMsg*)p;
			Hash h;
			memcpy(h.data(), w->hash, 32);
			Sending& lane = peer->second.sendOv;
			if (w->flags & kOvWantUpdate)
			{
				if (lane.out && lane.out->hash == h) peer->second.ovUrgent = (w->flags & kOvWantUrgent) != 0;
				break;
			}
			std::shared_ptr<Out> out = OutForWant(h, w->size);
			if (!out || (Sendable(*out) && out->blob.size() != w->size)) break;
			if (!g_share && !out->pinned) break;
			lane.out = out;
			lane.wire = h;
			lane.offset = w->offset < w->size ? w->offset : 0;
			peer->second.ovUrgent = (w->flags & kOvWantUrgent) != 0;
			LOG(1, "[MusicShare] sending %s to %s (overlay song, from %u KB%s)\n", out->title.empty() ? out->hex.substr(0, 12).c_str() : out->title.c_str(),
				peer->second.name.c_str(), lane.offset / 1024, peer->second.ovUrgent ? ", urgent" : "");
			break;
		}
		case Msg_OvCancel:
			if (len == sizeof(CancelMsg) && peer->second.sendOv.out && memcmp(peer->second.sendOv.wire.data(), ((const CancelMsg*)p)->hash, 32) == 0)
			{
				peer->second.sendOv = Sending();
				peer->second.ovUrgent = false;
			}
			break;
		case Msg_OvChunk:
			OvReceiveChunk(from, p, len);
			break;
		case Msg_Astral:
			if (len == sizeof(AstralMsg))
			{
				const uint8_t set = ((const AstralMsg*)p)->set;
				if (set <= 2) g_astralSets[from] = set;
				else g_astralSets.erase(from);
			}
			break;
		case Msg_Reply:
		{
			if (len != sizeof(ReplyMsg) || Deciding() || !g_decider.have || from != g_decider.id) break;
			const ReplyMsg* r = (const ReplyMsg*)p;
			const std::string key(r->key, strnlen(r->key, sizeof(r->key)));
			const std::string hex = Hex(r->hash);
			for (AskedFor& a : g_asked)
			{
				if (!(key.empty() ? a.hex == hex : a.key == key)) continue;
				const char* owner = g_decider.name.c_str();
				if (r->result == Reply_Played) { a.state = Asked::Played; AddNotice(FormatText("%s is playing your request \"%s\".", owner, a.title.c_str()), true); }
				else if (r->result == Reply_Queued) { a.state = Asked::Queued; AddNotice(FormatText("%s queued your request \"%s\" next.", owner, a.title.c_str()), true); }
				else if (r->result == Reply_Declined) { a.state = Asked::Declined; AddNotice(FormatText("%s passed on \"%s\".", owner, a.title.c_str()), false); }
				else if (r->result == Reply_Slow) { a.state = Asked::Declined; AddNotice(FormatText("Slow down: %s already has your requests waiting, or just passed on this one. Try again in a bit.", owner), false); }
				else if (r->result == Reply_NotAllowed) { a.state = Asked::Declined; AddNotice(FormatText("%s set you to listen only: you cannot ask for songs in this party.", owner), false); }
				LOG(1, "[MusicShare] %s answered the request for %s: %d (%.1f s after it was sent, %.1f s after asking)\n", owner, a.title.c_str(), (int)r->result,
					a.sent ? (g_frame - a.sent) / 60.0 : -1.0, a.clicked ? (g_frame - a.clicked) / 60.0 : -1.0);
				a.frame = g_frame;
				break;
			}
			break;
		}
		}
	}

	void Poll()
	{
		if (!Net()) return;
		uint32 size = 0;
		uint8_t buf[1400];
		for (int guard = 0; guard < 400 && Net()->IsP2PPacketAvailable(&size, kChannel); ++guard)
		{
			CSteamID from;
			uint32 got = 0;
			if (size > sizeof(buf))
			{
				std::vector<uint8_t> big(size);   // not ours: read and dropped
				Net()->ReadP2PPacket(big.data(), size, &got, &from, kChannel);
				continue;
			}
			if (!Net()->ReadP2PPacket(buf, sizeof(buf), &got, &from, kChannel) || got < sizeof(MsgHead))
				continue;
			MsgHead h;
			memcpy(&h, buf, sizeof(h));
			const uint8_t type = MsgTypeOfWireTag(h.tag);
			if (h.magic != kMsgMagic || h.version != kMsgVersion || h.reserved != 0 || !type || sizeof(h) + h.len != got)
				continue;
			Receive(from.ConvertToUint64(), type, buf + sizeof(h), h.len);
		}
	}

	// In a match each player's song goes at a rate judged every half second (2026-12-22; it was a
	// flat 40,000 B/s). A shared song is 32 kHz stereo ADPCM, 512-byte blocks of 500 samples, so
	// 32,768 bytes a second of music. The rate starts at kMatchSendRate (22% spare: a song playing
	// while it arrives keeps ahead) and goes up, to kMatchSendMax, only for the song playing now
	// and only while Steam's queue to that player stays empty and the round trip stays flat; a
	// queue or a longer round trip and it drops at once (x0.6, never under kMatchSendFloor). The
	// match's own packets go first: the queue to a player is kept under kMatchQueueCap. Paced by
	// the clock, not by frames, so a PC that drops frames still keeps up.
	constexpr double kMatchSendRate = 40000.0;
	constexpr double kMatchSendFloor = 36000.0;   // still ahead of a song playing (32,768 B/s)
	constexpr double kMatchSendMax = 128000.0;
	constexpr double kMatchSendStep = 8000.0;     // up per calm half second
	constexpr int kMatchQueueCap = 3000;          // ~3 pieces: the most a match packet waits behind
	constexpr int kMatchQueueCalm = 1200;         // more queued than this in a half second: too fast
	constexpr double kMatchRttRise = 25.0;        // ms over the lowest recent round trip: too fast
	// Out of a match (rooms, menus, character select) as fast as Steam takes it, up to
	// kMenuSendRate in all; the queue to each player under kMenuQueueCap, so a song asked for from
	// another point starts coming within a fraction of a second, not behind 64 KB already queued.
	constexpr double kMenuSendRate = 1500000.0;
	constexpr int kMenuQueueCap = 24000;
	constexpr int kVersusQueueCap = 12000;        // the versus screen: the match is being set up
	double g_pumpLastMs = 0.0;
	double g_matchRunSinceMs = 0.0;              // when this match's load was done (MatchStarted)
	constexpr double kQuietAfterStartMs = 3000.0;   // the intro's first seconds stay quiet too

	SendPhase PhaseNow()
	{
		if (State() == GameState_VersusScreen) return SendPhase::Quiet;
		if (!GetMusicManager().IsInMatch()) { g_matchRunSinceMs = 0.0; return SendPhase::Menus; }
		if (!GetMusicManager().MatchStarted()) { g_matchRunSinceMs = 0.0; return SendPhase::Quiet; }
		const double nowMs = NowMs();
		if (g_matchRunSinceMs == 0.0) g_matchRunSinceMs = nowMs;
		return nowMs - g_matchRunSinceMs < kQuietAfterStartMs ? SendPhase::Quiet : SendPhase::Match;
	}
	uint64_t g_matchSent = 0;                    // bytes sent in this match (logged at its end)
	double g_matchSentSince = 0.0;

	// The song the party plays now (the decider's, or the owner's this side relays): it goes first.
	bool PlaysNow(const Hash& h)
	{
		if (Deciding() && g_lastNow.kind == Kind_Shared && memcmp(g_lastNow.hash, h.data(), 32) == 0) return true;
		return g_decider.have && g_decider.now.kind == Kind_Shared && memcmp(g_decider.now.hash, h.data(), 32) == 0;
	}

	// A player's match rate, judged every half second (see kMatchSendRate).
	void JudgeMatchRate(uint64_t id, Peer& p, bool urgent, double nowMs)
	{
		if (p.matchRate <= 0.0) p.matchRate = kMatchSendRate;
		p.queueMax = (std::max)(p.queueMax, Queued(id));
		if (p.rateWinMs == 0.0 || nowMs < p.rateWinMs) { p.rateWinMs = nowMs; return; }
		if (nowMs - p.rateWinMs < 500.0) return;
		double rttNow = 0.0, rttLow = 0.0;
		if (p.rttRecent.size() >= 3)
		{
			double last[3] = { p.rttRecent[p.rttRecent.size() - 3], p.rttRecent[p.rttRecent.size() - 2], p.rttRecent.back() };
			std::sort(last, last + 3);
			rttNow = last[1];
			rttLow = *std::min_element(p.rttRecent.begin(), p.rttRecent.end());
		}
		const bool queue = p.queueMax > kMatchQueueCalm;
		const bool rttUp = rttNow > 0.0 && rttNow > rttLow + kMatchRttRise;
		const double before = p.matchRate;
		if (queue || rttUp)
			p.matchRate = (std::max)(kMatchSendFloor, p.matchRate * 0.6);
		else if (urgent && p.sendLimited)
			p.matchRate = (std::min)(kMatchSendMax, p.matchRate + kMatchSendStep);
		else if (!urgent)
			p.matchRate = (std::min)(p.matchRate, kMatchSendRate);   // fetched ahead: no hurry
		if ((p.matchRate < before && before > kMatchSendFloor) || (p.matchRate != before && nowMs - p.rateLogMs > 5000.0))
		{
			p.rateLogMs = nowMs;
			LOG(1, "[MusicShare] match send rate to %s: %.0f KB/s (%s; queue %d B, round trip %.0f ms, lowest %.0f ms)\n", p.name.c_str(),
				p.matchRate / 1024.0, p.matchRate < before ? (queue ? "down: a queue" : "down: the round trip grew") : urgent ? "up: the link has room" : "fetched ahead",
				p.queueMax, rttNow, rttLow);
		}
		p.queueMax = 0;
		p.sendLimited = false;
		p.rateWinMs = nowMs;
	}

	// Pieces of the songs players asked for, paced: in a match at a judged rate and only while
	// Steam's queue to that player is nearly empty, so the match's own packets never wait; out of
	// a match (character select) at full speed, so a song is here before it starts.
	void Pump()
	{
		const bool inMatch = GetMusicManager().IsInMatch();
		const double nowMs = NowMs();
		const double dtMs = g_pumpLastMs > 0.0 ? (std::min)((std::max)(nowMs - g_pumpLastMs, 0.0), 250.0) : 0.0;
		g_pumpLastMs = nowMs;
		if (inMatch && g_matchSentSince == 0.0) { g_matchSentSince = nowMs; g_matchSent = 0; }
		else if (!inMatch && g_matchSentSince != 0.0)
		{
			const double secs = (nowMs - g_matchSentSince) / 1000.0;
			if (g_matchSent)
				LOG(1, "[MusicShare] match upload: %u KB in %.0f s (%.0f B/s, %.0f B/frame at 60 fps)\n",
					(unsigned)(g_matchSent / 1024), secs, secs > 0 ? g_matchSent / secs : 0.0, secs > 0 ? g_matchSent / secs / 60.0 : 0.0);
			g_matchSentSince = 0.0;
			for (auto& kv : g_peers) { kv.second.matchRate = 0.0; kv.second.rateWinMs = 0.0; }   // each match starts from the start rate
		}
		// Out of a match: everyone's share of kMenuSendRate for the time since the last call.
		size_t budget = inMatch ? (size_t)-1 : (size_t)(std::min)(96000.0, (std::max)(12000.0, dtMs * kMenuSendRate / 1000.0));
		const int queueCap = inMatch ? kMatchQueueCap : State() == GameState_VersusScreen ? kVersusQueueCap : kMenuQueueCap;
		// Everyone getting a song gets a share of it in turn, a piece each: several players
		// fetching the same song at once (a request everyone needs) all start it within moments,
		// rather than one after the other.
		// Each player has two lanes: the song asked for (`send`) and an overlay song (`sendOv`,
		// Bang's theme or an Astral). In a match they share the player's credit, one piece a turn
		// from the first lane that can send: the match's song first, unless the overlay song is
		// heard now (slot 5 plays here, which mutes the match's song) or they said it is urgent.
		// Out of a match both lanes send in turn.
		const bool overlayHeard = inMatch && JukeboxPlayer::SlotLive(5);
		// The link's queue, judged for everyone (also between songs, so a scale cut by the last
		// one is back up when the next one starts).
		const SendPhase phase = PhaseNow();
		for (auto& kv : g_peers) JudgeQueue(kv.second, phase, nowMs);
		struct Lane { std::pair<const uint64_t, Peer>* kv; Sending* s[2]; };
		std::vector<Lane> active;
		for (auto& kv : g_peers)
		{
			bool any = false, urgent = false;
			for (Sending* s : { &kv.second.send, &kv.second.sendOv })
			{
				if (!s->out) continue;
				if ((!g_share && !s->out->pinned) || IsBlocked(kv.first) || s->out->state == 2) { *s = Sending(); continue; }
				if (!Sendable(*s->out)) continue;   // still being read from disk (or decoded)
				if (s->offset >= s->out->blob.size())
				{
					if (s == &kv.second.sendOv) { *s = Sending(); continue; }
					s->offset = 0;
				}
				if (!SendableFrom(*s->out, s->offset)) continue;   // being made, not that far yet
				any = true;
				// (By either of its names: a song asked for by its early name is said by its hash once made.)
				urgent = urgent || PlaysNow(s->wire) || (s->out->state == 1 && PlaysNow(s->out->hash)) || (s->out->hasTemp && PlaysNow(s->out->temp))
					|| (s == &kv.second.sendOv && kv.second.ovUrgent);
			}
			if (!any) { kv.second.credit = 0.0; continue; }
			kv.second.capNow = OnTheWayCap(kv.second, phase, nowMs);
			if (inMatch)
			{
				JudgeMatchRate(kv.first, kv.second, urgent, nowMs);
				const double rate = kv.second.matchRate;
				kv.second.credit = (std::min)(kv.second.credit + dtMs * rate / 1000.0, (std::max)(4000.0, rate * 0.1));
			}
			else
				kv.second.credit = 0.0;
			const bool ovFirst = inMatch && (kv.second.ovUrgent || overlayHeard);
			Lane l;
			l.kv = &kv;
			l.s[0] = ovFirst ? &kv.second.sendOv : &kv.second.send;
			l.s[1] = ovFirst ? &kv.second.send : &kv.second.sendOv;
			active.push_back(l);
		}
		bool progress = true;
		while (budget > 0 && progress)
		{
			progress = false;
			for (Lane& l : active)
			{
				auto* kv = l.kv;
				for (Sending* lane : l.s)
				{
					Sending& s = *lane;
					if (!s.out || !Sendable(*s.out) || budget == 0 || s.offset >= s.out->blob.size() || Queued(kv->first) >= queueCap) continue;
					const size_t ready = SendableFrom(*s.out, s.offset);   // a song being made: only what is made
					if (!ready) continue;
					if ((double)OnTheWay(kv->second) >= kv->second.capNow) { kv->second.capLimited = true; break; }
					size_t n = (std::min)((std::min)(kChunkData, budget), ready);
					if (inMatch)
					{
						if (kv->second.credit < (double)(std::min)((size_t)512, n)) { kv->second.sendLimited = true; break; }   // no slivers: a piece of 512+ bytes
						n = (std::min)(n, (size_t)kv->second.credit);
					}
					const bool overlay = lane == &kv->second.sendOv;
					uint8_t msg[sizeof(ChunkHead) + kChunkData];
					ChunkHead c;
					memcpy(c.hash, s.wire.data(), 32);
					c.offset = s.offset;
					c.total = (uint32_t)s.out->blob.size();
					memcpy(msg, &c, sizeof(c));
					memcpy(msg + sizeof(c), s.out->blob.data() + s.offset, n);
					if (!Send(kv->first, overlay ? Msg_OvChunk : Msg_Chunk, msg, sizeof(c) + n))
						continue;
					s.offset += (uint32_t)n;
					kv->second.sentTotal += n;
					if (inMatch) { kv->second.credit -= (double)n; g_matchSent += n; }
					else budget -= n;
					progress = true;
					if (s.offset >= s.out->blob.size())
					{
						LOG(1, "[MusicShare] sent %s%s to %s\n", s.out->title.c_str(), overlay ? " (overlay song)" : "", kv->second.name.c_str());
						if (!overlay) { kv->second.lastSentHex = s.out->hex; kv->second.lastSentMs = nowMs; }
						s = Sending();
						if (overlay) kv->second.ovUrgent = false;
					}
					if (inMatch) break;   // one piece a turn, from the first lane that could send
				}
			}
		}
		for (Lane& l : active)
		{
			Peer& p = l.kv->second;
			if (!p.pongSeen) continue;
			if (p.paceLogMs == 0.0 || nowMs - p.paceLogMs > 10000.0) { p.paceLogMs = nowMs; p.paceLogSent = p.sentTotal; continue; }
			if (nowMs - p.paceLogMs < 2000.0) continue;
			LOG(1, "[MusicShare] pacing to %s (%s): sent %.0f KB/s, arriving %.0f KB/s, %u KB on the way (cap %u KB), round trip %.0f ms (lowest %.0f)%s\n",
				p.name.c_str(), phase == SendPhase::Menus ? "menus" : phase == SendPhase::Quiet ? "quiet" : "match",
				(p.sentTotal - p.paceLogSent) / 1.024 / (nowMs - p.paceLogMs), ArriveRate(p, nowMs) / 1024.0,
				(unsigned)(OnTheWay(p) / 1024), (unsigned)((std::min)(p.capNow, 1e9) / 1024), RttNowMs(p), BaseRttMs(p), p.paused ? ", paused" : "");
			p.paceLogMs = nowMs;
			p.paceLogSent = p.sentTotal;
		}
		for (Lane& l : active)
		{
			Peer& p = l.kv->second;
			if (!p.capLimited || nowMs - p.capLogMs < 10000.0) continue;
			const double rate = ArriveRate(p, nowMs);
			LOG(1, "[MusicShare] %s: %u KB on the way there, more waits for it (it arrives at %.0f KB/s there; cap %u KB, round trip %.0f ms, lowest %.0f ms)\n",
				p.name.c_str(), (unsigned)(OnTheWay(p) / 1024), rate / 1024.0, (unsigned)((std::min)(p.capNow, 1e9) / 1024), RttNowMs(p), BaseRttMs(p));
			p.capLogMs = nowMs;
			p.capLimited = false;
		}
	}

	void Reset()
	{
		for (auto& kv : g_peers) { kv.second.send = Sending(); kv.second.sendOv = Sending(); }
		OverlayStop("left the room");
		for (auto& kv : g_ovFetch) kv.second.asked = false;
		g_peers.clear();
		g_decider = DeciderView();
		if (g_stream.active && !g_stream.endFrame) RemoveProvisional(g_stream.hex);
		g_stream = Stream();
		if (g_in.active) g_in = Incoming();
		g_suggestions.clear();
		g_syncTarget.clear();
		g_override = false;
		g_leftByChoice = false;   // the room is over: so is its party
		g_ownPause = false;
		g_wasSynced = false;
		g_lastNowKey.clear();
		g_lastNow = NowMsg();
		g_acceptHash.clear();
		g_queueWait.clear();
		g_relays.clear();
		g_asked.clear();
		g_scenes.clear();
		ClearSceneOverrides();
		g_partials.clear();
		g_pendingSuggest.clear();
		for (auto& kv : g_outbox) kv.second->pinned = false;
		g_havePlan = false;
		g_haveOpener = false;
		g_openerKey.clear();
		ClearOpenerFile();
		g_planApplied.clear();
		g_lastPlan = PlanMsg();
	}
}

// ---- Public -------------------------------------------------------------------------------------

void SelfTestStep();
void SelfTestPreloadStep();

void Update()
{
	LoadAll();
	OverlayProfile::Mark("MS:LoadAll");
	++g_frame;
	InstallOverlayHooks();
	// The two switches live in settings.ini: the Settings window can change them too.
	if (g_share != Settings::settingsIni.musicShareOn || g_listen != Settings::settingsIni.musicListenAlong)
	{
		if (!g_listen && Settings::settingsIni.musicListenAlong) g_override = g_leftByChoice = false;
		g_share = Settings::settingsIni.musicShareOn;
		g_listen = Settings::settingsIni.musicListenAlong;
		for (auto& kv : g_peers) kv.second.helloSent = false;
	}
	TakeDone();
	OverlayProfile::Mark("MS:TakeDone");
	PromoteTick();
	OverlayProfile::Mark("MS:PromoteTick");
	SelfTestStep();
	SelfTestPreloadStep();
	OverlayProfile::Mark("MS:SelfTest");
	if (!g_selfTestPlay.empty() && JukeboxLibrary::FindCd(g_selfTestPlay))
	{
		LOG(1, "[MusicShare] self test: playing %s\n", g_selfTestPlay.c_str());
		JukeboxLibrary::PlayCdNow(g_selfTestPlay);
		g_selfTestPlay.clear();
	}
	// Spectating a real match: how many frames of the players' inputs wait here unplayed (how
	// far behind the players this screen runs, beyond the trip the inputs take), every 10 s.
	if (!TestLink::Active() && g_frame % 600 == 0 && ThisSideSpectates() && GetMusicManager().IsInMatch())
	{
		const SpectatorSyncDiagnostics::Status st = SpectatorSyncDiagnostics::GetStatus();
		if (st.backendPtr && st.nextInputToSend >= 0 && st.maxReceivedFrame >= 0)
			LOG(1, "[MusicShare] spectating: frame %d, %d frame(s) of inputs waiting (%.0f ms)\n",
				st.nextInputToSend, st.maxReceivedFrame - st.nextInputToSend,
				(st.maxReceivedFrame - st.nextInputToSend) * 1000.0 / 60.0);
	}
	static bool s_follow = false;
	MusicManager::TrackOnlineMatchSetting();   // every frame: the game's clear of it is not missed
	if (!s_follow) { s_follow = true; MusicManager::SetFollowNext(&FollowNext); MusicManager::SetFollowOpener(&FollowOpener); MusicManager::SetPeekFollowOpener(&PeekFollowOpener); MusicManager::SetSharingNow(&SharingNow); }
	static bool s_commands = false;
	if (!s_commands && TestLink::TestCopy())
	{
		s_commands = true;
		TestLink::RegisterCommand("jukebox.play", [](const std::string& key) { JukeboxLibrary::PlayCd(key); });
#ifdef _DEBUG
		// "share.astralslots": what the match loader read into file slots 0x40-0x43 (Bang's theme,
		// astral A-C) and the table names this side's set points at, to prove a shared astral set.
		TestLink::RegisterCommand("share.astralslots", [](const std::string&) {
			const uintptr_t base = (uintptr_t)GetBbcfBaseAdress();
			const uint8_t set = AstralSetHere();
			for (int slot = 0x40; slot <= 0x43; ++slot)
			{
				const uint32_t size = ReadU32Safe(base + 0x0088E4C8 + slot * 8 + 4);
				const char* name = slot == 0x40 ? "088_btl_bangthem2_short" : set <= 2 ? kAstralFiles[set][slot - 0x41] : "?";
				const std::string over = BgmReplacementManager::GetInstance().OverrideOf(std::string(name) + ".pac");
				LOG(1, "[MusicShare] test: file slot 0x%X = %u bytes (%s.pac -> %s)\n", slot, size, name, over.empty() ? "its own" : over.c_str());
			}
		});
		// "share.ovstate": each overlay slot (Bang's theme, Astral A-C): what each side plays in it,
		// its .pac, whether the game's buffer is it, whose song is in it and how far, and a print of
		// the buffer's first 32 KB of audio next to each side's song's (equal = that song plays).
		TestLink::RegisterCommand("share.ovstate", [](const std::string&) {
			LOG(1, "[MusicShare] test: overlay %s, hooks %s, sides %llu / %llu, Bang in match %d\n", g_ovActive ? "on" : "off", g_ovHooks ? "on" : "off",
				(unsigned long long)SidePlayer(0), (unsigned long long)SidePlayer(1), BangInMatch() ? 1 : 0);
			for (int f = 0; f < kOvSlots; ++f)
			{
				OvSlot& o = g_ov[f];
				const bool live = OvBufferLive(f);
				uint32_t prints[2] = {};
				size_t haves[2] = {};
				for (int sd = 0; sd < 2; ++sd)
				{
					const uint8_t* audio = nullptr; size_t have = 0; uint32_t total = 0;
					if (OvAudio(o.src[sd], audio, have, total) && audio && have)
					{
						std::vector<uint8_t> clean(audio, audio + (std::min)(have, (size_t)(32 * 1024)));
						Adpcm::Sanitize(clean.data(), clean.size(), 2);
						prints[sd] = Fnv(clean.data(), clean.size());
					}
					haves[sd] = have;
				}
				const size_t n = (std::min)((size_t)(32 * 1024), (size_t)o.audioBytes);
				LOG(1, "[MusicShare] test: %s: pac %d %s, buffer %s, writer P%d, %u/%u KB written; buffer %08x, P1 %08x (%u KB here, %s), P2 %08x (%u KB here, %s)\n",
					OvName(f), o.pac, o.rel.c_str(), live ? "ours" : "not ours", o.writer + 1, (unsigned)(o.pushed / 1024), o.audioBytes / 1024,
					live ? OvPrint(o.buf + o.audioStart, n) : 0u, prints[0], (unsigned)(haves[0] / 1024), o.src[0].title.c_str(),
					prints[1], (unsigned)(haves[1] / 1024), o.src[1].title.c_str());
			}
		});
		// "share.ovastral <side> <variant>": the Astral music start as the side's script would make
		// it: the game's own function through its vtable entry (so through the wrapper), on that
		// side's player object. Offline tests only (it sets the match's astral flag, as an Astral does).
		TestLink::RegisterCommand("share.ovastral", [](const std::string& args) {
			const int side = atoi(args.c_str()), variant = args.size() > 2 ? atoi(args.c_str() + 2) : 0;
			const uintptr_t obj = PlayerObject(side);
			if (!obj || !g_ovHooks || !GetMusicManager().IsInMatch()) { LOG(1, "[MusicShare] test: no Astral start (not in a match)\n"); return; }
			AstralBgm_t fn = (*(AstralBgm_t**)obj)[1032];
			LOG(1, "[MusicShare] test: Astral %c start on P%d's object (vtable entry %s)\n", 'A' + variant, side + 1, (void*)fn == (void*)&AstralBgm ? "wrapped" : "NOT wrapped");
			fn((void*)obj, nullptr, variant);
		});
		// "share.ovtrigger <slot> <side>": overlay slot 0-3 written for that side and its cue started
		// (as the game does: Slot5_PlayIndex, slot 4 muted). "share.ovstop": slot 5 stopped, slot 4 back.
		TestLink::RegisterCommand("share.ovtrigger", [](const std::string& args) {
			const int f = atoi(args.c_str()), side = args.size() > 2 ? atoi(args.c_str() + 2) : 0;
			if (f < 0 || f >= kOvSlots || !g_slot5Play || !GetMusicManager().IsInMatch()) return;
			OvTrigger(f, side, "test");
			int index = f == kOvBang ? 3 : f - 1, bank = 0, cue = 0;
			g_slot5Play(&index, &bank, &cue, 0, 100);
			typedef void(__cdecl* SlotVolume_t)(int, int, int);
			((SlotVolume_t)((uintptr_t)GetBbcfBaseAdress() + 0xBFF40))(4, 0, 0);
		});
		TestLink::RegisterCommand("share.ovstop", [](const std::string&) {
			if (!GetMusicManager().IsInMatch()) return;
			typedef void(__cdecl* Stop_t)(int);
			typedef void(__cdecl* SlotVolume_t)(int, int, int);
			((Stop_t)((uintptr_t)GetBbcfBaseAdress() + 0xC0D20))(0x1e);
			((SlotVolume_t)((uintptr_t)GetBbcfBaseAdress() + 0xBFF40))(4, 100, 0x1e);
		});
		// "share.notice <text>": a line on the Jukebox toast, for screenshots of it next to others.
		TestLink::RegisterCommand("share.notice", [](const std::string& text) { AddNotice(text, true); });
#endif
		TestLink::RegisterCommand("jukebox.playat", [](const std::string& args) {
			// "<seconds> <cd key>": play it as if joining it that far in.
			const size_t sp = args.find(' ');
			if (sp == std::string::npos) return;
			JukeboxPlayer::JoinAt(atof(args.substr(0, sp).c_str()), JukeboxPlayer::NowClockMs());
			JukeboxLibrary::PlayCdNow(args.substr(sp + 1));
		});
		TestLink::RegisterCommand("jukebox.queue", [](const std::string& args) {
			// "<key>|<key>|...": played in this order and looping, like a playlist (started together).
			std::vector<JukeboxPlayer::Source> queue;
			size_t at = 0;
			while (at <= args.size())
			{
				const size_t bar = args.find('|', at);
				const std::string key = args.substr(at, bar == std::string::npos ? std::string::npos : bar - at);
				const JukeboxLibrary::Cd* cd = JukeboxLibrary::FindCd(key);
				const std::string pac = JukeboxLibrary::PacPathOf(key);
				if (cd && !pac.empty()) queue.push_back({ key, cd->title, pac });
				if (bar == std::string::npos) break;
				at = bar + 1;
			}
			if (queue.empty()) return;
			if (!DeferPlay(queue[0].key, [queue]() { JukeboxPlayer::Play(queue, 0, JukeboxPlayer::Order::InOrder, true); }))
				JukeboxPlayer::Play(queue, 0, JukeboxPlayer::Order::InOrder, true);
		});
		TestLink::RegisterCommand("share.join", [](const std::string& on) { g_joinOff = on == "0"; });
		TestLink::RegisterCommand("share.listen", [](const std::string& on) { SetListenAlongOn(on != "0"); if (on != "0") ListenAlongNow(); });
		TestLink::RegisterCommand("jukebox.testlist", [](const std::string& args) {
			// "<key>|<key>|...": a playlist "TestLink" (made again each time), in order, looping,
			// played through the Jukebox's own playlist path (MusicManager's rotation in a match).
			const auto& lists = JukeboxLibrary::Playlists();
			for (int i = (int)lists.size() - 1; i > 0; --i)
				if (lists[i].name == "TestLink") JukeboxLibrary::RemovePlaylist(i);
			const int index = JukeboxLibrary::AddPlaylist("TestLink");
			size_t at = 0;
			while (at <= args.size())
			{
				const size_t bar = args.find('|', at);
				JukeboxLibrary::InsertItem(index, -1, args.substr(at, bar == std::string::npos ? std::string::npos : bar - at));
				if (bar == std::string::npos) break;
				at = bar + 1;
			}
			JukeboxLibrary::SetOrder(index, JukeboxLibrary::Order::InOrder);
			JukeboxLibrary::SetAtEnd(index, JukeboxLibrary::AtEnd::Loop);
			JukeboxLibrary::PlayPlaylist(index);
		});
		TestLink::RegisterCommand("jukebox.cues", [](const std::string&) { JukeboxPlayer::LogLiveCues(); });
		// "music.select <id>": character select's music cursor on that song (101000 = Rebellion III,
		// the mod's pick of it), as the mod's own picker does; logs what the cursor reads after.
		TestLink::RegisterCommand("music.select", [](const std::string& id) {
			const bool ok = MusicCatalog::Select(std::atoi(id.c_str()), true);
			LOG(1, "[MusicShare] test: music cursor on %s: %s (selected %d)\n", id.c_str(), ok ? "ok" : "no menu", MusicCatalog::SelectedId());
		});
		TestLink::RegisterCommand("jukebox.everymatch", [](const std::string& args) {
			// "<key>|<key>|...": the "Every match" playlist (index 0) becomes these, in order.
			while (!JukeboxLibrary::Playlists()[0].items.empty()) JukeboxLibrary::RemoveItem(0, 0);
			size_t at = 0;
			while (at <= args.size())
			{
				const size_t bar = args.find('|', at);
				JukeboxLibrary::InsertItem(0, -1, args.substr(at, bar == std::string::npos ? std::string::npos : bar - at));
				if (bar == std::string::npos) break;
				at = bar + 1;
			}
			JukeboxLibrary::SetOrder(0, JukeboxLibrary::Order::InOrder);
		});
		TestLink::RegisterCommand("share.openerfor", [](const std::string& key) { g_testOpenerFor = key; });
		// "share.unready <cd key>": this side's song made ready to send is forgotten (memory and
		// the out cache), so the next share makes it again from its file (a test of a song
		// shared for the first time: sent as it is made).
		TestLink::RegisterCommand("share.unready", [](const std::string& key) {
			const JukeboxLibrary::Cd* cd = JukeboxLibrary::FindCd(key);
			if (!cd) { LOG(1, "[TestLink] share.unready: no CD %s\n", key.c_str()); return; }
			g_outbox.erase(key);
			const std::string file = OutCachePath(key, cd->path, JukeboxLibrary::SharedFileVolumeDb(key), ArtFor(key));
			const bool gone = DeleteFileW(utf8_to_utf16(file).c_str()) != 0;
			LOG(1, "[TestLink] share.unready %s: %s\n", key.c_str(), gone ? "made ready again from its file next time" : "it was not made ready (nothing on disk)");
		});
		// "share.netsong <hex id> <0|1>": the game's online match song setting and its decided
		// flag, as a real online match's settings write them (a TestLink match has none).
		TestLink::RegisterCommand("share.netsong", [](const std::string& args) {
			unsigned raw = 0;
			int decided = 0;
			if (sscanf_s(args.c_str(), "%x %d", &raw, &decided) < 1) return;
			g_testNetSong = MusicManager::TestWriteOnlineMatchSetting((int)raw, decided != 0);
		});
		// Jukebox files: "jukebox.export <playlist|replacements|jukebox> <path>" (playlist: the
		// selected one), "jukebox.import <path>", "jukebox.rename <cd key>|<name>", "jukebox.reset".
		TestLink::RegisterCommand("jukebox.export", [](const std::string& args) {
			const size_t sp = args.find(' ');
			if (sp == std::string::npos) return;
			// "<path> <scope>[:<playlist or folder index | cd key>]" (the path without spaces)
			std::string scope = args.substr(sp + 1), arg;
			const std::string path = args.substr(0, sp);
			const size_t colon = scope.find(':');
			if (colon != std::string::npos) { arg = scope.substr(colon + 1); scope = scope.substr(0, colon); }
			const JukeboxLibrary::FileScope fs = scope == "playlist" ? JukeboxLibrary::FileScope::Playlist
				: scope == "replacements" ? JukeboxLibrary::FileScope::Replacements : scope == "cd" ? JukeboxLibrary::FileScope::Cd
				: scope == "folder" ? JukeboxLibrary::FileScope::Folder : JukeboxLibrary::FileScope::Jukebox;
			const int index = scope == "cd" ? -1 : arg.empty() ? JukeboxLibrary::Ui().selectedPlaylist : atoi(arg.c_str());
			LOG(1, "[TestLink] export %s %s: %s\n", scope.c_str(), arg.c_str(),
				JukeboxLibrary::Export(path, fs, index, scope == "cd" ? arg : std::string()) ? "started" : "refused");
		});
		TestLink::RegisterCommand("jukebox.import", [](const std::string& path) {
			LOG(1, "[TestLink] import: %s\n", JukeboxLibrary::ImportAnyFile(path) ? "started" : "refused");
		});
		TestLink::RegisterCommand("jukebox.rename", [](const std::string& args) {
			const size_t bar = args.find('|');
			if (bar != std::string::npos) JukeboxLibrary::RenameCd(args.substr(0, bar), args.substr(bar + 1));
		});
		TestLink::RegisterCommand("jukebox.reset", [](const std::string&) { JukeboxLibrary::ResetAll(); });
		TestLink::RegisterCommand("jukebox.replace", [](const std::string& args) {
			// "<ost key>|<cd key>": that game song plays the CD (a replacement; "" after | = none).
			const size_t bar = args.find('|');
			if (bar != std::string::npos) JukeboxLibrary::SetReplacement(args.substr(0, bar), args.substr(bar + 1));
		});
		TestLink::RegisterCommand("jukebox.stop", [](const std::string&) { JukeboxLibrary::PlayerStop(); });
		// Listening party tests: "jukebox.add <path>" (a song only this copy has; its key logged),
		// "share.suggest <cd key>", "share.accept [next]" (the newest request), "share.decline",
		// "share.role <player id> dj|none".
		TestLink::RegisterCommand("jukebox.add", [](const std::string& path) {
			JukeboxLibrary::AddSongs({ path });
			for (const JukeboxLibrary::Cd& cd : JukeboxLibrary::Cds())
				if (_stricmp(cd.path.c_str(), path.c_str()) == 0) LOG(1, "[TestLink] added %s\n", cd.key.c_str());
		});
		TestLink::RegisterCommand("share.suggest", [](const std::string& key) { Suggest(key); });
		TestLink::RegisterCommand("share.entry", [](const std::string& file) {
			LOG(1, "[TestLink] table entry %s -> %s (override %s)\n", file.c_str(),
				BgmReplacementManager::GetInstance().CurrentTablePath(file).c_str(), BgmReplacementManager::GetInstance().OverrideOf(file).c_str());
		});
		TestLink::RegisterCommand("jukebox.pause", [](const std::string& on) { JukeboxPlayer::SetPaused(on != "0"); });
		TestLink::RegisterCommand("share.accept", [](const std::string& how) {
			if (!g_suggestions.empty()) AcceptSuggestion(g_suggestions.back().id, how == "next");
		});
		TestLink::RegisterCommand("share.decline", [](const std::string&) {
			if (!g_suggestions.empty()) DismissSuggestion(g_suggestions.back().id);
		});
		TestLink::RegisterCommand("share.role", [](const std::string& args) {
			const size_t sp = args.find(' ');
			if (sp == std::string::npos) return;
			const uint64_t id = 0x0110000100000000ull + _strtoui64(args.substr(0, sp).c_str(), nullptr, 10);
			auto p = g_peers.find(id);
			const std::string r = args.substr(sp + 1);
			SetRole(id, p != g_peers.end() ? p->second.name : args.substr(0, sp), r == "dj" ? Role::Dj : r == "listenonly" ? Role::ListenOnly : r == "listener" ? Role::Listener : Role::None);
		});
		// "share.selftest <cd key>": the CD's "Share test (loopback)": made ready, damaged copies
		// refused, then streamed in and stored as if from another player.
		TestLink::RegisterCommand("share.selftest", [](const std::string& key) { SelfTest(key); });
		TestLink::RegisterCommand("share.forget", [](const std::string&) {
			// Every received song off this instance's shelf (a test starting over).
			std::vector<std::string> all;
			for (const Song& song : g_songs) all.push_back(song.hash);
			for (const std::string& h : all) Delete(h);
		});
	}
	TestLink::Pump();
	OverlayProfile::Mark("MS:TestLink::Pump");
	if (TestLink::Active())
		g_me = TestLink::Self().id;   // the test's fake id (both copies share one Steam account)
	else if (!g_me && g_interfaces.pSteamUserWrapper)
		g_me = g_interfaces.pSteamUserWrapper->GetSteamID().ConvertToUint64();
	// The self test's song arriving as if from another player.
	if (g_selfFeed)
	{
		if (!g_in.active) { g_selfFeed.reset(); g_selfFeedPlayed = false; }
		else
		{
			// As a listener joining 30% in gets it: the header, then from there to the end, then
			// the start (the pieces out of order, as SteerIncoming asks for them).
			if (g_in.got.Total() == 0) g_selfFeedAt = 0;
			else if (g_in.headerOk && g_in.got.Total() <= 1500 && g_selfJoinAt > 0.0) g_selfFeedAt = ByteAt(g_in.header, g_selfJoinAt);
			size_t at = g_in.got.GapFrom(g_selfFeedAt, g_in.size);
			if (at >= g_in.size) at = g_in.got.GapFrom(0, g_in.size);
			const size_t n = (std::min)((size_t)1500, (size_t)g_in.size - (std::min)(at, (size_t)g_in.size));
			if (n) AcceptBytes(at, g_selfFeed->data() + at, n);   // the last piece finishes it
			g_selfFeedAt = at + n;
			if (!g_in.active) { g_selfFeed.reset(); g_selfFeedPlayed = false; }
			else
			{
				IncomingTick();
				if (g_stream.active && !g_selfFeedPlayed && JukeboxLibrary::FindCd(g_stream.key))
				{
					LOG(1, "[MusicShare] self test: playing %s while it arrives, from %.1f s\n", g_stream.key.c_str(), g_selfJoinAt);
					PlayTarget(g_stream.key, g_selfJoinAt);
					g_selfFeedPlayed = true;
				}
				PushStream();
			}
		}
	}
	else if (g_stream.active && g_stream.endFrame)
		PushStream();
	// Kept songs an older build saved under a cut name (MusicShareIndex.h): the room's players
	// and Steam say the real one.
	if (g_frame % 300 == 150 && g_loaded && AnyNameMerged())
	{
		std::map<uint64_t, std::string> known;
		for (const auto& kv : g_peers) known[kv.first] = kv.second.name;
		RepairNames(known);
	}
	std::vector<IMPlayer> room;
	if (!Net() || !g_me || !Online(&room))
	{
		if (!g_peers.empty() || g_decider.have) Reset();
		Poll();   // drain anything left on the channel
		return;
	}
	// The room's mod players.
	// Updated in place: this runs every frame, and rebuilding the map copied every Peer twice
	// (its deques of round trips and pings, strings, vector) - allocations on the game thread
	// for a room that almost never changes.
	{
		uint64_t inRoom[64];
		size_t inRoomCount = 0;
		for (const IMPlayer& p : room)
		{
			const uint64_t id = p.steamID.ConvertToUint64();
			if (id == g_me) continue;
			Peer& peer = g_peers[id];
			if (peer.name != p.steamName)
				peer.name = p.steamName;
			if (inRoomCount < sizeof(inRoom) / sizeof(inRoom[0]))
				inRoom[inRoomCount++] = id;
		}
		if (g_peers.size() != inRoomCount)
			for (auto it = g_peers.begin(); it != g_peers.end();)
			{
				if (std::find(inRoom, inRoom + inRoomCount, it->first) == inRoom + inRoomCount)
					it = g_peers.erase(it);
				else
					++it;
			}
	}
	// Said again every 5 s (a player whose game restarted, or who missed it, learns it too),
	// and at once when this side starts or stops owning or being in a match.
	{
		static uint8_t s_lastCtx = 0;
		const uint8_t ctx = (uint8_t)((Deciding() ? 1 : 0) | (MatchContext() ? 2 : 0));
		if (ctx != s_lastCtx) { s_lastCtx = ctx; for (auto& kv : g_peers) kv.second.helloSent = false; }
	}
	OverlayProfile::Mark("MS:room");
	if (g_frame % 300 == 0)
		for (auto& kv : g_peers) kv.second.helloSent = false;
	for (auto& kv : g_peers)
		if (!kv.second.helloSent && !IsBlocked(kv.first))
		{
			HelloMsg h{ (uint8_t)((g_share ? 1 : 0) | (g_listen ? 2 : 0) | (Deciding() ? kHelloOwns : 0) | (MatchContext() ? kHelloBusy : 0) | kHelloAstral | kHelloCdArt | (g_ovHooks ? kHelloOverlay : 0) | kHelloLoudness),
				(uint8_t)(Deciding() ? EffectiveRoleOf(kv.first) : Role::None) };
			kv.second.helloSent = Send(kv.first, Msg_Hello, &h, sizeof(h));
			if (kv.second.helloSent)
			{
				CapsMsg c{ kCapsMine, 0 };
				Send(kv.first, Msg_Caps, &c, sizeof(c));
			}
		}
	// This side's own songs fingerprinted in the background (once; kept on disk), so a song
	// someone shares that is here already plays from here. Looked over again only when the
	// library changes, and never in a match (a stat of every song file is a disk touch per song).
	{
		static int s_indexedRevision = -1;
		const int rev = JukeboxLibrary::CdsRevision();
		if ((!g_ownIndexAsked || rev != s_indexedRevision || (g_ownIndexWaiting && g_frame % 6 == 0)) && !GetMusicManager().IsInMatch())
		{
			s_indexedRevision = rev;
			IndexOwnSongs();
		}
	}
	if (g_printsMade != g_printsSaved && g_frame % 300 == 0) SavePrints();
	Poll();
	OverlayProfile::Mark("MS:Poll");
	IncomingTick();
	OverlayProfile::Mark("MS:IncomingTick");
	SteerIncoming();
	OverlayProfile::Mark("MS:SteerIncoming");
	PushStream();
	OverlayProfile::Mark("MS:PushStream");
	// Round trips both ways (the decider waits on nothing for them; the opponent times its start).
	// To whoever a song is going to: in a match every 0.1 s (the round trip judges its
	// rate), out of one every 50 ms (its pongs say what arrived: OnTheWayCap).
	{
		// (2026-12-26: every 50 ms out of a match and 0.1 s in one - the queue is judged from
		// them, and "on the way" only moves on with a pong: OnTheWayCap, kPongLagMs.)
		const bool inMatch = PhaseNow() == SendPhase::Match;
		const bool every = g_frame % 120 == 0, sending = g_frame % (inMatch ? 6 : 3) == 0;
		if (every || sending)
		{
			PingMsg ping{ GetTickCount() };
			for (auto& kv : g_peers)
				if (!IsBlocked(kv.first) && (every || kv.second.send.out || kv.second.sendOv.out) && Send(kv.first, Msg_Ping, &ping, sizeof(ping)))
				{
					kv.second.pingsOut.emplace_back(ping.ms, kv.second.sentTotal);
					while (kv.second.pingsOut.size() > 1200) kv.second.pingsOut.pop_front();   // 2 minutes of them
				}
		}
	}
	// The opponent's start, one one-way trip after its ready.
	if (g_startSeq && NowMs() >= g_startAt)
	{
		// Only while the decider still says it waits: in a room with several listeners it starts on
		// the first one's ready, and a later one hears it started (a "now" no longer pending) and
		// joins it where it is instead (ListenerTick).
		// Nor on another screen than the one it said ready on: the decider then starts it on the
		// screen it was picked for, and this side hears of it as an ordinary song of that screen.
		if (g_screen != g_startScreen)
		{
			LOG(1, "[MusicShare] not starting %s with %s: this side is on the %s now (said ready on the %s)\n", g_startTarget.c_str(),
				g_decider.name.c_str(), ScreenName(g_screen), ScreenName(g_startScreen));
		}
		else if (g_decider.have && g_decider.now.seq == g_startSeq && (g_decider.now.flags & kNowPending) && g_listen && !g_override)
		{
			g_decider.now.flags &= ~kNowPending;
			g_appliedSeq = g_startSeq;
			g_tries = 1;
			g_lastTry = g_frame;
			LOG(1, "[MusicShare] starting %s together with %s\n", g_startTarget.c_str(), g_decider.name.c_str());
			LogFirstSound(g_startTarget, 0.0, -1.0);
			PlayTarget(g_startTarget);
		}
		g_startSeq = 0;
	}
	if (g_decider.have && (g_decider.id == 0 || !g_peers.count(g_decider.id) || g_frame - g_decider.frame > 60 * 15))
		g_decider = DeciderView();
	// The party this side is in changed with the context (into a match against someone else, back
	// to the room, the host off to a match): what the old owner said no longer applies.
	{
		static uint64_t s_owner = 0;
		const uint64_t owner = PartyOwner();
		if (owner != s_owner)
		{
			auto name = [](uint64_t id) { auto p = g_peers.find(id); return p != g_peers.end() ? p->second.name : std::string(id ? "?" : "nobody"); };
			LOG(1, "[MusicShare] following %s now (was %s)%s\n", owner ? name(owner).c_str() : (Deciding() ? "this side's own choice" : "nobody"),
				name(s_owner).c_str(), HostBusy() ? "; the host is in a match: their room songs play here" : "");
			s_owner = owner;
			if (g_decider.have && g_decider.id != owner)
			{
				g_decider = DeciderView();
				g_haveOpener = false;
				if (!g_openerFile.used) ClearOpenerFile();   // the old owner's next match is not this side's
				g_havePlan = false;
				g_planApplied.clear();
				g_syncTarget.clear();
				g_wasSynced = false;
			}
		}
	}
	if (g_in.active && (g_frame - g_in.lastFrame > 60 * 20 || (!g_peers.count(g_in.from) && !g_selfFeed)))   // the self test feeds itself (no peer)
	{
		LOG(1, "[MusicShare] %s stopped arriving\n", g_in.title.c_str());
		CancelIncoming();
	}
	OverlayProfile::Mark("MS:decider..g_in");
	if (g_frame % 6 == 0)
	{
		NoteScreen();
		if (Deciding())
		{
			g_decider = DeciderView();
			g_syncTarget.clear();
			NamedTick(room);   // before anything that names a song by its hash
			if (g_share) { DeciderTick(room); PlanTick(room); OpenerTick(room); }
			ClearSceneOverrides();   // this side's own songs are the party's now
		}
		else
		{
			NamedTick(room);
			FactsScope facts(kFactsLookFirst);   // files: from the scans' table (one never asked for: looked at now)
			ListenerTick();
		}
	}
	// Everyone sends their table (whoever owns a party next uses theirs); listeners apply the owner's.
	OverlayProfile::Mark("MS:owner ticks");
	if (g_share)
	{
		SceneOwnerTick(room); OverlayProfile::Mark("MS:SceneOwnerTick");
		AstralOwnerTick(); OverlayProfile::Mark("MS:AstralOwnerTick");
		ArtOwnerTick(); OverlayProfile::Mark("MS:ArtOwnerTick");
		DiskBuildTick(); OverlayProfile::Mark("MS:DiskBuildTick");
		LoudnessOwnerTick(); OverlayProfile::Mark("MS:LoudnessOwnerTick");
	}
	ArtListenerTick();
	OverlayProfile::Mark("MS:ArtListenerTick");
	OverlayProfile::Mark("MS:listener ticks");
	if (!Deciding()) { SceneListenerTick(); OverlayProfile::Mark("MS:SceneListenerTick"); HostRoomSongTick(); }
	OverlayTick();
	OverlayProfile::Mark("MS:OverlayTick");
	OverlayFrame();
	OverlayProfile::Mark("MS:OverlayFrame");
	if (!Deciding()) ScreenDelayTick();   // every frame: what the decider said is heard on time
	// Requests of ours waiting for their CD to be ready to send.
	if (!g_pendingSuggest.empty() && g_frame % 10 == 0)
	{
		for (size_t i = 0; i < g_pendingSuggest.size();)
		{
			const std::string key = g_pendingSuggest[i];
			std::shared_ptr<Out> out = EnsureOut(key);
			if (!out || out->state == 2 || g_frame - g_suggestFrame > 60 * 60 || !g_decider.have)
				g_pendingSuggest.erase(g_pendingSuggest.begin() + i);
			else if (out->state == 1 || CanAskEarly(*out, out->state, g_decider.id))
			{
				SendSuggestion(g_decider.id, key);
				g_pendingSuggest.erase(g_pendingSuggest.begin() + i);
			}
			else ++i;
		}
	}
	// Answers shown a while, then the CD is no longer marked.
	g_asked.erase(std::remove_if(g_asked.begin(), g_asked.end(), [](const AskedFor& a) {
		return (a.state == Asked::Played || a.state == Asked::Declined) && g_frame - a.frame > 60 * 8; }), g_asked.end());
	for (auto& kv : g_outbox)
		if (kv.second->pinned && std::none_of(g_asked.begin(), g_asked.end(), [&](const AskedFor& a) {
				return a.hex == kv.second->hex || (kv.second->hasTemp && a.hex == Hex(kv.second->temp.data())); })
			&& !std::any_of(g_peers.begin(), g_peers.end(), [&](const std::pair<const uint64_t, Peer>& p) { return p.second.send.out == kv.second; }))
		{
			// Played a while ago (or turned down) and nobody is getting it any more: an ordinary song again.
			if (g_frame % 600 == 0) kv.second->pinned = false;
		}
	// A request played now whose song has started arriving: it plays as it comes.
	// (Once the Jukebox lists it: it does a frame or two after it is on the shelf.)
	if (!g_acceptHash.empty() && FindEntry(g_acceptHash) && JukeboxLibrary::FindCd("shared:" + g_acceptHash))
	{
		JukeboxLibrary::PlayCd("shared:" + g_acceptHash);
		g_acceptHash.clear();
	}
	// Requests queued next whose song is here now (fetched one at a time from who asked).
	if (!g_queueWait.empty() && g_frame % 30 == 0 && Deciding())
	{
		const std::string key = g_queueWait.front();
		const Entry* e = FindEntry(key.substr(7));
		const Relay* r = FindRelay(key.substr(7));
		if (e && !e->streaming && JukeboxLibrary::FindCd(key))
		{
			if (!QueueNext(key)) JukeboxLibrary::PlayCd(key);   // nothing playing to queue after: now
			g_queueWait.erase(g_queueWait.begin());
		}
		else if (!r) g_queueWait.erase(g_queueWait.begin());
		else if (!g_in.active && RelaySource(*r))
			Want(RelaySource(*r), r->hash.data(), r->size, r->title, false);
	}
	OverlayProfile::Mark("MS:suggest..queue");
	Pump();
}

bool SharingOn() { LoadAll(); return g_share; }
void SetSharingOn(bool on)
{
	LoadAll();
	g_share = on;
	Settings::settingsIni.musicShareOn = on;
	Settings::changeSetting("MusicShareOn", on ? "1" : "0");
	for (auto& kv : g_peers) kv.second.helloSent = false;
}
bool ListenAlongOn() { LoadAll(); return g_listen; }
void SetListenAlongOn(bool on)
{
	LoadAll();
	g_listen = on;
	if (on && g_leftByChoice) LOG(1, "[MusicShare] listening along with %s again (Listen along)\n", g_decider.have ? g_decider.name.c_str() : "-");
	if (on) g_override = g_leftByChoice = false;
	Settings::settingsIni.musicListenAlong = on;
	Settings::changeSetting("MusicListenAlong", on ? "1" : "0");
	for (auto& kv : g_peers) kv.second.helloSent = false;
}

std::vector<Player> Blocked() { LoadAll(); return g_blocked; }
bool IsBlocked(uint64_t id)
{
	for (const Player& p : g_blocked) if (p.id == id) return true;
	return false;
}
int BlockedCount() { LoadAll(); return (int)g_blocked.size(); }

void Block(uint64_t id, const std::string& name)
{
	LoadAll();
	if (!id || IsBlocked(id)) return;
	g_blocked.push_back({ id, name });
	SaveSettings();
	auto peer = g_peers.find(id);
	if (peer != g_peers.end()) peer->second.send = Sending();
	if (g_in.active && g_in.from == id) CancelIncoming();
	if (g_decider.id == id) g_decider = DeciderView();
	g_suggestions.erase(std::remove_if(g_suggestions.begin(), g_suggestions.end(), [&](const Suggestion& s) { return s.fromId == id; }), g_suggestions.end());
	g_relays.erase(std::remove_if(g_relays.begin(), g_relays.end(), [&](const Relay& r) { return r.source == id; }), g_relays.end());
	LOG(1, "[MusicShare] blocked %s\n", name.c_str());
}
void Unblock(uint64_t id)
{
	g_blocked.erase(std::remove_if(g_blocked.begin(), g_blocked.end(), [&](const Player& p) { return p.id == id; }), g_blocked.end());
	SaveSettings();
	for (auto& kv : g_peers) if (kv.first == id) kv.second.helloSent = false;
}

const std::vector<Song>& Songs() { LoadAll(); return g_songs; }
int Revision() { return g_revision; }
std::string PacRelNoExt(const std::string& hash) { return "BBCFIM_Shared/" + ShortId(hash); }
std::string PacPath(const std::string& hash) { return GamePath("data/Sound/BGM/" + PacRelNoExt(hash) + ".pac"); }

bool ArtPixels(const std::string& hash, std::vector<unsigned int>& out, int* w, int* h)
{
	const Entry* e = FindEntry(hash);
	if (!e || !e->art) return false;
	out.assign((size_t)kArtW * kArtH, 0);
	std::ifstream a(utf8_to_utf16(ArtPath(hash)), std::ios::binary);
	if (!a.read((char*)out.data(), kArtBytes)) { out.clear(); return false; }
	if (w) *w = kArtW;
	if (h) *h = kArtH;
	return true;
}

int PartyArtState(const std::string& cdKey)
{
	if (!g_listen || Deciding() || cdKey.rfind("ost:", 0) != 0) return 0;
	const uint64_t owner = SceneOwner();
	if (!owner || IsBlocked(owner)) return 0;
	auto peer = g_peers.find(owner);
	auto list = g_peerArts.find(owner);
	if (peer == g_peers.end() || !(peer->second.flags & kHelloCdArt) || list == g_peerArts.end() || !list->second.complete) return 0;
	auto e = list->second.byKey.find(cdKey);
	if (e == list->second.byKey.end()) return 1;
	auto pic = g_artPics.find(Hex(e->second.hash));
	return pic != g_artPics.end() && pic->second->state == 1 ? 2 : 1;
}

bool PartyArtPixels(const std::string& cdKey, std::vector<unsigned int>& out, std::string* id)
{
	if (PartyArtState(cdKey) != 2) return false;
	const std::string hex = Hex(g_peerArts[SceneOwner()].byKey[cdKey].hash);
	const std::shared_ptr<ArtPic> pic = g_artPics[hex];
	out = pic->pixels;
	if (id) *id = hex;
	return out.size() == (size_t)kArtW * kArtH;
}

bool DrawPartyArt(ImDrawList* draw, const std::string& cdKey, const ImVec2& min, const ImVec2& max)
{
	if (PartyArtState(cdKey) != 2) return false;
	const std::string hex = Hex(g_peerArts[SceneOwner()].byKey[cdKey].hash);
	const std::shared_ptr<ArtPic> pic = g_artPics[hex];
	const std::string key = "jbca_" + ShortId(hex);
	ImTextureID tex = PaletteThumbnails::FindCached(key);
	if (!tex) tex = PaletteThumbnails::GetFromPixels(key, pic->pixels.data(), kArtW, kArtH);
	if (!tex) return false;
	const float bw = max.x - min.x, bh = max.y - min.y;
	const float scale = (std::min)(bw / kArtW, bh / kArtH);
	const ImVec2 d(kArtW * scale, kArtH * scale), a(min.x + (bw - d.x) * 0.5f, min.y + (bh - d.y) * 0.5f);
	draw->AddImage(ImTextureRef(tex), a, ImVec2(a.x + d.x, a.y + d.y));
	return true;
}

bool DrawArt(ImDrawList* draw, const std::string& hash, const ImVec2& min, const ImVec2& max)
{
	const Entry* e = FindEntry(hash);
	if (!e || !e->art) return false;
	const std::string key = "jbsh_" + ShortId(hash);
	ImTextureID tex = PaletteThumbnails::FindCached(key);
	if (!tex)
	{
		static std::map<std::string, std::vector<unsigned int>> pixels;
		auto it = pixels.find(hash);
		if (it == pixels.end())
		{
			std::vector<unsigned int> px((size_t)kArtW * kArtH);
			std::ifstream a(utf8_to_utf16(ArtPath(hash)), std::ios::binary);
			if (!a.read((char*)px.data(), kArtBytes)) px.clear();
			it = pixels.emplace(hash, std::move(px)).first;
		}
		if (it->second.empty()) return false;
		tex = PaletteThumbnails::GetFromPixels(key, it->second.data(), kArtW, kArtH);
		if (!tex) return false;
	}
	const float bw = max.x - min.x, bh = max.y - min.y;
	const float scale = (std::min)(bw / kArtW, bh / kArtH);
	const ImVec2 d(kArtW * scale, kArtH * scale), a(min.x + (bw - d.x) * 0.5f, min.y + (bh - d.y) * 0.5f);
	draw->AddImage(ImTextureRef(tex), a, ImVec2(a.x + d.x, a.y + d.y));
	return true;
}

void Delete(const std::string& hash)
{
	// Still arriving: the transfer goes too (else it would come back half-known).
	if (g_in.active && Hex(g_in.hash.data()) == hash) CancelIncoming();
	if (g_stream.active && g_stream.hex == hash) g_stream = Stream();
	auto it = std::find_if(g_entries.begin(), g_entries.end(), [&](const Entry& e) { return e.hash == hash; });
	if (it == g_entries.end()) return;
	DeleteFileW(utf8_to_utf16(PacPath(hash)).c_str());
	DeleteFileW(utf8_to_utf16(ArtPath(hash)).c_str());
	DeleteFileW(utf8_to_utf16(ArtWirePath(hash)).c_str());
	g_entries.erase(it);
	SaveIndex();
	Publish();
}

Status GetStatus()
{
	Status s;
	s.online = !g_peers.empty();
	if (!s.online) return s;
	s.deciding = Deciding();
	if (s.deciding)
	{
		s.preparing = g_preparing;
		for (const auto& kv : g_peers) if (kv.second.flags & 2) ++s.listeners;
		if (g_pending.active)
		{
			s.syncing = true;
			s.syncTitle = g_pending.title;
			s.syncSecondsLeft = g_pending.announced ? (std::max)(0.0f, (kSyncWaitFrames - (float)(g_frame - g_pending.announceFrame)) / 60.0f)
				: (std::max)(0.0f, (kSyncTimeoutFrames - (float)(g_frame - g_pending.startFrame)) / 60.0f);
			const std::vector<uint64_t> waited = Waited();
			auto p = g_peers.find(waited.empty() ? 0 : waited.front());
			s.syncWaitingFor = p != g_peers.end() ? p->second.name : std::string();
			s.preparing = !g_pending.announced;
		}
	}
	else if (g_decider.have)
	{
		s.deciderName = g_decider.name;
		s.deciderId = g_decider.id;
		s.deciderPlaying = g_decider.now.kind != Kind_None;
		s.deciderTitle = CleanTitle(g_decider.now.title, sizeof(g_decider.now.title));
		s.synced = !g_syncTarget.empty() && g_wasSynced;
		s.overridden = g_override;
		s.leftByChoice = g_leftByChoice;
		s.syncing = (g_decider.now.flags & kNowPending) != 0;
		s.mismatch = g_decider.now.kind == Kind_Game && !g_gameMismatch.empty() ? g_gameMismatch : std::string();
		s.syncReady = s.syncing && g_readySeq == g_decider.now.seq;
	}
	if (g_in.active)
	{
		s.downloading = true;
		s.downloadTitle = g_in.title;
		s.progress = g_in.size ? (float)g_in.got.Total() / g_in.size : 0.0f;
	}
	return s;
}

bool DeferPlay(const std::string& key, std::function<void()> play)
{
	if (g_peers.empty() || !Deciding() || !g_share || Listeners().empty() || key.empty())
		return false;
	const JukeboxLibrary::Cd* cd = JukeboxLibrary::FindCd(key);
	g_pending = Pending();
	g_pending.active = true;
	g_pending.seq = ++g_seq;
	g_pending.key = key;
	g_pending.title = cd ? cd->title : key;
	g_pending.play = std::move(play);
	g_pending.startFrame = g_frame;
	g_pending.mode = Mode();
	g_pending.state = State();
	LOG(1, "[MusicShare] %s waits for the listeners to start together\n", g_pending.title.c_str());
	return true;
}

void NoteOwnChoice() { g_ownChoiceFrame = g_frame + 1; }

void StartNow()
{
	if (g_pending.active) g_pending.forced = true;
}

void ListenAlongNow()
{
	if (g_leftByChoice) LOG(1, "[MusicShare] listening along with %s again (Listen along)\n", g_decider.have ? g_decider.name.c_str() : "-");
	g_override = false;
	g_leftByChoice = false;
	g_wasSynced = false;
	g_tries = 0;
	g_appliedSeq = 0;
	if (!g_listen) SetListenAlongOn(true);
}

bool CanSuggest() { return !g_peers.empty() && !Deciding() && g_decider.have && !IsBlocked(g_decider.id) && !IAmListenOnly(); }

bool CanSuggestCd(const std::string& cdKey)
{
	if (!CanSuggest()) return false;
	const JukeboxLibrary::Cd* cd = JukeboxLibrary::FindCd(cdKey);
	return cd && cd->exists && (Shareable(cd) || cdKey.rfind("ost:", 0) == 0);
}

void Suggest(const std::string& cdKey)
{
	if (!CanSuggestCd(cdKey)) return;
	const JukeboxLibrary::Cd* cd = JukeboxLibrary::FindCd(cdKey);
	if (!Shareable(cd)) { SendSuggestion(g_decider.id, cdKey); return; }
	// Marked as asked at once; sent once it is ready (Update).
	AskedFor a;
	a.key = cdKey;
	a.title = cd->title;
	a.frame = g_frame;
	a.clicked = g_frame;
	LOG(1, "[MusicShare] asking for %s: making it ready to send first\n", cd->title.c_str());
	g_asked.erase(std::remove_if(g_asked.begin(), g_asked.end(), [&](const AskedFor& o) { return o.key == cdKey; }), g_asked.end());
	g_asked.push_back(a);
	if (std::find(g_pendingSuggest.begin(), g_pendingSuggest.end(), cdKey) == g_pendingSuggest.end())
		g_pendingSuggest.push_back(cdKey);
	g_suggestFrame = g_frame;
	if (std::shared_ptr<Out> out = EnsureOut(cdKey)) out->pinned = true;
	g_message = FormatText("Getting \"%s\" ready to send...", cd->title.c_str());
}

Asked SuggestionState(const std::string& cdKey)
{
	for (const AskedFor& a : g_asked) if (a.key == cdKey) return a.state;
	return Asked::None;
}

const std::vector<Suggestion>& Suggestions() { return g_suggestions; }

bool CanPlayNext() { return Deciding() && JukeboxPlayer::IsActive() && !GetMusicManager().IsInMatch(); }

void AcceptSuggestion(uint32_t id, bool next)
{
	auto it = std::find_if(g_suggestions.begin(), g_suggestions.end(), [&](const Suggestion& s) { return s.id == id; });
	if (it == g_suggestions.end()) return;
	const Suggestion s = *it;
	g_suggestions.erase(it);
	if (next && !CanPlayNext()) next = false;
	ReplyMsg r = {};
	r.result = next ? Reply_Queued : Reply_Played;
	r.kind = s.key.empty() ? Kind_Shared : Kind_Game;
	PutString(r.key, sizeof(r.key), s.key);
	Hash h = {};
	if (!s.hash.empty() && !Unhex(s.hash, h)) return;
	memcpy(r.hash, h.data(), 32);
	Send(s.fromId, Msg_Reply, &r, sizeof(r));
	LOG(1, "[MusicShare] %s %s's request %s\n", next ? "queued" : "playing", s.fromName.c_str(), s.title.c_str());
	// Here already (a game song, one received before, one of this side's own): from here.
	std::string local = s.key;
	if (local.empty())
	{
		NowMsg probe = {};
		probe.kind = Kind_Shared;
		memcpy(probe.hash, h.data(), 32);
		if (const Relay* rl = FindRelay(s.hash)) memcpy(probe.srcPrint, rl->print, 16);
		local = TargetOf(probe, false);
		// Still arriving from an earlier request: wait for it rather than take it twice.
		if (const Entry* e = FindEntry(s.hash)) if (e->streaming) local.clear();
	}
	if (!local.empty())
	{
		// One of this side's own songs: the one who asked still sends it to whoever lacks it
		// (theirs is ready to send; this side's would have to be made first).
		if (!s.hash.empty() && local.rfind("shared:", 0) != 0)
			for (Relay& rl : g_relays) if (rl.hex == s.hash) rl.localKey = local;
		if (!next || !QueueNext(local)) JukeboxLibrary::PlayCd(local);
		return;
	}
	// Only the one who asked has it: it comes from them, and plays as it arrives.
	if (next)
	{
		g_queueWait.push_back("shared:" + s.hash);
		if (!g_in.active) Want(s.fromId, h.data(), s.size, s.title, false);
		return;
	}
	if (!(g_in.active && Hex(g_in.hash.data()) == s.hash))
		Want(s.fromId, h.data(), s.size, s.title, true);
	else
		g_in.forPlay = true;
	g_acceptHash = s.hash;
}

void DismissSuggestion(uint32_t id)
{
	auto it = std::find_if(g_suggestions.begin(), g_suggestions.end(), [&](const Suggestion& s) { return s.id == id; });
	if (it == g_suggestions.end()) return;
	g_askers[it->fromId].declined.push_back({ it->key.empty() ? it->hash : it->key, g_frame });
	ReplyMsg r = {};
	r.result = Reply_Declined;
	PutString(r.key, sizeof(r.key), it->key);
	Hash h;
	if (Unhex(it->hash, h)) memcpy(r.hash, h.data(), 32);
	Send(it->fromId, Msg_Reply, &r, sizeof(r));
	g_suggestions.erase(it);
}

void DismissAll()
{
	while (!g_suggestions.empty()) DismissSuggestion(g_suggestions.front().id);
}

bool PopNotice(Notice& out)
{
	if (g_notices.empty()) return false;
	out = g_notices.front();
	g_notices.pop_front();
	return true;
}

void Notify(const std::string& text, bool good) { AddNotice(text, good); }

uint32_t Frame() { return g_frame; }

uint64_t SelfId() { return g_me; }

std::vector<RoleEntry> Roles() { LoadAll(); return g_roles; }

Role RoleOf(uint64_t id)
{
	LoadAll();
	for (const RoleEntry& r : g_roles) if (r.id == id) return r.role;
	return Role::None;
}

Role DefaultRole() { return Settings::settingsIni.musicPartyDefaultRole == 1 ? Role::ListenOnly : Role::Listener; }

void SetDefaultRole(Role role)
{
	Settings::settingsIni.musicPartyDefaultRole = role == Role::ListenOnly ? 1 : 0;
	Settings::changeSetting("MusicPartyDefaultRole", role == Role::ListenOnly ? "1" : "0");
	// A role given that is now the default is just the default.
	g_roles.erase(std::remove_if(g_roles.begin(), g_roles.end(), [&](const RoleEntry& r) { return r.role == role; }), g_roles.end());
	SaveSettings();
	for (auto& kv : g_peers) kv.second.helloSent = false;
}

Role EffectiveRoleOf(uint64_t id)
{
	const Role r = RoleOf(id);
	return r == Role::None ? DefaultRole() : r;
}

void SetRole(uint64_t id, const std::string& name, Role role)
{
	LoadAll();
	if (!id) return;
	g_roles.erase(std::remove_if(g_roles.begin(), g_roles.end(), [&](const RoleEntry& r) { return r.id == id; }), g_roles.end());
	if (role != Role::None && role != DefaultRole()) g_roles.push_back({ id, name, role });   // the default needs no entry
	SaveSettings();
	for (auto& kv : g_peers) kv.second.helloSent = false;   // they learn it now
	LOG(1, "[MusicShare] %s is %s when this side owns the party\n", name.c_str(),
		role == Role::Dj ? "a DJ" : role == Role::ListenOnly ? "listen only" : role == Role::Listener ? "a listener" : "back to the default");
}

void ClearRoles()
{
	LoadAll();
	g_roles.clear();
	SaveSettings();
	for (auto& kv : g_peers) kv.second.helloSent = false;
}

bool IAmDj()
{
	if (Deciding() || !g_decider.have) return false;
	auto p = g_peers.find(g_decider.id);
	return p != g_peers.end() && p->second.roleFromThem == (uint8_t)Role::Dj;
}

bool IAmListenOnly()
{
	if (Deciding() || !g_decider.have) return false;
	auto p = g_peers.find(g_decider.id);
	return p != g_peers.end() && p->second.roleFromThem == (uint8_t)Role::ListenOnly;
}

bool IsOwner() { return !g_peers.empty() && Deciding(); }

void UnblockAll()
{
	LoadAll();
	g_blocked.clear();
	SaveSettings();
	for (auto& kv : g_peers) kv.second.helloSent = false;
}

std::vector<MyRequest> MyRequests()
{
	std::vector<MyRequest> out;
	for (const AskedFor& a : g_asked) out.push_back({ a.key, a.title, g_decider.have ? g_decider.name : std::string(), a.state });
	return out;
}

bool ShouldAskBeforePlaying()
{
	return !g_peers.empty() && !Deciding() && g_decider.have && g_listen && !IsBlocked(g_decider.id);
}

bool InParty() { return ShouldAskBeforePlaying() && !g_override; }
bool LeftByChoice() { return g_leftByChoice; }

bool LeaveParty(const char* why)
{
	if (!InParty()) return false;
	g_override = true;
	g_leftByChoice = true;
	g_ownPause = false;
	LOG(1, "[MusicShare] left %s's listening party (%s): this side's own music until Listen along\n", g_decider.name.c_str(), why ? why : "-");
	AddNotice(FormatText(L("You left %s's listening party. Listen along to rejoin.").c_str(), g_decider.name.c_str()), false);
	return true;
}

std::string OwnerName() { return g_decider.have ? g_decider.name : std::string(); }

std::vector<Member> Party()
{
	std::vector<Member> out;
	if (g_peers.empty()) return out;
	auto seatOf = [](uint64_t id) -> int {
		if (TestLink::Active())
		{
			if (id == g_me) return TestLink::ThisSeat() < 0 ? -1 : TestLink::ThisSeat();
			for (const TestLink::Player& p : TestLink::Peers()) if (p.id == id) return p.seat < 0 ? -1 : p.seat;
			return -2;
		}
		RoomManager* rm = g_interfaces.pRoomManager;
		if (!rm) return -2;
		if (RoomWithIdleMembers() && !rm->IsThisPlayerInMatch()) return -1;   // in the room: no seats
		for (const IMPlayer& p : rm->GetIMPlayersInCurrentMatchNonSpec())
			if (p.steamID.ConvertToUint64() == id) return p.matchPlayerIndex == 0 || p.matchPlayerIndex == 1 ? p.matchPlayerIndex : -1;
		return -1;
	};
	const bool deciding = Deciding();
	// Whose doing the song playing now is: the one who asked for it (they send it), else the owner.
	uint64_t picker = 0;
	if (deciding)
	{
		picker = g_me;
		if (!g_lastNowKey.empty() && g_lastNow.kind != Kind_None)
			for (const Relay& r : g_relays)
				if ((g_lastNowKey == "shared:" + r.hex || g_lastNowKey == r.localKey) && r.source) { picker = r.source; break; }
	}
	else if (g_decider.have && g_decider.now.kind != Kind_None)
		picker = g_decider.now.source ? g_decider.now.source : g_decider.id;
	Member me;
	me.id = g_me;
	me.me = true;
	me.seat = seatOf(g_me);
	me.deciding = deciding;
	me.sharing = g_share;
	me.listening = g_listen;
	me.playingNow = picker == g_me;
	if (!deciding && g_decider.have)
	{
		auto o = g_peers.find(g_decider.id);
		const uint8_t given = o != g_peers.end() ? o->second.roleFromThem : 0;
		me.effective = given >= 1 && given <= 3 ? (Role)given : Role::Listener;
	}
	if (g_interfaces.pSteamFriendsWrapper && !TestLink::Active()) me.name = g_interfaces.pSteamFriendsWrapper->GetPersonaName();
	if (me.name.empty()) me.name = TestLink::Active() ? TestLink::Self().name : "You";
	out.push_back(me);
	for (const auto& kv : g_peers)
	{
		Member m;
		m.id = kv.first;
		m.name = kv.second.name;
		m.seat = seatOf(kv.first);
		m.deciding = !deciding && g_decider.have && g_decider.id == kv.first;
		m.sharing = (kv.second.flags & 1) != 0;
		m.listening = (kv.second.flags & 2) != 0;
		m.blocked = IsBlocked(kv.first);
		m.role = RoleOf(kv.first);
		m.effective = EffectiveRoleOf(kv.first);
		m.playingNow = picker == kv.first;
		out.push_back(m);
	}
	auto rank = [](int seat) { return seat == 0 ? 0 : seat == 1 ? 1 : seat == -1 ? 2 : 3; };
	std::stable_sort(out.begin() + 1, out.end(), [&](const Member& a, const Member& b) { return rank(a.seat) < rank(b.seat); });
	return out;
}

bool ConsumeMessage(std::string& message)
{
	if (g_message.empty()) return false;
	message.swap(g_message);
	g_message.clear();
	return true;
}

namespace
{
	std::string g_selfTest;   // the CD whose loopback test waits for its blob
}

namespace
{
	std::string g_preTest;      // the read-ahead test's CD
	DWORD g_preTestTick = 0;
}

void SelfTestPreload(const std::string& cdKey)
{
	g_preTest = cdKey;
	g_preTestTick = GetTickCount();
	LOG(1, "[MusicShare] read-ahead test: reading %s ahead\n", cdKey.c_str());
}

void SelfTestPreloadStep()
{
	if (g_preTest.empty() || !ReadyToStart(g_preTest)) return;
	const DWORD read = GetTickCount() - g_preTestTick;
	LARGE_INTEGER f, a, b;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&a);
	JukeboxLibrary::PlayCdNow(g_preTest);
	QueryPerformanceCounter(&b);
	const std::string key = g_preTest;
	g_preTest.clear();
	LOG(1, "[MusicShare] read-ahead test: %s read ahead in %lu ms; starting it took %.1f ms (%s, %s)\n", key.c_str(), read,
		(b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart, GetMusicManager().IsInMatch() ? "match" : "menus",
		JukeboxPlayer::CurrentKey() == key || GetMusicManager().IsInMatch() ? "started this frame" : "NOT started this frame");
}

void SelfTest(const std::string& cdKey)
{
	g_selfTest = cdKey;
	EnsureOut(cdKey);
	LOG(1, "[MusicShare] self test: getting %s ready\n", cdKey.c_str());
}

// Runs from Update once the blob is ready.
void SelfTestStep()
{
	if (g_selfTest.empty()) return;
	std::shared_ptr<Out> out = EnsureOut(g_selfTest);
	if (!out) { g_selfTest.clear(); return; }
	if (out->state == 0) return;
	const std::string key = g_selfTest;
	g_selfTest.clear();
	if (out->state != 1) { LOG(1, "[MusicShare] self test: could not make %s ready\n", key.c_str()); return; }
	int refused = 0, tried = 0;
	auto expectRefused = [&](const char* what, std::vector<uint8_t> blob) {
		++tried;
		BlobHeader h;
		std::string why;
		if (!Validate(blob, h, why)) { ++refused; LOG(1, "[MusicShare] self test: %s refused (%s)\n", what, why.c_str()); }
		else LOG(1, "[MusicShare] self test: %s WAS ACCEPTED\n", what);
	};
	std::vector<uint8_t> b = out->blob;
	{ std::vector<uint8_t> x = b; x[0] ^= 0xFF; expectRefused("wrong magic", x); }
	{ std::vector<uint8_t> x = b; x.pop_back(); expectRefused("one byte short", x); }
	{ std::vector<uint8_t> x = b; x.push_back(0); expectRefused("one byte extra", x); }
	{ std::vector<uint8_t> x = b; ((BlobHeader*)x.data())->rate = 12345; expectRefused("odd sample rate", x); }
	{ std::vector<uint8_t> x = b; ((BlobHeader*)x.data())->audioBytes += 512; expectRefused("audio size lie", x); }
	{ std::vector<uint8_t> x = b; ((BlobHeader*)x.data())->durationSamples *= 4; expectRefused("length lie", x); }
	{ std::vector<uint8_t> x = b; ((BlobHeader*)x.data())->artW = 4096; expectRefused("picture size lie", x); }
	if (((const BlobHeader*)b.data())->artW != 0)
	{
		std::vector<uint8_t> x = b;
		*(uint32_t*)(x.data() + sizeof(BlobHeader) + ((const BlobHeader*)b.data())->audioBytes) += 1;
		expectRefused("picture length lie", x);
	}
	{ std::vector<uint8_t> x = b; ((BlobHeader*)x.data())->channels = 7; expectRefused("7 channels", x); }
	// A copy with every ADPCM block header broken and a hostile title: accepted, but repaired.
	{
		std::vector<uint8_t> x = b;
		BlobHeader* h = (BlobHeader*)x.data();
		memcpy(h->title, "evil\r\n%s%n|..\\..\\x.exe\x01", 24);
		for (size_t o = sizeof(BlobHeader); o + 512 <= sizeof(BlobHeader) + h->audioBytes; o += 512) { x[o] = 0xFF; x[o + 1] = 0x80; x[o + 2] = 0; x[o + 3] = 0x80; }
		BlobHeader v;
		std::string why;
		const bool ok = Validate(x, v, why);
		bool repaired = ok;
		for (size_t o = sizeof(BlobHeader); ok && o + 512 <= sizeof(BlobHeader) + v.audioBytes; o += 512)
			repaired = repaired && x[o] < 7 && x[o + 1] < 7 && *(int16_t*)&x[o + 2] >= 16 && *(int16_t*)&x[o + 4] >= 16;
		LOG(1, "[MusicShare] self test: broken block headers %s, title became \"%s\"\n", repaired ? "repaired" : "NOT REPAIRED", v.title);
	}
	// The real thing: the song arrives in pieces as if from another player (~90 KB/s), starts
	// playing while it arrives, and is checked and stored when the last piece is in.
	Hash h2;
	Sha256(b.data(), b.size(), h2);
	LOG(1, "[MusicShare] self test: %d of %d damaged copies refused; now streaming it in (%u KB)\n", refused, tried, (unsigned)(b.size() / 1024));
	g_in = Incoming();
	g_in.active = true;
	g_in.gen = ++g_inGenNext;
	g_in.from = 0;
	g_in.hash = h2;
	g_in.size = (uint32_t)b.size();
	g_in.title = out->title;
	g_in.forPlay = true;
	g_in.lastFrame = g_frame;
	g_in.askedMs = NowMs();
	g_in.data->assign(b.size(), 0);
	{
		BlobHeader bh;
		memcpy(&bh, b.data(), sizeof(bh));
		g_selfJoinAt = bh.rate ? 0.3 * bh.durationSamples / bh.rate : -1.0;
	}
	g_selfFeedAt = 0;
	g_selfFeed = std::make_shared<std::vector<uint8_t>>(std::move(b));
}
}

namespace MusicShare
{
float SharerExtraDb(const std::string& hash)
{
	auto it = g_sharerExtraDb.find(hash);
	return it == g_sharerExtraDb.end() ? 0.0f : it->second;
}

bool OverlayPlaying(OverlayNow& out)
{
	out = OverlayNow();
	if (!g_ovActive || !GetMusicManager().IsInMatch()) return false;
	for (int f = 0; f < kOvSlots; ++f)
	{
		const OvSlot& o = g_ov[f];
		if (o.writer < 0 || o.writer > 1 || !o.playing || !o.buf || !JukeboxPlayer::SlotBankUses(5, o.buf, o.bufSize)) continue;
		const OvSource& src = o.src[o.writer];
		out.side = o.writer;
		out.title = src.title;
		if (!src.localKey.empty())
			out.key = src.localKey;
		else
		{
			const std::string hex = Hex(src.hash.data());
			if (JukeboxLibrary::FindCd("shared:" + hex)) out.key = "shared:" + hex;
			auto fe = g_ovFetch.find(hex);
			if (fe != g_ovFetch.end() && fe->second.headerOk) out.title = fe->second.title;
			auto peer = g_peers.find(src.from);
			if (peer != g_peers.end()) out.fromName = peer->second.name;
		}
		const uint8_t* audio = nullptr;
		size_t have = 0;
		uint32_t total = 0;
		OvAudio(src, audio, have, total);
		out.length = total ? (double)(total / kOvBlock) * kOvSpb / kShareRate : 0.0;
		return true;
	}
	return false;
}
}
