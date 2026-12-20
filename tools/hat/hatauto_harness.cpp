// Measures src/Overlay/Window/HatEditor/HatAuto (automatic hat placement) outside the game, on the
// editor's own sprite cache (BBCF_IM\cache\hat_<tag>.bin) and hand placements (HatPlacements\<tag>.txt).
// The cache is written by the editor the first time it shows a character. Copy the files somewhere
// else first (never run it on the game's own HatPlacements while the editor is open).
//
// Build (x86 Native Tools prompt, or call vcvars32.bat first), from the repository root:
//   cl /nologo /O2 /EHsc /std:c++17 /DBBCF_DEV_TOOLS /D_CRT_SECURE_NO_WARNINGS /Fe:hatauto_harness.exe
//      tools\hat\hatauto_harness.cpp src\Overlay\Window\HatEditor\HatAuto.cpp src\Overlay\Window\HatEditor\HatRaster.cpp
//   (add /DHATAUTO_PROFILE for CPU seconds per search stage)
//
//   hatauto_harness sheet   <cache.bin> <list.txt> <out.ppm> [cols] [cell] [frameW]   eval sheet with the real hats (labels:
//                                                                              tools/hat/sheet_labels.py); frameW: one scale for all cells
//   hatauto_harness measure <cache.bin> <labels.txt> <rows.csv>   the learner's measures of every reviewed hat (+ the fitted
//                                                                              model, printed as the prior LearnAndPlace falls back to)
//   hatauto_harness learn   <cache.bin> <labels.txt> <out.txt> [holdout <fold> <folds> [learnonly] [keep <n>]]   Learn & re-place; holdout: one fold of the
//                                                                              animations hidden, plain Propagate and Learn both place them
//   labels.txt lines: sprite hand|good|bad|hidden|adj|badadj x8, or "sprite body" (marked a different body) (bad: a hat the reviewer marked wrong; adj: a hat
//                                                                              adjusted by hand, badadj: the automatic hat it replaced)
//   hatauto_harness adjsim  <cache.bin> <labels.txt> <fold> <folds> [A,B,C] [okTol] [adjTol]   the review grid's adjustments
//                                                                              simulated on held-out animations (see the code)
//
//   hatauto_harness loo   <cache.bin> <placements.txt> [out.txt]       each hand placement predicted from all the others
//   hatauto_harness keys  <cache.bin> <placements.txt> <k1,k2,...> [out.txt]  the listed keyframes predict the other hand placements
//   hatauto_harness all   <cache.bin> <placements.txt> <k1,...|*> [out.txt]   every sprite (* = every hand placement as a keyframe),
//                                                                              plus how many keyframes RecommendKeyframes asks for
//   hatauto_harness pairs <cache.bin> <placements.txt>                 each hand placement alone predicting each other: error vs head similarity
//   hatauto_harness grow  <cache.bin> <placements.txt> <k1,...> [batch] [rounds]   the keyframe workflow simulated: propagate, add the
//                                                                              recommended keyframes (auto hats standing in), repeat
//
// Errors are pixels per point (brim left, brim right, brim middle, tip) and the brim's angle in degrees.
// out.txt lines: sprite auto brimL.x brimL.y brimR.x brimR.y curve.x curve.y tip.x tip.y score confidence keyframe angle scale mirrored cluster
#ifndef BBCF_DEV_TOOLS
#define BBCF_DEV_TOOLS
#endif
#include "../../src/Overlay/Window/HatEditor/HatAuto.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <sstream>
#include <string>
#include <vector>

int HatSprites::Character::Find(const std::string& name) const
{
	for (size_t i = 0; i < sprites.size(); ++i)
		if (sprites[i].name == name)
			return (int)i;
	return -1;
}

static unsigned int U32(const unsigned char* p) { unsigned int v; memcpy(&v, p, 4); return v; }
static float F32(const unsigned char* p) { float v; memcpy(&v, p, 4); return v; }

static bool ReadCache(const char* path, HatSprites::Character& c)
{
	FILE* f = fopen(path, "rb");
	if (!f)
		return false;
	fseek(f, 0, SEEK_END);
	const long size = ftell(f);
	fseek(f, 0, SEEK_SET);
	std::vector<unsigned char> d((size_t)size);
	if (fread(d.data(), 1, d.size(), f) != d.size())
		return false;
	fclose(f);
	const unsigned char* p = d.data();
	const unsigned int count = U32(p + 16);
	p += 20;
	memcpy(c.palette, p, 1024);
	p += 1024;
	c.sprites.resize(count);
	for (unsigned int i = 0; i < count; ++i)
	{
		HatSprites::Sprite& s = c.sprites[i];
		const unsigned int nameLen = *p++;
		s.name.assign((const char*)p, nameLen);
		p += nameLen;
		s.w = (int)U32(p); s.h = (int)U32(p + 4); s.originX = (int)U32(p + 8); s.originY = (int)U32(p + 12);
		s.hasHead = p[16] != 0;
		s.headX = F32(p + 17); s.headTop = F32(p + 21);
		const unsigned int rleSize = U32(p + 25);
		p += 29;
		s.rle.assign(p, p + rleSize);
		p += rleSize;
		const size_t us = s.name.find('_');
		s.group = us == std::string::npos ? s.name : s.name.substr(0, us);
	}
	return true;
}

