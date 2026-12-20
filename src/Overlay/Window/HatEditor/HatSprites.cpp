#include "HatSprites.h"

#ifdef BBCF_DEV_TOOLS
#include "Core/BackgroundIo.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/GameArchive.h"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>

// Formats (tools/hat/make_hat_anchors.py has the same reader in Python, docs there):
//   .hip    "HIP\0", palette count @0x0C, canvas w/h @0x10/0x14, encoding @0x18 (1: 8-bit indices
//           as (value, count) runs), header size @0x1C (0x20: w, h, x, y of the stored image in the
//           canvas, pixels from 0x40), the palette, then the pixels.
//   .jonbin u16 image count @4, 32-byte image names, then a header: chunk count u32 @+3, hurtbox
//           and hitbox counts u16 @+7/+9 (u16: reading them as u32 gives nonsense); chunks from
//           +93, 0x50 each: source x, y, w, h and destination x, y, w, h (floats), 12 u32 (the 8th
//           is the image). Then the boxes, 20 bytes each: type u32, x, y, w, h (floats).
//           Destinations and boxes are sprite space: pixels, y down, origin the entity position.
namespace HatSprites
{
namespace
{
	struct Slot
	{
		std::atomic<int> state{ 0 };   // 0 idle, 1 loading, 2 ready, 3 failed
		std::unique_ptr<Character> character;   // set before state becomes 2, never changed after
	};
	std::mutex g_lock;
	std::map<std::string, std::unique_ptr<Slot>> g_slots;

	unsigned int U32(const unsigned char* p) { unsigned int v; memcpy(&v, p, 4); return v; }
	unsigned short U16(const unsigned char* p) { unsigned short v; memcpy(&v, p, 2); return v; }
	float F32(const unsigned char* p) { float v; memcpy(&v, p, 4); return v; }

	struct Hip
	{
		int canvasW = 0, canvasH = 0, w = 0, h = 0, x = 0, y = 0;
		std::vector<unsigned char> pixels;
		unsigned char At(int cx, int cy) const
		{
			cx -= x; cy -= y;
			return (cx >= 0 && cy >= 0 && cx < w && cy < h) ? pixels.data()[(size_t)cy * w + cx] : 0;
		}
	};

	bool DecodeHip(const std::vector<unsigned char>& b, Hip& out)
	{
		if (b.size() < 0x20 || memcmp(b.data(), "HIP\0", 4) != 0 || b[0x18] != 0x01)
			return false;
		const unsigned int paletteCount = U32(&b[0x0C]);
		out.canvasW = (int)U32(&b[0x10]);
		out.canvasH = (int)U32(&b[0x14]);
		out.w = out.canvasW; out.h = out.canvasH; out.x = 0; out.y = 0;
		size_t p = 0x20;
		if (b[0x1C] == 0x20)
		{
			if (b.size() < 0x40)
				return false;
			out.w = (int)U32(&b[0x20]); out.h = (int)U32(&b[0x24]);
			out.x = (int)U32(&b[0x28]); out.y = (int)U32(&b[0x2C]);
			p = 0x40;
		}
		if (out.w <= 0 || out.h <= 0 || out.w > 4096 || out.h > 4096 || paletteCount > 256)
			return false;
		p += paletteCount * 4;
		const size_t total = (size_t)out.w * out.h;
		out.pixels.assign(total, 0);
		// Raw pointers: a Debug build checks every vector iterator, which made this ~50x slower.
		unsigned char* dst = out.pixels.data();
		const unsigned char* src = b.data();
		const size_t size = b.size();
		size_t pos = 0;
		while (pos < total && p + 2 <= size)
		{
			size_t n = src[p + 1];
			if (pos + n > total)
				n = total - pos;
			memset(dst + pos, src[p], n);
			pos += n;
			p += 2;
		}
		return true;
	}

	struct Chunk { float v[8]; unsigned int image; };

