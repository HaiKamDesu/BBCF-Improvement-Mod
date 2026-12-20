#include "CharacterIcon.h"
#include "Seasonal.h"

#include "Game/characters.h"
#include "Palette/PaletteThumbnails.h"
#include "Palette/impl_format.h"

#include <algorithm>
#include <cstddef>
#include <string>

extern const char* implTemplates[];

namespace CharacterIcon
{
void Draw(ImDrawList* draw, int c, ImVec2 min, ImVec2 max, bool flipped, float hatMinWidth)
{
	int w = 0, h = 0;
	ImTextureID tex = 0;
	if (c >= 0 && c < getCharactersCount() && PaletteThumbnails::IsAvailable(c))
	{
		const char* colours = implTemplates[c] + offsetof(IMPL_t, palData) + offsetof(IMPL_data_t, file0);
		tex = PaletteThumbnails::Get(c, "\x01template", colours, &w, &h);
	}
	const float bw = max.x - min.x, bh = max.y - min.y;
	if (tex && w > 0 && h > 0)
	{
		const float scale = (std::min)(bw / w, bh / h);
		const float dw = w * scale, dh = h * scale;
		const ImVec2 a(min.x + (bw - dw) * 0.5f, max.y - dh);
		draw->AddImage(tex, a, ImVec2(a.x + dw, a.y + dh), ImVec2(flipped ? 1.0f : 0.0f, 0.0f), ImVec2(flipped ? 0.0f : 1.0f, 1.0f));
		Seasonal::HatOnSprite(draw, c, a, ImVec2(a.x + dw, a.y + dh), ImVec2(flipped ? 1.0f : 0.0f, 0.0f), ImVec2(flipped ? 0.0f : 1.0f, 1.0f), hatMinWidth);
		return;
	}
	const std::string name = c >= 0 ? getCharacterNameByIndexA(c) : std::string("?");
	const std::string initials = name.substr(0, 2);
	const ImVec2 ts = ImGui::CalcTextSize(initials.c_str());
	draw->AddRectFilled(ImVec2(min.x + bw * 0.2f, min.y + bh * 0.2f), ImVec2(max.x - bw * 0.2f, max.y - bh * 0.1f),
		ImGui::GetColorU32(ImGuiCol_FrameBgActive), 6.0f);
	draw->AddText(ImVec2(min.x + (bw - ts.x) * 0.5f, min.y + (bh - ts.y) * 0.55f), ImGui::GetColorU32(ImGuiCol_Text), initials.c_str());
}
}
