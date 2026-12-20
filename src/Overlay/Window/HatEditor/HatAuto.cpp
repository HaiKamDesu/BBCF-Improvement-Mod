#include "HatAuto.h"

#ifdef BBCF_DEV_TOOLS
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <mutex>
#include <thread>
#ifdef HATAUTO_PROFILE
#include <chrono>
#include <cstdio>
std::atomic<long long> g_hatProf[5];
#define PROF_MARK(i) do { const auto now_ = std::chrono::steady_clock::now(); g_hatProf[i] += std::chrono::duration_cast<std::chrono::microseconds>(now_ - prof_).count(); prof_ = now_; } while (0)
#define PROF_START auto prof_ = std::chrono::steady_clock::now()
#else
#define PROF_MARK(i) do {} while (0)
#define PROF_START do {} while (0)
#endif

// How it works (measured against hand placements with tools/hat/hatauto_harness.cpp).
//
// A keyframe's head is the patch of its sprite around the brim (in the hat's own frame: along the
// brim and across it, so a tilted head is cut out the same way). Each patch pixel is a template
// point: its offset from the brim centre and its colour (premultiplied RGBA from the palette, so
// a transparent pixel is a point too: the head's outline counts as much as its inside). A pose
// (brim centre q, angle, scale, mirror) maps every point into the target sprite; the score is the
// weighted share of points whose colour matches there (1 - colour distance / kColourRange).
//
// The search is coarse to fine over an image pyramid (1/8, 1/4, 1/2, full size, block averages):
//   1/8:  every position, 36 angles, 3 scales, mirrored or not, for a few "locator" keyframes
//         (the most different heads): the head's likely places, whatever keyframe drew them;
//   1/4:  every keyframe around each of those places (+-3 px, +-15 deg, +-10 %);
//   1/2, full size: the best few, narrower and finer.
// The hat is the keyframe's hat mapped through the winning pose.
namespace HatAuto
{
namespace
{
	const int kLevels = 4;               // 0 full size .. 3 one eighth
	const float kColourRange = 200.0f;   // L1 distance over premultiplied RGBA (0..255 each) where a match counts 0
	const float kWeightOpaque = 1.0f;
	const float kWeightClear = 0.4f;     // a transparent template pixel (the outline around the head)
	const float kPi = 3.14159265f;
	const float kMirrorPenalty = 0.03f;
	const float kTurnPenalty = 0.06f;    // at 180 degrees
	const int kLocators = 6;
	const size_t kKeysRefined = 4;       // keyframes searched properly at each likely head place
	const int kChainRounds = 12;
	const float kChainMin = 0.70f;       // both the step and its source must score this (the same head drawing)
	const int kChainReach = 2;           // neighbours either side a hat is carried from
	const float kGiveUpMargin = 0.10f;   // ScoreAt: how far under the bar a partial score may be

	struct Level
	{
		int w = 0, h = 0;      // padded size
		int pad = 0;
		float originX = 0.0f, originY = 0.0f;   // sprite space (0, 0) in this level's pixels, padding included
		std::vector<unsigned char> px;   // premultiplied RGBA, 4 bytes per pixel (a big cut-in is 1500 x 800)
		const unsigned char* At(int x, int y) const { return px.data() + ((size_t)y * w + x) * 4; }
	};

	void DecodeIndices(const HatSprites::Sprite& s, std::vector<unsigned char>& out)
	{
		out.assign((size_t)s.w * s.h, 0);
		size_t pos = 0;
		for (size_t i = 0; i + 1 < s.rle.size() && pos < out.size(); i += 2)
		{
			const size_t end = (std::min)(out.size(), pos + s.rle[i + 1]);
			memset(out.data() + pos, s.rle[i], end - pos);
			pos = end;
		}
	}

	// The sprite at full size and its block averages, each padded with transparency so a pose
	// can hang the head template partly off the sprite without a bounds check per point.
	void BuildPyramid(const HatSprites::Sprite& s, const float* colours, int pad0, Level* levels)
	{
		std::vector<unsigned char> idx;
		DecodeIndices(s, idx);
		for (int k = 0; k < kLevels; ++k)
		{
			const int f = 1 << k;
			const int pad = (std::max)(4, pad0 / f);
			const int lw = (s.w + f - 1) / f, lh = (s.h + f - 1) / f;
			Level& L = levels[k];
			L.pad = pad;
			L.w = lw + pad * 2;
			L.h = lh + pad * 2;
			L.originX = (float)s.originX / f + pad;
			L.originY = (float)s.originY / f + pad;
			L.px.assign((size_t)L.w * L.h * 4, 0);
			const float inv = 1.0f / (f * f);
			for (int y = 0; y < lh; ++y)
				for (int x = 0; x < lw; ++x)
				{
					float acc[4] = { 0, 0, 0, 0 };
					for (int j = y * f; j < (std::min)(s.h, y * f + f); ++j)
						for (int i = x * f; i < (std::min)(s.w, x * f + f); ++i)
						{
							const float* c = colours + idx[(size_t)j * s.w + i] * 4;
							acc[0] += c[0]; acc[1] += c[1]; acc[2] += c[2]; acc[3] += c[3];
						}
					unsigned char* d = L.px.data() + ((size_t)(y + pad) * L.w + (x + pad)) * 4;
					for (int c = 0; c < 4; ++c)
						d[c] = (unsigned char)(acc[c] * inv + 0.5f);
				}
		}
	}

	struct Point { float u, v; int c[4]; float w; };

	// One keyframe's head, per level.
	struct Template
	{
		int key = -1;
		Hat::Vec centre;    // brim centre, sprite space
		float width = 1.0f;
		float tilt = 0.0f;  // the brim's angle (radians)
		std::vector<Point> pts[kLevels];
		float weight[kLevels] = {};
		float radius[kLevels] = {};   // farthest point from the centre (level pixels)
	};

	const float kMinCentreAlpha[kLevels] = { 1.0f, 64.0f, 96.0f, 128.0f };   // the brim centre is on the head: opaque
	const int kMaxPoints[kLevels] = { 1600, 1100, 700, 400 };

	void BuildTemplate(const Level* levels, const Key& key, Template& t)
	{
		const Hat::Placement& p = key.p;
		t.centre = (p.brimL + p.brimR) * 0.5f;
		const Hat::Vec d = p.brimR - p.brimL;
		t.width = (std::max)(8.0f, std::sqrt(d.x * d.x + d.y * d.y));
		t.tilt = std::atan2(d.y, d.x);
		const float ca = std::cos(t.tilt), sa = std::sin(t.tilt);
		// The patch in the hat's frame: along the brim +-1.15 W, from 0.95 W above it (hair, ears)
		// to 1.3 W below it (the face).
		const float W = t.width;
		const float a0 = -1.15f * W, a1 = 1.15f * W, b0 = -0.95f * W, b1 = 1.3f * W;
		for (int k = 0; k < kLevels; ++k)
		{
			const Level& L = levels[k];
			const float f = (float)(1 << k);
			const float cx = t.centre.x / f + L.originX, cy = t.centre.y / f + L.originY;
			const float R = (std::max)(std::fabs(a0), std::max(std::fabs(a1), std::max(std::fabs(b0), std::fabs(b1)))) * 1.5f / f;
			std::vector<Point> all;
			for (int y = (int)std::floor(cy - R); y <= (int)std::ceil(cy + R); ++y)
				for (int x = (int)std::floor(cx - R); x <= (int)std::ceil(cx + R); ++x)
				{
					const float u = x + 0.5f - cx, v = y + 0.5f - cy;
					// to the hat's frame (sprite-space units)
					const float along = (u * ca + v * sa) * f, across = (-u * sa + v * ca) * f;
					if (along < a0 || along > a1 || across < b0 || across > b1)
						continue;
					Point pt;
					pt.u = u; pt.v = v;
					for (int c = 0; c < 4; ++c)
						pt.c[c] = (x >= 0 && y >= 0 && x < L.w && y < L.h) ? L.At(x, y)[c] : 0;
					pt.w = pt.c[3] > 127 ? kWeightOpaque : kWeightClear;
					all.push_back(pt);
				}
			// Thin out to the budget on a regular grid (keeps the shape even).
			std::vector<Point>& out = t.pts[k];
			const int stride = (int)std::ceil(std::sqrt((double)all.size() / kMaxPoints[k]));
			for (const Point& pt : all)
			{
				const int gx = (int)std::floor(pt.u + 1000.0f), gy = (int)std::floor(pt.v + 1000.0f);
				if (stride <= 1 || (gx % stride == 0 && gy % stride == 0))
					out.push_back(pt);
			}
			// A fixed shuffle: the running score over the first points then stands for the whole,
			// which lets ScoreAt give up early on a hopeless pose.
			unsigned int seed = 12345u;
			for (size_t i = out.size(); i > 1; --i)
			{
				seed = seed * 1664525u + 1013904223u;
				std::swap(out[i - 1], out[(seed >> 8) % i]);
			}
			float wsum = 0.0f, rmax = 0.0f;
			for (const Point& pt : out)
			{
				wsum += pt.w;
				rmax = (std::max)(rmax, std::sqrt(pt.u * pt.u + pt.v * pt.v));
			}
			t.weight[k] = wsum;
			t.radius[k] = rmax;
		}
	}