	struct Jonbin
	{
		std::vector<std::string> images;
		std::vector<Chunk> chunks;
		struct Box { float x, y, w, h; };
		std::vector<Box> hurtboxes;
	};

	bool ParseJonbin(const unsigned char* b, size_t size, Jonbin& out)
	{
		if (size < 6)
			return false;
		const unsigned int imageCount = U16(b + 4);
		size_t pos = 6;
		if (pos + imageCount * 32ull > size)
			return false;
		for (unsigned int i = 0; i < imageCount; ++i)
			out.images.push_back(std::string((const char*)b + pos + i * 32, strnlen((const char*)b + pos + i * 32, 32)));
		pos += imageCount * 32;
		if (pos + 93 > size)
			return false;
		const unsigned int chunkCount = U32(b + pos + 3);
		const unsigned int hurtCount = U16(b + pos + 7);
		size_t p = pos + 93;
		if (chunkCount > 256 || p + chunkCount * 0x50ull > size)
			return false;
		for (unsigned int i = 0; i < chunkCount; ++i, p += 0x50)
		{
			Chunk c;
			for (int k = 0; k < 8; ++k)
				c.v[k] = F32(b + p + k * 4);
			c.image = U32(b + p + 32 + 7 * 4);
			out.chunks.push_back(c);
		}
		for (unsigned int i = 0; i < hurtCount && p + 20 <= size; ++i, p += 20)
			out.hurtboxes.push_back({ F32(b + p + 4), F32(b + p + 8), F32(b + p + 12), F32(b + p + 16) });
		return true;
	}

