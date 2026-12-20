#pragma once

// The hats on the characters: a hat per sprite (its skeleton, Placement), its pixel art (Bitmap,
// Rasterize) and which head piece is drawn (Style). That part ships: the in-game hats
// (Game/HatRenderer, Game/HatPlacements) draw with it. The editor's side - the per-character file
// the placements are edited in (BBCF_IM\HatPlacements\<tag>.txt), its history, the head anchors -
// is developer builds only (BBCF_DEV_TOOLS). Cosmetic and local: nothing here is sent anywhere or
// written into the game's files.

#include <map>
#include <set>
#include <string>
#include <vector>

namespace Hat
{
	struct Vec
	{
		float x = 0.0f, y = 0.0f;
		Vec() = default;
		Vec(float x_, float y_) : x(x_), y(y_) {}
		Vec operator+(const Vec& o) const { return Vec(x + o.x, y + o.y); }
		Vec operator-(const Vec& o) const { return Vec(x - o.x, y - o.y); }
		Vec operator*(float s) const { return Vec(x * s, y * s); }
	};

	// The hat's skeleton, in sprite space (pixels, y down, origin the entity's position, the
	// sprite as stored: facing left). The brim runs from brimL to brimR through `curve`; the
	// body rises from the brim and bends over to the tip, where the pompom is.
	struct Placement
	{
		Vec brimL, brimR, curve, tip;
		bool operator==(const Placement& o) const;
		bool operator!=(const Placement& o) const { return !(*this == o); }
	};

	enum Status : unsigned char
	{
		Status_Untouched,   // no hat yet
		Status_Suggested,   // placed from the head anchor, not looked at yet
		Status_Done,        // accepted (or edited)
		Status_Hidden,      // looked at: no visible head, no hat
		Status_Auto,        // placed by "Propagate" from the done ones (HatAuto), not reviewed yet
	};

	struct Entry
	{
		Status status = Status_Untouched;
		bool hasPoints = false;
		Placement p;
		float confidence = 0.0f;   // Status_Auto: how sure the propagation was (0..1)
		// The hat was placed by the computer (Propagate / Learn, or the head-anchor suggestion) and
		// nobody has moved it since: "AI" in the editor, also once accepted. Saved as a trailing
		// "ai" on done lines (older builds read those as plain done).
		bool ai = false;
		bool operator==(const Entry& o) const
		{
			return status == o.status && hasPoints == o.hasPoints && (!hasPoints || p == o.p) && confidence == o.confidence && ai == o.ai;
		}
		bool operator!=(const Entry& o) const { return !(*this == o); }
		bool Drawn() const { return hasPoints && (status == Status_Done || status == Status_Suggested || status == Status_Auto); }
	};

	// The hat as pixel art at the sprite's own pixel size: pixel (i, j) covers sprite space
	// [x0 + i, x0 + i + 1) x [y0 + j, y0 + j + 1). Colours are ImU32 (0 = empty).
	struct Bitmap
	{
		int x0 = 0, y0 = 0, w = 0, h = 0;
		std::vector<unsigned int> px;
		unsigned int At(int sx, int sy) const;   // sprite-space pixel, 0 outside
	};
	// The head piece the skeleton is drawn as: the Santa hat, or one of the mod's other seasonal
	// pieces (src/Overlay/Seasonal), fitted to the same brim and tip.
	enum Style : unsigned char { Style_Santa, Style_Party, Style_Bunny, Style_Witch, Style_Count };
	const char* StyleName(Style style);
	void Rasterize(const Placement& p, Bitmap& out, Style style);
	void RasterizeSanta(const Placement& p, Bitmap& out);
	inline void Rasterize(const Placement& p, Bitmap& out) { RasterizeSanta(p, out); }
	// What the editor and the in-game hats draw (HatModel.cpp; not in the harness build).
	// StyleChoice() 0 follows the mod's seasonal look the way its windows' head pieces do
	// (Seasonal::Current: Easter bunny ears, BBCF anniversary party hat, Halloween witch hat,
	// Christmas, New Year and no look the Santa hat); 1 + Style draws that one everywhere.
	int& StyleChoice();
	Style ActiveStyle();
	Style ActiveStyleFor(int choice);   // what that choice draws (0: the seasonal look's)
	// The body's outline (brim, then up one side to the tip and back down the other), for
	// drawing a hat small without its pixels (the frame strip).
	void Outline(const Placement& p, std::vector<Vec>& out);