	struct Cand
	{
		float score = -1.0f;
		int tmpl = -1;
		float qx = 0.0f, qy = 0.0f;   // sprite space
		float angle = 0.0f, scale = 1.0f;
		bool mirror = false;
	};

	// Offsets (level pixels, rounded) of every template point under one rotation/scale/mirror.
	void Offsets(const Template& t, int k, float angle, float scale, bool mirror, int stride, std::vector<int>& off, int* reach)
	{
		const std::vector<Point>& pts = t.pts[k];
		off.resize(pts.size());
		const float c = std::cos(angle) * scale, s = std::sin(angle) * scale, m = mirror ? -1.0f : 1.0f;
		int r = 0;
		for (size_t i = 0; i < pts.size(); ++i)
		{
			const float u = pts[i].u * m, v = pts[i].v;
			const int dx = (int)std::floor(u * c - v * s + 0.5f), dy = (int)std::floor(u * s + v * c + 0.5f);
			off[i] = dy * stride + dx;
			r = (std::max)(r, (std::max)(std::abs(dx), std::abs(dy)));
		}
		*reach = r;
	}

	// Score of the template at one pixel of the level (all offsets in reach, checked by the caller).
	inline float ScoreAt(const Template& t, int k, const Level& L, const std::vector<int>& off, int x, int y, float give_up)
	{
		const std::vector<Point>& pts = t.pts[k];
		const unsigned char* base = L.px.data() + ((size_t)y * L.w + x) * 4;
		const float invRange = 1.0f / kColourRange;
		float acc = 0.0f, left = t.weight[k];
		const size_t n = pts.size();
		// The points are in random order: once a quarter of them are in, a pose whose running
		// score is well under the bar will not make it (give_up is a sum of weights).
		const float bar = give_up / t.weight[k] - kGiveUpMargin;
		for (size_t i = 0; i < n; ++i)
		{
			const unsigned char* q = base + (ptrdiff_t)off[i] * 4;
			const Point& p = pts[i];
			const int d = std::abs(q[0] - p.c[0]) + std::abs(q[1] - p.c[1]) + std::abs(q[2] - p.c[2]) + std::abs(q[3] - p.c[3]);
			const float sim = 1.0f - (float)d * invRange;
			if (sim > 0.0f)
				acc += p.w * sim;
			left -= p.w;
			// Every 64 points: stop when even a perfect rest could not reach give_up.
			if ((i & 31) == 31)
			{
				if (acc + left < give_up)
					return -1.0f;
				const float spent = t.weight[k] - left;
				if (spent > t.weight[k] * 0.25f && acc < bar * spent)
					return -1.0f;
			}
		}
		return acc / t.weight[k];
	}

	// Searches one template at level k over positions (x0..x1, y0..y1 in level pixels), the given
	// angles and scales, keeping the best `keep` candidates (spaced apart) in `best`.
	void Search(const Template& t, int tIndex, int k, const Level& L, int x0, int y0, int x1, int y1,
		const std::vector<float>& angles, const std::vector<float>& scales, const std::vector<int>& mirrors,
		std::vector<Cand>& best, size_t keep, float minSpacing)
	{
		std::vector<int> off;
		const float f = (float)(1 << k);
		for (int mi : mirrors)
			for (float a : angles)
				for (float s : scales)
				{
					int reach = 0;
					Offsets(t, k, a, s, mi != 0, L.w, off, &reach);
					const int xa = (std::max)(x0, reach), xb = (std::min)(x1, L.w - 1 - reach);
					const int ya = (std::max)(y0, reach), yb = (std::min)(y1, L.h - 1 - reach);
					for (int y = ya; y <= yb; ++y)
						for (int x = xa; x <= xb; ++x)
						{
							// The brim centre sits on the head: skip clear pixels with nothing around.
							if (L.At(x, y)[3] < kMinCentreAlpha[k])
								continue;
							const float worst = best.size() < keep ? 0.0f : best.back().score;
							const float sc = ScoreAt(t, k, L, off, x, y, worst * t.weight[k]);
							if (sc <= worst)
								continue;
							Cand c;
							c.score = sc;
							c.tmpl = tIndex;
							c.qx = (x + 0.5f - L.originX) * f;
							c.qy = (y + 0.5f - L.originY) * f;
							c.angle = a;
							c.scale = s;
							c.mirror = mi != 0;
							// Keep it apart from the others: replace a close one only when better.
							bool merged = false;
							for (Cand& o : best)
							{
								const float dx = o.qx - c.qx, dy = o.qy - c.qy;
								float da = std::fabs(o.angle - c.angle);
								da = (std::min)(da, 2 * kPi - da);
								if (o.mirror == c.mirror && dx * dx + dy * dy < minSpacing * minSpacing && da < 0.35f)
								{
									if (c.score > o.score)
										o = c;
									merged = true;
									break;
								}
							}
							if (!merged)
								best.push_back(c);
							std::sort(best.begin(), best.end(), [](const Cand& a1, const Cand& b1) { return a1.score > b1.score; });
							if (best.size() > keep)
								best.resize(keep);
						}
				}
	}

	// Around one candidate at level k: positions +-r pixels, angles +-da (step), scales.
	Cand Refine(const Template& t, int tIndex, int k, const Level& L, const Cand& from, int r, float da, float aStep,
		float ds, int sSteps)
	{
		const float f = (float)(1 << k);
		const int cx = (int)std::floor(from.qx / f + L.originX), cy = (int)std::floor(from.qy / f + L.originY);
		std::vector<float> angles, scales;
		for (float a = -da; a <= da + 1e-4f; a += aStep)
			angles.push_back(from.angle + a);
		for (int i = -sSteps; i <= sSteps; ++i)
			scales.push_back(from.scale * (1.0f + ds * i));
		std::vector<Cand> best;
		Search(t, tIndex, k, L, cx - r, cy - r, cx + r, cy + r, angles, scales, { from.mirror ? 1 : 0 }, best, 1, 1e9f);
		if (best.empty())
		{
			Cand c = from;
			c.tmpl = tIndex;
			c.score = 0.0f;
			return c;
		}
		return best[0];
	}

	// The score a candidate is ranked by: a head drawn mirrored or turned is rarer than one drawn
	// as the keyframe's, so those must match clearly better to win (a near-symmetric face matches
	// its mirror image almost as well).
	float Ranked(const Cand& c)
	{
		return c.score - (c.mirror ? kMirrorPenalty : 0.0f) - kTurnPenalty * std::fabs(c.angle) / kPi;
	}

	Hat::Vec MapPoint(const Template& t, const Cand& c, Hat::Vec p)
	{
		float u = p.x - t.centre.x, v = p.y - t.centre.y;
		if (c.mirror)
			u = -u;
		const float co = std::cos(c.angle) * c.scale, si = std::sin(c.angle) * c.scale;
		return Hat::Vec(c.qx + u * co - v * si, c.qy + u * si + v * co);
	}

	void Colours(const HatSprites::Character& c, float* out)
	{
		for (int i = 0; i < 256; ++i)
		{
			const unsigned int argb = c.palette[i];
			const float a = i == 0 ? 0.0f : 255.0f;
			out[i * 4 + 0] = i == 0 ? 0.0f : (float)((argb >> 16) & 0xFF);
			out[i * 4 + 1] = i == 0 ? 0.0f : (float)((argb >> 8) & 0xFF);
			out[i * 4 + 2] = i == 0 ? 0.0f : (float)(argb & 0xFF);
			out[i * 4 + 3] = a;
		}
	}

	struct Shared
	{
		const HatSprites::Character* c = nullptr;
		const std::vector<Key>* keys = nullptr;
		std::vector<Template> templates;
		std::vector<int> locators;
		float colours[256 * 4];
		int pad = 0;
	};

