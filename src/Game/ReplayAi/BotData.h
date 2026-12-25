#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>

// On-disk data of a replay-trained bot (feature/replay-ai).
//
// A bot is one player (Steam ID) playing one character. Its folder,
// BBCF_IM\ReplayAI\Bots\<steamid>_<char>\, holds:
//   bot.ini      name, steamid, character, counts (rewritten after every replay)
//   replays.txt  database filenames already recorded, one per line (so a rebuild skips them)
//   actions.txt  "<hash hex>\t<action name>" for every action hash seen
//   frames.bin   one segment per recorded replay: BotSegmentHeader + deflated BotFrame[]
//
// Frames are the fight phase only (match phase 3), one per game tick, from the bot's point of
// view: "self" is the side the player was on in that replay, "opp" the other side.
class CharData;

namespace BotData
{
#pragma pack(push, 1)
	struct SideState
	{
		int32_t x, y;               // CharData position
		uint32_t action;            // FNV-1a of CharData::currentAction
		int16_t actionTime;         // CharData::actionTimeNoHitstop
		int16_t hitstun;
		int16_t blockstun;
		int16_t hitstop;
		int32_t hp;
		int32_t heat;
		int32_t barrier;
		int32_t overdrive;          // meter
		int16_t overdriveTime;      // frames left, 0 when not active
		uint8_t facingLeft;
		uint8_t flags;              // bit 0 airborne (y > 0); SideFlags: bits 1-2 how the last hit
		                            // on this character landed (0 normal, 1 a later hit of a move that
		                            // counter hit, 2 counter hit), bit 3 Fatal counter (lasts the combo).
		                            // Bits 4-5 rounds this side has won (the game's counter), bit 6 it is
		                            // on match point, bit 7 the game says its Astral Heat is available.
		                            // Bits 1-7 are 0 in recordings made before they existed.
	};
	static_assert(sizeof(SideState) == 40, "BotData::SideState layout");

	struct Frame
	{
		uint16_t round;             // 1-based
		uint16_t frame;             // replay frame within the round
		uint16_t selfInput;         // battle word: numpad digit | 0x10 A | 0x20 B | 0x40 C | 0x80 D
		uint16_t oppInput;
		SideState self;
		SideState opp;
	};
	static_assert(sizeof(Frame) == 88, "BotData::Frame layout");

	// Version 2 adds this to every frame: what else is on screen and the clock. A helper is any
	// active non-player entity (projectile, puppet, trap, summoned object) rooted at one of
	// the players; the ones kept are those nearest the OTHER player, live hitboxes first.
	struct Helper
	{
		uint32_t action;            // FNV-1a of its current action, 0 = none
		int16_t x, y;               // position / 100
		uint8_t flags;              // bit 0 hitbox live, bit 1 facing left
	};
	static_assert(sizeof(Helper) == 9, "BotData::Helper layout");
	constexpr int kSelfHelpers = 2, kOppHelpers = 3;

	struct FrameExt
	{
		int16_t timer;              // round clock as the game stores it
		uint8_t selfHelperCount;    // all active helpers of each side (may exceed what is kept)
		uint8_t oppHelperCount;
		Helper self[kSelfHelpers];
		Helper opp[kOppHelpers];
	};
	static_assert(sizeof(FrameExt) == 49, "BotData::FrameExt layout");

	// Version 3 adds this to every frame: each character's own mechanics, read the same way for
	// every character (the Ghost Bots development notes "Character mechanics"). The game keeps them in three
	// places on the player object: up to 5 "unique gauges" (what the HUD draws next to the heat
	// bar: curse, gravitons, magatama, wolf, doll, stocks...), 8 script variables shared with
	// the character's own objects (modes, stocks, installs) and 8 that survive a change of move.
	// Which of them mean something differs per character; the bot finds out from the recordings.
	constexpr int kMechGauges = 5, kMechRoot = 8, kMechKeep = 8;
	constexpr int kMechPerSide = kMechGauges + kMechRoot + kMechKeep;   // 21
	constexpr int kMechColumns = kMechPerSide * 2;                      // the player's, then the opponent's
	struct FrameMech
	{
		// Per side: gauge value * 1000 / max (0 when the gauge is not in use), then the two
		// variable blocks, each value clamped to 16 bits.
		int16_t value[kMechColumns];
	};
	static_assert(sizeof(FrameMech) == 84, "BotData::FrameMech layout");