static std::map<std::string, Hat::Placement> ReadPlacements(const char* path)
{
	std::map<std::string, Hat::Placement> out;
	FILE* f = fopen(path, "rb");
	if (!f)
		return out;
	char line[512];
	while (fgets(line, sizeof(line), f))
	{
		char name[64], status[16];
		Hat::Placement p;
		if (sscanf(line, "%63s %15s %f %f %f %f %f %f %f %f", name, status, &p.brimL.x, &p.brimL.y, &p.brimR.x, &p.brimR.y,
			&p.curve.x, &p.curve.y, &p.tip.x, &p.tip.y) == 10 && !strcmp(status, "done"))
			out[name] = p;
	}
	fclose(f);
	return out;
}

static float Dist(Hat::Vec a, Hat::Vec b) { return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y)); }
static float BrimAngle(const Hat::Placement& p) { return std::atan2(p.brimR.y - p.brimL.y, p.brimR.x - p.brimL.x) * 180.0f / 3.14159265f; }

struct Err { float e[4]; float angle; };
static Err Compare(const Hat::Placement& a, const Hat::Placement& b)
{
	Err r;
	r.e[0] = Dist(a.brimL, b.brimL); r.e[1] = Dist(a.brimR, b.brimR); r.e[2] = Dist(a.curve, b.curve); r.e[3] = Dist(a.tip, b.tip);
	float d = std::fabs(BrimAngle(a) - BrimAngle(b));
	r.angle = (std::min)(d, 360.0f - d);
	return r;
}

static void Report(const char* title, const std::vector<Err>& errs)
{
	float mean[5] = {}, mx[5] = {};
	for (const Err& e : errs)
	{
		for (int k = 0; k < 4; ++k) { mean[k] += e.e[k]; mx[k] = (std::max)(mx[k], e.e[k]); }
		mean[4] += e.angle; mx[4] = (std::max)(mx[4], e.angle);
	}
	const float n = errs.empty() ? 1.0f : (float)errs.size();
	printf("%s (%d): mean L %.2f R %.2f mid %.2f tip %.2f angle %.2f | max L %.1f R %.1f mid %.1f tip %.1f angle %.1f\n", title, (int)errs.size(),
		mean[0] / n, mean[1] / n, mean[2] / n, mean[3] / n, mean[4] / n, mx[0], mx[1], mx[2], mx[3], mx[4]);
}

