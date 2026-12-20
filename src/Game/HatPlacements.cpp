#include "HatPlacements.h"

#ifdef BBCF_DEV_TOOLS
#include "Core/utils.h"
#include "Overlay/Window/HatEditor/HatSprites.h"

#include <Windows.h>

#include <map>
#endif

#include <algorithm>
#include <cstring>

namespace HatPlacements
{
namespace
{
	struct Row
	{
		const char* sprite;
		float brimLx, brimLy, brimRx, brimRy, curveX, curveY, tipX, tipY;
		float chunkX0, chunkY0, chunkX1, chunkY1;
		float canvasX, canvasY;   // where the first chunk's image canvas (0, 0) lands
		float sourceW, sourceH;   // the first chunk's source rectangle size (it starts at the canvas origin)
	};
	// tools/hat/make_shipped_hats.py, sorted by sprite name.
	const Row kKokonoe[] = {
#include "HatShipped_kk.inc"
	};
	struct Table { const char* tag; const Row* rows; size_t count; };
	const Table kTables[] = {
		{ "kk", kKokonoe, sizeof(kKokonoe) / sizeof(kKokonoe[0]) },
	};

	const Row* Shipped(const std::string& tag, const char* sprite)
	{
		for (const Table& t : kTables)
		{
			if (tag != t.tag)
				continue;
			const Row* end = t.rows + t.count;
			const Row* it = std::lower_bound(t.rows, end, sprite, [](const Row& r, const char* n) { return strcmp(r.sprite, n) < 0; });
			return it != end && !strcmp(it->sprite, sprite) ? it : nullptr;
		}
		return nullptr;
	}

	Hat::Placement PlacementOf(const Row& r)
	{
		Hat::Placement p;
		p.brimL = Hat::Vec(r.brimLx, r.brimLy);
		p.brimR = Hat::Vec(r.brimRx, r.brimRy);
		p.curve = Hat::Vec(r.curveX, r.curveY);
		p.tip = Hat::Vec(r.tipX, r.tipY);
		return p;
	}

#ifdef BBCF_DEV_TOOLS
	// Whether BBCF_IM\HatPlacements\<tag>.txt exists, looked at again every few seconds (the editor
	// writes it on its first save).
	bool LocalFile(const std::string& tag)
	{
		struct Seen { bool exists = false; unsigned long long at = 0; };
		static std::map<std::string, Seen> seen;
		Seen& s = seen[tag];
		const unsigned long long now = GetTickCount64();
		if (!s.at || now - s.at > 3000)
		{
			const std::wstring path = GamePathW(L"BBCF_IM\\HatPlacements\\" + std::wstring(tag.begin(), tag.end()) + L".txt");
			s.exists = GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
			s.at = now;
		}
		return s.exists;
	}
#endif
}

bool Find(const std::string& tag, const char* sprite, Hat::Placement* out)
{
#ifdef BBCF_DEV_TOOLS
	if (LocalFile(tag))
	{
		const Hat::Entry* e = Hat::Data(tag).Find(sprite);
		if (!e || e->status != Hat::Status_Done || !e->hasPoints)
			return false;
		*out = e->p;
		return true;
	}
#endif
	const Row* r = Shipped(tag, sprite);
	if (!r)
		return false;
	*out = PlacementOf(*r);
	return true;
}

bool FirstChunk(const std::string& tag, const char* sprite, float rect[4])
{
	if (const Row* r = Shipped(tag, sprite))
	{
		if (r->chunkX1 > r->chunkX0 && r->chunkY1 > r->chunkY0)
		{
			rect[0] = r->chunkX0; rect[1] = r->chunkY0; rect[2] = r->chunkX1; rect[3] = r->chunkY1;
			return true;
		}
	}
#ifdef BBCF_DEV_TOOLS
	// A sprite the mod does not ship a hat for (a character being done in the editor): the
	// editor's loader has every sprite's (loading it the first time takes a moment).
	if (const HatSprites::Character* c = HatSprites::Get(tag))
	{
		const int index = c->Find(sprite);
		if (index >= 0)
		{
			const HatSprites::Sprite& sp = c->sprites[(size_t)index];
			rect[0] = sp.chunkX0; rect[1] = sp.chunkY0; rect[2] = sp.chunkX1; rect[3] = sp.chunkY1;
			return rect[2] > rect[0] && rect[3] > rect[1];
		}
	}
#endif
	return false;
}

bool CanvasOrigin(const std::string& tag, const char* sprite, float* x, float* y, float* w, float* h)
{
	const Row* r = Shipped(tag, sprite);
	if (!r || r->sourceW <= 0.0f || r->sourceH <= 0.0f)
		return false;
	*x = r->canvasX;
	*y = r->canvasY;
	*w = r->sourceW;
	*h = r->sourceH;
	return true;
}

int ForEachShipped(const std::string& tag, const std::function<void(const char* sprite, const Hat::Placement& p)>& fn)
{
	for (const Table& t : kTables)
	{
		if (tag != t.tag)
			continue;
		for (size_t i = 0; i < t.count; ++i)
			fn(t.rows[i].sprite, PlacementOf(t.rows[i]));
		return (int)t.count;
	}
	return 0;
}
}