	// Version 5 adds this to every frame: the objects each side has on screen, tracked from the
	// frame they appeared (the Ghost Bots development notes "Characters' objects"). The helpers of version 2 are
	// re-chosen every frame by distance, so a puppet or a trap lost its place to whatever flew
	// nearer (Carl's Nirvana to a spark), and nothing said how long ago it was set. Here an
	// object that can be hit or has lasted longer than an effect does (a puppet, a summon, a set
	// trap) comes first, then the rest; oldest first within each, so an
	// object keeps its slot for as long as it lives. Pure visual effects are not tracked at all
	// (BotEffects.h).
	struct Obj
	{
		uint32_t action;            // FNV-1a of its current action, 0 = no object in this slot
		int16_t x, y;               // position / 100, in whole pixels (multiples of 10)
		uint16_t age;               // frames since it appeared (capped)
		uint8_t hp;                 // life * 255 / its most life seen; 0 for objects with the generic 10000 (all but puppets)
		uint8_t flags;              // ObjFlags
	};
	static_assert(sizeof(Obj) == 12, "BotData::Obj layout");
	enum ObjFlags : uint8_t { Obj_Hitbox = 1, Obj_Hurtbox = 2, Obj_FacingLeft = 4 };
	constexpr int kObjects = 4;   // per side, in the format
	// ... of which the tracker fills this many (the rest stay empty, which costs nothing packed).
	// Measured on Kokonoe recordings (2026-11-18): 4 slots made a recording 23% bigger, 2 slots
	// 12%, 1 slot 8%; the case search reads slot 0 only, and the network gained nothing
	// measurable from the objects at all.
	// How many objects each character's side keeps (version 8: FrameObj's 4 slots, then FrameObjMore's
	// 4): measured on 20 replays of every character (2026-11-20, ObjectTracker::Count): the fewest k
	// with more than k objects out in under 1% of that character's frames. Ragna 1 (Dead Spike),
	// Arakune 5 (his bugs), Rachel / Kokonoe / Tager / Taokaka 8, most characters 1-2.
	constexpr int kObjectsMax = 8;
	int ObjectSlots(int charIndex);
	// Recordings before version 8 kept 2 (version 7: 4): a bot's live tracking keeps what its
	// recordings did (the network learned from them).
	constexpr int kObjectsKeptOld = 2;
	constexpr int kLastingObject = 60;   // frames: an object out longer than this is not an effect (ObjectTracker)
	struct FrameObj
	{
		Obj self[kObjects];
		Obj opp[kObjects];
	};
	static_assert(sizeof(FrameObj) == 96, "BotData::FrameObj layout");
	// Version 8 adds this to every frame: object slots 5-8 of each side (ObjectSlots).
	struct FrameObjMore
	{
		Obj self[kObjects];
		Obj opp[kObjects];
	};
	static_assert(sizeof(FrameObjMore) == 96, "BotData::FrameObjMore layout");

	// Version 6 adds this to every frame: the combo each side is taking, as the game keeps it on
	// the character being hit (CharData+0x5770..): frames into the combo (the game shortens
	// hitstun at combo-time thresholds, which is why a late link drops), the damage scaling so far
	// (percent) and the hits.
	// self*: the combo the player is taking; opp*: the one the opponent is taking.
#pragma pack(push, 1)
	struct FrameComboPacked { int16_t selfTime, selfProration; uint8_t selfHits; int16_t oppTime, oppProration; uint8_t oppHits; };
#pragma pack(pop)
	static_assert(sizeof(FrameComboPacked) == 10, "BotData::FrameComboPacked layout");
	void CaptureCombo(FrameComboPacked& out, const ::CharData* selfChar, const ::CharData* oppChar);

	// Version 7 adds this to every frame: what other characters' moves leave on each player, kept on
	// the victim's own player object and so in neither side's mechanics (2026-11-20, read in the
	// decompile: no character script writes the opponent's variables), and the third block of script
	// variables (51-58), which several characters use in their moves. Per side, the player's then
	// the opponent's, each clamped to 16 bits:
	//   0 Tager's magnetism (+0x2178: 0..960, rises on his hits, falls 1 a frame, every other frame in hitstun)
	//   1 pull/push timer (+0x2190: Rachel's wind, Kokonoe's graviton), 2-3 its x and y (+0x2188/+0x218C, / 100)
	//   4 poison timer (+0x2180), 5 poison damage per 60 frames (+0x2184)
	//   6 flags: 1 cursed by Arakune (+0x15C bit 0x200), 2 in a slow field (Nu, Lambda: bit 0x40),
	//     4 frozen (+0x225C bit 2)
	//   7 that side's objects on screen (effects left out, ObjectTracker::Count), however many are
	//     kept in FrameObj; 8-15 script variables 51-58 (+0x180..+0x19C)
	//   16-18 the raw value / 100 of unique gauges 0-2: FrameMech scales a gauge by its maximum and
	//     reads 0 when it has none, which is how timers like Azrael's weak points (set to 100000) and
	//     Jubei's mark are kept; 19 spare
	constexpr int kVictimPerSide = 20;
	struct FrameVictim
	{
		int16_t value[kVictimPerSide * 2];
	};
	static_assert(sizeof(FrameVictim) == 80, "BotData::FrameVictim layout");
	void CaptureVictim(FrameVictim& out, const ::CharData* selfChar, const ::CharData* oppChar);