	// The sprite put together like the game draws it: each chunk is a rectangle of an image's
	// canvas, stretched and mirrored into its destination rectangle (nearest neighbour).
	bool Compose(const Jonbin& j, const std::map<std::string, std::vector<unsigned char>>& hips, Sprite& out)
	{
		if (j.chunks.empty())
			return false;
		float fx0 = 1e9f, fy0 = 1e9f, fx1 = -1e9f, fy1 = -1e9f;
		for (const Chunk& c : j.chunks)
		{
			const float dx = c.v[4], dy = c.v[5], dw = c.v[6], dh = c.v[7];
			fx0 = (std::min)(fx0, (std::min)(dx, dx + dw)); fx1 = (std::max)(fx1, (std::max)(dx, dx + dw));
			fy0 = (std::min)(fy0, (std::min)(dy, dy + dh)); fy1 = (std::max)(fy1, (std::max)(dy, dy + dh));
		}
		const int x0 = (int)fx0, y0 = (int)fy0, x1 = (int)fx1, y1 = (int)fy1;
		const int W = x1 - x0, H = y1 - y0;
		if (W <= 0 || H <= 0 || W > 4096 || H > 4096)
			return false;
		std::vector<unsigned char> canvasBuf((size_t)W * H, 0);
		unsigned char* canvas = canvasBuf.data();
		int cx0 = W, cy0 = H, cx1 = -1, cy1 = -1;   // what is drawn
		std::map<std::string, Hip> decoded;
		bool haveFirst = false;
		for (const Chunk& c : j.chunks)
		{
			const int sx = (int)lroundf(c.v[0]), sy = (int)lroundf(c.v[1]), sw = (int)lroundf(c.v[2]), sh = (int)lroundf(c.v[3]);
			const int dx = (int)lroundf(c.v[4]), dy = (int)lroundf(c.v[5]), dw = (int)lroundf(c.v[6]), dh = (int)lroundf(c.v[7]);
			if (sw <= 0 || sh <= 0 || dw == 0 || dh == 0 || j.images.empty())
				continue;
			std::string image = c.image < j.images.size() ? j.images[c.image] : j.images[0];
			const size_t dot = image.rfind('.');
			if (dot != std::string::npos)
				image.resize(dot);
			auto it = decoded.find(image);
			if (it == decoded.end())
			{
				auto raw = hips.find(image);
				Hip hip;
				if (raw == hips.end() || !DecodeHip(raw->second, hip))
					continue;
				it = decoded.emplace(image, std::move(hip)).first;
			}
			const Hip& hip = it->second;
			if (!haveFirst)
			{
				// The first chunk as the game draws it: only the part of its source rectangle the
				// image actually stores, scaled into the destination.
				haveFirst = true;
				const float kx = c.v[6] / c.v[2], ky = c.v[7] / c.v[3];
				const float ax = c.v[4] + ((std::max)((float)hip.x, c.v[0]) - c.v[0]) * kx;
				const float bx = c.v[4] + ((std::min)((float)(hip.x + hip.w), c.v[0] + c.v[2]) - c.v[0]) * kx;
				const float ay = c.v[5] + ((std::max)((float)hip.y, c.v[1]) - c.v[1]) * ky;
				const float by = c.v[5] + ((std::min)((float)(hip.y + hip.h), c.v[1] + c.v[3]) - c.v[1]) * ky;
				out.chunkX0 = (std::min)(ax, bx); out.chunkX1 = (std::max)(ax, bx);
				out.chunkY0 = (std::min)(ay, by); out.chunkY1 = (std::max)(ay, by);
			}
			const int aw = std::abs(dw), ah = std::abs(dh);
			const int left = (std::min)(dx, dx + dw) - x0, top = (std::min)(dy, dy + dh) - y0;
			// Raw pointers and the bounding box kept as it goes (Debug builds: see DecodeHip).
			const unsigned char* hp = hip.pixels.data();
			for (int py = 0; py < ah; ++py)
			{
				const int ty = top + py;
				if (ty < 0 || ty >= H)
					continue;
				const int fy = dh < 0 ? ah - 1 - py : py;
				const int srcY = sy + (ah == sh ? fy : (int)((fy + 0.5f) * sh / ah)) - hip.y;
				if (srcY < 0 || srcY >= hip.h)
					continue;
				const unsigned char* srow = hp + (size_t)srcY * hip.w;
				unsigned char* drow = canvas + (size_t)ty * W;
				bool any = false;
				for (int px = 0; px < aw; ++px)
				{
					const int tx = left + px;
					if (tx < 0 || tx >= W)
						continue;
					const int fx = dw < 0 ? aw - 1 - px : px;
					const int srcX = sx + (aw == sw ? fx : (int)((fx + 0.5f) * sw / aw)) - hip.x;
					if (srcX < 0 || srcX >= hip.w)
						continue;
					const unsigned char v = srow[srcX];
					if (v)
					{
						drow[tx] = v;
						if (tx < cx0) cx0 = tx;
						if (tx > cx1) cx1 = tx;
						any = true;
					}
				}
				if (any)
				{
					if (ty < cy0) cy0 = ty;
					if (ty > cy1) cy1 = ty;
				}
			}
		}
		if (cx1 < cx0)
			return false;
		out.w = cx1 - cx0 + 1;
		out.h = cy1 - cy0 + 1;
		out.originX = -x0 - cx0;
		out.originY = -y0 - cy0;
		std::vector<unsigned char> rle((size_t)out.w * out.h * 2);
		unsigned char* r = rle.data();
		size_t n = 0;
		unsigned char run = 0, value = 0;
		for (int y = cy0; y <= cy1; ++y)
		{
			const unsigned char* row = canvas + (size_t)y * W;
			for (int x = cx0; x <= cx1; ++x)
			{
				const unsigned char v = row[x];
				if (run && (v != value || run == 255))
				{
					r[n++] = value;
					r[n++] = run;
					run = 0;
				}
				value = v;
				++run;
			}
		}
		if (run)
		{
			r[n++] = value;
			r[n++] = run;
		}
		out.rle.assign(r, r + n);
		float bestTop = 1e9f;
		for (const Jonbin::Box& b : j.hurtboxes)
			if (b.w > 0 && b.h > 0 && b.y < bestTop)
			{
				bestTop = b.y;
				out.hasHead = true;
				out.headX = b.x + b.w * 0.5f;
				out.headTop = b.y;
			}
		return true;
	}

