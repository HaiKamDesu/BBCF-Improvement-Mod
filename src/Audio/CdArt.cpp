#include "CdArt.h"

#include "Audio/MusicCatalog.h"
#include "Core/BackgroundIo.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/GameArchive.h"
#include "Palette/PaletteThumbnails.h"

#include "miniz.h"

#include <Windows.h>
#include <objidl.h>
#include <shlwapi.h>
#include <gdiplus.h>
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "shlwapi.lib")

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>

namespace CdArt
{
namespace
{
	using Image = GameArchive::Image;
	using MusicCatalog::Parts::kW;
	using MusicCatalog::Parts::kH;

	// ---- Pixels (the same arithmetic as MusicCatalog's panels) -----------------------------
	struct Rgba { float r, g, b, a; };
	Rgba Unpack(unsigned int p) { return { ((p >> 16) & 0xFF) / 255.0f, ((p >> 8) & 0xFF) / 255.0f, (p & 0xFF) / 255.0f, (p >> 24) / 255.0f }; }

	// Over: raw pointers in the loops (a checked vector index costs more than the blend in a
	// dev build, and these run for every pixel of every layer).
	inline void BlendTo(Rgba& d, const Rgba& s)
	{
		if (s.a <= 0.0f) return;
		if (s.a >= 1.0f || d.a <= 0.0f) { d = s; return; }
		const float a = s.a + d.a * (1.0f - s.a);
		const float k = d.a * (1.0f - s.a);
		d.r = (s.r * s.a + d.r * k) / a;
		d.g = (s.g * s.a + d.g * k) / a;
		d.b = (s.b * s.a + d.b * k) / a;
		d.a = a;
	}

	inline void Blend(std::vector<Rgba>& canvas, size_t i, const Rgba& s) { BlendTo(canvas[i], s); }

	inline unsigned int At(const Image& img, int x, int y)
	{
		return x >= 0 && y >= 0 && x < img.width && y < img.height ? img.pixels[(size_t)y * img.width + x] : 0;
	}

	// Bilinear on raw pixels: all four inside is the usual case.
	inline Rgba BilinearRaw(const unsigned int* px, int w, int h, float u, float v)
	{
		const int x = (int)std::floor(u), y = (int)std::floor(v);
		const float fx = u - x, fy = v - y;
		unsigned int c[4];
		if (x >= 0 && y >= 0 && x + 1 < w && y + 1 < h)
		{
			const unsigned int* row = px + (size_t)y * w + x;
			c[0] = row[0]; c[1] = row[1]; c[2] = row[w]; c[3] = row[w + 1];
		}
		else
		{
			auto at = [&](int ax, int ay) { return ax >= 0 && ay >= 0 && ax < w && ay < h ? px[(size_t)ay * w + ax] : 0u; };
			c[0] = at(x, y); c[1] = at(x + 1, y); c[2] = at(x, y + 1); c[3] = at(x + 1, y + 1);
		}
		const float wt[4] = { (1 - fx) * (1 - fy), fx * (1 - fy), (1 - fx) * fy, fx * fy };
		float r = 0, g = 0, b = 0, a = 0;
		for (int k = 0; k < 4; ++k)
		{
			const float ca = (c[k] >> 24) * wt[k];
			if (ca <= 0.0f) continue;
			r += ((c[k] >> 16) & 0xFF) * ca; g += ((c[k] >> 8) & 0xFF) * ca; b += (c[k] & 0xFF) * ca; a += ca;
		}
		if (a <= 0.0f) return Rgba{ 0, 0, 0, 0 };
		const float inv = 1.0f / (a * 255.0f);
		return Rgba{ r * inv, g * inv, b * inv, a / 255.0f };
	}

	unsigned int To8(float v) { return (unsigned int)(std::min)(255.0f, (std::max)(0.0f, v * 255.0f + 0.5f)); }

	Image Full(const std::vector<Rgba>& canvas)
	{
		Image out;
		out.width = kW;
		out.height = kH;
		out.pixels.resize((size_t)kW * kH);
		for (size_t i = 0; i < out.pixels.size(); ++i)
		{
			const Rgba& c = canvas[i];
			out.pixels[i] = c.a > 0.0f ? (To8(c.a) << 24) | (To8(c.r) << 16) | (To8(c.g) << 8) | To8(c.b) : 0;
		}
		return out;
	}

	// Half size (what every place draws), as MusicCatalog keeps the game's panels.
	Image Half(const std::vector<Rgba>& canvas)
	{
		Image out;
		out.width = kW / 2;
		out.height = kH / 2;
		out.pixels.resize((size_t)out.width * out.height);
		for (int y = 0; y < out.height; ++y)
			for (int x = 0; x < out.width; ++x)
			{
				float r = 0, g = 0, bl = 0, al = 0;
				for (int k = 0; k < 4; ++k)
				{
					const Rgba& c = canvas[(size_t)(y * 2 + k / 2) * kW + x * 2 + k % 2];
					r += c.r * c.a; g += c.g * c.a; bl += c.b * c.a; al += c.a;
				}
				out.pixels[(size_t)y * out.width + x] = al > 0 ? (To8(al / 4) << 24) | (To8(r / al) << 16) | (To8(g / al) << 8) | To8(bl / al) : 0;
			}
		return out;
	}

	// An image and its halvings (so a big picture shown small is not grainy).
	struct Mipped
	{
		std::vector<Image> levels;
		size_t Bytes() const { size_t b = 0; for (const Image& i : levels) b += i.pixels.size() * 4; return b; }
	};

	Image HalfOf(const Image& src)
	{
		Image out;
		out.width = (std::max)(1, src.width / 2);
		out.height = (std::max)(1, src.height / 2);
		out.pixels.resize((size_t)out.width * out.height);
		// Weighed by alpha, in integers (a 4000x3000 picture is 12 million pixels).
		const unsigned int* sp = src.pixels.data();
		unsigned int* dp = out.pixels.data();
		const int sw = src.width, sh = src.height;
		for (int y = 0; y < out.height; ++y)
			for (int x = 0; x < out.width; ++x)
			{
				unsigned int r = 0, g = 0, b = 0, a = 0;
				for (int k = 0; k < 4; ++k)
				{
					const int sx = (std::min)(sw - 1, x * 2 + k % 2), sy = (std::min)(sh - 1, y * 2 + k / 2);
					const unsigned int c = sp[(size_t)sy * sw + sx], ca = c >> 24;
					r += ((c >> 16) & 0xFF) * ca; g += ((c >> 8) & 0xFF) * ca; b += (c & 0xFF) * ca; a += ca;
				}
				dp[(size_t)y * out.width + x] = a ? (((a + 2) / 4) << 24) | ((r / a) << 16) | ((g / a) << 8) | (b / a) : 0;
			}
		return out;
	}

	// Down to `maxSide` (halving), then halvings down to 16 a side.
	std::shared_ptr<Mipped> MakeMips(Image img, int maxSide)
	{
		auto m = std::make_shared<Mipped>();
		while (img.width > maxSide || img.height > maxSide)
			img = HalfOf(img);
		m->levels.push_back(std::move(img));
		while (m->levels.back().width > 16 && m->levels.back().height > 16)
			m->levels.push_back(HalfOf(m->levels.back()));
		return m;
	}

	// ---- What has been read: the size of each source, for the editor's boxes ---------------
	std::mutex g_sizeMutex;
	std::map<std::string, std::pair<float, float>> g_sizes;

	void NoteSize(const std::string& key, float w, float h)
	{
		std::lock_guard<std::mutex> lock(g_sizeMutex);
		g_sizes[key] = { w, h };
	}

	bool KnownSize(const std::string& key, float* w, float* h)
	{
		std::lock_guard<std::mutex> lock(g_sizeMutex);
		auto it = g_sizes.find(key);
		if (it == g_sizes.end()) return false;
		*w = it->second.first;
		*h = it->second.second;
		return true;
	}

	// ---- The user's images, decoded: a few kept, by path -----------------------------------
	std::mutex g_imageMutex;
	std::map<std::string, std::shared_ptr<const Mipped>> g_images;   // empty: could not be read
	std::vector<std::string> g_imageOrder;                            // oldest first
	const int kMaxImageSide = 2048;