	// An object that is only a visual effect (BotEffects.h, from the object census): not tracked.
	bool IsEffect(uint32_t actionHash);

	// Keeps each object's identity and age from one frame to the next: one per recording, and one
	// per bot in a live fight, called once per game tick (the ages must count the same way).
	class ObjectTracker
	{
	public:
		void Reset();
		// keepOld: the slots each side keeps, or 0 for ObjectSlots(its character); `more` gets slots 5-8.
		void Capture(FrameObj& out, const ::CharData* selfChar, const ::CharData* oppChar,
			std::unordered_map<uint32_t, std::string>* names = nullptr, FrameObjMore* more = nullptr, int keep = 0);
		// Objects each side had on screen at the last Capture (effects left out), before only
		// the kept ones got a slot: FrameVictim value 7.
		int Count(int side) const { return m_lastCount[side & 1]; }
	private:
		int m_lastCount[2] = {};
		struct Seen { const void* entity; int first, last, maxHp; bool puppet; };
		Seen m_seen[96] = {};
		int m_count = 0;
		int m_tick = 0;
	};

	struct SegmentHeader
	{
		uint32_t magic;             // 'BAIS'
		uint16_t version;           // 1 = Frame[]; 2 = Frame[] then FrameExt[]; 3 = ... then FrameMech[] (one deflate stream);
		                            // 4 = the same three arrays, each stored by columns (PackColumns);
		                            // 5 = ... then FrameObj[], the same way; 6 = ... then FrameComboPacked[]
		uint8_t selfSide;           // 0 = the player was P1 in the replay, 1 = P2
		uint8_t oppChar;
		uint32_t frameCount;
		uint32_t compressedSize;    // bytes of deflate data after this header
		int8_t winner;              // 0 self won, 1 opp won, -1 unknown
		uint8_t colour;             // the player's colour in that match + 1 (0 = not recorded)
		uint8_t pad[2];             // pad[0] = 1: `colour` came from the replay file (before 2026-11-14 it was always the first colour)
		                            // pad[1] = the recorded side's character + 1 (0 = not said: a bot's own character)
		char filename[32];          // database id, NUL padded
	};
	static_assert(sizeof(SegmentHeader) == 52, "BotData::SegmentHeader layout");
#pragma pack(pop)

	constexpr uint32_t kSegmentMagic = 0x53494142; // "BAIS"
	// filename[31] (always NUL in a real recording): 1 = a test replay of a bot cut down from a
	// bigger one for an experiment (replayai_subset.py). Held out whenever a test runs,
	// never trained on.
	constexpr char kTestOnlyMark = 1;
	// filename[31] = 2: a recording of another player of the same character, added to a bot with
	// few replays of its own (replayai_subset.py). Played from at a cost (BotRuntime's
	// "foreign" weight), never counted as the player's own.
	constexpr char kForeignMark = 2;
	// filename[31] = 3: the player's own recorded inputs replayed from a shifted start (BotEval's
	// "augment" plans, replayai_augment.py): situations the bot drifts into in a live fight,
	// with what his inputs did there. Trained on and searched like his own; never a test replay.
	constexpr char kAugmentMark = 3;
	constexpr int kAugmentVariant = 59;   // the bot variant augmented windows are recorded into first
	constexpr int kSelfVariant = 58;      // the bot variant its own test windows are recorded into (BotEval "set record 1")
	constexpr uint16_t kSegmentVersion = 8;