	// The sprites as put together last time, in BBCF_IM\cache\hat_<tag>.bin, keyed by the archives'
	// sizes and dates (GameArchive::FilesKey): a cold load takes seconds, this a fraction of one.
	const unsigned int kCacheMagic = 0x54414831;   // "1HAT"
	// 3: the first chunks' drawn rectangles follow the sprites ("CHNK", then x0 y0 x1 y1 per sprite), where
	// the readers in tools/hat (which stop after the sprites) never look.
	const unsigned int kCacheVersion = 3;
	const unsigned int kChunkMagic = 0x4B4E4843;   // "CHNK"

	std::wstring CacheFile(const std::string& tag)
	{
		CreateDirectoryW(GamePathW(L"BBCF_IM\\cache").c_str(), nullptr);
		return GamePathW(L"BBCF_IM\\cache\\hat_" + std::wstring(tag.begin(), tag.end()) + L".bin");
	}

	std::vector<std::wstring> SourceFiles(const std::string& tag)
	{
		const std::wstring base = L"data\\Char\\char_" + std::wstring(tag.begin(), tag.end()) + L"_";
		return { base + L"col.pac", base + L"img.pac", base + L"vri.pac", base + L"pal.pac", base + L"scr.pac" };
	}

	bool ReadCache(const std::string& tag, unsigned long long key, Character& c)
	{
		FILE* f = nullptr;
		if (_wfopen_s(&f, CacheFile(tag).c_str(), L"rb") != 0 || !f)
			return false;
		std::vector<unsigned char> d;
		fseek(f, 0, SEEK_END);
		const long size = ftell(f);
		fseek(f, 0, SEEK_SET);
		if (size > 0 && size < 256 * 1024 * 1024)
		{
			d.resize((size_t)size);
			if (fread(d.data(), 1, d.size(), f) != d.size())
				d.clear();
		}
		fclose(f);
		const unsigned char* p = d.data();
		const unsigned char* end = p + d.size();
		auto need = [&](size_t n) { return (size_t)(end - p) >= n; };
		unsigned long long fileKey = 0;
		if (!need(20 + 1024) || U32(p) != kCacheMagic || U32(p + 4) != kCacheVersion)
			return false;
		memcpy(&fileKey, p + 8, 8);
		if (fileKey != key)
			return false;
		const unsigned int count = U32(p + 16);
		p += 20;
		memcpy(c.palette, p, 1024);
		p += 1024;
		c.sprites.resize(count);
		for (unsigned int i = 0; i < count; ++i)
		{
			Sprite& s = c.sprites[i];
			if (!need(1))
				return false;
			const unsigned int nameLen = *p++;
			if (!need(nameLen + 29))
				return false;
			s.name.assign((const char*)p, nameLen);
			p += nameLen;
			s.w = (int)U32(p); s.h = (int)U32(p + 4); s.originX = (int)U32(p + 8); s.originY = (int)U32(p + 12);
			s.hasHead = p[16] != 0;
			s.headX = F32(p + 17); s.headTop = F32(p + 21);
			const unsigned int rleSize = U32(p + 25);
			p += 29;
			if (!need(rleSize))
				return false;
			s.rle.assign(p, p + rleSize);
			p += rleSize;
			const size_t us = s.name.find('_');
			s.group = us == std::string::npos ? s.name : s.name.substr(0, us);
		}
		if (!need(4 + 16ull * count) || U32(p) != kChunkMagic)
			return false;
		p += 4;
		for (Sprite& s : c.sprites)
		{
			s.chunkX0 = F32(p); s.chunkY0 = F32(p + 4); s.chunkX1 = F32(p + 8); s.chunkY1 = F32(p + 12);
			p += 16;
		}
		return !c.sprites.empty();
	}