	void Solve(const Shared& sh, int index, Guess& g)
	{
		const HatSprites::Sprite& s = sh.c->sprites[index];
		for (size_t k = 0; k < sh.keys->size(); ++k)
			if ((*sh.keys)[k].sprite == index)
			{
				g.found = true;
				g.p = (*sh.keys)[k].p;
				g.key = (int)k;
				g.score = g.confidence = 1.0f;
				g.pose.x = sh.templates[k].centre.x;
				g.pose.y = sh.templates[k].centre.y;
				Guess::Alt a;
				a.p = g.p; a.score = 1.0f; a.key = (int)k; a.pose = g.pose;
				g.alts.push_back(a);
				return;
			}
		PROF_START;
		Level L[kLevels];
		BuildPyramid(s, sh.colours, sh.pad, L);
		PROF_MARK(0);

		// 1/8: where heads are, from the locators.
		std::vector<float> angles, scales = { 0.87f, 1.0f, 1.15f };
		for (int a = -180; a < 180; a += 12)
			angles.push_back(a * kPi / 180.0f);
		std::vector<float> upright;
		for (int a = -36; a <= 36; a += 12)
			upright.push_back(a * kPi / 180.0f);
		std::vector<Cand> coarse;
		for (size_t li = 0; li < sh.locators.size(); ++li)
		{
			// The first locator turns all the way round (spins, knockdowns); the others only look
			// for heads about as upright as theirs (most sprites), which is a sixth of the work.
			const Template& t = sh.templates[sh.locators[li]];
			std::vector<Cand> best;
			Search(t, sh.locators[li], 3, L[3], 0, 0, L[3].w - 1, L[3].h - 1, li == 0 ? angles : upright, scales, { 0, 1 }, best, 6, 2.5f * 8.0f);
			coarse.insert(coarse.end(), best.begin(), best.end());
		}
		std::sort(coarse.begin(), coarse.end(), [](const Cand& a, const Cand& b) { return Ranked(a) > Ranked(b); });
		if (coarse.size() > 10)
			coarse.resize(10);
		if (coarse.empty())
			return;

		PROF_MARK(1);
		// 1/4: every keyframe at those places. A keyframe whose head is tilted differently from the
		// locator's starts turned by the difference (the brims follow the heads).
		std::vector<Cand> mid;
		for (const Cand& c0 : coarse)
		{
			const Template& lt = sh.templates[c0.tmpl];
			// Every keyframe scored once in place (a small search: +-1 px, the start angle), then
			// the best few searched properly.
			std::vector<Cand> starts;
			for (int ti = 0; ti < (int)sh.templates.size(); ++ti)
			{
				const Template& t = sh.templates[ti];
				Cand start = c0;
				const float m = c0.mirror ? -1.0f : 1.0f;
				start.angle = c0.angle + m * (lt.tilt - t.tilt);
				start.scale = c0.scale * lt.width / t.width;
				if (sh.templates.size() > kKeysRefined)
				{
					const Cand quick = Refine(t, ti, 2, L[2], start, 1, 0.0f, 1.0f, 0.0f, 0);
					start.score = quick.score;
					start.tmpl = ti;
				}
				else
					start.tmpl = ti;
				starts.push_back(start);
			}
			std::sort(starts.begin(), starts.end(), [](const Cand& a, const Cand& b) { return a.score > b.score; });
			for (size_t k = 0; k < starts.size() && k < kKeysRefined; ++k)
				mid.push_back(Refine(sh.templates[starts[k].tmpl], starts[k].tmpl, 2, L[2], starts[k], 3, 15.0f * kPi / 180.0f, 5.0f * kPi / 180.0f, 0.10f, 1));
		}
		std::sort(mid.begin(), mid.end(), [](const Cand& a, const Cand& b) { return Ranked(a) > Ranked(b); });
		// Keep the best few that are not the same place twice with the same keyframe.
		std::vector<Cand> top;
		for (const Cand& c : mid)
		{
			bool dup = false;
			for (const Cand& o : top)
				if (o.tmpl == c.tmpl && std::fabs(o.qx - c.qx) < 6 && std::fabs(o.qy - c.qy) < 6)
					dup = true;
			if (!dup)
				top.push_back(c);
			if (top.size() >= 4)
				break;
		}

		PROF_MARK(2);
		// 1/2 and full size.
		std::vector<Cand> fine;
		for (const Cand& c0 : top)
		{
			const Template& t = sh.templates[c0.tmpl];
			Cand c1 = Refine(t, c0.tmpl, 1, L[1], c0, 2, 6.0f * kPi / 180.0f, 2.0f * kPi / 180.0f, 0.04f, 1);
			Cand c2 = Refine(t, c0.tmpl, 0, L[0], c1, 2, 2.0f * kPi / 180.0f, 1.0f * kPi / 180.0f, 0.02f, 1);
			fine.push_back(c2);
		}
		std::sort(fine.begin(), fine.end(), [](const Cand& a, const Cand& b) { return Ranked(a) > Ranked(b); });
		PROF_MARK(3);
		const Cand& b = fine[0];
		const Template& t = sh.templates[b.tmpl];
		const Hat::Placement& kp = (*sh.keys)[t.key].p;
		g.found = true;
		g.key = t.key;
		g.score = b.score;
		g.pose.x = b.qx; g.pose.y = b.qy; g.pose.angle = b.angle; g.pose.scale = b.scale; g.pose.mirror = b.mirror;
		g.p.brimL = MapPoint(t, b, kp.brimL);
		g.p.brimR = MapPoint(t, b, kp.brimR);
		g.p.curve = MapPoint(t, b, kp.curve);
		g.p.tip = MapPoint(t, b, kp.tip);
		if (b.mirror)
			std::swap(g.p.brimL, g.p.brimR);   // brimL stays the left end as drawn
		// Confidence: the score, less when another place scores nearly as well (two heads look
		// alike: a mirror, a second character in the sprite) and for big turns/scales.
		float conf = b.score;
		for (size_t i = 1; i < fine.size(); ++i)
		{
			const float dx = fine[i].qx - b.qx, dy = fine[i].qy - b.qy;
			if (dx * dx + dy * dy > 15.0f * 15.0f && fine[i].score > b.score - 0.03f)
				conf -= 0.1f;
		}
		g.confidence = (std::max)(0.0f, (std::min)(1.0f, conf));
		// The other places, for Learn to choose between.
		for (const Cand& f : fine)
		{
			const Template& ft = sh.templates[f.tmpl];
			const Hat::Placement& fp = (*sh.keys)[ft.key].p;
			Guess::Alt a;
			a.key = ft.key;
			a.score = f.score;
			a.pose.x = f.qx; a.pose.y = f.qy; a.pose.angle = f.angle; a.pose.scale = f.scale; a.pose.mirror = f.mirror;
			a.p.brimL = MapPoint(ft, f, fp.brimL);
			a.p.brimR = MapPoint(ft, f, fp.brimR);
			a.p.curve = MapPoint(ft, f, fp.curve);
			a.p.tip = MapPoint(ft, f, fp.tip);
			if (f.mirror)
				std::swap(a.p.brimL, a.p.brimR);
			g.alts.push_back(a);
		}
	}

