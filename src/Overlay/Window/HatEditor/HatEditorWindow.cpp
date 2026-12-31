#include "HatEditorWindow.h"

#ifdef BBCF_DEV_TOOLS
#include "HatAuto.h"
#include "HatModel.h"
#include "HatSprites.h"

#include "Core/BackgroundIo.h"

#include "Core/HotkeyManager.h"
#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "D3D9EXWrapper/ScreenScaling.h"
#include "Game/CharData.h"
#include "Game/HatRenderer.h"
#include "Game/characters.h"
#include "Game/gamestates.h"
#include "Network/TestLink.h"
#include "Overlay/TestUi.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/WindowContainer/WindowType.h"
#include "Overlay/WindowManager.h"
#include "Palette/PaletteThumbnails.h"

#include <imgui.h>
#include <d3dx9.h>
#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <deque>
#include <cmath>
#include <map>
#include <memory>
#include <set>
#include <thread>
#include <unordered_map>

namespace
{
	using Hat::Vec;
	using Hat::Placement;
	using Hat::Entry;

	// The characters' archive tags, in CharIndex order (Palette/NativePalettes.cpp).
	const char* const kCharTags[] = {
		"rg", "jn", "no", "rc", "tk", "tg", "lc", "ar", "bn", "ca", "ha", "ny",
		"tb", "hz", "mu", "mk", "vh", "pt", "rl", "iz", "am", "bl", "az", "kg",
		"kk", "tm", "ce", "rm", "hb", "ph", "nt", "mi", "su", "es", "ma", "jb",
	};
	const int kCharCount = sizeof(kCharTags) / sizeof(kCharTags[0]);

	const ImU32 kColDone = IM_COL32(86, 200, 120, 255);
	const ImU32 kColSuggested = IM_COL32(236, 190, 64, 255);
	const ImU32 kColHidden = IM_COL32(128, 128, 140, 255);
	const ImU32 kColUntouched = IM_COL32(70, 72, 84, 255);
	const ImU32 kColAuto = IM_COL32(90, 160, 255, 255);
	const float kIdleSeconds = 30.0f;   // the timer stops this long after the last input

	ImU32 StatusColour(Hat::Status s)
	{
		switch (s)
		{
		case Hat::Status_Done: return kColDone;
		case Hat::Status_Suggested: return kColSuggested;
		case Hat::Status_Hidden: return kColHidden;
		case Hat::Status_Auto: return kColAuto;
		default: return kColUntouched;
		}
	}

	// One sprite's change. Besides its entry, a change can add or remove a hat in
	// CharacterData::rejected (marked wrong: `rejected` +1 / -1, the hat in `rej`) and turn a learner
	// mark on or off (`mark` 'b' body / 'n' don't learn). adjusted: an automatic hat moved by hand;
	// `before.p` is kept in CharacterData::adjusted (the learner's near-miss negative) while the change
	// stands. Undo and redo reverse all of it.
	struct Change
	{
		std::string sprite;
		Entry before, after;
		bool adjusted = false;
		int rejected = 0;
		Placement rej;
		char mark = 0;
		bool markOn = false;
		bool Empty() const { return before == after && !rejected && !mark; }
	};
	typedef std::vector<Change> Edit;
	// What did it, for the history and the recent list ("drag:tip", "page:accept", "learn@..."): one per edit.
	struct Step { Edit edit; std::string what; std::string tag; long long ms = 0; };

	void ReleaseReviewPins();    // the review grid's (below)
	void ReleaseReviewMarks();

	enum Drag { Drag_None, Drag_BrimL, Drag_BrimR, Drag_Curve, Drag_Tip, Drag_Rotate, Drag_Whole, Drag_Pan };

	struct State
	{
		int charIndex = 24;   // Kokonoe
		std::string current;  // sprite name
		bool previewInGame = false;
		bool usePivot = true; // the in-game transform turns the hat around the sprite's rotation pivot
		bool onion = true;
		bool skeleton = true;
		bool seeThrough = false;
		bool needsCheckOnly = false;
		char search[48] = {};
		std::set<std::string> collapsed;
		bool scrollListToCurrent = true;
		bool scrollStripToCurrent = true;
		bool frameView = true;   // centre the view on the hat next frame
		float zoom = 3.0f;
		Vec view;                // sprite-space point at the canvas centre
		bool playing = false;
		float playClock = 0.0f;
		int applyCount = 3;
		bool panning = false;    // the editor's view, right/middle drag
		Vec panStartView;
		ImVec2 panStartScreen;
		std::vector<Step> undo, redo;
		std::deque<Step> recent;   // this session's edits, undos and redos, newest last (the Recent list)
		// The history window: one sprite's events, and the session's recent edits.
		bool historyOpen = false;
		std::string historySprite;
		bool historyFollow = true;   // follows the sprite in the editor / the tile under the mouse
		// The actions menu (right-click on the canvas or a tile).
		std::string menuSprite;
		bool openMenu = false;
		double lastInput = -1000.0;
		double activeSinceSave = 0.0;
		std::string lastMessage;
		double messageTime = -100.0;
		// Review: a page of automatic hats at once.
		bool review = false;
		bool fixing = false;      // going through the hats marked wrong in the review (Enter: next one)
		// Touched on the page showing (adjusted, accepted, marked wrong or no head...): kept in their
		// places until the page turns, so a tile never jumps away under the mouse.
		std::set<std::string> reviewPinned;
		std::string gridSelected;       // the tile the keys act on when the mouse is on none (the last one hovered)
		bool confirmWrongPage = false;  // "Mark page wrong" asks first when the page has hats you worked on
		bool reviewWrongPage = false;   // TestLink hat.wrongpage
		bool wrongPageForce = false;    // TestLink "hat.wrongpage force": without asking
		int confirmOpenedFrame = 0;
		int reviewSkip = 0;       // pages skipped without accepting them
		float reviewCell = 150.0f;   // the grid's cell size (em): kReviewCellMin..Max, Ctrl+wheel
		int reviewAnchor = -1;       // after a zoom: the hat under the mouse, kept on the page
		float hatOpacity = 0.85f;    // the hats in the review grid and the strip (see the head through them)
		bool reviewAccept = false;   // TestLink hat.accept
		bool reviewNoHeads = false;  // TestLink hat.noheads
	} g;

	std::string Tag() { return kCharTags[(g.charIndex >= 0 && g.charIndex < kCharCount) ? g.charIndex : 24]; }

	void Message(const std::string& text)
	{
		g.lastMessage = text;
		g.messageTime = ImGui::GetTime();
	}

	// ---- edits -------------------------------------------------------------------------------

	Entry CurrentEntry(Hat::CharacterData& d, const std::string& sprite)
	{
		const Entry* e = d.Find(sprite);
		return e ? *e : Entry();
	}

	// An automatic hat (not reviewed yet, or accepted as it was) that a hand edit moved: what the
	// learner reads as a correction.
	bool IsAdjustment(const Entry& before, const Entry& after)
	{
		return before.ai && before.hasPoints && (before.status == Hat::Status_Auto || before.status == Hat::Status_Done) &&
			after.hasPoints && !after.ai && after.status == Hat::Status_Done && after.p != before.p;
	}

	void SetAdjusted(Hat::CharacterData& d, const Change& c, bool on)
	{
		if (!c.adjusted)
			return;
		std::vector<Placement>& v = d.adjusted[c.sprite];
		if (on)
			v.push_back(c.before.p);
		else
		{
			auto it = std::find(v.rbegin(), v.rend(), c.before.p);
			if (it != v.rend())
				v.erase(std::next(it).base());
			if (v.empty())
				d.adjusted.erase(c.sprite);
		}
	}

	// A change's effects besides its entry (marked wrong, the learner's marks, the near miss), done
	// (forward) or undone.
	void ApplySide(Hat::CharacterData& d, const Change& c, bool forward)
	{
		SetAdjusted(d, c, forward);
		if (c.rejected)
		{
			const bool add = (c.rejected > 0) == forward;
			std::vector<Placement>& v = d.rejected[c.sprite];
			if (add)
				v.push_back(c.rej);
			else
			{
				auto it = std::find(v.rbegin(), v.rend(), c.rej);
				if (it != v.rend())
					v.erase(std::next(it).base());
			}
			if (v.empty())
				d.rejected.erase(c.sprite);
		}
		if (c.mark)
		{
			std::set<std::string>& marks = c.mark == 'b' ? d.body : d.noLearn;
			if (c.markOn == forward)
				marks.insert(c.sprite);
			else
				marks.erase(c.sprite);
		}
	}

	// Each change into the sprite's history (and the file).
	void RecordStep(Hat::CharacterData& d, const Edit& edit, const std::string& what, bool forward)
	{
		for (const Change& c : edit)
		{
			std::string w = what;
			if (c.mark)
				w += c.mark == 'b' ? (c.markOn == forward ? "/body+" : "/body-") : (c.markOn == forward ? "/nolearn+" : "/nolearn-");
			if (c.rejected)
				w += (c.rejected > 0) == forward ? "/rejected+" : "/rejected-";
			Hat::Record(d, c.sprite, w, forward ? c.before : c.after, forward ? c.after : c.before);
		}
	}

	void AddRecent(const Step& s)
	{
		g.recent.push_back(s);
		while (g.recent.size() > 300)
			g.recent.pop_front();
	}

	void Commit(Hat::CharacterData& d, Edit edit, const std::string& what)
	{
		edit.erase(std::remove_if(edit.begin(), edit.end(), [](const Change& c) { return c.Empty(); }), edit.end());
		if (edit.empty())
			return;
		for (Change& c : edit)
		{
			c.adjusted = IsAdjustment(c.before, c.after);
			ApplySide(d, c, true);
			if (g.review)
				g.reviewPinned.insert(c.sprite);   // stays in its place on the page showing
		}
		Step s;
		s.edit = std::move(edit);
		s.what = what;
		s.tag = d.tag;
		s.ms = Hat::NowMs();
		RecordStep(d, s.edit, what, true);
		AddRecent(s);
		g.undo.push_back(std::move(s));
		if (g.undo.size() > 500)
			g.undo.erase(g.undo.begin());
		g.redo.clear();
		Hat::Changed(d);
	}

	// Sets a sprite's entry now and records it in `edit`.
	Change& Set(Hat::CharacterData& d, Edit& edit, const std::string& sprite, const Entry& e)
	{
		Change c;
		c.sprite = sprite;
		c.before = CurrentEntry(d, sprite);
		c.after = e;
		d.entries[sprite] = e;
		edit.push_back(c);
		return edit.back();
	}

	void SetOne(Hat::CharacterData& d, const std::string& sprite, const Entry& e, const std::string& what)
	{
		Edit edit;
		Set(d, edit, sprite, e);
		Commit(d, std::move(edit), what);
	}

	void UndoRedo(Hat::CharacterData& d, bool undo)
	{
		std::vector<Step>& from = undo ? g.undo : g.redo;
		std::vector<Step>& to = undo ? g.redo : g.undo;
		if (from.empty())
			return;
		Step s = std::move(from.back());
		from.pop_back();
		for (const Change& c : s.edit)
		{
			d.entries[c.sprite] = undo ? c.before : c.after;
			ApplySide(d, c, !undo);
			if (g.review)
				g.reviewPinned.insert(c.sprite);
		}
		const std::string what = (undo ? "undo:" : "redo:") + s.what;
		RecordStep(d, s.edit, what, !undo);
		Step r = s;
		r.what = what;
		r.ms = Hat::NowMs();
		if (undo)
			for (Change& c : r.edit)
			{
				// (in the recent list as what it did: the other way round)
				std::swap(c.before, c.after);
				c.rejected = -c.rejected;
				c.markOn = !c.markOn;
				c.adjusted = false;
			}
		AddRecent(r);
		if (!s.edit.empty() && !g.review)
		{
			g.current = s.edit.front().sprite;
			g.scrollListToCurrent = g.scrollStripToCurrent = true;
		}
		char msg[160];
		sprintf_s(msg, "%s %s (%d sprite%s)", undo ? "Undone:" : "Redone:", s.what.c_str(), (int)s.edit.size(), s.edit.size() == 1 ? "" : "s");
		to.push_back(std::move(s));
		Hat::Changed(d);
		Message(msg);
	}

	// Takes back one past edit (from the Recent list) whatever came after it: a new edit that puts each
	// sprite it changed back as it was before it (and undoes its marks).
	void Revert(Hat::CharacterData& d, const Step& s)
	{
		Edit edit;
		for (const Change& c : s.edit)
		{
			Change& n = Set(d, edit, c.sprite, c.before);
			if (c.rejected)
			{
				// Only a hat still in the list can be taken out of it.
				auto it = d.rejected.find(c.sprite);
				const bool there = it != d.rejected.end() && std::find(it->second.begin(), it->second.end(), c.rej) != it->second.end();
				if (c.rejected < 0 || there)
				{
					n.rejected = -c.rejected;
					n.rej = c.rej;
				}
			}
			if (c.mark)
			{
				const std::set<std::string>& marks = c.mark == 'b' ? d.body : d.noLearn;
				if ((marks.count(c.sprite) != 0) == c.markOn)
				{
					n.mark = c.mark;
					n.markOn = !c.markOn;
				}
			}
		}
		Commit(d, std::move(edit), "revert:" + s.what);
		Message("Reverted: " + s.what);
	}

	// ---- suggestions ---------------------------------------------------------------------------

	bool Suggest(const HatSprites::Sprite& s, Placement* out)
	{
		float fx, fy, top;
		if (Hat::Anchor(Tag(), s.name, &fx, &fy, &top))
		{
			*out = Hat::OnHead(fx, fy, top);
			return true;
		}
		if (s.hasHead)
		{
			*out = Hat::OnHead(s.headX - 8.0f, s.headTop + 60.0f, s.headTop);
			return true;
		}
		return false;
	}

	Placement DefaultAt(Vec curve)
	{
		Placement p = Hat::OnHead(0.0f, 60.0f, 0.0f);
		return Hat::Moved(p, curve - p.curve);
	}

	// ---- textures ------------------------------------------------------------------------------

	ImTextureID SpriteTexture(const HatSprites::Character& c, const HatSprites::Sprite& s)
	{
		const std::string key = "hated_" + c.tag + "_" + s.name;
		if (ImTextureID t = PaletteThumbnails::FindCached(key))
			return t;
		std::vector<unsigned char> idx;
		HatSprites::Decode(s, idx);
		std::vector<unsigned int> px(idx.size());
		for (size_t i = 0; i < idx.size(); ++i)
			px[i] = c.palette[idx[i]];
		return PaletteThumbnails::GetFromPixels(key, px.data(), s.w, s.h);
	}

	// The hat's pixels, axis-aligned (the editor): a rectangle per run of one colour in a row.
	void DrawBitmap(ImDrawList* dl, const Hat::Bitmap& b, ImVec2 topLeft, float scale, float alpha)
	{
		for (int j = 0; j < b.h; ++j)
		{
			int i = 0;
			while (i < b.w)
			{
				const unsigned int c = b.px[(size_t)j * b.w + i];
				int e = i + 1;
				while (e < b.w && b.px[(size_t)j * b.w + e] == c)
					++e;
				if (c)
				{
					const unsigned int a = (unsigned int)(((c >> IM_COL32_A_SHIFT) & 0xFF) * alpha);
					const unsigned int col = (c & ~IM_COL32_A_MASK) | (a << IM_COL32_A_SHIFT);
					dl->AddRectFilled(ImVec2(topLeft.x + i * scale, topLeft.y + j * scale),
						ImVec2(topLeft.x + e * scale, topLeft.y + (j + 1) * scale), col);
				}
				i = e;
			}
		}
	}

	std::string FormatTime(double seconds)
	{
		const int s = (int)seconds;
		char buf[32];
		if (s >= 3600)
			sprintf_s(buf, "%d:%02d:%02d", s / 3600, (s / 60) % 60, s % 60);
		else
			sprintf_s(buf, "%d:%02d", s / 60, s % 60);
		return buf;
	}

	// ---- navigation ----------------------------------------------------------------------------

	void Select(const std::string& sprite)
	{
		if (sprite == g.current)
			return;
		g.current = sprite;
		g.scrollListToCurrent = g.scrollStripToCurrent = true;
	}

	bool NeedsCheck(const Hat::CharacterData& d, const std::string& sprite)
	{
		const Entry* e = d.Find(sprite);
		if (g.fixing)
			return e && e->status == Hat::Status_Suggested;   // only the ones the review marked wrong
		return !e || e->status == Hat::Status_Suggested || e->status == Hat::Status_Untouched || e->status == Hat::Status_Auto;
	}

	// Not reviewed yet: a suggestion or an automatic hat (both become "done" on Enter).
	bool Unchecked(Hat::Status s) { return s == Hat::Status_Suggested || s == Hat::Status_Auto; }

	// Each sprite's status, rebuilt only when the placements change (Hat::CharacterData::version):
	// the list, the strip and the progress bar read it every frame.
	struct StatusCache
	{
		const HatSprites::Character* c = nullptr;
		const Hat::CharacterData* d = nullptr;
		unsigned int version = 0;
		std::vector<Hat::Status> status;
		int done = 0, hidden = 0, suggested = 0, untouched = 0, autoN = 0;
		float hatW = 40.0f;   // the median brim width of the done hats: the review grid's one scale
	} g_status;

	void RefreshStatus(const HatSprites::Character& c, const Hat::CharacterData& d)
	{
		if (g_status.c == &c && g_status.d == &d && g_status.version == d.version)
			return;
		g_status.c = &c;
		g_status.d = &d;
		g_status.version = d.version;
		g_status.status.assign(c.sprites.size(), Hat::Status_Untouched);
		g_status.done = g_status.hidden = g_status.suggested = g_status.untouched = g_status.autoN = 0;
		for (size_t i = 0; i < c.sprites.size(); ++i)
		{
			const Entry* e = d.Find(c.sprites[i].name);
			const Hat::Status st = e ? e->status : Hat::Status_Untouched;
			g_status.status[i] = st;
			if (st == Hat::Status_Done) ++g_status.done;
			else if (st == Hat::Status_Hidden) ++g_status.hidden;
			else if (st == Hat::Status_Suggested) ++g_status.suggested;
			else if (st == Hat::Status_Auto) ++g_status.autoN;
			else ++g_status.untouched;
		}
		std::vector<float> widths;
		for (const auto& kv : d.entries)
			if (kv.second.status == Hat::Status_Done && kv.second.hasPoints)
			{
				const Vec dv = kv.second.p.brimR - kv.second.p.brimL;
				widths.push_back(std::sqrt(dv.x * dv.x + dv.y * dv.y));
			}
		if (!widths.empty())
		{
			std::nth_element(widths.begin(), widths.begin() + widths.size() / 2, widths.end());
			g_status.hatW = (std::max)(12.0f, widths[widths.size() / 2]);
		}
	}

	bool NeedsCheckAt(int index)
	{
		const Hat::Status st = g_status.status[index];
		return st == Hat::Status_Suggested || st == Hat::Status_Untouched || st == Hat::Status_Auto;
	}

	// The hat drawn in the editor, made again only when its placement changes.
	struct BitmapCache { bool valid = false; Placement p; Hat::Style style = Hat::Style_Santa; Hat::Bitmap bitmap; };
	const Hat::Bitmap& CachedBitmap(BitmapCache& cache, const Placement& p)
	{
		const Hat::Style style = Hat::ActiveStyle();
		if (!cache.valid || cache.p != p || cache.style != style)
		{
			cache.valid = true;
			cache.p = p;
			cache.style = style;
			Hat::Rasterize(p, cache.bitmap, style);
		}
		return cache.bitmap;
	}
	BitmapCache g_editorBitmap;

	// The strip's small hats (outlines), by sprite, made again when a placement changes.
	std::map<std::string, std::pair<Placement, std::vector<Vec>>> g_outlines;
	const std::vector<Vec>& CachedOutline(const std::string& sprite, const Placement& p)
	{
		auto& o = g_outlines[sprite];
		if (o.second.empty() || o.first != p)
		{
			o.first = p;
			Hat::Outline(p, o.second);
		}
		return o.second;
	}

	// The real hat (Hat::Rasterize: the very pixels the game draws, outline, fur and pompom) as a
	// texture, per sprite, made again when its placement changes. Making one costs a fraction of
	// a millisecond, but a review page wants dozens: at most g_hatBudget new ones a frame.
	struct HatTex { Placement p; Hat::Style style = Hat::Style_Santa; bool valid = false; Hat::Bitmap b; std::string key; };
	std::map<std::string, HatTex> g_hatTex;
	unsigned int g_hatSerial = 0;
	int g_hatBudget = 0;
	const HatTex* HatTexture(const std::string& tag, const std::string& sprite, const Placement& p, ImTextureID* tex)
	{
		*tex = ImTextureID();
		HatTex& h = g_hatTex[tag + "_" + sprite];
		const Hat::Style style = Hat::ActiveStyle();
		if (h.valid && h.p == p && h.style == style)
			*tex = PaletteThumbnails::FindCached(h.key);
		if (*tex)
			return &h;
		if (g_hatBudget <= 0)
			return nullptr;
		--g_hatBudget;
		if (!h.valid || h.p != p || h.style != style)
		{
			h.valid = true;
			h.p = p;
			h.style = style;
			Hat::Rasterize(p, h.b, style);
			char key[48];
			sprintf_s(key, "_%u", ++g_hatSerial);
			h.key = "hathat_" + tag + "_" + sprite + key;
		}
		std::vector<unsigned int> argb(h.b.px.size());
		for (size_t i = 0; i < argb.size(); ++i)
		{
			const unsigned int c = h.b.px[i];   // ImU32: red in the low byte
			argb[i] = (c & 0xFF00FF00u) | ((c & 0xFFu) << 16) | ((c >> 16) & 0xFFu);
		}
		*tex = PaletteThumbnails::GetFromPixels(h.key, argb.data(), h.b.w, h.b.h);
		return *tex ? &h : nullptr;
	}

