#include "LobbyAvatarMaker.h"

#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Core/utils.h"
#include "Game/LobbyAvatarCatalog.h"
#include "Network/LobbyAvatarManager.h"
#include "Network/TestLink.h"
#include "Overlay/Widget/LabUi.h"
#include "Palette/PaletteThumbnails.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <string>
#include <vector>

// How it is laid out (Kam 2026-12-16: "I want this character, this colour, these accessories"):
// - The card: the avatar as the lobby shows it, live, with the four parts listed beside it. A
//   click on a part of the picture or on its row opens the picker at that part; the colour row
//   has the four colours as swatches to click directly.
// - The picker, laid out like a character creator: the big picture and the four parts on the
//   left, every option of the chosen part on the right as pictures with the game's names. Resting
//   the mouse on an option tries it on in the picture; a click wears it (and the avatar smiles).
// Every click goes through LobbyAvatarManager::Choose, the only path that applies an avatar.
namespace LobbyAvatarMaker
{
namespace
{
	using Values = LobbyAvatarSource::Values;
	namespace Cat = LobbyAvatarCatalog;

	enum Tab { Tab_Character, Tab_Colour, Tab_Accessory1, Tab_Accessory2, Tab_Count };

	const char* kPickerId = "##lobby_avatar_maker";

	int g_pickerFrame = -1000;
	int g_openRequest = -1;        // a tab to open the picker at, at the next draw
	int g_tab = Tab_Character;
	double g_smileUntil = 0.0;
	char g_search[64] = "";

	// The option under the mouse in the picker, tried on in its picture the next frame.
	Values g_tryOn;
	int g_tryOnFrame = -1000;

	// The canvas the game composes the avatar in (Cat::Compose): the feet stand at about y 204,
	// the art is centred on x 128, and a hat or a balloon can reach almost to the top.
	const float kFeetY = 204.0f;
	const float kCentreX = 128.0f;

	Values Current() { return LobbyAvatarManager::GetInstance().Shown(); }

	int TabOfPart(Cat::Part part)
	{
		switch (part)
		{
		case Cat::Part_Accessory1: return Tab_Accessory1;
		case Cat::Part_Accessory2: return Tab_Accessory2;
		default: return Tab_Character;
		}
	}

	std::string TabName(int tab)
	{
		switch (tab)
		{
		case Tab_Character: return L("Character");
		case Tab_Colour: return L("Color");
		case Tab_Accessory1: return L("Accessory 1");
		default: return L("Accessory 2");
		}
	}

	std::string CharacterName(int icon)
	{
		const std::string name = Cat::CharacterName(icon);
		return name.empty() ? FormatText(L("Avatar %d").c_str(), icon + 1) : name;
	}

	std::string AccessoryName(int id)
	{
		if (id <= 0)
		{
			const std::string none = Cat::AccessoryName(0);
			return none.empty() ? L("None") : none;
		}
		const std::string name = Cat::AccessoryName(id);
		return name.empty() ? FormatText(L("Accessory %d").c_str(), id) : name;
	}

	std::string ColourName(int colour) { return FormatText(L("Color %d").c_str(), colour + 1); }

	// The standing pose, blinking now and then like the lobby's idle; a smile after a pick.
	int PoseNow()
	{
		const double t = ImGui::GetTime();
		if (t < g_smileUntil)
			return Cat::Pose_Smile;
		return std::fmod(t, 3.4) > 3.2 ? Cat::Pose_Blink : Cat::Pose_Stand;
	}

	void Pick(const Values& values)
	{
		LobbyAvatarManager::GetInstance().Choose(values);
		g_smileUntil = ImGui::GetTime() + 1.1;
	}

	bool Matches(const std::string& name, const char* filter)
	{
		if (!filter[0])
			return true;
		std::string a = name, b = filter;
		for (char& c : a) c = (char)tolower((unsigned char)c);
		for (char& c : b) c = (char)tolower((unsigned char)c);
		return a.find(b) != std::string::npos;
	}

	// Pixel art is drawn at whole-number sizes with point sampling (crisp), and smaller than its
	// own size only with the normal filter (which keeps it readable).
	float PixelScale(float fit)
	{
		return fit >= 1.0f ? std::floor(fit) : fit;
	}

	void Image(ImDrawList* draw, ImTextureID texture, const ImVec2& a, const ImVec2& b, bool point)
	{
		if (point)
			PaletteThumbnails::BeginPointSampling(draw);
		draw->AddImage(ImTextureRef(texture), a, b);
		if (point)
			PaletteThumbnails::EndPointSampling(draw);
	}

	// A picture fitted into [a, b] (centred, never bigger than maxScale).
	void DrawFitted(ImDrawList* draw, ImTextureID texture, int w, int h, const ImVec2& a, const ImVec2& b, float maxScale)
	{
		if (!texture || w <= 0 || h <= 0)
			return;
		const float scale = PixelScale((std::min)(maxScale, (std::min)((b.x - a.x) / w, (b.y - a.y) / h)));
		const ImVec2 size(w * scale, h * scale);
		const ImVec2 p(std::floor((a.x + b.x - size.x) * 0.5f), std::floor((a.y + b.y - size.y) * 0.5f));
		Image(draw, texture, p, ImVec2(p.x + size.x, p.y + size.y), scale >= 1.0f);
	}

