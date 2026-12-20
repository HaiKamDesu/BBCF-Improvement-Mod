#include "LobbyAvatarCatalog.h"

#include "Core/BackgroundIo.h"
#include "Core/logger.h"
#include "Game/GameArchive.h"
#include "Palette/PaletteThumbnails.h"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>

namespace LobbyAvatarCatalog
{
namespace
{
	// The exe's icon table (0x9F1EB0): icon -> the tag in the avatar's file names.
	const char* const kTags[kCharacters] = {
		"rg", "jn", "no", "rc", "tk", "tg", "lc", "ar", "bn", "ca", "ha", "ny",
		"tb", "hz", "mu", "mk", "vh", "pt", "rl", "iz", "am", "bl", "az", "kg",
		"kk", "tm", "ce", "rm", "hb", "ph", "nt", "mi", "su", "es", "ma", "no2",
		"mi2", "tn", "ni", "ig", "mv", "pk", "te", "tt", "ro", "mr", "jb", "cj",
	};

	// The exe's pose table (0xA0A3A0), by pose index. Only the poses the maker draws are loaded.
	struct PoseFile { int pose; const char* name; };
	const PoseFile kPoses[] = {
		{ Pose_Stand, "def00" }, { Pose_Blink, "def01" }, { Pose_Smile, "smile00" }, { Pose_Win, "win00" },
	};
	const int kPoseCount = sizeof(kPoses) / sizeof(kPoses[0]);
	const int kPoseTableSize = 13;   // entries per character in the placement tables

	// The accessory placement tables. AvtAccInfo holds 300 accessories x 64 icons x 13 poses.
	const int kAccTableIds = 300;
	const int kAccTableIcons = 64;

	// The game centres the 256x256 body canvas on the avatar, and each accessory's own canvas on
	// (128, 128) of it plus its offset. The offsets are in the 1280x720 layout the menus use;
	// the fhd art is drawn at 2/3, so they are 1.5 of its pixels each (FUN_00743C80).
	const float kCanvasCentre = 128.0f;
	const float kOffsetScale = 1.5f;

	unsigned int ReadU32(const unsigned char* p) { unsigned int v; memcpy(&v, p, 4); return v; }

	struct Body
	{
		std::vector<unsigned char> indices;   // the crop, one palette index per pixel
		int x = 0, y = 0, w = 0, h = 0;       // the crop inside the canvas
	};

	struct Accessory
	{
		std::vector<unsigned int> pixels;     // 0xAARRGGBB, the crop
		int x = 0, y = 0, w = 0, h = 0;       // the crop inside its own canvas
		int canvasW = 0, canvasH = 0;
	};

	struct Data
	{
		Body bodies[kCharacters][kPoseCount];
		unsigned int palettes[kCharacters][kColours][256] = {};   // 0xAARRGGBB, entry 0 transparent
		bool havePalette[kCharacters][kColours] = {};
		ImU32 swatches[kCharacters][kColours] = {};
		std::map<int, Accessory> accessories;
		std::vector<unsigned char> point, base, info;   // AvtAccPoint/Base/Info.bin
		std::string characterNames[kCharacters];
		std::map<int, std::string> accessoryNames;
		std::vector<int> accessoryIds;
	};

	std::atomic<int> g_state{ 0 };   // 0 not started, 1 loading, 2 done
	std::unique_ptr<Data> g_data;    // set before g_state becomes 2, never changed after
	bool g_available = false;

	int PoseSlot(int pose)
	{
		for (int i = 0; i < kPoseCount; ++i)
			if (kPoses[i].pose == pose)
				return i;
		return 0;
	}