	std::shared_ptr<const Mipped> LoadImage(const std::string& path)
	{
		if (path.empty())
			return nullptr;
		{
			std::lock_guard<std::mutex> lock(g_imageMutex);
			auto it = g_images.find(path);
			if (it != g_images.end())
			{
				g_imageOrder.erase(std::remove(g_imageOrder.begin(), g_imageOrder.end(), path), g_imageOrder.end());
				g_imageOrder.push_back(path);
				return it->second->levels.empty() ? nullptr : it->second;
			}
		}
		Image img;
		std::shared_ptr<Mipped> mips;
		if (MusicCatalog::Parts::DecodePicture(path, img) && img.width > 0 && img.height > 0)
		{
			const float w = (float)img.width, h = (float)img.height;
			mips = MakeMips(std::move(img), kMaxImageSide);
			// The size as the layer knows it: the file's own (the matrix is in its pixels).
			NoteSize("img:" + path, w, h);
		}
		else
		{
			mips = std::make_shared<Mipped>();
			LOG(1, "[CdArt] could not read the picture %s\n", path.c_str());
		}
		std::lock_guard<std::mutex> lock(g_imageMutex);
		g_images[path] = mips;
		g_imageOrder.erase(std::remove(g_imageOrder.begin(), g_imageOrder.end(), path), g_imageOrder.end());
		g_imageOrder.push_back(path);
		// At most ~128 MB of decoded pictures (a 2048x2048 one and its halvings are 21 MB); the
		// newest four stay.
		size_t bytes = 0;
		for (const auto& kv : g_images) bytes += kv.second->Bytes();
		while (g_imageOrder.size() > 4 && bytes > 128u * 1024 * 1024)
		{
			auto old = g_images.find(g_imageOrder.front());
			if (old != g_images.end()) { bytes -= old->second->Bytes(); g_images.erase(old); }
			g_imageOrder.erase(g_imageOrder.begin());
		}
		return mips->levels.empty() ? nullptr : mips;
	}

	std::shared_ptr<const Mipped> LoadCrest(int c)
	{
		static std::mutex mutex;
		static std::map<int, std::shared_ptr<const Mipped>> crests;
		{
			std::lock_guard<std::mutex> lock(mutex);
			auto it = crests.find(c);
			if (it != crests.end()) return it->second;
		}
		std::shared_ptr<const Mipped> m;
		if (auto raw = MusicCatalog::Parts::CrestImage(c))
		{
			// Cut to the emblem itself (the file is mostly see-through): its box on the canvas
			// is the emblem's, and it turns around its own middle. "crestofs": how far that
			// middle is from the file's, in file pixels.
			int x0 = raw->width, y0 = raw->height, x1 = -1, y1 = -1;
			for (int y = 0; y < raw->height; ++y)
				for (int x = 0; x < raw->width; ++x)
					if ((raw->pixels[(size_t)y * raw->width + x] >> 24) > 8)
					{
						x0 = (std::min)(x0, x); x1 = (std::max)(x1, x); y0 = (std::min)(y0, y); y1 = (std::max)(y1, y);
					}
			Image cut;
			if (x1 < x0) { x0 = y0 = 0; x1 = raw->width - 1; y1 = raw->height - 1; }
			cut.width = x1 - x0 + 1;
			cut.height = y1 - y0 + 1;
			cut.pixels.resize((size_t)cut.width * cut.height);
			for (int y = 0; y < cut.height; ++y)
				memcpy(&cut.pixels[(size_t)y * cut.width], &raw->pixels[(size_t)(y + y0) * raw->width + x0], (size_t)cut.width * 4);
			NoteSize("crestofs:" + std::to_string(c), (x0 + x1 + 1) * 0.5f - raw->width * 0.5f, (y0 + y1 + 1) * 0.5f - raw->height * 0.5f);
			NoteSize("crest:" + std::to_string(c), (float)cut.width, (float)cut.height);
			m = MakeMips(std::move(cut), 1024);
		}
		std::lock_guard<std::mutex> lock(mutex);
		crests[c] = m;
		return m;
	}

	// ---- Composing ---------------------------------------------------------------------------
	// Where the half-moon is (pictures are clipped to it) and the disc's outline (the half-moon
	// plus the rim: a game CD keeps its own rim).
	struct Masks { std::vector<unsigned char> moon, outline; bool ok = false; };

	const Masks& GetMasks()
	{
		static Masks masks;
		static std::once_flag once;
		std::call_once(once, [] {
			const Image* moon = MusicCatalog::Parts::Fixed("mask_blazon2");
			const Image* base = MusicCatalog::Parts::Fixed("base");
			masks.moon.assign((size_t)kW * kH, 1);
			masks.outline.assign((size_t)kW * kH, 1);
			if (!moon)
				return;
			for (int y = 0; y < kH; ++y)
				for (int x = 0; x < kW; ++x)
				{
					const size_t i = (size_t)y * kW + x;
					const bool in = (At(*moon, x - (moon->width - kW) / 2, y - (moon->height - kH) / 2) >> 24) != 0;
					const bool rim = base && (At(*base, x - (base->width - kW) / 2, y - (base->height - kH) / 2) >> 24) != 0;
					masks.moon[i] = in;
					masks.outline[i] = in || rim;
				}
			masks.ok = true;
		});
		return masks;
	}

	// A fixed part centred on the panel (the frame), as the game draws it.
	void DrawPart(std::vector<Rgba>& canvas, const Image* part)
	{
		if (!part)
			return;
		const int ox = (part->width - kW) / 2, oy = (part->height - kH) / 2;
		for (int y = 0; y < kH; ++y)
			for (int x = 0; x < kW; ++x)
				Blend(canvas, (size_t)y * kW + x, Unpack(At(*part, x + ox, y + oy)));
	}

	float Clamp01(float v) { return (std::min)(1.0f, (std::max)(0.0f, v)); }

	// What a layer draws from, and where its type puts it.
	struct Source
	{
		std::vector<const Image*> levels;     // [0] full size
		std::shared_ptr<const void> hold;
		float w = 0, h = 0, scale = 1, cx = kW * 0.5f, cy = kH * 0.5f;
	};

	bool GetSource(const Layer& l, Source& s, bool cachedOnly)
	{
		switch (l.type)
		{
		case Layer_Gradient:
			s.w = (float)kW; s.h = (float)kH;
			return true;
		case Layer_Crest:
		{
			MusicCatalog::Parts::CrestPlacement(l.character, &s.cx, &s.cy, &s.scale);
			if (!cachedOnly)
			{
				auto m = LoadCrest(l.character);
				if (!m || m->levels.empty()) return false;
				for (const Image& i : m->levels) s.levels.push_back(&i);
				s.hold = m;
			}
			float dx = 0, dy = 0;
			if (!KnownSize("crest:" + std::to_string(l.character), &s.w, &s.h) || !KnownSize("crestofs:" + std::to_string(l.character), &dx, &dy))
				return false;
			s.cx += dx * s.scale;
			s.cy += dy * s.scale;
			return true;
		}
		case Layer_Vs:
		case Layer_Disc:
		{
			const char* name = l.type == Layer_Vs ? "vs" : "base";
			if (cachedOnly)
				return KnownSize(name, &s.w, &s.h);
			const Image* part = MusicCatalog::Parts::Fixed(name);
			if (!part || part->width <= 0) return false;
			s.levels.push_back(part);
			s.w = (float)part->width; s.h = (float)part->height;
			NoteSize(name, s.w, s.h);
			return true;
		}
		case Layer_GameCd:
		{
			s.w = (float)kW; s.h = (float)kH;
			if (cachedOnly)
				return true;
			auto panel = MusicCatalog::Parts::FullPanel(MusicCatalog::FindById(l.song));
			if (!panel || panel->pixels.empty()) return false;
			s.levels.push_back(panel.get());
			s.hold = panel;
			return true;
		}
		case Layer_Image:
		{
			float w = 0, h = 0;
			if (cachedOnly)
			{
				if (!KnownSize("img:" + l.image, &w, &h)) return false;
			}
			else
			{
				auto m = LoadImage(l.image);
				if (!m) return false;
				for (const Image& i : m->levels) s.levels.push_back(&i);
				s.hold = m;
				if (!KnownSize("img:" + l.image, &w, &h)) { w = (float)m->levels[0].width; h = (float)m->levels[0].height; }
			}
			s.w = w; s.h = h;
			// Covering the panel at scale 1, as the Jukebox always placed pictures.
			s.scale = (std::max)((float)kW / w, (float)kH / h);
			return true;
		}
		default:
			return false;
		}
	}