	// The composed avatar in the box [a, b], feet near the bottom. frameW/frameH: how much of
	// the canvas must fit. Returns where the canvas went (for hit tests), scale 0 when nothing
	// was drawn.
	struct View { ImVec2 origin; float scale = 0.0f; };
	View DrawAvatar(ImDrawList* draw, const ImVec2& a, const ImVec2& b, const Values& v, int pose,
		Cat::Part highlight, float frameW, float frameH)
	{
		View view;
		Cat::Layer layers[3];
		const int count = Cat::Compose(v.icon, v.color, v.accessory1, v.accessory2, pose, layers);
		if (count == 0)
			return view;
		const float bottomPad = (b.y - a.y) * 0.06f;
		// A little past the frame is allowed when it buys a whole size up (a tall hat may touch
		// the top), since in-between sizes make pixel art uneven.
		const float fit = (std::min)((b.x - a.x) / frameW, (b.y - a.y - bottomPad) / frameH);
		view.scale = fit >= 1.0f ? std::floor(fit + 0.2f) : fit;
		view.origin = ImVec2(std::floor((a.x + b.x) * 0.5f - kCentreX * view.scale), std::floor(b.y - bottomPad - kFeetY * view.scale));
		auto at = [&](const ImVec2& p) { return ImVec2(view.origin.x + p.x * view.scale, view.origin.y + p.y * view.scale); };
		const float em = LabUi::Em();

		draw->PushClipRect(a, b, true);
		// The shadow the lobby draws under every avatar.
		draw->AddEllipseFilled(at(ImVec2(kCentreX, kFeetY - 2.0f)), ImVec2(30.0f * view.scale, 6.0f * view.scale), IM_COL32(0, 0, 0, 70));
		for (int i = 0; i < count; ++i)
			if (layers[i].part == highlight)
				draw->AddRectFilled(ImVec2(at(layers[i].min).x - 3.0f * em, at(layers[i].min).y - 3.0f * em),
					ImVec2(at(layers[i].max).x + 3.0f * em, at(layers[i].max).y + 3.0f * em), LabUi::Accent(0.14f), 6.0f * em);
		const bool point = view.scale >= 1.0f;
		if (point)
			PaletteThumbnails::BeginPointSampling(draw);
		for (int i = 0; i < count; ++i)
			draw->AddImage(ImTextureRef(layers[i].texture), at(layers[i].min), at(layers[i].max));
		if (point)
			PaletteThumbnails::EndPointSampling(draw);
		for (int i = 0; i < count; ++i)
			if (layers[i].part == highlight)
				draw->AddRect(ImVec2(at(layers[i].min).x - 3.0f * em, at(layers[i].min).y - 3.0f * em),
					ImVec2(at(layers[i].max).x + 3.0f * em, at(layers[i].max).y + 3.0f * em), LabUi::Accent(0.9f), 6.0f * em, 0, 1.5f * em);
		draw->PopClipRect();
		return view;
	}

	Cat::Part PartUnderMouse(const View& view, const Values& v, int pose)
	{
		if (view.scale <= 0.0f)
			return Cat::Part_None;
		const ImVec2 m = ImGui::GetIO().MousePos;
		return Cat::HitTest(v.icon, v.accessory1, v.accessory2, pose,
			(m.x - view.origin.x) / view.scale, (m.y - view.origin.y) / view.scale);
	}

	// The stage the avatar stands on: a rounded panel with a soft light behind the avatar.
	void DrawStage(ImDrawList* draw, const ImVec2& a, const ImVec2& b, bool hovered)
	{
		const float em = LabUi::Em();
		draw->AddRectFilled(a, b, hovered ? LabUi::RowHover(LabUi::kCardAlpha) : LabUi::Row(LabUi::kCardAlpha), 8.0f * em);
		const ImVec2 c((a.x + b.x) * 0.5f, a.y + (b.y - a.y) * 0.55f);
		const float r = (std::min)(b.x - a.x, b.y - a.y) * 0.42f;
		for (int i = 0; i < 4; ++i)
			draw->AddCircleFilled(c, r * (1.0f - i * 0.2f), LabUi::Accent(0.035f), 48);
		draw->AddLine(ImVec2(a.x + 12.0f * em, b.y - (b.y - a.y) * 0.06f), ImVec2(b.x - 12.0f * em, b.y - (b.y - a.y) * 0.06f), LabUi::Line(0.6f));
	}