	// Version 4 layout of an array of fixed-size records: instead of record after record, byte 0
	// of every record, then byte 1 of every record, and so on, each byte as the difference from
	// the same byte of the record before. A fight changes little from one frame to the next, so
	// most of that is zeroes and deflate packs it 3.6 times smaller than the records themselves
	// (measured on 60 replays: 155 KB -> 43 KB each). Nothing is lost.
	inline void PackColumns(const unsigned char* rows, size_t count, size_t width, unsigned char* out)
	{
		for (size_t c = 0; c < width; ++c)
		{
			unsigned char before = 0;
			for (size_t i = 0; i < count; ++i)
			{
				const unsigned char v = rows[i * width + c];
				out[c * count + i] = (unsigned char)(v - before);
				before = v;
			}
		}
	}
	inline void UnpackColumns(const unsigned char* in, size_t count, size_t width, unsigned char* rows)
	{
		for (size_t c = 0; c < width; ++c)
		{
			unsigned char v = 0;
			for (size_t i = 0; i < count; ++i)
			{
				v = (unsigned char)(v + in[c * count + i]);
				rows[i * width + c] = v;
			}
		}
	}

	inline uint32_t HashAction(const char* name, size_t maxLen = 32)
	{
		uint32_t h = 2166136261u;
		for (size_t i = 0; i < maxLen && name[i]; ++i)
		{
			h ^= (uint8_t)name[i];
			h *= 16777619u;
		}
		return h;
	}

	// Fills a FrameMech from the live game (player gauges root+0x200FC + n*0x24: kind +0, max
	// +0xC, value +0x10; script variables 4-11 at root+0x1E9C0, 59-66 at +0x1A0).
	void CaptureMech(FrameMech& mech, const ::CharData* selfChar, const ::CharData* oppChar);

	// mech.bin in the bot folder: the range each mechanics column has had over the bot's recordings
	// (a column whose low equals its high never changed: not a mechanic of this matchup).
	struct MechRange
	{
		uint32_t magic = 0x4843454D;   // "MECH"
		int16_t low[kMechColumns];
		int16_t high[kMechColumns];
		MechRange()
		{
			for (int c = 0; c < kMechColumns; ++c)
			{
				low[c] = 32767;
				high[c] = -32768;
			}
		}
	};
	bool LoadMechRange(const std::wstring& botFolder, MechRange& range);

	// BBCF_IM\ReplayAI\Bots\<steamid>_<char>
	// A player can have several bots of one character (their 2022 self and their 2024 self).
	// Everywhere a bot is named by (steamId, character), the Steam ID carries which of them in
	// its top bits, which no real Steam ID uses: a "bot key". Bot 0 of a player is the plain
	// Steam ID, so every bot made before this works unchanged. Use RealSteam for anything
	// that is about the player (the database, names shown).
	constexpr int kVariantShift = 58;
	constexpr int kMaxVariants = 60;
	inline uint64_t BotKey(uint64_t steamId, int variant) { return (steamId & ((1ull << kVariantShift) - 1)) | ((uint64_t)variant << kVariantShift); }
	inline uint64_t RealSteam(uint64_t key) { return key & ((1ull << kVariantShift) - 1); }
	inline int VariantOf(uint64_t key) { return (int)(key >> kVariantShift); }

	// The pool: recordings of any replay, kept once for both of its players, that a base model
	// of each character is trained from (replayai_pool.py). It is "the bot" of a Steam ID
	// no player has, split over 16 folders by the first hex digit of the replay's id
	// (BBCF_IM\ReplayAI\Pool\0 .. f) so that no file grows past a few GB; where a bot is named
	// by (steamId, character) the character is that folder's number. A pool recording is taken
	// from P1's side (selfSide 0) and its header says who P1 played (SegmentHeader::pad[1]).
	constexpr uint64_t kPoolSteam = 1;
	inline bool IsPool(uint64_t steamId) { return steamId == kPoolSteam; }
	inline int PoolShard(const std::string& filename)
	{
		const char c = filename.empty() ? '0' : filename[0];
		return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : 0;
	}

	// A bot made from a replay search (BotList): one side of every replay the search found,
	// whoever played it. Its key is a number no Steam ID uses (1000 and up); its folder holds
	// list.txt, what to record.
	constexpr uint64_t kListBase = 1000, kListEnd = 1000000;
	inline bool IsList(uint64_t key) { return (key & ((1ull << kVariantShift) - 1)) >= kListBase && (key & ((1ull << kVariantShift) - 1)) < kListEnd; }

	// "<steam>_<char>" for a player's first bot, "<steam>_<char>_v<n>" for the others.
	std::wstring BotFolder(uint64_t steamId, int character);
	// The bot's name from its bot.ini, as UTF-8. The recorder writes bot.ini as UTF-8 without a BOM, which
	// GetPrivateProfileStringW reads as the ANSI code page: a Japanese name came back as mojibake, and every
	// "Record again" wrote that back, growing it (SSR... 30 bytes -> 284 after three) until the 160-byte status
	// line overflowed and sprintf_s aborted the game (2026-12-02).
	std::string BotIniName(const std::wstring& botFolder, const char* fallback = "");