	// A palette HIP (encoding 0x01): the crop's indices and where it sits in the canvas.
	bool DecodeBody(const unsigned char* hip, size_t size, Body& out)
	{
		if (size < 0x30 || memcmp(hip, "HIP\0", 4) != 0 || hip[0x18] != 0x01)
			return false;
		const unsigned int paletteCount = ReadU32(hip + 0x0C), extra = ReadU32(hip + 0x1C);
		if (paletteCount > 256 || extra < 0x10 || 0x20ull + extra > size)
			return false;
		const int w = (int)ReadU32(hip + 0x20), h = (int)ReadU32(hip + 0x24);
		const int x = (int)ReadU32(hip + 0x28), y = (int)ReadU32(hip + 0x2C);
		if (w <= 0 || h <= 0 || w > 1024 || h > 1024 || x < 0 || y < 0 || x > 1024 || y > 1024)
			return false;
		size_t i = 0x20 + extra + paletteCount * 4;
		out.indices.assign((size_t)w * h, 0);
		size_t pos = 0;
		while (pos < out.indices.size() && i + 2 <= size)
		{
			const size_t end = (std::min)(out.indices.size(), pos + hip[i + 1]);
			std::fill(out.indices.begin() + pos, out.indices.begin() + end, hip[i]);
			pos = end;
			i += 2;
		}
		out.x = x; out.y = y; out.w = w; out.h = h;
		return true;
	}

	// An accessory (encoding 0x10, no crop header), cropped to where it is not transparent.
	bool DecodeAccessory(const unsigned char* hip, size_t size, Accessory& out)
	{
		if (size < 0x20 || memcmp(hip, "HIP\0", 4) != 0 || hip[0x18] != 0x10 || ReadU32(hip + 0x1C) != 0)
			return false;
		GameArchive::Image full;
		if (!GameArchive::DecodeHipRaw(std::vector<unsigned char>(hip, hip + size), full))
			return false;
		int x0 = full.width, y0 = full.height, x1 = -1, y1 = -1;
		for (int y = 0; y < full.height; ++y)
			for (int x = 0; x < full.width; ++x)
				if (full.pixels[(size_t)y * full.width + x] >> 24)
				{
					x0 = (std::min)(x0, x); x1 = (std::max)(x1, x);
					y0 = (std::min)(y0, y); y1 = (std::max)(y1, y);
				}
		out.canvasW = full.width;
		out.canvasH = full.height;
		if (x1 < x0)
			return false;
		out.x = x0; out.y = y0; out.w = x1 - x0 + 1; out.h = y1 - y0 + 1;
		out.pixels.resize((size_t)out.w * out.h);
		for (int y = 0; y < out.h; ++y)
			memcpy(&out.pixels[(size_t)y * out.w], &full.pixels[(size_t)(y0 + y) * full.width + x0], out.w * 4);
		return true;
	}