	// The live picture: hover names the part under the mouse, a click opens the picker on it.
	// Returns the tab to open, or -1.
	int DrawPreview(const char* id, const Values& v, const ImVec2& size, bool inPicker)
	{
		const float em = LabUi::Em();
		const ImVec2 a = ImGui::GetCursorScreenPos();
		const ImVec2 b(a.x + size.x, a.y + size.y);
		ImGui::InvisibleButton(id, size);
		const bool hovered = ImGui::IsItemHovered();
		const bool clicked = ImGui::IsItemClicked(ImGuiMouseButton_Left);
		ImDrawList* draw = ImGui::GetWindowDrawList();
		DrawStage(draw, a, b, hovered && !inPicker);

		if (!Cat::Settled())
		{
			const std::string loading = L("Loading the game's avatar pictures...");
			const ImVec2 t = ImGui::CalcTextSize(loading.c_str(), nullptr, false, size.x - 20.0f * em);
			draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(a.x + (size.x - t.x) * 0.5f, a.y + (size.y - t.y) * 0.5f),
				LabUi::Faint(), loading.c_str(), nullptr, size.x - 20.0f * em);
			return -1;
		}
		if (!Cat::Available())
		{
			const std::string missing = L("The game's avatar pictures could not be read.");
			draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(a.x + 10.0f * em, a.y + 10.0f * em),
				LabUi::Faint(), missing.c_str(), nullptr, size.x - 20.0f * em);
			return -1;
		}

		// In the picker, the option under the mouse is tried on.
		const int frame = ImGui::GetFrameCount();
		const bool trying = inPicker && g_tryOnFrame >= frame - 1 && g_tryOn != v;
		const Values shown = trying ? g_tryOn : v;
		const int pose = PoseNow();

		// Which part the mouse is on: hit-tested against last frame's layout, which is this
		// frame's too unless something changed under the mouse.
		static View s_lastView[2];
		Cat::Part part = Cat::Part_None;
		if (hovered && !trying)
			part = PartUnderMouse(s_lastView[inPicker ? 1 : 0], shown, pose);
		s_lastView[inPicker ? 1 : 0] = DrawAvatar(draw, a, b, shown, pose, part, inPicker ? 150.0f : 176.0f, 170.0f);

		// A caption at the bottom: what the mouse is on, or what is being tried on.
		std::string caption;
		if (trying)
			caption = L("Trying it on - click to wear it");
		else if (part == Cat::Part_Body)
		{
			// The card's picture is narrow: the name there, what a click does in a tooltip.
			caption = inPicker ? FormatText(L("%s - click to change the character").c_str(), CharacterName(shown.icon).c_str())
				: CharacterName(shown.icon);
			if (!inPicker)
				ImGui::SetTooltip("%s", L("Click to change the character").c_str());
		}
		else if (part == Cat::Part_Accessory1 || part == Cat::Part_Accessory2)
		{
			const int slot = part == Cat::Part_Accessory1 ? 1 : 2;
			const std::string name = AccessoryName(slot == 1 ? shown.accessory1 : shown.accessory2);
			caption = inPicker ? FormatText(L("%s - click to change accessory %d").c_str(), name.c_str(), slot) : name;
			if (!inPicker)
				ImGui::SetTooltip("%s", FormatText(L("Click to change accessory %d").c_str(), slot).c_str());
		}
		else if (hovered && !inPicker)
			caption = L("Click a part to change it");
		if (!caption.empty())
		{
			const ImVec2 t = ImGui::CalcTextSize(caption.c_str());
			const float w = (std::min)(t.x + 16.0f * em, size.x - 12.0f * em);
			const ImVec2 ca(a.x + (size.x - w) * 0.5f, b.y - t.y - 14.0f * em);
			draw->AddRectFilled(ca, ImVec2(ca.x + w, ca.y + t.y + 6.0f * em), LabUi::Panel(0.92f), 5.0f * em);
			LabUi::TextEllipsis(draw, ImVec2(ca.x + 8.0f * em, ca.y + 3.0f * em), ca.x + w - 8.0f * em, caption.c_str(), trying ? LabUi::Accent() : LabUi::Text());
		}