	// The colour slot (0..23) a side played in a database replay, from the replay file in the
	// cache: the file header has it at 0x3BC for P1 and 0x428 for P2 (found by comparing a
	// player's files, 2026-11-14: 151 of 151 P1 files of a player who always picks colour 06
	// had 5 there). -1 when the file is not in the cache. The replay theater loads every
	// character in its first colour, so the live player block cannot say.
	int ReplayColour(const char* filename, int side);
	// The match date in a cached replay file (year*10000 + month*100 + day), 0 when unknown.
	int ReplayDate(const char* filename);
	// Dates every replay of a bot's frames.bin missing from its dates.tsv, from the replay files on
	// this PC, and adds them to dates.tsv. The load dates only the replays it reads in, and a build's
	// tests hold a fifth of them out: an export right after a build carried the dates of the rest
	// only. Returns how many replays stay undated (their replay file is not here).
	int FillReplayDates(const std::wstring& botFolder);

	// The versions a bot was made with: the oldest recording version in its frames.bin
	// (against kSegmentVersion) and its network's model version in model.bin (against
	// kModelVersion, what replayai_train.py writes now); 0 = none. A bot below either is
	// outdated: "Retrain and rescore" records it again and trains it with what this build has.
	constexpr int kModelVersion = 6;
	// Reads every segment header of frames.bin: thousands of seeks on a big bot, tens of
	// seconds on a cold hard drive. Never on the game thread: RecordingVersion is what bot.ini
	// says (the recorder writes it, the bot list fills it in on a worker thread), 0 = not there.
	int OldestRecordingVersion(const std::wstring& botFolder);
	int RecordingVersion(const std::wstring& botFolder);
	// Every segment header of a frames.bin in order, read 8 MB at a time: a header and a
	// seek past each segment (a 52-byte read every ~70 KB) cost a hard-drive seek each - 21 s
	// for a 2,214-replay bot cold, 71 s for nine bots (2026-11-22). Stops when `fn` says false.
	void ForEachSegment(const std::wstring& framesPath, const std::function<bool(const SegmentHeader&)>& fn);
	int ModelVersion(const std::wstring& botFolder);
	// frames.bin grows a replay at a time, so on a hard drive it ends up in thousands of pieces
	// (Jaogetsu: 4,147 for 149 MB - 40.6 s to read cold, 2.4 s once in one piece, 2026-11-23;
	// loading him took 192 s). In `minExtents` pieces or more it is copied whole, its size set
	// first so it lands in one run of free space, and swapped in with the same file times.
	// Background I/O only. False: not needed, in use, or it changed meanwhile.
	bool DefragmentRecordings(const std::wstring& botFolder, int minExtents = 64);

	// custom.ini in the bot's folder: what the user chose for this bot (Title, DateFrom, DateTo).
	// Its own file because bot.ini is rewritten from the recordings after every replay.
	std::wstring ReadCustom(uint64_t steamId, int character, const wchar_t* key);
	void WriteCustom(uint64_t steamId, int character, const wchar_t* key, const std::wstring& value);

	// SideState::flags of a live character. The hit bits are the game's own: CharData+0x98C is
	// written by the hit resolution (0x578900) for every hit on the character, +0x260 bit 0x400
	// is the Fatal counter state. The score is the match state's (BattleScene+0x62B80 wins
	// needed, +0x62B88 + side*4 wins), and "Astral available" is the game's own test
	// (FUN_005C2400: fight phase, match point, opponent under 35% life, 100 heat).
	uint8_t SideFlags(const ::CharData* c);
	inline bool CounterHit(uint8_t flags) { return ((flags >> 1) & 3) == 2; }
	inline bool FatalCounter(uint8_t flags) { return (flags & 8) != 0; }
	inline int RoundsWon(uint8_t flags) { return (flags >> 4) & 3; }
	inline bool MatchPoint(uint8_t flags) { return (flags & 0x40) != 0; }
	inline bool AstralReady(uint8_t flags) { return (flags & 0x80) != 0; }

	// Fills a FrameExt from the live game: the clock and both sides' nearest active helpers.
	// `names`, when given, collects the action name of every helper hash it sees.
	void CaptureExt(FrameExt& ext, const ::CharData* selfChar, const ::CharData* oppChar,
		std::unordered_map<uint32_t, std::string>* names = nullptr);
}