	// Carries sprite `src`'s hat (its guess) to sprite `dst` (pyramid Ld): neighbouring frames of an
	// animation, so the head is near where it was (within ~40 px and 30 degrees). The pose maps src
	// sprite space to dst sprite space.
	bool Carry(const Shared& sh, int src, const Guess& gs, const Level* Ld, Guess& out)
	{
		Level Ls[kLevels];
		BuildPyramid(sh.c->sprites[src], sh.colours, sh.pad, Ls);
		Key k;
		k.sprite = src;
		k.p = gs.p;
		Template t;
		BuildTemplate(Ls, k, t);
		Cand start;
		start.qx = t.centre.x;
		start.qy = t.centre.y;
		const float deg = kPi / 180.0f;
		const Cand c2 = Refine(t, 0, 2, Ld[2], start, 10, 30.0f * deg, 6.0f * deg, 0.08f, 1);
		const Cand c1 = Refine(t, 0, 1, Ld[1], c2, 2, 6.0f * deg, 2.0f * deg, 0.04f, 1);
		const Cand c0 = Refine(t, 0, 0, Ld[0], c1, 2, 2.0f * deg, 1.0f * deg, 0.02f, 1);
		out = gs;
		out.alts.clear();
		out.found = true;
		out.score = c0.score;
		out.from = src;
		out.p.brimL = MapPoint(t, c0, gs.p.brimL);
		out.p.brimR = MapPoint(t, c0, gs.p.brimR);
		out.p.curve = MapPoint(t, c0, gs.p.curve);
		out.p.tip = MapPoint(t, c0, gs.p.tip);
		// The pose relative to the keyframe: the source's, turned and scaled by this step.
		out.pose.x = c0.qx;
		out.pose.y = c0.qy;
		out.pose.angle = gs.pose.angle + c0.angle;
		out.pose.scale = gs.pose.scale * c0.scale;
		return c0.score > 0.0f;
	}
}

namespace
{
	// The keyframes' head templates and the locators, for Solve and the learner.
	void Prepare(Shared& sh, const HatSprites::Character& c, const std::vector<Key>& keys)
	{
	sh.c = &c;
	sh.keys = &keys;
	Colours(c, sh.colours);
	float maxW = 0.0f;
	for (const Key& k : keys)
	{
		const Hat::Vec d = k.p.brimR - k.p.brimL;
		maxW = (std::max)(maxW, std::sqrt(d.x * d.x + d.y * d.y));
	}
	sh.pad = (int)(maxW * 1.3f * 1.5f * 1.2f) + 8;
	sh.templates.resize(keys.size());
	for (size_t k = 0; k < keys.size(); ++k)
	{
		Level L[kLevels];
		if (keys[k].sprite < 0 || keys[k].sprite >= (int)c.sprites.size())
			continue;
		BuildPyramid(c.sprites[keys[k].sprite], sh.colours, sh.pad, L);
		sh.templates[k].key = (int)k;
		BuildTemplate(L, keys[k], sh.templates[k]);
	}
	// Locators: up to four keyframes, each as unlike the ones already picked as possible (by how
	// well its head matches theirs in place, at 1/8).
	{
		std::vector<int> pick = { 0 };
		while (pick.size() < (std::min)((size_t)kLocators, keys.size()))
		{
			int bestK = -1;
			float bestD = -1.0f;
			for (int k = 0; k < (int)keys.size(); ++k)
			{
				if (std::find(pick.begin(), pick.end(), k) != pick.end())
					continue;
				// Nearest picked: compare the 1/8 colours point by point (both in their own frames).
				float nearest = 1e9f;
				for (int p : pick)
				{
					const std::vector<Point>& a = sh.templates[k].pts[3];
					const std::vector<Point>& b = sh.templates[p].pts[3];
					float d = 0.0f;
					size_t n = 0;
					for (const Point& pa : a)
					{
						float bd = 1e9f;
						const Point* bp = nullptr;
						for (const Point& pb : b)
						{
							const float dd = (pa.u - pb.u) * (pa.u - pb.u) + (pa.v - pb.v) * (pa.v - pb.v);
							if (dd < bd) { bd = dd; bp = &pb; }
						}
						if (bp && bd < 1.0f)
						{
							d += (float)(std::abs(pa.c[0] - bp->c[0]) + std::abs(pa.c[1] - bp->c[1]) + std::abs(pa.c[2] - bp->c[2]) + std::abs(pa.c[3] - bp->c[3]));
							++n;
						}
					}
					nearest = (std::min)(nearest, n ? d / n : 1e9f);
				}
				if (nearest > bestD) { bestD = nearest; bestK = k; }
			}
			if (bestK < 0)
				break;
			pick.push_back(bestK);
		}
		sh.locators = pick;
	}
	}
}

namespace
{
	// Propagate over the sprites in `mask` (all when null) from `keys`; out[i] stays empty for the others.
	void PropagateSome(const HatSprites::Character& c, const std::vector<Key>& keys, std::vector<Guess>& out, Progress* progress, int threads,
		const std::vector<char>* mask)
{
	out.assign(c.sprites.size(), Guess());
	if (keys.empty() || c.sprites.empty())
		return;
	Shared sh;
	Prepare(sh, c, keys);

	std::atomic<int> next{ 0 };
	auto work = [&]() {
		for (;;)
		{
			if (progress && progress->cancel)
				return;
			const int i = next++;
			if (i >= (int)c.sprites.size())
				return;
			if (mask && !(*mask)[i])
				continue;
			Solve(sh, i, out[i]);
			if (progress)
				++progress->done;
		}
	};
	auto runAll = [&](const std::function<void()>& fn) {
		std::vector<std::thread> pool;
		for (int t = 1; t < threads; ++t)
			pool.emplace_back([&]() {
				if (progress && progress->onThread)
					progress->onThread();
				fn();
			});
		fn();
		for (std::thread& t : pool)
			t.join();
	};
	runAll(work);

	// Along the animations: a hat carried frame to frame from a sure neighbour (one or two sprites
	// away in name order) beats a weak direct match, since neighbouring frames differ little even
	// when the head slowly turns away from every keyframe's drawing. A carried hat is as sure as
	// the weakest step on its way (the score is the minimum along the chain). Rounds until nothing
	// improves.
	const int n = (int)c.sprites.size();
	std::vector<char> changed((size_t)n, 1), changedNext((size_t)n, 0);
	for (int round = 0; round < kChainRounds; ++round)
	{
		if (progress && progress->cancel)
			return;
		std::vector<Guess> next2 = out;
		std::atomic<int> nextIndex{ 0 };
		std::atomic<int> improved{ 0 };
		std::fill(changedNext.begin(), changedNext.end(), 0);
		auto chain = [&]() {
			for (int j; (j = nextIndex++) < n;)
			{
				if (out[j].score >= 1.0f || (mask && !(*mask)[j]))
					continue;   // a keyframe, or not this pool's (its neighbours outside the pool have no hat here)
				Level L[kLevels];
				bool built = false;
				for (int d = -kChainReach; d <= kChainReach; ++d)
				{
					const int i = j + d;
					if (d == 0 || i < 0 || i >= n || !changed[i] || !out[i].found || out[i].score < kChainMin ||
						out[i].score <= next2[j].score + 0.02f)
						continue;
					if (!built)
					{
						BuildPyramid(c.sprites[j], sh.colours, sh.pad, L);
						built = true;
					}
					Guess g;
					if (!Carry(sh, i, out[i], L, g))
						continue;
					if (g.score < kChainMin)
						continue;   // a different drawing: the direct match to a keyframe knows as much
					g.score = (std::min)(g.score, out[i].score);
					g.confidence = g.score;
					if (g.score > next2[j].score + 0.02f)
					{
						Guess::Alt a;
						a.p = g.p; a.score = g.score; a.key = g.key; a.from = i; a.pose = g.pose;
						g.alts = next2[j].alts;
						g.alts.insert(g.alts.begin(), a);
						next2[j] = g;
						changedNext[j] = 1;
						++improved;
					}
				}
			}
		};
		runAll(chain);
		out.swap(next2);
		changed.swap(changedNext);
		if (improved == 0)
			break;
	}
}
}

void Propagate(const HatSprites::Character& c, const std::vector<Key>& keys, std::vector<Guess>& out, Progress* progress, int threads,
	const std::vector<unsigned char>* pools)
{
	const int n = (int)c.sprites.size();
	out.assign((size_t)n, Guess());
	if (progress)
	{
		progress->total = n;
		progress->done = 0;
	}
	if (keys.empty() || c.sprites.empty())
		return;
	if (threads <= 0)
		threads = (std::max)(1, (int)std::thread::hardware_concurrency() - 1);
	bool split = false;
	if (pools && (int)pools->size() == n)
		for (unsigned char v : *pools)
			split |= v != 0;
	if (!split)
	{
		PropagateSome(c, keys, out, progress, threads, nullptr);
		return;
	}
	// Each pool on its own: its sprites, from its keyframes only (key indices mapped back to `keys`).
	for (int pool = 0; pool < 2; ++pool)
	{
		std::vector<Key> pk;
		std::vector<int> global;
		for (size_t k = 0; k < keys.size(); ++k)
			if (keys[k].sprite >= 0 && keys[k].sprite < n && ((*pools)[keys[k].sprite] != 0) == (pool != 0))
			{
				pk.push_back(keys[k]);
				global.push_back((int)k);
			}
		std::vector<char> mask((size_t)n, 0);
		int count = 0;
		for (int i = 0; i < n; ++i)
			count += mask[i] = ((*pools)[i] != 0) == (pool != 0);
		if (pk.empty())
		{
			if (progress)
				progress->done += count;   // no keyframe of this body yet: no hats for it
			continue;
		}
		std::vector<Guess> part;
		PropagateSome(c, pk, part, progress, threads, &mask);
		auto map = [&](int k) { return k >= 0 && k < (int)global.size() ? global[k] : -1; };
		for (int i = 0; i < n; ++i)
			if (mask[i])
			{
				Guess& g = part[i];
				g.key = map(g.key);
				for (Guess::Alt& a : g.alts)
					a.key = map(a.key);
				out[i] = std::move(g);
			}
		if (progress && progress->cancel)
			return;
	}
}

namespace
{
	// A head as it appears under a hat: the sprite sampled on a grid in the hat's own frame (along
	// the brim, across it, in brim widths), each cell the average colour of the pixels it covers.
	const int kGrid = 24;
	struct HeadPatch { float c[kGrid * kGrid][4]; bool valid = false; };

	void MakePatch(const HatSprites::Sprite& s, const float* colours, const Hat::Placement& p, HeadPatch& out)
	{
		std::vector<unsigned char> idx;
		DecodeIndices(s, idx);
		const Hat::Vec centre = (p.brimL + p.brimR) * 0.5f, d = p.brimR - p.brimL;
		const float W = (std::max)(8.0f, std::sqrt(d.x * d.x + d.y * d.y));
		const Hat::Vec e(d.x / W, d.y / W), n(-e.y, e.x);
		const float a0 = -1.15f * W, a1 = 1.15f * W, b0 = -0.95f * W, b1 = 1.3f * W;
		const int sub = 3;
		for (int j = 0; j < kGrid; ++j)
			for (int i = 0; i < kGrid; ++i)
			{
				float acc[4] = { 0, 0, 0, 0 };
				for (int sj = 0; sj < sub; ++sj)
					for (int si = 0; si < sub; ++si)
					{
						const float a = a0 + (a1 - a0) * (i + (si + 0.5f) / sub) / kGrid;
						const float b = b0 + (b1 - b0) * (j + (sj + 0.5f) / sub) / kGrid;
						const float x = centre.x + e.x * a + n.x * b + s.originX, y = centre.y + e.y * a + n.y * b + s.originY;
						const int px = (int)std::floor(x), py = (int)std::floor(y);
						if (px < 0 || py < 0 || px >= s.w || py >= s.h)
							continue;
						const float* c = colours + idx[(size_t)py * s.w + px] * 4;
						acc[0] += c[0]; acc[1] += c[1]; acc[2] += c[2]; acc[3] += c[3];
					}
				for (int k = 0; k < 4; ++k)
					out.c[j * kGrid + i][k] = acc[k] / (sub * sub);
			}
		out.valid = true;
	}