	// Draws a sprite's hat through a sprite-space -> screen mapping (axis-aligned), see-through
	// by `alpha`. Call between Begin/EndPointSampling for hard pixels. False while it is not made.
	template <typename Map>
	bool DrawHatTexture(ImDrawList* dl, const std::string& tag, const std::string& sprite, const Placement& p, Map S, float alpha)
	{
		ImTextureID tex;
		const HatTex* h = HatTexture(tag, sprite, p, &tex);
		if (!h)
			return false;
		const float x0 = (float)h->b.x0, y0 = (float)h->b.y0;
		dl->AddImage(tex, S(Vec(x0, y0)), S(Vec(x0 + h->b.w, y0 + h->b.h)), ImVec2(0, 0), ImVec2(1, 1),
			IM_COL32(255, 255, 255, (int)(255.0f * (std::max)(0.0f, (std::min)(1.0f, alpha)))));
		return true;
	}

	// "AI": the hat was placed by the computer and nobody has moved it (accepted or not).
	const ImU32 kColAi = IM_COL32(150, 110, 255, 255);
	ImVec2 AiBadgeSize() { const ImVec2 t = ImGui::CalcTextSize("AI"); return ImVec2(t.x + 6.0f, t.y + 1.0f); }
	void AiBadge(ImDrawList* dl, ImVec2 topLeft, bool accepted)
	{
		const ImVec2 sz = AiBadgeSize();
		const ImVec2 br(topLeft.x + sz.x, topLeft.y + sz.y);
		if (accepted)
			dl->AddRectFilled(topLeft, br, IM_COL32(120, 84, 230, 235), 3.0f);
		else
		{
			dl->AddRectFilled(topLeft, br, IM_COL32(20, 16, 36, 220), 3.0f);
			dl->AddRect(topLeft, br, kColAi, 3.0f, 0, 1.5f);
		}
		dl->AddText(ImVec2(topLeft.x + 3.0f, topLeft.y), accepted ? IM_COL32(255, 255, 255, 255) : kColAi, "AI");
	}

	void GoNextNeedsCheck(const HatSprites::Character& c, const Hat::CharacterData& d)
	{
		const int n = (int)c.sprites.size();
		const int cur = (std::max)(0, c.Find(g.current));
		for (int k = 1; k <= n; ++k)
		{
			const int i = (cur + k) % n;
			if (NeedsCheck(d, c.sprites[i].name))
			{
				Select(c.sprites[i].name);
				return;
			}
		}
		if (g.fixing)
		{
			g.fixing = false;
			g.review = g_status.autoN > 0;
			Message("Every hat marked wrong is fixed");
			return;
		}
		Message("Every sprite is checked");
	}

	void GroupRange(const HatSprites::Character& c, int index, int* begin, int* end)
	{
		const std::string& group = c.sprites[index].group;
		int b = index, e = index + 1;
		while (b > 0 && c.sprites[b - 1].group == group) --b;
		while (e < (int)c.sprites.size() && c.sprites[e].group == group) ++e;
		*begin = b;
		*end = e;
	}

	// ---- actions on one sprite: the same from the editor's canvas, a grid tile, their menu and keys --

	void ShowHistory(const std::string& sprite)
	{
		g.historyOpen = true;
		g.historySprite = sprite;
		g.historyFollow = false;
	}

	// The hat moved, turned, sized or reshaped by hand (`how`: what did it, for the history).
	void HandEdit(Hat::CharacterData& d, const std::string& name, const Placement& p, const std::string& how)
	{
		const Entry before = CurrentEntry(d, name);
		if (before.hasPoints && before.p == p)
			return;
		Entry n = before;
		n.p = p;
		n.hasPoints = true;
		n.ai = false;
		if (n.status != Hat::Status_Hidden)
			n.status = Hat::Status_Done;
		SetOne(d, name, n, how);
		if (before.hasPoints && before.ai)
		{
			const Vec c0 = (before.p.brimL + before.p.brimR) * 0.5f, c1 = (p.brimL + p.brimR) * 0.5f;
			const Vec w0 = before.p.brimR - before.p.brimL, w1 = p.brimR - p.brimL;
			const float s0 = std::sqrt(w0.x * w0.x + w0.y * w0.y), s1 = std::sqrt(w1.x * w1.x + w1.y * w1.y);
			LOG(1, "[HatEditor] %s: %s adjusted by hand (%s): brim centre moved %.1f,%.1f px, size x%.3f\n", d.tag.c_str(), name.c_str(), how.c_str(),
				c1.x - c0.x, c1.y - c0.y, s0 > 0.0f ? s1 / s0 : 1.0f);
		}
	}

	// Marked wrong and not fixed yet: the hat showing is the last one marked wrong on it.
	bool MarkedWrong(const Hat::CharacterData& d, const std::string& name, const Entry& e)
	{
		if (e.status != Hat::Status_Suggested || !e.hasPoints)
			return false;
		auto it = d.rejected.find(name);
		return it != d.rejected.end() && !it->second.empty() && it->second.back() == e.p;
	}

	// Wrong (never offered again; to fix by hand), or not wrong any more.
	void ToggleWrong(Hat::CharacterData& d, const std::string& name)
	{
		const Entry e = CurrentEntry(d, name);
		if (!e.hasPoints)
			return;
		Edit edit;
		Entry n = e;
		const bool undoWrong = MarkedWrong(d, name, e);
		n.status = undoWrong ? (e.ai ? Hat::Status_Auto : Hat::Status_Done) : Hat::Status_Suggested;
		Change& c = Set(d, edit, name, n);
		c.rejected = undoWrong ? -1 : 1;
		c.rej = e.p;
		Commit(d, std::move(edit), undoWrong ? "not-wrong" : "wrong");
	}

	// No head here (the hat is hidden), or a head after all.
	void ToggleHidden(Hat::CharacterData& d, const std::string& name)
	{
		const Entry e = CurrentEntry(d, name);
		Entry n = e;
		const bool hide = e.status != Hat::Status_Hidden;
		n.status = hide ? Hat::Status_Hidden : (!e.hasPoints ? Hat::Status_Untouched : (e.ai ? Hat::Status_Auto : Hat::Status_Done));
		Edit edit;
		Change& c = Set(d, edit, name, n);
		if (hide && MarkedWrong(d, name, e))
		{
			c.rejected = -1;   // (not a wrong hat: no head to put one on)
			c.rej = e.p;
		}
		Commit(d, std::move(edit), hide ? "nohead" : "head");
	}

	// The hat is right as it is (done; an automatic one stays "AI"), or not reviewed after all.
	void ToggleAccept(Hat::CharacterData& d, const std::string& name)
	{
		const Entry e = CurrentEntry(d, name);
		if (!e.hasPoints)
			return;
		Entry n = e;
		Edit edit;
		if (e.status == Hat::Status_Done && e.ai)
		{
			n.status = Hat::Status_Auto;
			Set(d, edit, name, n);
			Commit(d, std::move(edit), "unaccept");
			return;
		}
		if (e.status == Hat::Status_Done)
			return;
		n.status = Hat::Status_Done;
		Change& c = Set(d, edit, name, n);
		if (MarkedWrong(d, name, e))
		{
			c.rejected = -1;
			c.rej = e.p;
		}
		Commit(d, std::move(edit), "accept");
	}

	// The learner's marks (HatModel.h: body, noLearn), on one sprite or its whole animation.
	void ToggleMark(const HatSprites::Character& c, Hat::CharacterData& d, char mark, const std::string& name, bool animation)
	{
		std::set<std::string>& marks = mark == 'b' ? d.body : d.noLearn;
		const bool on = !marks.count(name);
		const int i = c.Find(name);
		Edit edit;
		for (size_t k = 0; k < c.sprites.size(); ++k)
			if (c.sprites[k].name == name || (animation && i >= 0 && c.sprites[k].group == c.sprites[i].group))
			{
				if ((marks.count(c.sprites[k].name) != 0) == on)
					continue;
				Change ch;
				ch.sprite = c.sprites[k].name;
				ch.before = ch.after = CurrentEntry(d, ch.sprite);
				ch.mark = mark;
				ch.markOn = on;
				edit.push_back(ch);
			}
		const int n = (int)edit.size();
		const char* what = mark == 'b' ? "Different body" : "Don't learn";
		Commit(d, std::move(edit), std::string(mark == 'b' ? "body" : "nolearn") + (on ? "+" : "-") + (animation ? ":animation" : ""));
		char msg[160];
		sprintf_s(msg, "%s: %s %s (%d sprite%s)", what, on ? "on" : "off", animation && i >= 0 ? c.sprites[i].group.c_str() : name.c_str(), n, n == 1 ? "" : "s");
		Message(msg);
		LOG(1, "[HatEditor] %s: %s\n", c.tag.c_str(), msg);
	}

	// The previous frame's hat (or the last one shown before it: frames with no head are skipped).
	void CopyPrevious(const HatSprites::Character& c, Hat::CharacterData& d, int i)
	{
		for (int k = i - 1; k >= 0; --k)
		{
			const Entry* p = d.Find(c.sprites[k].name);
			if (p && p->Drawn())
			{
				Entry n = *p;
				if (Unchecked(n.status))
					n.status = Hat::Status_Done;
				SetOne(d, c.sprites[i].name, n, "copy:" + c.sprites[k].name);
				Message("Copied from " + c.sprites[k].name);
				return;
			}
		}
		Message("No hat before this sprite to copy");
	}

	// This hat on the rest of the animation (count < 0) or the next `count` frames.
	void ApplyForward(const HatSprites::Character& c, Hat::CharacterData& d, int i, int count)
	{
		const Entry e = CurrentEntry(d, c.sprites[i].name);
		if (!e.hasPoints)
			return;
		int b, en;
		GroupRange(c, i, &b, &en);
		const int last = count < 0 ? en : (std::min)(en, i + 1 + count);
		Edit edit;
		Entry n = e;
		if (Unchecked(n.status))
			n.status = Hat::Status_Done;
		Set(d, edit, c.sprites[i].name, n);
		for (int k = i + 1; k < last; ++k)
			Set(d, edit, c.sprites[k].name, n);
		Commit(d, std::move(edit), (count < 0 ? "apply-rest:" : "apply-next:") + c.sprites[i].name);
		char buf[96];
		sprintf_s(buf, "Applied to %d more frame(s)", (std::max)(0, last - i - 1));
		Message(buf);
	}

	void Resuggest(const HatSprites::Character& c, Hat::CharacterData& d, int i)
	{
		Placement p;
		if (!Suggest(c.sprites[i], &p))
		{
			Message("No head found on this sprite to suggest from");
			return;
		}
		Entry n;
		n.status = Hat::Status_Suggested;
		n.hasPoints = true;
		n.ai = true;
		n.p = p;
		SetOne(d, c.sprites[i].name, n, "resuggest");
		Message("Suggested again");
	}

	// A version from the history, as a hand edit (the learner reads it as placed by hand).
	void Restore(Hat::CharacterData& d, const std::string& name, const Entry& version)
	{
		Entry n = version;
		if (n.hasPoints)
		{
			n.ai = false;
			if (n.status != Hat::Status_Hidden)
				n.status = Hat::Status_Done;
			n.confidence = 0.0f;
		}
		Edit edit;
		Change& c = Set(d, edit, name, n);
		const Entry before = c.before;
		if (MarkedWrong(d, name, before) && !(n.status == Hat::Status_Suggested && n.p == before.p))
		{
			c.rejected = -1;
			c.rej = before.p;
		}
		Commit(d, std::move(edit), "restore");
		Message("Restored " + name);
	}