// An eval sheet: one cell per line of `list` ("sprite x8 [anything]"), the head big enough to
// judge (three brim widths across, as the editor's review grid shows it) with the real hat
// (Hat::Rasterize, the pixels the game draws) over it at 85 %. Written as a binary PPM; the
// labels are drawn afterwards from the same list (tools/hat/sheet_labels.py).
static void Sheet(const HatSprites::Character& c, const char* listPath, const char* outPath, int cols, int cell, float frameW)
{
	std::vector<std::pair<std::string, Hat::Placement>> items;
	FILE* f = fopen(listPath, "rb");
	if (!f)
		return;
	char line[1024];
	while (fgets(line, sizeof(line), f))
	{
		char name[64];
		Hat::Placement p;
		if (sscanf(line, "%63s %f %f %f %f %f %f %f %f", name, &p.brimL.x, &p.brimL.y, &p.brimR.x, &p.brimR.y, &p.curve.x, &p.curve.y, &p.tip.x, &p.tip.y) == 9)
			items.push_back({ name, p });
	}
	fclose(f);
	const int rows = ((int)items.size() + cols - 1) / cols;
	const int W = cols * cell, H = (std::max)(1, rows) * cell;
	std::vector<unsigned char> img((size_t)W * H * 3, 0);
	for (size_t n = 0; n < items.size(); ++n)
	{
		const int si = c.Find(items[n].first);
		const int ox = (int)(n % cols) * cell, oy = (int)(n / cols) * cell;
		const Hat::Placement& p = items[n].second;
		const Hat::Vec centre = (p.brimL + p.brimR) * 0.5f, dv = p.brimR - p.brimL;
		const float bw = frameW > 0.0f ? frameW : (std::max)(12.0f, std::sqrt(dv.x * dv.x + dv.y * dv.y));   // frameW: one scale for all (sizes compare)
		const float scale = (cell - 4) / (bw * 3.2f);
		std::vector<unsigned char> idx;
		const HatSprites::Sprite* s = si >= 0 ? &c.sprites[si] : nullptr;
		if (s)
		{
			idx.assign((size_t)s->w * s->h, 0);
			size_t pos = 0;
			for (size_t i = 0; i + 1 < s->rle.size() && pos < idx.size(); i += 2)
			{
				const size_t end = (std::min)(idx.size(), pos + s->rle[i + 1]);
				memset(idx.data() + pos, s->rle[i], end - pos);
				pos = end;
			}
		}
		Hat::Bitmap hb;
		const char* style = getenv("HAT_STYLE");   // 0..4 = Hat::Style (default: the Santa hat)
		Hat::Rasterize(p, hb, style ? (Hat::Style)atoi(style) : Hat::Style_Santa);
		for (int y = 2; y < cell - 2; ++y)
			for (int x = 2; x < cell - 2; ++x)
			{
				const float sx = centre.x + (x - cell * 0.5f) / scale, sy = centre.y - bw * 0.25f + (y - cell * 0.5f) / scale;
				float r = ((x / 8 + y / 8) & 1) ? 52.0f : 44.0f, g = r + 2.0f, b = r + 9.0f;
				if (s)
				{
					const int px = (int)std::floor(sx) + s->originX, py = (int)std::floor(sy) + s->originY;
					if (px >= 0 && py >= 0 && px < s->w && py < s->h && idx[(size_t)py * s->w + px])
					{
						const unsigned int argb = c.palette[idx[(size_t)py * s->w + px]];
						r = (float)((argb >> 16) & 0xFF); g = (float)((argb >> 8) & 0xFF); b = (float)(argb & 0xFF);
					}
				}
				const unsigned int hc = hb.At((int)std::floor(sx), (int)std::floor(sy));
				if (hc)
				{
					const float a = 0.85f;
					r = r * (1 - a) + (hc & 0xFF) * a; g = g * (1 - a) + ((hc >> 8) & 0xFF) * a; b = b * (1 - a) + ((hc >> 16) & 0xFF) * a;
				}
				unsigned char* d = &img[((size_t)(oy + y) * W + ox + x) * 3];
				d[0] = (unsigned char)r; d[1] = (unsigned char)g; d[2] = (unsigned char)b;
			}
	}
	FILE* o = fopen(outPath, "wb");
	if (!o)
		return;
	fprintf(o, "P6\n%d %d\n255\n", W, H);
	fwrite(img.data(), 1, img.size(), o);
	fclose(o);
	printf("sheet: %d cells -> %s\n", (int)items.size(), outPath);
}