	float PatchSimilarity(const HeadPatch& a, const HeadPatch& b)
	{
		float acc = 0.0f, wsum = 0.0f;
		for (int i = 0; i < kGrid * kGrid; ++i)
		{
			const float* p = a.c[i];
			const float* q = b.c[i];
			const float w = (p[3] > 127.0f || q[3] > 127.0f) ? kWeightOpaque : kWeightClear;
			const float d = std::fabs(p[0] - q[0]) + std::fabs(p[1] - q[1]) + std::fabs(p[2] - q[2]) + std::fabs(p[3] - q[3]);
			const float sim = 1.0f - d / kColourRange;
			if (sim > 0.0f)
				acc += w * sim;
			wsum += w;
		}
		return wsum > 0.0f ? acc / wsum : 0.0f;
	}
}

float HeadSimilarity(const HatSprites::Character& c, int a, const Hat::Placement& pa, int b, const Hat::Placement& pb)
{
	float colours[256 * 4];
	Colours(c, colours);
	HeadPatch A, B;
	MakePatch(c.sprites[a], colours, pa, A);
	MakePatch(c.sprites[b], colours, pb, B);
	return PatchSimilarity(A, B);
}

std::vector<int> RecommendKeyframes(const HatSprites::Character& c, const std::vector<Key>& keys, std::vector<Guess>& guesses, float threshold, float noHead, float sure)
{
	const int n = (int)c.sprites.size();
	if ((int)guesses.size() != n)
		return {};
	float colours[256 * 4];
	Colours(c, colours);
	std::vector<HeadPatch> patches((size_t)n);
	std::vector<char> isKey((size_t)n, 0);
	for (const Key& k : keys)
		if (k.sprite >= 0 && k.sprite < n)
			isKey[k.sprite] = 1;
	{
		std::atomic<int> next{ 0 };
		auto work = [&]() {
			for (int i; (i = next++) < n;)
				if (guesses[i].found && (isKey[i] || (guesses[i].score >= noHead && guesses[i].score < sure)))
					MakePatch(c.sprites[i], colours, guesses[i].p, patches[i]);
		};
		work();   // one thread: a second or two, on the caller's (background) thread
	}
	// Leader clustering: the keyframes lead first, then every sprite in order joins the most alike
	// leader, or leads a new group when none is alike enough.
	std::vector<int> leaders;
	std::vector<int> size;
	for (int i = 0; i < n; ++i)
		guesses[i].cluster = -1;
	auto assign = [&](int i) {
		int best = -1;
		float bestSim = threshold;
		for (size_t l = 0; l < leaders.size(); ++l)
		{
			const float sim = PatchSimilarity(patches[i], patches[leaders[l]]);
			if (sim >= bestSim) { bestSim = sim; best = (int)l; }
		}
		if (best < 0)
		{
			best = (int)leaders.size();
			leaders.push_back(i);
			size.push_back(0);
		}
		guesses[i].cluster = best;
		++size[best];
	};
	for (int i = 0; i < n; ++i)
		if (isKey[i] && patches[i].valid)
			assign(i);
	for (int i = 0; i < n; ++i)
		if (!isKey[i] && patches[i].valid)
			assign(i);
	std::vector<int> out;
	for (size_t l = 0; l < leaders.size(); ++l)
	{
		bool covered = false;
		for (int i = 0; i < n && !covered; ++i)
			covered = isKey[i] && guesses[i].cluster == (int)l;
		if (!covered)
			out.push_back(leaders[l]);
	}
	std::stable_sort(out.begin(), out.end(), [&](int a, int b) { return size[guesses[a].cluster] > size[guesses[b].cluster]; });
	return out;
}

bool FromHurtbox(const HatSprites::Sprite& s, Hat::Placement* out)
{
	if (!s.hasHead)
		return false;
	(void)out;
	return false;
}

// ---- learning from the reviews ------------------------------------------------------------------
//
// Measured on Kam's Kokonoe review (tools/hat/hatauto_harness.cpp "learn"): what he marked wrong
// was mostly hats a size or two too small (the matcher shrank the keyframe's hat to a smaller head
// drawing) and hats on something that is not her head (hair tails, her machines, cut-in
// backgrounds). The measures below are the ones that told his accepted hats from his rejected ones.

namespace
{
	struct HatFrame { Hat::Vec c, e, n; float W = 1.0f, tilt = 0.0f; };   // brim centre, along the brim, up (towards the tip)
	HatFrame FrameOf(const Hat::Placement& p)
	{
		HatFrame f;
		f.c = (p.brimL + p.brimR) * 0.5f;
		const Hat::Vec d = p.brimR - p.brimL;
		f.W = (std::max)(4.0f, std::sqrt(d.x * d.x + d.y * d.y));
		f.e = Hat::Vec(d.x / f.W, d.y / f.W);
		f.tilt = std::atan2(d.y, d.x);
		f.n = Hat::Vec(f.e.y, -f.e.x);
		const Hat::Vec t = p.tip - p.curve;
		if (f.n.x * t.x + f.n.y * t.y < 0.0f)
			f.n = f.n * -1.0f;
		return f;
	}

	float WrapAngle(float a)
	{
		while (a > kPi) a -= 2.0f * kPi;
		while (a < -kPi) a += 2.0f * kPi;
		return a;
	}

	// How well the best keyframe's head matches the sprite where this hat says the head is (the
	// keyframe's brim laid over the hat's brim, mirrored or not), with a pixel or two and a few
	// degrees of give for hand placement. Every keyframe is tried at 1/8 size, the best few properly.
	float MatchUnder(const Shared& sh, const Level* L, const Hat::Placement& p, int excludeSprite, float* keyScale,
		const std::vector<unsigned char>* keyPool = nullptr, int pool = 0)
	{
		const HatFrame f = FrameOf(p);
		struct Top { float s; Cand c; };
		std::vector<Top> top;
		std::vector<int> off;
		const int k = 3;
		const Level& L3 = L[k];
		const int x = (int)std::floor(f.c.x / 8.0f + L3.originX), y = (int)std::floor(f.c.y / 8.0f + L3.originY);
		for (int ti = 0; ti < (int)sh.templates.size(); ++ti)
		{
			const Template& t = sh.templates[ti];
			if (t.key < 0 || (*sh.keys)[t.key].sprite == excludeSprite || (keyPool && (*keyPool)[t.key] != pool))
				continue;   // (only the heads of the sprite's own body)
			for (int m = 0; m < 2; ++m)
			{
				Cand c;
				c.tmpl = ti;
				c.qx = f.c.x; c.qy = f.c.y;
				c.mirror = m != 0;
				c.scale = f.W / t.width;
				c.angle = WrapAngle(m ? f.tilt + t.tilt : f.tilt - t.tilt);
				if (c.scale < 0.5f || c.scale > 2.0f)
					continue;
				int reach = 0;
				Offsets(t, k, c.angle, c.scale, c.mirror, L3.w, off, &reach);
				if (x < reach || y < reach || x >= L3.w - reach || y >= L3.h - reach)
					continue;
				c.score = ScoreAt(t, k, L3, off, x, y, 0.0f);
				const float r = Ranked(c);
				if (top.size() < 3 || r > top.back().s)
				{
					top.push_back({ r, c });
					std::sort(top.begin(), top.end(), [](const Top& a, const Top& b) { return a.s > b.s; });
					if (top.size() > 3)
						top.resize(3);
				}
			}
		}
		float best = 0.0f;
		if (keyScale)
			*keyScale = 1.0f;
		const float deg = kPi / 180.0f;
		for (const Top& tp : top)
		{
			const Template& t = sh.templates[tp.c.tmpl];
			const Cand c1 = Refine(t, tp.c.tmpl, 1, L[1], tp.c, 1, 3.0f * deg, 3.0f * deg, 0.03f, 1);
			const Cand c0 = Refine(t, tp.c.tmpl, 0, L[0], c1.score > 0.0f ? c1 : tp.c, 1, 1.0f * deg, 1.0f * deg, 0.0f, 0);
			const float s = c0.score - (c0.mirror ? kMirrorPenalty : 0.0f);
			if (s > best)
			{
				best = s;
				if (keyScale)
					*keyScale = tp.c.scale;
			}
		}
		return (std::max)(0.0f, best);
	}

	// The palette indices under the brim (the face) or under the hat (the top of the head), on a
	// 12 x 12 grid in the hat's own frame. counts: per index, for learning; ll: the learned
	// log-odds, for measuring.
	void Zone(const HatSprites::Sprite& s, const std::vector<unsigned char>& idx, const Hat::Placement& p, bool top,
		const float* ll, float* meanLL, float* clear, std::vector<int>* counts)
	{
		const HatFrame f = FrameOf(p);
		const int N = 12;
		float acc = 0.0f;
		int opaque = 0;
		for (int j = 0; j < N; ++j)
			for (int i = 0; i < N; ++i)
			{
				const float a = (-0.5f + (i + 0.5f) / N) * (top ? 0.8f : 1.0f) * f.W;
				const float b = top ? (0.05f + 0.55f * (j + 0.5f) / N) * f.W : -(0.05f + 0.85f * (j + 0.5f) / N) * f.W;
				const float px = f.c.x + f.e.x * a + f.n.x * b, py = f.c.y + f.e.y * a + f.n.y * b;
				const int sx = (int)std::floor(px) + s.originX, sy = (int)std::floor(py) + s.originY;
				const unsigned char v = (sx >= 0 && sy >= 0 && sx < s.w && sy < s.h) ? idx[(size_t)sy * s.w + sx] : 0;
				if (!v)
					continue;
				++opaque;
				if (ll)
					acc += ll[v];
				if (counts)
					++(*counts)[v];
			}
		if (meanLL)
			*meanLL = opaque ? acc / opaque : 0.0f;
		if (clear)
			*clear = 1.0f - (float)opaque / (N * N);
	}