	// The keys that act on one sprite: the same on the editor's canvas and on the grid tile under the
	// mouse. grid: plain arrows nudge too (in the editor they step through the frames).
	void SpriteKeys(const HatSprites::Character& c, Hat::CharacterData& d, int i, bool grid)
	{
		const ImGuiIO& io = ImGui::GetIO();
		const bool ctrl = io.KeyCtrl, shift = io.KeyShift;
		const std::string& name = c.sprites[i].name;
		const Entry e = CurrentEntry(d, name);
		if (ctrl && ImGui::IsKeyPressed(ImGuiKey_H, false))
		{
			ShowHistory(name);
			return;
		}
		if (e.hasPoints && (ctrl || grid))
		{
			const float step = shift ? 5.0f : 1.0f;
			Vec by;
			if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) by.x -= step;
			if (ImGui::IsKeyPressed(ImGuiKey_RightArrow)) by.x += step;
			if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) by.y -= step;
			if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) by.y += step;
			if (by.x != 0.0f || by.y != 0.0f)
				HandEdit(d, name, Hat::Moved(e.p, by), "key:nudge");
		}
		if (ctrl)
			return;
		if (e.hasPoints)
		{
			const Vec pivot = e.p.curve;
			const float deg = (shift ? 1.0f : 5.0f) * 3.14159265f / 180.0f, f = shift ? 1.01f : 1.05f;
			if (ImGui::IsKeyPressed(ImGuiKey_Q)) HandEdit(d, name, Hat::Rotated(e.p, pivot, -deg), "key:turn");
			else if (ImGui::IsKeyPressed(ImGuiKey_E)) HandEdit(d, name, Hat::Rotated(e.p, pivot, deg), "key:turn");
			else if (ImGui::IsKeyPressed(ImGuiKey_LeftBracket)) HandEdit(d, name, Hat::Scaled(e.p, pivot, 1.0f / f), "key:size");
			else if (ImGui::IsKeyPressed(ImGuiKey_RightBracket)) HandEdit(d, name, Hat::Scaled(e.p, pivot, f), "key:size");
		}
		if (ImGui::IsKeyPressed(ImGuiKey_H, false)) ToggleHidden(d, name);
		if (ImGui::IsKeyPressed(ImGuiKey_X, false)) ToggleWrong(d, name);
		if (ImGui::IsKeyPressed(ImGuiKey_K, false)) ToggleAccept(d, name);
		if (ImGui::IsKeyPressed(ImGuiKey_B, false)) ToggleMark(c, d, 'b', name, shift);
		if (ImGui::IsKeyPressed(ImGuiKey_N, false)) ToggleMark(c, d, 'n', name, shift);
		if (ImGui::IsKeyPressed(ImGuiKey_C, false)) CopyPrevious(c, d, i);
		if (ImGui::IsKeyPressed(ImGuiKey_V, false)) ApplyForward(c, d, i, shift ? g.applyCount : -1);
		if (ImGui::IsKeyPressed(ImGuiKey_R, false)) Resuggest(c, d, i);
	}

	// Everything the keys do to one sprite, as a menu (right-click on the canvas or on a tile).
	void ActionsPopup(const HatSprites::Character& c, Hat::CharacterData& d)
	{
		if (g.openMenu)
		{
			ImGui::OpenPopup("##hat_actions");
			g.openMenu = false;
		}
		if (!ImGui::BeginPopup("##hat_actions"))
			return;
		const int i = c.Find(g.menuSprite);
		if (i < 0)
		{
			ImGui::CloseCurrentPopup();
			ImGui::EndPopup();
			return;
		}
		const std::string name = g.menuSprite;
		const Entry e = CurrentEntry(d, name);
		const bool body = d.body.count(name) != 0, noLearn = d.noLearn.count(name) != 0;
		ImGui::TextDisabled("%s  (%s%s)", name.c_str(), Hat::StatusWord(e.status), e.ai && e.hasPoints ? ", AI" : "");
		ImGui::Separator();
		if (ImGui::MenuItem("Accept this hat", "K", e.status == Hat::Status_Done, e.hasPoints)) ToggleAccept(d, name);
		if (ImGui::MenuItem("Wrong", "X / click", MarkedWrong(d, name, e), e.hasPoints)) ToggleWrong(d, name);
		if (ImGui::MenuItem("No head (hide the hat)", "H", e.status == Hat::Status_Hidden)) ToggleHidden(d, name);
		ImGui::Separator();
		if (ImGui::MenuItem("Different body", "B", body)) ToggleMark(c, d, 'b', name, false);
		if (ImGui::MenuItem("Different body: whole animation", "Shift+B")) ToggleMark(c, d, 'b', name, true);
		if (ImGui::MenuItem("Don't learn from it", "N", noLearn)) ToggleMark(c, d, 'n', name, false);
		if (ImGui::MenuItem("Don't learn: whole animation", "Shift+N")) ToggleMark(c, d, 'n', name, true);
		ImGui::Separator();
		if (ImGui::MenuItem("Copy the previous frame's hat", "C")) CopyPrevious(c, d, i);
		if (ImGui::MenuItem("Apply to the rest of the animation", "V", false, e.hasPoints)) ApplyForward(c, d, i, -1);
		char label[64];
		sprintf_s(label, "Apply to the next %d frames", g.applyCount);
		if (ImGui::MenuItem(label, "Shift+V", false, e.hasPoints)) ApplyForward(c, d, i, g.applyCount);
		if (ImGui::MenuItem("Suggest again from the head", "R")) Resuggest(c, d, i);
		ImGui::Separator();
		if (ImGui::MenuItem("History...", "Ctrl+H")) ShowHistory(name);
		if (g.review && ImGui::MenuItem("Open in the editor", "double-click"))
		{
			g.review = false;
			Select(name);
			g.frameView = true;
		}
		ImGui::EndPopup();
	}

	// ---- history: every sprite's events, and this session's recent edits -------------------------

	std::string ClockText(long long ms, bool date)
	{
		const time_t t = (time_t)(ms / 1000);
		tm lt = {};
		localtime_s(&lt, &t);
		char buf[32];
		strftime(buf, sizeof(buf), date ? "%m-%d %H:%M:%S" : "%H:%M:%S", &lt);
		return buf;
	}

	// An entry in a few words ("auto AI 54%", "done (hand)", "no head").
	std::string EntryText(const Entry& e)
	{
		char buf[64];
		switch (e.status)
		{
		case Hat::Status_Auto: sprintf_s(buf, "auto %.0f%%", e.confidence * 100.0f); break;
		case Hat::Status_Done: sprintf_s(buf, "done (%s)", e.ai ? "AI" : "hand"); break;
		case Hat::Status_Hidden: sprintf_s(buf, "no head"); break;
		case Hat::Status_Suggested: sprintf_s(buf, "wrong / to check"); break;
		default: sprintf_s(buf, "no hat"); break;
		}
		return buf;
	}

	// How the hat moved from one entry to the other: brim centre, size, turn.
	std::string MoveText(const Entry& a, const Entry& b)
	{
		if (!a.hasPoints || !b.hasPoints)
			return a.hasPoints == b.hasPoints ? "" : (b.hasPoints ? "hat placed" : "hat removed");
		if (a.p == b.p)
			return "";
		const Vec c0 = (a.p.brimL + a.p.brimR) * 0.5f, c1 = (b.p.brimL + b.p.brimR) * 0.5f;
		const Vec w0 = a.p.brimR - a.p.brimL, w1 = b.p.brimR - b.p.brimL;
		const float s0 = std::sqrt(w0.x * w0.x + w0.y * w0.y), s1 = std::sqrt(w1.x * w1.x + w1.y * w1.y);
		float turn = (std::atan2(w1.y, w1.x) - std::atan2(w0.y, w0.x)) * 180.0f / 3.14159265f;
		while (turn > 180.0f) turn -= 360.0f;
		while (turn < -180.0f) turn += 360.0f;
		char buf[96];
		sprintf_s(buf, "moved %+.1f,%+.1f  size x%.2f  turned %+.0f deg", c1.x - c0.x, c1.y - c0.y, s0 > 0.0f ? s1 / s0 : 1.0f, turn);
		return buf;
	}

	void DrawHistoryWindow(const HatSprites::Character& c, Hat::CharacterData& d)
	{
		if (!g.historyOpen)
			return;
		const float em = LabUi::Em();
		ImGui::SetNextWindowSize(ImVec2(720.0f * em, 460.0f * em), ImGuiCond_FirstUseEver);
		ImGui::SetNextWindowBgAlpha(0.97f);
		if (!ImGui::Begin("Hat history###hat_history", &g.historyOpen))
		{
			ImGui::End();
			return;
		}
		Hat::RequestHistory(d);
		if (ImGui::BeginTabBar("##hat_history_tabs"))
		{
			char tab[96];
			sprintf_s(tab, "Sprite %s###hat_hist_sprite", g.historySprite.c_str());
			if (ImGui::BeginTabItem(tab))
			{
				ImGui::Checkbox("Follow the sprite in the editor / the tile under the mouse", &g.historyFollow);
				const std::string name = g.historySprite;
				const Entry now = CurrentEntry(d, name);
				ImGui::Text("%s now: %s", name.c_str(), EntryText(now).c_str());
				if (d.historyState == 1)
					ImGui::TextDisabled("Reading the history file...");
				auto it = d.history.find(name);
				if (it == d.history.end() || it->second.empty())
					ImGui::TextDisabled("Nothing recorded for this sprite yet.");
				else if (ImGui::BeginTable("##hat_hist", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_BordersInnerV,
					ImVec2(0.0f, ImGui::GetContentRegionAvail().y)))
				{
					ImGui::TableSetupScrollFreeze(0, 1);
					ImGui::TableSetupColumn("When");
					ImGui::TableSetupColumn("What");
					ImGui::TableSetupColumn("Before -> after");
					ImGui::TableSetupColumn("Change", ImGuiTableColumnFlags_WidthStretch);
					ImGui::TableSetupColumn("");
					ImGui::TableHeadersRow();
					const std::vector<Hat::HistoryEvent>& ev = it->second;
					Entry restore;
					bool doRestore = false;
					for (int k = (int)ev.size() - 1; k >= -1; --k)
					{
						// The last row: how it was before anything recorded happened.
						const bool start = k < 0;
						const Hat::HistoryEvent& e = ev[start ? 0 : k];
						const Entry& version = start ? e.before : e.after;
						ImGui::TableNextRow();
						ImGui::PushID(k);
						ImGui::TableNextColumn();
						ImGui::TextUnformatted(start ? "(before)" : ClockText(e.ms, true).c_str());
						ImGui::TableNextColumn();
						ImGui::TextUnformatted(start ? "" : e.what.c_str());
						ImGui::TableNextColumn();
						if (start)
							ImGui::TextUnformatted(EntryText(version).c_str());
						else
							ImGui::Text("%s -> %s", EntryText(e.before).c_str(), EntryText(e.after).c_str());
						ImGui::TableNextColumn();
						ImGui::TextDisabled("%s", start ? "" : MoveText(e.before, e.after).c_str());
						ImGui::TableNextColumn();
						const bool same = version == now;
						if (same)
							ImGui::TextDisabled("(now)");
						else if (ImGui::SmallButton("Restore"))
						{
							restore = version;
							doRestore = true;
						}
						if (!same && ImGui::IsItemHovered())
							ImGui::SetTooltip("Put this version back (as a hand edit: the learner reads it as yours). Ctrl+Z undoes it.");
						ImGui::PopID();
					}
					ImGui::EndTable();
					if (doRestore)
						Restore(d, name, restore);
				}
				ImGui::EndTabItem();
			}
			if (ImGui::BeginTabItem("Recent edits (this session)"))
			{
				ImGui::TextDisabled("Newest first. Revert takes back that one edit on the sprites it changed, whatever came after it (Ctrl+Z still works too).");
				if (ImGui::BeginTable("##hat_recent", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_BordersInnerV,
					ImVec2(0.0f, ImGui::GetContentRegionAvail().y)))
				{
					ImGui::TableSetupScrollFreeze(0, 1);
					ImGui::TableSetupColumn("When");
					ImGui::TableSetupColumn("What");
					ImGui::TableSetupColumn("Sprites", ImGuiTableColumnFlags_WidthStretch);
					ImGui::TableSetupColumn("Change");
					ImGui::TableSetupColumn("");
					ImGui::TableHeadersRow();
					int revert = -1;
					for (int k = (int)g.recent.size() - 1; k >= 0; --k)
					{
						const Step& s = g.recent[k];
						if (s.tag != d.tag || s.edit.empty())
							continue;
						ImGui::TableNextRow();
						ImGui::PushID(k);
						ImGui::TableNextColumn();
						ImGui::TextUnformatted(ClockText(s.ms, false).c_str());
						ImGui::TableNextColumn();
						ImGui::TextUnformatted(s.what.c_str());
						ImGui::TableNextColumn();
						std::string names;
						for (size_t i = 0; i < s.edit.size() && i < 4; ++i)
							names += (i ? ", " : "") + s.edit[i].sprite;
						if (s.edit.size() > 4)
							names += " +" + std::to_string(s.edit.size() - 4) + " more";
						ImGui::TextUnformatted(names.c_str());
						ImGui::TableNextColumn();
						const Change& f = s.edit.front();
						ImGui::TextDisabled("%s -> %s", EntryText(f.before).c_str(), EntryText(f.after).c_str());
						ImGui::TableNextColumn();
						if (ImGui::SmallButton("Go"))
						{
							g.review = false;
							Select(f.sprite);
							g.frameView = true;
						}
						if (ImGui::IsItemHovered())
							ImGui::SetTooltip("Open %s in the editor", f.sprite.c_str());
						ImGui::SameLine();
						if (ImGui::SmallButton("History"))
							ShowHistory(f.sprite);
						ImGui::SameLine();
						if (ImGui::SmallButton("Revert"))
							revert = k;
						ImGui::PopID();
					}
					ImGui::EndTable();
					if (revert >= 0)
					{
						const Step s = g.recent[revert];
						Revert(d, s);
					}
				}
				ImGui::EndTabItem();
			}
			ImGui::EndTabBar();
		}
		ImGui::End();
		(void)c;
	}

	// ---- one sprite's editor on screen: the canvas, and every tile of the review grid -------------
	//
	// The same code draws a sprite's skeleton and handles and takes the mouse for it wherever it is
	// shown, at any size: brim edges, brim middle, tip, the ring that turns it, the whole hat; the
	// wheel sizes it; SpriteKeys and ActionsPopup do the rest. The grid calls it for the tile under the
	// mouse (and the one being dragged): hundreds of tiles cost one call.

	enum HatDraw { HatDraw_None, HatDraw_Bitmap };
	struct SpriteView
	{
		int sprite = -1;
		const Entry* entry = nullptr;
		ImVec2 a, b;                  // its rectangle on screen
		ImVec2 mid;                   // sprite space -> screen: mid + (v - centre) * scale
		Vec centre;
		float scale = 1.0f;
		bool hot = false;             // the mouse is over it
		bool grid = false;
		bool dragAnywhere = false;    // pressing anywhere drags the whole hat (a tile); else on the hat or with Alt
		bool skeleton = true;
		HatDraw hat = HatDraw_None;   // HatDraw_Bitmap: draws the hat itself (else the caller has; a moving hat it always draws)
		BitmapCache* cache = nullptr; // for HatDraw_Bitmap
		float hatAlpha = 1.0f;
		float handleR = 5.0f, hitR = 9.0f, ring = 26.0f;   // screen px
		ImVec2 handleAt[5];             // out: where its handles were drawn (handleCount of them)
		int handleCount = 0;
		ImVec2 S(Vec v) const { return ImVec2(mid.x + (v.x - centre.x) * scale, mid.y + (v.y - centre.y) * scale); }
		Vec P(ImVec2 s) const { return Vec(centre.x + (s.x - mid.x) / scale, centre.y + (s.y - mid.y) / scale); }
	};
	enum ViewEvent { View_None, View_Click, View_DoubleClick, View_Menu };

	// The press in progress, on whichever view it started: once the mouse has moved past the drag
	// threshold the hat follows (a handle, or the whole hat), let go it is a hand edit. Let go before
	// that it was a click.
	struct ViewDrag
	{
		std::string sprite;        // empty: nothing pressed
		Drag kind = Drag_None;     // Drag_None: pressed off the hat (a click if let go)
		bool moving = false, cancelled = false;
		ImVec2 pressAt;
		Placement start, live;
		float scale = 1.0f;        // screen px per sprite px where it started
		ImVec2 pivotScreen;
	} g_vd;
	BitmapCache g_dragBitmap;      // the hat being dragged, rasterised as it moves

	bool Dragging(const std::string& sprite) { return g_vd.moving && g_vd.sprite == sprite; }

	ViewEvent SpriteViewDraw(const HatSprites::Character& c, Hat::CharacterData& d, SpriteView& v, ImDrawList* dl)
	{
		static const Entry s_none;
		const ImGuiIO& io = ImGui::GetIO();
		const std::string& name = c.sprites[v.sprite].name;
		const Entry& e = v.entry ? *v.entry : s_none;
		const bool mine = g_vd.sprite == name;
		const bool moving = mine && g_vd.moving;
		const Placement& p = moving ? g_vd.live : e.p;
		ViewEvent ev = View_None;
		const Hat::Bitmap* bm = nullptr;
		if (e.hasPoints && (moving || v.hat == HatDraw_Bitmap))
		{
			bm = &CachedBitmap(moving || !v.cache ? g_dragBitmap : *v.cache, p);
			DrawBitmap(dl, *bm, v.S(Vec((float)bm->x0, (float)bm->y0)), v.scale, v.hatAlpha);
		}
		// The skeleton and its handles.
		struct Handle { Drag kind; ImVec2 at; ImU32 col; const char* tip; };
		Handle handles[5];
		int count = 0, hover = -1;
		if ((v.hot || mine) && e.hasPoints && v.skeleton)
		{
			const ImVec2 bl = v.S(p.brimL), br = v.S(p.brimR), cv = v.S(p.curve), tp = v.S(p.tip);
			ImVec2 dir(bl.x - br.x, bl.y - br.y);
			const float len = std::sqrt(dir.x * dir.x + dir.y * dir.y);
			if (len > 0.1f) { dir.x /= len; dir.y /= len; } else dir = ImVec2(-1, 0);
			const ImVec2 rot(bl.x + dir.x * v.ring, bl.y + dir.y * v.ring);
			const Vec ctrl = p.curve * 2.0f - (p.brimL + p.brimR) * 0.5f;
			const float lw = v.handleR >= 4.0f ? 1.5f : 1.0f;
			ImVec2 prev = bl;
			for (int s = 1; s <= 16; ++s)
			{
				const float t = s / 16.0f, u = 1.0f - t;
				const ImVec2 q = v.S(p.brimL * (u * u) + ctrl * (2.0f * u * t) + p.brimR * (t * t));
				dl->AddLine(prev, q, IM_COL32(0, 230, 255, 170), lw);
				prev = q;
			}
			dl->AddLine(cv, tp, IM_COL32(255, 90, 220, 150), lw);
			dl->AddLine(bl, rot, IM_COL32(120, 255, 140, 150), lw);
			handles[0] = { Drag_Tip, tp, IM_COL32(255, 90, 220, 255), "Tip: drag to bend the hat over" };
			handles[1] = { Drag_Curve, cv, IM_COL32(255, 220, 60, 255), "Brim middle: drag to curve the brim" };
			handles[2] = { Drag_BrimL, bl, IM_COL32(0, 230, 255, 255), "Brim edge" };
			handles[3] = { Drag_BrimR, br, IM_COL32(0, 230, 255, 255), "Brim edge" };
			handles[4] = { Drag_Rotate, rot, IM_COL32(120, 255, 140, 255), "Turn the whole hat (Q / E)" };
			count = 5;
			for (int h = 0; h < count; ++h)
				v.handleAt[h] = handles[h].at;
			v.handleCount = count;
			if (v.hot && g_vd.sprite.empty())
			{
				float best = v.hitR * v.hitR;
				for (int h = 0; h < count; ++h)
				{
					const float dx = io.MousePos.x - handles[h].at.x, dy = io.MousePos.y - handles[h].at.y;
					if (dx * dx + dy * dy <= best) { best = dx * dx + dy * dy; hover = h; }
				}
			}
			for (int h = 0; h < count; ++h)
			{
				const bool hh = h == hover || (moving && g_vd.kind == handles[h].kind);
				const float r = hh ? v.handleR * 1.4f : v.handleR;
				dl->AddCircleFilled(handles[h].at, r + 1.5f, IM_COL32(10, 10, 14, 230));
				if (handles[h].kind == Drag_Rotate)
					dl->AddCircle(handles[h].at, r, handles[h].col, 0, v.handleR >= 4.0f ? 2.5f : 1.5f);
				else
					dl->AddCircleFilled(handles[h].at, r, handles[h].col);
			}
			if (hover >= 0 && (!v.grid || ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)))
				ImGui::SetTooltip("%s%s", handles[hover].tip, v.grid ? "\n(click without dragging: wrong)" : "");
		}
		// The mouse.
		if (v.grid && v.hot && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
		{
			g_vd = ViewDrag();
			return View_DoubleClick;
		}
		if (v.hot && g_vd.sprite.empty() && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
		{
			g_vd = ViewDrag();
			g_vd.sprite = name;
			g_vd.pressAt = io.MousePos;
			g_vd.start = g_vd.live = e.p;
			g_vd.scale = v.scale;
			g_vd.pivotScreen = v.S(e.p.curve);
			const Vec m = v.P(io.MousePos);
			if (!bm && e.hasPoints && !v.dragAnywhere)
				bm = &CachedBitmap(g_dragBitmap, p);
			const bool overHat = e.hasPoints && (v.dragAnywhere || io.KeyAlt || (bm && bm->At((int)std::floor(m.x), (int)std::floor(m.y)) != 0));
			g_vd.kind = !e.hasPoints ? Drag_None : hover >= 0 ? handles[hover].kind : overHat ? Drag_Whole : Drag_None;
		}
		else if (mine)
		{
			if (ImGui::IsMouseDown(ImGuiMouseButton_Left))
			{
				const float mx = io.MousePos.x - g_vd.pressAt.x, my = io.MousePos.y - g_vd.pressAt.y;
				if (!g_vd.moving && !g_vd.cancelled && mx * mx + my * my >= io.MouseDragThreshold * io.MouseDragThreshold)
				{
					if (g_vd.kind != Drag_None)
						g_vd.moving = true;
					else
						g_vd.cancelled = true;
				}
				if (g_vd.moving)
				{
					const float fine = io.KeyShift ? 0.25f : 1.0f;
					const Vec delta(mx * fine / g_vd.scale, my * fine / g_vd.scale);
					Placement q = g_vd.start;
					switch (g_vd.kind)
					{
					case Drag_BrimL: q.brimL = q.brimL + delta; break;
					case Drag_BrimR: q.brimR = q.brimR + delta; break;
					case Drag_Curve: q.curve = q.curve + delta; break;
					case Drag_Tip: q.tip = q.tip + delta; break;
					case Drag_Rotate:
					{
						const float a0 = std::atan2(g_vd.pressAt.y - g_vd.pivotScreen.y, g_vd.pressAt.x - g_vd.pivotScreen.x);
						const float a1 = std::atan2(io.MousePos.y - g_vd.pivotScreen.y, io.MousePos.x - g_vd.pivotScreen.x);
						q = Hat::Rotated(q, q.curve, (a1 - a0) * fine);
						break;
					}
					default: q = Hat::Moved(q, delta); break;
					}
					g_vd.live = q;
					ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
				}
			}
			else
			{
				const ViewDrag done = g_vd;
				g_vd = ViewDrag();
				if (done.moving)
				{
					static const char* const kHow[] = { "", "drag:brim-edge", "drag:brim-edge", "drag:brim-middle", "drag:tip", "drag:turn", "drag:move", "" };
					HandEdit(d, name, done.live, kHow[done.kind]);
				}
				else if (!done.cancelled)
					ev = View_Click;
			}
		}
		if (v.hot && ImGui::IsMouseReleased(ImGuiMouseButton_Right) && io.MouseDragMaxDistanceSqr[1] < io.MouseDragThreshold * io.MouseDragThreshold)
			ev = View_Menu;
		// The wheel sizes the hat (the grid: plain wheel, Ctrl zooms; the canvas: Ctrl+wheel, plain zooms).
		if (v.hot && io.MouseWheel != 0.0f && e.hasPoints && g_vd.sprite.empty() && (v.grid ? !io.KeyCtrl : io.KeyCtrl))
			HandEdit(d, name, Hat::Scaled(e.p, e.p.curve, std::pow(io.KeyShift ? 1.01f : 1.04f, io.MouseWheel)), "wheel:size");
		if (v.hot && g_vd.sprite.empty() && (hover >= 0 || (bm && e.hasPoints && v.dragAnywhere)))
			ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
		return ev;
	}

	// ---- propagation (HatAuto) ----------------------------------------------------------------

	// One propagation at a time, on its own thread (and HatAuto's workers, all below normal
	// priority, all cores but two): Kokonoe's 1,201 sprites take ~30 s. The window shows the
	// progress; Tick applies the result on the render thread when it is done.
	struct AutoJob
	{
		std::string tag;
		const HatSprites::Character* c = nullptr;   // loaded characters are never freed
		std::vector<HatAuto::Key> keys;
		bool learn = false;                  // Learn & re-place (LearnAndPlace) instead of Propagate
		std::vector<HatAuto::Label> labels;
		std::vector<int> skip;
		std::vector<unsigned char> marks;    // per sprite: marked "different body"
		HatAuto::LearnReport report;
		std::vector<HatAuto::Guess> guesses;
		std::vector<int> recommended;
		HatAuto::Progress progress;
		std::atomic<int> state{ 1 };   // 1 running, 2 finished, 3 cancelled
		unsigned long long startMs = 0;
		long long unixMs = 0;   // when it started (Unix ms), names the run in the history
		std::atomic<unsigned long long> ms{ 0 };
	};
	AutoJob* g_job = nullptr;
	const size_t kRecommendBatch = 40;   // owned here; the worker's last act is setting state, then it never touches it again
	std::map<std::string, std::vector<std::string>> g_recommended;   // per character: the keyframes to place next
	std::set<std::string> g_recommendedLoaded;

	std::wstring AutoCachePath(const std::string& tag)
	{
		return GamePathW(L"BBCF_IM\\cache\\hatauto_" + std::wstring(tag.begin(), tag.end()) + L".txt");
	}

	// The recommended keyframes of the last propagation, kept across restarts.
	const std::vector<std::string>& Recommended(const std::string& tag)
	{
		if (!g_recommendedLoaded.count(tag))
		{
			g_recommendedLoaded.insert(tag);
			FILE* f = nullptr;
			if (_wfopen_s(&f, AutoCachePath(tag).c_str(), L"rb") == 0 && f)
			{
				char line[256], name[64];
				std::vector<std::string>& out = g_recommended[tag];
				while (fgets(line, sizeof(line), f))
					if (sscanf_s(line, "recommended %63s", name, (unsigned)sizeof(name)) == 1)
						out.push_back(name);
				fclose(f);
			}
		}
		return g_recommended[tag];
	}

	void StartPropagation(const HatSprites::Character& c, const Hat::CharacterData& d, bool learn = false)
	{
		if (g_job)
			return;
		std::unique_ptr<AutoJob> job(new AutoJob());
		job->tag = c.tag;
		job->c = &c;
		job->learn = learn;
		job->marks.assign(c.sprites.size(), 0);
		for (size_t i = 0; i < c.sprites.size(); ++i)
		{
			const Entry* e = d.Find(c.sprites[i].name);
			job->marks[i] = d.body.count(c.sprites[i].name) ? 1 : 0;
			if (d.noLearn.count(c.sprites[i].name))
			{
				// "Don't learn from it": its hat stays, but it is no keyframe and no example, and the
				// learner leaves the sprite alone (as if hidden) unless it has no hat yet.
				if (e && (e->status == Hat::Status_Done || e->status == Hat::Status_Hidden))
					job->skip.push_back((int)i);
				continue;
			}
			if (e && e->status == Hat::Status_Done && e->hasPoints)
			{
				job->keys.push_back({ (int)i, e->p });
				HatAuto::Label lb;
				lb.sprite = (int)i;
				lb.p = e->p;
				lb.good = true;
				lb.hand = !e->ai;
				lb.adjusted = lb.hand && d.adjusted.count(c.sprites[i].name) != 0;
				job->labels.push_back(lb);
			}
			if (e && e->status == Hat::Status_Hidden)
				job->skip.push_back((int)i);
			auto rj = d.rejected.find(c.sprites[i].name);
			if (rj != d.rejected.end())
				for (const Placement& p : rj->second)
				{
					HatAuto::Label lb;
					lb.sprite = (int)i;
					lb.p = p;
					job->labels.push_back(lb);
				}
			// Moved into place by hand: the automatic hat it was is a near miss.
			auto aj = d.adjusted.find(c.sprites[i].name);
			if (aj != d.adjusted.end() && e && e->status == Hat::Status_Done)
				for (const Placement& p : aj->second)
				{
					HatAuto::Label lb;
					lb.sprite = (int)i;
					lb.p = p;
					lb.adjusted = true;
					job->labels.push_back(lb);
				}
		}
		if (job->keys.empty())
		{
			Message("Place and accept at least one hat first: those are the keyframes");
			return;
		}
		job->startMs = GetTickCount64();
		job->unixMs = Hat::NowMs();
		job->progress.onThread = []() { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); };
		g_job = job.release();
		AutoJob* j = g_job;
		LOG(1, "[HatEditor] %s: propagating from %d keyframes over %d sprites\n", j->tag.c_str(), (int)j->keys.size(), (int)c.sprites.size());
		std::thread([j]() {
			SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
			const int threads = (std::max)(1, (std::min)(8, (int)std::thread::hardware_concurrency() - 2));
			if (j->learn)
				HatAuto::LearnAndPlace(*j->c, j->labels, j->skip, j->guesses, &j->progress, threads, &j->report, &j->marks);
			else
			{
				// Each body from its own keyframes (a giant head never sizes an ordinary one).
				std::vector<unsigned char> pools;
				HatAuto::BodyPools(*j->c, j->labels, &j->marks, pools);
				j->report.ownBody = (int)std::count(pools.begin(), pools.end(), (unsigned char)1);
				HatAuto::Propagate(*j->c, j->keys, j->guesses, &j->progress, threads, &pools);
				if (!j->progress.cancel)
					j->recommended = HatAuto::RecommendKeyframes(*j->c, j->keys, j->guesses);
			}
			j->ms = GetTickCount64() - j->startMs;
			j->state = j->progress.cancel ? 3 : 2;
		}).detach();
	}

	// On the render thread: a finished propagation's hats become "auto" entries (never over a
	// done or hidden one), as one undoable edit.
	void FinishPropagation()
	{
		if (!g_job || g_job->state == 1)
			return;
		std::unique_ptr<AutoJob> job(g_job);
		g_job = nullptr;
		if (job->state == 3)
		{
			Message("Propagation cancelled");
			return;
		}
		const HatSprites::Character& c = *job->c;
		Hat::CharacterData& d = Hat::Data(job->tag);
		Edit edit;
		int placed = 0, sure = 0, mid = 0, weak = 0;
		for (size_t i = 0; i < c.sprites.size(); ++i)
		{
			const HatAuto::Guess& gs = job->guesses[i];
			const Entry cur = CurrentEntry(d, c.sprites[i].name);
			if (!gs.found || cur.status == Hat::Status_Done || cur.status == Hat::Status_Hidden)
				continue;
			Entry n;
			n.status = Hat::Status_Auto;
			n.hasPoints = true;
			n.ai = true;
			n.p = gs.p;
			n.confidence = (std::max)(0.0f, (std::min)(1.0f, gs.confidence));
			Set(d, edit, c.sprites[i].name, n);
			++placed;
			if (gs.confidence >= 0.70f) ++sure;
			else if (gs.confidence >= 0.50f) ++mid;
			else ++weak;
		}
		// The run, in each sprite's history: "learn@<when it started>" / "propagate@...".
		char what[64];
		{
			const time_t t = (time_t)(job->unixMs / 1000);
			tm lt = {};
			localtime_s(&lt, &t);
			strftime(what, sizeof(what), job->learn ? "learn@%Y-%m-%d_%H:%M:%S" : "propagate@%Y-%m-%d_%H:%M:%S", &lt);
		}
		if (job->tag == Tag())
			Commit(d, std::move(edit), what);
		else if (!edit.empty())
		{
			RecordStep(d, edit, what, true);
			Hat::Changed(d);
		}
		std::vector<std::string>& rec = g_recommended[job->tag];
		g_recommendedLoaded.insert(job->tag);
		rec.clear();   // (Learn asks for no keyframes: the review is the teaching)
		// The next batch only: after placing these, Propagate again (the groups change as the new
		// keyframes cover them; simulated on Kokonoe, ~200 keyframes in batches of 50 make 99% of
		// the hats sure).
		for (int i : job->recommended)
			if (rec.size() < kRecommendBatch)
				rec.push_back(c.sprites[i].name);
		// The run, for later sessions (the keyframes to place) and for looking into it.
		std::string text = "# Santa hat editor: the last Propagate (HatAuto) for this character.\n"
			"# recommended <sprite>: keyframes to place next, biggest head groups first.\n"
			"# guess <sprite> <score> <confidence> <keyframe> <carried from or -> <head group> <brimL brimR curve tip>\n";
		char buf[256];
		sprintf_s(buf, "keyframes %d ms %u\n", (int)job->keys.size(), (unsigned)job->ms.load());
		text += buf;
		for (const std::string& r : rec)
			text += "recommended " + r + "\n";
		const std::vector<HatAuto::Key> noKeys;
		const std::vector<HatAuto::Key>& keys = job->learn ? noKeys : job->keys;   // Learn's keys are its own
		for (size_t i = 0; i < c.sprites.size(); ++i)
		{
			const HatAuto::Guess& gs = job->guesses[i];
			if (!gs.found)
				continue;
			sprintf_s(buf, "guess %s %.3f %.3f %s %s %d %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f\n", c.sprites[i].name.c_str(), gs.score, gs.confidence,
				gs.key >= 0 && gs.key < (int)keys.size() ? c.sprites[keys[gs.key].sprite].name.c_str() : "-", gs.from >= 0 ? c.sprites[gs.from].name.c_str() : "-", gs.cluster,
				gs.p.brimL.x, gs.p.brimL.y, gs.p.brimR.x, gs.p.brimR.y, gs.p.curve.x, gs.p.curve.y, gs.p.tip.x, gs.p.tip.y);
			text += buf;
		}
		const std::wstring path = AutoCachePath(job->tag);
		BackgroundIo::Post([path, text]() {
			CreateDirectoryW(GamePathW(L"BBCF_IM\\cache").c_str(), nullptr);
			FILE* f = nullptr;
			if (_wfopen_s(&f, path.c_str(), L"wb") == 0 && f)
			{
				fwrite(text.data(), 1, text.size(), f);
				fclose(f);
			}
		});
		LOG(1, "[HatEditor] %s: propagated from %d keyframes in %u ms: %d automatic hats (%d sure >= 0.70, %d 0.50-0.70, %d weaker), %d head groups without a keyframe (%d recommended now)\n",
			job->tag.c_str(), (int)job->keys.size(), (unsigned)job->ms.load(), placed, sure, mid, weak, (int)job->recommended.size(), (int)rec.size());
		char msg[200];
		if (job->learn)
		{
			sprintf_s(msg, "Learned from %d good / %d wrong: %d hats re-placed in %.0f s (%d likely right): review them", job->report.positives,
				job->report.negatives, placed, job->ms / 1000.0, sure);
			LOG(1, "[HatEditor] %s: learn & re-place: %d keyframes, %d good %d wrong, cv AUC %.3f, %d placed (%d candidates skipped as marked wrong), mean P(accept) %.2f, %d sprites of a different body\n",
				job->tag.c_str(), job->report.keys, job->report.positives, job->report.negatives, job->report.cvAuc, placed, job->report.avoided, job->report.meanConfidence,
				job->report.ownBody);
		}
		else
			sprintf_s(msg, "%d automatic hats in %.1f s (%d sure): review them", placed, job->ms / 1000.0, sure);
		Message(msg);
		if (job->tag == Tag())
		{
			// The grid's marks were on the hats just replaced: a red X or a "hand" pin left over
			// would land on the new hats (a pinned done hat stayed the first tile for good).
			ReleaseReviewMarks();
			if (placed > 0)
			{
				g.review = true;
				g.reviewSkip = 0;
			}
		}
	}

	// ---- the keypoint model's hats (tools/hat/hat_keypoints.py) -------------------------------------
	//
	// A small CNN trained offline on the character's good hats writes BBCF_IM\cache\hatcnn_<tag>.txt
	// ("cnn <sprite> <peak> x8"). Loaded, each sprite not done or hidden gets an automatic hat from it,
	// combined with the one Learn & re-place gave it: measured on Kokonoe held out by animation, where the
	// two agree (centre within 0.15 brim, size within 12 %, angle within 10 deg) their average is right
	// 70 % of the time, where they are near (centre within half a brim) 36 %, apart the CNN's 10 %; the
	// CNN alone 49 %. Those are the confidences. A hat close to one marked wrong on the sprite is not used.

	struct HatGeom { Vec c; float W = 1.0f, angle = 0.0f; };
	HatGeom GeomOf(const Placement& p)
	{
		HatGeom h;
		h.c = (p.brimL + p.brimR) * 0.5f;
		const Vec d = p.brimR - p.brimL;
		h.W = (std::max)(1.0f, std::sqrt(d.x * d.x + d.y * d.y));
		h.angle = std::atan2(d.y, d.x);
		return h;
	}

	// 0: the same hat, 1: near (the same head, another fit), 2: apart.
	int Agreement(const Placement& a, const Placement& b)
	{
		const HatGeom ga = GeomOf(a), gb = GeomOf(b);
		const float W = (ga.W + gb.W) * 0.5f;
		const Vec d = ga.c - gb.c;
		const float dist = std::sqrt(d.x * d.x + d.y * d.y) / W;
		float turn = std::fabs(ga.angle - gb.angle) * 180.0f / 3.14159265f;
		if (turn > 180.0f) turn = 360.0f - turn;
		if (dist < 0.15f && std::fabs(std::log(ga.W / gb.W)) < 0.12f && turn < 10.0f)
			return 0;
		return dist < 0.5f ? 1 : 2;
	}

	Placement Average(const Placement& a, const Placement& b)
	{
		Placement p;
		p.brimL = (a.brimL + b.brimL) * 0.5f;
		p.brimR = (a.brimR + b.brimR) * 0.5f;
		p.curve = (a.curve + b.curve) * 0.5f;
		p.tip = (a.tip + b.tip) * 0.5f;
		return p;
	}

	void LoadCnnHats(const HatSprites::Character& c, Hat::CharacterData& d)
	{
		const std::wstring path = GamePathW(L"BBCF_IM\\cache\\hatcnn_" + std::wstring(c.tag.begin(), c.tag.end()) + L".txt");
		FILE* f = nullptr;
		if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f)
		{
			Message("No CNN hats yet: run tools/hat/hat_keypoints.py predict (see the file) to make BBCF_IM\\cache\\hatcnn_" + c.tag + ".txt");
			return;
		}
		std::map<std::string, Placement> cnn;
		char line[512], name[64];
		while (fgets(line, sizeof(line), f))
		{
			Placement p;
			float peak = 0.0f;
			if (sscanf_s(line, "cnn %63s %f %f %f %f %f %f %f %f %f", name, (unsigned)sizeof(name), &peak, &p.brimL.x, &p.brimL.y, &p.brimR.x, &p.brimR.y,
				&p.curve.x, &p.curve.y, &p.tip.x, &p.tip.y) == 10)
				cnn[name] = p;
		}
		fclose(f);
		Edit edit;
		int counts[4] = {}, skipped = 0;
		for (const HatSprites::Sprite& sp : c.sprites)
		{
			auto it = cnn.find(sp.name);
			if (it == cnn.end())
				continue;
			const Entry cur = CurrentEntry(d, sp.name);
			if (cur.status == Hat::Status_Done || cur.status == Hat::Status_Hidden)
				continue;
			Entry n;
			n.status = Hat::Status_Auto;
			n.hasPoints = true;
			n.ai = true;
			int tier = 3;   // no automatic hat to compare with
			if (cur.status == Hat::Status_Auto && cur.hasPoints)
				tier = Agreement(cur.p, it->second);
			static const float kConfidence[4] = { 0.70f, 0.36f, 0.10f, 0.45f };
			n.p = tier <= 1 ? Average(cur.p, it->second) : it->second;
			n.confidence = kConfidence[tier];
			auto rj = d.rejected.find(sp.name);
			bool rejected = false;
			if (rj != d.rejected.end())
				for (const Placement& r : rj->second)
					rejected = rejected || Agreement(r, n.p) == 0;
			if (rejected)
			{
				++skipped;
				continue;
			}
			++counts[tier];
			Set(d, edit, sp.name, n);
		}
		char what[64];
		{
			const time_t t = (time_t)(Hat::NowMs() / 1000);
			tm lt = {};
			localtime_s(&lt, &t);
			strftime(what, sizeof(what), "cnn@%Y-%m-%d_%H:%M:%S", &lt);
		}
		Commit(d, std::move(edit), what);
		ReleaseReviewMarks();
		char msg[200];
		sprintf_s(msg, "CNN hats: %d agree with Learn (70%% likely right), %d near (36%%), %d apart (10%%), %d new (45%%); %d skipped as marked wrong",
			counts[0], counts[1], counts[2], counts[3], skipped);
		Message(msg);
		LOG(1, "[HatEditor] %s: %s\n", c.tag.c_str(), msg);
		g.review = true;
		g.reviewSkip = 0;
	}

	// ---- review: a page of automatic hats at once -----------------------------------------------

	// The grid's cell sizes (em): from hundreds of tiny cells on screen to a few big ones. Moving a
	// hat (handles, drag, wheel, keys) works from kReviewCellEdit up; below it a cell is for looking
	// (click: wrong, H: no head, B / N: the learner's marks, double-click: open).
	const float kReviewCellMin = 24.0f, kReviewCellMax = 420.0f, kReviewCellEdit = 80.0f;

	std::chrono::steady_clock::time_point g_gridDeadline;   // the frame's time for making cell pictures
	int g_gridMade = 0;
	char g_lastMade[96] = "";   // the last cell picture made, and why (hat.cells)

	// Each grid cell's picture: the sprite around the hat, cut out 5.2 brims across and scaled down
	// to about the size it is drawn at (full, 1/2, 1/4 or 1/8 of the pixels), in a small texture of
	// the grid's own (not PaletteThumbnails: a cache lookup per cell and per hat cost ~40 ms a frame
	// for 600 cells in a Debug build; an atlas page locked to update stalled on the GPU). Where
	// cells are too small to edit the hat is drawn into it as well, so hundreds of cells cost a
	// comparison and a quad each. A picture is made again only when its hat, its cut or the scale
	// tier changes, a few milliseconds' worth a frame. Released when the grid closes and on a device
	// reset (InvalidateDeviceObjects).
	struct CellPicture
	{
		IDirect3DTexture9* tex = nullptr;
		int tier = 0, px0 = 0, py0 = 0, span = 0;
		Placement p;
		bool hat = false;
		float alpha = 0.0f;
		Hat::Style style = Hat::Style_Santa;
	};
	struct CellPictures
	{
		const HatSprites::Character* c = nullptr;
		std::vector<CellPicture> cells;                // per sprite
		std::vector<IDirect3DTexture9*> graveyard;     // replaced: released a frame later (the last frame may still draw them)
		size_t bytes = 0;
	} g_cellPics;

	void ReleaseCellPictures()
	{
		for (CellPicture& p : g_cellPics.cells)
			if (p.tex)
				p.tex->Release();
		for (IDirect3DTexture9* t : g_cellPics.graveyard)
			t->Release();
		g_cellPics = CellPictures();
	}

	// The cell's picture (made now if the frame's time budget allows; nullptr until then).
	ImTextureID CellPictureFor(const HatSprites::Character& c, int sprite, const Placement& p, bool hat, Vec centre, float W, float scale,
		Vec* x0, Vec* size)
	{
		int tier = 1;
		while (tier < 8 && scale * tier * 2.0f <= 1.5f)
			tier *= 2;
		CellPictures& A = g_cellPics;
		if (A.c != &c)
		{
			ReleaseCellPictures();
			A.c = &c;
		}
		if (A.cells.size() != c.sprites.size())
			A.cells.resize(c.sprites.size());
		CellPicture& s = A.cells[sprite];
		const HatSprites::Sprite& sp = c.sprites[sprite];
		// A cut 5.2 brims across around the view's centre, snapped so small moves keep the picture.
		const float R = 2.6f * W, step = 0.4f * W;
		const int span = (int)std::ceil(2.0f * R / tier) + 1;
		const float cx = std::floor(centre.x / step + 0.5f) * step, cy = std::floor((centre.y - 0.25f * W) / step + 0.5f) * step;
		int px0 = (int)std::floor(cx - R) + sp.originX, py0 = (int)std::floor(cy - R) + sp.originY;
		px0 -= ((px0 % tier) + tier) % tier;
		py0 -= ((py0 % tier) + tier) % tier;
		*x0 = Vec((float)(px0 - sp.originX), (float)(py0 - sp.originY));
		*size = Vec((float)(span * tier), (float)(span * tier));
		const float alpha = (std::max)(0.0f, (std::min)(1.0f, g.hatOpacity));
		const Hat::Style style = Hat::ActiveStyle();
		if (s.tex && s.tier == tier && s.px0 == px0 && s.py0 == py0 && s.span == span && s.hat == hat && (!hat || (s.p == p && s.alpha == alpha && s.style == style)))
			return (ImTextureID)(uintptr_t)s.tex;
		if (g_gridMade > 0 && std::chrono::steady_clock::now() > g_gridDeadline)
			return ImTextureID();   // (made in a later frame)
		IDirect3DDevice9* device = g_interfaces.pD3D9ExWrapper;
		IDirect3DTexture9* t = nullptr;
		if (!device || device->CreateTexture(span, span, 1, D3DUSAGE_DYNAMIC, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &t, nullptr) != D3D_OK)
			return ImTextureID();
		D3DLOCKED_RECT lr;
		if (t->LockRect(0, &lr, nullptr, D3DLOCK_DISCARD) != D3D_OK)   // (a new texture: nothing to wait for)
		{
			t->Release();
			return ImTextureID();
		}
		++g_gridMade;
		sprintf_s(g_lastMade, "%s (%s)", sp.name.c_str(), !s.tex ? "new" : s.tier != tier ? "tier" : (s.px0 != px0 || s.py0 != py0) ? "cut" : s.hat != hat ? "shown" : "hat");
		// The sprite's rows under the cut, from the run lengths.
		const int ry0 = (std::max)(0, py0), ry1 = (std::min)(sp.h, py0 + span * tier);
		std::vector<unsigned char> idx((size_t)sp.w * (std::max)(0, ry1 - ry0), 0);
		if (ry1 > ry0)
		{
			const size_t from = (size_t)ry0 * sp.w, to = (size_t)ry1 * sp.w;
			size_t pos = 0;
			for (size_t i = 0; i + 1 < sp.rle.size() && pos < to; i += 2)
			{
				const size_t end = pos + sp.rle[i + 1];
				if (end > from && sp.rle[i])
					std::fill(idx.begin() + ((std::max)(pos, from) - from), idx.begin() + ((std::min)(end, to) - from), sp.rle[i]);
				pos = end;
			}
		}
		Hat::Bitmap bm;
		if (hat)
			Hat::Rasterize(p, bm, style);
		// Sprite, then the hat over it (see-through by the grid's opacity), box-filtered to the tier.
		const float n = (float)(tier * tier);
		for (int ty = 0; ty < span; ++ty)
		{
			unsigned int* row = (unsigned int*)((unsigned char*)lr.pBits + (size_t)ty * lr.Pitch);
			for (int tx = 0; tx < span; ++tx)
			{
				float a = 0.0f, r = 0.0f, gc = 0.0f, b = 0.0f;
				for (int y = py0 + ty * tier; y < py0 + (ty + 1) * tier; ++y)
					for (int x = px0 + tx * tier; x < px0 + (tx + 1) * tier; ++x)
					{
						float sa = 0.0f, sr = 0.0f, sg = 0.0f, sb = 0.0f;
						if (x >= 0 && x < sp.w && y >= ry0 && y < ry1)
							if (const unsigned char v = idx[(size_t)(y - ry0) * sp.w + x])
							{
								const unsigned int argb = c.palette[v];
								sa = (argb >> 24) / 255.0f;
								sr = ((argb >> 16) & 0xFF) * sa; sg = ((argb >> 8) & 0xFF) * sa; sb = (argb & 0xFF) * sa;
							}
						if (hat)
							if (const unsigned int h = bm.At(x - sp.originX, y - sp.originY))   // ImU32: red in the low byte
							{
								const float ha = ((h >> 24) / 255.0f) * alpha;
								sr = (h & 0xFF) * ha + sr * (1.0f - ha);
								sg = ((h >> 8) & 0xFF) * ha + sg * (1.0f - ha);
								sb = ((h >> 16) & 0xFF) * ha + sb * (1.0f - ha);
								sa = ha + sa * (1.0f - ha);
							}
						a += sa; r += sr; gc += sg; b += sb;
					}
				if (a <= 0.0f)
				{
					row[tx] = 0;
					continue;
				}
				const unsigned int oa = (std::min)(255u, (unsigned int)(a / n * 255.0f + 0.5f));
				row[tx] = (oa << 24) | ((unsigned int)(r / a) << 16) | ((unsigned int)(gc / a) << 8) | (unsigned int)(b / a);
			}
		}
		t->UnlockRect(0);
		if (s.tex)
		{
			A.graveyard.push_back(s.tex);
			A.bytes -= (size_t)s.span * s.span * 4;
		}
		s.tex = t;
		s.tier = tier; s.px0 = px0; s.py0 = py0; s.span = span; s.hat = hat; s.p = p; s.alpha = alpha; s.style = style;
		A.bytes += (size_t)span * span * 4;
		return (ImTextureID)(uintptr_t)t;
	}

	// The automatic hats, least sure first (rebuilt when the placements change), and the ones
	// adjusted in the grid whose page is still showing (in their places: "pinned").
	struct ReviewOrder
	{
		const HatSprites::Character* c = nullptr;
		const Hat::CharacterData* d = nullptr;
		unsigned int version = 0;
		std::vector<int> order;
		std::vector<const Entry*> entries;   // per sprite (map nodes stay put): no lookup per cell per frame
	} g_reviewOrder;
	const std::vector<int>& AutoOrder(const HatSprites::Character& c, const Hat::CharacterData& d)
	{
		ReviewOrder& r = g_reviewOrder;
		if (r.c != &c || r.d != &d || r.version != d.version)
		{
			r.c = &c; r.d = &d; r.version = d.version;
			r.order.clear();
			r.entries.assign(c.sprites.size(), nullptr);
			for (size_t i = 0; i < c.sprites.size(); ++i)
			{
				const Entry* e = r.entries[i] = d.Find(c.sprites[i].name);
				if (!e || !e->hasPoints)
					continue;
				// A pin holds a hat touched on the page showing in its place, whatever it is now.
				const bool pinned = g.reviewPinned.count(c.sprites[i].name) != 0;
				if (e->status == Hat::Status_Auto || pinned)
					r.order.push_back((int)i);
			}
			std::stable_sort(r.order.begin(), r.order.end(), [&](int a, int b) { return r.entries[a]->confidence < r.entries[b]->confidence; });
		}
		return r.order;
	}

	ImU32 ConfidenceColour(float conf)
	{
		return conf >= 0.70f ? IM_COL32(110, 220, 130, 255) : (conf >= 0.50f ? IM_COL32(240, 200, 80, 255) : IM_COL32(255, 110, 100, 255));
	}

	// What each review action teaches Learn & re-place (a "(?)" with the explanation on hover).
	void LearnHelp()
	{
		ImGui::TextDisabled("(?) what teaches the learner");
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip(
				"Learn & re-place learns from everything you did, then re-places every hat not done yet:\n"
				"\n"
				"  Accept (Enter page, K one)    the hat is right: a keyframe (copied to heads drawn alike) and a good example.\n"
				"  Click / X (wrong)             a bad example; that hat is never offered on that sprite again.\n"
				"  Ctrl+Enter (page wrong)       every hat on the page not touched yet is wrong.\n"
				"  Drag / size / turn a hat      your hat is a keyframe and a good example; the automatic one it\n"
				"                                replaced is a near miss (\"close, but not that\").\n"
				"  H, Page has no heads          no hat there; teaches nothing.\n"
				"  B  different body             the head here is drawn at another size (Golden Tager, close-up cut-ins).\n"
				"                                Its hats are learned from and copied only among sprites marked B, and never\n"
				"                                change the usual hat size. Shift+B: the whole animation. Hats under half or\n"
				"                                over twice the usual size count as B on their own (with their animation).\n"
				"  N  don't learn from it        keeps the sprite's hat, but nothing is learned or copied from it\n"
				"                                (a one-off you don't want spread). Shift+N: the whole animation.\n"
				"\n"
				"Every action is undoable (Ctrl+Z) and logged per sprite: Ctrl+H (or right-click > History) shows a\n"
				"sprite's whole history with Restore on any version, and the History window's Recent tab lists what\n"
				"you just did, with Revert on each.\n"
				"\n"
				"Hats coming out the wrong size? Mark the sprites with the odd-sized heads B (or N), and accept or fix a\n"
				"few ordinary ones: the size of a hat follows the keyframe head it matched, at that head's own scale.\n"
				"The %% on each hat is how likely you are to accept it.");
	}

	bool g_logCells = false;    // TestLink hat.cells: log the page's cells and handles once

	// A click on a tile (no drag) marks it wrong a moment later, once it is clearly not the first half of
	// a double-click (which opens the sprite in the editor instead).
	struct PendingClick { std::string sprite; double time = 0.0; } g_pendingClick;
	void FlushPendingClick(Hat::CharacterData& d, bool now)
	{
		if (g_pendingClick.sprite.empty())
			return;
		if (!now && ImGui::GetTime() - g_pendingClick.time < ImGui::GetIO().MouseDoubleClickTime)
			return;
		const std::string s = g_pendingClick.sprite;
		g_pendingClick = PendingClick();
		ToggleWrong(d, s);
	}

	// Pins (hats touched on the page showing) last only while their page shows: leaving the grid,
	// turning the page or a new Propagate / Learn lets them go.
	void ReleaseReviewPins()
	{
		g.reviewPinned.clear();
		g_vd = ViewDrag();
		g_pendingClick = PendingClick();
		g_reviewOrder.c = nullptr;
	}

	void ReleaseReviewMarks()
	{
		ReleaseReviewPins();
		g.gridSelected.clear();
	}

	// The page's automatic hats not touched yet: accepted (0), no head (1) or wrong (2), as one edit.
	void PageAction(const HatSprites::Character& c, Hat::CharacterData& d, const std::vector<int>& order, int first, int last, int kind)
	{
		FlushPendingClick(d, true);
		g_vd = ViewDrag();
		Edit edit;
		int changed = 0, kept = 0;
		for (int k = first; k < last; ++k)
		{
			const std::string& name = c.sprites[order[k]].name;
			const Entry e = CurrentEntry(d, name);
			if (e.status != Hat::Status_Auto || !e.hasPoints)
			{
				++kept;   // worked on already: stays as it is
				continue;
			}
			Entry n = e;
			n.status = kind == 0 ? Hat::Status_Done : kind == 1 ? Hat::Status_Hidden : Hat::Status_Suggested;
			Change& ch = Set(d, edit, name, n);
			if (kind == 2)
			{
				ch.rejected = 1;
				ch.rej = e.p;
			}
			++changed;
		}
		static const char* const kWhat[] = { "page:accept", "page:nohead", "page:wrong" };
		Commit(d, std::move(edit), kWhat[kind]);
		ReleaseReviewPins();   // the touched ones leave the order with their page
		char msg[160];
		static const char* const kDone[] = { "Accepted", "Marked no head:", "Marked wrong:" };
		sprintf_s(msg, "%s %d hats, %d you worked on kept as they are (Ctrl+Z undoes it)", kDone[kind], changed, kept);
		Message(msg);
		LOG(1, "[HatEditor] %s review %s: %d hats, %d kept\n", c.tag.c_str(), kWhat[kind], changed, kept);
	}

	void DrawReview(const HatSprites::Character& c, Hat::CharacterData& d, ImVec2 size, bool keysOk)
	{
		const float em = LabUi::Em();
		const ImGuiIO& io = ImGui::GetIO();
		FlushPendingClick(d, false);
		const std::vector<int>& order = AutoOrder(c, d);
		int toGo = 0;
		for (int i : order)
			toGo += g_status.status.size() == c.sprites.size() && g_status.status[i] == Hat::Status_Auto;
		ImGui::AlignTextToFramePadding();
		ImGui::Text("Review: %d automatic hats to go, least sure first", toGo);
		ImGui::SameLine(0.0f, 12.0f * em);
		int pageAction = -1;
		if (ImGui::Button("Accept page (Enter)") || g.reviewAccept)
			pageAction = 0;
		g.reviewAccept = false;
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Every automatic hat on this page you have not touched becomes done.\nThe ones you marked wrong, hid, adjusted or accepted stay as they are.");
		ImGui::SameLine();
		// The least sure hats are mostly on sprites without a head (effects, objects, cut-in
		// backgrounds): a page of those goes in one go the other way round.
		if (ImGui::Button("Page has no heads (Shift+Enter)") || g.reviewNoHeads)
			pageAction = 1;
		g.reviewNoHeads = false;
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Every automatic hat on this page you have not touched is hidden (no head there).\nThe ones you marked wrong, adjusted or accepted stay as they are.");
		ImGui::SameLine();
		ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(120, 40, 40, 255));
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(160, 50, 50, 255));
		const bool wrongPage = ImGui::Button("Mark page wrong (Ctrl+Enter)") || g.reviewWrongPage;
		g.reviewWrongPage = false;
		ImGui::PopStyleColor(2);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Every automatic hat on this page you have not touched is marked wrong (never offered again;\nto fix by hand or by the next Learn). The ones you worked on stay as they are. Ctrl+Z undoes it.");
		int toFix = 0;
		for (size_t i = 0; i < c.sprites.size(); ++i)
			if (g_status.status.size() == c.sprites.size() && g_status.status[i] == Hat::Status_Suggested)
				++toFix;
		if (toFix > 0)
		{
			char label[64];
			sprintf_s(label, "Fix the %d marked wrong", toFix);
			ImGui::SameLine();
			if (ImGui::Button(label))
			{
				FlushPendingClick(d, true);
				g.review = false;
				g.fixing = true;
				g.needsCheckOnly = true;
				GoNextNeedsCheck(c, d);
				g.frameView = true;
				return;
			}
		}
		// Second row: undo, history, the view's sliders; then the keys.
		if (ImGui::Button("Undo##rv")) UndoRedo(d, true);
		ImGui::SameLine();
		if (ImGui::Button("Redo##rv")) UndoRedo(d, false);
		ImGui::SameLine();
		if (ImGui::Button("History (Ctrl+H)##rv"))
		{
			g.historyOpen = !g.historyOpen;
			g.historyFollow = true;
		}
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Every sprite's whole history (Restore any version) and the edits you just made (Revert any of them).");
		ImGui::SameLine();
		if (ImGui::Button("Back to the editor (Esc)"))
			g.review = false;
		ImGui::SameLine(0.0f, 12.0f * em);
		ImGui::SetNextItemWidth(120.0f * em);
		ImGui::SliderFloat("##hat_cell", &g.reviewCell, kReviewCellMin, kReviewCellMax, "tiles %.0f", ImGuiSliderFlags_Logarithmic);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Tile size (Ctrl+wheel over the grid zooms too). Small tiles show hundreds of hats at once;\n"
				"every tile is the full editor at any size: drag its dots, wheel, keys, right-click for everything.");
		ImGui::SameLine();
		ImGui::SetNextItemWidth(100.0f * em);
		ImGui::SliderFloat("##hat_opacity", &g.hatOpacity, 0.2f, 1.0f, "hat %.2f");
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("How solid the hats are drawn here (see the head through them)");
		ImGui::SameLine(0.0f, 10.0f * em);
		LearnHelp();
		if (ImGui::GetTime() - g.messageTime < 4.0)
		{
			ImGui::SameLine(0.0f, 12.0f * em);
			ImGui::TextColored(ImVec4(0.6f, 0.85f, 1.0f, 1.0f), "%s", g.lastMessage.c_str());
		}
		ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(170, 175, 190, 255));
		ImGui::TextWrapped("On the tile under the mouse, as in the editor: click or X wrong   K accept   H no head   B different body   N don't learn "
			"(Shift: whole animation)   drag dots: brim edges, brim middle, tip, ring turns; drag elsewhere moves (Shift: fine)   wheel / [ ] size   Q E turn   "
			"arrows nudge   C copy previous   V to rest of animation   Shift+V to next N   R re-suggest   Ctrl+H history   right-click: all of it   "
			"double-click: open   |   Ctrl+wheel zoom   Enter accept page   Shift+Enter no heads   Ctrl+Enter page wrong   PgDn/PgUp pages   Ctrl+Z/Y undo/redo");
		ImGui::PopStyleColor();

		const ImVec2 p0 = ImGui::GetCursorScreenPos();
		const ImVec2 avail = ImGui::GetContentRegionAvail();
		g.reviewCell = (std::max)(kReviewCellMin, (std::min)(kReviewCellMax, g.reviewCell));
		const float cell = g.reviewCell * em;
		const bool bake = g.reviewCell < kReviewCellEdit;   // small tiles: the hat is drawn into the tile's picture
		const bool bigCells = g.reviewCell >= 90.0f, midCells = g.reviewCell >= 56.0f;
		const int cols = (std::max)(1, (int)(avail.x / cell));
		const int rows = (std::max)(1, (int)(avail.y / cell));
		const int perPage = cols * rows;
		const int total = (int)order.size();
		const int skipBefore = g.reviewSkip;
		const bool keysFree = keysOk && g_vd.sprite.empty();
		if (keysFree && ImGui::IsKeyPressed(ImGuiKey_PageDown)) g.reviewSkip += perPage;
		if (keysFree && ImGui::IsKeyPressed(ImGuiKey_PageUp)) g.reviewSkip -= perPage;
		if (keysFree && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) g.review = false;
		if (keysFree && io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_Z, true)) { FlushPendingClick(d, true); UndoRedo(d, !io.KeyShift); }
		else if (keysFree && io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_Y, true)) { FlushPendingClick(d, true); UndoRedo(d, false); }
		// After a zoom the hat that was under the mouse stays on the page.
		if (g.reviewAnchor >= 0)
		{
			if (g.reviewAnchor < g.reviewSkip || g.reviewAnchor >= g.reviewSkip + perPage)
				g.reviewSkip = (std::max)(0, g.reviewAnchor - perPage / 2);
			g.reviewAnchor = -1;
		}
		g.reviewSkip = (std::max)(0, (std::min)(g.reviewSkip, total > 0 ? ((total - 1) / perPage) * perPage : 0));
		if (g.reviewSkip != skipBefore)
		{
			FlushPendingClick(d, true);
			ReleaseReviewPins();   // (their page is gone)
		}
		const int first = g.reviewSkip, last = (std::min)(total, first + perPage);
		if (total == 0)
		{
			ImGui::Dummy(ImVec2(1.0f, 20.0f * em));
			ImGui::TextDisabled("No automatic hats to review. Accept or place some hats, then Propagate.");
			return;
		}
		const float cw = avail.x / cols, ch = (std::min)(cell, avail.y / rows);
		ImGui::InvisibleButton("##hat_review", ImVec2(avail.x, ch * rows), ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight);
		const bool hovered = ImGui::IsItemHovered();
		ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY);   // the wheel sizes the hat under it (or zooms), it does not scroll
		int hot = -1;
		if (hovered)
		{
			const int cx = (int)((io.MousePos.x - p0.x) / cw), cy = (int)((io.MousePos.y - p0.y) / ch);
			if (cx >= 0 && cx < cols && cy >= 0 && cy < rows && first + cy * cols + cx < last)
				hot = first + cy * cols + cx;
		}
		// A handle of the tile that was under the mouse can stick out over its neighbours (small tiles,
		// big hats): near one of them, that tile keeps the mouse, so every handle can be grabbed.
		static std::string s_lastHot;
		static ImVec2 s_lastHandles[5];
		static int s_lastHandleCount = 0;
		static float s_lastHitR = 0.0f;
		if (hovered && !s_lastHot.empty() && g_vd.sprite.empty())
			for (int h = 0; h < s_lastHandleCount; ++h)
			{
				const float dx = io.MousePos.x - s_lastHandles[h].x, dy = io.MousePos.y - s_lastHandles[h].y;
				if (dx * dx + dy * dy > s_lastHitR * s_lastHitR)
					continue;
				for (int k = first; k < last; ++k)
					if (c.sprites[order[k]].name == s_lastHot) { hot = k; break; }
				break;
			}
		// Ctrl+wheel: zoom.
		if (hovered && io.MouseWheel != 0.0f && io.KeyCtrl)
		{
			g.reviewCell = (std::max)(kReviewCellMin, (std::min)(kReviewCellMax, g.reviewCell * std::pow(1.15f, io.MouseWheel)));
			g.reviewAnchor = hot;
		}
		// While a tile is pressed it keeps the mouse, wherever the mouse goes.
		int active = -1;
		if (!g_vd.sprite.empty())
		{
			for (int k = first; k < last; ++k)
				if (c.sprites[order[k]].name == g_vd.sprite) { active = k; break; }
			if (active < 0)
				g_vd = ViewDrag();
			else
				hot = active;
		}
		if (hot >= 0)
			g.gridSelected = c.sprites[order[hot]].name;
		// The tile the keys act on: the one under the mouse, else the last one that was.
		int target = hot;
		if (target < 0 && !g.gridSelected.empty())
			for (int k = first; k < last; ++k)
				if (c.sprites[order[k]].name == g.gridSelected) { target = k; break; }
		if (hot >= 0 && g.historyFollow)
			g.historySprite = c.sprites[order[hot]].name;
		g_hatBudget = midCells ? 16 : 48;
		for (IDirect3DTexture9* t : g_cellPics.graveyard)
			t->Release();   // replaced last frame (that frame has been rendered)
		g_cellPics.graveyard.clear();
		g_gridMade = 0;
		g_gridDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(4);
		ImDrawList* dl = ImGui::GetWindowDrawList();
		std::string cellsLog;
		const float pad = midCells ? 2.0f : 1.0f;
		// (what the page costs, logged by hat.cells: the cut-outs, the hats, the whole loop)
		double tSprite = 0.0, tHat = 0.0;
		const auto tLoop = std::chrono::steady_clock::now();
		// Three layers (backgrounds, pictures, marks), so the pictures of hundreds of cells are
		// drawn together from the same few textures (a few draw calls, not three per cell).
		dl->ChannelsSplit(3);
		dl->ChannelsSetCurrent(1);
		PaletteThumbnails::BeginPointSampling(dl);
		// The learner's marks per sprite, from the (small) sets: no set lookups per cell.
		enum { M_Body = 1, M_NoLearn = 2, M_Pinned = 4 };
		static std::vector<unsigned char> marks;
		static std::unordered_map<std::string, int> spriteIndex;
		static const HatSprites::Character* indexed = nullptr;
		if (indexed != &c)
		{
			indexed = &c;
			spriteIndex.clear();
			for (size_t i = 0; i < c.sprites.size(); ++i)
				spriteIndex[c.sprites[i].name] = (int)i;
		}
		marks.assign(c.sprites.size(), 0);
		auto markAll = [&](const std::set<std::string>& names, unsigned char bit) {
			for (const std::string& nm : names)
			{
				auto it = spriteIndex.find(nm);
				if (it != spriteIndex.end())
					marks[it->second] |= bit;
			}
		};
		markAll(d.body, M_Body);
		markAll(d.noLearn, M_NoLearn);
		markAll(g.reviewPinned, M_Pinned);
		SpriteView hotView;
		bool hotViewSet = false;
		const float W = g_status.hatW;
		for (int k = first; k < last; ++k)
		{
			const HatSprites::Sprite& sp = c.sprites[order[k]];
			const Entry* e = g_reviewOrder.entries[order[k]];
			if (!e)
				continue;
			const int slot = k - first;
			const ImVec2 a(p0.x + (slot % cols) * cw + pad, p0.y + (slot / cols) * ch + pad);
			const ImVec2 b(a.x + cw - 2.0f * pad, a.y + ch - 2.0f * pad);
			const unsigned char m = marks[order[k]];
			const bool pending = g_pendingClick.sprite == sp.name;
			const bool wrong = MarkedWrong(d, sp.name, *e) != pending;
			const bool hidden = e->status == Hat::Status_Hidden;
			const bool adjusted = e->status == Hat::Status_Done && !e->ai;
			const bool accepted = e->status == Hat::Status_Done && e->ai;
			const bool body = (m & M_Body) != 0, noLearn = (m & M_NoLearn) != 0;
			dl->ChannelsSetCurrent(0);
			dl->AddRectFilled(a, b, k == hot ? IM_COL32(58, 62, 78, 255) : IM_COL32(40, 42, 50, 255), midCells ? 4.0f : 1.0f);
			dl->ChannelsSetCurrent(1);
			if (!bake)
				dl->PushClipRect(a, b, true);   // (small cells draw only their visible part: no clip, one draw call for them all)
			// The head big enough to judge: a view three brims wide around the brim, every cell at
			// the same scale (the character's usual hat), so a hat too small or too big shows. The
			// view stays put while its hat is dragged.
			const bool moving = Dragging(sp.name);
			const Placement& p = moving ? g_vd.live : e->p;
			const Placement& framed = (k == active) ? g_vd.start : e->p;
			const Vec centre = (framed.brimL + framed.brimR) * 0.5f;
			const float scale = (std::min)(b.x - a.x, b.y - a.y) / (W * 3.2f);
			const ImVec2 mid((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f);
			SpriteView v;
			v.sprite = order[k];
			v.entry = e;
			v.a = a; v.b = b;
			v.mid = ImVec2(mid.x, mid.y + W * 0.25f * scale);
			v.centre = centre;
			v.scale = scale;
			auto S = [&](Vec q) { return v.S(q); };
			Vec tx0, tsize;
			// The tile's picture: the sprite around the hat (its own small texture), with the hat
			// drawn in where tiles are small; only the part inside the tile is drawn.
			const auto tt0 = std::chrono::steady_clock::now();
			if (ImTextureID tex = CellPictureFor(c, order[k], p, !hidden && bake && !moving, centre, W, scale, &tx0, &tsize))
			{
				const float vx0 = (std::max)(tx0.x, centre.x + (a.x - mid.x) / scale), vx1 = (std::min)(tx0.x + tsize.x, centre.x + (b.x - mid.x) / scale);
				const float vy0 = (std::max)(tx0.y, centre.y - W * 0.25f + (a.y - mid.y) / scale), vy1 = (std::min)(tx0.y + tsize.y, centre.y - W * 0.25f + (b.y - mid.y) / scale);
				if (vx1 > vx0 && vy1 > vy0)
					dl->AddImage(tex, S(Vec(vx0, vy0)), S(Vec(vx1, vy1)), ImVec2((vx0 - tx0.x) / tsize.x, (vy0 - tx0.y) / tsize.y),
						ImVec2((vx1 - tx0.x) / tsize.x, (vy1 - tx0.y) / tsize.y));
			}
			else if (midCells)
				dl->AddText(ImVec2(mid.x - 8.0f, mid.y), IM_COL32(150, 150, 160, 255), "...");
			const auto tt1 = std::chrono::steady_clock::now();
			tSprite += std::chrono::duration<double, std::milli>(tt1 - tt0).count();
			if (!hidden && !bake && !moving)
				DrawHatTexture(dl, c.tag, sp.name, p, S, g.hatOpacity);   // the hat the game will draw, see-through
			tHat += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tt1).count();
			if (k == hot)
			{
				// The full editor on this tile (drawn on top of the page, below).
				v.hot = hovered || k == active;
				v.grid = true;
				v.dragAnywhere = true;
				v.hat = HatDraw_None;   // (drawn above; a moving hat the view draws itself)
				v.hatAlpha = g.hatOpacity;
				const float size = (std::min)(b.x - a.x, b.y - a.y);
				v.handleR = (std::max)(2.5f, (std::min)(4.0f * em, size * 0.035f));
				v.hitR = (std::max)(v.handleR * 1.8f, (std::min)(7.0f * em, size * 0.12f));
				v.ring = (std::min)(16.0f * em, size * 0.22f);
				hotView = v;
				hotViewSet = true;
			}
			if (g_logCells)
			{
				char line[256];
				const ImVec2 bl = S(p.brimL), br = S(p.brimR), cv = S(p.curve), tp = S(p.tip);
				sprintf_s(line, "[HatEditor] cell %s %.0f %.0f %.0f %.0f brimL %.0f %.0f brimR %.0f %.0f curve %.0f %.0f tip %.0f %.0f scale %.3f\n", sp.name.c_str(),
					a.x, a.y, b.x, b.y, bl.x, bl.y, br.x, br.y, cv.x, cv.y, tp.x, tp.y, scale);
				cellsLog += line;
			}
			if (!bake)
				dl->PopClipRect();
			dl->ChannelsSetCurrent(2);
			// The marks: words where the tiles have room, coloured corners where they do not.
			const ImU32 bodyCol = IM_COL32(255, 150, 40, 255), noLearnCol = IM_COL32(150, 150, 165, 255);
			if (bigCells)
			{
				if (adjusted)
				{
					// Moved by hand: yours now (done), and a lesson for the next Learn.
					const ImVec2 t = ImGui::CalcTextSize("hand");
					const ImVec2 at(a.x + 3.0f, b.y - t.y - 4.0f);
					dl->AddRectFilled(at, ImVec2(at.x + t.x + 6.0f, at.y + t.y + 1.0f), IM_COL32(40, 150, 80, 235), 3.0f);
					dl->AddText(ImVec2(at.x + 3.0f, at.y), IM_COL32(255, 255, 255, 255), "hand");
				}
				else if (e->ai)
					AiBadge(dl, ImVec2(a.x + 3.0f, b.y - AiBadgeSize().y - 3.0f), accepted);
				const char* mark = body ? (noLearn ? "body, no learn" : "body") : (noLearn ? "no learn" : nullptr);
				if (mark)
				{
					const ImVec2 t = ImGui::CalcTextSize(mark);
					const ImVec2 at(b.x - t.x - 9.0f, b.y - t.y - 4.0f);
					dl->AddRectFilled(at, ImVec2(at.x + t.x + 6.0f, at.y + t.y + 1.0f), body ? IM_COL32(150, 80, 10, 235) : IM_COL32(60, 60, 72, 235), 3.0f);
					dl->AddText(ImVec2(at.x + 3.0f, at.y), IM_COL32(255, 255, 255, 255), mark);
				}
			}
			else
			{
				const float r = (std::max)(2.0f, (std::min)(5.0f, (b.x - a.x) * 0.08f));
				if (body) dl->AddCircleFilled(ImVec2(b.x - r - 1.0f, b.y - r - 1.0f), r, bodyCol);
				if (noLearn) dl->AddCircleFilled(ImVec2(b.x - 3.0f * r - 2.0f, b.y - r - 1.0f), r, noLearnCol);
				if (adjusted) dl->AddCircleFilled(ImVec2(a.x + r + 1.0f, b.y - r - 1.0f), r, IM_COL32(40, 190, 90, 255));
				else if (accepted) dl->AddCircleFilled(ImVec2(a.x + r + 1.0f, b.y - r - 1.0f), r, IM_COL32(120, 84, 230, 255));
			}
			const bool gray = adjusted || accepted || hidden;
			if (midCells)
			{
				char conf[16];
				sprintf_s(conf, "%.0f%%", e->confidence * 100.0f);
				dl->AddRectFilled(a, ImVec2(a.x + ImGui::CalcTextSize(conf).x + 6.0f, a.y + ImGui::GetTextLineHeight() + 2.0f), IM_COL32(0, 0, 0, 170), 3.0f);
				dl->AddText(ImVec2(a.x + 3.0f, a.y + 1.0f), gray ? IM_COL32(150, 150, 160, 255) : ConfidenceColour(e->confidence), conf);
			}
			else   // the confidence as a bar along the top
				dl->AddRectFilled(a, ImVec2(a.x + (b.x - a.x) * (std::max)(0.1f, e->confidence), a.y + 3.0f),
					gray ? IM_COL32(150, 150, 160, 255) : ConfidenceColour(e->confidence));
			const float xs = (std::min)(16.0f, (b.x - a.x) * 0.3f);
			const float rr = midCells ? 4.0f : 1.0f;
			if (wrong)
			{
				dl->AddRect(a, b, IM_COL32(255, 70, 60, 255), rr, 0, midCells ? 3.0f : 2.0f);
				dl->AddLine(ImVec2(b.x - xs - 6.0f, a.y + 6.0f), ImVec2(b.x - 6.0f, a.y + xs + 6.0f), IM_COL32(255, 70, 60, 255), midCells ? 3.0f : 2.0f);
				dl->AddLine(ImVec2(b.x - 6.0f, a.y + 6.0f), ImVec2(b.x - xs - 6.0f, a.y + xs + 6.0f), IM_COL32(255, 70, 60, 255), midCells ? 3.0f : 2.0f);
			}
			else if (hidden)
			{
				dl->AddRectFilled(a, b, IM_COL32(20, 20, 24, 170), rr);
				if (midCells)
					dl->AddText(ImVec2(a.x + 6.0f, b.y - ImGui::GetTextLineHeight() - 4.0f), IM_COL32(220, 220, 230, 255), "no head");
			}
			else if (adjusted)
				dl->AddRect(a, b, IM_COL32(80, 210, 120, 255), rr, 0, 2.0f);
			else if (accepted)
				dl->AddRect(a, b, IM_COL32(150, 110, 255, 255), rr, 0, 2.0f);
			if (k == hot)
				dl->AddRect(a, b, IM_COL32(140, 180, 255, 255), rr, 0, 2.0f);
			else if (k == target)
				dl->AddRect(a, b, IM_COL32(140, 180, 255, 140), rr, 0, 1.0f);
		}
		// The tile under the mouse (or being dragged): the editor's skeleton, handles and mouse, on top.
		ViewEvent ev = View_None;
		s_lastHot.clear();
		s_lastHandleCount = 0;
		if (hotViewSet)
		{
			ev = SpriteViewDraw(c, d, hotView, dl);   // (a moving hat it draws itself; the tile's picture has none then)
			s_lastHot = c.sprites[hotView.sprite].name;
			s_lastHandleCount = hotView.handleCount;
			s_lastHitR = hotView.hitR;
			for (int h = 0; h < hotView.handleCount; ++h)
				s_lastHandles[h] = hotView.handleAt[h];
		}
		dl->ChannelsSetCurrent(1);
		PaletteThumbnails::EndPointSampling(dl);
		dl->ChannelsMerge();
		if (g_logCells)
		{
			g_logCells = false;
			LOG(1, "[HatEditor] review page %d-%d of %d, %d x %d cells (cell %.0f, %s): %.2f ms (cut-outs %.2f, hats %.2f, %d made, last %s)\n%s", first, last, total,
				cols, rows, g.reviewCell, bake ? "baked" : "textures",
				std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tLoop).count(), tSprite, tHat, g_gridMade, g_lastMade, cellsLog.c_str());
		}
		if (hotViewSet)
		{
			const std::string name = c.sprites[hotView.sprite].name;
			if (ev == View_Click)
			{
				if (g_pendingClick.sprite != name)
					FlushPendingClick(d, true);
				if (g_pendingClick.sprite == name)
					g_pendingClick = PendingClick();   // (clicked again, slowly: not wrong after all)
				else
				{
					g_pendingClick.sprite = name;
					g_pendingClick.time = ImGui::GetTime();
				}
			}
			else if (ev == View_DoubleClick)
			{
				g_pendingClick = PendingClick();
				FlushPendingClick(d, true);
				g.review = false;
				Select(name);
				g.frameView = true;
				return;
			}
			else if (ev == View_Menu)
			{
				FlushPendingClick(d, true);
				g.menuSprite = name;
				g.openMenu = true;
			}
			else if (hot >= 0 && g_vd.sprite.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
			{
				// Tooltips only once the mouse rests (they would cover the next tiles' heads while working).
				const Entry* he = hotView.entry;
				ImGui::SetTooltip("%s   %.0f%% likely right%s%s\nclick / X: wrong   K: accept   H: no head   B: different body   N: don't learn   drag: move the hat\n"
					"right-click: every action   Ctrl+H: history   double-click: open",
					name.c_str(), he ? he->confidence * 100.0f : 0.0f, d.body.count(name) ? "   (different body)" : "", d.noLearn.count(name) ? "   (not learned from)" : "");
			}
		}
		// The keys act on the tile under the mouse (or the last one that was).
		if (keysFree && target >= 0 && !ImGui::IsPopupOpen("##hat_actions"))
		{
			const int before = (int)g.undo.size();
			FlushPendingClick(d, false);
			SpriteKeys(c, d, order[target], true);
			(void)before;
		}
		if (keysFree && (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false)))
		{
			if (io.KeyCtrl)
			{
				if (g_vd.sprite.empty())
					g.confirmWrongPage = true;
			}
			else
				pageAction = io.KeyShift ? 1 : 0;
		}
		if (wrongPage)
			g.confirmWrongPage = true;
		if (g.confirmWrongPage)
		{
			// Asks first when the page has hats worked on (the touched ones are kept either way).
			int worked = 0, untouched = 0;
			for (int k = first; k < last; ++k)
			{
				const Entry* e = g_reviewOrder.entries[order[k]];
				if (e && e->status == Hat::Status_Auto && g_pendingClick.sprite != c.sprites[order[k]].name) ++untouched;
				else ++worked;
			}
			if (worked == 0 || g.wrongPageForce)
			{
				g.confirmWrongPage = false;
				g.wrongPageForce = false;
				pageAction = 2;
			}
			else
			{
				ImGui::OpenPopup("Mark page wrong?##hat_wrongpage");
				g.confirmOpenedFrame = ImGui::GetFrameCount();   // (the Enter that opened it must not answer it)
				g.confirmWrongPage = false;
			}
		}
		ImGui::SetNextWindowPos(ImVec2(p0.x + avail.x * 0.5f, p0.y + avail.y * 0.4f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
		if (ImGui::BeginPopupModal("Mark page wrong?##hat_wrongpage", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
		{
			int worked = 0, untouched = 0;
			for (int k = first; k < last; ++k)
			{
				const Entry* e = g_reviewOrder.entries[order[k]];
				if (e && e->status == Hat::Status_Auto) ++untouched;
				else ++worked;
			}
			ImGui::Text("Mark the %d hats on this page you have not touched wrong?", untouched);
			ImGui::TextDisabled("The %d you worked on (adjusted, accepted, marked) stay as they are. Ctrl+Z undoes it.", worked);
			const bool keys = ImGui::GetFrameCount() > g.confirmOpenedFrame + 1 && !io.KeyCtrl;
			if (ImGui::Button("Mark them wrong (Enter)") || (keys && (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false))))
			{
				pageAction = 2;
				ImGui::CloseCurrentPopup();
			}
			ImGui::SameLine();
			if (ImGui::Button("Cancel (Esc)") || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
				ImGui::CloseCurrentPopup();
			ImGui::EndPopup();
		}
		if (pageAction >= 0)
			PageAction(c, d, order, first, last, pageAction);
		(void)size;
	}

	// ---- the in-game transform ---------------------------------------------------------------

	const float kWorldScale = 0.346f;   // HitboxOverlay's m_scale: game units/1000 -> its world

	ImVec2 Project(float x, float y)
	{
		D3DXVECTOR3 in(x, y, 0.0f), out;
		D3DVIEWPORT9 vp;
		g_interfaces.pD3D9ExWrapper->GetViewport(&vp);
		D3DXMATRIX world;
		D3DXMatrixIdentity(&world);
		D3DXVec3Project(&out, &in, &vp, g_gameVals.projMatrix, g_gameVals.viewMatrix, &world);
		ImVec2 p(out.x, out.y);
		// Same as HitboxOverlay::fixAspectRatio: the game's Keep Aspect Ratio box, then where the
		// mod placed the picture (ScreenScaling).
		const ImGuiIO& io = ImGui::GetIO();
		float w = io.DisplaySize.x, h = io.DisplaySize.y;
		const bool placed = ScreenScaling::GameSize(w, h);
		const float ratio = w / h, keep = 5.0f / 3.0f;
		if (*(const int*)(GetBbcfBaseAdress() + 0x65A5E4) == 1)
		{
			if (ratio > keep) p.x = p.x / (w / (h * keep)) + (w - h * keep) / 2.0f;
			else if (ratio < keep) p.y = p.y / (h / (w / keep)) + (h - w / keep) / 2.0f;
		}
		if (placed)
			ScreenScaling::MapToScreen(p.x, p.y);
		return p;
	}

	// Sprite space -> screen, the way Entity_BuildDrawList (0x59F630) places the sprite: scaled and
	// turned about the rotation pivot (CharData+0x29C/0x2A0), mirrored when facing right, moved to
	// the entity's position (the same position HitboxOverlay draws boxes at), then the camera.
	struct GameTransform
	{
		float posX = 0.0f, posY = 0.0f;   // pixels, y up
		float scaleX = 1.0f, scaleY = 1.0f, c = 1.0f, s = 0.0f;
		float pivotX = 0.0f, pivotY = 0.0f;
		bool facingLeft = true;
		ImVec2 ToScreen(float sx, float sy) const
		{
			const float f = facingLeft ? 1.0f : -1.0f;
			float x = sx, y = -sy;   // y up
			const float px = f * pivotX, py = pivotY;
			x = (x - px) * scaleX;
			y = (y - py) * scaleY;
			float rx = x * c - y * s + px, ry = x * s + y * c + py;
			if (!facingLeft) rx = -rx;
			return Project((posX + rx) * kWorldScale, (posY + ry) * kWorldScale);
		}
	};

	// spriteOffset: the caller moves the hat by the measured sprite offset (HatRenderer::SpriteOffset),
	// so the entity's own position is used; otherwise offsetX_1 (+0x274, the same offset in world
	// units, signed by facing) is taken back out of the position.
	GameTransform TransformOf(const CharData* e, bool spriteOffset = false)
	{
		GameTransform t;
		t.posX = (e->position_x_dupe - (spriteOffset ? 0 : e->offsetX_1) + e->offsetX_2) / 1000.0f;
		t.posY = (e->position_y_dupe + e->offsetY_2) / 1000.0f;
		t.scaleX = e->scaleX / 1000.0f;
		t.scaleY = e->scaleY / 1000.0f;
		t.facingLeft = e->facingLeft != 0;
		const float rad = (e->rotationDegrees / 1000.0f) * 3.14159265f / 180.0f;
		t.c = std::cos(rad);
		t.s = std::sin(rad);
		if (g.usePivot)
		{
			t.pivotX = *(const int*)((const char*)e + 0x29C) / 1000.0f;
			t.pivotY = *(const int*)((const char*)e + 0x2A0) / 1000.0f;
		}
		return t;
	}

	// The hat's pixels through a transform that may turn and mirror them: a quad per run.
	void DrawBitmapTransformed(ImDrawList* dl, const Hat::Bitmap& b, const GameTransform& t, float ox = 0.0f, float oy = 0.0f)
	{
		const ImDrawListFlags flags = dl->Flags;
		dl->Flags &= ~(ImDrawListFlags_AntiAliasedFill | ImDrawListFlags_AntiAliasedLines);   // no seams between runs
		for (int j = 0; j < b.h; ++j)
		{
			int i = 0;
			while (i < b.w)
			{
				const unsigned int c = b.px[(size_t)j * b.w + i];
				int e = i + 1;
				while (e < b.w && b.px[(size_t)j * b.w + e] == c)
					++e;
				if (c)
				{
					const float x0 = (float)(b.x0 + i) + ox, x1 = (float)(b.x0 + e) + ox, y0 = (float)(b.y0 + j) + oy, y1 = y0 + 1.0f;
					dl->AddQuadFilled(t.ToScreen(x0, y0), t.ToScreen(x1, y0), t.ToScreen(x1, y1), t.ToScreen(x0, y1), c);
				}
				i = e;
			}
		}
		dl->Flags = flags;
	}

	struct PlayerCache { std::string sprite; Placement p; Hat::Style style = Hat::Style_Santa; bool valid = false; Hat::Bitmap bitmap; };
	PlayerCache g_players[2];

	// Where the editor's frame time goes, logged every 5 s while it is open (dev tool: the game
	// must keep 60 fps with it up).
	struct Profile
	{
		static const int kSections = 8;
		double total[kSections] = {};
		LARGE_INTEGER last = {};
		int frames = 0;
		double since = 0.0;
		void Start() { QueryPerformanceCounter(&last); }
		void Lap(int section)
		{
			LARGE_INTEGER now, f;
			QueryPerformanceCounter(&now);
			QueryPerformanceFrequency(&f);
			total[section] += (now.QuadPart - last.QuadPart) * 1000.0 / f.QuadPart;
			last = now;
		}
		void EndFrame(double time)
		{
			++frames;
			if (time - since < 5.0)
				return;
			LOG(1, "[HatEditor] ms per frame: top %.2f keys %.2f list %.2f canvas %.2f hat %.2f strip %.2f help %.2f ingame %.2f (%d frames)\n",
				total[0] / frames, total[1] / frames, total[2] / frames, total[3] / frames, total[4] / frames, total[5] / frames,
				total[6] / frames, total[7] / frames, frames);
			for (double& t : total) t = 0.0;
			frames = 0;
			since = time;
		}
	} g_prof;

	// ---- TestLink commands (screenshots and tests, focus-free) ------------------------------

	int g_focusedFrame = -10;
	int g_hold[2] = {};
	std::string g_holdAction[2];
	int g_shotIn = -1;
	int g_pose[2][3] = {};   // rotation, scale, frames left (hat.pose)
	std::string g_shotPath;   // the last frame the window had the keyboard
	bool g_registered = false;
	void RegisterCommands()
	{
		if (g_registered || !TestLink::TestCopy())
			return;
		g_registered = true;
		auto window = []() { return WindowManager::GetInstance().GetWindowContainer()->GetWindow(WindowType_HatEditor); };
		TestLink::RegisterCommand("hat.open", [window](const std::string&) { if (IWindow* w = window()) w->Open(); });
		TestLink::RegisterCommand("hat.close", [window](const std::string&) { if (IWindow* w = window()) w->Close(); });
		TestLink::RegisterCommand("hat.select", [](const std::string& a) { Select(a); g.frameView = true; });
		TestLink::RegisterCommand("hat.preview", [](const std::string& a) { g.previewInGame = a != "0"; });
		TestLink::RegisterCommand("hat.pivot", [](const std::string& a) { g.usePivot = a != "0"; });
		TestLink::RegisterCommand("hat.zoom", [](const std::string& a) { g.zoom = (float)atof(a.c_str()); g.frameView = true; });
		TestLink::RegisterCommand("hat.char", [](const std::string& a) {
			for (int i = 0; i < kCharCount; ++i)
				if (a == kCharTags[i]) { g.charIndex = i; g.current.clear(); ReleaseReviewMarks(); }
		});
		// "hat.act <1|2> <action>": that fighter performs a script action (its action override, the
		// way the dummy's playback does), to see the hat on walks, knockdowns and supers without
		// pressing anything.
		TestLink::RegisterCommand("hat.act", [](const std::string& a) {
			int side = 0;
			char action[32] = {};
			if (sscanf_s(a.c_str(), "%d %31s", &side, action, (unsigned)sizeof(action)) != 2 || side < 1 || side > 2 || !g_gameVals.pEntityList)
				return;
			CharData* e = (CharData*)g_gameVals.pEntityList[side - 1];
			if (!e)
				return;
			char request[sizeof(e->set_action_override)] = {};
			strncpy_s(request, action, _TRUNCATE);
			memcpy(e->set_action_override, request, 20);
			int hold = 0;
			sscanf_s(a.c_str(), "%*d %*s %d", &hold);
			g_hold[side - 1] = hold;   // asked again whenever it stops, for that many frames (a walk needs that)
			g_holdAction[side - 1] = request;
			LOG(1, "[HatEditor] P%d asked to perform %s (held %d frames)\n", side, action, hold);
		});
		// "hat.pose <1|2> <rotation, 1/1000 deg> <scale, 1/1000> <frames>": holds that fighter turned
		// and scaled (the fields the sprite is drawn with), to check the hat turns and scales with it.
		TestLink::RegisterCommand("hat.pose", [](const std::string& a) {
			int side = 0, rot = 0, scale = 1000, frames = 0;
			if (sscanf_s(a.c_str(), "%d %d %d %d", &side, &rot, &scale, &frames) == 4 && side >= 1 && side <= 2)
			{
				g_pose[side - 1][0] = rot;
				g_pose[side - 1][1] = scale;
				g_pose[side - 1][2] = frames;
			}
		});
		// "hat.shotin <frames> <path>": a ui.shot that many frames from now.
		TestLink::RegisterCommand("hat.shotin", [](const std::string& a) {
			int frames = 0;
			char path[260] = {};
			if (sscanf_s(a.c_str(), "%d %259s", &frames, path, (unsigned)sizeof(path)) == 2)
			{
				g_shotIn = frames;
				g_shotPath = path;
			}
		});
		// Propagation and review, for tests and screenshots.
		TestLink::RegisterCommand("hat.propagate", [](const std::string&) {
			if (const HatSprites::Character* c = HatSprites::Get(Tag()))
				StartPropagation(*c, Hat::Data(Tag()));
		});
		TestLink::RegisterCommand("hat.learn", [](const std::string&) {
			if (const HatSprites::Character* c = HatSprites::Get(Tag()))
				StartPropagation(*c, Hat::Data(Tag()), true);
		});
		TestLink::RegisterCommand("hat.cnn", [](const std::string&) {
			if (const HatSprites::Character* c = HatSprites::Get(Tag()))
				LoadCnnHats(*c, Hat::Data(Tag()));
		});
		// "hat.style <0..4>": 0 follows the seasonal look, 1 Santa, 2 party hat, 3 bunny ears, 4 witch hat.
		TestLink::RegisterCommand("hat.style", [](const std::string& a) {
			Hat::StyleChoice() = (std::max)(0, (std::min)((int)Hat::Style_Count, atoi(a.c_str())));
			LOG(1, "[HatEditor] hat style %d: %s\n", Hat::StyleChoice(), Hat::StyleName(Hat::ActiveStyle()));
		});
		TestLink::RegisterCommand("hat.opacity", [](const std::string& a) { g.hatOpacity = (float)atof(a.c_str()); });
		TestLink::RegisterCommand("hat.cancel", [](const std::string&) { if (g_job) g_job->progress.cancel = true; });
		TestLink::RegisterCommand("hat.review", [](const std::string& a) { g.review = a != "0"; g.reviewSkip = 0; });
		TestLink::RegisterCommand("hat.accept", [](const std::string&) { g.reviewAccept = true; });
		TestLink::RegisterCommand("hat.noheads", [](const std::string&) { g.reviewNoHeads = true; });
		TestLink::RegisterCommand("hat.mark", [](const std::string& a) { ToggleWrong(Hat::Data(Tag()), a); });
		TestLink::RegisterCommand("hat.wrongpage", [](const std::string& a) { g.reviewWrongPage = true; g.wrongPageForce = a == "force"; });
		// History: "hat.history <sprite>" opens the window on it ("-": closes it); "hat.historylog <sprite>"
		// logs its events; "hat.recentlog" the session's recent edits; "hat.revert <n>" reverts the n-th
		// newest recent edit (0 = the last); "hat.restore <sprite> <n>" restores the n-th newest version.
		TestLink::RegisterCommand("hat.history", [](const std::string& a) {
			if (a == "-") { g.historyOpen = false; return; }
			ShowHistory(a);
			Hat::RequestHistory(Hat::Data(Tag()));
		});
		TestLink::RegisterCommand("hat.historylog", [](const std::string& a) {
			Hat::CharacterData& d = Hat::Data(Tag());
			auto it = d.history.find(a);
			const int n = it == d.history.end() ? 0 : (int)it->second.size();
			LOG(1, "[HatEditor] history %s: %d events (file %s)\n", a.c_str(), n, d.historyState == 2 ? "read" : d.historyState == 1 ? "reading" : "not read");
			for (int k = 0; k < n; ++k)
			{
				const Hat::HistoryEvent& e = it->second[k];
				LOG(1, "[HatEditor]   %s %s: %s -> %s %s\n", ClockText(e.ms, true).c_str(), e.what.c_str(), EntryText(e.before).c_str(), EntryText(e.after).c_str(),
					MoveText(e.before, e.after).c_str());
			}
		});
		TestLink::RegisterCommand("hat.recentlog", [](const std::string&) {
			LOG(1, "[HatEditor] recent edits: %d\n", (int)g.recent.size());
			for (const Step& s : g.recent)
				LOG(1, "[HatEditor]   %s %s %s: %d sprite(s), first %s %s -> %s\n", ClockText(s.ms, false).c_str(), s.tag.c_str(), s.what.c_str(), (int)s.edit.size(),
					s.edit.empty() ? "-" : s.edit.front().sprite.c_str(), s.edit.empty() ? "" : EntryText(s.edit.front().before).c_str(),
					s.edit.empty() ? "" : EntryText(s.edit.front().after).c_str());
		});
		TestLink::RegisterCommand("hat.revert", [](const std::string& a) {
			const int n = atoi(a.c_str());
			if (n < 0 || n >= (int)g.recent.size())
				return;
			const Step s = g.recent[g.recent.size() - 1 - n];
			Revert(Hat::Data(s.tag), s);
		});
		TestLink::RegisterCommand("hat.restore", [](const std::string& a) {
			char name[64] = {};
			int n = 0;
			if (sscanf_s(a.c_str(), "%63s %d", name, (unsigned)sizeof(name), &n) != 2)
				return;
			Hat::CharacterData& d = Hat::Data(Tag());
			auto it = d.history.find(name);
			if (it == d.history.end() || n < 0 || n >= (int)it->second.size())
				return;
			Restore(d, name, it->second[it->second.size() - 1 - n].after);
		});
		TestLink::RegisterCommand("hat.undo", [](const std::string& a) { UndoRedo(Hat::Data(Tag()), a != "redo"); });
		TestLink::RegisterCommand("hat.cell", [](const std::string& a) { g.reviewCell = (float)atof(a.c_str()); });
		TestLink::RegisterCommand("hat.cells", [](const std::string&) { g_logCells = true; });   // review: log the page's cells and handles
		TestLink::RegisterCommand("hat.skip", [](const std::string& a) { g.reviewSkip = atoi(a.c_str()); });   // review: start at this hat
		// "hat.body <sprite> [anim]" / "hat.nolearn <sprite> [anim]": toggle the learner's marks (anim: the whole animation).
		auto mark = [](const std::string& a, bool body) {
			char name[64] = {}, anim[8] = {};
			const int n = sscanf_s(a.c_str(), "%63s %7s", name, (unsigned)sizeof(name), anim, (unsigned)sizeof(anim));
			const HatSprites::Character* c = HatSprites::Get(Tag());
			if (n < 1 || !c)
				return;
			Hat::CharacterData& d = Hat::Data(Tag());
			ToggleMark(*c, d, body ? 'b' : 'n', name, n == 2);
		};
		TestLink::RegisterCommand("hat.body", [mark](const std::string& a) { mark(a, true); });
		TestLink::RegisterCommand("hat.nolearn", [mark](const std::string& a) { mark(a, false); });
		// Logs what each fighter is drawing and the numbers the in-game hat is placed from.
		TestLink::RegisterCommand("hat.dump", [](const std::string&) {
			if (!g_gameVals.pEntityList)
				return;
			for (int i = 0; i < 2; ++i)
			{
				const CharData* e = (const CharData*)g_gameVals.pEntityList[i];
				if (!e) continue;
				char name[33] = {};
				memcpy(name, e->currentSprite, 32);
				LOG(1, "[HatEditor] P%d sprite '%s' pos %d,%d off %d/%d/%d facingLeft %d rot %d scale %d,%d pivot %d,%d\n", i + 1, name,
					e->position_x_dupe, e->position_y_dupe, e->offsetX_1, e->offsetX_2, e->offsetY_2, e->facingLeft, e->rotationDegrees,
					e->scaleX, e->scaleY, *(const int*)((const char*)e + 0x29C), *(const int*)((const char*)e + 0x2A0));
			}
		});
	}
}

bool HatEditorWindow::Focused()
{
	return g_focusedFrame >= ImGui::GetFrameCount() - 1;
}

void HatEditorWindow::InvalidateDeviceObjects()
{
	ReleaseCellPictures();
}

void HatEditorWindow::Tick()
{
	RegisterCommands();
	FinishPropagation();
	Hat::TickAutosave();
	if (g_shotIn >= 0 && g_shotIn-- == 0)
		TestUi::Shot(g_shotPath.c_str());
	for (int i = 0; i < 2; ++i)
	{
		if (g_hold[i] <= 0 || !g_gameVals.pEntityList)
			continue;
		--g_hold[i];
		CharData* e = (CharData*)g_gameVals.pEntityList[i];
		if (e && strncmp(e->currentAction, g_holdAction[i].c_str(), sizeof(e->currentAction)) != 0)
			memcpy(e->set_action_override, g_holdAction[i].c_str(), (std::min)((size_t)20, g_holdAction[i].size() + 1));
	}
	for (int i = 0; i < 2; ++i)
	{
		if (g_pose[i][2] <= 0 || !g_gameVals.pEntityList)
			continue;
		--g_pose[i][2];
		if (CharData* e = (CharData*)g_gameVals.pEntityList[i])
		{
			e->rotationDegrees = g_pose[i][0];
			e->scaleX = e->scaleY = g_pose[i][1];
		}
	}
}

void HatEditorWindow::DrawInGame()
{
	// The game's own sprite pass draws the hats (Game/HatRenderer): the overlay below is the fallback.
	HatRenderer::SetEditorPreview(g.previewInGame);
	if (HatRenderer::Drawing())
		return;
	if (!g.previewInGame || !isInMatch() || !g_gameVals.pEntityList || !g_gameVals.viewMatrix || !g_gameVals.projMatrix ||
		!g_interfaces.pD3D9ExWrapper)
		return;
	g_prof.Start();
	ImDrawList* dl = ImGui::GetBackgroundDrawList();
	for (int i = 0; i < 2; ++i)
	{
		const CharData* e = (const CharData*)g_gameVals.pEntityList[i];
		if (!e || e->scaleX == 0 || e->scaleY == 0)
			continue;
		char name[33] = {};
		memcpy(name, e->currentSprite, 32);
		size_t letters = 0;
		while (name[letters] >= 'a' && name[letters] <= 'z')
			++letters;
		if (letters < 2)
			continue;
		const std::string tag(name, letters);
		const Hat::CharacterData& d = Hat::Data(tag);
		const Entry* entry = d.Find(name);
		if (!entry || !entry->Drawn())
			continue;
		PlayerCache& cache = g_players[i];
		const Hat::Style style = Hat::ActiveStyle();
		if (!cache.valid || cache.sprite != name || cache.p != entry->p || cache.style != style)
		{
			cache.sprite = name;
			cache.p = entry->p;
			cache.style = style;
			cache.valid = true;
			Hat::Rasterize(entry->p, cache.bitmap, style);
		}
		// The sprite offset the game drew the sprite with (HatRenderer measures it from the chunks it
		// recorded); without a measurement, offsetX_1 the way this overlay always guessed it.
		float ox = 0.0f, oy = 0.0f;
		const bool measured = HatRenderer::SpriteOffset(i, &ox, &oy);
		DrawBitmapTransformed(dl, cache.bitmap, TransformOf(e, measured), ox, oy);
	}
	g_prof.Lap(7);
}

void HatEditorWindow::BeforeDraw()
{
	const ImGuiIO& io = ImGui::GetIO();
	ImGui::SetNextWindowSize(ImVec2((std::min)(1500.0f, io.DisplaySize.x * 0.92f), (std::min)(900.0f, io.DisplaySize.y * 0.9f)), ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_FirstUseEver, ImVec2(0.5f, 0.5f));
	ImGui::SetNextWindowBgAlpha(0.98f);
}

void HatEditorWindow::Draw()
{
	LabUi::Scope look;
	ImGuiIO& io = ImGui::GetIO();
	const float em = LabUi::Em();
	const std::string tag = Tag();
	const HatSprites::Character* c = HatSprites::Get(tag);
	Hat::CharacterData& d = Hat::Data(tag);

	g_prof.Start();
	g_hatBudget = 12;
	// ---- top bar: character, in-game toggle, progress, timer --------------------------------
	ImGui::AlignTextToFramePadding();
	ImGui::TextUnformatted("Character");
	ImGui::SameLine();
	ImGui::SetNextItemWidth(170.0f * em);
	if (ImGui::BeginCombo("##hat_char", (getCharacterNameByIndexA(g.charIndex) + " (" + tag + ")").c_str()))
	{
		for (int i = 0; i < kCharCount; ++i)
		{
			const std::string label = getCharacterNameByIndexA(i) + " (" + kCharTags[i] + ")" + (Hat::HasAnchors(kCharTags[i]) ? "  - suggestions" : "");
			if (ImGui::Selectable(label.c_str(), i == g.charIndex) && i != g.charIndex)
			{
				g.charIndex = i;
				g.current.clear();
				ReleaseReviewMarks();
				g.undo.clear();
				g.redo.clear();
				g.frameView = true;
			}
		}
		ImGui::EndCombo();
	}
	ImGui::SameLine(0.0f, 16.0f * em);
	ImGui::Checkbox("Show hat in game", &g.previewInGame);
	if (ImGui::IsItemHovered())
		ImGui::SetTooltip("Draws each fighter's hat over the game in matches, training and replays,\nfrom its current sprite. Only on this PC: nothing is sent to anyone.");
	ImGui::SameLine();
	ImGui::Checkbox("in the sprite pass", &HatRenderer::PipelineEnabled());
	if (ImGui::IsItemHovered())
		ImGui::SetTooltip("On: the game draws the hat right in front of its fighter, in the game's own order (behind\nprojectiles and the other fighter when the fighter is, darkened by superflashes). Off: the old overlay on top.");
	ImGui::SameLine(0.0f, 16.0f * em);
	{
		// Which head piece the placements are drawn as, here and in game.
		int& choice = Hat::StyleChoice();
		char autoLabel[64];
		sprintf_s(autoLabel, "Auto: %s", Hat::StyleName(Hat::ActiveStyleFor(0)));
		ImGui::SetNextItemWidth(150.0f * em);
		if (ImGui::BeginCombo("##hat_style", choice == 0 ? autoLabel : Hat::StyleName((Hat::Style)(choice - 1))))
		{
			if (ImGui::Selectable(autoLabel, choice == 0))
				choice = 0;
			for (int i = 0; i < Hat::Style_Count; ++i)
				if (ImGui::Selectable(Hat::StyleName((Hat::Style)i), choice == i + 1))
					choice = i + 1;
			ImGui::EndCombo();
		}
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("The head piece the placements are drawn as, in this editor and in game.\nAuto follows the mod's seasonal look (Settings: SeasonalThemes): bunny ears at Easter,\na party hat for BBCF's anniversary, a witch hat at Halloween, the Santa hat otherwise.");
	}
	ImGui::SameLine(0.0f, 16.0f * em);
	if (g_job)
	{
		const int doneN = g_job->progress.done, totalN = (std::max)(1, g_job->progress.total.load());
		char buf[96];
		sprintf_s(buf, "%s %s... %d%%", g_job->learn ? "Learning" : "Propagating", g_job->tag.c_str(), doneN * 100 / totalN);
		ImGui::ProgressBar((float)doneN / totalN, ImVec2(200.0f * em, 0.0f), buf);
		ImGui::SameLine();
		if (ImGui::SmallButton("Cancel"))
			g_job->progress.cancel = true;
	}
	else if (c && !c->sprites.empty())
	{
		if (ImGui::Button("Propagate from my placements"))
			StartPropagation(*c, d);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Every hat marked done is a keyframe: each other sprite gets the hat of the keyframe whose head\n"
				"matches it best (moved, turned, scaled, mirrored to fit), as \"auto\" with a confidence, for review.\n"
				"Done and hidden sprites are never changed. Takes ~30 s for a whole character, in the background.");
		ImGui::SameLine();
		if (ImGui::Button("Load CNN hats"))
			LoadCnnHats(*c, d);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("The hats of the keypoint model tools/hat/hat_keypoints.py trained offline on your good hats\n"
				"(BBCF_IM\\cache\\hatcnn_<tag>.txt), combined with Learn & re-place's: where both agree the average\n"
				"(right ~70%% of the time on Kokonoe), else the CNN's. Run Learn & re-place first, then this.\n"
				"Done and hidden sprites are never changed; Ctrl+Z undoes it.");
		ImGui::SameLine();
		if (ImGui::Button("Learn & re-place"))
			StartPropagation(*c, d, true);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Learns from everything reviewed so far: every done hat (placed by hand or an accepted AI hat) is a\n"
				"keyframe and a good example, every hat marked wrong a bad one (never offered again). Fits a small model of\n"
				"what you accept (size, how well the head matches, face and hair under the hat, the frames around it), then\n"
				"re-places every hat not done yet and reviews them least likely first. Repeat after each review.\n"
				"Sprites marked \"different body\" (B) learn only from each other; \"don't learn\" (N) ones teach nothing.\n"
				"With fewer than 30 good and 30 wrong reviews it uses what was learned on Kokonoe. ~2 min, in the background.");
		ImGui::SameLine();
		LearnHelp();
	}
	if (c && !c->sprites.empty())
	{
		ImGui::SameLine();
		RefreshStatus(*c, d);
		char label[64];
		sprintf_s(label, g.review ? "Back to the editor###hat_rev" : "Review (%d auto)###hat_rev", g_status.autoN);
		if (ImGui::Button(label))
		{
			g.review = !g.review;
			g.reviewSkip = 0;
			g.fixing = false;
		}
	}

	int done = 0, hidden = 0, suggested = 0, untouched = 0, autoN = 0;
	if (c && !c->sprites.empty())
	{
		RefreshStatus(*c, d);
		done = g_status.done; hidden = g_status.hidden; suggested = g_status.suggested; untouched = g_status.untouched; autoN = g_status.autoN;
	}
	const int total = c ? (int)c->sprites.size() : 0;

	// The timer: editing time, idle stretches over 30 s left out.
	const double now = ImGui::GetTime();
	{
		bool input = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && (io.InputQueueCharacters.Size > 0);
		if (ImGui::IsWindowHovered(ImGuiHoveredFlags_RootAndChildWindows | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) &&
			(io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f || io.MouseWheel != 0.0f || ImGui::IsAnyMouseDown()))
			input = true;
		if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows))
			for (int k = ImGuiKey_NamedKey_BEGIN; k < ImGuiKey_NamedKey_END && !input; ++k)
				if (ImGui::IsKeyDown((ImGuiKey)k))
					input = true;
		if (input)
			g.lastInput = now;
	}
	const bool active = c && total > 0 && now - g.lastInput < kIdleSeconds;
	if (active)
	{
		d.activeSeconds += io.DeltaTime;
		g.activeSinceSave += io.DeltaTime;
		if (g.activeSinceSave > 10.0)
		{
			g.activeSinceSave = 0.0;
			Hat::Changed(d);
		}
	}

	{
		char buf[160];
		sprintf_s(buf, "%d / %d done", done + hidden, total);
		const float timerW = 230.0f * em;
		ImGui::SameLine(0.0f, 24.0f * em);
		ImGui::TextUnformatted(buf);
		ImGui::SameLine(0.0f, 8.0f * em);
		const float barW = 160.0f * em;
		const ImVec2 bp = ImGui::GetCursorScreenPos();
		const float bh = ImGui::GetFrameHeight() * 0.45f, by = bp.y + (ImGui::GetFrameHeight() - bh) * 0.5f;
		ImDrawList* dl = ImGui::GetWindowDrawList();
		dl->AddRectFilled(ImVec2(bp.x, by), ImVec2(bp.x + barW, by + bh), kColUntouched, 3.0f);
		if (total > 0)
		{
			float x = bp.x;
			const int parts[4] = { done, hidden, autoN, suggested };
			const ImU32 cols[4] = { kColDone, kColHidden, kColAuto, kColSuggested };
			for (int k = 0; k < 4; ++k)
			{
				const float w = barW * parts[k] / total;
				dl->AddRectFilled(ImVec2(x, by), ImVec2(x + w, by + bh), cols[k]);
				x += w;
			}
		}
		ImGui::Dummy(ImVec2(barW, ImGui::GetFrameHeight()));
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("%d done, %d no head (hat hidden), %d automatic (to review), %d suggested (need a look), %d untouched", done, hidden, autoN, suggested, untouched);
		ImGui::SameLine(0.0f, 8.0f * em);
		ImGui::TextDisabled("%d to check", suggested + untouched + autoN);

		LabUi::SameLineRight(timerW);
		const std::string t = FormatTime(d.activeSeconds);
		ImGui::PushStyleColor(ImGuiCol_Text, active ? IM_COL32(255, 255, 255, 255) : IM_COL32(150, 150, 160, 255));
		sprintf_s(buf, "Editing time %s%s", t.c_str(), active ? "" : " (paused)");
		ImGui::TextUnformatted(buf);
		ImGui::PopStyleColor();
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Time spent editing %s's hats, saved with them.\nStops %d s after the last key or mouse movement in this window.\n%s",
				getCharacterNameByIndexA(g.charIndex).c_str(), (int)kIdleSeconds, Hat::SavePending(d) ? "Saving..." : "Saved.");
	}

	if (!c)
	{
		ImGui::Dummy(ImVec2(1.0f, 20.0f * em));
		ImGui::TextDisabled("Loading %s's sprites from the game's archives...", getCharacterNameByIndexA(g.charIndex).c_str());
		return;
	}
	if (c->sprites.empty())
	{
		ImGui::TextColored(ImVec4(1, 0.5f, 0.4f, 1), "Could not load the sprites: %s", c->error.c_str());
		return;
	}
	int cur = c->Find(g.current);
	if (cur < 0)
	{
		cur = 0;
		g.current = c->sprites[0].name;
		g.frameView = true;
	}
	const HatSprites::Sprite& sprite = c->sprites[cur];
	int groupBegin, groupEnd;
	GroupRange(*c, cur, &groupBegin, &groupEnd);
	const bool keysOk = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && !io.WantTextInput;
	if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows))
	{
		g_focusedFrame = ImGui::GetFrameCount();
		// C, V, R, I, J, L... are the editor's keys while it has the keyboard, not the mod's
		// hotkeys (pause, frame step, replay rewind, TAS). F1 still opens the menu.
		for (int a = 0; a < HotkeyManager::Hotkey_Count; ++a)
			if (a != HotkeyManager::Hotkey_ToggleMainWindow)
				HotkeyManager::Claim((HotkeyManager::Action)a);
	}

	g_prof.Lap(0);
	// ---- keyboard ------------------------------------------------------------------------------
	// The editor's own keys (moving between sprites, the view); the ones that act on the sprite are
	// SpriteKeys, the same as on a grid tile.
	if (keysOk && !g.review && g_vd.sprite.empty() && !ImGui::IsPopupOpen("##hat_actions"))
	{
		const bool ctrl = io.KeyCtrl;
		Entry e = CurrentEntry(d, sprite.name);
		if (ctrl && ImGui::IsKeyPressed(ImGuiKey_Z, true))
			UndoRedo(d, !io.KeyShift);
		else if (ctrl && ImGui::IsKeyPressed(ImGuiKey_Y, true))
			UndoRedo(d, false);
		else if (!ctrl)
		{
			if (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false))
			{
				if (e.hasPoints && Unchecked(e.status))
					ToggleAccept(d, sprite.name);
				g.playing = false;
				GoNextNeedsCheck(*c, d);
				g.frameView = !e.hasPoints;
			}
			if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow) || ImGui::IsKeyPressed(ImGuiKey_A))
				Select(c->sprites[(cur + (int)c->sprites.size() - 1) % c->sprites.size()].name);
			if (ImGui::IsKeyPressed(ImGuiKey_RightArrow) || ImGui::IsKeyPressed(ImGuiKey_D))
				Select(c->sprites[(cur + 1) % c->sprites.size()].name);
			if (ImGui::IsKeyPressed(ImGuiKey_UpArrow) || ImGui::IsKeyPressed(ImGuiKey_W))
			{
				int b, en;
				GroupRange(*c, groupBegin > 0 ? groupBegin - 1 : (int)c->sprites.size() - 1, &b, &en);
				Select(c->sprites[b].name);
			}
			if (ImGui::IsKeyPressed(ImGuiKey_DownArrow) || ImGui::IsKeyPressed(ImGuiKey_S))
				Select(c->sprites[groupEnd < (int)c->sprites.size() ? groupEnd : 0].name);
			if (ImGui::IsKeyPressed(ImGuiKey_Space, false))
				g.playing = !g.playing;
			if (ImGui::IsKeyPressed(ImGuiKey_O, false))
				g.onion = !g.onion;
			if (ImGui::IsKeyPressed(ImGuiKey_T, false))
				g.seeThrough = !g.seeThrough;
			if (ImGui::IsKeyPressed(ImGuiKey_G, false))
				g.skeleton = !g.skeleton;
			if (ImGui::IsKeyPressed(ImGuiKey_F, false))
				g.frameView = true;
		}
		if (g.current == sprite.name)   // (not moved to another sprite above)
			SpriteKeys(*c, d, cur, false);
	}
	// Keys may have moved to another sprite.
	cur = c->Find(g.current);
	GroupRange(*c, cur, &groupBegin, &groupEnd);

	// Playback: the animation's frames at 10 a second.
	if (g.playing)
	{
		g.playClock += io.DeltaTime;
		if (g.playClock >= 0.1f)
		{
			g.playClock = 0.0f;
			const int next = cur + 1 < groupEnd ? cur + 1 : groupBegin;
			g.current = c->sprites[next].name;
			g.scrollStripToCurrent = true;
			cur = next;
		}
	}
	const HatSprites::Sprite& spr = c->sprites[cur];
	Entry entry = CurrentEntry(d, spr.name);

	g_prof.Lap(1);
	// ---- layout ----------------------------------------------------------------------------------
	const float listW = 270.0f * em;
	const float helpH = ImGui::GetTextLineHeightWithSpacing() * 3.0f + 4.0f * em;
	const float stripH = 118.0f * em;
	const ImVec2 avail = ImGui::GetContentRegionAvail();

	RefreshStatus(*c, d);   // the keys above may have changed some
	// ---- left: the sprites, by animation ---------------------------------------------------
	ImGui::BeginChild("##hat_list", ImVec2(listW, avail.y), ImGuiChildFlags_Borders);
	const std::vector<std::string>& recommended = Recommended(tag);
	{
		// The keyframes the last propagation asks for: one per head drawing no keyframe covers.
		int left = 0, next = -1;
		for (const std::string& r : recommended)
		{
			const Entry* e = d.Find(r);
			if (e && (e->status == Hat::Status_Done || e->status == Hat::Status_Hidden))
				continue;
			++left;
			const int i = c->Find(r);
			if (i >= 0 && (next < 0 || (i > cur && (next < cur || i < next)) || (next < cur && i < next)))
				next = i;
		}
		if (!recommended.empty())
		{
			ImGui::AlignTextToFramePadding();
			ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.35f, 1.0f), "%d keyframes to place", left);
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("Sprites whose head drawing no keyframe has yet (biggest groups first, marked with a diamond).\n"
					"Place their hats by hand (Enter), then Propagate again: the more keyframes, the surer the rest.");
			ImGui::SameLine();
			if (left > 0 && ImGui::SmallButton("Next keyframe") && next >= 0)
			{
				g.review = false;
				Select(c->sprites[next].name);
				g.frameView = true;
			}
		}
	}
	ImGui::SetNextItemWidth(-1.0f);
	ImGui::InputTextWithHint("##hat_search", "Search sprites (e.g. kk2)", g.search, sizeof(g.search));
	ImGui::Checkbox("Needs check only", &g.needsCheckOnly);
	ImGui::SameLine();
	if (ImGui::SmallButton("Next to check"))
		GoNextNeedsCheck(*c, d);
	{
		// The rows are only worked out again when something they show changes.
		struct Row { int sprite; bool header; int done, count; };
		static std::vector<Row> rows;
		static std::string rowsKey;
		char keyBuf[160];
		sprintf_s(keyBuf, "%p|%u|%d|%d|%u|%s", (const void*)c, d.version, cur, (int)g.needsCheckOnly, (unsigned)g.collapsed.size(), g.search);
		std::string key = keyBuf;
		for (const std::string& col : g.collapsed)
			key += "|" + col;
		const bool rebuild = key != rowsKey;
		if (rebuild)
		{
			rowsKey = key;
			rows.clear();
		}
		for (int i = 0; rebuild && i < (int)c->sprites.size();)
		{
			int b, en;
			GroupRange(*c, i, &b, &en);
			int doneN = 0;
			std::vector<int> shown;
			for (int k = b; k < en; ++k)
			{
				const std::string& name = c->sprites[k].name;
				const bool needs = NeedsCheckAt(k);
				if (!needs) ++doneN;
				if (g.search[0] && name.find(g.search) == std::string::npos)
					continue;
				if (g.needsCheckOnly && !needs && k != cur)
					continue;
				shown.push_back(k);
			}
			if (!shown.empty())
			{
				rows.push_back({ b, true, doneN, en - b });
				const bool open = !g.collapsed.count(c->sprites[b].group) || (cur >= b && cur < en);   // the current one always shows
				if (open)
					for (int k : shown)
						rows.push_back({ k, false, 0, 0 });
			}
			i = en;
		}
		ImGui::BeginChild("##hat_rows", ImVec2(0, 0));
		const float rowH = ImGui::GetTextLineHeightWithSpacing();
		int currentRow = -1;
		for (int r = 0; r < (int)rows.size(); ++r)
			if (!rows[r].header && rows[r].sprite == cur) currentRow = r;
		if (g.scrollListToCurrent && currentRow >= 0)
		{
			const float y = currentRow * rowH;
			if (y < ImGui::GetScrollY() || y > ImGui::GetScrollY() + ImGui::GetWindowHeight() - rowH * 2.0f)
				ImGui::SetScrollY((std::max)(0.0f, y - ImGui::GetWindowHeight() * 0.4f));
		}
		g.scrollListToCurrent = false;
		ImGuiListClipper clipper;
		clipper.Begin((int)rows.size(), rowH);
		while (clipper.Step())
			for (int r = clipper.DisplayStart; r < clipper.DisplayEnd; ++r)
			{
				const Row& row = rows[r];
				const HatSprites::Sprite& rs = c->sprites[row.sprite];
				ImGui::PushID(r);
				if (row.header)
				{
					const bool isOpen = !g.collapsed.count(rs.group);
					char label[96];
					sprintf_s(label, "%s %s", isOpen ? "v" : ">", rs.group.c_str());
					if (ImGui::Selectable(label, false, 0, ImVec2(0, 0)))
					{
						if (isOpen) g.collapsed.insert(rs.group);
						else g.collapsed.erase(rs.group);
					}
					char counts[32];
					sprintf_s(counts, "%d/%d", row.done, row.count);
					ImGui::SameLine(ImGui::GetContentRegionMax().x - ImGui::CalcTextSize(counts).x);
					ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(row.done == row.count ? kColDone : IM_COL32(150, 150, 160, 255)), "%s", counts);
				}
				else
				{
					const Hat::Status st = g_status.status[row.sprite];
					const ImVec2 p = ImGui::GetCursorScreenPos();
					ImGui::Dummy(ImVec2(14.0f * em, rowH * 0.8f));
					ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(p.x + 8.0f * em, p.y + rowH * 0.45f), 4.0f * em, StatusColour(st));
					if (std::find(recommended.begin(), recommended.end(), rs.name) != recommended.end() && st != Hat::Status_Done && st != Hat::Status_Hidden)
					{
						const ImVec2 q(p.x + 8.0f * em, p.y + rowH * 0.45f);
						const float r = 6.5f * em;
						ImGui::GetWindowDrawList()->AddQuad(ImVec2(q.x, q.y - r), ImVec2(q.x + r, q.y), ImVec2(q.x, q.y + r), ImVec2(q.x - r, q.y), IM_COL32(255, 205, 90, 255), 1.5f);
					}
					ImGui::SameLine(0.0f, 2.0f * em);
					if (ImGui::Selectable(rs.name.c_str(), row.sprite == cur))
					{
						g.current = rs.name;
						g.scrollStripToCurrent = true;
						g.playing = false;
					}
					const Entry* re = d.Find(rs.name);
					if (re && re->ai && re->Drawn())
						AiBadge(ImGui::GetWindowDrawList(), ImVec2(ImGui::GetItemRectMax().x - AiBadgeSize().x - 2.0f * em, ImGui::GetItemRectMin().y + 1.0f),
							re->status == Hat::Status_Done);
				}
				ImGui::PopID();
			}
		ImGui::EndChild();
	}
	ImGui::EndChild();
	ImGui::SameLine();

	g_prof.Lap(2);
	// ---- right: canvas, toolbar, strip, help -----------------------------------------------------
	ImGui::BeginGroup();
	if (!g.review && (!g.reviewPinned.empty() || !g_pendingClick.sprite.empty()))
	{
		FlushPendingClick(d, true);   // (a click on a tile just before leaving still counts)
		ReleaseReviewPins();   // left the grid: its pins go (they must not come back as its first tiles)
	}
	if (!g.review && g_cellPics.c)
		ReleaseCellPictures();   // (the last frame that drew them has been rendered)
	if (g.review)
	{
		DrawReview(*c, d, ImGui::GetContentRegionAvail(), keysOk);
		g_prof.Lap(3);
		g_prof.EndFrame(now);
		ImGui::EndGroup();
		ActionsPopup(*c, d);
		DrawHistoryWindow(*c, d);
		return;
	}
	const float rightW = ImGui::GetContentRegionAvail().x;
	const float canvasH = avail.y - stripH - helpH - ImGui::GetFrameHeightWithSpacing() - ImGui::GetStyle().ItemSpacing.y * 3.0f;

	// Toolbar.
	{
		const ImU32 sc = StatusColour(entry.status);
		char autoName[48];
		sprintf_s(autoName, "auto (confidence %.2f) - check it", entry.confidence);
		const char* statusName = entry.status == Hat::Status_Done ? "done" : entry.status == Hat::Status_Hidden ? "no head (hidden)" :
			entry.status == Hat::Status_Suggested ? (g.fixing ? "marked wrong - fix it" : "suggested - check it") :
			entry.status == Hat::Status_Auto ? autoName : "untouched";
		ImGui::AlignTextToFramePadding();
		ImGui::Text("%s", spr.name.c_str());
		ImGui::SameLine();
		ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(sc), "%s", statusName);
		if (entry.ai && entry.Drawn())
		{
			ImGui::SameLine();
			const ImVec2 at = ImGui::GetCursorScreenPos();
			AiBadge(ImGui::GetWindowDrawList(), ImVec2(at.x, at.y + (ImGui::GetFrameHeight() - AiBadgeSize().y) * 0.5f), entry.status == Hat::Status_Done);
			ImGui::Dummy(AiBadgeSize());
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip(entry.status == Hat::Status_Done ? "Placed by the computer and accepted as it was (not moved by hand)" :
					"Placed by the computer, not reviewed yet. Moving it by hand makes it yours.");
		}
		ImGui::SameLine();
		ImGui::TextDisabled("frame %d/%d of %s", cur - groupBegin + 1, groupEnd - groupBegin, spr.group.c_str());
		ImGui::SameLine(0.0f, 16.0f * em);
		if (ImGui::Button("Accept + next (Enter)"))
		{
			if (entry.hasPoints && Unchecked(entry.status))
				ToggleAccept(d, spr.name);
			GoNextNeedsCheck(*c, d);
		}
		ImGui::SameLine();
		{
			// The learner's marks for this sprite (Shift+click: its whole animation).
			bool body = d.body.count(spr.name) != 0, noLearn = d.noLearn.count(spr.name) != 0;
			if (ImGui::Checkbox("Different body (B)", &body))
				ToggleMark(*c, d, 'b', spr.name, io.KeyShift);
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("The head here is drawn at another size than the character's own (Golden Tager, close-up cut-ins).\n"
					"Its hats are learned from and copied only among sprites marked so, and never change the usual hat size.\n"
					"Shift+click or Shift+B: the whole animation (%s).", spr.group.c_str());
			ImGui::SameLine();
			if (ImGui::Checkbox("Don't learn (N)", &noLearn))
				ToggleMark(*c, d, 'n', spr.name, io.KeyShift);
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("Keep this sprite's hat, but learn nothing from it: no keyframe, no example, Learn leaves it alone.\n"
					"Shift+click or Shift+N: the whole animation (%s).", spr.group.c_str());
		}
		ImGui::SameLine();
		ImGui::Checkbox("Onion (O)", &g.onion);
		ImGui::SameLine();
		ImGui::SetNextItemWidth(70.0f * em);
		ImGui::InputInt("##hat_n", &g.applyCount, 1, 5);
		g.applyCount = (std::max)(1, (std::min)(99, g.applyCount));
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("How many frames Shift+V applies this hat to");
		ImGui::SameLine();
		if (ImGui::Button("Undo")) UndoRedo(d, true);
		ImGui::SameLine();
		if (ImGui::Button("Redo")) UndoRedo(d, false);
		if (now - g.messageTime < 2.5)
		{
			ImGui::SameLine(0.0f, 12.0f * em);
			ImGui::TextColored(ImVec4(0.6f, 0.85f, 1.0f, 1.0f), "%s", g.lastMessage.c_str());
		}
	}

	// Canvas.
	const ImVec2 c0 = ImGui::GetCursorScreenPos();
	const ImVec2 cs(rightW, (std::max)(100.0f, canvasH));
	ImGui::InvisibleButton("##hat_canvas", cs, ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight | ImGuiButtonFlags_MouseButtonMiddle);
	const bool hovered = ImGui::IsItemHovered();
	const ImVec2 cc(c0.x + cs.x * 0.5f, c0.y + cs.y * 0.5f);
	if (g.frameView)
	{
		g.frameView = false;
		if (entry.hasPoints)
			g.view = Vec((entry.p.brimL.x + entry.p.brimR.x) * 0.5f, (entry.p.brimL.y + entry.p.tip.y) * 0.5f + 10.0f);
		else
			g.view = Vec(-spr.originX + spr.w * 0.5f, -spr.originY + spr.h * 0.3f);
	}
	auto S = [&](Vec v) { return ImVec2(cc.x + (v.x - g.view.x) * g.zoom, cc.y + (v.y - g.view.y) * g.zoom); };


	ImDrawList* dl = ImGui::GetWindowDrawList();
	dl->PushClipRect(c0, ImVec2(c0.x + cs.x, c0.y + cs.y), true);
	{
		// A neutral checker backdrop.
		const float cell = 16.0f * em;
		dl->AddRectFilled(c0, ImVec2(c0.x + cs.x, c0.y + cs.y), IM_COL32(44, 46, 54, 255));
		for (float y = c0.y; y < c0.y + cs.y; y += cell)
			for (float x = c0.x + ((int)((y - c0.y) / cell) % 2) * cell; x < c0.x + cs.x; x += cell * 2.0f)
				dl->AddRectFilled(ImVec2(x, y), ImVec2(x + cell, y + cell), IM_COL32(52, 54, 63, 255));
	}
	PaletteThumbnails::BeginPointSampling(dl);
	auto drawSprite = [&](const HatSprites::Sprite& sp, ImU32 tint) {
		if (ImTextureID tex = SpriteTexture(*c, sp))
			dl->AddImage(tex, S(Vec((float)-sp.originX, (float)-sp.originY)), S(Vec((float)(-sp.originX + sp.w), (float)(-sp.originY + sp.h))), ImVec2(0, 0), ImVec2(1, 1), tint);
	};
	if (g.onion)
	{
		// The frames either side, faint, each with its own real hat (as faint).
		for (int k : { cur - 1, cur + 1 })
		{
			if (k < groupBegin || k >= groupEnd)
				continue;
			drawSprite(c->sprites[k], k < cur ? IM_COL32(120, 170, 255, 70) : IM_COL32(255, 150, 120, 70));
			const Entry* oe = d.Find(c->sprites[k].name);
			if (oe && oe->Drawn())
				DrawHatTexture(dl, c->tag, c->sprites[k].name, oe->p, S, 0.3f);
		}
	}
	drawSprite(spr, IM_COL32_WHITE);
	PaletteThumbnails::EndPointSampling(dl);
	// The origin (the character's position), small.
	{
		const ImVec2 o = S(Vec(0, 0));
		dl->AddLine(ImVec2(o.x - 6, o.y), ImVec2(o.x + 6, o.y), IM_COL32(255, 255, 0, 120));
		dl->AddLine(ImVec2(o.x, o.y - 6), ImVec2(o.x, o.y + 6), IM_COL32(255, 255, 0, 120));
	}

	// The hat and its handles: the same view a grid tile uses (SpriteViewDraw).
	g_prof.Lap(3);
	const Entry* liveEntry = d.Find(spr.name);
	SpriteView view;
	view.sprite = cur;
	view.entry = liveEntry;
	view.a = c0;
	view.b = ImVec2(c0.x + cs.x, c0.y + cs.y);
	view.mid = cc;
	view.centre = g.view;
	view.scale = g.zoom;
	view.hot = hovered;
	view.grid = false;
	view.dragAnywhere = false;
	view.skeleton = g.skeleton;
	view.hat = HatDraw_Bitmap;
	view.cache = &g_editorBitmap;
	view.hatAlpha = entry.status == Hat::Status_Hidden ? 0.25f : (g.seeThrough ? 0.5f : 1.0f);
	view.handleR = 5.0f * em;
	view.hitR = 9.0f * em;
	view.ring = 26.0f * em;
	if (g.historyFollow)
		g.historySprite = spr.name;
	const ViewEvent ev = SpriteViewDraw(*c, d, view, dl);
	g_prof.Lap(4);
	const Vec mouse = view.P(io.MousePos);
	if (ev == View_Click && (!entry.hasPoints || entry.status == Hat::Status_Untouched))
	{
		// No hat yet: one where the click was, brim middle under the mouse.
		Entry n;
		n.status = Hat::Status_Done;
		n.hasPoints = true;
		n.ai = false;
		n.p = DefaultAt(mouse);
		SetOne(d, spr.name, n, "new-hat");
		entry = n;
	}
	else if (ev == View_Menu)
	{
		g.menuSprite = spr.name;
		g.openMenu = true;
	}
	if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && hovered)
		g.playing = false;

	// Right / middle drag pans; the wheel zooms (Ctrl+wheel sizes the hat: the view does that).
	if (hovered && (ImGui::IsMouseClicked(ImGuiMouseButton_Right) || ImGui::IsMouseClicked(ImGuiMouseButton_Middle)))
	{
		g.panning = true;
		g.panStartScreen = io.MousePos;
		g.panStartView = g.view;
	}
	if (g.panning)
	{
		if (ImGui::IsMouseDown(ImGuiMouseButton_Right) || ImGui::IsMouseDown(ImGuiMouseButton_Middle))
			g.view = Vec(g.panStartView.x - (io.MousePos.x - g.panStartScreen.x) / g.zoom, g.panStartView.y - (io.MousePos.y - g.panStartScreen.y) / g.zoom);
		else
			g.panning = false;
	}
	if (hovered && io.MouseWheel != 0.0f && !io.KeyCtrl)
	{
		const Vec before = mouse;
		g.zoom = (std::max)(0.5f, (std::min)(24.0f, g.zoom * std::pow(1.15f, io.MouseWheel)));
		// Keep the point under the mouse where it is.
		g.view = Vec(before.x - (io.MousePos.x - cc.x) / g.zoom, before.y - (io.MousePos.y - cc.y) / g.zoom);
	}
	// Corner readouts.
	{
		char buf[128];
		sprintf_s(buf, "zoom %.1fx   %s   %d x %d px", g.zoom, entry.status == Hat::Status_Hidden ? "hat hidden (H)" : "", spr.w, spr.h);
		dl->AddText(ImVec2(c0.x + 8.0f * em, c0.y + cs.y - ImGui::GetTextLineHeight() - 6.0f * em), IM_COL32(200, 200, 210, 200), buf);
		if (!entry.hasPoints)
			dl->AddText(ImVec2(c0.x + 8.0f * em, c0.y + 8.0f * em), IM_COL32(255, 220, 120, 255), "No hat yet: click where the brim's middle goes (or C to copy the previous frame's, H if no head shows)");
	}
	dl->PopClipRect();

	g_prof.Lap(3);
	// ---- the animation's frames ---------------------------------------------------------------
	ImGui::BeginChild("##hat_strip", ImVec2(rightW, stripH), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar);
	{
		// One scale for the whole animation, so the frames show the motion.
		float minX = 1e9f, minY = 1e9f, maxX = -1e9f, maxY = -1e9f;
		for (int k = groupBegin; k < groupEnd; ++k)
		{
			const HatSprites::Sprite& sp = c->sprites[k];
			minX = (std::min)(minX, (float)-sp.originX); maxX = (std::max)(maxX, (float)(-sp.originX + sp.w));
			minY = (std::min)(minY, (float)-sp.originY); maxY = (std::max)(maxY, (float)(-sp.originY + sp.h));
		}
		const float cellH = stripH - ImGui::GetStyle().ScrollbarSize - 16.0f * em;
		const float cellW = cellH * 0.8f;
		const float scale = (std::min)((cellH - 14.0f * em) / (maxY - minY), cellW / (maxX - minX));
		ImDrawList* sdl = ImGui::GetWindowDrawList();
		for (int k = groupBegin; k < groupEnd; ++k)
		{
			const HatSprites::Sprite& sp = c->sprites[k];
			const Entry* e = d.Find(sp.name);
			ImGui::PushID(k);
			const ImVec2 p0 = ImGui::GetCursorScreenPos();
			if (ImGui::InvisibleButton("##frame", ImVec2(cellW, cellH)))
			{
				g.current = sp.name;
				g.playing = false;
				g.scrollListToCurrent = true;
			}
			if (k == cur && g.scrollStripToCurrent)
			{
				ImGui::SetScrollHereX(0.5f);
				g.scrollStripToCurrent = false;
			}
			const bool hot = ImGui::IsItemHovered();
			sdl->AddRectFilled(p0, ImVec2(p0.x + cellW, p0.y + cellH), k == cur ? IM_COL32(70, 76, 96, 255) : (hot ? IM_COL32(58, 60, 72, 255) : IM_COL32(40, 42, 50, 255)), 4.0f);
			const float ox = p0.x + (cellW - (maxX - minX) * scale) * 0.5f - minX * scale;
			const float oy = p0.y + 2.0f * em - minY * scale;
			if (ImTextureID tex = SpriteTexture(*c, sp))
				sdl->AddImage(tex, ImVec2(ox - sp.originX * scale, oy - sp.originY * scale), ImVec2(ox + (-sp.originX + sp.w) * scale, oy + (-sp.originY + sp.h) * scale));
			if (e && e->Drawn())
			{
				// The real hat; its outline until the texture is made (a few frames on a new animation).
				auto S = [&](Vec v) { return ImVec2(ox + v.x * scale, oy + v.y * scale); };
				if (!DrawHatTexture(sdl, c->tag, sp.name, e->p, S, g.hatOpacity))
				{
					const std::vector<Vec>& outline = CachedOutline(sp.name, e->p);
					std::vector<ImVec2> pts;
					for (const Vec& v : outline)
						pts.push_back(S(v));
					sdl->AddConcavePolyFilled(pts.data(), (int)pts.size(), IM_COL32(200, 30, 44, 140));
				}
			}
			if (e && e->ai && e->hasPoints && e->status != Hat::Status_Hidden)
				AiBadge(sdl, ImVec2(p0.x + cellW - AiBadgeSize().x - 3.0f, p0.y + 3.0f), e->status == Hat::Status_Done);
			sdl->AddRectFilled(ImVec2(p0.x + 3.0f, p0.y + cellH - 6.0f * em), ImVec2(p0.x + cellW - 3.0f, p0.y + cellH - 2.0f * em),
				StatusColour(e ? e->status : Hat::Status_Untouched), 2.0f);
			if (k == cur)
				sdl->AddRect(p0, ImVec2(p0.x + cellW, p0.y + cellH), IM_COL32(140, 180, 255, 255), 4.0f, 0, 2.0f);
			char num[8];
			sprintf_s(num, "%d", k - groupBegin + 1);
			sdl->AddText(ImVec2(p0.x + 4.0f, p0.y + 2.0f), IM_COL32(200, 200, 210, 200), num);
			ImGui::PopID();
			ImGui::SameLine(0.0f, 4.0f * em);
		}
		ImGui::Dummy(ImVec2(1, 1));
	}
	ImGui::EndChild();

	g_prof.Lap(5);
	// ---- the keys ------------------------------------------------------------------------------
	ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(170, 175, 190, 255));
	ImGui::TextWrapped("Enter accept + next to check   A/D or arrows prev/next frame   W/S prev/next animation   Space play   "
		"drag dots: brim edges, brim middle, tip, green ring turns   drag the hat (or Alt+drag) moves it   Q/E turn (Shift fine)   [ ] or Ctrl+wheel size   "
		"Ctrl+arrows nudge   K accept   X wrong   H no head   B different body   N don't learn   C copy previous frame   V to rest of animation   "
		"Shift+V to next N   R re-suggest   Ctrl+H history   right-click: all of it   Ctrl+Z/Y undo/redo   "
		"wheel zoom   right/middle drag pan   F frame   O onion   T see-through   G skeleton");
	ImGui::PopStyleColor();
	g_prof.Lap(6);
	g_prof.EndFrame(now);
	ImGui::EndGroup();
	ActionsPopup(*c, d);
	DrawHistoryWindow(*c, d);
}

#endif