int main(int argc, char** argv)
{
	if (argc < 4)
	{
		fprintf(stderr, "usage: see the top of hatauto_harness.cpp\n");
		return 1;
	}
	const std::string mode = argv[1];
	HatSprites::Character c;
	if (!ReadCache(argv[2], c))
	{
		fprintf(stderr, "cannot read %s\n", argv[2]);
		return 1;
	}
	if (mode == "sheet")
	{
		Sheet(c, argv[3], argv[4], argc > 5 ? atoi(argv[5]) : 8, argc > 6 ? atoi(argv[6]) : 200, argc > 7 ? (float)atof(argv[7]) : 0.0f);
		return 0;
	}
	if (mode == "learn" || mode == "measure" || mode == "adjsim")
	{
		// learn   <cache> <labels.txt> <out.txt> [rows.csv]: LearnAndPlace from the labels, every sprite's hat
		// measure <cache> <labels.txt> <rows.csv>: the model's measures of every label (for fitting offline)
		// labels.txt lines: sprite good|bad|hidden x8 (bad: a hat the reviewer marked wrong)
		std::vector<HatAuto::Label> labels;
		std::vector<int> skip;
		std::vector<std::string> names;
		std::vector<unsigned char> body(c.sprites.size(), 0);   // "<sprite> body": marked a different body
		FILE* f = fopen(argv[3], "rb");
		char line[512];
		while (f && fgets(line, sizeof(line), f))
		{
			char name[64], kind[16];
			Hat::Placement p;
			const int n = sscanf(line, "%63s %15s %f %f %f %f %f %f %f %f", name, kind, &p.brimL.x, &p.brimL.y, &p.brimR.x, &p.brimR.y,
				&p.curve.x, &p.curve.y, &p.tip.x, &p.tip.y);
			const int si = c.Find(name);
			if (n < 2 || si < 0)
				continue;
			if (!strcmp(kind, "hidden")) { skip.push_back(si); continue; }
			if (!strcmp(kind, "body")) { body[si] = 1; continue; }
			if (n < 10) continue;
			HatAuto::Label lb;
			lb.sprite = si;
			lb.p = p;
			lb.good = !strcmp(kind, "good") || !strcmp(kind, "hand") || !strcmp(kind, "adj");
			lb.hand = !strcmp(kind, "hand") || !strcmp(kind, "adj");
			lb.adjusted = !strcmp(kind, "adj") || !strcmp(kind, "badadj");
			labels.push_back(lb);
		}
		if (f) fclose(f);
		printf("%d labels (%d hidden)\n", (int)labels.size(), (int)skip.size());
		const auto t1 = std::chrono::steady_clock::now();
		if (argc > 6 && !strcmp(argv[5], "holdout"))
		{
			// learn <cache> <labels> <out.txt> holdout <fold> [folds]: the good labels of one fold of the
			// animations are hidden (and their bad ones dropped); both the plain Propagate (the other good
			// labels as keyframes) and LearnAndPlace place them; out.txt gets both next to the truth.
			const int fold = atoi(argv[6]), folds = argc > 7 ? atoi(argv[7]) : 5;
			// optional after the folds: "learnonly" (no plain Propagate: its columns are then empty) and
			// "keep <n>": n good hats of each held-out animation stay in as keyframes (evenly spread over
			// its frames, the way someone would place a few per animation), the rest is predicted.
			bool learnOnly = false;
			int keep = 0;
			for (int a = 8; a < argc; ++a)
			{
				if (!strcmp(argv[a], "learnonly")) learnOnly = true;
				else if (!strcmp(argv[a], "keep") && a + 1 < argc) keep = atoi(argv[++a]);
			}
			std::vector<HatAuto::Label> train, test;
			std::map<std::string, std::vector<int>> heldGood;   // held-out animation -> its good labels (label indices)
			for (size_t li = 0; li < labels.size(); ++li)
			{
				const HatAuto::Label& lb = labels[li];
				const std::string& g = c.sprites[lb.sprite].group;
				unsigned int h = 2166136261u;
				for (char ch : g) h = (h ^ (unsigned char)ch) * 16777619u;
				if ((int)(h % folds) != fold)
					train.push_back(lb);
				else if (lb.good)
					heldGood[g].push_back((int)li);
			}
			for (auto& kv : heldGood)
			{
				std::vector<int>& v = kv.second;
				std::sort(v.begin(), v.end(), [&](int a, int b) { return labels[a].sprite < labels[b].sprite; });
				std::vector<char> kept(v.size(), 0);
				const int k = (std::min)(keep, (int)v.size() - 1);   // (at least one left to predict)
				for (int i = 0; i < k; ++i)
					kept[(size_t)((i + 0.5) * v.size() / k)] = 1;
				for (size_t i = 0; i < v.size(); ++i)
					(kept[i] ? train : test).push_back(labels[v[i]]);
			}
			std::vector<HatAuto::Key> keys;
			for (const HatAuto::Label& lb : train)
				if (lb.good) keys.push_back({ lb.sprite, lb.p });
			std::vector<HatAuto::Guess> plain(c.sprites.size()), learned;
			if (!learnOnly)
				HatAuto::Propagate(c, keys, plain);
			HatAuto::LearnReport rep;
			HatAuto::LearnAndPlace(c, train, skip, learned, nullptr, 0, &rep, &body);
			FILE* o = fopen(argv[4], "wb");
			int n = 0;
			for (const HatAuto::Label& lb : test)
			{
				if (!lb.good) continue;
				const HatAuto::Guess& a = plain[lb.sprite];
				const HatAuto::Guess& b = learned[lb.sprite];
				auto put = [&](const Hat::Placement& p) { fprintf(o, " %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f", p.brimL.x, p.brimL.y, p.brimR.x, p.brimR.y, p.curve.x, p.curve.y, p.tip.x, p.tip.y); };
				fprintf(o, "%s %d", c.sprites[lb.sprite].name.c_str(), lb.hand ? 1 : 0);
				put(lb.p); put(a.p); put(b.p);
				fprintf(o, " %.3f %.3f %.3f %d %d\n", a.confidence, b.confidence, b.score, a.found ? 1 : 0, b.found ? 1 : 0);
				++n;
			}
			fclose(o);
			printf("holdout fold %d/%d: %d keys, %d test hats, learn cv AUC %.3f, %.1f s\n", fold, folds, (int)keys.size(), n, rep.cvAuc,
				std::chrono::duration<double>(std::chrono::steady_clock::now() - t1).count());
			return 0;
		}
		if (mode == "adjsim")
		{
			// adjsim <cache> <labels> <fold> <folds> [variants] [okTol] [adjTol]: the review grid's
			// adjustments simulated. One fold of the animations is hidden (its good labels are the
			// truth); Learn & re-place places it; half of its sprites are "reviewed" (every other one
			// in each animation): a hat within okTol px (mean of the four points) is accepted as it
			// is, one off by more but within adjTol (times the brim width) is either marked wrong
			// (A, the grid before) or adjusted to the truth (B: the hand hat plus the guess as an
			// adjusted negative; C: the hand hat alone; D: as B, the negative kept out of the model's
			// fit), one further off is marked wrong. Then Learn again and measure the other half.
			const int fold = atoi(argv[4]), folds = atoi(argv[5]);
			const std::string variants = argc > 6 ? argv[6] : "A,B,C";
			const float okTol = argc > 7 ? (float)atof(argv[7]) : 3.0f, adjTol = argc > 8 ? (float)atof(argv[8]) : 0.35f;
			std::vector<HatAuto::Label> train, test;
			for (const HatAuto::Label& lb : labels)
			{
				const std::string& g = c.sprites[lb.sprite].group;
				unsigned int h = 2166136261u;
				for (char ch : g) h = (h ^ (unsigned char)ch) * 16777619u;
				if ((int)(h % folds) != fold) train.push_back(lb);
				else if (lb.good) test.push_back(lb);
			}
			std::sort(test.begin(), test.end(), [](const HatAuto::Label& a, const HatAuto::Label& b) { return a.sprite < b.sprite; });
			auto meanErr = [](const Hat::Placement& a, const Hat::Placement& b) {
				const Err e = Compare(a, b);
				return (e.e[0] + e.e[1] + e.e[2] + e.e[3]) * 0.25f;
			};
			auto width = [](const Hat::Placement& p) { return Dist(p.brimL, p.brimR); };
			std::vector<char> reviewed(test.size(), 0);
			for (size_t i = 0; i < test.size(); ++i)
				reviewed[i] = (char)(i == 0 || c.sprites[test[i].sprite].group != c.sprites[test[i - 1].sprite].group ? 1 : !reviewed[i - 1]);
			std::vector<HatAuto::Guess> g1;
			HatAuto::LearnReport r1;
			HatAuto::LearnAndPlace(c, train, skip, g1, nullptr, 0, &r1, &body);
			auto score = [&](const char* name, const std::vector<HatAuto::Guess>& g) {
				int n = 0, found = 0, ok = 0, near = 0;
				double sum = 0.0;
				std::vector<float> errs;
				for (size_t i = 0; i < test.size(); ++i)
				{
					if (reviewed[i]) continue;
					++n;
					const HatAuto::Guess& gg = g[test[i].sprite];
					if (!gg.found) continue;
					++found;
					const float e = meanErr(gg.p, test[i].p);
					errs.push_back(e);
					sum += (std::min)(e, 60.0f);
					if (e <= okTol) ++ok;
					if (e <= adjTol * width(test[i].p)) ++near;
				}
				std::sort(errs.begin(), errs.end());
				printf("  %-28s eval %d: placed %d, within %.0f px %d (%.1f%%), within adjust reach %d (%.1f%%), median err %.2f, mean (cap 60) %.2f\n", name, n, found,
					okTol, ok, 100.0 * ok / (std::max)(1, n), near, 100.0 * near / (std::max)(1, n), errs.empty() ? 0.0f : errs[errs.size() / 2], found ? sum / found : 0.0);
				fflush(stdout);
			};
			printf("adjsim fold %d/%d: %d train labels, %d truth hats (%d reviewed), round 1 cv AUC %.3f\n", fold, folds, (int)train.size(), (int)test.size(),
				(int)std::count(reviewed.begin(), reviewed.end(), 1), r1.cvAuc);
			score("round 1", g1);
			int acc = 0, adj = 0, far = 0;
			for (size_t i = 0; i < test.size(); ++i)
			{
				if (!reviewed[i] || !g1[test[i].sprite].found) continue;
				const float e = meanErr(g1[test[i].sprite].p, test[i].p);
				if (e <= okTol) ++acc; else if (e <= adjTol * width(test[i].p)) ++adj; else ++far;
			}
			printf("  reviewed: %d accepted, %d to adjust, %d marked wrong\n", acc, adj, far);
			std::stringstream vs(variants);
			std::string v;
			while (std::getline(vs, v, ','))
			{
				std::vector<HatAuto::Label> t2 = train;
				for (size_t i = 0; i < test.size(); ++i)
				{
					const HatAuto::Guess& gg = g1[test[i].sprite];
					if (!reviewed[i] || !gg.found) continue;
					HatAuto::Label lb;
					lb.sprite = test[i].sprite;
					const float e = meanErr(gg.p, test[i].p);
					if (e <= okTol) { lb.p = gg.p; lb.good = true; t2.push_back(lb); continue; }
					if (e > adjTol * width(test[i].p) || v == "A") { lb.p = gg.p; t2.push_back(lb); continue; }
					HatAuto::Label hand = lb;
					hand.p = test[i].p; hand.good = hand.hand = hand.adjusted = true;
					t2.push_back(hand);
					if (v != "C") { lb.p = gg.p; lb.adjusted = true; t2.push_back(lb); }
				}
				HatAuto::g_learnOptions.adjustedNegatives = v != "D";   // D: B with the adjusted guesses kept out of the fit
				std::vector<HatAuto::Guess> g2;
				HatAuto::LearnReport r2;
				HatAuto::LearnAndPlace(c, t2, skip, g2, nullptr, 0, &r2, &body);
				char name[64];
				sprintf(name, "round 2 %s (AUC %.3f)", v.c_str(), r2.cvAuc);
				score(name, g2);
			}
			return 0;
		}
		if (mode == "measure")
		{
			HatAuto::Learner* l = HatAuto::NewLearner(c, labels);
			std::vector<int> all;
			for (size_t i = 0; i < labels.size(); ++i) all.push_back((int)i);
			const HatAuto::Model& m = HatAuto::Fit(*l, all);
			printf("measured in %.1f s; size ref %.1f tilt ref %.1f deg\n", std::chrono::duration<double>(std::chrono::steady_clock::now() - t1).count(),
				m.sizeRef, m.tiltRef * 57.2958f);
			printf("prior: mean"); for (int k = 0; k < HatAuto::kFeatures; ++k) printf(" %.4ff,", m.mean[k]);
			printf("\nprior: scale"); for (int k = 0; k < HatAuto::kFeatures; ++k) printf(" %.4ff,", m.scale[k]);
			printf("\nprior: w"); for (int k = 0; k < HatAuto::kFeatures; ++k) printf(" %.4ff,", m.w[k]);
			printf("\nprior: bias %.4ff\n", m.bias);
			FILE* o = fopen(argv[4], "wb");
			fprintf(o, "sprite,group,good,hand,match,sizelog,sizeabs,tilt,hasnb,nbdist,nbsize,facell,topll,clearunder,cleartop,keyscale\n");
			for (size_t i = 0; i < labels.size(); ++i)
			{
				float fv[HatAuto::kFeatures];
				// the rows the learner measured
				HatAuto::Features(*l, labels[i].sprite, labels[i].p, fv);
				fprintf(o, "%s,%s,%d,%d", c.sprites[labels[i].sprite].name.c_str(), c.sprites[labels[i].sprite].group.c_str(), labels[i].good ? 1 : 0, labels[i].hand ? 1 : 0);
				for (int k = 0; k < HatAuto::kFeatures; ++k) fprintf(o, ",%.4f", fv[k]);
				fprintf(o, "\n");
			}
			fclose(o);
			HatAuto::DeleteLearner(l);
			return 0;
		}
		std::vector<HatAuto::Guess> out;
		HatAuto::LearnReport rep;
		HatAuto::LearnAndPlace(c, labels, skip, out, nullptr, 0, &rep, &body);
		printf("learn: %d keys, %d good %d bad, cv AUC %.3f, %d placed (%d candidates avoided as marked wrong), mean confidence %.3f, %.1f s\n",
			rep.keys, rep.positives, rep.negatives, rep.cvAuc, rep.placed, rep.avoided, rep.meanConfidence, rep.ms / 1000.0);
		FILE* o = fopen(argv[4], "wb");
		for (size_t i = 0; i < c.sprites.size(); ++i)
		{
			const HatAuto::Guess& g = out[i];
			if (!g.found) { fprintf(o, "%s none\n", c.sprites[i].name.c_str()); continue; }
			fprintf(o, "%s auto %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.3f %.3f %s %.2f %.3f %d %d\n", c.sprites[i].name.c_str(),
				g.p.brimL.x, g.p.brimL.y, g.p.brimR.x, g.p.brimR.y, g.p.curve.x, g.p.curve.y, g.p.tip.x, g.p.tip.y, g.score, g.confidence,
				g.from >= 0 ? c.sprites[g.from].name.c_str() : "-", g.pose.angle * 57.2958f, g.pose.scale, g.pose.mirror ? 1 : 0, g.cluster);
		}
		fclose(o);
		return 0;
	}
	const std::map<std::string, Hat::Placement> gt = ReadPlacements(argv[3]);
	printf("%d sprites, %d hand placements\n", (int)c.sprites.size(), (int)gt.size());
	auto keysFrom = [&](const std::string& list) {
		std::vector<HatAuto::Key> keys;
		std::stringstream ss(list);
		std::string n;
		while (std::getline(ss, n, ','))
		{
			if (n == "*")
			{
				for (const auto& kv : gt)
					keys.push_back({ c.Find(kv.first), kv.second });
				continue;
			}
			auto it = gt.find(n);
			if (it == gt.end() || c.Find(n) < 0)
				fprintf(stderr, "no keyframe %s\n", n.c_str());
			else
				keys.push_back({ c.Find(n), it->second });
		}
		return keys;
	};
	const auto t0 = std::chrono::steady_clock::now();
	if (mode == "loo")
	{
		std::vector<Err> errs;
		FILE* f = argc > 4 ? fopen(argv[4], "wb") : nullptr;
		for (const auto& kv : gt)
		{
			std::vector<HatAuto::Key> keys;
			for (const auto& o : gt)
				if (o.first != kv.first)
					keys.push_back({ c.Find(o.first), o.second });
			// Only the one sprite: a character with that sprite alone.
			HatSprites::Character one;
			memcpy(one.palette, c.palette, sizeof(c.palette));
			std::vector<HatAuto::Key> k2;
			for (const HatAuto::Key& k : keys)
			{
				one.sprites.push_back(c.sprites[k.sprite]);
				k2.push_back({ (int)one.sprites.size() - 1, k.p });
			}
			one.sprites.push_back(c.sprites[c.Find(kv.first)]);
			std::vector<HatAuto::Guess> out;
			HatAuto::Propagate(one, k2, out);
			const HatAuto::Guess& g = out.back();
			const Err e = Compare(g.p, kv.second);
			errs.push_back(e);
			printf("%s <- %s score %.3f conf %.2f angle %.1f scale %.2f%s | L %.1f R %.1f mid %.1f tip %.1f angle %.1f\n", kv.first.c_str(),
				g.key >= 0 ? c.sprites[keys[g.key].sprite].name.c_str() : "-", g.score, g.confidence, g.pose.angle * 57.2958f, g.pose.scale,
				g.pose.mirror ? " mirrored" : "", e.e[0], e.e[1], e.e[2], e.e[3], e.angle);
			if (f)
				fprintf(f, "%s auto %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.3f %.3f %s %.2f %.3f %d %d\n", kv.first.c_str(),
					g.p.brimL.x, g.p.brimL.y, g.p.brimR.x, g.p.brimR.y, g.p.curve.x, g.p.curve.y, g.p.tip.x, g.p.tip.y, g.score, g.confidence,
					g.key >= 0 ? c.sprites[keys[g.key].sprite].name.c_str() : "-", g.pose.angle * 57.2958f, g.pose.scale, g.pose.mirror ? 1 : 0, g.cluster);
		}
		if (f)
			fclose(f);
		Report("leave-one-out", errs);
	}
	else if (mode == "grow")
	{
		// Simulates the keyframe workflow: propagate, take the recommended keyframes (their
		// automatic hats standing in for hand-placed ones), propagate again. Prints how many
		// sprites are sure (score >= 0.70: a keyframe's own head drawing) per number of keyframes.
		std::vector<HatAuto::Key> keys = keysFrom(argv[4]);
		const int batch = argc > 5 ? atoi(argv[5]) : 25;
		const int rounds = argc > 6 ? atoi(argv[6]) : 8;
		for (int r = 0; r <= rounds; ++r)
		{
			const auto t1 = std::chrono::steady_clock::now();
			std::vector<HatAuto::Guess> out;
			HatAuto::Propagate(c, keys, out);
			const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t1).count();
			int sure = 0, mid = 0, weak = 0, none = 0;
			for (const HatAuto::Guess& g : out)
			{
				if (!g.found || g.score < 0.30f) ++none;
				else if (g.score >= 0.70f) ++sure;
				else if (g.score >= 0.55f) ++mid;
				else ++weak;
			}
			std::vector<HatAuto::Guess> copy = out;
			const std::vector<int> rec = HatAuto::RecommendKeyframes(c, keys, copy);
			printf("keys %3d: sure %4d (%.0f%%)  0.55-0.70 %4d  weak %4d  no head? %4d  | %d groups left | %.1f s\n", (int)keys.size(), sure,
				100.0 * sure / c.sprites.size(), mid, weak, none, (int)rec.size(), secs);
			fflush(stdout);
			for (int k = 0; k < batch && k < (int)rec.size(); ++k)
				keys.push_back({ rec[k], out[rec[k]].p });
		}
	}
	else if (mode == "pairs")
	{
		// Every hand placement as the only keyframe for every other: error vs head similarity.
		HatSprites::Character sub;
		memcpy(sub.palette, c.palette, sizeof(c.palette));
		std::vector<Hat::Placement> ps;
		for (const auto& kv : gt) { sub.sprites.push_back(c.sprites[c.Find(kv.first)]); ps.push_back(kv.second); }
		const int n = (int)sub.sprites.size();
		for (int i = 0; i < n; ++i)
		{
			std::vector<HatAuto::Guess> out;
			HatAuto::Propagate(sub, { { i, ps[i] } }, out);
			for (int j = 0; j < n; ++j)
			{
				if (j == i) continue;
				const Err e = Compare(out[j].p, ps[j]);
				printf("pair %s %s sim %.3f score %.3f brim %.2f mid %.2f tip %.2f angle %.2f\n", sub.sprites[i].name.c_str(), sub.sprites[j].name.c_str(),
					HatAuto::HeadSimilarity(sub, i, ps[i], j, ps[j]), out[j].score, (std::max)(e.e[0], e.e[1]), e.e[2], e.e[3], e.angle);
			}
		}
	}
	else if (mode == "keys" || mode == "all")
	{
		const std::vector<HatAuto::Key> keys = keysFrom(argv[4]);
		HatSprites::Character sub;
		memcpy(sub.palette, c.palette, sizeof(c.palette));
		std::vector<HatAuto::Key> k2;
		std::vector<int> map;
		if (mode == "keys")
		{
			// The keyframes and the hand-placed sprites only.
			std::vector<int> want;
			for (const HatAuto::Key& k : keys) want.push_back(k.sprite);
			for (const auto& kv : gt) want.push_back(c.Find(kv.first));
			std::sort(want.begin(), want.end());
			want.erase(std::unique(want.begin(), want.end()), want.end());
			for (int i : want) { map.push_back(i); sub.sprites.push_back(c.sprites[i]); }
			for (const HatAuto::Key& k : keys)
				k2.push_back({ (int)(std::find(want.begin(), want.end(), k.sprite) - want.begin()), k.p });
		}
		else
		{
			sub = c;
			k2 = keys;
			for (size_t i = 0; i < c.sprites.size(); ++i) map.push_back((int)i);
		}
		std::vector<HatAuto::Guess> out;
		HatAuto::Progress prog;
		HatAuto::Propagate(sub, k2, out, &prog);
		std::vector<Err> errs;
		for (size_t i = 0; i < sub.sprites.size(); ++i)
		{
			const std::string& n = sub.sprites[i].name;
			auto it = gt.find(n);
			bool isKey = false;
			for (const HatAuto::Key& k : k2) isKey |= k.sprite == (int)i;
			if (it == gt.end() || isKey || !out[i].found)
				continue;
			const Err e = Compare(out[i].p, it->second);
			errs.push_back(e);
			if (mode == "keys")
				printf("%s <- %s score %.3f conf %.2f angle %.1f scale %.2f%s | L %.1f R %.1f mid %.1f tip %.1f angle %.1f\n", n.c_str(),
					sub.sprites[k2[out[i].key].sprite].name.c_str(), out[i].score, out[i].confidence, out[i].pose.angle * 57.2958f, out[i].pose.scale,
					out[i].pose.mirror ? " mirrored" : "", e.e[0], e.e[1], e.e[2], e.e[3], e.angle);
		}
		Report(("keyframes " + std::string(argv[4])).c_str(), errs);
		if (mode == "all")
			for (float thr : { 0.50f, 0.55f, 0.60f, 0.65f, 0.70f })
			{
				std::vector<HatAuto::Guess> copy = out;
				const std::vector<int> rec = HatAuto::RecommendKeyframes(sub, k2, copy, thr);
				int noHead = 0;
				for (const HatAuto::Guess& g : copy) noHead += g.cluster < 0;
				printf("threshold %.2f: %d more keyframes recommended, %d sprites left out as probably no head\n", thr, (int)rec.size(), noHead);
				if (thr == 0.60f)
				{
					out = copy;
					printf("recommended:");
					for (size_t r = 0; r < rec.size() && r < 40; ++r) printf(" %s", sub.sprites[rec[r]].name.c_str());
					printf("\n");
				}
			}
		if (argc > 5)
		{
			FILE* f = fopen(argv[5], "wb");
			for (size_t i = 0; i < sub.sprites.size(); ++i)
			{
				const HatAuto::Guess& g = out[i];
				if (!g.found)
				{
					fprintf(f, "%s none\n", sub.sprites[i].name.c_str());
					continue;
				}
				fprintf(f, "%s auto %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.3f %.3f %s %.2f %.3f %d %d\n", sub.sprites[i].name.c_str(),
					g.p.brimL.x, g.p.brimL.y, g.p.brimR.x, g.p.brimR.y, g.p.curve.x, g.p.curve.y, g.p.tip.x, g.p.tip.y, g.score, g.confidence,
					sub.sprites[k2[g.key].sprite].name.c_str(), g.pose.angle * 57.2958f, g.pose.scale, g.pose.mirror ? 1 : 0, g.cluster);
			}
			fclose(f);
		}
	}
	const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
	printf("%.1f s\n", secs);
#ifdef HATAUTO_PROFILE
	extern std::atomic<long long> g_hatProf[5];
	printf("cpu s: pyramid %.1f  1/8 %.1f  1/4 %.1f  fine %.1f\n", g_hatProf[0] / 1e6, g_hatProf[1] / 1e6, g_hatProf[2] / 1e6, g_hatProf[3] / 1e6);
#endif
	return 0;
}