		if (clicked)
		{
			if (part != Cat::Part_None)
				return TabOfPart(part);
			if (!inPicker)
				return Tab_Character;
		}
		return -1;
	}

	// A small chevron pointing right.
	void Chevron(ImDrawList* draw, const ImVec2& c, float s, ImU32 colour)
	{
		draw->AddLine(ImVec2(c.x - s * 0.25f, c.y - s * 0.5f), ImVec2(c.x + s * 0.25f, c.y), colour, 1.5f * LabUi::Em());
		draw->AddLine(ImVec2(c.x + s * 0.25f, c.y), ImVec2(c.x - s * 0.25f, c.y + s * 0.5f), colour, 1.5f * LabUi::Em());
	}

	// The four colour swatches; a click wears that colour. Drawn over a row, so they take the
	// mouse before it.
	void DrawSwatches(const ImVec2& at, const Values& v, float d)
	{
		const float em = LabUi::Em();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ImVec2 back = ImGui::GetCursorScreenPos();
		for (int c = 0; c < Cat::kColours; ++c)
		{
			const ImVec2 p(at.x + c * (d + 6.0f * em), at.y);
			ImGui::SetCursorScreenPos(p);
			ImGui::PushID(c);
			const bool pressed = ImGui::InvisibleButton("##swatch", ImVec2(d, d));
			const bool hovered = ImGui::IsItemHovered();
			ImGui::PopID();
			const ImVec2 centre(p.x + d * 0.5f, p.y + d * 0.5f);
			ImU32 colour = Cat::ColourSwatch(v.icon, c);
			if (!colour)
				colour = LabUi::Field();
			draw->AddCircleFilled(centre, d * 0.5f - 1.0f * em, colour, 24);
			if (c == v.color)
				draw->AddCircle(centre, d * 0.5f + 1.5f * em, LabUi::Accent(), 24, 2.0f * em);
			else if (hovered)
				draw->AddCircle(centre, d * 0.5f + 1.0f * em, LabUi::Text(0.8f), 24, 1.5f * em);
			if (hovered)
				LabUi::ItemTip(ColourName(c).c_str());
			if (pressed && c != v.color)
			{
				Values next = v;
				next.color = c;
				Pick(next);
			}
		}
		ImGui::SetCursorScreenPos(back);
	}

	// One part of the avatar as a row: its picture, what it is, and the option it has on.
	// Returns true when clicked (the swatches of the colour row take their own clicks).
	bool PartRow(int tab, const Values& v, float width, bool selected)
	{
		const float em = LabUi::Em();
		const float h = 44.0f * em;
		const ImVec2 a = ImGui::GetCursorScreenPos();
		const ImVec2 b(a.x + width, a.y + h);
		ImGui::PushID(tab);
		ImGui::SetNextItemAllowOverlap();
		const bool pressed = ImGui::InvisibleButton("##part", ImVec2(width, h));
		const bool hovered = ImGui::IsItemHovered();
		ImGui::PopID();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		draw->AddRectFilled(a, b, selected ? LabUi::Accent(0.22f) : hovered ? LabUi::RowHover(LabUi::kCardAlpha) : LabUi::Row(LabUi::kCardAlpha), 7.0f * em);
		if (selected)
			draw->AddRect(a, b, LabUi::Accent(0.9f), 7.0f * em, 0, 1.5f * em);

		// The picture, in a square at the left.
		const float pad = 5.0f * em;
		const ImVec2 pa(a.x + pad, a.y + pad), pb(a.x + h - pad, b.y - pad);
		draw->AddRectFilled(pa, pb, LabUi::Field(0.7f), 5.0f * em);
		int w = 0, ph = 0;
		if (tab == Tab_Character || tab == Tab_Colour)
		{
			if (ImTextureID t = Cat::BodyPicture(v.icon, v.color, Cat::Pose_Stand, &w, &ph))
				DrawFitted(draw, t, w, ph, ImVec2(pa.x + 1.0f * em, pa.y + 1.0f * em), ImVec2(pb.x - 1.0f * em, pb.y - 1.0f * em), 1.0f);
		}
		else
		{
			const int id = tab == Tab_Accessory1 ? v.accessory1 : v.accessory2;
			ImTextureID t = id > 0 ? Cat::AccessoryPicture(id, &w, &ph) : 0;
			if (t)
				DrawFitted(draw, t, w, ph, ImVec2(pa.x + 2.0f * em, pa.y + 2.0f * em), ImVec2(pb.x - 2.0f * em, pb.y - 2.0f * em), 1.0f);
			else
				LabUi::DrawIcon(draw, LabUi::Icon_Block, ImVec2((pa.x + pb.x) * 0.5f, (pa.y + pb.y) * 0.5f), 14.0f * em, LabUi::Faint());
		}

		// What it is, and what is on.
		const float lineH = ImGui::GetTextLineHeight();
		const float textX = a.x + h + 4.0f * em;
		const float right = b.x - 18.0f * em - (tab == Tab_Colour ? 4.0f * (14.0f + 6.0f) * em : 0.0f);
		const float top = a.y + (h - lineH * 2.0f - 2.0f * em) * 0.5f;
		LabUi::TextEllipsis(draw, ImVec2(textX, top), right, TabName(tab).c_str(), LabUi::Faint());
		std::string value;
		switch (tab)
		{
		case Tab_Character: value = CharacterName(v.icon); break;
		case Tab_Colour: value = ColourName(v.color); break;
		case Tab_Accessory1: value = AccessoryName(v.accessory1); break;
		default: value = AccessoryName(v.accessory2); break;
		}
		LabUi::TextEllipsis(draw, ImVec2(textX, top + lineH + 2.0f * em), right, value.c_str(), LabUi::Text());
		Chevron(draw, ImVec2(b.x - 10.0f * em, (a.y + b.y) * 0.5f), 10.0f * em, hovered || selected ? LabUi::Text() : LabUi::Faint());

		if (tab == Tab_Colour)
		{
			const float d = 14.0f * em;
			DrawSwatches(ImVec2(b.x - 20.0f * em - 4.0f * d - 3.0f * 6.0f * em, (a.y + b.y - d) * 0.5f), v, d);
		}
		ImGui::SetCursorScreenPos(ImVec2(a.x, b.y));
		ImGui::Dummy(ImVec2(width, 0.0f));
		return pressed;
	}

	// Where the set applies, said under the picture.
	void DrawStatus(float width)
	{
		const float em = LabUi::Em();
		LobbyAvatarManager& manager = LobbyAvatarManager::GetInstance();
		ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width);
		if (manager.InNetworkMode())
		{
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Good()));
			ImGui::TextWrapped("%s", L("In network mode: this is the avatar you have on now.").c_str());
			ImGui::PopStyleColor();
		}
		else if (Settings::settingsIni.rememberLobbyAvatar)
		{
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Soft()));
			ImGui::TextWrapped("%s", L("Not in network mode yet: you get this avatar when you connect.").c_str());
			ImGui::PopStyleColor();
		}
		else
		{
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Gold()));
			ImGui::TextWrapped("%s", L("Not in network mode yet, and 'keep next launch' is off: turn it on to get this avatar when you connect.").c_str());
			ImGui::PopStyleColor();
		}
		ImGui::PopTextWrapPos();
		(void)em;
	}

	void RememberSwitch()
	{
		const float em = LabUi::Em();
		static bool rememberAvatar = Settings::settingsIni.rememberLobbyAvatar;
		rememberAvatar = Settings::settingsIni.rememberLobbyAvatar;
		const std::string keep = L("keep next launch");
		ImGui::AlignTextToFramePadding();
		ImGui::TextDisabled("%s", keep.c_str());
		ImGui::SameLine(0.0f, 8.0f * em);
		ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (ImGui::GetFrameHeight() - 15.0f * em) * 0.5f);
		if (LabUi::Switch("##remember_avatar", &rememberAvatar, 28.0f / 34.0f))
		{
			Settings::settingsIni.rememberLobbyAvatar = rememberAvatar;
			Settings::changeSetting("RememberLobbyAvatar", rememberAvatar ? "1" : "0");
			if (rememberAvatar)
				LobbyAvatarManager::GetInstance().OnUserEdited();
		}
		LabUi::ItemTip(L("The game only saves the accessories its own equip menu offers, so the hidden ones are gone every time you relaunch. With this on, whatever you last had equipped is re-applied when you connect to network mode.").c_str());
	}

	float RememberSwitchWidth()
	{
		const float em = LabUi::Em();
		return ImGui::CalcTextSize(L("keep next launch").c_str()).x + 8.0f * em + 28.0f * em;
	}

	// ---- The picker ----

	struct Grid
	{
		float cellW = 0.0f, cellH = 0.0f, picH = 0.0f, gap = 0.0f;
		int columns = 1, drawn = 0;
	};

	Grid MakeGrid(float minCellW, float picRatio, int nameLines)
	{
		const float em = LabUi::Em();
		Grid g;
		g.gap = 6.0f * em;
		const float avail = ImGui::GetContentRegionAvail().x;
		g.columns = (std::max)(1, (int)((avail + g.gap) / (minCellW + g.gap)));
		g.cellW = std::floor((avail - g.gap * (g.columns - 1)) / g.columns);
		g.picH = std::floor(g.cellW * picRatio);
		g.cellH = g.picH + nameLines * ImGui::GetTextLineHeight() + 12.0f * em;
		return g;
	}

	// One option: a picture, its name under it, selected = the one on now. pill: a short note
	// at the top left of the picture. Returns true when clicked; *hovered when the mouse is on it.
	template <typename DrawPicture>
	bool OptionTile(Grid& g, int id, const std::string& name, bool selected, const char* pill, bool* hovered, DrawPicture drawPicture)
	{
		const float em = LabUi::Em();
		if (g.drawn % g.columns != 0)
			ImGui::SameLine(0.0f, g.gap);
		++g.drawn;
		const ImVec2 a = ImGui::GetCursorScreenPos();
		const ImVec2 b(a.x + g.cellW, a.y + g.cellH);
		ImGui::PushID(id);
		const bool pressed = ImGui::InvisibleButton("##option", ImVec2(g.cellW, g.cellH));
		*hovered = ImGui::IsItemHovered();
		ImGui::PopID();
		if (!ImGui::IsRectVisible(a, b))
			return pressed;
		ImDrawList* draw = ImGui::GetWindowDrawList();
		draw->AddRectFilled(a, b, selected ? LabUi::Accent(0.22f) : *hovered ? LabUi::RowHover(LabUi::kCardAlpha) : LabUi::Row(LabUi::kCardAlpha), 7.0f * em);
		if (selected)
			draw->AddRect(a, b, LabUi::Accent(0.9f), 7.0f * em, 0, 1.5f * em);
		const ImVec2 pa(a.x + 5.0f * em, a.y + 5.0f * em), pb(b.x - 5.0f * em, a.y + 5.0f * em + g.picH - 4.0f * em);
		draw->AddRectFilled(pa, pb, LabUi::Field(selected ? 0.35f : 0.55f), 5.0f * em);
		drawPicture(draw, pa, pb);
		if (pill && pill[0])
		{
			const ImVec2 t = ImGui::CalcTextSize(pill);
			const ImVec2 qa(pa.x + 3.0f * em, pa.y + 3.0f * em);
			draw->AddRectFilled(qa, ImVec2(qa.x + t.x + 10.0f * em, qa.y + t.y + 4.0f * em), LabUi::Panel(0.9f), 4.0f * em);
			draw->AddText(ImVec2(qa.x + 5.0f * em, qa.y + 2.0f * em), LabUi::Soft(), pill);
		}
		// The name, wrapped to two lines at most.
		const float textW = g.cellW - 12.0f * em;
		const ImVec2 textPos(a.x + 6.0f * em, pb.y + 4.0f * em);
		draw->PushClipRect(ImVec2(a.x, textPos.y), ImVec2(b.x, b.y - 2.0f * em), true);
		const ImVec2 size = ImGui::CalcTextSize(name.c_str(), nullptr, false, textW);
		draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(a.x + (g.cellW - size.x) * 0.5f, textPos.y),
			selected || *hovered ? LabUi::Text() : LabUi::Soft(), name.c_str(), nullptr, textW);
		draw->PopClipRect();
		return pressed;
	}

	void SectionTitle(const std::string& title, const std::string& desc)
	{
		const float em = LabUi::Em();
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(title.c_str());
		if (!desc.empty())
		{
			ImGui::SameLine(0.0f, 10.0f * em);
			const ImVec2 pos = ImGui::GetCursorScreenPos();
			const float maxX = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x - 230.0f * em;
			LabUi::TextEllipsis(ImGui::GetWindowDrawList(), ImVec2(pos.x, pos.y + ImGui::GetStyle().FramePadding.y), maxX, desc.c_str(), LabUi::Faint());
			ImGui::Dummy(ImVec2(1.0f, ImGui::GetFrameHeight()));
		}
	}

	void DrawCharacterGrid(const Values& v)
	{
		const float em = LabUi::Em();
		Grid g = MakeGrid(104.0f * em, 1.15f, 1);
		int shown = 0;
		for (int icon = 0; icon < Cat::kCharacters; ++icon)
		{
			const std::string name = CharacterName(icon);
			if (!Matches(name, g_search))
				continue;
			++shown;
			bool hovered = false;
			const bool pressed = OptionTile(g, icon, name, icon == v.icon, nullptr, &hovered, [&](ImDrawList* draw, const ImVec2& a, const ImVec2& b) {
				int w = 0, h = 0;
				if (ImTextureID t = Cat::BodyPicture(icon, v.color, Cat::Pose_Stand, &w, &h))
					DrawFitted(draw, t, w, h, ImVec2(a.x + 2.0f * em, a.y + 2.0f * em), ImVec2(b.x - 2.0f * em, b.y - 2.0f * em), 2.0f);
			});
			Values next = v;
			next.icon = icon;
			if (hovered)
			{
				g_tryOn = next;
				g_tryOnFrame = ImGui::GetFrameCount();
			}
			if (pressed && icon != v.icon)
				Pick(next);
		}
		if (shown == 0)
			ImGui::TextDisabled("%s", L("No avatar has that in its name.").c_str());
	}

	void DrawColourGrid(const Values& v)
	{
		const float em = LabUi::Em();
		Grid g = MakeGrid(150.0f * em, 1.25f, 1);
		const int pose = PoseNow();
		for (int c = 0; c < Cat::kColours; ++c)
		{
			bool hovered = false;
			Values next = v;
			next.color = c;
			const bool pressed = OptionTile(g, c, ColourName(c), c == v.color, nullptr, &hovered, [&](ImDrawList* draw, const ImVec2& a, const ImVec2& b) {
				DrawAvatar(draw, a, b, next, pose, Cat::Part_None, 176.0f, 170.0f);
				if (ImU32 swatch = Cat::ColourSwatch(v.icon, c))
					draw->AddCircleFilled(ImVec2(b.x - 10.0f * em, a.y + 10.0f * em), 5.0f * em, swatch, 16);
			});
			if (hovered)
			{
				g_tryOn = next;
				g_tryOnFrame = ImGui::GetFrameCount();
			}
			if (pressed && c != v.color)
				Pick(next);
		}
	}

	void DrawAccessoryGrid(const Values& v, int slot)
	{
		const float em = LabUi::Em();
		Grid g = MakeGrid(104.0f * em, 0.9f, 2);
		const int worn = slot == 0 ? v.accessory1 : v.accessory2;
		const int other = slot == 0 ? v.accessory2 : v.accessory1;
		const std::string otherPill = FormatText(L("on slot %d").c_str(), slot == 0 ? 2 : 1);
		int shown = 0;
		for (int id : Cat::AccessoryIds())
		{
			const std::string name = AccessoryName(id);
			if (!Matches(name, g_search))
				continue;
			++shown;
			bool hovered = false;
			const bool pressed = OptionTile(g, id, name, id == worn, id > 0 && id == other ? otherPill.c_str() : nullptr, &hovered,
				[&](ImDrawList* draw, const ImVec2& a, const ImVec2& b) {
					int w = 0, h = 0;
					ImTextureID t = id > 0 ? Cat::AccessoryPicture(id, &w, &h) : 0;
					if (t)
						DrawFitted(draw, t, w, h, ImVec2(a.x + 4.0f * em, a.y + 4.0f * em), ImVec2(b.x - 4.0f * em, b.y - 4.0f * em), 2.0f);
					else
						LabUi::DrawIcon(draw, LabUi::Icon_Block, ImVec2((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f), 22.0f * em, LabUi::Faint());
				});
			Values next = v;
			(slot == 0 ? next.accessory1 : next.accessory2) = id;
			if (hovered)
			{
				g_tryOn = next;
				g_tryOnFrame = ImGui::GetFrameCount();
			}
			if (pressed && id != worn)
				Pick(next);
		}
		if (shown == 0)
			ImGui::TextDisabled("%s", L("No accessory has that in its name.").c_str());
	}

	void DrawPicker()
	{
		const float em = LabUi::Em();
		static ImVec2 s_size(0.0f, 0.0f);
		if (s_size.x <= 0.0f)
		{
			const ImVec2 display = ImGui::GetIO().DisplaySize;
			s_size = ImVec2((std::min)(1000.0f * em, display.x * 0.92f), (std::min)(760.0f * em, display.y * 0.9f));
		}
		if (!LabUi::BeginPicker(kPickerId, &s_size))
			return;
		// Solid: the card it opens over is busy (its text showed through), and the pictures
		// read better on a plain ground.
		{
			ImGuiWindow* window = ImGui::GetCurrentWindow();
			window->DrawList->AddRectFilled(window->Pos, ImVec2(window->Pos.x + window->Size.x, window->Pos.y + window->Size.y),
				LabUi::Panel(1.0f), ImGui::GetStyle().PopupRounding);
		}
		g_pickerFrame = ImGui::GetFrameCount();
		const bool esc = ImGui::IsKeyPressed(ImGuiKey_Escape, false);
		if (ImGui::IsWindowAppearing())
			g_search[0] = 0;
		const Values v = Current();

		// Title line: the name, what this is, and close.
		const float closeW = ImGui::GetFrameHeight();
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(L("Lobby avatar").c_str());
		ImGui::SameLine(0.0f, 10.0f * em);
		{
			const ImVec2 pos = ImGui::GetCursorScreenPos();
			LabUi::TextEllipsis(ImGui::GetWindowDrawList(), ImVec2(pos.x, pos.y + ImGui::GetStyle().FramePadding.y),
				ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x - closeW - 10.0f * em,
				L("the little you who walks around the network lobby, as the game draws it").c_str(), LabUi::Faint());
			ImGui::Dummy(ImVec2(1.0f, ImGui::GetFrameHeight()));
		}
		LabUi::SameLineRight(closeW);
		bool close = LabUi::IconButton("##avatar_close", LabUi::Icon_Close, closeW, LabUi::Text(), L("Close").c_str(), false);
		ImGui::Dummy(ImVec2(1.0f, 2.0f * em));

		// Left: the picture and the four parts.
		const float leftW = (std::min)(330.0f * em, ImGui::GetContentRegionAvail().x * 0.4f);
		ImGui::BeginChild("##avatar_left", ImVec2(leftW, 0.0f), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar);
		{
			const float rowsH = 4.0f * (44.0f + 2.0f) * em + 9.0f * ImGui::GetStyle().ItemSpacing.y + 8.0f * em;
			const float statusH = 2.0f * ImGui::GetTextLineHeightWithSpacing() + ImGui::GetFrameHeightWithSpacing() + 2.0f * ImGui::GetStyle().ItemSpacing.y + 6.0f * em;
			const float previewH = (std::max)(160.0f * em, ImGui::GetContentRegionAvail().y - rowsH - statusH);
			const int tab = DrawPreview("##avatar_big", v, ImVec2(leftW, previewH), true);
			if (tab >= 0)
				g_tab = tab;
			ImGui::Dummy(ImVec2(1.0f, 4.0f * em));
			for (int t = 0; t < Tab_Count; ++t)
			{
				if (PartRow(t, v, leftW, t == g_tab))
					g_tab = t;
				ImGui::Dummy(ImVec2(1.0f, 2.0f * em));
			}
			ImGui::Dummy(ImVec2(1.0f, 2.0f * em));
			DrawStatus(leftW);
			if (!LobbyAvatarManager::GetInstance().InNetworkMode())
				RememberSwitch();
		}
		ImGui::EndChild();

		ImGui::SameLine(0.0f, 12.0f * em);

		// Right: every option of the part chosen.
		ImGui::BeginChild("##avatar_right", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar);
		{
			std::string desc;
			switch (g_tab)
			{
			case Tab_Character: desc = FormatText(L("%d avatars, in the game's order").c_str(), Cat::kCharacters); break;
			case Tab_Colour: desc = L("the four colors every avatar comes in"); break;
			default: desc = L("every accessory, the ones the game's menu hides too"); break;
			}
			SectionTitle(TabName(g_tab), desc);
			if (g_tab != Tab_Colour)
			{
				const float searchW = 210.0f * em;
				LabUi::SameLineRight(searchW);
				ImGui::SetNextItemWidth(searchW);
				ImGui::InputTextWithHint("##avatar_search", L("Search by name...").c_str(), g_search, sizeof(g_search));
			}
			const ImVec2 r = ImGui::GetCursorScreenPos();
			ImGui::GetWindowDrawList()->AddLine(r, ImVec2(r.x + ImGui::GetContentRegionAvail().x, r.y), LabUi::Line());
			ImGui::Dummy(ImVec2(1.0f, 4.0f * em));

			ImGui::BeginChild("##avatar_options", ImVec2(0.0f, -(ImGui::GetFrameHeight() + 10.0f * em)), ImGuiChildFlags_None);
			if (!Cat::Settled())
				ImGui::TextDisabled("%s", L("Loading the game's avatar pictures...").c_str());
			else if (g_tab == Tab_Character)
				DrawCharacterGrid(v);
			else if (g_tab == Tab_Colour)
				DrawColourGrid(v);
			else
				DrawAccessoryGrid(v, g_tab == Tab_Accessory1 ? 0 : 1);
			ImGui::EndChild();

			ImGui::Dummy(ImVec2(1.0f, 4.0f * em));
			const std::string done = L("Done");
			const float doneW = ImGui::CalcTextSize(done.c_str()).x + 36.0f * em;
			LabUi::SameLineRight(doneW);
			ImGui::SetCursorPosX(ImGui::GetCursorPosX());
			if (LabUi::Button(done.c_str(), true, false))
				close = true;
		}
		ImGui::EndChild();

		if (close || esc)
			ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
	}

	void RegisterTestCommands()
	{
		static bool s_done = false;
		if (s_done || !TestLink::TestCopy())
			return;
		s_done = true;
		// "avatar.maker <tab>": opens the picker on a part (0 character, 1 colour, 2/3 accessory).
		TestLink::RegisterCommand("avatar.maker", [](const std::string& args) {
			g_openRequest = (std::max)(0, (std::min)(Tab_Count - 1, atoi(args.c_str())));
		});
		// "avatar.pick <icon> <colour> <acc1> <acc2>": what a click in the picker does.
		TestLink::RegisterCommand("avatar.pick", [](const std::string& args) {
			Values v;
			if (sscanf_s(args.c_str(), "%d %d %d %d", &v.icon, &v.color, &v.accessory1, &v.accessory2) == 4)
				LobbyAvatarManager::GetInstance().Choose(v);
		});
	}
}