	bool Invert(const float m[6], float inv[6])
	{
		const float det = m[0] * m[3] - m[1] * m[2];
		if (std::fabs(det) < 1e-9f) return false;
		const float id = 1.0f / det;
		inv[0] = m[3] * id; inv[1] = -m[1] * id; inv[2] = -m[2] * id; inv[3] = m[0] * id;
		inv[4] = -(inv[0] * m[4] + inv[1] * m[5]);
		inv[5] = -(inv[2] * m[4] + inv[3] * m[5]);
		return true;
	}

	// A gradient's colours, 256 steps.
	void GradientTable(const Layer& l, Rgba table[256])
	{
		std::vector<Stop> stops = l.stops;
		if (stops.empty()) stops = { { 0.0f, 0xFF000000u }, { 1.0f, 0xFFFFFFFFu } };
		std::sort(stops.begin(), stops.end(), [](const Stop& a, const Stop& b) { return a.pos < b.pos; });
		for (int i = 0; i < 256; ++i)
		{
			const float u = i / 255.0f;
			Rgba c;
			if (u <= stops.front().pos) c = Unpack(stops.front().colour);
			else if (u >= stops.back().pos) c = Unpack(stops.back().colour);
			else
			{
				size_t k = 1;
				while (k < stops.size() && stops[k].pos < u) ++k;
				const Stop& a = stops[k - 1];
				const Stop& b = stops[k];
				const float f = b.pos > a.pos ? (u - a.pos) / (b.pos - a.pos) : 0.0f;
				const Rgba ca = Unpack(a.colour), cb = Unpack(b.colour);
				// Mixed with the see-through part weighed in (no dark fringe towards clear).
				c.a = ca.a + (cb.a - ca.a) * f;
				if (c.a > 0.0f)
				{
					c.r = (ca.r * ca.a * (1 - f) + cb.r * cb.a * f) / c.a;
					c.g = (ca.g * ca.a * (1 - f) + cb.g * cb.a * f) / c.a;
					c.b = (ca.b * ca.a * (1 - f) + cb.b * cb.a * f) / c.a;
				}
				else
					c.r = c.g = c.b = 0.0f;
			}
			table[i] = c;
		}
	}

	void DrawLayer(std::vector<Rgba>& canvas, const Layer& l, const Masks& m)
	{
		if (!l.visible || l.opacity <= 0.0f)
			return;
		const float opacity = Clamp01(l.opacity);
		// Nothing ever reaches outside the disc's outline (the half-moon plus the rim, the shape of a
		// game CD): a layer moved past it is cut there. `clip` cuts a picture to the half-moon.
		const std::vector<unsigned char>* clip = l.clip && l.type != Layer_GameCd ? &m.moon : &m.outline;
		if (l.type == Layer_Solid)
		{
			Rgba f = Unpack(l.colour);
			f.a *= opacity;
			Rgba* cv = canvas.data();
			const unsigned char* cp = clip ? clip->data() : nullptr;
			for (size_t i = 0, n = canvas.size(); i < n; ++i)
				if (!cp || cp[i]) BlendTo(cv[i], f);
			return;
		}
		Source s;
		if (!GetSource(l, s, false))
			return;
		float mat[6], inv[6];
		MakeMatrix(l.t, s.scale, s.cx, s.cy, mat);
		if (!Invert(mat, inv))
			return;
		if (l.type == Layer_Gradient)
		{
			Rgba table[256];
			GradientTable(l, table);
			const float hw = s.w * 0.5f, hh = s.h * 0.5f;
			Rgba* cv = canvas.data();
			const unsigned char* cp = clip ? clip->data() : nullptr;
			for (int y = 0; y < kH; ++y)
				for (int x = 0; x < kW; ++x)
				{
					const size_t i = (size_t)y * kW + x;
					if (cp && !cp[i]) continue;
					const float px = x + 0.5f, py = y + 0.5f;
					const float lx = inv[0] * px + inv[1] * py + inv[4], ly = inv[2] * px + inv[3] * py + inv[5];
					float u = l.gradient == 1 ? std::sqrt((lx / hw) * (lx / hw) + (ly / hh) * (ly / hh)) : lx / s.w + 0.5f;
					u = Clamp01(u);
					Rgba c = table[(int)(u * 255.0f + 0.5f)];
					c.a *= opacity;
					BlendTo(cv[i], c);
				}
			return;
		}
		// A picture: its bounding box on the panel, then each pixel read back through the matrix.
		const float hw = s.w * 0.5f, hh = s.h * 0.5f;
		float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
		const float corners[4][2] = { { -hw, -hh }, { hw, -hh }, { hw, hh }, { -hw, hh } };
		for (const auto& c : corners)
		{
			const float px = mat[0] * c[0] + mat[1] * c[1] + mat[4], py = mat[2] * c[0] + mat[3] * c[1] + mat[5];
			x0 = (std::min)(x0, px); x1 = (std::max)(x1, px); y0 = (std::min)(y0, py); y1 = (std::max)(y1, py);
		}
		const int ix0 = (std::max)(0, (int)std::floor(x0) - 1), ix1 = (std::min)(kW, (int)std::ceil(x1) + 1);
		const int iy0 = (std::max)(0, (int)std::floor(y0) - 1), iy1 = (std::min)(kH, (int)std::ceil(y1) + 1);
		if (ix0 >= ix1 || iy0 >= iy1)
			return;
		// The halving to read from: the smallest still at least as fine as the panel.
		const float sx = std::sqrt(mat[0] * mat[0] + mat[2] * mat[2]), sy = std::sqrt(mat[1] * mat[1] + mat[3] * mat[3]);
		const float shown = (std::min)(sx, sy) * (s.levels.empty() || s.levels[0]->width <= 0 ? 1.0f : s.levels[0]->width / s.w);
		size_t level = 0;
		while (level + 1 < s.levels.size() && shown * (float)(2u << level) <= 1.0f)
			++level;
		const Image& img = *s.levels[level];
		// Source pixels of the file -> pixels of this level.
		const float fx = img.width / s.w, fy = img.height / s.h;
		const Rgba tint = Unpack(l.colour | 0xFF000000u);
		const bool tinted = (l.colour & 0x00FFFFFFu) != 0x00FFFFFFu;
		Rgba* cv = canvas.data();
		const unsigned char* cp = clip ? clip->data() : nullptr;
		const unsigned int* srcPx = img.pixels.data();
		for (int y = iy0; y < iy1; ++y)
			for (int x = ix0; x < ix1; ++x)
			{
				const size_t i = (size_t)y * kW + x;
				if (cp && !cp[i]) continue;
				const float px = x + 0.5f, py = y + 0.5f;
				const float lx = inv[0] * px + inv[1] * py + inv[4] + hw, ly = inv[2] * px + inv[3] * py + inv[5] + hh;
				if (lx < -1.0f || ly < -1.0f || lx > s.w + 1.0f || ly > s.h + 1.0f) continue;
				Rgba p = BilinearRaw(srcPx, img.width, img.height, lx * fx - 0.5f, ly * fy - 0.5f);
				if (p.a <= 0.0f) continue;
				if (tinted) { p.r *= tint.r; p.g *= tint.g; p.b *= tint.b; }
				p.a *= opacity;
				BlendTo(cv[i], p);
			}
	}

	// Layers [from, to) onto `canvas`; `frame`: the frame over them.
	void DrawLayers(std::vector<Rgba>& canvas, const std::vector<Layer>& layers, size_t from, size_t to, bool frame, const Masks& m)
	{
		for (size_t i = from; i < to && i < layers.size(); ++i)
			DrawLayer(canvas, layers[i], m);
		if (frame)
			DrawPart(canvas, MusicCatalog::Parts::Fixed("waku"));
	}

	bool Compose(const Design& d, std::vector<Rgba>& canvas)
	{
		canvas.assign((size_t)kW * kH, Rgba{ 0, 0, 0, 0 });
		const Masks& m = GetMasks();
		if (!m.ok)
			return false;
		if (d.mode == Mode_Vanilla)
		{
			// The game's picture as it is (it has the frame).
			if (auto panel = MusicCatalog::Parts::FullPanel(MusicCatalog::FindById(d.vanilla)))
				for (size_t i = 0; i < canvas.size() && i < panel->pixels.size(); ++i)
					canvas[i] = Unpack(panel->pixels[i]);
			return true;
		}
		DrawLayers(canvas, d.layers, 0, d.layers.size(), true, m);
		return true;
	}