	std::string Utf8(const std::wstring& text)
	{
		if (text.empty())
			return std::string();
		const int n = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(), nullptr, 0, nullptr, nullptr);
		std::string out((size_t)(std::max)(0, n), '\0');
		if (n > 0)
			WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(), &out[0], n, nullptr, nullptr);
		return out;
	}

	// string.atf: { "ATF\0", count, ..., @0x10 entry table (0x30 each: key string, text string),
	// @0x20 string table (0x10 each: offset, length), @0x30 key pool (bytes), @0x40 text pool
	// (UTF-16) }. Only the keys asked for are kept.
	void ReadAtf(const unsigned char* d, size_t size, const std::map<std::string, std::string*>& wanted)
	{
		if (size < 0x50 || memcmp(d, "ATF\0", 4) != 0)
			return;
		const unsigned int count = ReadU32(d + 4), entries = ReadU32(d + 0x10), table = ReadU32(d + 0x20);
		const unsigned int keyPool = ReadU32(d + 0x30), textPool = ReadU32(d + 0x40);
		if (count > 100000 || entries > size || table > size || keyPool > size || textPool > size)
			return;
		for (unsigned int i = 0; i < count; ++i)
		{
			const size_t e = entries + (size_t)i * 0x30;
			if (e + 8 > size)
				return;
			const size_t k = table + (size_t)ReadU32(d + e) * 0x10, v = table + (size_t)ReadU32(d + e + 4) * 0x10;
			if (k + 8 > size || v + 8 > size)
				continue;
			const size_t ko = keyPool + ReadU32(d + k), kl = ReadU32(d + k + 4);
			if (ko + kl > size)
				continue;
			const std::string key((const char*)d + ko, strnlen((const char*)d + ko, kl));
			auto it = wanted.find(key);
			if (it == wanted.end())
				continue;
			const size_t vo = textPool + (size_t)ReadU32(d + v) * 2, vl = ReadU32(d + v + 4);
			if (vo + vl * 2 > size)
				continue;
			std::wstring text;
			for (size_t c = 0; c < vl; ++c)
			{
				wchar_t ch;
				memcpy(&ch, d + vo + c * 2, 2);
				if (!ch)
					break;
				text.push_back(ch);
			}
			*it->second = Utf8(text);
		}
	}

	// dcc.dcc: { "DCC\0", ..., @0x20 category table (offset, stride, count), @0x30 item table
	// (offset, stride, count) }, then one 0x20-byte name key per name index. A category record
	// is { ?, 0, item count, first item }; an item { id, name index, ... }. Category 2 is the
	// avatars (id = icon + 1), category 3 the accessories.
	struct DccItem { int id; std::string key; };
	bool ReadDccCategory(const unsigned char* d, size_t size, int category, std::vector<DccItem>& out)
	{
		if (size < 0x40 || memcmp(d, "DCC\0", 4) != 0)
			return false;
		const unsigned int catOff = ReadU32(d + 0x20), catStride = ReadU32(d + 0x24), catCount = ReadU32(d + 0x28);
		const unsigned int itemOff = ReadU32(d + 0x30), itemStride = ReadU32(d + 0x34), itemCount = ReadU32(d + 0x38);
		if ((unsigned)category >= catCount || catStride < 16 || itemStride < 8 || itemCount > 100000)
			return false;
		const size_t keyTable = itemOff + (size_t)itemCount * itemStride;
		const size_t c = catOff + (size_t)category * catStride;
		if (c + 16 > size || keyTable > size)
			return false;
		const unsigned int count = ReadU32(d + c + 8), first = ReadU32(d + c + 12);
		if (count > 1000 || first + count > itemCount)
			return false;
		for (unsigned int i = 0; i < count; ++i)
		{
			const size_t e = itemOff + (size_t)(first + i) * itemStride;
			const size_t key = keyTable + (size_t)ReadU32(d + e + 4) * 0x20;
			if (key + 0x20 > size)
				return false;
			out.push_back({ (int)ReadU32(d + e), std::string((const char*)d + key, strnlen((const char*)d + key, 0x20)) });
		}
		return true;
	}

	// The palette colour most of the outfit is drawn in: every opaque index of the standing
	// sprite counted, weighted towards saturated, mid-bright colours (skin, outline and white
	// would otherwise win).
	ImU32 PickSwatch(const Body& body, const unsigned int* palette)
	{
		unsigned int counts[256] = {};
		for (unsigned char i : body.indices)
			if (i)
				++counts[i];
		float best = -1.0f;
		unsigned int colour = 0;
		for (int i = 1; i < 256; ++i)
		{
			if (!counts[i])
				continue;
			const unsigned int c = palette[i];
			const float r = ((c >> 16) & 0xFF) / 255.0f, g = ((c >> 8) & 0xFF) / 255.0f, b = (c & 0xFF) / 255.0f;
			const float mx = (std::max)(r, (std::max)(g, b)), mn = (std::min)(r, (std::min)(g, b));
			const float sat = mx > 0.0f ? (mx - mn) / mx : 0.0f;
			const float score = counts[i] * (0.15f + sat) * (mx < 0.18f ? 0.2f : 1.0f);
			if (score > best)
			{
				best = score;
				colour = c;
			}
		}
		if (best < 0.0f)
			return 0;
		return IM_COL32((colour >> 16) & 0xFF, (colour >> 8) & 0xFF, colour & 0xFF, 255);
	}

	void Load()
	{
		const unsigned long long t0 = GetTickCount64();
		std::unique_ptr<Data> data(new Data());

		// The bodies and their palettes.
		std::map<std::string, std::pair<int, int>> bodyFiles, paletteFiles;
		for (int icon = 0; icon < kCharacters; ++icon)
		{
			for (int p = 0; p < kPoseCount; ++p)
				bodyFiles[std::string("lobbyav_") + kTags[icon] + "_" + kPoses[p].name + ".hip"] = std::make_pair(icon, p);
			for (int c = 0; c < kColours; ++c)
				paletteFiles[std::string("pal_") + kTags[icon] + "0" + char('0' + c) + ".hpl"] = std::make_pair(icon, c);
		}
		int bodies = 0, palettes = 0;
		GameArchive::ForEachFile(L"data\\ETC\\lobby_dot.pac", [&](const std::string& name, const unsigned char* bytes, size_t size) {
			auto body = bodyFiles.find(name);
			if (body != bodyFiles.end())
			{
				if (DecodeBody(bytes, size, data->bodies[body->second.first][body->second.second]))
					++bodies;
				return;
			}
			auto pal = paletteFiles.find(name);
			if (pal != paletteFiles.end() && size >= 0x20 + 256 * 4 && memcmp(bytes, "HPAL", 4) == 0)
			{
				unsigned int* out = data->palettes[pal->second.first][pal->second.second];
				for (int i = 0; i < 256; ++i)
				{
					const unsigned char* e = bytes + 0x20 + i * 4;   // B, G, R, A
					out[i] = ((unsigned int)e[3] << 24) | ((unsigned int)e[2] << 16) | ((unsigned int)e[1] << 8) | e[0];
				}
				out[0] = 0;   // the transparent key (the files give it an opaque green)
				data->havePalette[pal->second.first][pal->second.second] = true;
				++palettes;
			}
		});
		for (int icon = 0; icon < kCharacters; ++icon)
			for (int c = 0; c < kColours; ++c)
				if (data->havePalette[icon][c])
					data->swatches[icon][c] = PickSwatch(data->bodies[icon][PoseSlot(Pose_Stand)], data->palettes[icon][c]);

		// The accessories ("_2" variants are the mirrored arc logo; the maker draws unmirrored).
		GameArchive::ForEachFile(L"data\\ETC\\lobby_acc.pac", [&](const std::string& name, const unsigned char* bytes, size_t size) {
			if (name.size() != 15 || name.compare(4, 11, "_avtacc.hip") != 0)
				return;
			const int id = atoi(name.substr(0, 4).c_str()) - 1000;
			if (id <= 0 || id >= kAccTableIds)
				return;
			Accessory acc;
			if (DecodeAccessory(bytes, size, acc))
				data->accessories[id] = std::move(acc);
		});

		GameArchive::ForEachFile(L"data\\ETC\\lobby_acc_bin.pac", [&](const std::string& name, const unsigned char* bytes, size_t size) {
			if (name == "AvtAccPoint.bin") data->point.assign(bytes, bytes + size);
			else if (name == "AvtAccBase.bin") data->base.assign(bytes, bytes + size);
			else if (name == "AvtAccInfo.bin") data->info.assign(bytes, bytes + size);
		});
		const bool tablesOk = data->point.size() >= (size_t)kAccTableIds * 4
			&& data->base.size() >= (size_t)kAccTableIcons * kPoseTableSize * 8 * 4
			&& data->info.size() >= (size_t)kAccTableIds * kAccTableIcons * kPoseTableSize * 4;

		// The names.
		std::vector<DccItem> avatars, accessories;
		GameArchive::ForEachFile(L"data\\dcc\\eng\\dccdat.pac", [&](const std::string& name, const unsigned char* bytes, size_t size) {
			if (name != "dcc.dcc")
				return;
			if (!ReadDccCategory(bytes, size, 2, avatars) || !ReadDccCategory(bytes, size, 3, accessories))
			{
				avatars.clear();
				accessories.clear();
			}
		});
		std::map<std::string, std::string*> wanted;
		for (const DccItem& item : avatars)
			if (item.id >= 1 && item.id <= kCharacters)
				wanted[item.key] = &data->characterNames[item.id - 1];
		for (const DccItem& item : accessories)
			if (item.id >= 0 && item.id < kAccTableIds)
			{
				wanted[item.key] = &data->accessoryNames[item.id];
				data->accessoryIds.push_back(item.id);
			}
		if (!wanted.empty())
			GameArchive::ForEachFile(L"data\\dcc\\eng\\dcc_text1.pac", [&](const std::string& name, const unsigned char* bytes, size_t size) {
				if (name == "string.atf")
					ReadAtf(bytes, size, wanted);
			});
		// Without the item table: every accessory there is a picture of, in id order.
		if (data->accessoryIds.empty())
		{
			data->accessoryIds.push_back(0);
			for (const auto& acc : data->accessories)
				data->accessoryIds.push_back(acc.first);
		}

		g_available = bodies > 0 && palettes > 0 && tablesOk;
		LOG(1, "[LobbyAvatarCatalog] %d bodies, %d palettes, %u accessories, %u names, tables %s, in %llu ms\n",
			bodies, palettes, (unsigned)data->accessories.size(), (unsigned)wanted.size(), tablesOk ? "ok" : "MISSING",
			GetTickCount64() - t0);
		g_data = std::move(data);
		g_state = 2;
	}

	const Data* Loaded()
	{
		if (g_state == 0)
			Preload();
		return g_state == 2 ? g_data.get() : nullptr;
	}

	int Signed(const std::vector<unsigned char>& table, size_t at)
	{
		return at < table.size() ? (int)(signed char)table[at] : 0;
	}

	// AvatarAccessoryDraw (0x73C2C0): where accessory `id` goes on `icon` in `pose`, and whether
	// it is drawn behind the body. Point: 4 bytes per id { anchor, behind, dx, dy }; Base: per
	// (icon, pose) 8 anchors of { dx, dy, -, - }; Info: per (id, icon, pose) { dx, dy, -, - }.
	void Placement(const Data& d, int id, int icon, int pose, float* dx, float* dy, bool* behind)
	{
		const size_t p = (size_t)id * 4;
		const int anchor = Signed(d.point, p);
		*behind = Signed(d.point, p + 1) != 0;
		const size_t b = ((size_t)anchor + ((size_t)icon * kPoseTableSize + pose) * 8) * 4;
		const size_t i = (((size_t)id * kAccTableIcons + icon) * kPoseTableSize + pose) * 4;
		*dx = (float)(Signed(d.point, p + 2) + Signed(d.info, i) + Signed(d.base, b));
		*dy = (float)(Signed(d.point, p + 3) + Signed(d.info, i + 1) + Signed(d.base, b + 1));
	}

	bool AccessoryRect(const Data& d, int id, int icon, int pose, ImVec2* min, ImVec2* max, bool* behind)
	{
		if (id <= 0 || id >= kAccTableIds || icon < 0 || icon >= kAccTableIcons || pose < 0 || pose >= kPoseTableSize)
			return false;
		auto it = d.accessories.find(id);
		if (it == d.accessories.end())
			return false;
		const Accessory& a = it->second;
		float dx = 0.0f, dy = 0.0f;
		Placement(d, id, icon, pose, &dx, &dy, behind);
		const float left = kCanvasCentre - a.canvasW * 0.5f + dx * kOffsetScale;
		const float top = kCanvasCentre - a.canvasH * 0.5f + dy * kOffsetScale;
		*min = ImVec2(std::floor(left + a.x), std::floor(top + a.y));
		*max = ImVec2(min->x + a.w, min->y + a.h);
		return true;
	}

	ImTextureID BodyTexture(const Data& d, int icon, int colour, int pose)
	{
		if (icon < 0 || icon >= kCharacters || colour < 0 || colour >= kColours)
			return 0;
		const int slot = PoseSlot(pose);
		const Body& body = d.bodies[icon][slot];
		if (body.indices.empty() || !d.havePalette[icon][colour])
			return 0;
		char key[48];
		sprintf_s(key, "lobbyav_body_%d_%d_%d", icon, colour, slot);
		if (ImTextureID cached = PaletteThumbnails::FindCached(key))
			return cached;
		std::vector<unsigned int> pixels(body.indices.size());
		const unsigned int* palette = d.palettes[icon][colour];
		for (size_t i = 0; i < pixels.size(); ++i)
			pixels[i] = palette[body.indices[i]];
		return PaletteThumbnails::GetFromPixels(key, pixels.data(), body.w, body.h);
	}

	ImTextureID AccessoryTexture(const Data& d, int id)
	{
		auto it = d.accessories.find(id);
		if (it == d.accessories.end())
			return 0;
		char key[48];
		sprintf_s(key, "lobbyav_acc_%d", id);
		if (ImTextureID cached = PaletteThumbnails::FindCached(key))
			return cached;
		return PaletteThumbnails::GetFromPixels(key, it->second.pixels.data(), it->second.w, it->second.h);
	}
}