	// Moves, turns and scales the whole hat.
	Placement Moved(const Placement& p, Vec by);
	Placement Rotated(const Placement& p, Vec around, float radians);
	Placement Scaled(const Placement& p, Vec around, float factor);

	// A hat sitting on a head whose face (glasses/eyes) is at faceX/faceY and whose top is at
	// topY (sprite space).
	Placement OnHead(float faceX, float faceY, float topY);

#ifdef BBCF_DEV_TOOLS
	// ---- the editor's side (developer builds) -----------------------------------------------------

	// The head anchor tools/hat/make_hat_anchors.py found for the sprite, if any.
	bool Anchor(const std::string& tag, const std::string& sprite, float* faceX, float* faceY, float* topY);
	bool HasAnchors(const std::string& tag);

	// One thing that happened to one sprite (BBCF_IM\HatPlacements\<tag>.history, append-only): what
	// did it ("drag:tip", "accept", "learn@<time>", "undo:wrong", "body+"...) and the entry before and
	// after. A mark ("body+", "nolearn-") changes no entry: before and after are the same.
	struct HistoryEvent
	{
		long long ms = 0;   // Unix time, milliseconds
		std::string what;
		Entry before, after;
	};
	const char* StatusWord(Status s);

	// One character's placements: the file's entries, with a suggestion for every sprite the
	// file does not mention and the anchors cover.
	struct CharacterData
	{
		std::string tag;
		std::map<std::string, Entry> entries;
		// Hats the review marked wrong, per sprite ("wrong" lines; older builds skip them): what
		// Learn & re-place must not offer again, and its negatives.
		std::map<std::string, std::vector<Placement>> rejected;
		// Automatic hats the reviewer moved into place by hand (the entry holds the hat as moved):
		// near misses, which Learn & re-place reads as the correction's negatives. Saved as "wrong"
		// lines ending in "adj" (older builds read them as marked wrong, which they also were).
		std::map<std::string, std::vector<Placement>> adjusted;
		// The reviewer's steering marks for Learn & re-place (saved as "<sprite> body" / "<sprite>
		// nolearn" lines; older builds skip them). body: a head drawn at another size (Golden Tager,
		// close-up cut-ins), learned and propagated only among the sprites marked so (HatAuto::BodyPools).
		// noLearn: the sprite's hat stays as it is but teaches nothing (no keyframe, no example).
		std::set<std::string> body, noLearn;
		double activeSeconds = 0.0;   // time spent editing this character (idle time left out)
		unsigned long long changedAt = 0;   // GetTickCount64 of the last unsaved change, 0 = saved
		unsigned int version = 1;           // goes up with every change (Changed): what the editor caches by
		bool loadFailed = false;
		std::wstring path;
		// Every sprite's history, oldest first: read from the .history file in the background the
		// first time it is asked for (RequestHistory), with this session's events on top.
		std::map<std::string, std::vector<HistoryEvent>> history;
		int historyState = 0;          // 0 not read, 1 reading, 2 read
		std::string historyPending;    // lines not appended to the file yet
		struct HistoryLoad* historyLoad = nullptr;
		const Entry* Find(const std::string& sprite) const;
	};
	CharacterData& Data(const std::string& tag);   // read from disk the first time
	void Changed(CharacterData& d);                 // autosaved a moment later
	void SaveNow(CharacterData& d);
	void TickAutosave();                            // call once a frame (also writes the history)
	// Appends an event to the sprite's history (and the file, a moment later).
	void Record(CharacterData& d, const std::string& sprite, const std::string& what, const Entry& before, const Entry& after);
	void RequestHistory(CharacterData& d);
	long long NowMs();   // Unix time, milliseconds
	bool SavePending(const CharacterData& d);
#endif
}
