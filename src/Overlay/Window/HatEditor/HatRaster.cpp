#include "HatModel.h"

// The hat's geometry and pixel art: plain C++ with no game, Windows or ImGui dependency, so
// tools/hat/hatauto_harness.cpp draws exactly the hat the game draws (eval sheets). Ships in every
// build: the in-game hats (Game/HatRenderer) rasterize with it.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace Hat
{
namespace
{
	// ImU32 layout (IM_COL32: red in the low byte).
	constexpr unsigned int Col(unsigned r, unsigned g, unsigned b, unsigned a) { return (a << 24) | (b << 16) | (g << 8) | r; }
	const float kNoTop = -100000.0f;
}
namespace
{
	float Dot(Vec a, Vec b) { return a.x * b.x + a.y * b.y; }
	float Len(Vec a) { return std::sqrt(Dot(a, a)); }
	Vec Norm(Vec a) { const float l = Len(a); return l > 1e-5f ? a * (1.0f / l) : Vec(0.0f, -1.0f); }
	Vec Bez(Vec a, Vec c, Vec b, float t) { const float u = 1.0f - t; return a * (u * u) + c * (2.0f * u * t) + b * (t * t); }
	Vec BezD(Vec a, Vec c, Vec b, float t) { return (c - a) * (2.0f * (1.0f - t)) + (b - c) * (2.0f * t); }
	Vec Rot(Vec v, float c, float s) { return Vec(v.x * c - v.y * s, v.x * s + v.y * c); }

	// Colours (pixel art: a dark outline, a red body in three tones, white fur with a grey shade).
	const unsigned int kOutline = Col(43, 10, 16, 255);
	const unsigned int kOutlineFur = Col(58, 50, 66, 255);
	const unsigned int kRedLight = Col(234, 62, 70, 255);
	const unsigned int kRed = Col(196, 28, 42, 255);
	const unsigned int kRedDark = Col(134, 18, 32, 255);
	const unsigned int kRedSeam = Col(92, 12, 22, 255);
	const unsigned int kFur = Col(248, 246, 242, 255);
	const unsigned int kFurShade = Col(204, 200, 212, 255);

	// Everything the pixel art is drawn from, worked out once per placement.
	struct Shape
	{
		Vec BL, BR, M, T, brimCtrl, up, lineCtrl, nL0, offL, offR;
		float W = 0.0f, fur = 0.0f, pom = 0.0f;
		Vec Centre(float t) const { return Bez(M, lineCtrl, T, t); }
		Vec Left(float t) const;   // the body's side that starts at brimL
		Vec NormalL(float t) const;
		float Half(float t) const { return W * 0.5f * (0.10f + 0.90f * std::pow(1.0f - t, 0.85f)); }
	};

	Vec Shape::NormalL(float t) const
	{
		const Vec tg = Norm(BezD(M, lineCtrl, T, t));
		Vec n(-tg.y, tg.x);
		// Same side as at the brim all the way up (the sign is chosen once, there).
		if (Dot(Vec(-Norm(BezD(M, lineCtrl, T, 0.0f)).y, Norm(BezD(M, lineCtrl, T, 0.0f)).x), nL0) < 0.0f)
			n = n * -1.0f;
		return n;
	}

	Vec Shape::Left(float t) const
	{
		const float k = (1.0f - t) * (1.0f - t);
		return Centre(t) + NormalL(t) * Half(t) + offL * k;
	}

	Shape MakeShape(const Placement& p)
	{
		Shape s;
		s.BL = p.brimL; s.BR = p.brimR; s.M = p.curve; s.T = p.tip;
		s.brimCtrl = s.M * 2.0f - (s.BL + s.BR) * 0.5f;   // the brim passes through `curve` halfway
		s.W = (std::max)(Len(s.BR - s.BL), 3.0f);
		const Vec d = Norm(s.BR - s.BL);
		s.up = Vec(d.y, -d.x);
		if (Len(s.T - s.M) > 1.0f && Dot(s.up, s.T - s.M) < 0.0f)
			s.up = s.up * -1.0f;
		// The centre line leaves the brim straight up, then bends over to wherever the tip is:
		// a tip pulled sideways droops like a real Santa hat.
		const float rise = Dot(s.T - s.M, s.up);
		s.lineCtrl = s.M + s.up * ((std::max)(rise, s.W * 0.25f) * 0.85f);
		const Vec tg0 = Norm(BezD(s.M, s.lineCtrl, s.T, 0.0f));
		s.nL0 = Vec(-tg0.y, tg0.x);
		if (Dot(s.nL0, s.BL - s.M) < 0.0f)
			s.nL0 = s.nL0 * -1.0f;
		s.offL = s.BL - (s.M + s.nL0 * s.Half(0.0f));
		s.offR = s.BR - (s.M - s.nL0 * s.Half(0.0f));
		s.fur = (std::max)(3.0f, s.W * 0.2f);
		s.pom = (std::max)(2.0f, s.W * 0.13f);
		return s;
	}

	Vec RightSide(const Shape& s, float t)
	{
		const float k = (1.0f - t) * (1.0f - t);
		return s.Centre(t) - s.NormalL(t) * s.Half(t) + s.offR * k;
	}

	const int kSamples = 28;

	void BodyPolygon(const Shape& s, std::vector<Vec>& poly)
	{
		poly.clear();
		for (int i = 0; i <= kSamples; ++i)
			poly.push_back(Bez(s.BL, s.brimCtrl, s.BR, (float)i / kSamples));
		for (int i = 1; i <= kSamples; ++i)
			poly.push_back(RightSide(s, (float)i / kSamples));
		for (int i = kSamples - 1; i >= 1; --i)
			poly.push_back(s.Left((float)i / kSamples));
	}
}
bool Placement::operator==(const Placement& o) const
{
	return memcmp(this, &o, sizeof(Placement)) == 0;
}

unsigned int Bitmap::At(int sx, int sy) const
{
	const int i = sx - x0, j = sy - y0;
	return (i >= 0 && j >= 0 && i < w && j < h) ? px[(size_t)j * w + i] : 0;
}

namespace
{
	// ---- the other seasonal head pieces (party hat, bunny ears, witch hat) ----------------------
	// Drawn from the same skeleton as the Santa hat: the brim line (brimL - curve - brimR) is where
	// the piece sits on the head and how wide and tilted it is; the tip says which way the head
	// moves. Each is a few filled parts, painted in order, with the Santa hat's pixel-art finish:
	// three tones per part from a light at the top left, and a one-pixel dark outline.

	struct Part
	{
		std::vector<Vec> poly;
		unsigned int light = 0, mid = 0, dark = 0, outline = 0;
		unsigned int seam = 0;          // drawn where a later part covers this one (0: none)
		std::vector<Vec> axis;          // a centre line to shade across (empty: flat mid)
		std::vector<float> half;        // its half width at each sample
	};

	const Vec kLight(-0.70710678f, -0.70710678f);

	Vec Perp(Vec a) { return Vec(-a.y, a.x); }

	// A bent tube along the quadratic a-c-b, half(t) wide on each side, closed at both ends.
	template <typename Half>
	Part Tube(Vec a, Vec c, Vec b, Half half, int n = 20)
	{
		Part part;
		std::vector<Vec> left, right;
		for (int i = 0; i <= n; ++i)
		{
			const float t = (float)i / n;
			const Vec at = Bez(a, c, b, t);
			const Vec nrm = Perp(Norm(BezD(a, c, b, t)));
			const float w = half(t);
			const float h = w > 0.35f ? w : 0.35f;   // (also catches a NaN)
			left.push_back(at + nrm * h);
			right.push_back(at - nrm * h);
			part.axis.push_back(at);
			part.half.push_back(h);
		}
		part.poly = left;
		for (int i = n; i >= 0; --i)
			part.poly.push_back(right[(size_t)i]);
		return part;
	}

	// An ellipse around c, radius ra along `along` (a unit vector) and rb across it.
	Part Ellipse(Vec c, Vec along, float ra, float rb, int n = 28)
	{
		Part part;
		const Vec across = Perp(along);
		for (int i = 0; i < n; ++i)
		{
			const float a = 6.2831853f * i / n;
			part.poly.push_back(c + along * (std::cos(a) * ra) + across * (std::sin(a) * rb));
		}
		for (int i = 0; i <= 8; ++i)
		{
			const float u = -1.0f + 2.0f * i / 8;
			part.axis.push_back(c + along * (u * ra));
			part.half.push_back((std::max)(rb * std::sqrt((std::max)(0.0f, 1.0f - u * u)), 0.5f));
		}
		return part;
	}

	void Colours(Part& part, const unsigned int tones[3], unsigned int outline, unsigned int seam = 0)
	{
		part.light = tones[0]; part.mid = tones[1]; part.dark = tones[2]; part.outline = outline; part.seam = seam;
	}

	// Paints the parts in order (later ones over earlier ones) and outlines the lot.
	void Paint(const std::vector<Part>& parts, Bitmap& out)
	{
		float minX = 1e9f, minY = 1e9f, maxX = -1e9f, maxY = -1e9f;
		for (const Part& pt : parts)
			for (const Vec& v : pt.poly)
			{
				minX = (std::min)(minX, v.x); maxX = (std::max)(maxX, v.x);
				minY = (std::min)(minY, v.y); maxY = (std::max)(maxY, v.y);
			}
		if (minX > maxX)
		{
			out = Bitmap();
			return;
		}
		out.x0 = (int)std::floor(minX) - 2;
		out.y0 = (int)std::floor(minY) - 2;
		const int W = out.w = (std::max)(1, (std::min)((int)std::ceil(maxX) + 2 - out.x0, 1024));
		const int H = out.h = (std::max)(1, (std::min)((int)std::ceil(maxY) + 2 - out.y0, 1024));
		out.px.assign((size_t)W * H, 0);
		std::vector<unsigned char> owner((size_t)W * H, 0);   // 1 + the part's index
		unsigned int* px = out.px.data();
		unsigned char* own = owner.data();
		std::vector<float> cross;
		for (size_t k = 0; k < parts.size() && k < 250; ++k)
		{
			const Part& pt = parts[k];
			const int n = (int)pt.poly.size();
			if (n < 3)
				continue;
			const Vec* P = pt.poly.data();
			const Vec* A = pt.axis.data();
			const int na = (int)pt.axis.size();
			for (int j = 0; j < H; ++j)
			{
				const float y = (float)(out.y0 + j) + 0.5f;
				cross.clear();
				for (int e = 0, f = n - 1; e < n; f = e++)
				{
					const float ay = P[e].y, by = P[f].y;
					if ((ay > y) != (by > y))
						cross.push_back(P[e].x + (P[f].x - P[e].x) * (y - ay) / (by - ay));
				}
				if (cross.size() < 2)
					continue;
				std::sort(cross.begin(), cross.end());
				for (size_t c = 0; c + 1 < cross.size(); c += 2)
				{
					const int i0 = (std::max)(0, (int)std::ceil(cross[c] - 0.5f - (float)out.x0));
					const int i1 = (std::min)(W - 1, (int)std::floor(cross[c + 1] - 0.5f - (float)out.x0));
					for (int i = i0; i <= i1; ++i)
					{
						const float x = (float)(out.x0 + i) + 0.5f;
						unsigned int col = pt.mid;
						if (na >= 2)
						{
							int best = 0;
							float bd = 1e18f;
							for (int a = 0; a < na; ++a)
							{
								const float dx = x - A[a].x, dy = y - A[a].y;
								const float d = dx * dx + dy * dy;
								if (d < bd) { bd = d; best = a; }
							}
							const int a0 = best + 1 < na ? best : best - 1;
							Vec nrm = Perp(Norm(A[a0 + 1] - A[a0]));
							if (Dot(nrm, kLight) < 0.0f)
								nrm = nrm * -1.0f;
							const float across = Dot(Vec(x - A[best].x, y - A[best].y), nrm) / pt.half[(size_t)best];
							col = across > 0.45f ? pt.light : (across < -0.3f ? pt.dark : pt.mid);
						}
						px[(size_t)j * W + i] = col;
						own[(size_t)j * W + i] = (unsigned char)(k + 1);
					}
				}
			}
		}
		// Seams where a later part covers an earlier one, then the outline around everything.
		std::vector<unsigned int> result(out.px);
		for (int j = 0; j < H; ++j)
			for (int i = 0; i < W; ++i)
			{
				const size_t k = (size_t)j * W + i;
				const int nb[4] = { i > 0 ? own[k - 1] : 0, i + 1 < W ? own[k + 1] : 0, j > 0 ? own[k - W] : 0, j + 1 < H ? own[k + W] : 0 };
				if (own[k])
				{
					const Part& me = parts[(size_t)own[k] - 1];
					if (me.seam)
						for (int q = 0; q < 4; ++q)
							if (nb[q] > own[k])
							{
								result[k] = me.seam;
								break;
							}
					continue;
				}
				int top = 0;
				for (int q = 0; q < 4; ++q)
					top = (std::max)(top, nb[q]);
				if (top)
					result[k] = parts[(size_t)top - 1].outline;
			}
		out.px.swap(result);
	}

	// The skeleton every head piece hangs on.
	struct Frame
	{
		Vec BL, BR, M, T, brimCtrl, d, up, tipDir;
		float W = 0.0f;
		float side = 1.0f;   // +1: the tip leans towards brimR (along d), -1: towards brimL
	};

	Frame MakeFrame(const Placement& p)
	{
		Frame f;
		f.BL = p.brimL; f.BR = p.brimR; f.M = p.curve; f.T = p.tip;
		f.brimCtrl = f.M * 2.0f - (f.BL + f.BR) * 0.5f;
		f.W = (std::max)(Len(f.BR - f.BL), 3.0f);
		f.d = Norm(f.BR - f.BL);
		f.up = Vec(f.d.y, -f.d.x);
		if (Len(f.T - f.M) > 1.0f && Dot(f.up, f.T - f.M) < 0.0f)
			f.up = f.up * -1.0f;
		f.tipDir = Len(f.T - f.M) > 1.0f ? Norm(f.T - f.M) : f.up;
		f.side = Dot(f.tipDir, f.d) >= 0.0f ? 1.0f : -1.0f;
		return f;
	}

	// dir turned towards up until it is at most maxAngle (radians) away from it.
	Vec Clamped(Vec up, Vec dir, float maxAngle)
	{
		const float c = Dot(up, dir);
		if (c >= std::cos(maxAngle))
			return dir;
		const Vec across = dir - up * c;
		if (Len(across) < 1e-4f)
			return up;
		return up * std::cos(maxAngle) + Norm(across) * std::sin(maxAngle);
	}

	Vec Turned(Vec v, float radians) { return Rot(v, std::cos(radians), std::sin(radians)); }

	// A point on the head line (the brim's curve: brimL, through `curve`, to brimR), u = 0..1; outside
	// that range the curve carries on round the head.
	Vec Arc(const Frame& f, float u) { return Bez(f.BL, f.brimCtrl, f.BR, u); }

	// A cone standing on the head line between u0 and u1: its foot is that stretch of the curve (it
	// sits on the head the way the Santa hat's fur does), its sides run up a centre line from the
	// foot's middle through `ctrl` to `apex`, `half(t)` wide, the foot's corners eased into the sides
	// over the lower part as the Santa hat's are. Shaded across the centre line.
	template <typename Half>
	Part ConeOnHead(const Frame& f, float u0, float u1, Vec ctrl, Vec apex, Half half, int n = 24)
	{
		Part part;
		const Vec footL = Arc(f, u0), footR = Arc(f, u1);
		const Vec base = (footL + footR) * 0.5f;
		const Vec tg0 = Norm(BezD(base, ctrl, apex, 0.0f));
		Vec nL = Perp(tg0);
		if (Dot(nL, footL - base) < 0.0f)
			nL = nL * -1.0f;
		const Vec offL = footL - (base + nL * half(0.0f)), offR = footR - (base - nL * half(0.0f));
		std::vector<Vec> left, right;
		for (int i = 0; i <= n; ++i)
		{
			const float t = (float)i / n;
			const Vec at = Bez(base, ctrl, apex, t);
			Vec nrm = Perp(Norm(BezD(base, ctrl, apex, t)));
			if (Dot(nrm, nL) < 0.0f)
				nrm = nrm * -1.0f;
			const float w = half(t), h = w > 0.35f ? w : 0.35f;
			const float k = (1.0f - t) * (1.0f - t);
			left.push_back(at + nrm * h + offL * k);
			right.push_back(at - nrm * h + offR * k);
			part.axis.push_back(at);
			part.half.push_back(h);
		}
		const int m = 16;
		for (int i = 0; i <= m; ++i)   // the foot, along the head, left to right
			part.poly.push_back(Arc(f, u0 + (u1 - u0) * i / m));
		for (int i = 1; i <= n; ++i)
			part.poly.push_back(right[(size_t)i]);
		for (int i = n - 1; i >= 1; --i)
			part.poly.push_back(left[(size_t)i]);
		return part;
	}

	// The party hat: a stiff striped cone whose foot is the head line (as wide as the Santa hat's
	// fur), leaning the way the tip does (a little less, and never more than 30 degrees off upright:
	// a cone does not droop), stripes that follow the foot's curve and fade straight towards the top,
	// a frill along the head and a pompom.
	void RasterizeParty(const Placement& pl, Bitmap& out)
	{
		const Frame f = MakeFrame(pl);
		const float W = f.W;
		const unsigned int yellow[3] = { Col(255, 222, 110, 255), Col(250, 190, 50, 255), Col(214, 140, 30, 255) };
		const unsigned int pink[3] = { Col(240, 90, 130, 255), Col(220, 50, 90, 255), Col(170, 30, 70, 255) };
		const unsigned int blue[3] = { Col(120, 180, 255, 255), Col(70, 140, 240, 255), Col(40, 90, 190, 255) };
		const unsigned int white[3] = { Col(255, 255, 255, 255), Col(245, 245, 250, 255), Col(205, 205, 220, 255) };
		const unsigned int pom[3] = { Col(255, 245, 170, 255), Col(255, 225, 120, 255), Col(240, 160, 60, 255) };
		const unsigned int outline = Col(96, 52, 14, 255);
		const float u0 = 0.07f, u1 = 0.93f;
		const Vec footL = Arc(f, u0), footR = Arc(f, u1);
		const Vec chord = (footL + footR) * 0.5f;
		// the cone's height from the top of the head (`curve`), so a rounder head line does not
		// make a shorter hat
		const float height = 1.05f * W + Dot(f.M - chord, f.up);
		const Vec axis = Clamped(f.up, Norm(f.up * 0.3f + f.tipDir * 0.7f), 0.52f);
		const Vec apex = chord + axis * height;
		// every point of the cone: the foot's point u moved t of the way to the apex
		auto at = [&](float u, float t) { const Vec foot = Arc(f, u0 + (u1 - u0) * u); return foot + (apex - foot) * t; };
		std::vector<Part> parts;
		auto band = [&](float t0, float t1, const unsigned int tones[3])
		{
			Part p;
			const int m = 16;
			for (int i = 0; i <= m; ++i)
				p.poly.push_back(at((float)i / m, t0));
			for (int i = m; i >= 0; --i)
				p.poly.push_back(at((float)i / m, t1));
			for (int i = 0; i <= 8; ++i)
			{
				const float t = t0 + (t1 - t0) * i / 8;
				p.axis.push_back(chord + (apex - chord) * t);
				p.half.push_back((std::max)(Len(footR - footL) * 0.5f * (1.0f - t), 0.5f));
			}
			Colours(p, tones, outline);
			return p;
		};
		parts.push_back(band(0.0f, 1.0f, yellow));
		for (int i = 0; i < 3; ++i)   // stripes round the cone
		{
			const float t0 = 0.17f + 0.24f * i;
			parts.push_back(band(t0, t0 + 0.10f, i == 1 ? blue : pink));
		}
		const float frill = (std::max)(1.6f, 0.085f * W);   // the frill along the foot
		for (int i = 0; i <= 6; ++i)
		{
			const float u = u0 + (u1 - u0) * i / 6.0f;
			const Vec tg = Norm(BezD(f.BL, f.brimCtrl, f.BR, u));
			Part c = Ellipse(Arc(f, u) + Perp(tg) * 0.0f, tg, frill, frill, 12);
			Colours(c, white, Col(70, 66, 86, 255));
			parts.push_back(c);
		}
		const float r = (std::max)(2.0f, 0.12f * W);   // the pompom on top
		Part top = Ellipse(apex, f.d, r, r, 16);
		Colours(top, pom, outline);
		parts.push_back(top);
		Paint(parts, out);
	}

	// Bunny ears: a headband along the brim and two tall ears standing up from it, leaning with the
	// tip; the one at the back (on the tip's side) flops over at the end.
	void RasterizeBunny(const Placement& pl, Bitmap& out)
	{
		const Frame f = MakeFrame(pl);
		const float W = f.W;
		const unsigned int white[3] = { Col(255, 255, 255, 255), Col(246, 244, 248, 255), Col(206, 202, 216, 255) };
		const unsigned int pink[3] = { Col(255, 196, 214, 255), Col(245, 166, 192, 255), Col(214, 120, 152, 255) };
		const unsigned int band[3] = { Col(250, 170, 200, 255), Col(232, 128, 170, 255), Col(180, 80, 124, 255) };
		const unsigned int outline = Col(70, 50, 70, 255);
		const Vec lean = Clamped(f.up, f.tipDir, 0.75f);
		const float length = 1.0f * W, ew = 0.15f * W;
		struct EarSpec { float at, mix, splay, flop; };
		// at: along the brim, measured from the side away from the tip; back ear first (drawn behind)
		const EarSpec ears[2] = { { 0.70f, 0.85f, 0.20f, 0.30f }, { 0.32f, 0.55f, -0.12f, 0.0f } };
		std::vector<Part> parts;
		for (const EarSpec& e : ears)
		{
			const float at = f.side > 0.0f ? e.at : 1.0f - e.at;
			const Vec root = Bez(f.BL, f.brimCtrl, f.BR, at) + f.up * (0.02f * W);
			// splay away from upright towards the ear's own side; the "towards brimR" turn is the one
			// whose result has a positive d component
			const Vec base = Norm(f.up * (1.0f - e.mix) + lean * e.mix);
			Vec dir = Turned(base, e.splay);
			if ((Dot(dir, f.d) - Dot(base, f.d)) * f.side * e.splay < 0.0f)
				dir = Turned(base, -e.splay);
			const Vec mid = root + dir * (length * 0.62f);
			const Vec flopDir = Norm(dir + f.d * (f.side * e.flop * 2.0f));
			const Vec end = mid + flopDir * (length * 0.42f);
			// (sin(pi) comes out a hair below zero in floats: pow of it is NaN, a vertex at NaN)
			auto half = [ew](float t) { return ew * std::pow((std::max)(0.0f, std::sin(3.1415927f * (0.12f + 0.88f * t))), 0.6f); };
			Part ear = Tube(root, mid, end, half);
			Colours(ear, white, outline);
			parts.push_back(ear);
			auto inner = [ew](float t) { return ew * 0.45f * std::pow((std::max)(0.0f, std::sin(3.1415927f * t)), 0.8f); };
			Part in = Tube(root + (mid - root) * 0.25f, mid, mid + (end - mid) * 0.75f, inner);
			Colours(in, pink, outline);
			parts.push_back(in);
		}
		const float bh = (std::max)(1.2f, 0.06f * W);   // the headband, over the ears' roots
		const Vec lift = f.up * (bh * 0.6f);
		Part b = Tube(f.BL + lift, f.brimCtrl + lift, f.BR + lift, [bh](float) { return bh; }, 16);
		Colours(b, band, outline);
		parts.push_back(b);
		Paint(parts, out);
	}

	// The witch hat: a wide brim that follows the head line and carries on past it round the head
	// (thin at the ends, so it reads as a round brim seen from the side), a cone standing on the
	// head line that rises straight and bends over at the top towards the tip, an orange band
	// round its foot. The brim goes over the cone's foot.
	void RasterizeWitch(const Placement& pl, Bitmap& out)
	{
		const Frame f = MakeFrame(pl);
		const float W = f.W;
		const unsigned int hat[3] = { Col(96, 60, 128, 255), Col(66, 38, 92, 255), Col(42, 22, 60, 255) };
		const unsigned int orange[3] = { Col(255, 170, 70, 255), Col(235, 125, 30, 255), Col(180, 80, 20, 255) };
		const unsigned int outline = Col(20, 10, 28, 255);
		std::vector<Part> parts;
		// the cone, on the middle of the head line
		const float u0 = 0.16f, u1 = 0.84f;
		const Vec footL = Arc(f, u0), footR = Arc(f, u1);
		const Vec foot = (footL + footR) * 0.5f;
		const float baseHalf = Len(footR - footL) * 0.5f;
		const float h = 1.15f * W + Dot(f.M - foot, f.up);
		const Vec lean = Clamped(f.up, f.tipDir, 0.45f);
		const Vec ctrl = foot + lean * (h * 0.85f);
		const Vec apex = ctrl + Norm(f.d * f.side + lean * 0.35f) * (h * 0.42f);
		auto coneHalf = [baseHalf](float t) { return baseHalf * std::pow(1.0f - t, 1.1f) + 0.6f; };
		Part cone = ConeOnHead(f, u0, u1, ctrl, apex, coneHalf);
		Colours(cone, hat, outline);
		parts.push_back(cone);
		// the band: a slice of the cone just above the brim, its lower edge following the head line
		{
			Part band;
			const float tb0 = 0.07f, tb1 = 0.15f;
			const int m = 12;
			const Vec lift0 = f.up * (h * tb0), lift1 = f.up * (h * tb1);
			const float s0 = coneHalf(tb0) / baseHalf, s1 = coneHalf(tb1) / baseHalf;
			for (int i = 0; i <= m; ++i)
			{
				const Vec a = Arc(f, u0 + (u1 - u0) * i / m);
				band.poly.push_back(foot + (a - foot) * s0 + lift0);
			}
			for (int i = m; i >= 0; --i)
			{
				const Vec a = Arc(f, u0 + (u1 - u0) * i / m);
				band.poly.push_back(foot + (a - foot) * s1 + lift1);
			}
			band.axis = { foot + lift0, foot + lift1 };
			band.half = { coneHalf(tb0), coneHalf(tb1) };
			Colours(band, orange, outline);
			parts.push_back(band);
		}
		// the brim: the head line between the brim points, then on past each one, flattening out (a
		// brim is flatter than the head: carrying the curve on would wrap it down past her face)
		const float ext = 0.42f * W, thick = (std::max)(2.4f, 0.21f * W);
		std::vector<Vec> centre;
		const int m = 32, mo = 8;   // m - 2 * mo samples on the head line, mo on each side past it
		const Vec outL = Norm(Norm(BezD(f.BL, f.brimCtrl, f.BR, 0.0f)) * -0.45f + f.d * -0.55f);
		const Vec outR = Norm(Norm(BezD(f.BL, f.brimCtrl, f.BR, 1.0f)) * 0.45f + f.d * 0.55f);
		for (int i = mo; i >= 1; --i)
			centre.push_back(f.BL + outL * (ext * i / mo) + f.up * (ext * 0.10f * ((float)i / mo) * ((float)i / mo)));
		for (int i = 0; i <= m - 2 * mo; ++i)
			centre.push_back(Arc(f, (float)i / (m - 2 * mo)));
		for (int i = 1; i <= mo; ++i)
			centre.push_back(f.BR + outR * (ext * i / mo) + f.up * (ext * 0.10f * ((float)i / mo) * ((float)i / mo)));
		Part brim;
		std::vector<Vec> upper, lower;
		for (int i = 0; i <= m; ++i)
		{
			const float t = (float)i / m;
			const Vec tg = Norm(centre[(size_t)(i < m ? i + 1 : i)] - centre[(size_t)(i < m ? i : i - 1)]);
			Vec nrm = Perp(tg);
			if (Dot(nrm, f.up) < 0.0f)
				nrm = nrm * -1.0f;
			const float w = thick * (0.30f + 0.70f * std::sqrt((std::max)(0.0f, std::sin(3.1415927f * t))));
			upper.push_back(centre[(size_t)i] + nrm * (w * 0.55f));
			lower.push_back(centre[(size_t)i] - nrm * (w * 0.45f));
			brim.axis.push_back(centre[(size_t)i]);
			brim.half.push_back((std::max)(w * 0.5f, 0.5f));
		}
		brim.poly = upper;
		for (int i = m; i >= 0; --i)
			brim.poly.push_back(lower[(size_t)i]);
		Colours(brim, hat, outline);
		parts.push_back(brim);
		Paint(parts, out);
	}
}

const char* StyleName(Style style)
{
	switch (style)
	{
	case Style_Party: return "Party hat";
	case Style_Bunny: return "Bunny ears";
	case Style_Witch: return "Witch hat";
	default: return "Santa hat";
	}
}

void Rasterize(const Placement& p, Bitmap& out, Style style)
{
	switch (style)
	{
	case Style_Party: RasterizeParty(p, out); return;
	case Style_Bunny: RasterizeBunny(p, out); return;
	case Style_Witch: RasterizeWitch(p, out); return;
	default: RasterizeSanta(p, out); return;
	}
}

void RasterizeSanta(const Placement& p, Bitmap& out)
{
	// Plain floats and raw pointers throughout: this runs every frame a handle is dragged, in
	// Debug builds too (where a Vec operator or a vector index is a real call). The first
	// version tested every pixel against the whole outline and took ~125 ms there.
	const Shape s = MakeShape(p);
	std::vector<Vec> poly;
	BodyPolygon(s, poly);
	const int polyN = (int)poly.size();
	const Vec* P = poly.data();
	// The fur trim: a band along the brim, a little up the hat, round at the ends.
	const int kFurSegs = 16;
	float fx[kFurSegs + 1], fy[kFurSegs + 1];
	for (int i = 0; i <= kFurSegs; ++i)
	{
		const Vec v = Bez(s.BL, s.brimCtrl, s.BR, (float)i / kFurSegs) + s.up * (s.fur * 0.25f);
		fx[i] = v.x; fy[i] = v.y;
	}
	const float furR = s.fur * 0.5f, furR2 = furR * furR;

	float minX = 1e9f, minY = 1e9f, maxX = -1e9f, maxY = -1e9f;
	auto grow = [&](float x, float y, float r) {
		minX = (std::min)(minX, x - r); maxX = (std::max)(maxX, x + r);
		minY = (std::min)(minY, y - r); maxY = (std::max)(maxY, y + r);
	};
	for (int i = 0; i < polyN; ++i) grow(P[i].x, P[i].y, 0.0f);
	float furMinX = 1e9f, furMinY = 1e9f, furMaxX = -1e9f, furMaxY = -1e9f;
	for (int i = 0; i <= kFurSegs; ++i)
	{
		grow(fx[i], fy[i], furR);
		furMinX = (std::min)(furMinX, fx[i] - furR); furMaxX = (std::max)(furMaxX, fx[i] + furR);
		furMinY = (std::min)(furMinY, fy[i] - furR); furMaxY = (std::max)(furMaxY, fy[i] + furR);
	}
	grow(s.T.x, s.T.y, s.pom);
	out.x0 = (int)std::floor(minX) - 2;
	out.y0 = (int)std::floor(minY) - 2;
	const int W = out.w = (std::max)(1, (std::min)((int)std::ceil(maxX) + 2 - out.x0, 1024));
	const int H = out.h = (std::max)(1, (std::min)((int)std::ceil(maxY) + 2 - out.y0, 1024));
	out.px.assign((size_t)W * H, 0);
	unsigned int* px = out.px.data();
	// 1 body, 2 fur, 3 pompom
	std::vector<unsigned char> partBuf((size_t)W * H, 0);
	unsigned char* part = partBuf.data();

	float cx[kSamples + 1], cy[kSamples + 1], nx[kSamples + 1], ny[kSamples + 1], half[kSamples + 1];
	for (int i = 0; i <= kSamples; ++i)
	{
		const float t = (float)i / kSamples;
		const Vec c = s.Centre(t), n = s.NormalL(t);
		cx[i] = c.x; cy[i] = c.y; nx[i] = n.x; ny[i] = n.y;
		half[i] = (std::max)(s.Half(t), 0.5f);
	}
	const float lightX = -0.70710678f, lightY = -0.70710678f;
	const float pom2 = s.pom * s.pom;
	const float upX = s.up.x, upY = s.up.y;
	std::vector<float> crossBuf((size_t)polyN + 2);
	float* cross = crossBuf.data();
	for (int j = 0; j < H; ++j)
	{
		const float y = (float)(out.y0 + j) + 0.5f;
		// The body's spans on this row (even-odd, pixel centres).
		int nc = 0;
		for (int e = 0, f = polyN - 1; e < polyN; f = e++)
		{
			const float ay = P[e].y, by = P[f].y;
			if ((ay > y) != (by > y))
				cross[nc++] = P[e].x + (P[f].x - P[e].x) * (y - ay) / (by - ay);
		}
		std::sort(cross, cross + nc);
		const bool furRow = y >= furMinY && y <= furMaxY;
		unsigned int* row = px + (size_t)j * W;
		unsigned char* prow = part + (size_t)j * W;
		int span = 0;
		for (int i = 0; i < W; ++i)
		{
			const float x = (float)(out.x0 + i) + 0.5f;
			const float tx = x - s.T.x, ty = y - s.T.y;
			if (tx * tx + ty * ty <= pom2)
			{
				prow[i] = 3;
				row[i] = (tx * lightX + ty * lightY) < -s.pom * 0.35f ? kFurShade : kFur;
				continue;
			}
			if (furRow && x >= furMinX && x <= furMaxX)
			{
				float best = 1e18f, qx = 0.0f, qy = 0.0f;
				for (int f = 0; f < kFurSegs; ++f)
				{
					const float ax = fx[f], ay = fy[f], abx = fx[f + 1] - ax, aby = fy[f + 1] - ay;
					const float l2 = abx * abx + aby * aby;
					float t = l2 > 1e-6f ? ((x - ax) * abx + (y - ay) * aby) / l2 : 0.0f;
					t = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
					const float px_ = ax + abx * t, py_ = ay + aby * t;
					const float d2 = (x - px_) * (x - px_) + (y - py_) * (y - py_);
					if (d2 < best) { best = d2; qx = px_; qy = py_; }
				}
				if (best <= furR2)
				{
					prow[i] = 2;
					row[i] = ((x - qx) * upX + (y - qy) * upY) < -s.fur * 0.18f ? kFurShade : kFur;
					continue;
				}
			}
			while (span < nc && cross[span] <= x)
				++span;
			if ((span & 1) == 0)
				continue;   // outside the body
			prow[i] = 1;
			int nearest = 0;
			float nd = 1e18f;
			for (int t = 0; t <= kSamples; ++t)
			{
				const float dx = x - cx[t], dy = y - cy[t];
				const float dd = dx * dx + dy * dy;
				if (dd < nd) { nd = dd; nearest = t; }
			}
			const float across = ((x - cx[nearest]) * nx[nearest] + (y - cy[nearest]) * ny[nearest]) / half[nearest];
			row[i] = across > 0.45f ? kRedLight : (across < -0.3f ? kRedDark : kRed);
		}
	}
	// The seam where the red meets the fur, and a one-pixel outline around everything.
	for (int j = 0; j < H; ++j)
		for (int i = 0; i < W; ++i)
		{
			const size_t k = (size_t)j * W + i;
			const int n0 = i > 0 ? part[k - 1] : 0, n1 = i + 1 < W ? part[k + 1] : 0;
			const int n2 = j > 0 ? part[k - W] : 0, n3 = j + 1 < H ? part[k + W] : 0;
			if (part[k] == 1)
			{
				if (n0 >= 2 || n1 >= 2 || n2 >= 2 || n3 >= 2)
					px[k] = kRedSeam;
			}
			else if (part[k] == 0)
			{
				const int body = (n0 == 1) + (n1 == 1) + (n2 == 1) + (n3 == 1);
				const int fur = (n0 >= 2) + (n1 >= 2) + (n2 >= 2) + (n3 >= 2);
				if (body || fur)
					px[k] = body >= fur ? kOutline : kOutlineFur;
			}
		}
}

void Outline(const Placement& p, std::vector<Vec>& out)
{
	// Every third point: it is drawn a few pixels big.
	std::vector<Vec> all;
	BodyPolygon(MakeShape(p), all);
	out.clear();
	for (size_t i = 0; i < all.size(); i += 3)
		out.push_back(all[i]);
}

Placement Moved(const Placement& p, Vec by)
{
	Placement r = p;
	r.brimL = r.brimL + by; r.brimR = r.brimR + by; r.curve = r.curve + by; r.tip = r.tip + by;
	return r;
}

Placement Rotated(const Placement& p, Vec around, float radians)
{
	const float c = std::cos(radians), s = std::sin(radians);
	Placement r;
	r.brimL = around + Rot(p.brimL - around, c, s);
	r.brimR = around + Rot(p.brimR - around, c, s);
	r.curve = around + Rot(p.curve - around, c, s);
	r.tip = around + Rot(p.tip - around, c, s);
	return r;
}

Placement Scaled(const Placement& p, Vec around, float factor)
{
	Placement r;
	r.brimL = around + (p.brimL - around) * factor;
	r.brimR = around + (p.brimR - around) * factor;
	r.curve = around + (p.curve - around) * factor;
	r.tip = around + (p.tip - around) * factor;
	return r;
}

Placement OnHead(float faceX, float faceY, float topY)
{
	if (topY <= kNoTop + 1.0f)
		topY = faceY - 62.0f;
	const float headH = (std::max)(30.0f, faceY - topY);
	// The sprites face left: the back of the head is to the right of the glasses.
	const float cx = faceX + headH * 0.15f;
	const float brimY = topY + headH * 0.42f;
	const float W = (std::max)(56.0f, (std::min)(110.0f, headH * 1.45f));
	Placement p;
	p.brimL = Vec(cx - W * 0.5f, brimY);
	p.brimR = Vec(cx + W * 0.5f, brimY + W * 0.04f);
	p.curve = Vec(cx, brimY + W * 0.08f);
	p.tip = Vec(cx + W * 0.62f, brimY - W * 0.62f);
	return p;
}
}