void Preload()
{
	int expected = 0;
	if (g_state.compare_exchange_strong(expected, 1))
		BackgroundIo::Post(Load, true);
}

bool Settled() { return g_state == 2; }

bool Available() { return Loaded() != nullptr && g_available; }

std::string CharacterName(int icon)
{
	const Data* d = Loaded();
	return d && icon >= 0 && icon < kCharacters ? d->characterNames[icon] : std::string();
}

std::string AccessoryName(int id)
{
	const Data* d = Loaded();
	if (!d)
		return std::string();
	auto it = d->accessoryNames.find(id);
	return it != d->accessoryNames.end() ? it->second : std::string();
}

const std::vector<int>& AccessoryIds()
{
	static const std::vector<int> s_none;
	const Data* d = Loaded();
	return d ? d->accessoryIds : s_none;
}

ImU32 ColourSwatch(int icon, int colour)
{
	const Data* d = Loaded();
	if (!d || icon < 0 || icon >= kCharacters || colour < 0 || colour >= kColours)
		return 0;
	return d->swatches[icon][colour];
}

int Compose(int icon, int colour, int accessory1, int accessory2, int pose, Layer out[3])
{
	const Data* d = Loaded();
	if (!d || !g_available || icon < 0 || icon >= kCharacters)
		return 0;
	Layer front[2], back[2];
	int frontCount = 0, backCount = 0;
	const int ids[2] = { accessory1, accessory2 };
	for (int s = 0; s < 2; ++s)
	{
		Layer layer;
		bool behind = false;
		if (!AccessoryRect(*d, ids[s], icon, pose, &layer.min, &layer.max, &behind))
			continue;
		layer.texture = AccessoryTexture(*d, ids[s]);
		layer.part = s == 0 ? Part_Accessory1 : Part_Accessory2;
		if (!layer.texture)
			continue;
		(behind ? back[backCount++] : front[frontCount++]) = layer;
	}
	int n = 0;
	for (int i = 0; i < backCount; ++i)
		out[n++] = back[i];
	const Body& body = d->bodies[icon][PoseSlot(pose)];
	Layer b;
	b.texture = BodyTexture(*d, icon, colour, pose);
	b.min = ImVec2((float)body.x, (float)body.y);
	b.max = ImVec2((float)(body.x + body.w), (float)(body.y + body.h));
	b.part = Part_Body;
	if (b.texture)
		out[n++] = b;
	for (int i = 0; i < frontCount; ++i)
		out[n++] = front[i];
	return n;
}

