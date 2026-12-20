#include "ColourSlotArt.h"

#include "NativePalettes.h"
#include "PaletteThumbnails.h"
#include "impl_format.h"

#include "Core/BackgroundIo.h"
#include "Game/GameArchive.h"
#include "Game/characters.h"
#include "Overlay/CharacterIcon.h"
#include "Overlay/Seasonal.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#ifdef BBCF_DEV_TOOLS
#include "Core/logger.h"
#include "Network/TestLink.h"
#include <atomic>
#include <cstdio>
#endif

namespace ColourSlotArt
{
namespace
{
	const int kMaxCharacters = 64;
	const size_t kHpalHeaderLen = 32;

	enum State { NotAsked, Loading, Done };
	struct Character
	{
		State state = NotAsked;
		std::string file0[kSlotCount];   // "" = not in the archive
	};

	// Written by the BackgroundIo job, read by the render thread. Once Done a character's
	// strings never change again, so the pointers Palette() hands out stay valid.
	std::mutex g_lock;
	Character g_chars[kMaxCharacters];

	// Every colour's file0 out of char_<tag>_pal.pac. Entries are matched on their
	// "NN_00.hpl" tail like NativePalettes::Load (Lambda's are named after Nu).
	void Load(int character)
	{
		std::string found[kSlotCount];
		const char* tag = NativePalettes::CharTag(character);
		if (tag)
		{
			const std::string rel = std::string("data\\Char\\char_") + tag + "_pal.pac";
			GameArchive::ForEachFile(std::wstring(rel.begin(), rel.end()),
				[&](const std::string& name, const unsigned char* data, size_t size) {
					const size_t n = name.size();
					if (n < 9 || _stricmp(name.c_str() + n - 7, "_00.hpl") != 0)
						return;
					const char a = name[n - 9], b = name[n - 8];
					if (a < '0' || a > '9' || b < '0' || b > '9')
						return;
					const int slot = (a - '0') * 10 + (b - '0');
					if (slot >= kSlotCount || size < kHpalHeaderLen + IMPL_PALETTE_DATALEN ||
						memcmp(data, "HPAL", 4) != 0)
						return;
					found[slot].assign((const char*)data + kHpalHeaderLen, IMPL_PALETTE_DATALEN);
				});
		}
		std::lock_guard<std::mutex> hold(g_lock);
		for (int s = 0; s < kSlotCount; ++s)
			g_chars[character].file0[s].swap(found[s]);
		g_chars[character].state = Done;
	}
}

const char* Palette(int character, int slot)
{
	if (character < 0 || character >= kMaxCharacters || character >= getCharactersCount() ||
		slot < 0 || slot >= kSlotCount)
		return nullptr;
	std::lock_guard<std::mutex> hold(g_lock);
	Character& c = g_chars[character];
	if (c.state == NotAsked)
	{
		c.state = Loading;
		BackgroundIo::Post([character]() { Load(character); }, true);
		return nullptr;
	}
	if (c.state != Done || c.file0[slot].empty())
		return nullptr;
	return c.file0[slot].data();
}

ImTextureID Get(int character, int slot, int* outWidth, int* outHeight)
{
	const char* colours = Palette(character, slot);
	if (!colours || !PaletteThumbnails::IsAvailable(character))
		return 0;
	// The key the Replay AI window uses for the same native colours, so the two share textures.
	return PaletteThumbnails::Get(character, "\x01native" + std::to_string(slot), colours, outWidth, outHeight);
}

void Draw(ImDrawList* draw, int character, int slot, ImVec2 min, ImVec2 max, bool flipped)
{
	int w = 0, h = 0;
	const ImTextureID tex = Get(character, slot, &w, &h);
	if (!tex || w <= 0 || h <= 0)
	{
		CharacterIcon::Draw(draw, character, min, max, flipped);
		return;
	}
	const float bw = max.x - min.x, bh = max.y - min.y;
	const float scale = (std::min)(bw / w, bh / h);
	const float dw = w * scale, dh = h * scale;
	const ImVec2 a(min.x + (bw - dw) * 0.5f, max.y - dh), b(a.x + dw, a.y + dh);
	const ImVec2 uv0(flipped ? 1.0f : 0.0f, 0.0f), uv1(flipped ? 0.0f : 1.0f, 1.0f);
	draw->AddImage(tex, a, b, uv0, uv1);
	Seasonal::HatOnSprite(draw, character, a, b, uv0, uv1);
}

#ifdef BBCF_DEV_TOOLS
namespace
{
	std::atomic<int> g_previewChar(-1), g_previewSlot(-1);
}

void DrawTestPreview()
{
	static bool registered = false;
	if (!registered)
	{
		registered = true;
		TestLink::RegisterCommand("ui.colours", [](const std::string& a) {
			int c = -1, s = -1;
			sscanf_s(a.c_str(), "%d %d", &c, &s);
			g_previewChar = c;
			g_previewSlot = s;
			LOG(1, "[ColourSlotArt] preview character %d slot %d\n", c, s);
		});
	}
	const int c = g_previewChar, only = g_previewSlot;
	if (c < 0 || c >= getCharactersCount())
		return;

	const float cellW = 72.0f, cellH = 96.0f, label = ImGui::GetTextLineHeight();
	const int first = (only >= 0 && only < kSlotCount) ? only : 0;
	const int last = (only >= 0 && only < kSlotCount) ? only : kSlotCount - 1;
	const int columns = (std::min)(12, last - first + 1);
	const int rows = (last - first) / columns + 1;
	ImGui::SetNextWindowPos(ImVec2(20, 20), ImGuiCond_Always);
	ImGui::SetNextWindowSize(ImVec2(columns * cellW + 20, rows * (cellH + label) + label + 50), ImGuiCond_Always);
	const std::string title = "Colour slots: " + getCharacterNameByIndexA(c) + "###ColourSlotArtPreview";
	if (ImGui::Begin(title.c_str(), nullptr, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings))
	{
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ImVec2 origin = ImGui::GetCursorScreenPos();
		for (int s = first; s <= last; ++s)
		{
			const int i = s - first;
			const ImVec2 p(origin.x + (i % columns) * cellW, origin.y + (i / columns) * (cellH + label));
			char text[16];
			sprintf_s(text, "%d%s", s, Palette(c, s) ? "" : " ...");
			draw->AddText(p, ImGui::GetColorU32(ImGuiCol_Text), text);
			Draw(draw, c, s, ImVec2(p.x + 2, p.y + label), ImVec2(p.x + cellW - 2, p.y + label + cellH));
		}
		ImGui::Dummy(ImVec2(columns * cellW, rows * (cellH + label)));
	}
	ImGui::End();
}
#endif
}