	float AngleDiff(float a, float b)
	{
		return std::fabs(WrapAngle(a - b));
	}

	// A hat marked wrong on this sprite that this one is (nearly) the same as.
	bool NearRejected(const Hat::Placement& p, const std::vector<Hat::Placement>& rejected)
	{
		const HatFrame f = FrameOf(p);
		for (const Hat::Placement& r : rejected)
		{
			const HatFrame g = FrameOf(r);
			const float dx = f.c.x - g.c.x, dy = f.c.y - g.c.y;
			if (std::sqrt(dx * dx + dy * dy) < 0.2f * g.W && std::fabs(std::log(f.W / g.W)) < 0.1f && AngleDiff(f.tilt, g.tilt) < 8.0f * kPi / 180.0f)
				return true;
		}
		return false;
	}

	void RunThreads(int threads, const std::function<void()>& fn, void (*onThread)())
	{
		std::vector<std::thread> pool;
		for (int t = 1; t < threads; ++t)
			pool.emplace_back([&]() {
				if (onThread)
					onThread();   // the editor's: below normal priority, the game keeps its frames
				fn();
			});
		fn();
		for (std::thread& t : pool)
			t.join();
	}

	const float kSizeCap = 0.7f;        // the size measures stop at half / double the usual size
	const float kOwnBodySmall = 0.5f, kOwnBodyBig = 2.0f;   // BodyPools: a good hat this far from the usual size is another body
	const float kKeySizeReach = 1.35f;  // LearnAndPlace offers a keyframe's own size only where its head matched within this scale

	enum
	{
		F_Match, F_SizeLog, F_SizeAbs, F_Tilt, F_HasNb, F_NbDist, F_NbSize, F_FaceLL, F_TopLL, F_ClearUnder, F_ClearTop, F_KeyScale
	};
}

LearnOptions g_learnOptions;

float Model::Predict(const float* f) const
{
	if (!trained)
		return 0.5f;
	float z = bias;
	for (int k = 0; k < kFeatures; ++k)
		z += w[k] * (f[k] - mean[k]) / scale[k];
	return 1.0f / (1.0f + std::exp(-z));
}

struct Learner
{
	const HatSprites::Character* c = nullptr;
	std::vector<Label> labels;
	std::vector<Key> keys;
	Shared sh;
	Model model;
	std::vector<std::vector<float>> rows;            // the labels' measures
	std::vector<char> nbHas;                         // per sprite: a good hat to compare neighbours with
	std::vector<Hat::Placement> nbP;
	std::vector<std::vector<Hat::Placement>> rejected;   // per sprite
	std::vector<unsigned char> pool;                 // per sprite: 0 the ordinary body, 1 a different one (BodyPools)
	std::vector<unsigned char> keyPool;              // per keyframe
	float poolSize[2] = { 0.0f, 0.0f };              // each pool's usual hat width (median of its good hats)
	int threads = 1;
	void (*onThread)() = nullptr;
};

namespace
{
	// The neighbour and size measures (cheap: no pixels).
	void Geometry(const Learner& l, int sprite, const Hat::Placement& p, float* out)
	{
		const HatFrame f = FrameOf(p);
		const int pool = l.pool.empty() ? 0 : l.pool[sprite];
		const float ref = l.poolSize[pool] > 0.0f ? l.poolSize[pool] : (l.model.sizeRef > 0.0f ? l.model.sizeRef : f.W);
		// Against the usual size of the sprite's own body, and capped at half / double: a linear
		// measure must not make a hat five times the usual size the likeliest of all (it did: the
		// giant hats drawn on Golden Tager taught "bigger is better", and every Kokonoe got one).
		out[F_SizeLog] = (std::max)(-kSizeCap, (std::min)(kSizeCap, std::log(f.W / ref)));
		out[F_SizeAbs] = std::fabs(out[F_SizeLog]);
		out[F_Tilt] = AngleDiff(f.tilt, l.model.tiltRef);
		out[F_HasNb] = 0.0f;
		out[F_NbDist] = 0.0f;
		out[F_NbSize] = 0.0f;
		const auto& sprites = l.c->sprites;
		for (int d = 1; d <= 3; ++d)
			for (int sgn = -1; sgn <= 1; sgn += 2)
			{
				const int j = sprite + sgn * d;
				if (j < 0 || j >= (int)sprites.size() || !l.nbHas[j] || sprites[j].group != sprites[sprite].group || out[F_HasNb] > 0.0f ||
					(!l.pool.empty() && l.pool[j] != l.pool[sprite]))
					continue;
				const HatFrame g = FrameOf(l.nbP[j]);
				const float dx = f.c.x - g.c.x, dy = f.c.y - g.c.y;
				out[F_HasNb] = 1.0f;
				out[F_NbDist] = (std::min)(2.0f, std::sqrt(dx * dx + dy * dy) / ref);
				out[F_NbSize] = (std::min)(1.0f, std::fabs(std::log(f.W / g.W)));
			}
	}

	// Every measure, for hats on one sprite (its pyramid built once).
	void MeasureSprite(const Learner& l, int sprite, const std::vector<Hat::Placement>& ps, int excludeSprite, std::vector<std::vector<float>>& out)
	{
		const HatSprites::Sprite& s = l.c->sprites[sprite];
		Level L[kLevels];
		BuildPyramid(s, l.sh.colours, l.sh.pad, L);
		std::vector<unsigned char> idx;
		DecodeIndices(s, idx);
		out.assign(ps.size(), std::vector<float>(kFeatures, 0.0f));
		for (size_t i = 0; i < ps.size(); ++i)
		{
			float* f = out[i].data();
			float ks = 1.0f;
			f[F_Match] = MatchUnder(l.sh, L, ps[i], excludeSprite, &ks, l.keyPool.empty() ? nullptr : &l.keyPool, l.pool.empty() ? 0 : l.pool[sprite]);
			f[F_KeyScale] = std::fabs(std::log(ks));
			Zone(s, idx, ps[i], false, l.model.faceLL, &f[F_FaceLL], &f[F_ClearUnder], nullptr);
			Zone(s, idx, ps[i], true, l.model.topLL, &f[F_TopLL], &f[F_ClearTop], nullptr);
			Geometry(l, sprite, ps[i], f);
		}
	}

	void FitRows(Model& m, const std::vector<std::vector<float>>& rows, const std::vector<char>& y, const std::vector<int>& use, float lambda)
	{
		const int n = (int)use.size();
		m.trained = false;
		if (n < 4)
			return;
		for (int k = 0; k < kFeatures; ++k)
		{
			double s = 0.0, s2 = 0.0;
			for (int r : use) { s += rows[r][k]; s2 += rows[r][k] * rows[r][k]; }
			m.mean[k] = (float)(s / n);
			m.scale[k] = (float)(std::max)(1e-3, std::sqrt((std::max)(0.0, s2 / n - (s / n) * (s / n))));
		}
		std::vector<float> z((size_t)n * kFeatures);
		for (int i = 0; i < n; ++i)
			for (int k = 0; k < kFeatures; ++k)
				z[(size_t)i * kFeatures + k] = (rows[use[i]][k] - m.mean[k]) / m.scale[k];
		double w[kFeatures] = {}, b = 0.0;
		// Newton's method would be quicker; plain gradient descent is plenty for a dozen measures.
		for (int it = 0; it < 600; ++it)
		{
			double g[kFeatures] = {}, gb = 0.0;
			for (int i = 0; i < n; ++i)
			{
				const float* zi = &z[(size_t)i * kFeatures];
				double t = b;
				for (int k = 0; k < kFeatures; ++k) t += w[k] * zi[k];
				const double pr = 1.0 / (1.0 + std::exp(-t)), err = pr - (y[use[i]] ? 1.0 : 0.0);
				for (int k = 0; k < kFeatures; ++k) g[k] += err * zi[k];
				gb += err;
			}
			for (int k = 0; k < kFeatures; ++k) w[k] -= 0.5 * (g[k] / n + lambda * w[k]);
			b -= 0.5 * gb / n;
		}
		for (int k = 0; k < kFeatures; ++k) m.w[k] = (float)w[k];
		m.bias = (float)b;
		m.trained = true;
	}