	// ---- Composed pictures, by design ------------------------------------------------------
	std::mutex g_mutex;
	std::map<std::string, Image> g_composed;   // key -> 256x128 (empty: could not be made)
	std::set<std::string> g_pending;
	std::map<std::string, std::string> g_lastReady;   // owner -> key (drawing thread only)

	// ---- Composed pictures kept between sessions (cache\cd_art.bin, 2026-12-17) -------------
	// Composing a CD decodes its pictures (GDI+, often a few MB of PNG each): 0.1-4 s per CD on
	// the background thread at boot. The composed 256x128 pictures are kept by design, with a
	// stamp of the size and write time of every picture file the design uses; a changed or
	// missing file composes it again.
	const wchar_t* const kCacheName = L"cd_art.bin";
	const size_t kCacheMax = 64;
	bool g_cacheDirty = false;   // under g_mutex: composed since the file was written

	// Hash of (size, write time) of each of the design's picture files; 0 when one is missing.
	unsigned long long ImagesStamp(const Design& d)
	{
		unsigned long long h = 1469598103934665603ull;
		auto mix = [&](unsigned long long v) { for (int i = 0; i < 8; ++i) { h ^= (v >> (i * 8)) & 0xFF; h *= 1099511628211ull; } };
		std::set<std::string> seen;
		for (const std::string& path : d.Images())
		{
			if (!seen.insert(path).second) continue;
			WIN32_FILE_ATTRIBUTE_DATA info;
			if (!GetFileAttributesExW(utf8_to_utf16(path).c_str(), GetFileExInfoStandard, &info))
				return 0;
			mix(((unsigned long long)info.nFileSizeHigh << 32) | info.nFileSizeLow);
			mix(((unsigned long long)info.ftLastWriteTime.dwHighDateTime << 32) | info.ftLastWriteTime.dwLowDateTime);
		}
		return h;
	}

	// The panel archive the disc, mask and frame come from: another game version is another
	// cache. (The game's own CD pictures have their own cache in MusicCatalog.)
	unsigned long long CacheKey()
	{
		return GameArchive::FilesKey({ L"data\\ETC\\char_select_simg.pac" }, 0xCDA3u + kW * 7 + kH);
	}

	// Composed pictures read from the file, by CacheName; taken by Build (under g_mutex).
	std::map<std::string, Image> g_cached;

	unsigned long long Fnv(const std::string& s)
	{
		unsigned long long h = 1469598103934665603ull;
		for (unsigned char ch : s) { h ^= ch; h *= 1099511628211ull; }
		return h;
	}

	// An entry's name: hash of the design (its text is far longer than the cache file's
	// 256-character names) and the stamp of its picture files, both in hex. "" when a picture
	// file is missing: nothing to keep.
	std::string CacheName(const Design& d, const std::string& key)
	{
		const unsigned long long stamp = ImagesStamp(d);
		if (stamp == 0)
			return std::string();
		char name[40];
		sprintf_s(name, "%016llx|%016llx", Fnv(key), stamp);
		return name;
	}

	void LoadCache()
	{
		const unsigned long long t0 = GetTickCount64();
		std::vector<std::pair<std::string, Image>> cached;
		if (!GameArchive::LoadImageCache(kCacheName, CacheKey(), cached))
			return;
		std::lock_guard<std::mutex> lock(g_mutex);
		for (auto& entry : cached)
			if (!entry.second.pixels.empty())
				g_cached[entry.first] = std::move(entry.second);
		LOG(1, "[CdArt] %u composed CD picture(s) read from the cache in %llu ms\n", (unsigned)g_cached.size(), GetTickCount64() - t0);
	}

	void SaveCache()
	{
		std::vector<std::pair<std::string, Image>> images;
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			if (!g_cacheDirty)
				return;
			g_cacheDirty = false;
			for (const auto& kv : g_composed)
				if (!kv.second.pixels.empty() && images.size() < kCacheMax)
					images.emplace_back(kv.first, kv.second);
		}
		std::vector<std::pair<std::string, Image>> toCache;
		for (auto& entry : images)
		{
			Design d;
			const std::string name = Design::Parse(entry.first, d) ? CacheName(d, entry.first) : std::string();
			if (!name.empty())
				toCache.emplace_back(name, std::move(entry.second));
		}
		GameArchive::SaveImageCache(kCacheName, CacheKey(), toCache);
	}