	void WriteCache(const std::string& tag, unsigned long long key, const Character& c)
	{
		std::vector<unsigned char> d;
		auto put = [&](const void* v, size_t n) { d.insert(d.end(), (const unsigned char*)v, (const unsigned char*)v + n); };
		auto put32 = [&](unsigned int v) { put(&v, 4); };
		put32(kCacheMagic);
		put32(kCacheVersion);
		put(&key, 8);
		put32((unsigned int)c.sprites.size());
		put(c.palette, 1024);
		for (const Sprite& s : c.sprites)
		{
			const unsigned char nameLen = (unsigned char)s.name.size();
			put(&nameLen, 1);
			put(s.name.data(), nameLen);
			put32((unsigned int)s.w); put32((unsigned int)s.h); put32((unsigned int)s.originX); put32((unsigned int)s.originY);
			const unsigned char head = s.hasHead ? 1 : 0;
			put(&head, 1);
			put(&s.headX, 4);
			put(&s.headTop, 4);
			put32((unsigned int)s.rle.size());
			put(s.rle.data(), s.rle.size());
		}
		put32(kChunkMagic);
		for (const Sprite& s : c.sprites)
		{
			put(&s.chunkX0, 4); put(&s.chunkY0, 4); put(&s.chunkX1, 4); put(&s.chunkY1, 4);
		}
		const std::wstring path = CacheFile(tag), tmp = path + L".tmp";
		FILE* f = nullptr;
		if (_wfopen_s(&f, tmp.c_str(), L"wb") != 0 || !f)
			return;
		const bool ok = fwrite(d.data(), 1, d.size(), f) == d.size();
		fclose(f);
		if (ok)
			MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
	}