	float Auc(const std::vector<float>& p, const std::vector<char>& y)
	{
		std::vector<int> order(p.size());
		for (size_t i = 0; i < order.size(); ++i) order[i] = (int)i;
		std::sort(order.begin(), order.end(), [&](int a, int b) { return p[a] < p[b]; });
		double rankSum = 0.0, pos = 0.0;
		for (size_t i = 0; i < order.size();)
		{
			size_t j = i;
			while (j < order.size() && p[order[j]] == p[order[i]]) ++j;
			const double rank = (i + 1 + j) * 0.5;   // ties share the mean rank
			for (size_t k = i; k < j; ++k)
				if (y[order[k]]) { rankSum += rank; pos += 1.0; }
			i = j;
		}
		const double neg = (double)p.size() - pos;
		return (pos > 0 && neg > 0) ? (float)((rankSum - pos * (pos + 1) / 2) / (pos * neg)) : 0.5f;
	}
}

namespace
{
	float Median(std::vector<float> v)
	{
		if (v.empty())
			return 0.0f;
		std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
		return v[v.size() / 2];
	}
}

void BodyPools(const HatSprites::Character& c, const std::vector<Label>& labels, const std::vector<unsigned char>* marks,
	std::vector<unsigned char>& pools, float* usual)
{
	const int n = (int)c.sprites.size();
	pools.assign((size_t)n, 0);
	if (marks && (int)marks->size() == n)
		for (int i = 0; i < n; ++i)
			pools[i] = (*marks)[i] ? 1 : 0;
	// The usual size: the median good hat of the sprites not marked (robust to a few giants).
	std::vector<float> widths;
	for (const Label& lb : labels)
		if (lb.good && lb.sprite >= 0 && lb.sprite < n && !pools[lb.sprite])
			widths.push_back(FrameOf(lb.p).W);
	const float ref = Median(widths);
	if (usual)
		*usual = ref;
	if (ref <= 0.0f)
		return;
	// Good hats far from it are on another body, and so is the rest of an animation where most are.
	std::map<std::string, std::pair<int, int>> groups;   // animation: (good hats, off-size ones)
	std::vector<char> off((size_t)n, 0);
	for (const Label& lb : labels)
	{
		if (!lb.good || lb.sprite < 0 || lb.sprite >= n)
			continue;
		const float r = FrameOf(lb.p).W / ref;
		const bool o = r < kOwnBodySmall || r > kOwnBodyBig;
		if (o)
			off[lb.sprite] = 1;
		auto& gc = groups[c.sprites[lb.sprite].group];
		++gc.first;
		gc.second += o;
	}
	for (int i = 0; i < n; ++i)
	{
		auto it = groups.find(c.sprites[i].group);
		if (off[i] || (it != groups.end() && it->second.second * 2 > it->second.first))
			pools[i] = 1;
	}
	if (usual)
	{
		// Again without the ones found (the median barely moves, but it is the pool's own).
		widths.clear();
		for (const Label& lb : labels)
			if (lb.good && lb.sprite >= 0 && lb.sprite < n && !pools[lb.sprite])
				widths.push_back(FrameOf(lb.p).W);
		*usual = widths.empty() ? ref : Median(widths);
	}
}

Learner* NewLearner(const HatSprites::Character& c, const std::vector<Label>& labels, int threads, void (*onThread)(),
	const std::vector<unsigned char>* marks)
{
	Learner* l = new Learner();
	l->onThread = onThread;
	l->c = &c;
	l->labels = labels;
	l->threads = threads > 0 ? threads : (std::max)(1, (int)std::thread::hardware_concurrency() - 1);
	const int n = (int)c.sprites.size();
	l->nbHas.assign((size_t)n, 0);
	l->nbP.assign((size_t)n, Hat::Placement());
	l->rejected.assign((size_t)n, {});
	BodyPools(c, labels, marks, l->pool);
	std::vector<float> widths[2], tilts;
	for (const Label& lb : labels)
	{
		if (lb.sprite < 0 || lb.sprite >= n)
			continue;
		if (!lb.good)
		{
			l->rejected[lb.sprite].push_back(lb.p);
			continue;
		}
		l->nbHas[lb.sprite] = 1;
		l->nbP[lb.sprite] = lb.p;
		const HatFrame f = FrameOf(lb.p);
		widths[l->pool[lb.sprite]].push_back(f.W);
		if (!l->pool[lb.sprite])
			tilts.push_back(f.tilt);
	}
	// One keyframe per sprite (its last good hat).
	for (int i = 0; i < n; ++i)
		if (l->nbHas[i])
		{
			l->keys.push_back({ i, l->nbP[i] });
			l->keyPool.push_back(l->pool[i]);
		}
	Model& m = l->model;
	l->poolSize[0] = Median(widths[0]);
	l->poolSize[1] = Median(widths[1]);
	m.sizeRef = l->poolSize[0];
	m.tiltRef = Median(tilts);
	Prepare(l->sh, c, l->keys);
	if (l->keys.empty())
		Colours(c, l->sh.colours);
	// Face and hair: which palette indices the good hats have under the brim / under the hat, against
	// how common they are in the character's sprites overall.
	std::vector<int> face(256, 0), top(256, 0), all(256, 0);
	for (int i = 0; i < n; ++i)
	{
		const HatSprites::Sprite& s = c.sprites[i];
		if (!l->nbHas[i] && i % 4 != 0)
			continue;
		std::vector<unsigned char> idx;
		DecodeIndices(s, idx);
		for (size_t k = 0; k < idx.size(); k += 3)
			if (idx[k]) ++all[idx[k]];
		if (l->nbHas[i] && !l->pool[i])   // (the ordinary body's face and hair)
		{
			Zone(s, idx, l->nbP[i], false, nullptr, nullptr, nullptr, &face);
			Zone(s, idx, l->nbP[i], true, nullptr, nullptr, nullptr, &top);
		}
	}
	double nf = 0, nt = 0, na = 0;
	for (int k = 1; k < 256; ++k) { nf += face[k]; nt += top[k]; na += all[k]; }
	for (int k = 1; k < 256; ++k)
	{
		const double pa = (all[k] + 1.0) / (na + 255.0);
		m.faceLL[k] = (float)(std::max)(-4.0, (std::min)(4.0, std::log((face[k] + 1.0) / (nf + 255.0) / pa)));
		m.topLL[k] = (float)(std::max)(-4.0, (std::min)(4.0, std::log((top[k] + 1.0) / (nt + 255.0) / pa)));
	}
	// Every label's measures (its own sprite left out of the keyframes it is matched against).
	l->rows.assign(labels.size(), std::vector<float>(kFeatures, 0.0f));
	std::vector<std::vector<int>> bySprite((size_t)n);
	for (size_t i = 0; i < labels.size(); ++i)
		if (labels[i].sprite >= 0 && labels[i].sprite < n)
			bySprite[labels[i].sprite].push_back((int)i);
	std::atomic<int> next{ 0 };
	RunThreads(l->threads, [&]() {
		for (int i; (i = next++) < n;)
		{
			if (bySprite[i].empty())
				continue;
			std::vector<Hat::Placement> ps;
			for (int r : bySprite[i]) ps.push_back(labels[r].p);
			std::vector<std::vector<float>> f;
			MeasureSprite(*l, i, ps, i, f);
			for (size_t k = 0; k < f.size(); ++k)
				l->rows[bySprite[i][k]] = f[k];   // (Geometry never counts the sprite as its own neighbour)
		}
	}, l->onThread);
	return l;
}

void DeleteLearner(Learner* l)
{
	delete l;
}

Model& LearnerModel(Learner& l)
{
	return l.model;
}

void Features(Learner& l, int sprite, const Hat::Placement& p, float* out, const std::vector<int>* exclude)
{
	(void)exclude;
	std::vector<std::vector<float>> f;
	MeasureSprite(l, sprite, { p }, sprite, f);
	for (int k = 0; k < kFeatures; ++k)
		out[k] = f[0][k];
}

const Model& Fit(Learner& l, const std::vector<int>& use, float lambda)
{
	std::vector<char> y(l.labels.size());
	for (size_t i = 0; i < y.size(); ++i) y[i] = l.labels[i].good;
	FitRows(l.model, l.rows, y, use, lambda);
	Model& m = l.model;
	m.positives = m.negatives = 0;
	for (int r : use) (y[r] ? m.positives : m.negatives)++;
	return m;
}

void LearnAndPlace(const HatSprites::Character& c, const std::vector<Label>& labels, const std::vector<int>& skip,
	std::vector<Guess>& out, Progress* progress, int threads, LearnReport* report, const std::vector<unsigned char>* marks)
{
	const auto t0 = std::chrono::steady_clock::now();
	const int n = (int)c.sprites.size();
	out.assign((size_t)n, Guess());
	if (threads <= 0)
		threads = (std::max)(1, (int)std::thread::hardware_concurrency() - 1);
	if (progress)
	{
		progress->total = n * 3;
		progress->done = 0;
	}
	std::unique_ptr<Learner> l(NewLearner(c, labels, threads, progress ? progress->onThread : nullptr, marks));
	if (progress)
		progress->done = n;
	if (report)
		report->ownBody = (int)std::count(l->pool.begin(), l->pool.end(), (unsigned char)1);
	if (l->keys.empty() || (progress && progress->cancel))
		return;
	// The model, and how well it tells the labels apart on animations it did not see. Fitted to the
	// ordinary body's reviews only: a different body's hats are another size by design, and as
	// positives they taught the model that bigger hats are better everywhere.
	std::vector<char> y(labels.size());
	for (size_t i = 0; i < y.size(); ++i) y[i] = labels[i].good;
	auto fitted = [&](size_t i) {
		return (g_learnOptions.adjustedNegatives || labels[i].good || !labels[i].adjusted) && labels[i].sprite >= 0 && labels[i].sprite < n &&
			!l->pool[labels[i].sprite];
	};
	{
		std::vector<float> cvp(labels.size(), 0.5f);
		for (int fold = 0; fold < 5; ++fold)
		{
			std::vector<int> train, test;
			for (size_t i = 0; i < labels.size(); ++i)
			{
				if (!fitted(i))
					continue;
				const std::string& g = c.sprites[labels[i].sprite].group;
				const unsigned int h = (unsigned int)std::hash<std::string>()(g);
				((int)(h % 5) == fold ? test : train).push_back((int)i);
			}
			Model m = l->model;
			FitRows(m, l->rows, y, train, 0.01f);
			for (int r : test) cvp[r] = m.Predict(l->rows[r].data());
		}
		if (report)
		{
			std::vector<float> pf;
			std::vector<char> yf;
			for (size_t i = 0; i < labels.size(); ++i)
				if (fitted(i)) { pf.push_back(cvp[i]); yf.push_back(y[i]); }
			report->cvAuc = Auc(pf, yf);
		}
	}
	std::vector<int> all;
	for (size_t i = 0; i < labels.size(); ++i)
		if (fitted(i))
			all.push_back((int)i);
	Fit(*l, all);
	if (l->model.positives < 30 || l->model.negatives < 30)
	{
		// Too few reviews of this character to fit its own: Kam's Kokonoe review (445 good,
		// 755 marked wrong, tools/hat/hatauto_harness.cpp measure). The measures are relative
		// to the character's own hats (its usual size, its face colours), so they carry over.
		static const float kMean[kFeatures] = { 0.5388f, -0.0847f, 0.1463f, 0.2366f, 0.7617f, 0.4868f, 0.0922f, 0.6058f, 1.5167f, 0.0737f, 0.0597f, 0.0864f };
		static const float kScale[kFeatures] = { 0.1542f, 0.1577f, 0.1031f, 0.2481f, 0.4261f, 0.6333f, 0.1157f, 0.9200f, 1.3705f, 0.1029f, 0.1437f, 0.0891f };
		static const float kW[kFeatures] = { 0.5496f, 0.8109f, -0.2930f, -0.0126f, 0.5019f, -0.1462f, -0.0853f, 0.3207f, 0.4211f, -0.2801f, -0.3525f, -0.2366f };
		Model& m = l->model;
		memcpy(m.mean, kMean, sizeof(kMean));
		memcpy(m.scale, kScale, sizeof(kScale));
		memcpy(m.w, kW, sizeof(kW));
		m.bias = -0.9278f;
		m.trained = true;
		if (report)
			report->cvAuc = 0.0f;   // not its own model
	}

	// Candidates: every good hat is a keyframe.
	std::vector<Guess> guesses;
	{
		Progress inner;
		std::atomic<bool> stop{ false };
		std::thread watch([&]() {
			while (!stop)
			{
				if (progress)
				{
					progress->done = n + (int)((long long)inner.done * n / (std::max)(1, inner.total.load()));
					if (progress->cancel) inner.cancel = true;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(50));
			}
		});
		inner.onThread = progress ? progress->onThread : nullptr;
		Propagate(c, l->keys, guesses, &inner, threads, &l->pool);
		stop = true;
		watch.join();
	}
	if (progress && progress->cancel)
		return;
	std::vector<char> skipped((size_t)n, 0);
	for (int i : skip)
		if (i >= 0 && i < n) skipped[i] = 1;

	// Each sprite's candidates (Propagate's places, each also at the character's usual hat size),
	// less the ones marked wrong before, measured.
	struct Choice { std::vector<Hat::Placement> ps; std::vector<std::vector<float>> f; std::vector<const Guess::Alt*> alt; int pick = -1; float prob = 0.0f; };
	std::vector<Choice> choice((size_t)n);
	std::atomic<int> next{ 0 }, avoided{ 0 };
	RunThreads(threads, [&]() {
		for (int i; (i = next++) < n;)
		{
			if (progress)
				++progress->done;
			if (l->nbHas[i] || skipped[i] || !guesses[i].found || (progress && progress->cancel))
				continue;
			Choice& ch = choice[i];
			for (const Guess::Alt& a : guesses[i].alts)
			{
				// As found, at the usual size of the sprite's body, and at the size of the keyframe it
				// came from (the matcher shrinks hats onto smaller head drawings: the reviewer's
				// commonest reason to reject one) - that last one only where the keyframe's head
				// matched at about its own size: a hat's size follows the head it is on, and a head
				// matched at a fifth of its size (Golden Tager's on Kokonoe's) says nothing about it.
				Hat::Placement variants[3] = { a.p, a.p, a.p };
				int nv = 1;
				const HatFrame f = FrameOf(a.p);
				float sizes[2] = { l->poolSize[l->pool[i]] > 0.0f ? l->poolSize[l->pool[i]] : l->model.sizeRef, 0.0f };
				if (a.key >= 0 && a.key < (int)l->keys.size() && a.pose.scale > 0.0f && std::fabs(std::log(a.pose.scale)) < std::log(kKeySizeReach))
					sizes[1] = FrameOf(l->keys[a.key].p).W;
				for (float want : sizes)
				{
					if (want <= 0.0f || std::fabs(std::log(f.W / want)) < 0.04f)
						continue;
					bool dup = false;
					for (int v = 1; v < nv; ++v)
						dup |= std::fabs(std::log(FrameOf(variants[v]).W / want)) < 0.03f;
					if (dup)
						continue;
					const float k = want / f.W;
					const Hat::Vec cc = f.c;
					auto sc = [&](Hat::Vec v) { return cc + (v - cc) * k; };
					variants[nv].brimL = sc(a.p.brimL); variants[nv].brimR = sc(a.p.brimR);
					variants[nv].curve = sc(a.p.curve); variants[nv].tip = sc(a.p.tip);
					++nv;
				}
				for (int v = 0; v < nv; ++v)
				{
					if (NearRejected(variants[v], l->rejected[i]))
					{
						++avoided;
						continue;
					}
					ch.ps.push_back(variants[v]);
					ch.alt.push_back(&a);
				}
			}
			if (ch.ps.empty())
				continue;
			MeasureSprite(*l, i, ch.ps, -1, ch.f);
		}
	}, l->onThread);
	if (progress && progress->cancel)
		return;
	// Pick, then again with the picks as neighbours (a hat that agrees with the frames around it
	// is likelier right).
	for (int round = 0; round < 3; ++round)
	{
		for (int i = 0; i < n; ++i)
		{
			Choice& ch = choice[i];
			if (ch.ps.empty())
				continue;
			if (round > 0)
				for (size_t k = 0; k < ch.ps.size(); ++k)
					Geometry(*l, i, ch.ps[k], ch.f[k].data());
			ch.pick = -1;
			ch.prob = -1.0f;
			for (size_t k = 0; k < ch.ps.size(); ++k)
			{
				const float pr = l->model.Predict(ch.f[k].data());
				if (pr > ch.prob) { ch.prob = pr; ch.pick = (int)k; }
			}
		}
		if (round == 2)
			break;
		// Sure picks join the neighbours (the labels' own good hats stay).
		for (int i = 0; i < n; ++i)
		{
			const Choice& ch = choice[i];
			if (ch.pick >= 0 && !l->nbHas[i] && ch.prob >= 0.6f)
			{
				l->nbP[i] = ch.ps[ch.pick];
				l->nbHas[i] = 2;
			}
		}
	}
	int placed = 0;
	double confSum = 0.0;
	for (int i = 0; i < n; ++i)
	{
		const Choice& ch = choice[i];
		Guess& g = out[i];
		if (l->nbHas[i] == 1)
		{
			// Reviewed good: its own hat.
			g = guesses[i];
			g.found = true;
			g.p = l->nbP[i];
			g.score = g.confidence = 1.0f;
			continue;
		}
		if (ch.pick < 0)
			continue;
		const Guess::Alt& a = *ch.alt[ch.pick];
		g.found = true;
		g.p = ch.ps[ch.pick];
		g.key = a.key;
		g.from = a.from;
		g.pose = a.pose;
		g.score = ch.f[ch.pick][F_Match];
		g.confidence = ch.prob;
		++placed;
		confSum += ch.prob;
	}
	if (report)
	{
		report->keys = (int)l->keys.size();
		report->positives = l->model.positives;
		report->negatives = l->model.negatives;
		report->placed = placed;
		report->avoided = avoided;
		report->meanConfidence = placed ? (float)(confSum / placed) : 0.0f;
		report->ms = (unsigned int)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
	}
	if (progress)
		progress->done = progress->total.load();
}
}
#endif