	void Build(Design d, std::string key)
	{
		// From the cache when its picture files are the ones it was composed from.
		const std::string name = CacheName(d, key);
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			auto hit = name.empty() ? g_cached.end() : g_cached.find(name);
			if (hit != g_cached.end())
			{
				g_composed[key] = std::move(hit->second);
				g_cached.erase(hit);
				g_pending.erase(key);
				return;
			}
		}
		std::vector<Rgba> canvas;
		Image half;
		if (Compose(d, canvas))
			half = Half(canvas);
		bool save = false;
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			g_cacheDirty = g_cacheDirty || !half.pixels.empty();
			g_composed[key] = std::move(half);
			g_pending.erase(key);
			save = g_pending.empty() && g_cacheDirty;
		}
		// Once no other CD waits to be composed: one write for the batch.
		if (save)
			SaveCache();
	}

	std::string TexKey(const char* prefix, const std::string& key)
	{
		char out[64];
		sprintf_s(out, "%s%016llx", prefix, Fnv(key));
		return out;
	}

	ImTextureID Tex(const std::string& key, const Image& img)
	{
		if (img.pixels.empty()) return 0;
		if (ImTextureID cached = PaletteThumbnails::FindCached(key))
			return cached;
		return PaletteThumbnails::GetFromPixels(key, img.pixels.data(), img.width, img.height);
	}

	void Fit(ImDrawList* draw, ImTextureID tex, int w, int h, const ImVec2& min, const ImVec2& max)
	{
		const float bw = max.x - min.x, bh = max.y - min.y;
		const float scale = (std::min)(bw / w, bh / h);
		const ImVec2 size(w * scale, h * scale);
		const ImVec2 a(min.x + (bw - size.x) * 0.5f, min.y + (bh - size.y) * 0.5f);
		draw->AddImage(ImTextureRef(tex), a, ImVec2(a.x + size.x, a.y + size.y));
	}

	// ---- The editor's preview: one thread, latest design wins ------------------------------
	struct Preview
	{
		std::mutex mutex;
		std::condition_variable wake;
		Design want;
		int wantFocus = -1;
		unsigned int wantGen = 0, doneGen = 0, askedGen = 0;
		bool asked = false;
		Image full, half;
		bool started = false;
		unsigned int lastMs = 0;
		int lastComposed = 0;
	};
	// Never destroyed: the thread may still be waiting when the process ends.
	Preview* const g_preview = new Preview();

	// The layers under and over the one being edited, kept composed (preview thread only).
	struct Stack
	{
		unsigned long long belowKey = 0, aboveKey = 0;
		bool haveBelow = false, haveAbove = false;
		std::vector<Rgba> below, above;
	};

	unsigned long long RangeKey(const std::vector<Layer>& layers, size_t from, size_t to)
	{
		unsigned long long h = 1469598103934665603ull ^ (unsigned long long)(to - from);
		for (size_t i = from; i < to; ++i) { h ^= layers[i].Hash(); h *= 1099511628211ull; }
		return h;
	}

	// The design with the layers under and over `focus` taken from `stack` when they are the
	// same as last time. Returns how many layers were composed.
	int ComposeFocused(const Design& d, int focus, Stack& stack, std::vector<Rgba>& canvas)
	{
		const Masks& m = GetMasks();
		const size_t n = d.layers.size();
		if (d.mode == Mode_Vanilla || focus < 0 || (size_t)focus >= n || n < 3 || !m.ok)
		{
			Compose(d, canvas);
			stack.haveBelow = stack.haveAbove = false;
			return d.mode == Mode_Vanilla ? 1 : (int)n;
		}
		int composed = 0;
		const unsigned long long below = RangeKey(d.layers, 0, (size_t)focus), above = RangeKey(d.layers, (size_t)focus + 1, n);
		if (!stack.haveBelow || stack.belowKey != below)
		{
			stack.below.assign((size_t)kW * kH, Rgba{ 0, 0, 0, 0 });
			DrawLayers(stack.below, d.layers, 0, (size_t)focus, false, m);
			stack.belowKey = below;
			stack.haveBelow = true;
			composed += focus;
		}
		if (!stack.haveAbove || stack.aboveKey != above)
		{
			stack.above.assign((size_t)kW * kH, Rgba{ 0, 0, 0, 0 });
			DrawLayers(stack.above, d.layers, (size_t)focus + 1, n, true, m);
			stack.aboveKey = above;
			stack.haveAbove = true;
			composed += (int)(n - focus - 1);
		}
		canvas = stack.below;
		DrawLayer(canvas, d.layers[focus], m);
		++composed;
		Rgba* cv = canvas.data();
		const Rgba* av = stack.above.data();
		for (size_t i = 0, n = canvas.size(); i < n; ++i)
			BlendTo(cv[i], av[i]);
		return composed;
	}

	void PreviewThread()
	{
		// (Normal: below it, a busy PC left the editor without a picture for half a minute.)
		Preview& p = *g_preview;
		unsigned int taken = 0;
		Stack stack;
		for (;;)
		{
			Design d;
			unsigned int gen = 0;
			int focus = -1;
			{
				std::unique_lock<std::mutex> lock(p.mutex);
				p.wake.wait(lock, [&] { return p.wantGen != taken; });
				taken = gen = p.wantGen;
				d = p.want;
				focus = p.wantFocus;
			}
			LARGE_INTEGER f, a, b;
			QueryPerformanceFrequency(&f);
			QueryPerformanceCounter(&a);
			std::vector<Rgba> canvas;
			const int composed = ComposeFocused(d, focus, stack, canvas);
			Image full = Full(canvas), half = Half(canvas);
			QueryPerformanceCounter(&b);
			const unsigned int ms = (unsigned int)((b.QuadPart - a.QuadPart) * 1000 / f.QuadPart);
			{
				std::lock_guard<std::mutex> lock(p.mutex);
				p.full = std::move(full);
				p.half = std::move(half);
				p.doneGen = gen;
				p.lastMs = ms;
				p.lastComposed = composed;
			}
			// At most ~30 new pictures a second while something is dragged: each one is a new
			// texture for the drawing thread to upload.
			if (ms < 33)
				Sleep(33 - ms);
		}
	}

	// Values in the saved text: ';' and '=' and '%' and '|' escaped (a path may hold them).
	std::string Escape(const std::string& v)
	{
		std::string out;
		for (char ch : v)
		{
			if (ch == '%') out += "%25";
			else if (ch == ';') out += "%3B";
			else if (ch == '=') out += "%3D";
			else if (ch == '|') out += "%7C";
			else if (ch == '\n') out += "%0A";
			else if (ch == '\r') out += "%0D";
			else out += ch;
		}
		return out;
	}

	std::string Unescape(const std::string& v)
	{
		std::string out;
		for (size_t i = 0; i < v.size(); ++i)
		{
			if (v[i] == '%' && i + 2 < v.size())
			{
				const std::string hex = v.substr(i + 1, 2);
				char* end = nullptr;
				const long c = strtol(hex.c_str(), &end, 16);
				if (end && *end == 0) { out += (char)c; i += 2; continue; }
			}
			out += v[i];
		}
		return out;
	}

	float ClampF(float v, float lo, float hi) { return std::isfinite(v) ? (std::min)(hi, (std::max)(lo, v)) : lo; }

	const char* const kTypeKeys[Layer_Count] = { "solid", "grad", "crest", "vs", "img", "cd", "disc" };

	std::string F(float v)
	{
		char b[32];
		sprintf_s(b, "%.4g", v);
		return b;
	}

	std::string Hex(unsigned int v)
	{
		char b[16];
		sprintf_s(b, "%08X", v);
		return b;
	}

	// ---- Version 1 (12-17): fixed layers, read into the same picture -----------------------
	Design FromVersion1(const std::vector<std::pair<std::string, std::string>>& items)
	{
		struct Fit { float z = 1, x = 0, y = 0, a = 0; };
		bool disc = true, fill = false, front = false, vs = false;
		unsigned int dt = 0xFFFFFFFFu, fc = 0xFF20202Au, ct = 0x80FFFFFFu;
		int bg = 0, bcd = -1, crest = -1;
		float bo = 1, fo = 1;
		std::string bimg, fimg;
		Fit bf, ff;
		for (const auto& kv : items)
		{
			const std::string& k = kv.first;
			const std::string& raw = kv.second;
			const float f = (float)atof(raw.c_str());
			const int i = atoi(raw.c_str());
			const unsigned int c = (unsigned int)strtoul(raw.c_str(), nullptr, 16);
			if (k == "disc") disc = i != 0;
			else if (k == "dt") dt = c;
			else if (k == "fill") fill = i != 0;
			else if (k == "fc") fc = c;
			else if (k == "bg") bg = (i >= 0 && i <= 2) ? i : 0;
			else if (k == "bcd") bcd = i;
			else if (k == "bo") bo = ClampF(f, 0.0f, 1.0f);
			else if (k == "bimg") bimg = Unescape(raw);
			else if (k == "bz") bf.z = ClampF(f, 0.05f, 16.0f);
			else if (k == "bx") bf.x = ClampF(f, -4.0f, 4.0f);
			else if (k == "by") bf.y = ClampF(f, -4.0f, 4.0f);
			else if (k == "ba") bf.a = ClampF(f, -360.0f, 360.0f);
			else if (k == "front") front = i != 0;
			else if (k == "fo") fo = ClampF(f, 0.0f, 1.0f);
			else if (k == "fimg") fimg = Unescape(raw);
			else if (k == "fz") ff.z = ClampF(f, 0.05f, 16.0f);
			else if (k == "fx") ff.x = ClampF(f, -4.0f, 4.0f);
			else if (k == "fy") ff.y = ClampF(f, -4.0f, 4.0f);
			else if (k == "fa") ff.a = ClampF(f, -360.0f, 360.0f);
			else if (k == "crest") crest = (i >= 0 && i < 36) ? i : -1;
			else if (k == "ct") ct = c;
			else if (k == "vs") vs = i != 0;
			// frame / ft: the frame is always there now, in the game's colours.
		}
		Design d;
		// Only the game's CD, where it was: that CD as it is.
		if (!disc && !fill && bg == 1 && bf.z == 1 && bf.x == 0 && bf.y == 0 && bf.a == 0 && bo >= 1.0f && crest < 0 && !front && !vs)
		{
			d.mode = Mode_Vanilla;
			d.vanilla = bcd;
			return d;
		}
		auto place = [](Layer& l, const Fit& f) { l.t.sx = l.t.sy = f.z; l.t.x = f.x; l.t.y = f.y; l.t.angle = f.a; };
		if (disc)
		{
			Layer l = NewLayer(Layer_Disc, 0);
			l.colour = dt | 0xFF000000u;
			l.opacity = (dt >> 24) / 255.0f;
			d.layers.push_back(l);
		}
		if (fill)
		{
			Layer l = NewLayer(Layer_Solid, 0);
			l.colour = fc | 0xFF000000u;
			l.opacity = (fc >> 24) / 255.0f;
			d.layers.push_back(l);
		}
		if (bg == 1)
		{
			Layer l = NewLayer(Layer_GameCd, 0);
			l.song = bcd;
			l.opacity = bo;
			place(l, bf);
			d.layers.push_back(l);
		}
		else if (bg == 2)
		{
			Layer l = NewLayer(Layer_Image, 0);
			l.image = bimg;
			l.opacity = bo;
			place(l, bf);
			d.layers.push_back(l);
		}
		if (crest >= 0)
		{
			Layer l = NewLayer(Layer_Crest, crest);
			l.colour = ct | 0xFF000000u;
			l.opacity = (ct >> 24) / 255.0f;
			d.layers.push_back(l);
		}
		if (front)
		{
			Layer l = NewLayer(Layer_Image, 0);
			l.image = fimg;
			l.opacity = fo;
			place(l, ff);
			d.layers.push_back(l);
		}
		if (vs)
			d.layers.push_back(NewLayer(Layer_Vs, 0));
		return d;
	}

	// ---- GDI+ (the share picture's JPEG) -------------------------------------------------------
	bool GdiplusReady()
	{
		static ULONG_PTR token = 0;
		static std::once_flag started;
		std::call_once(started, [] {
			Gdiplus::GdiplusStartupInput input;
			Gdiplus::GdiplusStartup(&token, &input, nullptr);
		});
		return token != 0;
	}

	bool JpegClsid(CLSID* out)
	{
		UINT count = 0, size = 0;
		if (Gdiplus::GetImageEncodersSize(&count, &size) != Gdiplus::Ok || size == 0)
			return false;
		std::vector<unsigned char> buf(size);
		Gdiplus::ImageCodecInfo* codecs = (Gdiplus::ImageCodecInfo*)buf.data();
		if (Gdiplus::GetImageEncoders(count, size, codecs) != Gdiplus::Ok)
			return false;
		for (UINT i = 0; i < count; ++i)
			if (wcscmp(codecs[i].MimeType, L"image/jpeg") == 0)
			{
				*out = codecs[i].Clsid;
				return true;
			}
		return false;
	}

	bool EncodeJpeg(std::vector<unsigned int>& rgb, int w, int h, ULONG quality, std::vector<unsigned char>& out)
	{
		CLSID clsid;
		if (!GdiplusReady() || !JpegClsid(&clsid))
			return false;
		Gdiplus::Bitmap bitmap(w, h, w * 4, PixelFormat32bppRGB, (BYTE*)rgb.data());
		if (bitmap.GetLastStatus() != Gdiplus::Ok)
			return false;
		IStream* stream = nullptr;
		if (CreateStreamOnHGlobal(nullptr, TRUE, &stream) != S_OK || !stream)
			return false;
		Gdiplus::EncoderParameters params;
		params.Count = 1;
		params.Parameter[0].Guid = Gdiplus::EncoderQuality;
		params.Parameter[0].Type = Gdiplus::EncoderParameterValueTypeLong;
		params.Parameter[0].NumberOfValues = 1;
		params.Parameter[0].Value = &quality;
		bool ok = bitmap.Save(stream, &clsid, &params) == Gdiplus::Ok;
		if (ok)
		{
			STATSTG stat = {};
			ok = stream->Stat(&stat, STATFLAG_NONAME) == S_OK && stat.cbSize.QuadPart > 0 && stat.cbSize.QuadPart < (64u << 20);
			if (ok)
			{
				out.resize((size_t)stat.cbSize.QuadPart);
				LARGE_INTEGER zero = {};
				ULONG read = 0;
				ok = stream->Seek(zero, STREAM_SEEK_SET, nullptr) == S_OK && stream->Read(out.data(), (ULONG)out.size(), &read) == S_OK && read == out.size();
			}
		}
		stream->Release();
		return ok;
	}

	bool DecodeJpeg(const unsigned char* data, size_t size, int w, int h, std::vector<unsigned int>& out)
	{
		if (!GdiplusReady() || size == 0)
			return false;
		IStream* stream = SHCreateMemStream(data, (UINT)size);
		if (!stream)
			return false;
		bool ok = false;
		Gdiplus::Bitmap* bitmap = Gdiplus::Bitmap::FromStream(stream, FALSE);
		if (bitmap && bitmap->GetLastStatus() == Gdiplus::Ok && (int)bitmap->GetWidth() == w && (int)bitmap->GetHeight() == h)
		{
			Gdiplus::Rect rect(0, 0, w, h);
			Gdiplus::BitmapData bd = {};
			if (bitmap->LockBits(&rect, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &bd) == Gdiplus::Ok)
			{
				out.resize((size_t)w * h);
				for (int y = 0; y < h; ++y)
					memcpy(&out[(size_t)y * w], (const unsigned char*)bd.Scan0 + (size_t)y * bd.Stride, (size_t)w * 4);
				bitmap->UnlockBits(&bd);
				ok = true;
			}
		}
		delete bitmap;
		stream->Release();
		return ok;
	}
}