bool PickerOpen()
{
	return ImGui::GetFrameCount() - g_pickerFrame <= 1;
}

void DrawCard()
{
	RegisterTestCommands();
	Cat::Preload();
	const float em = LabUi::Em();
	const Values v = Current();

	LabUi::BeginCard("##avatar");
	LabUi::CardTitle(L("Lobby avatar").c_str());
	LabUi::SameLineRight(RememberSwitchWidth());
	RememberSwitch();

	// The picture on the left, the four parts beside it.
	const float avail = ImGui::GetContentRegionAvail().x;
	const float previewW = (std::min)(190.0f * em, avail * 0.4f);
	const float rowsW = (std::min)(380.0f * em, avail - previewW - 12.0f * em);
	const float rowsH = 4.0f * 44.0f * em + 3.0f * 4.0f * em;
	int open = DrawPreview("##avatar_preview", v, ImVec2(previewW, rowsH), false);
	ImGui::SameLine(0.0f, 12.0f * em);
	ImGui::BeginGroup();
	for (int t = 0; t < Tab_Count; ++t)
	{
		if (PartRow(t, v, rowsW, false))
			open = t;
		if (t + 1 < Tab_Count)
			ImGui::Dummy(ImVec2(1.0f, 0.0f));
	}
	ImGui::EndGroup();
	ImGui::Dummy(ImVec2(1.0f, 2.0f * em));
	DrawStatus(avail);

	if (g_openRequest >= 0)
	{
		open = g_openRequest;
		g_openRequest = -1;
	}
	if (open >= 0)
	{
		g_tab = open;
		ImGui::OpenPopup(kPickerId);
	}
	DrawPicker();
	LabUi::EndCard();
}
}