	void Load(const std::string tag, Slot* slot)
	{
		const unsigned long long key = GameArchive::FilesKey(SourceFiles(tag), kCacheVersion);
		{
			const unsigned long long t0 = GetTickCount64();
			std::unique_ptr<Character> cached(new Character());
			cached->tag = tag;
			if (ReadCache(tag, key, *cached))
			{
				cached->loadMs = (unsigned int)(GetTickCount64() - t0);
				LOG(1, "[HatEditor] %s: %u sprites from the cache in %u ms\n", tag.c_str(), (unsigned)cached->sprites.size(), cached->loadMs);
				slot->character = std::move(cached);
				slot->state = 2;
				return;
			}
		}
		const unsigned long long t0 = GetTickCount64();
		std::unique_ptr<Character> c(new Character());
		c->tag = tag;
		const std::wstring wtag(tag.begin(), tag.end());
		const std::wstring base = L"data\\Char\\char_" + wtag + L"_";

		std::map<std::string, std::vector<unsigned char>> jonbins, hips;
		GameArchive::ForEachFile(base + L"col.pac", [&](const std::string& name, const unsigned char* data, size_t size) {
			if (name.size() > 7 && name.compare(name.size() - 7, 7, ".jonbin") == 0)
				jonbins[name.substr(0, name.size() - 7)].assign(data, data + size);
		});
		for (const wchar_t* kind : { L"img.pac", L"vri.pac" })
			GameArchive::ForEachFile(base + kind, [&](const std::string& name, const unsigned char* data, size_t size) {
				const size_t dot = name.rfind('.');
				hips[dot == std::string::npos ? name : name.substr(0, dot)].assign(data, data + size);
			});
		bool havePalette = false;
		const std::string paletteName = tag + "00_00.hpl";
		GameArchive::ForEachFile(base + L"pal.pac", [&](const std::string& name, const unsigned char* data, size_t size) {
			if (name != paletteName || size < 0x20 + 1024)
				return;
			for (int i = 0; i < 256; ++i)
			{
				const unsigned char* e = data + 0x20 + i * 4;   // B, G, R, A
				c->palette[i] = 0xFF000000u | ((unsigned int)e[2] << 16) | ((unsigned int)e[1] << 8) | e[0];
			}
			c->palette[0] = 0;
			havePalette = true;
		});
		// The sprites the scripts draw: a "sprite" command is id 2 followed by a 32-byte name.
		std::set<std::string> used;
		GameArchive::ForEachFile(base + L"scr.pac", [&](const std::string&, const unsigned char* data, size_t size) {
			for (size_t i = 0; i + 8 < size; ++i)
			{
				if (data[i] != 2 || data[i + 1] || data[i + 2] || data[i + 3])
					continue;
				size_t n = 0;
				while (n < 32 && i + 4 + n < size)
				{
					const unsigned char ch = data[i + 4 + n];
					if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_'))
						break;
					++n;
				}
				if (n < 3 || n > 31 || i + 4 + n >= size || data[i + 4 + n] != 0)
					continue;
				const std::string name((const char*)data + i + 4, n);
				if (name.compare(0, tag.size(), tag) == 0 && jonbins.count(name))
					used.insert(name);
			}
		});
		const unsigned long long tRead = GetTickCount64();
		for (const std::string& name : used)
		{
			Jonbin j;
			const std::vector<unsigned char>& raw = jonbins[name];
			Sprite s;
			if (!ParseJonbin(raw.data(), raw.size(), j) || !Compose(j, hips, s))
				continue;
			s.name = name;
			const size_t us = name.find('_');
			s.group = us == std::string::npos ? name : name.substr(0, us);
			c->sprites.push_back(std::move(s));
		}
		if (c->sprites.empty())
			c->error = "no sprites found in data\\Char\\char_" + tag + "_*.pac";
		else if (!havePalette)
			c->error = "no palette " + paletteName;
		c->loadMs = (unsigned int)(GetTickCount64() - t0);
		size_t bytes = 0;
		for (const Sprite& s : c->sprites)
			bytes += s.rle.size();
		LOG(1, "[HatEditor] %s: %u of %u drawn sprites put together (%u KB) in %u ms (archives %u ms, sprites %u ms)%s%s\n", tag.c_str(),
			(unsigned)c->sprites.size(), (unsigned)used.size(), (unsigned)(bytes / 1024), c->loadMs,
			(unsigned)(tRead - t0), (unsigned)(GetTickCount64() - tRead), c->error.empty() ? "" : ": ", c->error.c_str());
		if (c->error.empty())
			WriteCache(tag, key, *c);
		slot->character = std::move(c);
		slot->state = slot->character->sprites.empty() ? 3 : 2;
	}

	Slot* SlotFor(const std::string& tag)
	{
		std::lock_guard<std::mutex> guard(g_lock);
		std::unique_ptr<Slot>& s = g_slots[tag];
		if (!s)
			s.reset(new Slot());
		return s.get();
	}
}

int Character::Find(const std::string& name) const
{
	auto it = std::lower_bound(sprites.begin(), sprites.end(), name, [](const Sprite& s, const std::string& n) { return s.name < n; });
	return (it != sprites.end() && it->name == name) ? (int)(it - sprites.begin()) : -1;
}

const Character* Get(const std::string& tag)
{
	Slot* slot = SlotFor(tag);
	int expected = 0;
	if (slot->state.compare_exchange_strong(expected, 1))
		BackgroundIo::Post([tag, slot]() { Load(tag, slot); }, true);
	return slot->state >= 2 ? slot->character.get() : nullptr;   // failed: no sprites, error says why
}

bool Loading(const std::string& tag)
{
	return SlotFor(tag)->state == 1;
}

void Decode(const Sprite& sprite, std::vector<unsigned char>& out)
{
	out.assign((size_t)sprite.w * sprite.h, 0);
	size_t pos = 0;
	for (size_t i = 0; i + 1 < sprite.rle.size() && pos < out.size(); i += 2)
	{
		const size_t end = (std::min)(out.size(), pos + sprite.rle[i + 1]);
		std::fill(out.begin() + pos, out.begin() + end, sprite.rle[i]);
		pos = end;
	}
}
}
#endif