// ---- Layers ------------------------------------------------------------------------------------

unsigned long long Layer::Hash() const
{
	unsigned long long h = 1469598103934665603ull;
	auto mix = [&](const void* p, size_t n) { const unsigned char* b = (const unsigned char*)p; for (size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 1099511628211ull; } };
	mix(&type, sizeof(type));
	const unsigned char flags = (visible ? 1 : 0) | (clip ? 2 : 0);
	mix(&flags, 1);
	mix(&opacity, sizeof(opacity));
	mix(&t, sizeof(t));
	mix(&colour, sizeof(colour));
	mix(&gradient, sizeof(gradient));
	for (const Stop& s : stops) { mix(&s.pos, sizeof(s.pos)); mix(&s.colour, sizeof(s.colour)); }
	mix(&character, sizeof(character));
	mix(&song, sizeof(song));
	mix(image.data(), image.size());
	return h;
}

const char* TypeName(int type)
{
	switch (type)
	{
	case Layer_Solid: return "Solid colour";
	case Layer_Gradient: return "Gradient";
	case Layer_Crest: return "Crest";
	case Layer_Vs: return "VS mark";
	case Layer_Image: return "Custom image";
	case Layer_GameCd: return "Game CD picture";
	case Layer_Disc: return "Disc";
	default: return "Layer";
	}
}

Layer NewLayer(int type, int charIndex)
{
	Layer l;
	l.type = type >= 0 && type < Layer_Count ? type : Layer_Solid;
	const int c = charIndex >= 0 && charIndex < 36 ? charIndex : 0;
	switch (l.type)
	{
	case Layer_Solid:
		l.colour = 0xFF20202Au;
		break;
	case Layer_Gradient:
		l.stops = { { 0.0f, 0xFF1B2A6Bu }, { 1.0f, 0xFFB8326Au } };
		break;
	case Layer_Crest:
		l.character = c;
		l.opacity = 0.5f;   // the game's: half see-through
		break;
	case Layer_Vs:
		l.clip = false;
		break;
	case Layer_Disc:
		l.clip = false;
		l.colour = MusicCatalog::Parts::Tint(c);
		break;
	default:
		break;
	}
	return l;
}

// ---- Design ----------------------------------------------------------------------------------

std::string Design::Serialize() const
{
	std::string out = "v=2;mode=" + std::to_string(mode);
	if (mode == Mode_Vanilla || vanilla >= 0) out += ";van=" + std::to_string(vanilla);
	out += ";n=" + std::to_string(layers.size());
	const Layer def;
	for (size_t i = 0; i < layers.size(); ++i)
	{
		const Layer& l = layers[i];
		const std::string p = ";" + std::to_string(i) + ".";
		out += p + "t=" + kTypeKeys[l.type >= 0 && l.type < Layer_Count ? l.type : 0];
		if (!l.name.empty()) out += p + "nm=" + Escape(l.name);
		if (!l.visible) out += p + "vis=0";
		if (l.locked) out += p + "lock=1";
		if (l.opacity != 1.0f) out += p + "op=" + F(l.opacity);
		out += p + "clip=" + (l.clip ? "1" : "0");
		if (l.t.x != 0.0f) out += p + "x=" + F(l.t.x);
		if (l.t.y != 0.0f) out += p + "y=" + F(l.t.y);
		if (l.t.sx != 1.0f) out += p + "sx=" + F(l.t.sx);
		if (l.t.sy != 1.0f) out += p + "sy=" + F(l.t.sy);
		if (l.t.angle != 0.0f) out += p + "a=" + F(l.t.angle);
		if (l.t.skew != 0.0f) out += p + "k=" + F(l.t.skew);
		if (l.colour != 0xFFFFFFFFu) out += p + "c=" + Hex(l.colour);
		if (l.type == Layer_Gradient)
		{
			out += p + "g=" + std::to_string(l.gradient);
			std::string st;
			for (const Stop& s : l.stops) st += (st.empty() ? "" : ",") + F(s.pos) + ":" + Hex(s.colour);
			out += p + "st=" + st;
		}
		if (l.type == Layer_Crest) out += p + "ch=" + std::to_string(l.character);
		if (l.type == Layer_GameCd) out += p + "cd=" + std::to_string(l.song);
		if (l.type == Layer_Image) out += p + "img=" + Escape(l.image);
	}
	return out;
}