Part HitTest(int icon, int accessory1, int accessory2, int pose, float x, float y)
{
	const Data* d = Loaded();
	if (!d || !g_available || icon < 0 || icon >= kCharacters)
		return Part_None;
	auto accessoryHit = [&](int id, bool wantBehind) {
		ImVec2 min, max;
		bool behind = false;
		if (!AccessoryRect(*d, id, icon, pose, &min, &max, &behind) || behind != wantBehind)
			return false;
		if (x < min.x || y < min.y || x >= max.x || y >= max.y)
			return false;
		const Accessory& a = d->accessories.find(id)->second;
		const int px = (int)(x - min.x), py = (int)(y - min.y);
		return (a.pixels[(size_t)py * a.w + px] >> 24) > 16;
	};
	// Topmost first: accessories in front (slot 2 drawn over slot 1), the body, then those behind.
	if (accessoryHit(accessory2, false)) return Part_Accessory2;
	if (accessoryHit(accessory1, false)) return Part_Accessory1;
	const Body& body = d->bodies[icon][PoseSlot(pose)];
	const int bx = (int)std::floor(x) - body.x, by = (int)std::floor(y) - body.y;
	if (bx >= 0 && by >= 0 && bx < body.w && by < body.h && body.indices[(size_t)by * body.w + bx] != 0)
		return Part_Body;
	if (accessoryHit(accessory2, true)) return Part_Accessory2;
	if (accessoryHit(accessory1, true)) return Part_Accessory1;
	return Part_None;
}

ImTextureID BodyPicture(int icon, int colour, int pose, int* width, int* height)
{
	const Data* d = Loaded();
	if (!d || icon < 0 || icon >= kCharacters)
		return 0;
	const Body& body = d->bodies[icon][PoseSlot(pose)];
	if (width) *width = body.w;
	if (height) *height = body.h;
	return BodyTexture(*d, icon, colour, pose);
}

ImTextureID AccessoryPicture(int id, int* width, int* height)
{
	const Data* d = Loaded();
	if (!d)
		return 0;
	auto it = d->accessories.find(id);
	if (it == d->accessories.end())
		return 0;
	if (width) *width = it->second.w;
	if (height) *height = it->second.h;
	return AccessoryTexture(*d, id);
}
}