bool Design::Parse(const std::string& text, Design& out)
{
	std::vector<std::pair<std::string, std::string>> items;
	int version = 1;
	size_t start = 0;
	while (start <= text.size())
	{
		size_t end = text.find(';', start);
		if (end == std::string::npos) end = text.size();
		const std::string item = text.substr(start, end - start);
		start = end + 1;
		const size_t eq = item.find('=');
		if (eq == std::string::npos) continue;
		items.emplace_back(item.substr(0, eq), item.substr(eq + 1));
		if (items.back().first == "v") version = atoi(items.back().second.c_str());
	}
	if (items.empty())
		return false;
	if (version < 2)
	{
		out = FromVersion1(items);
		return true;
	}
	Design d;
	// Layers by their number (a hand-edited file may skip some or be out of order); at most
	// 100000, so a broken file cannot ask for the whole memory.
	std::map<int, Layer> layers;
	std::map<int, bool> typed;
	for (const auto& kv : items)
	{
		const std::string& k = kv.first;
		const std::string& raw = kv.second;
		if (k == "mode") { d.mode = atoi(raw.c_str()) == Mode_Vanilla ? Mode_Vanilla : Mode_Custom; continue; }
		if (k == "van") { d.vanilla = atoi(raw.c_str()); continue; }
		const size_t dot = k.find('.');
		if (dot == std::string::npos || dot == 0) continue;
		const int index = atoi(k.substr(0, dot).c_str());
		if (index < 0 || index >= 100000) continue;
		const std::string f = k.substr(dot + 1);
		Layer& l = layers[index];
		const float v = (float)atof(raw.c_str());
		const unsigned int c = (unsigned int)strtoul(raw.c_str(), nullptr, 16);
		if (f == "t")
		{
			for (int t = 0; t < Layer_Count; ++t)
				if (raw == kTypeKeys[t]) { l.type = t; typed[index] = true; }
		}
		else if (f == "nm") l.name = Unescape(raw).substr(0, 128);
		else if (f == "vis") l.visible = atoi(raw.c_str()) != 0;
		else if (f == "lock") l.locked = atoi(raw.c_str()) != 0;
		else if (f == "op") l.opacity = ClampF(v, 0.0f, 1.0f);
		else if (f == "clip") l.clip = atoi(raw.c_str()) != 0;
		else if (f == "x") l.t.x = ClampF(v, -8.0f, 8.0f);
		else if (f == "y") l.t.y = ClampF(v, -8.0f, 8.0f);
		else if (f == "sx") l.t.sx = ClampF(v, -64.0f, 64.0f);
		else if (f == "sy") l.t.sy = ClampF(v, -64.0f, 64.0f);
		else if (f == "a") l.t.angle = ClampF(v, -360.0f, 360.0f);
		else if (f == "k") l.t.skew = ClampF(v, -80.0f, 80.0f);
		else if (f == "c") l.colour = c;
		else if (f == "g") l.gradient = atoi(raw.c_str()) == 1 ? 1 : 0;
		else if (f == "st")
		{
			l.stops.clear();
			size_t s = 0;
			while (s < raw.size() && l.stops.size() < 64)
			{
				size_t e = raw.find(',', s);
				if (e == std::string::npos) e = raw.size();
				const std::string one = raw.substr(s, e - s);
				const size_t colon = one.find(':');
				if (colon != std::string::npos)
					l.stops.push_back({ ClampF((float)atof(one.substr(0, colon).c_str()), 0.0f, 1.0f), (unsigned int)strtoul(one.substr(colon + 1).c_str(), nullptr, 16) });
				s = e + 1;
			}
		}
		else if (f == "ch") l.character = (atoi(raw.c_str()) >= 0 && atoi(raw.c_str()) < 36) ? atoi(raw.c_str()) : 0;
		else if (f == "cd") l.song = atoi(raw.c_str());
		else if (f == "img") l.image = Unescape(raw);
	}
	for (auto& kv : layers)
		if (typed.count(kv.first))
		{
			// A scale of exactly 0 cannot be undone in the editor.
			if (kv.second.t.sx == 0.0f) kv.second.t.sx = 0.01f;
			if (kv.second.t.sy == 0.0f) kv.second.t.sy = 0.01f;
			if (kv.second.type == Layer_Gradient && kv.second.stops.size() < 2)
				kv.second.stops = NewLayer(Layer_Gradient, 0).stops;
			d.layers.push_back(std::move(kv.second));
		}
	out = d;
	return true;
}

std::vector<std::string> Design::Images() const
{
	std::vector<std::string> out;
	for (const Layer& l : layers)
		if (l.type == Layer_Image && !l.image.empty()) out.push_back(l.image);
	return out;
}

void Design::MapImages(const std::function<std::string(const std::string&)>& fn)
{
	for (Layer& l : layers)
		if (l.type == Layer_Image && !l.image.empty())
			l.image = fn(l.image);
}

const Layer* Design::MainImage() const
{
	for (size_t i = layers.size(); i-- > 0;)
		if (layers[i].type == Layer_Image && layers[i].visible && !layers[i].image.empty())
			return &layers[i];
	return nullptr;
}

Design FromPicture(const std::string& image, float zoom, float x, float y)
{
	Design d;
	Layer disc = NewLayer(Layer_Disc, 0);
	disc.colour = 0xFFFFFFFFu;
	d.layers.push_back(disc);
	Layer l = NewLayer(Layer_Image, 0);
	l.image = image;
	l.t.sx = l.t.sy = zoom;
	l.t.x = x;
	l.t.y = y;
	d.layers.push_back(l);
	return d;
}

Design LikeGame(int songId)
{
	Design d;
	d.mode = Mode_Vanilla;
	d.vanilla = songId;
	return d;
}

Design LikeCharacter(int charIndex, const std::string& image)
{
	Design d;
	const int c = charIndex >= 0 && charIndex < 36 ? charIndex : 0;
	d.layers.push_back(NewLayer(Layer_Disc, c));
	d.layers.push_back(NewLayer(Layer_Crest, c));
	if (!image.empty())
	{
		Layer l = NewLayer(Layer_Image, c);
		l.image = image;
		l.opacity = 0.9f;
		d.layers.push_back(l);
	}
	return d;
}

// ---- Where a layer is drawn ----------------------------------------------------------------------

void MakeMatrix(const Transform& t, float baseScale, float baseX, float baseY, float m[6])
{
	// Rotation * slant * scale: x' = R K S x, then moved to its centre.
	const float rad = t.angle * 3.14159265f / 180.0f;
	const float c = t.angle == 0.0f ? 1.0f : std::cos(rad), s = t.angle == 0.0f ? 0.0f : std::sin(rad);
	const float k = t.skew == 0.0f ? 0.0f : std::tan(t.skew * 3.14159265f / 180.0f);
	const float sx = t.sx * baseScale, sy = t.sy * baseScale;
	// K S = [[sx, k sy], [0, sy]]
	const float a = sx, b = k * sy, d = sy;
	m[0] = c * a;           m[1] = c * b - s * d;
	m[2] = s * a;           m[3] = s * b + c * d;
	m[4] = baseX + t.x * kW;
	m[5] = baseY + t.y * kH;
}

bool LayerBase(const Layer& layer, float* w, float* h, float* scale, float* cx, float* cy, bool cachedOnly)
{
	if (!layer.HasTransform())
		return false;
	Source s;
	if (!GetSource(layer, s, cachedOnly))
		return false;
	if (w) *w = s.w;
	if (h) *h = s.h;
	if (scale) *scale = s.scale;
	if (cx) *cx = s.cx;
	if (cy) *cy = s.cy;
	return true;
}

bool LayerFrame(const Layer& layer, Frame& out)
{
	float scale = 1, cx = 0, cy = 0;
	if (!LayerBase(layer, &out.w, &out.h, &scale, &cx, &cy, false)) return false;
	MakeMatrix(layer.t, scale, cx, cy, out.m);
	return true;
}

bool LayerFrameCached(const Layer& layer, Frame& out)
{
	float scale = 1, cx = 0, cy = 0;
	if (!LayerBase(layer, &out.w, &out.h, &scale, &cx, &cy, true)) return false;
	MakeMatrix(layer.t, scale, cx, cy, out.m);
	return true;
}

// ---- Composed pictures -------------------------------------------------------------------------

void PreloadCache()
{
	static std::atomic<bool> s_posted{ false };
	if (!s_posted.exchange(true))
		BackgroundIo::PostPictures(LoadCache);
}

void Prebuild(const Design& design)
{
	const std::string key = design.Serialize();
	std::lock_guard<std::mutex> lock(g_mutex);
	if (g_composed.count(key) || g_pending.count(key))
		return;
	g_pending.insert(key);
	BackgroundIo::Post([design, key] { Build(design, key); });
}

bool Draw(ImDrawList* draw, const Design& design, const std::string& key, const std::string& owner, const ImVec2& min, const ImVec2& max)
{
	std::string shown = key;
	ImTextureID tex = 0;
	int w = 0, h = 0;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		auto it = g_composed.find(key);
		if (it == g_composed.end())
		{
			if (!g_pending.count(key))
			{
				g_pending.insert(key);
				BackgroundIo::Post([design, key] { Build(design, key); }, true);
			}
			// Not composed yet: the design before it, when there was one.
			auto last = owner.empty() ? g_lastReady.end() : g_lastReady.find(owner);
			if (last == g_lastReady.end())
				return false;
			shown = last->second;
			it = g_composed.find(shown);
			if (it == g_composed.end())
				return false;
		}
		if (it->second.pixels.empty())
			return false;
		w = it->second.width;
		h = it->second.height;
		tex = Tex(TexKey("jbart_", shown), it->second);
	}
	if (!tex)
		return false;
	if (!owner.empty() && shown == key)
		g_lastReady[owner] = key;
	Fit(draw, tex, w, h, min, max);
	return true;
}

bool ComposeShare(const Design& design, std::vector<unsigned int>& out)
{
	std::vector<Rgba> canvas;
	if (!Compose(design, canvas))
		return false;
	const Image half = Half(canvas);
	if (half.width != MusicCatalog::kShareArtW || half.height != MusicCatalog::kShareArtH)
		return false;
	out.assign(half.pixels.begin(), half.pixels.end());
	return true;
}

bool ComposeFull(const Design& design, std::vector<unsigned int>& out, int* w, int* h)
{
	std::vector<Rgba> canvas;
	if (!Compose(design, canvas))
		return false;
	Image full = Full(canvas);
	out = std::move(full.pixels);
	if (w) *w = kW;
	if (h) *h = kH;
	return true;
}

// ---- The flat picture that travels with a shared song ----------------------------------------

bool EncodeShare(const std::vector<unsigned int>& pixels, int w, int h, std::vector<unsigned char>& out)
{
	out.clear();
	const size_t n = (size_t)w * h;
	if (w <= 0 || h <= 0 || pixels.size() != n)
		return false;
	// The see-through mask, deflated (mostly the disc's outline: a few hundred bytes).
	std::vector<unsigned char> alpha(n);
	for (size_t i = 0; i < n; ++i) alpha[i] = (unsigned char)(pixels[i] >> 24);
	mz_ulong maskLen = mz_compressBound((mz_ulong)n);
	std::vector<unsigned char> mask(maskLen);
	if (mz_compress2(mask.data(), &maskLen, alpha.data(), (mz_ulong)n, 9) != MZ_OK)
		return false;
	mask.resize(maskLen);
	// The colours, with the see-through parts filled from their neighbours (a hard edge
	// against black would ring in the JPEG along the disc's outline).
	std::vector<unsigned int> rgb(pixels);
	std::vector<unsigned char> known(n);
	for (size_t i = 0; i < n; ++i) known[i] = alpha[i] != 0;
	for (int pass = 0; pass < 6; ++pass)
	{
		std::vector<unsigned char> next = known;
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
			{
				const size_t i = (size_t)y * w + x;
				if (known[i]) continue;
				unsigned int r = 0, g = 0, b = 0, c = 0;
				const int dx[4] = { -1, 1, 0, 0 }, dy[4] = { 0, 0, -1, 1 };
				for (int k = 0; k < 4; ++k)
				{
					const int nx = x + dx[k], ny = y + dy[k];
					if (nx < 0 || ny < 0 || nx >= w || ny >= h) continue;
					const size_t j = (size_t)ny * w + nx;
					if (!known[j]) continue;
					r += (rgb[j] >> 16) & 0xFF; g += (rgb[j] >> 8) & 0xFF; b += rgb[j] & 0xFF; ++c;
				}
				if (c) { rgb[i] = ((r / c) << 16) | ((g / c) << 8) | (b / c); next[i] = 1; }
			}
		known.swap(next);
	}
	for (size_t i = 0; i < n; ++i) if (!known[i]) rgb[i] = 0;
	// The best quality that fits.
	static const ULONG kQualities[] = { 88, 80, 72, 62, 50, 38, 25 };
	for (ULONG q : kQualities)
	{
		std::vector<unsigned char> jpeg;
		std::vector<unsigned int> copy = rgb;
		if (!EncodeJpeg(copy, w, h, q, jpeg))
			return false;
		const size_t total = 8 + jpeg.size() + mask.size();
		if (total > kShareMaxBytes)
			continue;
		out.resize(total);
		const unsigned int jl = (unsigned int)jpeg.size(), ml = (unsigned int)mask.size();
		memcpy(out.data(), &jl, 4);
		memcpy(out.data() + 4, &ml, 4);
		memcpy(out.data() + 8, jpeg.data(), jpeg.size());
		memcpy(out.data() + 8 + jpeg.size(), mask.data(), mask.size());
		return true;
	}
	return false;
}

bool DecodeShare(const unsigned char* data, size_t size, int w, int h, std::vector<unsigned int>& out)
{
	if (!data || size < 8 || size > kShareMaxBytes || w <= 0 || h <= 0)
		return false;
	unsigned int jl = 0, ml = 0;
	memcpy(&jl, data, 4);
	memcpy(&ml, data + 4, 4);
	if ((size_t)jl + ml + 8 != size || jl == 0 || ml == 0)
		return false;
	const size_t n = (size_t)w * h;
	std::vector<unsigned char> alpha(n);
	mz_ulong alphaLen = (mz_ulong)n;
	if (mz_uncompress(alpha.data(), &alphaLen, data + 8 + jl, ml) != MZ_OK || alphaLen != n)
		return false;
	std::vector<unsigned int> rgb;
	if (!DecodeJpeg(data + 8, jl, w, h, rgb) || rgb.size() != n)
		return false;
	out.resize(n);
	for (size_t i = 0; i < n; ++i)
		out[i] = alpha[i] ? ((unsigned int)alpha[i] << 24) | (rgb[i] & 0x00FFFFFFu) : 0;
	return true;
}

bool WritePng(const std::string& path, const std::vector<unsigned int>& pixels, int w, int h)
{
	if (w <= 0 || h <= 0 || pixels.size() != (size_t)w * h)
		return false;
	std::vector<unsigned char> rgba((size_t)w * h * 4);
	for (size_t i = 0; i < pixels.size(); ++i)
	{
		const unsigned int p = pixels[i];
		rgba[i * 4 + 0] = (p >> 16) & 0xFF;
		rgba[i * 4 + 1] = (p >> 8) & 0xFF;
		rgba[i * 4 + 2] = p & 0xFF;
		rgba[i * 4 + 3] = (p >> 24) & 0xFF;
	}
	size_t len = 0;
	void* png = tdefl_write_image_to_png_file_in_memory_ex(rgba.data(), w, h, 4, &len, 6, MZ_FALSE);
	if (!png)
		return false;
	bool ok = false;
	{
		std::ofstream f(utf8_to_utf16(path), std::ios::binary | std::ios::trunc);
		ok = f && f.write((const char*)png, (std::streamsize)len);
	}
	mz_free(png);
	return ok;
}

// ---- The editor's preview ------------------------------------------------------------------------

void PreviewRequest(const Design& design, unsigned int generation, int focus)
{
	Preview& p = *g_preview;
	std::lock_guard<std::mutex> lock(p.mutex);
	if (!p.started)
	{
		p.started = true;
		try { std::thread(PreviewThread).detach(); }
		catch (...) { p.started = false; return; }
	}
	if (p.asked && p.askedGen == generation && p.wantFocus == focus)
		return;
	p.asked = true;
	p.askedGen = generation;
	p.want = design;
	p.wantFocus = focus;
	++p.wantGen;
	p.wake.notify_one();
}

ImTextureID PreviewPicture(bool full, int* w, int* h, bool* upToDate)
{
	Preview& p = *g_preview;
	std::lock_guard<std::mutex> lock(p.mutex);
	if (upToDate) *upToDate = p.doneGen == p.wantGen;
	const Image& img = full ? p.full : p.half;
	if (img.pixels.empty())
		return 0;
	if (w) *w = img.width;
	if (h) *h = img.height;
	char key[48];
	sprintf_s(key, "jbprev_%c%u", full ? 'f' : 'h', p.doneGen);
	return Tex(key, img);
}

void PreviewStats(unsigned int* ms, int* composedLayers)
{
	Preview& p = *g_preview;
	std::lock_guard<std::mutex> lock(p.mutex);
	if (ms) *ms = p.lastMs;
	if (composedLayers) *composedLayers = p.lastComposed;
}
}
