#include "ReplayAiWindow.h"
#include "DbTheme.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Widget/SteamUserMenu.h"

#include "Core/Localization.h"
#include "Core/utils.h"
#include "Core/logger.h"
#include "Core/interfaces.h"
#include "Palette/PaletteManager.h"
#include "Game/ReplayAi/BotBuilder.h"
#include "Core/NativeFileDialog.h"
#include "Game/ReplayAi/BotData.h"
#include "Game/ReplayAi/BotList.h"
#include "Game/ReplayAi/BotPackage.h"
#include "Game/ReplayAi/BotRuntime.h"
#include "Game/ReplayAi/BotTiming.h"
#include "Game/ReplayAi/BotTrainer.h"
#include "Game/ReplayAi/BotPipeline.h"
#include "Game/ReplayAi/ReplayBrowser.h"
#include "Game/ReplayAi/ReplayDb.h"
#include "Game/ReplayAi/ReplayStats.h"
#include "Game/ReplayFiles/ReplayLibrary.h"
#include "Overlay/Seasonal.h"
#include "Overlay/Window/ReplayStatsView.h"
#include "Game/characters.h"
#include "Overlay/SteamAvatars.h"
#include "Overlay/imgui_utils.h"
#include "Network/TestLink.h"
#include "Palette/NativePalettes.h"
#include "Core/BackgroundIo.h"
#include "Palette/PaletteThumbnails.h"
#include "Palette/impl_format.h"
#include "Overlay/OffscreenImage.h"
#ifdef BBCF_DEV_TOOLS
#endif

#include "imgui.h"
#include "imgui_internal.h"

#include <Windows.h>
#include <algorithm>
#include <atomic>
#include <map>
#include <set>
#include <mutex>
#include <thread>
#include <cstddef>
#include <cstdio>
#include <string>
#include <vector>

extern const char* implTemplates[];


// The bot's heading, or the side driver's while one is active (BotRuntime.h).
static std::string DriverHeading(bool playing, const std::string& usual)
{
	BotRuntime::SideDriver* driver = BotRuntime::GetSideDriver();
	const char* text = driver && driver->Active() ? driver->Heading(playing) : nullptr;
	return text ? std::string(text) : usual;
}

namespace
{
	constexpr int kMaxCharacters = 40;
	// Held-out accuracy climbs steeply to ~400 replays of one matchup and flattens after
	// (the Ghost Bots development notes "Learning curve").
	constexpr int kRecommended = 500;
	// An all-rounder (every matchup at once): per matchup. 100 is where a matchup starts playing
	// from its own replays only (BotRuntime matchupOnlyMin), which tested better than borrowing
	// from the other matchups (84.3 vs 82.7 overall); 100 -> 200 was the largest single gain of
	// the replay-count curve (79.5 -> 82.6). the Ghost Bots development notes, "How many replays a bot needs".
	constexpr int kRecommendedPerMatchup = 200;
	constexpr int kMatchupOnlyMin = 100;
	// A few matchups picked by hand: each is played from its own replays (100+), so each learns
	// like a one-matchup bot, whose curve kept rising to about 400 (the Ghost Bots development notes, "Learning
	// curve"); fewer characters also leaves the time for it.
	constexpr int kRecommendedPickedMatchup = 400;

	ImVec4 Muted() { return DbTheme::P().textFaint; }
	ImVec4 Accent() { return DbTheme::P().accent; }
	ImVec4 Good() { return DbTheme::P().good; }
	ImVec4 Bad() { return DbTheme::P().bad; }
	ImVec4 Warn() { return DbTheme::P().gold; }

	// A dialog's title row (the mod's redesigned dialogs): the icon on a tinted square, the title.
	void DialogTitle(LabUi::Icon icon, const std::string& title, const ImVec4& tint)
	{
		const float em = LabUi::Em();
		const float side = ImGui::GetFrameHeight();
		const ImVec2 p = ImGui::GetCursorScreenPos();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		draw->AddRectFilled(p, ImVec2(p.x + side, p.y + side), ImGui::GetColorU32(ImVec4(tint.x, tint.y, tint.z, 0.18f)), 6.0f * em);
		LabUi::DrawIcon(draw, icon, ImVec2(p.x + side * 0.5f, p.y + side * 0.5f), side * 0.6f, ImGui::GetColorU32(tint));
		ImGui::Dummy(ImVec2(side, side));
		ImGui::SameLine(0, 10.0f * em);
		LabUi::PushFontPx(ImGui::GetFontSize() * 1.15f);
		ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (side - ImGui::GetFontSize()) * 0.5f);
		ImGui::TextUnformatted(title.c_str());
		ImGui::PopFont();
		ImGui::Dummy(ImVec2(0, 2.0f * em));
	}

	// A round choice of several (LabUi's look): a ring, filled with the accent when picked.
	bool Radio(const char* label, bool active)
	{
		const float em = LabUi::Em();
		const float h = ImGui::GetFrameHeight();
		const float r = 7.0f * em;
		const ImVec2 ts = ImGui::CalcTextSize(label, nullptr, true);
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		ImGui::PushID(label);
		const bool pressed = ImGui::InvisibleButton("##radio", ImVec2(r * 2 + 8.0f * em + ts.x, h));
		ImGui::PopID();
		const bool hovered = ImGui::IsItemHovered();
		const bool off = (GImGui->CurrentItemFlags & ImGuiItemFlags_Disabled) != 0;
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ImVec2 c(pos.x + r, pos.y + h * 0.5f);
		draw->AddCircleFilled(c, r, active ? LabUi::Accent(off ? 0.4f : 1.0f) : hovered ? LabUi::FieldHover() : LabUi::Field(), 20);
		if (!active)
			draw->AddCircle(c, r, LabUi::Faint(0.7f), 20, 1.0f);
		else
			draw->AddCircleFilled(c, r * 0.4f, IM_COL32(255, 255, 255, 255), 12);
		draw->AddText(ImVec2(pos.x + r * 2 + 8.0f * em, pos.y + (h - ts.y) * 0.5f), off ? LabUi::Faint() : LabUi::Text(), label, ImGui::FindRenderedTextEnd(label));
		return pressed && !off;
	}

	// A checkbox with its words (LabUi's look).
	bool CheckLabel(const char* label, bool* value)
	{
		ImGui::PushID(label);
		bool changed = LabUi::Check("##check", value, nullptr);
		ImGui::PopID();
		ImGui::SameLine(0, 8.0f * LabUi::Em());
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(label, ImGui::FindRenderedTextEnd(label));
		if (ImGui::IsItemClicked())
		{
			*value = !*value;
			changed = true;
		}
		return changed;
	}

	std::string Commas(long long v)
	{
		std::string s = std::to_string(v < 0 ? -v : v);
		for (int i = (int)s.size() - 3; i > 0; i -= 3)
			s.insert((size_t)i, ",");
		return v < 0 ? "-" + s : s;
	}

	std::string Duration(double seconds)
	{
		char buf[64];
		if (seconds < 60)
			sprintf_s(buf, L("%d s").c_str(), (int)(seconds + 0.5));
		else if (seconds < 3600)
			sprintf_s(buf, L("%d min").c_str(), (int)(seconds / 60 + 0.5));
		else
			sprintf_s(buf, L("%d h %02d min").c_str(), (int)(seconds / 3600), (int)((int)seconds % 3600 / 60));
		return buf;
	}

	// "Tue, 10 Nov 2026 02:43:42 GMT" -> "10 Nov 2026"
	std::string ShortDate(const std::string& d)
	{
		const size_t comma = d.find(", ");
		if (comma == std::string::npos || d.size() < comma + 13)
			return d;
		return d.substr(comma + 2, 11);
	}

	std::string CharName(int c) { return c >= 0 ? getCharacterNameByIndexA(c) : std::string(); }

	void Heading(const char* text, float scale = 1.3f)
	{
		LabUi::PushFontPx(ImGui::GetFontSize() * scale);
		ImGui::TextUnformatted(text);
		ImGui::PopFont();
	}

	// A card: rounded, bordered, sized to its content.
	bool BeginCard(const char* id)
	{
		ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 6.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12, 10));
		const bool open = ImGui::BeginChild(id, ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding);
		ImGui::PopStyleVar(2);
		return open;
	}

	void EndCard()
	{
		ImGui::EndChild();
		ImGui::Dummy(ImVec2(0, 4));
	}

	// Card title with its step number in a circle; done steps get a check mark colour.
	void StepTitle(int number, const char* title, bool done)
	{
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const float size = ImGui::GetFontSize() * 1.3f;
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const ImVec2 center(p.x + size * 0.5f, p.y + size * 0.5f);
		draw->AddCircleFilled(center, size * 0.5f, ImGui::GetColorU32(done ? Good() : Accent()));
		char num[4];
		sprintf_s(num, "%d", number);
		const ImVec2 ts = ImGui::CalcTextSize(num);
		draw->AddText(ImVec2(center.x - ts.x * 0.5f, center.y - ts.y * 0.5f), IM_COL32(255, 255, 255, 255), num);
		ImGui::Dummy(ImVec2(size, size));
		ImGui::SameLine(0, 8);
		LabUi::PushFontPx(ImGui::GetFontSize() * 1.25f);
		ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (size - ImGui::GetFontSize()) * 0.5f);
		ImGui::TextUnformatted(title);
		ImGui::PopFont();
	}

	// The character's idle sprite (the palette editor's thumbnails), in `colours` (a palette's
	// file0, cached under `key`) or its first colour, fitted into a box and standing on its
	// bottom edge. A plain tile with the initials when this build has no sprite for the character.
	void DrawCharacterIcon(ImDrawList* draw, int c, ImVec2 min, ImVec2 max, const char* colours = nullptr, const std::string& key = std::string())
	{
		int w = 0, h = 0;
		ImTextureID tex = 0;
		if (c >= 0 && c < getCharactersCount() && PaletteThumbnails::IsAvailable(c))
		{
			if (colours)
				tex = PaletteThumbnails::Get(c, key, colours, &w, &h);
			else
				tex = PaletteThumbnails::Get(c, "\x01template", implTemplates[c] + offsetof(IMPL_t, palData) + offsetof(IMPL_data_t, file0), &w, &h);
		}
		const float bw = max.x - min.x, bh = max.y - min.y;
		if (tex && w > 0 && h > 0)
		{
			const float scale = (std::min)(bw / w, bh / h);
			const float dw = w * scale, dh = h * scale;
			const ImVec2 a(min.x + (bw - dw) * 0.5f, max.y - dh);
			draw->AddImage(tex, a, ImVec2(a.x + dw, a.y + dh));
			return;
		}
		const std::string name = CharName(c);
		const std::string initials = name.substr(0, 2);
		const ImVec2 ts = ImGui::CalcTextSize(initials.c_str());
		draw->AddRectFilled(ImVec2(min.x + bw * 0.2f, min.y + bh * 0.2f), ImVec2(max.x - bw * 0.2f, max.y - bh * 0.1f),
			ImGui::GetColorU32(ImGuiCol_FrameBgActive), 6.0f);
		draw->AddText(ImVec2(min.x + (bw - ts.x) * 0.5f, min.y + (bh - ts.y) * 0.55f), ImGui::GetColorU32(ImGuiCol_Text), initials.c_str());
	}

	// A clickable character tile: sprite, name, a small caption. character -1 draws "Any".
	constexpr float kTile = 6.5f;   // character tiles in the wizard, in font heights
	bool CharacterTile(const char* id, int character, const char* caption, bool selected, float width = 0)
	{
		if (width <= 0)
			width = ImGui::GetFontSize() * kTile;
		const float line = ImGui::GetTextLineHeight();
		const float iconH = width * 0.8f;
		const ImVec2 size(width, iconH + line * 2 + 12);
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const bool clicked = ImGui::InvisibleButton(id, size);
		const bool hovered = ImGui::IsItemHovered();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ImU32 bg = ImGui::GetColorU32(selected ? ImGuiCol_Header : hovered ? ImGuiCol_HeaderHovered : ImGuiCol_FrameBg);
		draw->AddRectFilled(p, ImVec2(p.x + size.x, p.y + size.y), bg, 6.0f);
		if (selected)
			draw->AddRect(p, ImVec2(p.x + size.x, p.y + size.y), ImGui::GetColorU32(Accent()), 6.0f, 0, 2.0f);
		if (character >= 0)
			DrawCharacterIcon(draw, character, ImVec2(p.x + 6, p.y + 4), ImVec2(p.x + size.x - 6, p.y + 4 + iconH));
		else
		{
			const char* any = character == -2 ? "=" : "?";
			LabUi::PushFontPx(ImGui::GetFontSize() * 2.2f);
			const ImVec2 ts = ImGui::CalcTextSize(any);
			draw->AddText(ImVec2(p.x + (size.x - ts.x) * 0.5f, p.y + 4 + (iconH - ts.y) * 0.5f), ImGui::GetColorU32(ImGuiCol_TextDisabled), any);
			ImGui::PopFont();
		}
		const std::string name = character >= 0 ? CharName(character) : character == -2 ? L("Every MU") : L("Anyone");
		auto centered = [&](const char* text, float y, ImU32 col) {
			const ImVec2 ts = ImGui::CalcTextSize(text);
			draw->PushClipRect(ImVec2(p.x + 2, y), ImVec2(p.x + size.x - 2, y + line), true);
			draw->AddText(ImVec2(p.x + (std::max)(2.0f, (size.x - ts.x) * 0.5f), y), col, text);
			draw->PopClipRect();
		};
		centered(name.c_str(), p.y + iconH + 6, ImGui::GetColorU32(ImGuiCol_Text));
		if (caption && caption[0])
			centered(caption, p.y + iconH + 6 + line, ImGui::GetColorU32(ImGuiCol_TextDisabled));
		return clicked;
	}

	// Lays tiles out left to right, wrapping at the card's edge.
	struct TileFlow
	{
		float right;
		bool first = true;
		TileFlow() { right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x; }
		void Next(float width)
		{
			if (!first)
			{
				ImGui::SameLine(0, 6);
				if (ImGui::GetCursorScreenPos().x + width > right)
					ImGui::NewLine();
			}
			first = false;
		}
	};

	void Spinner(const char* text)
	{
		static const char* frames = "|/-\\";
		const int i = (int)(ImGui::GetTime() * 8) % 4;
		ImGui::TextColored(Muted(), "%c  %s", frames[i], text);
	}

	bool BigButton(const char* label, const ImVec4& colour, float width = -FLT_MIN)
	{
		// a coloured button gets white words; the plain one keeps the field colour of LabUi's
		const ImVec4 field = ImGui::GetStyleColorVec4(ImGuiCol_Button);
		const bool coloured = colour.x != field.x || colour.y != field.y || colour.z != field.z;
		const ImVec4 hover(colour.x * 1.12f + 0.03f, colour.y * 1.12f + 0.03f, colour.z * 1.12f + 0.03f, 1.0f);
		ImGui::PushStyleColor(ImGuiCol_Button, colour);
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, coloured ? hover : ImGui::GetStyleColorVec4(ImGuiCol_ButtonHovered));
		ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(colour.x * 0.85f, colour.y * 0.85f, colour.z * 0.85f, 1.0f));
		if (coloured)
			ImGui::PushStyleColor(ImGuiCol_Text, DbTheme::P().accentText);
		ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5.0f * LabUi::Em());
		ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
		const bool clicked = ImGui::Button(label, ImVec2(width, ImGui::GetFrameHeight() * 1.1f));
		ImGui::PopStyleVar(2);
		ImGui::PopStyleColor(coloured ? 4 : 3);
		return clicked;
	}

	// The game's own colours of a character (file0 of each), read once from its pal.pac:
	// NativePalettes keeps only the last character's archive, and the bot list asks for many.
	const char* NativeColour(int character, int colour)
	{
		static std::map<int, std::string> cache;   // character * 32 + colour -> file0, "" = could not be read
		if (character < 0 || colour < 0 || colour >= NativePalettes::ColorCount())
			return nullptr;
		const int key = character * 128 + colour;
		auto it = cache.find(key);
		if (it == cache.end())
		{
			IMPL_data_t data;
			std::string error;
			std::string file0;
			if (NativePalettes::Load(character, colour, data, error))
				file0.assign(data.file0, IMPL_PALETTE_DATALEN);
			it = cache.emplace(key, file0).first;
		}
		return it->second.empty() ? nullptr : it->second.data();
	}

	const IMPL_data_t* CustomPalette(int character, const std::string& name)
	{
		if (!g_interfaces.pPaletteManager || character < 0 || name.empty())
			return nullptr;
		g_interfaces.pPaletteManager->EnsurePalettesReady();
		const auto& all = g_interfaces.pPaletteManager->GetCustomPalettesVector();
		if ((size_t)character >= all.size())
			return nullptr;
		for (size_t k = 1; k < all[character].size(); ++k)   // 0 is the "Default" placeholder
			if (name == all[character][k].palInfo.palName)
				return &all[character][k];
		return nullptr;
	}

	// All-time counts from the database's own summaries (API v2 with statistics): replays of the
	// player per character (character -1), or per opponent on a character. False when the
	// database cannot say (an older server) or the answer is not in yet (*loading).
	bool AllTimeCounts(uint64_t steam, int character, int out[kMaxCharacters], bool* loading)
	{
		for (int c = 0; c < kMaxCharacters; ++c)
			out[c] = 0;
		if (loading)
			*loading = false;
		if (ReplayStatsView::Available() != 1)
			return false;
		const std::string path = character < 0 ? "/api/v2/players/" + std::to_string(steam)
			: "/api/v2/players/" + std::to_string(steam) + "/matchups?character=" + std::to_string(character);
		const ReplayStats::Result r = ReplayStats::Fetch(path, 600);
		if (!r.json)
		{
			if (loading)
				*loading = r.state != ReplayStats::Failed;
			return r.state != ReplayStats::Failed;
		}
		if (const ReplayDb::JsonValue* list = r.json->Get(character < 0 ? "characters" : "matchups"))
			for (const ReplayDb::JsonValue& v : list->items)
			{
				const int c = (int)v.Int(character < 0 ? "character" : "opp_toon", -1);
				if (c >= 0 && c < kMaxCharacters)
					out[c] += (int)v.Int(character < 0 ? "replays" : "games");
			}
		return true;
	}

	int Recommended(int available)
	{
		if (available <= 0)
			return kRecommended;
		return (std::min)(available, kRecommended);
	}

	// Export / import run on a worker thread (a big bot is ~100 MB to copy); the window shows
	// the outcome when it is in.
	std::mutex g_shareMutex;
	std::atomic<bool> g_shareBusy{ false };
	std::string g_shareMessage;
	bool g_shareFailed = false;
	bool g_shareRefresh = false;   // the bot list changed
	BotPackageFormat::Progress g_shareProgress;
	std::atomic<int> g_shareKind{ 0 };   // 1 exporting, 2 importing (the progress window is up)
	std::string g_shareWho;              // "Zubreska's Es", for the progress window (g_shareMutex)

	void SetShareResult(const std::string& message, bool failed, bool refresh)
	{
		std::lock_guard<std::mutex> lock(g_shareMutex);
		g_shareMessage = message;
		g_shareFailed = failed;
		g_shareRefresh = refresh;
	}

	void ResetShareProgress(const std::string& who)
	{
		g_shareProgress.total = 0;
		g_shareProgress.done = 0;
		g_shareProgress.stage = BotPackageFormat::Stage_Starting;
		g_shareProgress.cancel = false;
		std::lock_guard<std::mutex> lock(g_shareMutex);
		g_shareWho = who;
	}

	void StartExport(uint64_t steamId, int character, const std::string& path, const std::string& who = std::string())
	{
		if (g_shareBusy.exchange(true))
			return;
		SetShareResult(L("Exporting..."), false, false);
		ResetShareProgress(who);
		g_shareKind = 1;
		std::thread([steamId, character, path]() {
			std::string error;
			const bool ok = BotPackage::Export(steamId, character, path, error, &g_shareProgress);
			g_shareKind = 0;
			if (ok)
				SetShareResult(L("Exported to ") + path, false, false);
			else if (g_shareProgress.cancel)
				SetShareResult(L("Export cancelled."), false, false);
			else
				SetShareResult(L("Could not export: ") + error, true, false);
			g_shareBusy = false;
		}).detach();
	}

	void StartImport(const std::string& path, const std::string& who = std::string())
	{
		if (g_shareBusy.exchange(true))
			return;
		SetShareResult(L("Importing..."), false, false);
		ResetShareProgress(who);
		g_shareKind = 2;
		std::thread([path]() {
			BotPackage::Info info;
			std::string error;
			const bool ok = BotPackage::Import(path, info, error, &g_shareProgress);
			g_shareKind = 0;
			if (ok)
				SetShareResult(L("Imported") + " " + info.name + "'s " + getCharacterNameByIndexA(info.character) + ".", false, true);
			else if (g_shareProgress.cancel)
				SetShareResult(L("Import cancelled: nothing was installed."), false, false);
			else
				SetShareResult(L("Could not import: ") + error, true, false);
			g_shareBusy = false;
		}).detach();
	}

	// The export / import progress window: what it is doing, a bar, and Cancel (which stops within
	// about a second and leaves nothing behind: no half-written file, no half-installed bot).
	void DrawShareProgressModal()
	{
		static bool s_open = false;
		const int kind = g_shareKind;
		const char* id = "###replayai_share_progress";
		if (kind && !s_open)
		{
			ImGui::OpenPopup(id);
			s_open = true;
		}
		const ImVec2 display = ImGui::GetIO().DisplaySize;
		const float em = LabUi::Em();
		std::string who;
		{
			std::lock_guard<std::mutex> lock(g_shareMutex);
			who = g_shareWho;
		}
		const bool exporting = kind != 2;
		const std::string title = exporting ? L("Exporting the bot") : L("Importing the bot");
		const int stage = g_shareProgress.stage;
		const char* stageKey = stage == BotPackageFormat::Stage_Files ? (exporting ? "Packing the bot's files..." : "Unpacking the bot's files...") :
			stage == BotPackageFormat::Stage_Replays ? (exporting ? "Packing the replays..." : "Unpacking the replays...") :
			stage == BotPackageFormat::Stage_Finishing ? (exporting ? "Writing the file..." : "Checking the files...") :
			stage == BotPackageFormat::Stage_Installing ? "Installing the bot..." : "Starting...";
		const bool cancelling = g_shareProgress.cancel;
		const std::string stageText = cancelling ? L("Cancelling...") : L(stageKey);
		// Wide enough for the longest line in this language (the Spanish ones run longer).
		const float side = ImGui::GetFrameHeight();
		float width = 24.0f * em;
		width = (std::max)(width, side + 10.0f * em + ImGui::CalcTextSize(title.c_str()).x * 1.15f);
		width = (std::max)(width, ImGui::CalcTextSize(who.c_str()).x);
		width = (std::max)(width, ImGui::CalcTextSize(stageText.c_str()).x);
		width = (std::min)(width, display.x * 0.8f);
		ImGui::SetNextWindowSize(ImVec2(width + 32.0f * em, 0), ImGuiCond_Always);
		ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
		ImGui::SetNextWindowBgAlpha(1.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f * em, 14.0f * em));
		ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 10.0f * em);
		ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);
		const bool open = ImGui::BeginPopupModal(id, nullptr, ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoResize |
			ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoScrollbar);
		ImGui::PopStyleVar(3);
		if (!open)
		{
			if (!kind || !ImGui::IsPopupOpen(id))   // done, or closed by another popup: open it again next frame
				s_open = false;
			return;
		}
		if (!kind)
		{
			ImGui::CloseCurrentPopup();
			ImGui::EndPopup();
			s_open = false;
			return;
		}
		// title row: the icon on a tinted square, then the title (as the Ghost Bots dialogs)
		{
			const ImVec2 p = ImGui::GetCursorScreenPos();
			ImDrawList* draw = ImGui::GetWindowDrawList();
			draw->AddRectFilled(p, ImVec2(p.x + side, p.y + side), LabUi::Accent(0.18f), 6.0f * em);
			LabUi::DrawIcon(draw, exporting ? LabUi::Icon_Export : LabUi::Icon_Import, ImVec2(p.x + side * 0.5f, p.y + side * 0.5f),
				side * 0.6f, LabUi::Accent());
			ImGui::Dummy(ImVec2(side, side));
			ImGui::SameLine(0, 10.0f * em);
			LabUi::PushFontPx(ImGui::GetFontSize() * 1.15f);
			ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (side - ImGui::GetFontSize()) * 0.5f);
			ImGui::TextUnformatted(title.c_str());
			ImGui::PopFont();
			ImGui::Dummy(ImVec2(0, 2.0f * em));
		}
		if (!who.empty())
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Soft()), "%s", who.c_str());
		const uint64_t total = g_shareProgress.total, done = g_shareProgress.done;
		const float fraction = total ? (float)((double)done / (double)total) : 0.0f;
		char overlay[64];
		sprintf_s(overlay, "%d%%  (%.0f / %.0f MB)", (int)(fraction * 100), done / 1048576.0, total / 1048576.0);
		Seasonal::ProgressBar(fraction, ImVec2(-FLT_MIN, ImGui::GetFrameHeight() * 1.2f), total ? overlay : "");
		ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Faint()), "%s", stageText.c_str());
		ImGui::Dummy(ImVec2(0, 4.0f * em));
		const std::string cancel = L("Cancel");
		ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - ImGui::CalcTextSize(cancel.c_str(), nullptr, true).x -
			ImGui::GetStyle().FramePadding.x * 2);
		if (LabUi::Button(cancel.c_str(), false, cancelling))
		{
			g_shareProgress.cancel = true;
			LOG(1, "[BotPackage] %s cancelled by the player\n", exporting ? "export" : "import");
		}
		ImGui::EndPopup();
	}

	bool DeleteFolder(const std::wstring& folder)
	{
		WIN32_FIND_DATAW fd;
		HANDLE h = FindFirstFileW((folder + L"\\*").c_str(), &fd);
		if (h != INVALID_HANDLE_VALUE)
		{
			do
			{
				if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
					DeleteFileW((folder + L"\\" + fd.cFileName).c_str());
			} while (FindNextFileW(h, &fd));
			FindClose(h);
		}
		return RemoveDirectoryW(folder.c_str()) != 0;
	}
}

namespace
{
	std::string DateText(int key)
	{
		char buf[16];
		sprintf_s(buf, "%04d-%02d-%02d", key / 10000, key / 100 % 100, key % 100);
		return buf;
	}

	int DaysInMonth(int year, int month)
	{
		static const int kDays[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
		return month == 2 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0) ? 29 : kDays[month - 1];
	}

	const char* const kMonthNames[12] = { "January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December" };

	// "1 November 2026".
	std::string DateLong(int key)
	{
		return std::to_string(key % 100) + " " + L(kMonthNames[key / 100 % 100 - 1]) + " " + std::to_string(key / 10000);
	}

	// A date field that opens a month calendar. `date` is year*10000 + month*100 + day, 0 = no
	// date (shown as `none`). True when it changed.
	bool DatePicker(const char* id, int& date, const std::string& none)
	{
		static int shownYear = 0, shownMonth = 0;   // the month the open calendar is on
		bool changed = false;
		SYSTEMTIME now;
		GetLocalTime(&now);
		const int today = now.wYear * 10000 + now.wMonth * 100 + now.wDay;
		ImGui::PushID(id);

		// The field: the date with a small calendar glyph drawn beside it.
		const std::string text = date ? DateLong(date) : none;
		const float fieldWidth = (std::max)(190.0f, ImGui::CalcTextSize(text.c_str()).x + 30.0f + 14.0f);
		const ImVec2 fieldPos = ImGui::GetCursorScreenPos();
		ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.0f, 0.5f));
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(30.0f, ImGui::GetStyle().FramePadding.y + 2));
		// (the right side is padded by the alignment: the width leaves 14 px there)
		ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_FrameBg));
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::GetStyleColorVec4(ImGuiCol_FrameBgHovered));
		const bool open = ImGui::Button((text + "##field").c_str(), ImVec2(fieldWidth, 0));
		ImGui::PopStyleColor(2);
		ImGui::PopStyleVar(2);
		{
			// Glyph: a sheet with a header bar and two rings.
			ImDrawList* draw = ImGui::GetWindowDrawList();
			const float h = ImGui::GetItemRectSize().y;
			const ImVec2 p(fieldPos.x + 9, fieldPos.y + h * 0.5f - 6);
			const ImU32 ink = ImGui::GetColorU32(date ? Accent() : Muted());
			draw->AddRect(ImVec2(p.x, p.y + 1), ImVec2(p.x + 13, p.y + 13), ink, 2.0f, 0, 1.3f);
			draw->AddRectFilled(ImVec2(p.x, p.y + 1), ImVec2(p.x + 13, p.y + 5), ink, 2.0f);
			draw->AddLine(ImVec2(p.x + 3.5f, p.y - 1), ImVec2(p.x + 3.5f, p.y + 2), ink, 1.5f);
			draw->AddLine(ImVec2(p.x + 9.5f, p.y - 1), ImVec2(p.x + 9.5f, p.y + 2), ink, 1.5f);
		}
		if (open)
		{
			shownYear = date ? date / 10000 : now.wYear;
			shownMonth = date ? date / 100 % 100 : now.wMonth;
			ImGui::OpenPopup("##calendar");
		}

		const float cell = 36.0f, gap = 2.0f;
		const float gridWidth = cell * 7 + gap * 6;
		ImGui::SetNextWindowPos(ImVec2(fieldPos.x, fieldPos.y + ImGui::GetItemRectSize().y + 4), ImGuiCond_Appearing);
		ImGui::SetNextWindowSize(ImVec2(gridWidth + 32, 0));
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16, 14));
		ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 8.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);   // the overlay's own transparency would let the text behind show through
		{
			// Solid, a shade lighter than the window behind it.
			ImVec4 bg = ImGui::GetStyleColorVec4(ImGuiCol_WindowBg);
			bg.x = (std::min)(1.0f, bg.x + 0.04f); bg.y = (std::min)(1.0f, bg.y + 0.04f); bg.z = (std::min)(1.0f, bg.z + 0.05f); bg.w = 1.0f;
			ImGui::PushStyleColor(ImGuiCol_PopupBg, bg);
		}
		if (ImGui::BeginPopup("##calendar"))
		{
			ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f);
			ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(gap, gap));
			ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
			const ImVec4 clear(0, 0, 0, 0);

			// Header: previous month, month and year (each a list to jump with), next month.
			ImGui::PushStyleColor(ImGuiCol_Button, clear);
			if (ImGui::ArrowButton("##prev", ImGuiDir_Left) && --shownMonth < 1) { shownMonth = 12; --shownYear; }
			ImGui::PopStyleColor();
			ImGui::SameLine(0, 6);
			const float arrow = ImGui::GetFrameHeight();
			const float listsWidth = gridWidth - arrow * 2 - 12;
			ImGui::SetNextItemWidth(listsWidth * 0.62f);
			if (ImGui::BeginCombo("##month", L(kMonthNames[shownMonth - 1]).c_str(), ImGuiComboFlags_NoArrowButton))
			{
				for (int m = 1; m <= 12; ++m)
					if (ImGui::Selectable(L(kMonthNames[m - 1]).c_str(), m == shownMonth))
						shownMonth = m;
				ImGui::EndCombo();
			}
			ImGui::SameLine(0, 4);
			ImGui::SetNextItemWidth(listsWidth * 0.38f - 4);
			if (ImGui::BeginCombo("##year", std::to_string(shownYear).c_str(), ImGuiComboFlags_NoArrowButton))
			{
				for (int y = now.wYear; y >= 2016; --y)
					if (ImGui::Selectable(std::to_string(y).c_str(), y == shownYear))
						shownYear = y;
				ImGui::EndCombo();
			}
			ImGui::SameLine(0, 6);
			ImGui::PushStyleColor(ImGuiCol_Button, clear);
			if (ImGui::ArrowButton("##next", ImGuiDir_Right) && ++shownMonth > 12) { shownMonth = 1; ++shownYear; }
			ImGui::PopStyleColor();
			shownYear = (std::min)((std::max)(shownYear, 2016), (int)now.wYear + 1);
			ImGui::Dummy(ImVec2(0, 10));

			// Weekday names.
			static const char* const kDays[7] = { "Mo", "Tu", "We", "Th", "Fr", "Sa", "Su" };
			for (int d = 0; d < 7; ++d)
			{
				if (d)
					ImGui::SameLine();
				const std::string name = L(kDays[d]);
				const ImVec2 at = ImGui::GetCursorScreenPos();
				ImGui::Dummy(ImVec2(cell, ImGui::GetTextLineHeight() + 8));
				const float w = ImGui::CalcTextSize(name.c_str()).x;
				ImGui::GetWindowDrawList()->AddText(ImVec2(at.x + (cell - w) * 0.5f, at.y), ImGui::GetColorU32(Muted()), name.c_str());
			}

			// Six weeks, starting on the Monday on or before the 1st; days of the neighbouring
			// months are shown dimmed and can be picked too.
			int y = shownYear, m = shownMonth;
			if (m < 3) { m += 12; --y; }
			const int first = ((1 + 13 * (m + 1) / 5 + y % 100 + y % 100 / 4 + y / 100 / 4 + 5 * (y / 100)) % 7 + 5) % 7;   // 0 = Monday
			const int days = DaysInMonth(shownYear, shownMonth);
			const int prevMonth = shownMonth == 1 ? 12 : shownMonth - 1, prevYear = shownMonth == 1 ? shownYear - 1 : shownYear;
			const int nextMonth = shownMonth == 12 ? 1 : shownMonth + 1, nextYear = shownMonth == 12 ? shownYear + 1 : shownYear;
			const int prevDays = DaysInMonth(prevYear, prevMonth);
			for (int i = 0; i < 42; ++i)
			{
				if (i % 7)
					ImGui::SameLine();
				int day = i - first + 1, key;
				bool other = false;
				if (day < 1) { day += prevDays; key = prevYear * 10000 + prevMonth * 100 + day; other = true; }
				else if (day > days) { day -= days; key = nextYear * 10000 + nextMonth * 100 + day; other = true; }
				else key = shownYear * 10000 + shownMonth * 100 + day;
				const bool chosen = key == date;
				ImGui::PushID(i);
				ImGui::PushStyleColor(ImGuiCol_Button, chosen ? Accent() : clear);
				ImGui::PushStyleColor(ImGuiCol_Text, chosen ? ImVec4(1, 1, 1, 1) : other ? Muted() : ImGui::GetStyleColorVec4(ImGuiCol_Text));
				char label[8];
				sprintf_s(label, "%d", day);
				const ImVec2 at = ImGui::GetCursorScreenPos();
				if (ImGui::Button(label, ImVec2(cell, cell - 6)))
				{
					date = key;
					changed = true;
					ImGui::CloseCurrentPopup();
				}
				ImGui::PopStyleColor(2);
				if (key == today && !chosen)
					ImGui::GetWindowDrawList()->AddRect(at, ImVec2(at.x + cell, at.y + cell - 6), ImGui::GetColorU32(Accent()), 6.0f, 0, 1.5f);
				ImGui::PopID();
			}

			// Footer.
			ImGui::Dummy(ImVec2(0, 8));
			ImGui::Separator();
			ImGui::Dummy(ImVec2(0, 8));
			ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(12, 6));
			ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_FrameBg));
			if (ImGui::Button(none.c_str()))
			{
				changed = date != 0;
				date = 0;
				ImGui::CloseCurrentPopup();
			}
			const std::string todayLabel = L("Today");
			ImGui::SameLine(0, 0);
			ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - ImGui::CalcTextSize(todayLabel.c_str()).x - 24);
			if (ImGui::Button(todayLabel.c_str()))
			{
				changed = date != today;
				date = today;
				ImGui::CloseCurrentPopup();
			}
			ImGui::PopStyleColor();
			ImGui::PopStyleVar();
			ImGui::PopStyleVar(3);
			ImGui::EndPopup();
		}
		ImGui::PopStyleColor();
		ImGui::PopStyleVar(4);
		ImGui::PopID();
		return changed;
	}
}

void ReplayAiWindow::OpenFocused()
{
	Open();
	m_focusNextFrame = true;
}

void ReplayAiWindow::BeforeDraw()
{
	// Big and centred, sized before positioned (docs/ImGuiModalCentering.md): ~70% of the
	// screen, never smaller than the cards need.
	const ImVec2 display = ImGui::GetIO().DisplaySize;
	const ImVec2 size((std::max)(760.0f, display.x * 0.62f), (std::max)(620.0f, display.y * 0.78f));
	ImGui::SetNextWindowSize(ImVec2((std::min)(size.x, display.x - 40), (std::min)(size.y, display.y - 40)), ImGuiCond_Appearing);
	ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
	ImGui::SetNextWindowSizeConstraints(ImVec2(560, 360), ImVec2(FLT_MAX, FLT_MAX));
	// The mod's windows are see-through; this one is mostly reading, so it is nearly opaque.
	ImGui::SetNextWindowBgAlpha(0.97f);
}

void ReplayAiWindow::RegisterDevCommands()
{
	static bool s_commands = false;
	if (s_commands || !TestLink::TestCopy())
		return;
	s_commands = true;
	TestLink::RegisterCommand("rs.nogate", [this](const std::string& on) { m_devNoGate = on != "0"; });
	TestLink::RegisterCommand("rs.build", [this](const std::string& on) { m_devBuildWindow = on != "0"; });
	// "rs.addplayer <steam id> <character> <name>": what Build does to a bot's custom.ini when another player's
	// replays are added to it (NoteOtherPlayer), without downloading them; then botcard.export shows the card.
	TestLink::RegisterCommand("rs.addplayer", [](const std::string& args) {
		unsigned long long steam = 0;
		int character = -1, used = 0;
		if (sscanf_s(args.c_str(), "%llu %d %n", &steam, &character, &used) < 2 || used <= 0)
			return;
		NoteOtherPlayer(steam, character, args.substr(used));
		LOG(1, "[ReplayAi] rs.addplayer %llu_%d: Players=%s\n", steam, character,
			utf16_to_utf8(BotData::ReadCustom(steam, character, L"Players")).c_str());
	});
	TestLink::RegisterCommand("rs.wizard", [this](const std::string&) { m_windowOpen = true; m_step = 0; });
	// "rs.step <0-3> [steam id] [character]": the build steps with a player chosen (default the test player,
	// Ragna from step 2 on), to look at each step's screen
	TestLink::RegisterCommand("rs.step", [this](const std::string& args) {
		int step = 0, character = -1;
		unsigned long long steam = 76561198083330827ull;
		sscanf_s(args.c_str(), "%d %llu %d", &step, &steam, &character);
		if (character < 0 && step >= 2)
			character = 0;
		DevOpenAt(steam, steam == 76561198083330827ull ? "Heythan" : "Test player", character, step);
	});
	// "rs.export <steamid>_<character> <path>" / "rs.import <path>": the share bar's export and import (its
	// worker thread, its progress), without the file picker. The outcome is in the log ([BotPackage]).
	TestLink::RegisterCommand("rs.export", [](const std::string& args) {
		unsigned long long steam = 0;
		int character = -1, used = 0;
		if (sscanf_s(args.c_str(), "%llu_%d %n", &steam, &character, &used) >= 2 && used > 0)
			StartExport(steam, character, args.substr(used));
	});
	TestLink::RegisterCommand("rs.import", [](const std::string& path) { StartImport(path); });
	// the progress window's Cancel
	TestLink::RegisterCommand("rs.cancel", [](const std::string&) { g_shareProgress.cancel = true; LOG(1, "[BotPackage] cancel (TestLink)\n"); });
	// "rs.retrain [steam id] [character]": a bot's Retrain (its trainings, test and scorecard again), as its menu
	// starts it (default the first bot)
	TestLink::RegisterCommand("rs.retrain", [this](const std::string& args) {
		unsigned long long steam = m_bots.empty() ? 0 : m_bots[0].steamId;
		int character = m_bots.empty() ? -1 : m_bots[0].character;
		sscanf_s(args.c_str(), "%llu %d", &steam, &character);
		std::string why;
		const bool ok = steam && BotPipeline::Retrain(steam, character, why);
		LOG(1, "[ReplayAi] rs.retrain: %s\n", ok ? "started" : why.c_str());
	});
	TestLink::RegisterCommand("rs.modal", [this](const std::string& what) {
		// "<settings|palette|delete|scorecard|train|memerr|folder|folderdel|data|create>", about the first bot
		const BotRef first = m_bots.empty() ? BotRef() : BotRef{ m_bots[0].steamId, m_bots[0].character };
		if (what == "settings") { m_settingsBot = first; m_openSettings = true; }
		else if (what == "palette") { m_paletteBot = first; m_openPalette = true; }
		else if (what == "delete") { m_deleteBot = first; m_openDelete = true; }
		else if (what == "scorecard" && !m_bots.empty()) OpenScorecard(m_bots[0]);
		else if (what == "train") { m_trainAskSteam = first.steamId; m_trainAskCharacter = first.character; m_trainGpu = BotTrainer::CardTrains(); m_trainAskForPipeline = false; m_trainAskOpen = true; }
		else if (what == "tools") { m_trainAskToolsOnly = true; m_trainGpu = BotTrainer::CardTrains(); m_trainAskOpen = true; }   // the "..." menu's Training tools...
		else if (what == "folder") { m_renameFolder.clear(); m_folderName[0] = 0; m_openFolderName = true; }
		else if (what == "folderdel") { m_deleteFolder = m_folders.empty() ? std::string("Test folder") : m_folders[0]; m_openDeleteFolder = true; }
		else if (what == "data" && first.Set()) { m_dataBot = first; m_createMode = Create_TrainingData; }
		else if (what == "create") m_openCreateChoice = true;
		else if (what == "memerr")
		{
			m_memoryError = MemoryCut();
			m_memoryError.steamId = first.steamId;
			m_memoryError.character = first.character;
			m_memoryError.replays = 212;
			m_memoryError.planned = 1000;
			m_memoryError.name = m_bots.empty() ? std::string("Test bot") : m_bots[0].name;
			m_openMemoryError = true;
		}
	});
}

void ReplayAiWindow::Update()
{
	RegisterDevCommands();
	// Every bot's steps (records, training, test, scorecard) move on by themselves.
	BotPipeline::Tick();
	{
		const BotPipeline::Status ps = BotPipeline::GetStatus();
		static bool s_wasActive = false;
		if (s_wasActive && !ps.active)
			m_botsReadMs = 0;   // a bot just got finished (or stopped): read them again
		s_wasActive = ps.active;
		// Any job that starts (a build, Rescore, Retrain, Finish it, Try again) shows its own
		// window, over the game: the replay database steps out of the way (TakeBuildStarted).
		if (ps.active && ps.startedMs != m_lastJobSeen)
		{
			m_lastJobSeen = ps.startedMs;
			m_jobHiddenFor = 0;
			m_buildStarted = true;
			m_buildStartedMs = GetTickCount64();
		}
		// It needs the training tools: ask once per bot, the same question as always.
		if (ps.active && ps.needsTools && !m_trainAskOpen && !(m_pipelineAsked.steamId == ps.steamId && m_pipelineAsked.character == ps.character))
		{
			m_pipelineAsked = { ps.steamId, ps.character };
			m_trainAskSteam = ps.steamId;
			m_trainAskCharacter = ps.character;
			m_trainGpu = BotTrainer::CardTrains();
			m_trainAskForPipeline = true;
			m_trainAskOpen = true;
		}
	}
	// While a bot is being built (and until its result has been seen) the only thing on
	// screen is a small window fitted to the progress card.
	const bool building = JobCardFloats();
	// The mod's style leaves the modal backdrop transparent; the wizard dims the game and
	// the other windows behind it while it is open. ImGui reads the colour when it renders
	// (after this returns), so it is set for the whole time the wizard is open and put back
	// when it closes.
	static bool s_dimSet = false;
	static ImVec4 s_previousDim;
	ImVec4& dim = ImGui::GetStyle().Colors[ImGuiCol_ModalWindowDimBg];
	if (!m_windowOpen || building)
	{
		if (s_dimSet)
		{
			dim = s_previousDim;
			s_dimSet = false;
		}
		if (building)
			DrawBuildWindow();
		return;
	}
	if (!s_dimSet)
	{
		s_previousDim = dim;
		s_dimSet = true;
	}
	dim = ImVec4(0.0f, 0.0f, 0.0f, 0.6f);
	const char* id = m_windowTitle.c_str();
	if (!ImGui::IsPopupOpen(id))
		ImGui::OpenPopup(id);
	BeforeDraw();
	if (ImGui::BeginPopupModal(id, nullptr, m_windowFlags | ImGuiWindowFlags_NoTitleBar))
	{
		Seasonal::WindowBack();   // no-ops unless a seasonal look is on
		{
			LabUi::Scope look;   // (popped before EndPopup: ImGui checks the window's own pushes there)
			Draw();
		}
		Seasonal::WindowFront();
		if (!m_windowOpen)
			ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
	}
	else if (ImGui::IsPopupOpen(id) == false)
		m_windowOpen = false;   // closed by ImGui (title bar X)
	m_focusNextFrame = false;
}

void ReplayAiWindow::DrawBuildWindow()
{
	const ImVec2 display = ImGui::GetIO().DisplaySize;
	ImGui::SetNextWindowSize(ImVec2((std::min)(ImGui::GetFontSize() * 62, display.x - 40), 0));   // wide: the bot's picture on the left; height fits the card
	ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
	ImGui::SetNextWindowBgAlpha(1.0f);
	LabUi::Scope look;
	const float em = LabUi::Em();
	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 10.0f * em);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * em, 12.0f * em));
	ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);   // the overlay's own see-through setting too
	ImGui::PushStyleColor(ImGuiCol_WindowBg, DbTheme::P().windowBg);
	const bool shown = ImGui::Begin((L("Ghost Bot") + "###ReplayAiBuild").c_str(), nullptr,
		ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoTitleBar);
	ImGui::PopStyleColor();
	ImGui::PopStyleVar(3);
	if (shown)
	{
		Seasonal::WindowBack();   // no-ops unless a seasonal look is on
		// a slim title: which window this is (it can be dragged by any empty spot)
		{
			const ImVec2 p = ImGui::GetCursorScreenPos();
			const float side = ImGui::GetTextLineHeight();
			LabUi::DrawIcon(ImGui::GetWindowDrawList(), LabUi::Icon_Bot, ImVec2(p.x + side * 0.5f, p.y + side * 0.5f), side * 0.9f, LabUi::Accent());
			ImGui::Dummy(ImVec2(side, side));
			ImGui::SameLine(0, 6.0f * em);
			ImGui::TextColored(Muted(), "%s", L("Ghost Bot").c_str());
			ImGui::Dummy(ImVec2(0, 2.0f * em));
		}
		DrawBuildCard();
		Seasonal::WindowFront();
		// The training-tools question, from here: while this window is up the Ghost Bots page
		// (its usual home) is not drawn, so a build that needed the tools asked a question
		// nobody could see and waited on it for ever.
		DrawTrainConsent();
	}
	ImGui::End();
	DrawScorecardModal();   // its Scorecard button opens it here, over the game
}

void ReplayAiWindow::Draw()
{
	if (m_devPanel)
	{
		DrawPanel();   // dev: the menu's bot list in this window, for screenshots
		return;
	}
	DrawWizard();
}

// The wizard: one step at a time, Back / Next under it.
void ReplayAiWindow::DrawWizard()
{
	// A new bot ends on "Configure your bot"; replays for a bot that exists end on "how many".
	const bool adding = m_addOnly || m_addTarget.Set();
	const int steps = adding ? 4 : 5;
	const BotEntry* target = m_addTarget.Set() ? Find(m_addTarget) : nullptr;
	if (m_step < m_minStep) m_step = m_minStep;
	if (m_step > steps - 1) m_step = steps - 1;
	// The character of a bot being added to is the bot's own: no choosing it.
	if (target && m_steamId && m_step == 1)
	{
		m_character = target->character;
		ReplayBrowser::LoadCharacter(m_steamId, m_character);
		m_step = 2;
	}
	// A later step cannot be shown without what the earlier ones chose.
	if (m_step >= 1 && !m_steamId) m_step = 0;
	if (m_step >= 2 && m_character < 0) m_step = 1;

	if (!m_embedded)
	{
		// Title row: the bot mark, the title, close.
		DialogTitle(LabUi::Icon_Bot, L("Create a bot"), Accent());
		const float side = ImGui::GetFrameHeight();
		const ImVec2 keep = ImGui::GetCursorPos();
		ImGui::SetCursorPos(ImVec2(ImGui::GetWindowContentRegionMax().x - side, ImGui::GetCursorStartPos().y));
		if (LabUi::IconButton("##wizard_close", LabUi::Icon_Close, side, LabUi::Soft(), L("Close").c_str(), false))
			m_windowOpen = false;
		ImGui::SetCursorPos(keep);
	}
	char progress[64];
	sprintf_s(progress, L("Step %d of %d").c_str(), m_step + 1 - m_minStep, steps - m_minStep);
	if (steps - m_minStep > 1)   // (one step only: no count)
		ImGui::TextColored(Muted(), "%s", progress);
	if (target)
	{
		if (steps - m_minStep > 1)
			ImGui::SameLine(0, 12);
		ImGui::TextColored(Accent(), "%s", FormatText(L("Adding replays to %s").c_str(), (target->title.empty() ? target->name + "'s " + CharName(target->character) : target->title).c_str()).c_str());
	}
	ImGui::Dummy(ImVec2(0, 4));

	// The same sizes as the rest of the window (text, buttons): no enlarged wizard.
	const float buttonH = ImGui::GetFrameHeight() * 1.15f, buttonW = ImGui::GetFontSize() * 7;
	const float footer = buttonH + ImGui::GetStyle().ItemSpacing.y * 3;
	if (ImGui::BeginChild("##wizard_step", ImVec2(0, -footer)))
	{
		m_stepBottom = ImGui::GetWindowPos().y + ImGui::GetWindowSize().y;   // lists in the step may grow to here
		switch (m_step)
		{
		case 0: DrawPlayerCard(); break;
		case 1: DrawCharacterCard(); break;
		case 2: DrawOpponentCard(); break;
		case 3: DrawAmountCard(); break;
		default: DrawConfigureCard(); break;
		}
	}
	ImGui::EndChild();
	m_stepBottom = 0;

	ImGui::Separator();
	auto footerButton = [&](const std::string& label, const ImVec4& colour) {
		return BigButton(label.c_str(), colour, buttonW);
	};
	// Step 4 goes on only for a new bot (adding to one ends there with its own buttons).
	const bool canNext = m_step == 0 ? m_steamId != 0 : m_step == 1 ? m_character >= 0 : m_step == 2 ? true
		: m_step == 3 ? m_variant < 0 && !m_pendingCannotList : false;
	if (m_step > m_minStep)
	{
		if (footerButton(L("Back"), ImGui::GetStyleColorVec4(ImGuiCol_Button)))
			m_step -= target && m_step == 2 ? 2 : 1;   // (no character step when adding to a bot)
	}
	else if (footerButton(L("Cancel"), ImGui::GetStyleColorVec4(ImGuiCol_Button)))
	{
		m_addTarget = BotRef();
		m_addOnly = false;
		m_minStep = 0;
		if (m_embedded)
			m_createMode = Create_None;
		else
			m_windowOpen = false;
	}
	if (m_step < steps - 1 && !(m_step == 3 && m_variant >= 0))
	{
		ImGui::SameLine(ImGui::GetWindowWidth() - buttonW - ImGui::GetStyle().WindowPadding.x);
		if (!canNext)
			ImGui::BeginDisabled();
		if (footerButton(L("Next"), Accent()))
			++m_step;
		if (!canNext)
			ImGui::EndDisabled();
	}
}

void ReplayAiWindow::DevOpenAt(uint64_t steamId, const std::string& name, int character, int step)
{
	SelectPlayer(steamId, name, {});
	if (character >= 0)
	{
		m_character = character;
		ReplayBrowser::LoadCharacter(steamId, character);
	}
	m_devPanel = false;
	m_step = step;
	OpenFocused();
}

void ReplayAiWindow::DevShowBots(bool askTrain)
{
	m_devPanel = true;
	ReadBots();
	if (askTrain && !m_bots.empty())
	{
		m_trainAskSteam = m_bots[0].steamId;
		m_trainAskCharacter = m_bots[0].character;
		m_trainGpu = BotTrainer::CardTrains();
		m_trainAskOpen = true;
	}
	OpenFocused();
}

// The Replay AI section of the F1 menu: the bots, and "Add a bot".
void ReplayAiWindow::DrawPanel()
{
	ApplyScannedBots();
	if (GetTickCount64() - m_botsReadMs > 3000)
		ReadBots();
	DrawBotsTab();
}

// ---- Create ----------------------------------------------------------------------------------

void ReplayAiWindow::ResetSelection()
{
	m_steamId = 0;
	m_playerName.clear();
	m_otherNames.clear();
	m_character = -1;
	m_opponent = -1;
	m_count = 0;
	m_everyMatchup = true;
	m_perMatchup = 0;
	m_pendingColour = -1;
	m_pendingPalette.clear();
	m_opponents.clear();
	m_oppAnchor = -1;
	m_limitDates = false;
	m_winsOnly = false;
	m_dateFrom = m_dateTo = 0;
	m_datesFromBot = false;
	m_variant = -2;
	m_startError.clear();
}

void ReplayAiWindow::SelectPlayer(uint64_t steamId, const std::string& name, const std::vector<std::string>& otherNames)
{
	ResetSelection();
	m_steamId = steamId;
	m_playerName = name;
	m_otherNames = otherNames;
	ReplayBrowser::LoadProfile(steamId);
}

void ReplayAiWindow::DrawCreateTab()
{
	if (BotBuilder::Busy() || !m_buildResultSeen)
	{
		DrawBuildCard();
		return;
	}
	DrawPlayerCard();
	if (m_steamId)
		DrawCharacterCard();
	if (m_steamId && m_character >= 0)
	{
		DrawOpponentCard();
		DrawAmountCard();
	}
}

void ReplayAiWindow::DrawPlayerCard()
{
	// The database window's own Players list (search, filters, Friends only), when the database
	// has it: a click picks the player. No card around it: the list has its own look.
	if (!m_steamId && ReplayStatsView::Available() == 1)
	{
		StepTitle(1, L("Who should the bot play like?").c_str(), false);
		ImGui::Dummy(ImVec2(0, 6));
		ReplayStatsView::DrawPlayerPicker([this](uint64_t steamId, const std::string& name, const std::vector<std::string>& otherNames) {
			SelectPlayer(steamId, name, otherNames);
			m_step = 1;
		});
		return;
	}
	if (!BeginCard("##card_player"))
	{
		EndCard();
		return;
	}
	StepTitle(1, L("Who should the bot play like?").c_str(), m_steamId != 0);
	ImGui::Dummy(ImVec2(0, 2));

	if (m_steamId)
	{
		// Their Steam picture on the left, the name and details beside it.
		const float pic = ImGui::GetTextLineHeightWithSpacing() * 3.0f;
		const ImVec2 picAt = ImGui::GetCursorScreenPos();
		const float top = ImGui::GetCursorPosY();
		SteamAvatars::Draw(ImGui::GetWindowDrawList(), m_steamId, picAt, ImVec2(picAt.x + pic, picAt.y + pic));
		ImGui::Indent(pic + 14);
		LabUi::PushFontPx(ImGui::GetFontSize() * 1.15f);
		ImGui::TextUnformatted(m_playerName.c_str());
		SteamUserMenu::Attach(m_steamId, m_playerName, m_character);
		ImGui::PopFont();
		ImGui::SameLine();
		ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - ImGui::ButtonWidth(L("Change").c_str()));
		if (ImGui::Button(L("Change").c_str()))
			ResetSelection();
		const ReplayBrowser::Profile prof = ReplayBrowser::GetProfile(m_steamId);
		std::string line = L("Steam ID") + " " + std::to_string(m_steamId);
		if (prof.total >= 0)
			line += "   " + Commas(prof.total) + " " + L("replays on the database");
		ImGui::TextColored(Muted(), "%s", line.c_str());
		std::vector<std::string> names = prof.names.empty() ? m_otherNames : prof.names;
		names.erase(std::remove(names.begin(), names.end(), m_playerName), names.end());
		if (!names.empty())
		{
			std::string aka = L("Also played as:");
			for (size_t i = 0; i < names.size() && i < 6; ++i)
				aka += (i ? ", " : " ") + names[i];
			ImGui::TextColored(Muted(), "%s", aka.c_str());
		}
		ImGui::Unindent(pic + 14);
		if (ImGui::GetCursorPosY() < top + pic + 4)
			ImGui::Dummy(ImVec2(0, top + pic + 4 - ImGui::GetCursorPosY()));
		EndCard();
		return;
	}

	const ReplayBrowser::Players search = ReplayBrowser::GetSearch();
	const bool searching = search.state == ReplayBrowser::State::Loading;
	const float buttonW = ImGui::ButtonWidth(L("Search").c_str()) + 20;
	ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - buttonW - 8);
	const bool enter = ImGui::InputTextWithHint("##replayai_query", L("Name, Steam ID or Steam profile link").c_str(),
		m_query, sizeof(m_query), ImGuiInputTextFlags_EnterReturnsTrue);
	ImGui::SameLine(0, 8);
	if (searching)
		ImGui::BeginDisabled();
	if ((ImGui::Button(L("Search").c_str(), ImVec2(buttonW, 0)) || enter) && m_query[0] && !searching)
		ReplayBrowser::Search(m_query);
	if (searching)
		ImGui::EndDisabled();
	ImGui::TextColored(Muted(), "%s", L("A Steam ID (or profile link) finds every replay of that player, whatever name they used.").c_str());

	// Picking someone goes straight on to the next step.
	auto pick = [&](uint64_t steamId, const std::string& name, const std::vector<std::string>& otherNames) {
		SelectPlayer(steamId, name, otherNames);
		m_step = 1;
	};

	// Steam friends, narrowed by what is typed (any name they go by): free and instant.
	{
		std::vector<const ReplayBrowser::Friend*> shown;
		const std::vector<ReplayBrowser::Friend> friends = ReplayBrowser::GetFriends();
		std::vector<std::string> matchedAlias;
		for (const ReplayBrowser::Friend& f : friends)
		{
			std::string alias;
			if (ReplayBrowser::FriendMatches(f, m_query, &alias))
			{
				shown.push_back(&f);
				matchedAlias.push_back(alias);
			}
		}
		if (!shown.empty())
		{
			ImGui::Dummy(ImVec2(0, 4));
			ImGui::TextColored(Muted(), "%s", (m_query[0] ? L("Steam friends with that name") : L("Your Steam friends")).c_str());
			const float rowH = ImGui::GetTextLineHeightWithSpacing() * 2 + 8;
			const float pad = ImGui::GetStyle().WindowPadding.y * 2 + 2;
			// As tall as the window leaves room for, after the database's answer below it
			// (up to six of its rows) - but never taller than the friends need.
			float height = rowH * (std::min)(shown.size(), (size_t)4) + pad;
			if (m_stepBottom > 0)
			{
				const ReplayBrowser::Players found = ReplayBrowser::GetSearch();
				float below = 0;
				if (found.state == ReplayBrowser::State::Ready)
					below = 4 + rowH * (float)(std::min)(found.players.size(), (size_t)6) + pad + ImGui::GetStyle().ItemSpacing.y;
				else if (found.state != ReplayBrowser::State::None)
					below = 4 + ImGui::GetTextLineHeightWithSpacing() * 2;
				const float room = m_stepBottom - ImGui::GetCursorScreenPos().y - below - 24;
				height = (std::min)(rowH * shown.size() + pad, (std::max)(rowH * 2 + pad, room));
			}
			ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 4.0f);
			if (ImGui::BeginChild("##friends", ImVec2(0, height), ImGuiChildFlags_Borders))
			{
				for (size_t i = 0; i < shown.size(); ++i)
				{
					const ReplayBrowser::Friend& f = *shown[i];
					ImGui::PushID((int)i);
					const ImVec2 min = ImGui::GetCursorScreenPos();
					const bool clicked = ImGui::Selectable("##friend", false, 0, ImVec2(0, rowH - 4));
				SteamUserMenu::Attach(f.steamId, f.name);
					if (ImGui::IsItemHovered() && !f.aliases.empty())
					{
						std::string tip = f.name + "\n" + L("Also goes by:");
						for (const std::string& a : f.aliases)
							tip += "\n  " + a;
						ImGui::SetTooltip("%s", tip.c_str());
					}
					ImDrawList* draw = ImGui::GetWindowDrawList();
					const float line = ImGui::GetTextLineHeightWithSpacing();
					const float pic = rowH - 10;
					SteamAvatars::Draw(draw, f.steamId, ImVec2(min.x + 4, min.y + 2), ImVec2(min.x + 4 + pic, min.y + 2 + pic));
					const float tx = min.x + 4 + pic + 10;
					draw->AddText(ImVec2(tx, min.y + 3), ImGui::GetColorU32(ImGuiCol_Text), f.name.c_str());
					std::vector<std::string> names;
					if (!matchedAlias[i].empty())
						names.push_back(matchedAlias[i]);
					for (const std::string& a : f.aliases)
						if (a != matchedAlias[i])
							names.push_back(a);
					std::string sub = L("Steam friend");
					for (size_t k = 0; k < names.size() && k < 3; ++k)
						sub += (k ? ", " : "   " + L("also known as") + " ") + names[k];
					draw->AddText(ImVec2(tx, min.y + 3 + line), ImGui::GetColorU32(ImGuiCol_TextDisabled), sub.c_str());
					ImGui::PopID();
					if (clicked)
					{
						pick(f.steamId, f.name, f.aliases);
						break;
					}
				}
			}
			ImGui::EndChild();
			ImGui::PopStyleVar();
		}
	}

	if (searching)
	{
		ImGui::Dummy(ImVec2(0, 4));
		Spinner((ReplayDb::V2State() == 1 ? L("Searching the replay database...") : L("Searching the replay database (about 10 seconds)...")).c_str());
	}
	else if (search.state == ReplayBrowser::State::Failed)
	{
		ImGui::Dummy(ImVec2(0, 4));
		ImGui::TextColored(Bad(), "%s", search.error.c_str());
	}
	else if (search.state == ReplayBrowser::State::Ready)
	{
		ImGui::Dummy(ImVec2(0, 4));
		const float rowH = ImGui::GetTextLineHeightWithSpacing() * 2 + 8;
		const int shown = (int)(std::min)(search.players.size(), (size_t)6);
		ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 4.0f);
		const float pad = ImGui::GetStyle().WindowPadding.y * 2 + 2;
		if (ImGui::BeginChild("##results", ImVec2(0, rowH * shown + pad), ImGuiChildFlags_Borders))
		{
			for (int i = 0; i < (int)search.players.size(); ++i)
			{
				const ReplayDb::PlayerMatch& p = search.players[i];
				ImGui::PushID(i);
				// One selectable per row; the row's text and sprites are drawn on top of it.
				const ImVec2 min = ImGui::GetCursorScreenPos();
				if (ImGui::Selectable("##row", false, 0, ImVec2(0, rowH - 4)))
					pick(p.steamId, p.name, p.otherNames);
				SteamUserMenu::Attach(p.steamId, p.name);
				const ImVec2 max = ImGui::GetItemRectMax();
				ImDrawList* draw = ImGui::GetWindowDrawList();
				const float line = ImGui::GetTextLineHeightWithSpacing();
				const float pic = rowH - 10;
				SteamAvatars::Draw(draw, p.steamId, ImVec2(min.x + 4, min.y + 2), ImVec2(min.x + 4 + pic, min.y + 2 + pic));
				const float tx = min.x + 4 + pic + 10;
				draw->AddText(ImVec2(tx, min.y + 3), ImGui::GetColorU32(ImGuiCol_Text), p.name.c_str());
				std::string sub = L("Steam ID") + " " + std::to_string(p.steamId) + "   " +
					std::to_string(p.total) + (p.partial ? "+ " : " ") + L("replays found");
				if (!p.otherNames.empty())
					sub += "   " + L("also") + " " + p.otherNames[0] + (p.otherNames.size() > 1 ? ", ..." : "");
				draw->AddText(ImVec2(tx, min.y + 3 + line), ImGui::GetColorU32(ImGuiCol_TextDisabled), sub.c_str());
				// Their most played characters in these results, as small sprites on the right.
				int top[3] = { -1, -1, -1 };
				for (int c = 0; c < kMaxCharacters; ++c)
					for (int k = 0; k < 3; ++k)
						if (p.replaysPerChar[c] > 0 && (top[k] < 0 || p.replaysPerChar[c] > p.replaysPerChar[top[k]]))
						{
							for (int m = 2; m > k; --m)
								top[m] = top[m - 1];
							top[k] = c;
							break;
						}
				const float iconSize = rowH - 8;
				float x = max.x - 4;
				for (int k = 0; k < 3; ++k)
					if (top[k] >= 0)
					{
						x -= iconSize + 4;
						DrawCharacterIcon(draw, top[k], ImVec2(x, min.y), ImVec2(x + iconSize, min.y + iconSize));
					}
				ImGui::PopID();
			}
		}
		ImGui::EndChild();
		ImGui::PopStyleVar();
	}
	EndCard();
}

void ReplayAiWindow::DrawCharacterCard()
{
	if (!BeginCard("##card_char"))
	{
		EndCard();
		return;
	}
	StepTitle(2, L("Which character?").c_str(), m_character >= 0);
	ImGui::Dummy(ImVec2(0, 2));
	// All time, from the database's summaries, when it has them.
	{
		int counts[kMaxCharacters];
		bool loading = false;
		if (AllTimeCounts(m_steamId, -1, counts, &loading))
		{
			if (loading)
			{
				Spinner(L("Looking at their replays...").c_str());
				EndCard();
				return;
			}
			std::vector<int> order;
			for (int c = 0; c < kMaxCharacters && c < getCharactersCount(); ++c)
				if (counts[c] > 0)
					order.push_back(c);
			std::sort(order.begin(), order.end(), [&](int a, int b) { return counts[a] > counts[b]; });
			ImGui::TextColored(Muted(), "%s", L("Every character they have replays of on the database, most played first").c_str());
			TileFlow flow;
			for (int c : order)
			{
				flow.Next(ImGui::GetFontSize() * kTile);
				char id[16];
				sprintf_s(id, "##ch%d", c);
				if (CharacterTile(id, c, Commas(counts[c]).c_str(), m_character == c))
				{
					m_character = c;
					m_opponent = -1;
					m_opponents.clear();
					m_count = 0;
					ReplayBrowser::LoadCharacter(m_steamId, c);
					m_step = 2;
				}
			}
			ImGui::Dummy(ImVec2(0, 4));
			ImGui::PushTextWrapPos(0);
			ImGui::TextColored(Muted(), "%s", L("The number on each is how many replays of them on that character the database has (all time).").c_str());
			ImGui::PopTextWrapPos();
			EndCard();
			return;
		}
	}
	const ReplayBrowser::Profile prof = ReplayBrowser::GetProfile(m_steamId);
	if (prof.state == ReplayBrowser::State::Loading || prof.state == ReplayBrowser::State::None)
	{
		Spinner(L("Looking at their replays...").c_str());
		EndCard();
		return;
	}
	if (prof.state == ReplayBrowser::State::Failed)
	{
		ImGui::TextColored(Bad(), "%s", prof.error.c_str());
		if (ImGui::Button(L("Try again").c_str()))
			ReplayBrowser::LoadProfile(m_steamId);
		EndCard();
		return;
	}

	// Every character they have replays of on the whole database, once those counts are in
	// (one query per character, all at once, about 10 s). Until then, and if they fail, what
	// their newest 100 replays show.
	const bool all = prof.counts == ReplayBrowser::State::Ready;
	const int characters = (std::min)(kMaxCharacters, getCharactersCount());
	std::vector<int> order;
	for (int c = 0; c < characters; ++c)
		if (all ? prof.totalPerChar[c] > 0 || prof.recentPerChar[c] > 0 : prof.recentPerChar[c] > 0)
			order.push_back(c);
	std::sort(order.begin(), order.end(), [&](int a, int b) {
		return all ? (std::max)(prof.totalPerChar[a], 0) > (std::max)(prof.totalPerChar[b], 0) : prof.recentPerChar[a] > prof.recentPerChar[b];
	});
	char buf[160];
	if (all)
		sprintf_s(buf, "%s", L("Every character they have replays of on the database, most played first").c_str());
	else
		sprintf_s(buf, L("Most played in their last %d replays").c_str(), prof.sample);
	ImGui::TextColored(Muted(), "%s", buf);
	if (prof.counts == ReplayBrowser::State::Loading)
		Spinner(L("Counting every character they have played (about 10 seconds)...").c_str());
	TileFlow flow;
	for (int c : order)
	{
		flow.Next(ImGui::GetFontSize() * kTile);
		char id[16], cap[32];
		sprintf_s(id, "##ch%d", c);
		if (all && prof.totalPerChar[c] > 0)
			sprintf_s(cap, "%s", Commas(prof.totalPerChar[c]).c_str());
		else if (prof.recentPerChar[c] > 0)
			sprintf_s(cap, "%d%%", prof.sample ? prof.recentPerChar[c] * 100 / prof.sample : 0);
		else
			cap[0] = 0;
		if (CharacterTile(id, c, cap, m_character == c))
		{
			m_character = c;
			m_opponent = -1;
			m_count = 0;
			ReplayBrowser::LoadCharacter(m_steamId, c);
			m_step = 2;   // picking is choosing: on to the next step
		}
	}
	ImGui::Dummy(ImVec2(0, 4));
	ImGui::PushTextWrapPos(0);
	ImGui::TextColored(Muted(), "%s", (all ? L("The number on each is how many replays of them on that character the database has.")
		: L("A character that is not shown here has no recent replays of this player on the database.")).c_str());
	ImGui::PopTextWrapPos();
	EndCard();
}

void ReplayAiWindow::DrawOpponentCard()
{
	if (!BeginCard("##card_opp"))
	{
		EndCard();
		return;
	}
	StepTitle(3, L("Against whom?").c_str(), true);
	ImGui::Dummy(ImVec2(0, 2));
	const ReplayBrowser::CharacterInfo info = ReplayBrowser::GetCharacter(m_steamId, m_character);
	if (info.state == ReplayBrowser::State::Loading || info.state == ReplayBrowser::State::None)
	{
		Spinner(L("Counting their replays on this character...").c_str());
		EndCard();
		return;
	}
	if (info.state == ReplayBrowser::State::Failed)
	{
		ImGui::TextColored(Bad(), "%s", info.error.c_str());
		if (ImGui::Button(L("Try again").c_str()))
			ReplayBrowser::LoadCharacter(m_steamId, m_character);
		EndCard();
		return;
	}
	ImGui::PushTextWrapPos(0);
	ImGui::TextUnformatted(L("One character makes a specialist: the most accurate bot for that matchup. Ctrl or Shift+click to pick several. Every MU equally makes an all-rounder that can fight anyone; Anyone takes their newest replays, whatever the matchup.").c_str());
	ImGui::PopTextWrapPos();
	ImGui::Dummy(ImVec2(0, 2));

	// All time when the database has its summaries; else the share of their newest replays.
	int counts[kMaxCharacters];
	bool loading = false;
	const bool allTime = AllTimeCounts(m_steamId, m_character, counts, &loading) && !loading;
	std::vector<int> order;
	for (int c = 0; c < kMaxCharacters && c < getCharactersCount(); ++c)
		if (allTime ? counts[c] > 0 : info.recentPerOpponent[c] > 0)
			order.push_back(c);
	std::sort(order.begin(), order.end(), [&](int a, int b) {
		return allTime ? counts[a] > counts[b] : info.recentPerOpponent[a] > info.recentPerOpponent[b];
	});

	// advance: on to the next step (Every MU / Anyone); characters wait for Next, since more
	// can be added with Ctrl or Shift+click.
	auto chosen = [&](bool advance) {
		m_opponent = m_opponents.size() == 1 ? m_opponents[0] : -1;
		if (m_opponent >= 0)
			ReplayBrowser::LoadMatchup(m_steamId, m_character, m_opponent);
		m_count = 0;
		m_perMatchup = 0;
		if (advance)
			m_step = 3;
	};
	TileFlow flow;
	flow.Next(ImGui::GetFontSize() * kTile);
	if (CharacterTile("##opp_every", -2, L("Recommended").c_str(), m_everyMatchup))
	{
		m_everyMatchup = true;
		m_opponents.clear();
		chosen(true);
	}
	if (ImGui::IsItemHovered())
		ImGui::SetTooltip("%s", L("The same number of replays against every character: a bot that can fight anyone. The next step shows how many each matchup gets.").c_str());
	flow.Next(ImGui::GetFontSize() * kTile);
	{
		const std::string cap = info.total >= 0 ? Commas(info.total) : std::string();
		if (CharacterTile("##opp_any", -1, cap.c_str(), !m_everyMatchup && m_opponents.empty()))
		{
			m_everyMatchup = false;
			m_opponents.clear();
			chosen(true);
		}
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("%s", L("Their newest replays, whatever the matchup: mostly the matchups they play most.").c_str());
	}
	for (int c : order)
	{
		flow.Next(ImGui::GetFontSize() * kTile);
		char id[16], cap[32];
		sprintf_s(id, "##op%d", c);
		if (allTime)
			sprintf_s(cap, "%s", Commas(counts[c]).c_str());
		else
			sprintf_s(cap, "%d%%", info.sample ? info.recentPerOpponent[c] * 100 / info.sample : 0);
		const bool on = !m_everyMatchup && std::find(m_opponents.begin(), m_opponents.end(), c) != m_opponents.end();
		if (CharacterTile(id, c, cap, on))
		{
			const ImGuiIO& io = ImGui::GetIO();
			if (m_everyMatchup)
				m_opponents.clear();
			m_everyMatchup = false;
			if (io.KeyShift && m_oppAnchor >= 0)
			{
				// from the last one clicked to this one, in the order shown
				auto a = std::find(order.begin(), order.end(), m_oppAnchor), b = std::find(order.begin(), order.end(), c);
				if (a != order.end() && b != order.end())
				{
					if (a > b)
						std::swap(a, b);
					if (!io.KeyCtrl)
						m_opponents.clear();
					for (auto it = a; it <= b; ++it)
						if (std::find(m_opponents.begin(), m_opponents.end(), *it) == m_opponents.end())
							m_opponents.push_back(*it);
				}
			}
			else if (io.KeyCtrl)
			{
				auto it = std::find(m_opponents.begin(), m_opponents.end(), c);
				if (it != m_opponents.end())
					m_opponents.erase(it);
				else
					m_opponents.push_back(c);
				m_oppAnchor = c;
			}
			else
			{
				m_opponents.assign(1, c);
				m_oppAnchor = c;
			}
			chosen(false);
		}
	}
	ImGui::Dummy(ImVec2(0, 4));
	ImGui::PushTextWrapPos(0);
	if (m_opponents.size() > 1)
		ImGui::TextColored(Good(), "%s", (FormatText(L("%d characters picked: each gets the same number of replays.").c_str(), (int)m_opponents.size()) + " " + L("Press Next.")).c_str());
	else if (m_opponents.size() == 1)
		ImGui::TextColored(Good(), "%s", (FormatText(L("Only against %s.").c_str(), CharName(m_opponents[0]).c_str()) + " " + L("Press Next, or Ctrl+click to add more.")).c_str());
	if (allTime)
		ImGui::TextColored(Muted(), "%s", L("The number on each is how many replays of this matchup the database has (all time).").c_str());
	else
	{
		ImGui::TextColored(Muted(), "%s", L("An opponent that is not shown here has no recent replays against this player on the database.").c_str());
		if (info.sample > 0)
		{
			std::string range = L("Percentages from their newest replays") + " (" + ShortDate(info.oldest) + " - " + ShortDate(info.newest) + ")";
			ImGui::TextColored(Muted(), "%s", range.c_str());
		}
	}
	ImGui::PopTextWrapPos();
	EndCard();
}

void ReplayAiWindow::DrawAmountCard()
{
	if (!BeginCard("##card_amount"))
	{
		EndCard();
		return;
	}
	StepTitle(4, L("How many replays?").c_str(), false);
	if (GetTickCount64() - m_botsReadMs > 3000)
		ReadBots();   // the bots this player already has are offered below
	ImGui::Dummy(ImVec2(0, 2));

	int available = -1;
	bool counting = false;
	if (m_opponent >= 0)
	{
		const ReplayBrowser::MatchupInfo m = ReplayBrowser::GetMatchup(m_steamId, m_character, m_opponent);
		counting = m.state == ReplayBrowser::State::Loading || m.state == ReplayBrowser::State::None;
		available = m.state == ReplayBrowser::State::Ready ? m.total : -1;
	}
	else
	{
		const ReplayBrowser::CharacterInfo c = ReplayBrowser::GetCharacter(m_steamId, m_character);
		counting = c.state == ReplayBrowser::State::Loading;
		available = c.total;
	}

	// What the bot already has (rebuilding adds to it).
	int already = 0;
	// Which bot: one of the bots this player already has of this character, or a new one of
	// its own (their 2022 self beside their 2024 self).
	{
		std::vector<const BotEntry*> theirs;
		for (const BotEntry& b : m_bots)
			if (BotData::RealSteam(b.steamId) == m_steamId && b.character == m_character)
				theirs.push_back(&b);
		if (m_variant == -2)
			m_variant = theirs.empty() ? -1 : BotData::VariantOf(theirs[0]->steamId);
		if (!theirs.empty() && !m_addOnly)
		{
			for (const BotEntry* b : theirs)
			{
				const int v = BotData::VariantOf(b->steamId);
				// Sized to the text: the title and the player name are the user's and the server's.
				const std::string label = FormatText(L("Add to \"%s\" (%d replays)").c_str(),
					(b->title.empty() ? b->name + "'s " + CharName(b->character) : b->title).c_str(), b->replays);
				ImGui::PushID(v);
				if (Radio(label.c_str(), m_variant == v) && m_variant != v)
				{
					m_variant = v;
					m_datesFromBot = false;
					m_count = 0;
				}
				ImGui::PopID();
			}
			if (Radio(L("Make a separate bot").c_str(), m_variant == -1) && m_variant != -1)
			{
				m_variant = -1;
				m_count = 0;
			}
			ImGui::ShowHelpMarkerSameLine(L("A player can have several bots of the same character, each built from different replays: for example one from 2022 and one from 2024. Rename them on the bot list to tell them apart.").c_str());
			ImGui::Dummy(ImVec2(0, 2));
		}
	}
	for (const BotEntry& b : m_bots)
		if (m_variant >= 0 && b.steamId == BotData::BotKey(m_steamId, m_variant) && b.character == m_character)
		{
			already = m_opponent >= 0 ? b.replaysPerOpponent[m_opponent] : b.replays;
			// Adding to a bot keeps to the dates it was built from, unless changed here.
			if (!m_datesFromBot)
			{
				m_datesFromBot = true;
				m_limitDates = b.dateFrom || b.dateTo;
				m_dateFrom = b.dateFrom;
				m_dateTo = b.dateTo;
				m_winsOnly = b.winsOnly;
			}
		}

	// Every matchup equally, or several picked in "Against whom?": the same number against
	// each (an all-rounder of those matchups).
	const bool every = m_opponent < 0 && (m_everyMatchup || m_opponents.size() > 1);
	const bool picked = every && !m_everyMatchup;
	std::vector<int> adds(kMaxCharacters, 0);
	bool planCounting = false;
	if (every)
	{
		const BotEntry* adding = nullptr;
		for (const BotEntry& b : m_bots)
			if (m_variant >= 0 && b.steamId == BotData::BotKey(m_steamId, m_variant) && b.character == m_character)
				adding = &b;
		const int recommended = picked ? kRecommendedPickedMatchup : kRecommendedPerMatchup;
		if (m_perMatchup <= 0)
			m_perMatchup = recommended;
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(L("Each matchup up to").c_str());
		ImGui::SameLine();
		ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.4f);
		// From 1, as with one opponent: a small bot is the user's choice, the plan below warns
		// about every matchup it leaves thin (Ð 2026-12-21).
		ImGui::SliderInt("##permatchup", &m_perMatchup, 1, 1000, L("%d replays").c_str(), ImGuiSliderFlags_AlwaysClamp);
		for (int p : { 50, 100, 200, 400 })
		{
			ImGui::SameLine();
			char label[16];
			sprintf_s(label, "%d##pm", p);
			if (ImGui::Button(label))
				m_perMatchup = p;
		}
		{
			char buf[400];
			if (picked)
				sprintf_s(buf, L("Recommended: %d per matchup. From %d replays a matchup plays from its own replays only, so each one learns like a bot of that matchup alone, which keeps improving up to about 400-600.").c_str(),
					recommended, kMatchupOnlyMin);
			else
				sprintf_s(buf, L("Recommended: %d per matchup. From %d replays a matchup plays from its own replays only (below that it also borrows from the other matchups, which plays less like the player); more keeps helping, but less with each step, and every character adds to the time.").c_str(),
					recommended, kMatchupOnlyMin);
			ImGui::PushTextWrapPos(0);
			ImGui::TextColored(Muted(), "%s", buf);
			ImGui::PopTextWrapPos();
		}

		// How many each matchup has on the database (a few counts at a time), what the bot
		// already has, and what this adds.
		struct Row { int c, db, have; bool failed; };
		std::vector<Row> rows;
		int allTime[kMaxCharacters];
		bool allTimeLoading = false;
		const bool haveAllTime = AllTimeCounts(m_steamId, m_character, allTime, &allTimeLoading);
		int inFlight = 0;
		for (int c = 0; c < kMaxCharacters && c < getCharactersCount(); ++c)
			if (ReplayBrowser::GetMatchup(m_steamId, m_character, c).state == ReplayBrowser::State::Loading)
				++inFlight;
		for (int c = 0; c < kMaxCharacters && c < getCharactersCount(); ++c)
		{
			if (picked && std::find(m_opponents.begin(), m_opponents.end(), c) == m_opponents.end())
				continue;
			ReplayBrowser::MatchupInfo m;
			if (haveAllTime)
			{
				// the database's summary: one answer for every matchup
				m.state = allTimeLoading ? ReplayBrowser::State::Loading : ReplayBrowser::State::Ready;
				m.total = allTime[c];
			}
			else
				m = ReplayBrowser::GetMatchup(m_steamId, m_character, c);
			if (m.state == ReplayBrowser::State::None && inFlight < 4)
			{
				ReplayBrowser::LoadMatchup(m_steamId, m_character, c);
				++inFlight;
				m.state = ReplayBrowser::State::Loading;
			}
			const int have = adding ? adding->replaysPerOpponent[c] : 0;
			const bool known = m.state == ReplayBrowser::State::Ready;
			planCounting = planCounting || m.state == ReplayBrowser::State::Loading || m.state == ReplayBrowser::State::None;
			const int db = known ? m.total : -1;
			if (db == 0 && have == 0 && !picked)
				continue;
			int add = (std::max)(0, m_perMatchup - have);
			if (db >= 0)
				add = (std::min)(add, (std::max)(0, db - have));
			adds[c] = add;
			rows.push_back({ c, db, have, m.state == ReplayBrowser::State::Failed });
		}
		std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.db != b.db ? a.db > b.db : a.c < b.c; });
		// Thin matchups, by why: the player has no more of them, or the count chosen above
		// stops short of what the database has (Ð 2026-12-21: the warning said "no more of
		// them" for both).
		int total = 0, thinNoMore = 0, thinChosen = 0;
		for (const Row& r : rows)
		{
			total += adds[r.c];
			if (r.have + adds[r.c] < kMatchupOnlyMin && !planCounting)
			{
				if (r.db < 0 || r.have + adds[r.c] < r.db)
					++thinChosen;
				else
					++thinNoMore;
			}
		}
		m_count = total;
		const float rowH = ImGui::GetTextLineHeightWithSpacing();
		if (ImGui::BeginTable("##plan", 4, ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp,
			ImVec2(0, rowH * (std::min)(10.5f, rows.size() + 1.5f))))
		{
			ImGui::TableSetupScrollFreeze(0, 1);
			ImGui::TableSetupColumn(L("Against").c_str(), ImGuiTableColumnFlags_WidthStretch, 2.0f);
			ImGui::TableSetupColumn(L("On the database").c_str(), ImGuiTableColumnFlags_WidthStretch, 1.2f);
			ImGui::TableSetupColumn(L("The bot has").c_str(), ImGuiTableColumnFlags_WidthStretch, 1.0f);
			ImGui::TableSetupColumn(L("Adds").c_str(), ImGuiTableColumnFlags_WidthStretch, 1.0f);
			ImGui::TableHeadersRow();
			for (const Row& r : rows)
			{
				ImGui::TableNextRow();
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(CharName(r.c).c_str());
				ImGui::TableNextColumn();
				if (r.db >= 0)
					ImGui::TextUnformatted(Commas(r.db).c_str());
				else
					ImGui::TextColored(Muted(), "%s", r.failed ? "?" : "...");
				if (r.failed && ImGui::IsItemHovered())
					ImGui::SetTooltip("%s", L("Could not be counted: the build takes as many as it finds.").c_str());
				ImGui::TableNextColumn();
				ImGui::TextColored(r.have ? ImGui::GetStyleColorVec4(ImGuiCol_Text) : Muted(), "%s", Commas(r.have).c_str());
				ImGui::TableNextColumn();
				const int after = r.have + adds[r.c];
				ImGui::TextColored(adds[r.c] == 0 ? Muted() : after < kMatchupOnlyMin && r.db >= 0 ? Warn() : Good(), "%s%s", adds[r.c] ? "+" : "", Commas(adds[r.c]).c_str());
				if (ImGui::IsItemHovered() && after < kMatchupOnlyMin && r.db >= 0)
					ImGui::SetTooltip(L("%d after this: under %d, so against this character the bot also borrows from its other matchups.").c_str(), after, kMatchupOnlyMin);
			}
			ImGui::EndTable();
		}
		if (planCounting)
			Spinner(L("Counting the replays of each matchup...").c_str());
		else
		{
			char buf[300];
			sprintf_s(buf, L("%d replays in all, against %d characters.").c_str(), total, (int)rows.size());
			ImGui::TextUnformatted(buf);
			ImGui::PushTextWrapPos(0);
			if (thinChosen > 0)
			{
				sprintf_s(buf, L("%d matchups stay under %d replays with the count chosen above: against those the bot also borrows from its other matchups.").c_str(), thinChosen, kMatchupOnlyMin);
				ImGui::TextColored(Warn(), "%s", buf);
			}
			if (thinNoMore > 0)
			{
				sprintf_s(buf, L("%d matchups stay under %d replays (the player has no more of them): against those the bot also borrows from its other matchups.").c_str(), thinNoMore, kMatchupOnlyMin);
				ImGui::TextColored(Warn(), "%s", buf);
			}
			ImGui::PopTextWrapPos();
		}
		ImGui::Dummy(ImVec2(0, 2));
	}

	std::string matchup = m_playerName + "'s " + CharName(m_character) +
		(m_opponent >= 0 ? " " + L("vs") + " " + CharName(m_opponent) : "");
	if (every)
		;   // the plan above says it
	else if (counting)
		Spinner((L("Counting replays of") + " " + matchup + "...").c_str());
	else if (available >= 0)
		ImGui::Text("%s: %s %s", matchup.c_str(), Commas(available).c_str(), L("replays on the database").c_str());
	if (already > 0 && !every)
		ImGui::TextColored(Muted(), L("This bot already learned from %d of them; building again adds new ones.").c_str(), already);

	const int left = available > 0 ? (std::max)(0, available - already) : -1;
	const int maxCount = left > 0 ? (std::min)(left, 2000) : (left == 0 ? 1 : 1000);
	// What to add: up to the recommended total, or another 100 once the bot is past it.
	const int suggested = already >= kRecommended ? 100 : Recommended(available) - already;
	if (!every)   // (in an all-rounder m_count is the plan's total)
	{
		if (m_count <= 0)
			m_count = (std::min)((std::max)(suggested, 1), maxCount);
		if (m_count > maxCount)
			m_count = maxCount;
		ImGui::Dummy(ImVec2(0, 2));
		ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.55f);
		ImGui::SliderInt("##count", &m_count, 1, maxCount, L("%d replays").c_str(), ImGuiSliderFlags_AlwaysClamp);
		const int presets[] = { 100, 300, 500, 1000 };
		for (int p : presets)
		{
			if (p > maxCount)
				continue;
			ImGui::SameLine();
			char label[16];
			sprintf_s(label, "%d", p);
			if (ImGui::Button(label))
				m_count = p;
		}

		char buf[320];
		if (already >= kRecommended)
			sprintf_s(buf, L("This bot already has the recommended %d replays. Adding more helps with rare situations; the newest ones it does not have yet come first.").c_str(), kRecommended);
		else
			sprintf_s(buf, L("Recommended: %d, newest first. More replays cover more situations, but past a few hundred the gain gets small, and older replays may not match how they play now.").c_str(), Recommended(available));
		ImGui::PushTextWrapPos(0);
		ImGui::TextColored(Muted(), "%s", buf);
		ImGui::PopTextWrapPos();
	}
	// Which era of the player.
	ImGui::Dummy(ImVec2(0, 4));
	if (Radio(L("Replays from any date (recommended)").c_str(), !m_limitDates))
		m_limitDates = false;
	if (Radio(L("Only replays between two dates").c_str(), m_limitDates))
		m_limitDates = true;
	ImGui::ShowHelpMarkerSameLine(L("Builds the bot from how the player played in a certain period: for example only before they stopped playing seriously, or only their latest months. Leave a side open for no limit there.").c_str());
	if (m_limitDates)
	{
		ImGui::AlignTextToFramePadding();
		ImGui::Text("%s", L("From").c_str());
		ImGui::SameLine();
		DatePicker("from", m_dateFrom, L("the first replay"));
		ImGui::SameLine();
		ImGui::AlignTextToFramePadding();
		ImGui::Text("%s", L("to").c_str());
		ImGui::SameLine();
		DatePicker("to", m_dateTo, L("the latest replay"));
		if (m_dateFrom && m_dateTo && m_dateFrom > m_dateTo)
			ImGui::TextColored(Bad(), "%s", L("The first date is after the last one: no replay can match.").c_str());
	}
	CheckLabel(L("Only matches they won").c_str(), &m_winsOnly);
	ImGui::ShowHelpMarkerSameLine(L("Leaves out the matches the player lost: the bot learns from their better games, from about half as many replays. Off is recommended: how a player loses is part of how they play.").c_str());

	// How many replays the choices above leave, counted from the player's own list before
	// anything is built.
	const bool filtered = m_limitDates || m_winsOnly;
	int filteredLeft = -1;   // what the dates / wins-only leave, once counted
	if (filtered)
	{
		ReplayBrowser::LoadMatchList(m_steamId, m_character, m_opponent);
		const ReplayBrowser::MatchList list = ReplayBrowser::GetMatchList(m_steamId, m_character, m_opponent);
		const int from = m_limitDates ? m_dateFrom : 0;
		const int to = m_limitDates ? m_dateTo : 0;
		ImGui::PushTextWrapPos(0);
		if (list.state == ReplayBrowser::State::Loading || list.state == ReplayBrowser::State::None)
		{
			char text[160];
			sprintf_s(text, L("Reading the player's replay list to count these (%d of %d)...").c_str(), list.pagesLoaded, (std::max)(list.pagesTotal, 1));
			Spinner(text);
		}
		else if (list.state == ReplayBrowser::State::Failed)
			ImGui::TextColored(Bad(), "%s", (L("Could not read the replay list: ") + list.error).c_str());
		else
		{
			const int n = list.Count(from, to, m_winsOnly);
			filteredLeft = n;
			char text[400];
			// Thresholds from the scorecards of one player's bot cut to 25..720 replays (the Ghost Bots development notes,
			// "How many replays", 2026-11-16): 77 / 78 / 80 / 83 / 84 / 86 of 100.
			if (n < 50)
			{
				sprintf_s(text, L("Only %d replays match: the bot will repeat itself a lot. In our tests a bot made from 25 replays scored 77/100 for playing like the player, from 200 83/100, from 700 86/100. Widen the dates or drop a filter.").c_str(), n);
				ImGui::TextColored(Bad(), "%s", text);
			}
			else if (n < 200)
			{
				sprintf_s(text, L("%d replays match: enough for a bot, but 200 or more play noticeably closer to the player (in our tests 100 replays scored 80/100, 200: 83/100, 700: 86/100).").c_str(), n);
				ImGui::TextColored(Warn(), "%s", text);
			}
			else
			{
				sprintf_s(text, L("%d replays match: enough for a good bot.").c_str(), n);
				ImGui::TextColored(Good(), "%s", text);
			}
			if (m_count > n && n > 0 && !every)
				m_count = n;
			if (already > 0)
				ImGui::TextColored(Muted(), "%s", L("Replays this bot already has from outside these filters stay in it: make a separate bot for a different era.").c_str());
		}
		ImGui::PopTextWrapPos();
	}

	// How many the bot ends up with, whatever limits it: the warnings above count what the
	// database has, so a low count picked on the slider had none (Ð 2026-12-21). Thresholds
	// as there (scorecards of one player's bot cut to 25..720 replays, 2026-11-16).
	if (!every && !counting)
	{
		const int cap = filtered ? filteredLeft : left;   // -1 still counting / unknown
		const bool fewerChosen = cap > 0 && m_count < cap;
		const int botReplays = already + m_count;
		// With filters on and nothing left out by the slider, the count above already said it.
		if (botReplays < 200 && (fewerChosen || (!filtered && cap > 0)))
		{
			char text[400];
			if (botReplays < 50)
				sprintf_s(text, L("The bot will learn from %d replays: it will repeat itself a lot. In our tests a bot made from 25 replays scored 77/100 for playing like the player, from 200 83/100, from 700 86/100.").c_str(), botReplays);
			else
				sprintf_s(text, L("The bot will learn from %d replays: enough for a bot, but 200 or more play noticeably closer to the player (in our tests 100 replays scored 80/100, 200: 83/100, 700: 86/100).").c_str(), botReplays);
			std::string line = text;
			line += " ";
			line += fewerChosen ? L("The player has more: move the slider up for a closer bot.") : L("The player has no more of them.");
			ImGui::PushTextWrapPos(0);
			ImGui::TextColored(botReplays < 50 ? Bad() : Warn(), "%s", line.c_str());
			ImGui::PopTextWrapPos();
		}
	}

	// The whole job, not only the recording: the bot is trained, tested and scored after it
	// (BotPipeline), on everything it has once these are in.
	{
		int botTotal = m_count;
		for (const BotEntry& b : m_bots)
			if (m_variant >= 0 && b.steamId == BotData::BotKey(m_steamId, m_variant) && b.character == m_character)
				botTotal += b.replays;
		const BotTiming::Estimate est = BotTiming::Make(m_count, botTotal);
		ImGui::Text("%s %s", L("Estimated time:").c_str(), Duration(est.Total()).c_str());
		ImGui::SameLine();
		ImGui::TextColored(Muted(), "%s", L("(the game plays the replays at high speed; keep it open)").c_str());
		const std::string parts = FormatText(L("Downloading and recording %s, training %s (%s), combo routes %s, test %s, scorecard %s.").c_str(),
			Duration(est.record).c_str(), Duration(est.train).c_str(),
			(est.gpu ? L("graphics card") : L("processor only")).c_str(), Duration(est.routes).c_str(), Duration(est.test).c_str(), Duration(est.score).c_str());
		ImGui::PushTextWrapPos(0);
		ImGui::TextColored(Muted(), "%s %s", parts.c_str(), (est.measured ? L("From this PC's earlier builds.")
			: L("From our own measurements until this PC has finished a bot; then from its own times.")).c_str());
		ImGui::PopTextWrapPos();
	}

	ImGui::Dummy(ImVec2(0, 4));
	// What to build, for the buttons (here when adding to a bot; on "Configure your bot" when
	// making one).
	{
		BotBuilder::Request req;
		const BotEntry* target = m_addTarget.Set() ? Find(m_addTarget) : nullptr;
		if (target)
		{
			// Into that bot, whoever the replays are from; it keeps its own name.
			req.steamId = target->steamId;
			req.playerName = target->name;
			if (BotData::RealSteam(target->steamId) != m_steamId)
				req.sourceSteam = m_steamId;
		}
		else
		{
			// A separate bot takes the first number this player's bots of the character do not use.
			int variant = m_variant;
			if (variant < 0)
				for (variant = 0; variant < BotData::kMaxVariants; ++variant)
				{
					bool used = false;
					for (const BotEntry& b : m_bots)
						used = used || (b.steamId == BotData::BotKey(m_steamId, variant) && b.character == m_character);
					if (!used)
						break;
				}
			req.steamId = BotData::BotKey(m_steamId, variant);
			req.playerName = m_playerName;
		}
		req.character = m_character;
		req.opponent = m_opponent;
		req.replayCount = m_count;
		if (every)
			req.perOpponent = adds;
		if (m_limitDates)
		{
			req.dateFrom = m_dateFrom;
			req.dateTo = m_dateTo;
		}
		req.winsOnly = m_winsOnly;
		m_pendingRequest = req;
		m_pendingWhyNot.clear();
		if (every && !planCounting && m_count <= 0)
			m_pendingWhyNot = L("every matchup already has that many replays, or the player has no more");
		m_pendingCanStart = BotBuilder::CanStartHere(m_pendingWhyNot) && !counting && !(every && (planCounting || m_count <= 0));
		m_pendingCannotList = counting || (every && (planCounting || m_count <= 0));
	}
	if (m_variant >= 0 || m_addTarget.Set())
		DrawBuildButtons();
	else
	{
		ImGui::PushTextWrapPos(0);
		ImGui::TextColored(Muted(), "%s", L("Next: name the bot and choose its colours.").c_str());
		ImGui::PopTextWrapPos();
	}
	EndCard();
}

// The small window over the game while a bot is being made: the same card as the Ghost Bots
// page (DrawJobCard).
void ReplayAiWindow::DrawBuildCard()
{
	DrawJobCard(true);
}

bool ReplayAiWindow::JobCardFloats() const
{
	if (m_devBuildWindow)
		return true;
	const BotPipeline::Status live = BotPipeline::GetStatus();
	if (live.active)
	{
		// The game is playing replays for the job: every other window is dropped then
		// (WindowManager), so a hidden card would leave nothing on screen and no way back to it
		// or to Stop. Not only Record and Test: Routes and Edges play replays too, and a card
		// hidden there locked the user out until the bot was done (Kam 2026-12-21).
		const bool gameNeeded = live.step == BotPipeline::Step_Record || live.step == BotPipeline::Step_Test || BotBuilder::Busy();
		return gameNeeded || m_jobHiddenFor != live.startedMs;
	}
	if (BotBuilder::Busy())
		return true;
	// A job that ended in this session (finished, stopped or failed) stays up until it is closed.
	const BotPipeline::Status last = BotPipeline::GetLast();
	return last.startedMs && last.startedMs != m_resultClosedFor;
}

// ---- My bots ---------------------------------------------------------------------------------

namespace
{
	// A bot made before bot.ini carried its summary (or imported from such a build): the
	// summary is worked out once, on a worker thread, from the recording headers, and written
	// into bot.ini. The bot list itself only ever reads bot.ini.
	std::mutex g_summaryMutex;
	std::vector<std::wstring> g_summarising;

	void SummariseInBackground(const std::wstring& folder)
	{
		{
			std::lock_guard<std::mutex> lock(g_summaryMutex);
			if (std::find(g_summarising.begin(), g_summarising.end(), folder) != g_summarising.end())
				return;
			g_summarising.push_back(folder);
		}
		BackgroundIo::Post([folder]() {
			int replays = 0;
			long long frames = 0;
			int perOpponent[40] = {};
			FILE* f = nullptr;
			if (_wfopen_s(&f, (folder + L"\\frames.bin").c_str(), L"rb") == 0 && f)
			{
				BotData::SegmentHeader sh;
				while (fread(&sh, sizeof(sh), 1, f) == 1 && sh.magic == BotData::kSegmentMagic)
				{
					++replays;
					frames += sh.frameCount;
					if (sh.oppChar < 40)
						++perOpponent[sh.oppChar];
					if (fseek(f, sh.compressedSize, SEEK_CUR) != 0)
						break;
				}
				fclose(f);
			}
			std::wstring opponents;
			for (int c = 0; c < 40; ++c)
				if (perOpponent[c] > 0)
					opponents += (opponents.empty() ? L"" : L",") + std::to_wstring(c) + L":" + std::to_wstring(perOpponent[c]);
			const std::wstring ini = folder + L"\\bot.ini";
			WritePrivateProfileStringW(L"Bot", L"Replays", std::to_wstring(replays).c_str(), ini.c_str());
			WritePrivateProfileStringW(L"Bot", L"Frames", std::to_wstring(frames).c_str(), ini.c_str());
			WritePrivateProfileStringW(L"Bot", L"Opponents", opponents.empty() ? L"-" : opponents.c_str(), ini.c_str());
		});
	}
}

namespace
{
	// Network versions by bot folder, with model.bin's write time when read (worker thread).
	struct ModelVersionEntry { unsigned long long written = 0; int version = 0; };
	std::mutex g_versionMutex;
	std::map<std::wstring, ModelVersionEntry> g_modelVersions;
	std::set<std::wstring> g_versionsPending;

	unsigned long long WrittenTime(const std::wstring& path)
	{
		WIN32_FILE_ATTRIBUTE_DATA a;
		return GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)
			? ((unsigned long long)a.ftLastWriteTime.dwHighDateTime << 32) | a.ftLastWriteTime.dwLowDateTime : 0ull;
	}

	// The network version known for this folder's current model.bin, -1 = not read yet.
	int KnownModelVersion(const std::wstring& folder)
	{
		const unsigned long long written = WrittenTime(folder + L"\\model.bin");
		if (!written)
			return 0;
		std::lock_guard<std::mutex> lock(g_versionMutex);
		const auto it = g_modelVersions.find(folder);
		return it != g_modelVersions.end() && it->second.written == written ? it->second.version : -1;
	}

	// Works out on a worker thread what a bot's list entry cannot read from bot.ini: its
	// network's version, and (an older bot) its oldest recording version, written into bot.ini.
	void VersionsInBackground(const std::wstring& folder, bool recording)
	{
		{
			std::lock_guard<std::mutex> lock(g_versionMutex);
			if (!g_versionsPending.insert(folder).second)
				return;
		}
		BackgroundIo::Post([folder, recording]() {
			if (recording)
			{
				const int oldest = BotData::OldestRecordingVersion(folder);
				if (oldest > 0)
					WritePrivateProfileStringW(L"Bot", L"Recording", std::to_wstring(oldest).c_str(), (folder + L"\\bot.ini").c_str());
			}
			const unsigned long long written = WrittenTime(folder + L"\\model.bin");
			const int version = BotData::ModelVersion(folder);
			std::lock_guard<std::mutex> lock(g_versionMutex);
			g_modelVersions[folder] = { written, version };
			g_versionsPending.erase(folder);
		});
	}
}

// The bots, from their bot.ini files alone: nothing of a bot is loaded until it is fought.
// The bots, read again on the background I/O thread: each is a dozen small file reads (bot.ini,
// custom.ini, its scorecard), on the game thread that was 2-5 s with 38 bots while a bot's
// recordings were loading from the hard drive (2026-11-22, online: the room dropped the player).
// The list on screen stays until the new one is in.
void ReplayAiWindow::ReadBots()
{
	m_botsReadMs = GetTickCount64();
	ApplyScannedBots();
	if (m_botsPending)
		return;   // one read at a time
	auto pending = std::make_shared<PendingBots>();
	m_botsPending = pending;
	BackgroundIo::Post([pending]() {
		std::vector<BotEntry> bots = ScanBots();
		SaveBotCache(bots);
		// Every bot's training cache, behind anything on screen: "Training replays" then opens
		// from one small file instead of reading frames.bin and a replay file per replay. Its
		// recordings are put in one piece on the disk first when they are scattered (loads).
		static std::mutex queuedMutex;
		static std::set<std::pair<uint64_t, int>> queued;
		for (const BotEntry& b : bots)
		{
			const std::pair<uint64_t, int> key(b.steamId, b.character);
			{
				std::lock_guard<std::mutex> lock(queuedMutex);
				if (!queued.insert(key).second)
					continue;
			}
			BackgroundIo::Post([key]() {
				const std::wstring folder = BotData::BotFolder(key.first, key.second);
				WIN32_FILE_ATTRIBUTE_DATA a = {};
				FILETIME now;
				GetSystemTimeAsFileTime(&now);
				const auto ticks = [](const FILETIME& t) { return ((unsigned long long)t.dwHighDateTime << 32) | t.dwLowDateTime; };
				// (not while it is being recorded: written in the last two minutes)
				if (GetFileAttributesExW((folder + L"\\frames.bin").c_str(), GetFileExInfoStandard, &a) &&
					ticks(now) - ticks(a.ftLastWriteTime) > 120ull * 10000000ull)
					BotData::DefragmentRecordings(folder);   // its loads read it in one sweep of the disk
				ReplayLibrary::RefreshBotReplayCache(key.first, key.second);
				std::lock_guard<std::mutex> lock(queuedMutex);
				queued.erase(key);
			});
		}
		std::lock_guard<std::mutex> lock(pending->mutex);
		pending->bots.swap(bots);
		pending->ready = true;
	}, true);
	if (!m_botsEverRead && !m_cacheTried)
	{
		// the list as last read, posted after the read so it runs first: one small file
		m_cacheTried = true;
		auto cached = std::make_shared<PendingBots>();
		m_cachePending = cached;
		BackgroundIo::Post([cached]() {
			std::vector<BotEntry> bots;
			const bool ok = LoadBotCache(bots);
			std::lock_guard<std::mutex> lock(cached->mutex);
			if (ok)
				cached->bots.swap(bots);
			cached->ready = true;
		}, true);
	}
}

namespace
{
	const wchar_t* const kBotCacheFile = L"BBCF_IM\\ReplayAI\\bots_cache.bin";
	constexpr uint32_t kBotCacheMagic = 0x43544C42, kBotCacheVersion = 1;   // "BLTC"
}

void ReplayAiWindow::SaveBotCache(const std::vector<BotEntry>& bots)
{
	std::string out;
	auto put = [&out](const void* p, size_t n) { out.append((const char*)p, n); };
	auto putStr = [&](const std::string& v) { const uint32_t n = (uint32_t)v.size(); put(&n, 4); put(v.data(), n); };
	auto putWStr = [&](const std::wstring& v) { const uint32_t n = (uint32_t)v.size(); put(&n, 4); put(v.data(), n * sizeof(wchar_t)); };
	const uint32_t count = (uint32_t)bots.size();
	put(&kBotCacheMagic, 4); put(&kBotCacheVersion, 4); put(&count, 4);
	for (const BotEntry& b : bots)
	{
		putStr(b.name); put(&b.steamId, 8); put(&b.character, 4); put(&b.replays, 4); put(&b.frames, 8);
		put(b.replaysPerOpponent, sizeof(b.replaysPerOpponent)); putWStr(b.folder);
		const uint8_t flags = (b.trained ? 1 : 0) | (b.winsOnly ? 2 : 0) | (b.mixed ? 4 : 0) | (b.finished ? 8 : 0) | (b.outdated ? 16 : 0);
		put(&flags, 1);
		putStr(b.title); put(&b.dateFrom, 4); put(&b.dateTo, 4); put(&b.colour, 4); put(&b.playerColour, 4); put(&b.variety, 4);
		putStr(b.palette); put(&b.score, 8); put(&b.madeTime, 8); putStr(b.folderPath); putStr(b.creator); putStr(b.description);
		putStr(b.missing); put(&b.recordingVersion, 4); put(&b.modelVersion, 4);
	}
	const std::wstring path = GamePathW(kBotCacheFile), temp = path + L".new";
	FILE* f = nullptr;
	if (_wfopen_s(&f, temp.c_str(), L"wb") != 0 || !f)
		return;
	const bool wrote = fwrite(out.data(), 1, out.size(), f) == out.size();
	fclose(f);
	if (!wrote || !MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
		DeleteFileW(temp.c_str());
}

bool ReplayAiWindow::LoadBotCache(std::vector<BotEntry>& bots)
{
	FILE* f = nullptr;
	if (_wfopen_s(&f, GamePathW(kBotCacheFile).c_str(), L"rb") != 0 || !f)
		return false;
	std::string data;
	char buf[65536];
	size_t got;
	while ((got = fread(buf, 1, sizeof(buf), f)) > 0)
		data.append(buf, got);
	fclose(f);
	size_t at = 0;
	bool ok = true;
	auto take = [&](void* p, size_t n) { if (!ok || at + n > data.size()) { ok = false; return; } memcpy(p, data.data() + at, n); at += n; };
	auto takeStr = [&](std::string& v) { uint32_t n = 0; take(&n, 4); if (!ok || n > 1u << 20 || at + n > data.size()) { ok = false; return; } v.assign(data.data() + at, n); at += n; };
	auto takeWStr = [&](std::wstring& v) { uint32_t n = 0; take(&n, 4); if (!ok || n > 1u << 16 || at + n * sizeof(wchar_t) > data.size()) { ok = false; return; } v.assign((const wchar_t*)(data.data() + at), n); at += n * sizeof(wchar_t); };
	uint32_t magic = 0, version = 0, count = 0;
	take(&magic, 4); take(&version, 4); take(&count, 4);
	if (!ok || magic != kBotCacheMagic || version != kBotCacheVersion || count > 100000)
		return false;
	std::vector<BotEntry> out;
	for (uint32_t i = 0; ok && i < count; ++i)
	{
		BotEntry b;
		takeStr(b.name); take(&b.steamId, 8); take(&b.character, 4); take(&b.replays, 4); take(&b.frames, 8);
		take(b.replaysPerOpponent, sizeof(b.replaysPerOpponent)); takeWStr(b.folder);
		uint8_t flags = 0;
		take(&flags, 1);
		b.trained = flags & 1; b.winsOnly = (flags & 2) != 0; b.mixed = (flags & 4) != 0; b.finished = (flags & 8) != 0; b.outdated = (flags & 16) != 0;
		takeStr(b.title); take(&b.dateFrom, 4); take(&b.dateTo, 4); take(&b.colour, 4); take(&b.playerColour, 4); take(&b.variety, 4);
		takeStr(b.palette); take(&b.score, 8); take(&b.madeTime, 8); takeStr(b.folderPath); takeStr(b.creator); takeStr(b.description);
		takeStr(b.missing); take(&b.recordingVersion, 4); take(&b.modelVersion, 4);
		out.push_back(std::move(b));
	}
	if (!ok)
		return false;
	bots.swap(out);
	return true;
}

void ReplayAiWindow::ApplyScannedBots()
{
	if (m_cachePending)
	{
		// the cached list, only while nothing live has come in yet
		const std::shared_ptr<PendingBots> cached = m_cachePending;
		std::lock_guard<std::mutex> lock(cached->mutex);
		if (cached->ready)
		{
			if (!m_botsEverRead && !cached->bots.empty())
			{
				m_bots.swap(cached->bots);
				m_foldersRead = false;   // folders named only by a bot's Folder setting come with the bots
			}
			m_cachePending.reset();
		}
	}
	if (!m_botsPending)
		return;
	const std::shared_ptr<PendingBots> pending = m_botsPending;
	std::lock_guard<std::mutex> lock(pending->mutex);
	if (!pending->ready)
		return;
	m_bots.swap(pending->bots);
	m_botsEverRead = true;
	m_foldersRead = false;
	m_botsPending.reset();
}

// The bots, from their bot.ini files alone (background I/O thread).
std::vector<ReplayAiWindow::BotEntry> ReplayAiWindow::ScanBots()
{
	std::vector<BotEntry> bots;
	const std::wstring root = GamePathW(L"BBCF_IM\\ReplayAI\\Bots\\");
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW((root + L"*").c_str(), &fd);
	if (h == INVALID_HANDLE_VALUE)
		return bots;
	do
	{
		if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.')
			continue;
		BotEntry b;
		b.folder = root + fd.cFileName;
		const std::wstring ini = b.folder + L"\\bot.ini";
		if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES ||
			GetFileAttributesW((b.folder + L"\\frames.bin").c_str()) == INVALID_FILE_ATTRIBUTES)
			continue;
		wchar_t buf[1024];
		b.name = BotData::BotIniName(b.folder, "?");
		GetPrivateProfileStringW(L"Bot", L"SteamId", L"0", buf, 256, ini.c_str());
		b.steamId = _wcstoui64(buf, nullptr, 10);
		b.character = GetPrivateProfileIntW(L"Bot", L"Character", -1, ini.c_str());
		b.trained = GetFileAttributesW((b.folder + L"\\model.bin").c_str()) != INVALID_FILE_ATTRIBUTES;
		{
			// The versions it was made with, from bot.ini (the recorder writes Recording) and a
			// cache of the network's: reading frames.bin's headers here froze the game for 80 s
			// on opening the page with a cold hard drive (2026-11-22). A bot without them yet is
			// worked out on a worker thread and shows them a few seconds later.
			b.recordingVersion = BotData::RecordingVersion(b.folder);
			b.modelVersion = KnownModelVersion(b.folder);
			if (b.recordingVersion == 0 || b.modelVersion < 0)
				VersionsInBackground(b.folder, b.recordingVersion == 0);
			b.modelVersion = (std::max)(0, b.modelVersion);
			b.outdated = (b.recordingVersion > 0 && b.recordingVersion < BotData::kSegmentVersion) ||
				(b.modelVersion > 0 && b.modelVersion < BotData::kModelVersion);
		}
		{
			const std::wstring custom = b.folder + L"\\custom.ini";
			GetPrivateProfileStringW(L"Bot", L"Title", L"", buf, 256, custom.c_str());
			b.title = utf16_to_utf8(buf);
			b.dateFrom = GetPrivateProfileIntW(L"Bot", L"DateFrom", 0, custom.c_str());
			b.dateTo = GetPrivateProfileIntW(L"Bot", L"DateTo", 0, custom.c_str());
			b.winsOnly = GetPrivateProfileIntW(L"Bot", L"WinsOnly", 0, custom.c_str()) != 0;
			b.colour = (int)GetPrivateProfileIntW(L"Bot", L"Colour", -1, custom.c_str());
			b.variety = (int)GetPrivateProfileIntW(L"Bot", L"Variety", 100, custom.c_str());
			GetPrivateProfileStringW(L"Bot", L"Palette", L"", buf, 256, custom.c_str());
			b.palette = utf16_to_utf8(buf);
			GetPrivateProfileStringW(L"Bot", L"Folder", L"", buf, 512, custom.c_str());
			b.folderPath = utf16_to_utf8(buf);
			GetPrivateProfileStringW(L"Bot", L"Creator", L"", buf, 256, custom.c_str());
			b.creator = utf16_to_utf8(buf);
			GetPrivateProfileStringW(L"Bot", L"Description", L"", buf, 512, custom.c_str());
			b.description = utf16_to_utf8(buf);
			b.mixed = GetPrivateProfileIntW(L"Bot", L"Mixed", 0, custom.c_str()) != 0;
		}
		b.score = ReplayAiScorecard::ReadOverall(b.folder);
		b.madeTime = ((unsigned long long)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime;
		{
			WIN32_FILE_ATTRIBUTE_DATA fa;
			if (GetFileAttributesExW((b.folder + L"\\frames.bin").c_str(), GetFileExInfoStandard, &fa))
				b.madeTime = ((unsigned long long)fa.ftLastWriteTime.dwHighDateTime << 32) | fa.ftLastWriteTime.dwLowDateTime;
		}
		b.replays = GetPrivateProfileIntW(L"Bot", L"Replays", 0, ini.c_str());
		b.playerColour = (int)GetPrivateProfileIntW(L"Bot", L"Colour", -1, ini.c_str());
		// (the steam id is still the folder's plain one here; finished is set below, after the variant)
		GetPrivateProfileStringW(L"Bot", L"Frames", L"0", buf, 256, ini.c_str());
		b.frames = _wcstoi64(buf, nullptr, 10);
		GetPrivateProfileStringW(L"Bot", L"Opponents", L"", buf, 1024, ini.c_str());
		if (!buf[0])
			SummariseInBackground(b.folder);   // an older bot: its summary appears once it is worked out
		for (const wchar_t* p = buf; *p; )
		{
			wchar_t* end = nullptr;
			const long c = wcstol(p, &end, 10);
			if (end == p || *end != L':')
				break;
			const long n = wcstol(end + 1, &end, 10);
			if (c >= 0 && c < 40)
				b.replaysPerOpponent[c] = (int)n;
			p = *end == L',' ? end + 1 : end;
			if (*end != L',')
				break;
		}
		// Which of the player's bots this is: the folder name says ("..._v2").
		{
			const std::wstring folderName = fd.cFileName;
			const size_t v = folderName.rfind(L"_v");
			const int variant = v != std::wstring::npos ? _wtoi(folderName.c_str() + v + 2) : 0;
			if (variant > 0 && variant < BotData::kMaxVariants)
				b.steamId = BotData::BotKey(b.steamId, variant);
		}
		if (b.replays > 0 && b.steamId && b.character >= 0)
		{
			// (the pool's own bot, a dev one, lives in the pool's folders: always counted as finished)
			b.finished = BotData::IsPool(b.steamId) || BotPipeline::IsFinished(b.steamId, b.character);
			b.missing = b.finished ? std::string() : BotPipeline::Missing(b.steamId, b.character);
			bots.push_back(b);
		}
	} while (FindNextFileW(h, &fd));
	FindClose(h);
	return bots;
}

void ReplayAiWindow::DrawShareBar(bool addButton)
{
	// File pickers answer a few frames later.
	NativeFileDialog::Result picked;
	if (NativeFileDialog::Consume("ReplayAiExport", &picked) && picked.accepted && picked.contextId >= 0 &&
		picked.contextId < (int)m_bots.size())
		StartExport(m_bots[picked.contextId].steamId, m_bots[picked.contextId].character, picked.path,
			m_bots[picked.contextId].name + "'s " + CharName(m_bots[picked.contextId].character));
	if (NativeFileDialog::Consume("ReplayAiCard", &picked) && picked.accepted && picked.contextId >= 0 &&
		picked.contextId < (int)m_bots.size())
		ExportBotCard(m_bots[picked.contextId].folder, picked.path);
	if (NativeFileDialog::Consume("ReplayAiImport", &picked) && picked.accepted)
	{
		BotPackage::Info info;
		std::string error;
		if (!BotPackage::Inspect(picked.path, info, error))
			SetShareResult(L("Could not import: ") + error, true, false);
		else if (info.exists)
		{
			m_importPath = picked.path;   // ask before replacing a bot that is installed
			m_importName = info.name + "'s " + CharName(info.character);
		}
		else
			StartImport(picked.path, info.name + "'s " + CharName(info.character));
	}
	DrawShareProgressModal();

	const bool busy = g_shareBusy || NativeFileDialog::IsOpen();
	// "Add a bot": make one from a player's replays (the wizard), or bring in a .bbcfbot file.
	if (addButton && ImGui::Button(L("Add a bot").c_str()))
		ImGui::OpenPopup("##replayai_add");
	if (ImGui::BeginPopup("##replayai_add"))
	{
		if (ImGui::MenuItem(L("Create a bot from a player's replays...").c_str()))
		{
			ResetSelection();
			m_step = 0;
			OpenFocused();
		}
		if (ImGui::MenuItem(L("Import a bot file...").c_str(), nullptr, false, !busy))
		{
			NativeFileDialog::Request request;
			request.title = L("Import a Ghost Bot");
			request.filters.push_back({ L("Ghost Bot") + " (*.bbcfbot)", "*.bbcfbot" });
			request.defaultExtension = "bbcfbot";
			NativeFileDialog::Open("ReplayAiImport", request);
		}
		ImGui::EndPopup();
	}
	if (addButton)
	{
		ImGui::ShowHelpMarkerSameLine(L("Bots play like real players, learned from their replays. Make one from a player's replays, or import a .bbcfbot file: that is a whole bot, so a friend can export theirs and you use it without training anything. Press Fight on a bot, then fight it in training mode with the dummy on its character.").c_str());
		if (!m_bots.empty())
			DrawListTools();
	}

	if (!m_importPath.empty())
	{
		ImGui::TextColored(Bad(), (L("You already have %s. Replace it with the imported one?")).c_str(), m_importName.c_str());
		ImGui::SameLine();
		if (ImGui::Button(L("Replace").c_str()))
		{
			const BotRuntime::Status rt = BotRuntime::GetStatus();
			if (BotRuntime::Active())
				BotRuntime::Stop();   // its files are about to be swapped
			StartImport(m_importPath, m_importName);
			m_importPath.clear();
		}
		ImGui::SameLine();
		if (ImGui::Button(L("Keep mine").c_str()))
			m_importPath.clear();
	}
	{
		std::lock_guard<std::mutex> lock(g_shareMutex);
		const int kind = g_shareKind;
		const uint64_t total = g_shareProgress.total, done = g_shareProgress.done;
		if (kind && total)
			g_shareMessage = FormatText(L(kind == 1 ? "Exporting... %d%%" : "Importing... %d%%").c_str(), (int)(done * 100 / total));
		if (!g_shareMessage.empty() && !kind)   // while it runs, the progress window shows it
		{
			ImGui::PushTextWrapPos(0);
			ImGui::TextColored(g_shareFailed ? Bad() : Good(), "%s", g_shareMessage.c_str());
			ImGui::PopTextWrapPos();
		}
		if (g_shareRefresh)
		{
			g_shareRefresh = false;
			m_botsReadMs = 0;
		}
	}
	DrawBotCardStatus();
	ImGui::Dummy(ImVec2(0, 4));
}

namespace
{
	// A cog drawn with the draw list (the mod's font has no gear glyph).
	bool GearButton(const char* id, float size)
	{
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const bool clicked = ImGui::InvisibleButton(id, ImVec2(size, size));
		const bool hovered = ImGui::IsItemHovered(), held = ImGui::IsItemActive();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		draw->AddRectFilled(p, ImVec2(p.x + size, p.y + size),
			ImGui::GetColorU32(held ? ImGuiCol_ButtonActive : hovered ? ImGuiCol_ButtonHovered : ImGuiCol_Button), 6.0f);
		const ImVec2 c(p.x + size * 0.5f, p.y + size * 0.5f);
		const float r = size * 0.26f;
		const ImU32 col = ImGui::GetColorU32(ImGuiCol_Text);
		for (int t = 0; t < 8; ++t)
		{
			const float a = t * 3.14159265f / 4;
			const float ca = cosf(a), sa = sinf(a), w = r * 0.32f;
			const ImVec2 dir(ca, sa), side(-sa, ca);
			const ImVec2 q0(c.x + dir.x * r * 0.8f - side.x * w, c.y + dir.y * r * 0.8f - side.y * w);
			const ImVec2 q1(c.x + dir.x * r * 0.8f + side.x * w, c.y + dir.y * r * 0.8f + side.y * w);
			const ImVec2 q2(c.x + dir.x * r * 1.38f + side.x * w, c.y + dir.y * r * 1.38f + side.y * w);
			const ImVec2 q3(c.x + dir.x * r * 1.38f - side.x * w, c.y + dir.y * r * 1.38f - side.y * w);
			draw->AddQuadFilled(q0, q1, q2, q3, col);
		}
		draw->AddCircleFilled(c, r, col, 24);
		draw->AddCircleFilled(c, r * 0.42f, ImGui::GetColorU32(held ? ImGuiCol_ButtonActive : hovered ? ImGuiCol_ButtonHovered : ImGuiCol_Button), 16);
		return clicked;
	}

	std::string Lower(std::string s)
	{
		std::transform(s.begin(), s.end(), s.begin(), [](unsigned char ch) { return (char)tolower(ch); });
		return s;
	}

	// The centred, dimming window the bot list opens for one thing at a time.
	bool BeginModal(const std::string& title, const char* id, float width, float height = 0,
		LabUi::Icon icon = LabUi::Icon_Bot, const ImVec4* tint = nullptr)
	{
		const ImVec2 display = ImGui::GetIO().DisplaySize;
		const float em = LabUi::Em();
		ImGui::SetNextWindowSize(ImVec2((std::min)(width, display.x - 40), height > 0 ? (std::min)(height, display.y - 40) : 0), ImGuiCond_Always);
		ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
		ImGui::SetNextWindowBgAlpha(1.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f * em, 14.0f * em));
		ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 10.0f * em);
		ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);   // the overlay's own see-through setting too
		const bool open = ImGui::BeginPopupModal((title + "###" + id).c_str(), nullptr,
			ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoTitleBar);
		ImGui::PopStyleVar(3);
		if (open)
			DialogTitle(icon, title, tint ? *tint : Accent());
		return open;
	}
}

const char* ReplayAiWindow::BotPaletteData(const BotEntry& b, std::string& key)
{
	if (const IMPL_data_t* custom = CustomPalette(b.character, b.palette))
	{
		key = "\x01botpal:" + b.palette;
		return custom->file0;
	}
	const int colour = b.colour >= 0 ? b.colour : b.playerColour;
	if (const char* native = NativeColour(b.character, colour))
	{
		key = "\x01native" + std::to_string(colour);
		return native;
	}
	return nullptr;
}

bool ReplayAiWindow::ArtBounds(int character, ImVec2& uv0, ImVec2& uv1)
{
	static std::map<int, std::pair<ImVec2, ImVec2>> cache;   // empty pair = no sprite
	auto it = cache.find(character);
	if (it == cache.end())
	{
		std::pair<ImVec2, ImVec2> b(ImVec2(0, 0), ImVec2(0, 0));
		std::vector<unsigned int> px;
		int w = 0, h = 0;
		const char* colours = character >= 0 && character < getCharactersCount() ? implTemplates[character] + offsetof(IMPL_t, palData) + offsetof(IMPL_data_t, file0) : nullptr;
		if (colours && PaletteThumbnails::RenderPixels(character, colours, px, &w, &h) && w > 0 && h > 0)
		{
			int x0 = w, y0 = h, x1 = -1, y1 = -1;
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
					if (px[(size_t)y * w + x] >> 24)
					{
						x0 = (std::min)(x0, x); x1 = (std::max)(x1, x);
						y0 = (std::min)(y0, y); y1 = (std::max)(y1, y);
					}
			if (x1 >= x0 && y1 >= y0)
				b = { ImVec2((float)x0 / w, (float)y0 / h), ImVec2((float)(x1 + 1) / w, (float)(y1 + 1) / h) };
		}
		it = cache.emplace(character, b).first;
	}
	uv0 = it->second.first;
	uv1 = it->second.second;
	return uv1.x > uv0.x;
}

void ReplayAiWindow::DrawArt(ImDrawList* draw, int c, ImVec2 min, ImVec2 max, const char* colours, const std::string& key, bool hat)
{
	int w = 0, h = 0;
	ImTextureID tex = 0;
	if (c >= 0 && c < getCharactersCount() && PaletteThumbnails::IsAvailable(c))
		tex = colours ? PaletteThumbnails::Get(c, key, colours, &w, &h)
			: PaletteThumbnails::Get(c, "\x01template", implTemplates[c] + offsetof(IMPL_t, palData) + offsetof(IMPL_data_t, file0), &w, &h);
	ImVec2 uv0(0, 0), uv1(1, 1);
	if (!tex || w <= 0 || h <= 0)
		return;
	ArtBounds(c, uv0, uv1);
	const float sw = (uv1.x - uv0.x) * w, sh = (uv1.y - uv0.y) * h;
	const float bw = max.x - min.x, bh = max.y - min.y;
	const float scale = (std::min)(bw / sw, bh / sh);
	const float dw = sw * scale, dh = sh * scale;
	const ImVec2 a(min.x + (bw - dw) * 0.5f, max.y - dh);
	// Drawn larger than the 160x200 thumbnail (the bot cards' big art): the same picture from
	// the character's full-size sprite, so it is not a stretched thumbnail; the thumbnail
	// until that loads.
	if (scale > 1.05f)
	{
		ImVec2 b0 = uv0, b1 = uv1;
		const char* palette = colours ? colours : implTemplates[c] + offsetof(IMPL_t, palData) + offsetof(IMPL_data_t, file0);
		if (ImTextureID big = PaletteThumbnails::GetLarge(c, colours ? key : std::string("\x01template"), palette, b0, b1))
		{
			draw->AddImage(big, a, ImVec2(a.x + dw, a.y + dh), b0, b1);
			if (hat)
				Seasonal::HatOnLargeSprite(draw, c, a, ImVec2(a.x + dw, a.y + dh), b0, b1);
			return;
		}
	}
	draw->AddImage(tex, a, ImVec2(a.x + dw, a.y + dh), uv0, uv1);
	if (hat)
		Seasonal::HatOnSprite(draw, c, a, ImVec2(a.x + dw, a.y + dh), uv0, uv1);
}

std::string ReplayAiWindow::BotVersionText(const BotEntry& b)
{
	// "Made with recordings v8 and network v6 (current)", or what is behind and what is current.
	const std::string rec = b.recordingVersion > 0 ? "v" + std::to_string(b.recordingVersion) : L("none");
	const std::string net = b.modelVersion > 0 ? "v" + std::to_string(b.modelVersion) : L("none");
	std::string text = FormatText(L("Made with recordings %s, network %s").c_str(), rec.c_str(), net.c_str());
	if (b.outdated)
		text += "  -  " + FormatText(L("current: v%d and v%d").c_str(), (int)BotData::kSegmentVersion, BotData::kModelVersion);
	else if (b.recordingVersion > 0 && b.modelVersion > 0)
		text += "  -  " + L("up to date");
	return text;
}

const ReplayAiWindow::BotEntry* ReplayAiWindow::Find(const BotRef& ref) const
{
	for (const BotEntry& b : m_bots)
		if (ref.Is(b))
			return &b;
	return nullptr;
}

void ReplayAiWindow::DrawListTools()
{
	ImGui::SameLine(0, 12);
	const float sortW = ImGui::GetFontSize() * 9;
	ImGui::SetNextItemWidth((std::max)(80.0f, ImGui::GetContentRegionAvail().x - sortW - ImGui::GetStyle().ItemSpacing.x));
	ImGui::InputTextWithHint("##botsearch", L("Search: name, player, character...").c_str(), m_search, sizeof(m_search));
	ImGui::SameLine();
	static const char* const kSorts[] = { "Name", "Character", "Most replays", "Best score", "Newest" };
	ImGui::SetNextItemWidth(sortW);
	if (ImGui::BeginCombo("##botsort", (L("Sort:") + " " + L(kSorts[m_sort])).c_str()))
	{
		for (int i = 0; i < 5; ++i)
			if (ImGui::Selectable(L(kSorts[i]).c_str(), m_sort == i))
				m_sort = i;
		ImGui::EndCombo();
	}
}

void ReplayAiWindow::OpenScorecard(const BotEntry& b)
{
	m_scorecardBot = { b.steamId, b.character };
	ReplayAiScorecard::Load(b.folder, m_card);
	m_cardView = ReplayAiScorecard::View();
	m_openScorecard = true;
}

void ReplayAiWindow::StartTraining(const BotEntry& b)
{
	if (BotTrainer::GetStatus().installed)
	{
		const BotRuntime::Status rt = BotRuntime::GetStatus();
		if (BotRuntime::Active() && rt.steamId == b.steamId && rt.character == b.character)
			BotRuntime::Stop();   // its network file is about to be replaced
		BotTrainer::Train(b.steamId, b.character);
	}
	else
	{
		m_trainAskSteam = b.steamId;
		m_trainAskCharacter = b.character;
		m_trainGpu = BotTrainer::CardTrains();
		m_trainAskOpen = true;
	}
}

void ReplayAiWindow::StartAddReplays(const BotEntry& b)
{
	SelectPlayer(BotData::RealSteam(b.steamId), b.name, {});
	m_character = b.character;
	m_variant = BotData::VariantOf(b.steamId);
	ReplayBrowser::LoadCharacter(BotData::RealSteam(b.steamId), b.character);
	// A bot built for one matchup keeps learning that matchup.
	int topOpp = -1;
	for (int c = 0; c < 40; ++c)
		if (b.replaysPerOpponent[c] > 0 && (topOpp < 0 || b.replaysPerOpponent[c] > b.replaysPerOpponent[topOpp]))
			topOpp = c;
	if (topOpp >= 0 && b.replaysPerOpponent[topOpp] * 10 >= b.replays * 8)
	{
		m_opponent = topOpp;
		ReplayBrowser::LoadMatchup(BotData::RealSteam(b.steamId), b.character, topOpp);
	}
	m_addTarget = { b.steamId, b.character };
	m_addOnly = true;
	m_minStep = 3;   // straight to "how many": the player and character are the bot's
	m_step = 3;
	if (m_onPage)
		m_createMode = Create_FromPlayer;   // the steps on the Ghost Bots page
	else
		OpenFocused();
}

// Any player's replays of the bot's character, into this bot: the steps from the first one.
void ReplayAiWindow::StartAddFromPlayer(const BotEntry& b)
{
	m_steamId = 0;
	m_playerName.clear();
	m_character = -1;
	m_opponent = -1;
	m_variant = -1;
	m_addTarget = { b.steamId, b.character };
	m_addOnly = true;
	m_minStep = 0;
	m_step = 0;
	if (m_onPage)
		m_createMode = Create_FromPlayer;
	else
		OpenFocused();
}

// A replay search's replays, into this bot: the search screen of its training replays.
void ReplayAiWindow::StartAddFromSearch(const BotEntry& b)
{
	m_dataBot = { b.steamId, b.character };
	m_createMode = Create_TrainingData;
	m_addFromSearch = true;   // ReplayBrowserWindow opens the search on it
}

void ReplayAiWindow::DrawBotsTab()
{
	DrawShareBar();
	if (m_bots.empty())
	{
		ImGui::Dummy(ImVec2(0, 20));
		ImGui::TextColored(Muted(), "%s", L("No bots yet.").c_str());
		return;
	}
	DrawRuntimeCard();
	DrawTrainerCard();
	DrawTrainConsent();

	// The list: filtered by the search box, in the chosen order.
	const std::string query = Lower(m_search);
	std::vector<int> shown;
	for (int i = 0; i < (int)m_bots.size(); ++i)
	{
		const BotEntry& b = m_bots[i];
		if (!query.empty())
		{
			std::string hay = b.name + " " + b.title + " " + CharName(b.character) + " " + std::to_string(BotData::RealSteam(b.steamId));
			for (int c = 0; c < 40; ++c)
				if (b.replaysPerOpponent[c] > 0)
					hay += " " + CharName(c);
			if (Lower(hay).find(query) == std::string::npos)
				continue;
		}
		shown.push_back(i);
	}
	auto shownName = [&](const BotEntry& b) { return Lower(b.title.empty() ? b.name + " " + CharName(b.character) : b.title); };
	std::stable_sort(shown.begin(), shown.end(), [&](int x, int y) {
		const BotEntry& a = m_bots[x];
		const BotEntry& b = m_bots[y];
		switch (m_sort)
		{
		case 1: if (a.character != b.character) return CharName(a.character) < CharName(b.character); break;
		case 2: if (a.replays != b.replays) return a.replays > b.replays; break;
		case 3: if (a.score != b.score) return a.score > b.score; break;
		case 4: if (a.madeTime != b.madeTime) return a.madeTime > b.madeTime; break;
		default: break;
		}
		return shownName(a) < shownName(b);
	});
	if (shown.empty())
		ImGui::TextColored(Muted(), "%s", L("No bot matches the search.").c_str());

	// More than four bots: the list scrolls, four cards high.
	const bool scroll = shown.size() > 4 && m_cardHeight > 0;
	if (scroll)
		ImGui::BeginChild("##botlist", ImVec2(0, 4 * m_cardHeight + 2), ImGuiChildFlags_None);
	for (int i : shown)
	{
		const float top = ImGui::GetCursorPosY();
		DrawBotCard(i);
		m_cardHeight = ImGui::GetCursorPosY() - top;
	}
	if (scroll)
		ImGui::EndChild();
	else if (shown.size() > 4)
		m_cardHeight = (std::max)(m_cardHeight, 1.0f);

	DrawBotSettingsModal();
	DrawBotPaletteModal();
	DrawDeleteModal();
	DrawScorecardModal();
}

void ReplayAiWindow::DrawBotCard(int i)
{
	const BotEntry& b = m_bots[i];
	ImGui::PushID(i);
	char id[32];
	sprintf_s(id, "##bot%d", i);
	const BotRuntime::Status rt0 = BotRuntime::GetStatus(0);
	const BotRuntime::Status rt1 = BotRuntime::GetStatus(1);
	const bool isFirst = BotRuntime::Active(0) && rt0.steamId == b.steamId && rt0.character == b.character;
	const bool isSecond = BotRuntime::Active(1) && rt1.steamId == b.steamId && rt1.character == b.character;
	if (BeginCard(id))
	{
		const std::string whose = b.name + "'s " + CharName(b.character);
		const ImGuiStyle& style = ImGui::GetStyle();
		// Right column: the score on top, the main button and the cog under it.
		const float gear = ImGui::GetFrameHeight() * 1.15f;
		const float mainW = (std::min)(ImGui::GetFontSize() * 16, ImGui::GetContentRegionAvail().x * 0.4f);
		const float colW = mainW + style.ItemSpacing.x + gear;
		const float icon = 56;

		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ImVec2 p = ImGui::GetCursorScreenPos();
		{ std::string key; const char* colours = BotPaletteData(b, key); DrawCharacterIcon(draw, b.character, p, ImVec2(p.x + icon, p.y + icon), colours, key); }
		ImGui::Dummy(ImVec2(icon, icon));
		ImGui::SameLine(0, 12);

		ImGui::BeginGroup();
		ImGui::PushTextWrapPos(ImGui::GetWindowContentRegionMax().x - colW - 12);
		Heading((b.title.empty() ? whose : b.title).c_str(), 1.15f);
		std::string line = b.title.empty() ? "" : whose + "  |  ";
		line += Commas(b.replays) + " " + L("replays");
		line += "  |  " + (b.trained ? L("Trained") : L("Not trained"));
		ImGui::TextColored(Muted(), "%s", line.c_str());
		ImGui::TextColored(b.outdated ? ImVec4(0.95f, 0.75f, 0.30f, 1) : Muted(), "%s", BotVersionText(b).c_str());
		std::vector<int> opps;
		for (int c = 0; c < 40; ++c)
			if (b.replaysPerOpponent[c] > 0)
				opps.push_back(c);
		std::sort(opps.begin(), opps.end(), [&](int x, int y) { return b.replaysPerOpponent[x] > b.replaysPerOpponent[y]; });
		if (!opps.empty())
		{
			std::string most = L("Most against:");
			for (size_t k = 0; k < opps.size() && k < 3; ++k)
				most += (k ? ", " : " ") + CharName(opps[k]) + " " + std::to_string(b.replaysPerOpponent[opps[k]]);
			if (opps.size() > 3)
				most += " " + L("and more");
			ImGui::TextColored(Muted(), "%s", most.c_str());
		}
		if (isFirst)
			ImGui::TextColored(Good(), "%s", L("Loaded: fight it with the dummy on its character").c_str());
		else if (isSecond)
			ImGui::TextColored(Good(), "%s", L("Plays your side against the loaded bot").c_str());
		else if (b.replays < 50)
			ImGui::TextColored(Bad(), "%s", L("Very few replays: expect it to repeat itself.").c_str());
		else if (b.replays < 200)
			ImGui::TextColored(Warn(), "%s", L("Fewer than 200 replays: a bigger bot plays closer to the player.").c_str());
		ImGui::PopTextWrapPos();
		ImGui::EndGroup();

		ImGui::SameLine();
		ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - colW);
		ImGui::BeginGroup();
		{
			// The score: click for the scorecard.
			char badgeText[32];
			if (b.score >= 0)
				_snprintf_s(badgeText, _TRUNCATE, "%.0f%%", b.score);
			else
				strcpy_s(badgeText, L("Not tested").c_str());
			const float badgeH = ImGui::GetFrameHeight();
			const float badgeW = ImGui::CalcTextSize(badgeText).x + badgeH;
			ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - badgeW);
			if (ReplayAiScorecard::Badge("##score", b.score, badgeH))
				OpenScorecard(b);
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("%s", (b.score >= 0
					? L("How close it plays to the player, from a test in replays it never learned from. Click for the scorecard.")
					: L("This bot has no scorecard yet. Click for more.")).c_str());
		}
		ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - colW);
		if (isFirst || isSecond)
		{
			if (BigButton(L("Stop").c_str(), Bad(), mainW))
			{
				if (isFirst)
					BotRuntime::Stop();
				else
					BotRuntime::StopBot(1);
			}
		}
		else if (BotRuntime::Active(0))
		{
			// With a bot loaded, any other bot can be put against it: the second one plays your side.
			if (BigButton((L("Fight against") + " " + rt0.botName).c_str(), Accent(), mainW))
				BotRuntime::Use(b.steamId, b.character, 0, 0, false, 1);
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("%s", L("Bot against bot: this one plays your character against the loaded bot while you watch. Offline only. To fight this one yourself instead, use the cog.").c_str());
		}
		else if (BigButton(L("Fight").c_str(), Good(), mainW))
			BotRuntime::Use(b.steamId, b.character);
		ImGui::SameLine();
		if (GearButton("##cog", gear))
			ImGui::OpenPopup("##botmenu");
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("%s", L("Scorecard, settings, training, add replays, export, delete").c_str());
		ImGui::EndGroup();
		// Right-click anywhere on the card: the same menu.
		if (ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows) && ImGui::IsMouseReleased(ImGuiMouseButton_Right))
			ImGui::OpenPopup("##botmenu");
		DrawBotMenu(i);
	}
	EndCard();
	ImGui::PopID();
}

void ReplayAiWindow::DrawBotMenu(int i)
{
	if (!ImGui::BeginPopup("##botmenu"))
		return;
	DrawBotMenuItems(i);
	ImGui::EndPopup();
}

namespace
{
	// A small, non-clickable title over a group of the bot menu's items.
	void MenuCategory(const char* title, bool first = false)
	{
		if (!first)
			ImGui::Dummy(ImVec2(0, 2));
		LabUi::PushFontPx(ImGui::GetFontSize() * 0.78f);
		ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled), "%s", L(title).c_str());
		ImGui::PopFont();
	}

	std::atomic<bool> g_duplicating{ false };

	// A folder and everything in it (no <filesystem> in this project's C++ version).
	bool CopyFolder(const std::wstring& from, const std::wstring& to, std::string& error)
	{
		if (!CreateDirectoryW(to.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
		{
			error = FormatText("could not make the folder (error %lu)", GetLastError());
			return false;
		}
		WIN32_FIND_DATAW fd;
		HANDLE h = FindFirstFileW((from + L"\\*").c_str(), &fd);
		if (h == INVALID_HANDLE_VALUE)
			return true;
		bool ok = true;
		do
		{
			const std::wstring name = fd.cFileName;
			// (a test's per-copy scratch logs are not the bot)
			if (name == L"." || name == L".." || name.find(L".copy") != std::wstring::npos)
				continue;
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
				ok = CopyFolder(from + L"\\" + name, to + L"\\" + name, error);
			else if (!CopyFileW((from + L"\\" + name).c_str(), (to + L"\\" + name).c_str(), FALSE))
			{
				error = FormatText("could not copy %s (error %lu)", utf16_to_utf8(name).c_str(), GetLastError());
				ok = false;
			}
		} while (ok && FindNextFileW(h, &fd));
		FindClose(h);
		return ok;
	}
}

// A copy of the bot, beside it: to keep how it plays now while the original learns more.
void ReplayAiWindow::DuplicateBot(const BotEntry& b)
{
	if (g_duplicating.exchange(true))
		return;
	uint64_t key = 0;
	if (BotData::IsList(b.steamId))
		key = BotList::NewKey(b.character);
	else
		for (int v = 1; v < 63 && !key; ++v)
		{
			const uint64_t k = BotData::BotKey(BotData::RealSteam(b.steamId), v);
			if (GetFileAttributesW(BotData::BotFolder(k, b.character).c_str()) == INVALID_FILE_ATTRIBUTES)
				key = k;
		}
	if (!key)
	{
		g_duplicating = false;
		SetShareResult(L("Could not make the copy's folder."), true, false);
		return;
	}
	const std::wstring from = BotData::BotFolder(b.steamId, b.character), to = BotData::BotFolder(key, b.character);
	const std::string title = (b.title.empty() ? b.name + "'s " + CharName(b.character) : b.title) + " " + L("(copy)");
	const int character = b.character;
	const std::string folder = b.folderPath;
	SetShareResult(L("Duplicating..."), false, false);
	std::thread([from, to, key, character, title, folder]() {
		std::string error;
		if (!CopyFolder(from, to, error))
			SetShareResult(L("Could not duplicate the bot:") + " " + error, true, false);
		else
		{
			// the copy's own key: bot.ini names the bot (a search bot's key is its list number;
			// a player's copy keeps the Steam ID, its folder's "_v<N>" makes it another bot)
			WritePrivateProfileStringW(L"Bot", L"SteamId", std::to_wstring(BotData::RealSteam(key)).c_str(), (to + L"\\bot.ini").c_str());
			BotData::WriteCustom(key, character, L"Title", utf8_to_utf16(title));
			BotData::WriteCustom(key, character, L"Folder", utf8_to_utf16(folder));
			SetShareResult(FormatText(L("Made %s.").c_str(), title.c_str()), false, true);
		}
		g_duplicating = false;
	}).detach();
}

// Every bot's menu, in groups: playing it, the bot itself, what it learns, where it lives.
void ReplayAiWindow::DrawBotMenuItems(int i)
{
	const BotEntry& b = m_bots[i];
	const BotRuntime::Status rt0 = BotRuntime::GetStatus(0);
	const bool isFirst = BotRuntime::Active(0) && rt0.steamId == b.steamId && rt0.character == b.character;

	MenuCategory("PLAY", true);
	if (!isFirst && ImGui::MenuItem(L("Fight it").c_str()))
	{
		if (BotRuntime::Active(0))
			BotRuntime::Stop();
		BotRuntime::Use(b.steamId, b.character);
	}
	if (isFirst && !BotRuntime::Active(1) && ImGui::MenuItem(L("Make it fight itself").c_str()))
		BotRuntime::Use(b.steamId, b.character, 0, 0, false, 1);
	if (BotRuntime::SideDriver* driver = BotRuntime::GetSideDriver())
		driver->MenuItems(b.steamId, b.character, isFirst);

	MenuCategory("BOT");
	if (ImGui::MenuItem(L("Scorecard").c_str()))
		OpenScorecard(b);
	if (ImGui::MenuItem(L("Settings...").c_str()))
	{
		m_settingsBot = { b.steamId, b.character };
		strncpy_s(m_renameText, b.title.c_str(), _TRUNCATE);
		m_openSettings = true;
	}
	if (ImGui::MenuItem(L("Set color palette...").c_str()))
	{
		m_paletteBot = { b.steamId, b.character };
		m_paletteCustomTab = !b.palette.empty();
		m_openPalette = true;
	}
	if (ImGui::MenuItem(L("Duplicate").c_str(), nullptr, false, !g_duplicating))
		DuplicateBot(b);
	if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
		ImGui::SetTooltip("%s", L("Makes a copy of the bot next to it: keep how it plays now, and let the other one learn more or change.").c_str());

	MenuCategory("LEARNING");
	if (ImGui::MenuItem(L("Training replays...").c_str()))
	{
		m_dataBot = { b.steamId, b.character };
		m_createMode = Create_TrainingData;
	}
	if (ImGui::IsItemHovered())
		ImGui::SetTooltip("%s", L("What it learned from: a summary, and every replay, to take some out or add more.").c_str());
	if (ImGui::BeginMenu(L("Add replays").c_str()))
	{
		// (a bot made from a search has no player of its own)
		if (!BotData::IsList(b.steamId) && ImGui::MenuItem(FormatText(L("From %s...").c_str(), b.name.c_str()).c_str()))
			StartAddReplays(b);
		if (ImGui::MenuItem(L("From another player...").c_str()))
			StartAddFromPlayer(b);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("%s", L("Pick any player: the bot learns their replays of its character too.").c_str());
		if (ImGui::MenuItem(L("From a replay search...").c_str()))
			StartAddFromSearch(b);
		ImGui::EndMenu();
	}
	{
		// Training and testing are one: every bot is trained, tested and scored (BotPipeline).
		const bool pipelineBusy = BotPipeline::GetStatus().active;
		std::string why;
		if (ImGui::MenuItem(L("Rescore").c_str(), nullptr, false, !pipelineBusy))
			if (!BotPipeline::Rescore(b.steamId, b.character, why))
				SetShareResult(why, true, false);
		if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
			ImGui::SetTooltip("%s", L("Tests it again in replays it never learned from and rewrites its scorecard. About 5 minutes in the replay theater (it starts from the main menu); a few more if its test network has to be trained first.").c_str());
		if (ImGui::MenuItem(L("Retrain and rescore").c_str(), nullptr, false, !pipelineBusy))
			if (!BotPipeline::Retrain(b.steamId, b.character, why))
				SetShareResult(why, true, false);
		if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
			ImGui::SetTooltip("%s", L("Trains its networks again from all its replays, tests and scores it. Minutes with a graphics card, longer on the processor alone. A bot recorded with an older version is recorded again first, so it is made with everything the bot sees now.").c_str());
		// Every replay it is made of, recorded again with what the bot sees now (the recording
		// version grows: objects on screen since version 5), then trained and tested.
		if (ImGui::MenuItem(L("Record again").c_str(), nullptr, false, !pipelineBusy && !BotBuilder::Busy()))
		{
			if (BotBuilder::StartRerecord(b.steamId, b.character, why))
				BotPipeline::FollowBuild(b.steamId, b.character);
			else
				SetShareResult(why, true, false);
		}
		if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
			ImGui::SetTooltip("%s", L("Records all its replays again with everything the bot can see now (the objects on screen: puppets traps summons) then trains and tests it. As long as making it the first time.").c_str());
	}

	// The player it plays like: the mod's Steam user menu (SteamUserMenu).
	const uint64_t player = BotData::RealSteam(b.steamId);
	if (!BotData::IsList(b.steamId) && !b.mixed && player > 76561190000000000ull)
	{
		MenuCategory("PLAYER");
		const std::string who = b.name.empty() ? std::to_string(player) : b.name;
		if (ImGui::BeginMenu(who.c_str()))
		{
			SteamUserMenu::Items(player, b.name, b.character);
			ImGui::EndMenu();
		}
	}

	MenuCategory("ORGANIZE");
	DrawMoveMenu(b);
	const bool shareBusy = g_shareBusy || NativeFileDialog::IsOpen();
	if (ImGui::MenuItem(L("Export...").c_str(), nullptr, false, !shareBusy))
	{
		NativeFileDialog::Request request;
		request.save = true;
		request.title = L("Export this bot");
		request.filters.push_back({ L("Ghost Bot") + " (*.bbcfbot)", "*.bbcfbot" });
		request.defaultExtension = "bbcfbot";
		// The name is the player's Steam name: a character Windows forbids in a file name
		// (: ? | * " < > / \) made the save window fail without ever showing (GuillotineD
		// 2026-12-21), and a slash read as a folder.
		std::string fileName = b.name + " " + CharName(b.character);
		for (char& c : fileName)
			if (strchr("<>:\"/\\|?*", c) || static_cast<unsigned char>(c) < 32)
				c = '_';
		while (!fileName.empty() && (fileName.back() == '.' || fileName.back() == ' '))
			fileName.pop_back();
		request.initialPath = (fileName.empty() ? std::string("Ghost Bot") : fileName) + ".bbcfbot";
		request.contextId = i;
		NativeFileDialog::Open("ReplayAiExport", request);
	}
	// The bot card: one picture of the bot for Discord, next to its .bbcfbot.
	if (ImGui::MenuItem(L("Export Bot Card PNG...").c_str(), nullptr, false, !shareBusy && !OffscreenImage::Busy()))
	{
		NativeFileDialog::Request request;
		request.save = true;
		request.title = L("Export Bot Card PNG");
		request.filters.push_back({ L("PNG image") + " (*.png)", "*.png" });
		request.defaultExtension = "png";
		std::string fileName = b.title.empty() ? b.name + " " + CharName(b.character) : b.title;
		for (char& c : fileName)
			if (strchr("<>:\"/\\|?*", c) || static_cast<unsigned char>(c) < 32)
				c = '_';
		while (!fileName.empty() && (fileName.back() == '.' || fileName.back() == ' '))
			fileName.pop_back();
		request.initialPath = (fileName.empty() ? std::string("Ghost Bot") : fileName) + "_card.png";
		request.contextId = i;
		NativeFileDialog::Open("ReplayAiCard", request);
	}
	if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
		ImGui::SetTooltip("%s", L("Saves a picture of this bot: its character, who it plays like, who made it and its scorecard. Post it next to the .bbcfbot file.").c_str());
	if (ImGui::MenuItem(L("Delete...").c_str()))
	{
		m_deleteBot = { b.steamId, b.character };
		m_openDelete = true;
	}
}

// Another player's replays added to a bot (Add replays > From another player): no longer one
// player's bot (no picture of them), and whose they are, for its card's "Plays like A, B +2"
// (custom.ini Players, tab-separated, in order, each name once).
void ReplayAiWindow::NoteOtherPlayer(uint64_t steamId, int character, const std::string& name)
{
	BotData::WriteCustom(steamId, character, L"Mixed", L"1");
	const std::wstring who = utf8_to_utf16(name);
	std::wstring players = BotData::ReadCustom(steamId, character, L"Players");
	bool listed = who.empty();
	for (size_t at = 0; !listed && at <= players.size(); )
	{
		const size_t tab = players.find(L'\t', at);
		const size_t end = tab == std::wstring::npos ? players.size() : tab;
		listed = players.compare(at, end - at, who) == 0;
		at = end + 1;
	}
	if (!listed)
		BotData::WriteCustom(steamId, character, L"Players", players.empty() ? who : players + L"\t" + who);
}

// Download / Build for what step 4 chose (m_pendingRequest): on step 4 when adding to a bot,
// on "Configure your bot" when making one.
void ReplayAiWindow::DrawBuildButtons()
{
	const BotBuilder::DownloadStatus dl = BotBuilder::GetDownload();
	const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
	// Downloading only: works from anywhere, so the user can keep playing meanwhile.
	if (dl.active)
	{
		if (BigButton(L("Stop downloading").c_str(), ImGui::GetStyleColorVec4(ImGuiCol_Button), half))
			BotBuilder::CancelDownload();
	}
	else
	{
		if (m_pendingCannotList)
			ImGui::BeginDisabled();
		if (BigButton(L("Download the replays").c_str(), ImGui::GetStyleColorVec4(ImGuiCol_Button), half))
		{
			m_startError.clear();
			if (!BotBuilder::StartDownload(m_pendingRequest, m_startError))
				m_startError = L("Cannot start: ") + m_startError;
		}
		if (m_pendingCannotList)
			ImGui::EndDisabled();
	}
	if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
		ImGui::SetTooltip("%s", L("Fetches the replays in the background. You can close this window and keep playing; build the bot whenever you like, it uses what has arrived and downloads the rest itself.").c_str());
	ImGui::SameLine();
	if (!m_pendingCanStart)
		ImGui::BeginDisabled();
	const bool adding = m_variant >= 0 || m_addTarget.Set();
	if (BigButton((adding ? L("Add the replays") : L("Build the bot")).c_str(), Accent(), half))
	{
		m_startError.clear();
		const BotBuilder::Request started = m_pendingRequest;
		if (BotBuilder::Start(started, m_startError))
		{
			if (!adding)
				ApplyPendingConfig(started.steamId, started.character);
			// another player's replays in it: no longer one player's bot (no picture of them)
			if (started.sourceSteam)
			{
				NoteOtherPlayer(started.steamId, started.character, m_playerName);
			}
			BotPipeline::FollowBuild(started.steamId, started.character);   // then trained, tested, scored
			m_buildResultSeen = false;
			m_windowOpen = false;   // only the small progress window stays (Update)
			m_buildStarted = true;
			m_buildStartedMs = GetTickCount64();
			m_createMode = Create_None;
			m_addTarget = BotRef();
			m_addOnly = false;
			m_minStep = 0;
		}
		else
			m_startError = L("Cannot start: ") + m_startError;
	}
	if (!m_pendingCanStart)
	{
		ImGui::EndDisabled();
		if (!m_pendingWhyNot.empty())
			ImGui::TextColored(Muted(), "%s", (L("To build: ") + m_pendingWhyNot + ".").c_str());
	}
	if (!dl.message.empty() && (dl.active || dl.finished || dl.downloaded > 0))
		ImGui::TextColored(dl.active ? Muted() : Good(), "%s", dl.message.c_str());
	if (!m_startError.empty())
		ImGui::TextColored(Bad(), "%s", m_startError.c_str());
}

// The suggestions "Configure your bot" starts from: the player's bot of the character, what
// it learns from, and the user as its creator. Filled once per bot-to-be.
void ReplayAiWindow::FillConfigureDefaults()
{
	const bool search = m_createMode == Create_ConfigureSearch;
	const int character = search ? m_searchCharacter : m_character;
	const std::string key = search ? "search:" + std::to_string(character) + ":" + std::to_string(m_searchReplays)
		: std::to_string(m_steamId) + ":" + std::to_string(character);
	if (m_cfgFilledFor == key)
		return;
	m_cfgFilledFor = key;
	std::string title, desc;
	if (search)
	{
		title = m_renameText[0] ? std::string(m_renameText) : CharName(character) + " " + L("bot");
		desc = FormatText(L("%s from a replay search: %d replays").c_str(), CharName(character).c_str(), m_searchReplays) + ".";
	}
	else
	{
		title = m_playerName + "'s " + CharName(character);
		// a second bot of the same player and character is told apart by a number
		int same = 0;
		for (const BotEntry& b : m_bots)
			same += BotData::RealSteam(b.steamId) == m_steamId && b.character == character ? 1 : 0;
		if (same > 0)
			title += " (" + std::to_string(same + 1) + ")";
		std::string what = m_opponent >= 0 ? FormatText(L("against %s").c_str(), CharName(m_opponent).c_str())
			: m_opponents.size() > 1 ? FormatText(L("against %d characters").c_str(), (int)m_opponents.size())
			: m_everyMatchup ? L("every matchup equally") : L("their newest replays");
		desc = FormatText(L("Plays like %s on %s: %d replays, %s").c_str(), m_playerName.c_str(), CharName(character).c_str(), m_count, what.c_str());
		if (m_limitDates && (m_dateFrom || m_dateTo))
			desc += ", " + L("from a range of dates");
		if (m_winsOnly)
			desc += ", " + L("wins only");
		desc += ".";
	}
	strncpy_s(m_renameText, title.c_str(), _TRUNCATE);
	strncpy_s(m_descText, desc.c_str(), _TRUNCATE);
	const char* me = g_interfaces.pSteamFriendsWrapper ? g_interfaces.pSteamFriendsWrapper->GetPersonaName() : nullptr;
	strncpy_s(m_creatorText, me ? me : "", _TRUNCATE);
	m_cfgVariety = 100;
	m_pendingColour = -1;
	m_pendingPalette.clear();
}

// What "Configure your bot" chose, into the bot just started (custom.ini), with its folder.
void ReplayAiWindow::ApplyPendingConfig(uint64_t steam, int character)
{
	BotData::WriteCustom(steam, character, L"Title", utf8_to_utf16(m_renameText));
	BotData::WriteCustom(steam, character, L"Description", utf8_to_utf16(m_descText));
	BotData::WriteCustom(steam, character, L"Creator", utf8_to_utf16(m_creatorText));
	BotData::WriteCustom(steam, character, L"Variety", std::to_wstring(m_cfgVariety));
	BotData::WriteCustom(steam, character, L"Colour", std::to_wstring(m_pendingColour));
	BotData::WriteCustom(steam, character, L"Palette", utf8_to_utf16(m_pendingPalette));
	if (!m_currentFolder.empty())
		BotData::WriteCustom(steam, character, L"Folder", utf8_to_utf16(m_currentFolder));
	m_cfgFilledFor.clear();
	m_botsReadMs = 0;
}

void ReplayAiWindow::BeginConfigureFromSearch(int character, int replays, const std::string& suggestedName, std::function<uint64_t(const std::string&, std::string&)> build)
{
	m_searchCharacter = character;
	m_searchReplays = replays;
	m_searchBuild = std::move(build);
	m_cfgFilledFor.clear();
	strncpy_s(m_renameText, suggestedName.c_str(), _TRUNCATE);
	m_createMode = Create_ConfigureSearch;
}

void ReplayAiWindow::DrawConfigureBody(const BotEntry* existing)
{
	const int character = existing ? existing->character : m_createMode == Create_ConfigureSearch ? m_searchCharacter : m_character;
	const float total = ImGui::GetContentRegionAvail().x;
	const float leftW = total * 0.58f;
	if (existing && ImGui::IsWindowAppearing())
	{
		strncpy_s(m_renameText, existing->title.c_str(), _TRUNCATE);
		strncpy_s(m_creatorText, existing->creator.c_str(), _TRUNCATE);
		strncpy_s(m_descText, existing->description.c_str(), _TRUNCATE);
	}
	// Left: the texts and how it plays.
	ImGui::BeginGroup();
	ImGui::PushItemWidth(leftW);
	auto label = [&](const char* text, const char* help) {
		ImGui::Dummy(ImVec2(0, 4));
		ImGui::TextUnformatted(L(text).c_str());
		if (help)
			ImGui::ShowHelpMarkerSameLine(L(help).c_str());
	};
	const std::string whose = existing ? existing->name + "'s " + CharName(existing->character) : std::string();
	label("Name", "What the bot is called on its card and when it fights. Leave it empty for the player's name and character.");
	ImGui::InputTextWithHint("##cfg_title", whose.c_str(), m_renameText, sizeof(m_renameText));
	if (existing && ImGui::IsItemDeactivatedAfterEdit())
	{
		BotData::WriteCustom(existing->steamId, existing->character, L"Title", utf8_to_utf16(m_renameText));
		m_botsReadMs = 0;
	}
	label("Description", "What it is, for whoever gets it: it travels with the bot when it is exported.");
	ImGui::InputTextMultiline("##cfg_desc", m_descText, sizeof(m_descText), ImVec2(leftW, ImGui::GetTextLineHeight() * 3.6f));
	if (existing && ImGui::IsItemDeactivatedAfterEdit())
	{
		BotData::WriteCustom(existing->steamId, existing->character, L"Description", utf8_to_utf16(m_descText));
		m_botsReadMs = 0;
	}
	label("Creator", "Who made the bot (you, by default). It travels with the bot when it is exported.");
	ImGui::InputTextWithHint("##cfg_creator", L("Your name").c_str(), m_creatorText, sizeof(m_creatorText));
	if (existing && ImGui::IsItemDeactivatedAfterEdit())
	{
		BotData::WriteCustom(existing->steamId, existing->character, L"Creator", utf8_to_utf16(m_creatorText));
		m_botsReadMs = 0;
	}
	label("Variety", "How often the bot does something other than the player's most usual answer. 100% is as the player did (recommended). Lower makes it more predictable, higher more erratic.");
	int variety = existing ? existing->variety : m_cfgVariety;
	if (ImGui::SliderInt("##cfg_variety", &variety, 50, 150, "%d%%", ImGuiSliderFlags_AlwaysClamp))
	{
		if (existing)
		{
			BotData::WriteCustom(existing->steamId, existing->character, L"Variety", std::to_wstring(variety));
			m_botsReadMs = 0;
		}
		else
			m_cfgVariety = variety;
	}
	ImGui::PopItemWidth();
	ImGui::EndGroup();

	// Right: the bot, big, in its colours, and the button to change them.
	ImGui::SameLine(0, total * 0.04f);
	ImGui::BeginGroup();
	{
		const float w = (std::max)(120.0f, total - leftW - total * 0.04f);
		const float h = (std::max)(ImGui::GetFontSize() * 14, ImGui::GetItemRectSize().y - ImGui::GetFrameHeightWithSpacing() * 1.5f);
		BotEntry look;
		if (existing)
			look = *existing;
		else
		{
			look.character = character;
			look.colour = m_pendingColour;
			look.palette = m_pendingPalette;
		}
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ImVec2 p = ImGui::GetCursorScreenPos();
		ImVec4 glow = Accent();
		glow.w = 0.25f;
		draw->AddRectFilledMultiColor(p, ImVec2(p.x + w, p.y + h), ImGui::GetColorU32(ImGuiCol_FrameBg), ImGui::GetColorU32(ImGuiCol_FrameBg),
			ImGui::GetColorU32(glow), ImGui::GetColorU32(glow));
		std::string key;
		const char* colours = BotPaletteData(look, key);
		DrawArt(draw, character, ImVec2(p.x + 12, p.y + 12), ImVec2(p.x + w - 12, p.y + h - 8), colours, key);
		ImGui::Dummy(ImVec2(w, h));
		const IMPL_data_t* custom = CustomPalette(character, look.palette);
		const bool fromSearch = !existing && m_createMode == Create_ConfigureSearch;
		const std::string now = custom ? look.palette : look.colour < 0 ? (fromSearch ? L("As in the replays") : L("As the player (recommended)")) : FormatText(L("Color %02d").c_str(), look.colour + 1);
		if (ImGui::Button((L("Colours:") + " " + now + "...###cfg_colour").c_str(), ImVec2(w, ImGui::GetFrameHeight() * 1.2f)))
		{
			m_palettePending = existing == nullptr;
			m_paletteBot = existing ? BotRef{ existing->steamId, existing->character } : BotRef{};
			m_paletteCustomTab = custom != nullptr;
			m_openPalette = true;
		}
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("%s", L("The colours the bot wears when it fights: as the player (each match one of the colours they used), one of the game's colours, or one of your custom palettes.").c_str());
	}
	ImGui::EndGroup();
}

// The last step of making a bot.
void ReplayAiWindow::DrawConfigureCard()
{
	FillConfigureDefaults();
	if (!BeginCard("##card_configure"))
	{
		EndCard();
		return;
	}
	// (after a replay search it is the only step: no number)
	if (m_createMode == Create_ConfigureSearch)
		Heading(L("Configure your bot").c_str(), 1.25f);
	else
		StepTitle(5, L("Configure your bot").c_str(), false);
	ImGui::Dummy(ImVec2(0, 4));
	DrawConfigureBody(nullptr);
	ImGui::Dummy(ImVec2(0, 8));
	if (m_createMode == Create_ConfigureSearch)
	{
		// a replay search's bot: its own build
		std::string whyNot;
		const bool can = BotBuilder::CanStartHere(whyNot) && !BotBuilder::Busy() && m_searchBuild;
		if (!can)
			ImGui::BeginDisabled();
		if (BigButton(FormatText(L("Build the bot (%d replays)").c_str(), m_searchReplays).c_str(), Accent(), ImGui::GetContentRegionAvail().x))
		{
			m_startError.clear();
			if (const uint64_t key = m_searchBuild(m_renameText, m_startError))
			{
				ApplyPendingConfig(key, m_searchCharacter);
				m_searchBuild = nullptr;
				m_buildResultSeen = false;
				m_buildStarted = true;   // the database steps aside for its progress window
				m_buildStartedMs = GetTickCount64();
				m_createMode = Create_None;
			}
		}
		if (!can)
		{
			ImGui::EndDisabled();
			if (!whyNot.empty())
				ImGui::TextColored(Muted(), "%s", (L("To build: ") + whyNot + ".").c_str());
		}
		if (!m_startError.empty())
			ImGui::TextColored(Bad(), "%s", m_startError.c_str());
	}
	else
		DrawBuildButtons();
	EndCard();
}

// A bot's settings: the same screen as the last step of making one, applied at once.
void ReplayAiWindow::DrawBotSettingsModal()
{
	if (m_openSettings)
	{
		ImGui::OpenPopup("###ReplayAiBotSettings");
		m_openSettings = false;
	}
	const BotEntry* found = Find(m_settingsBot);
	const ImVec2 display = ImGui::GetIO().DisplaySize;
	if (!BeginModal(L("Bot settings"), "ReplayAiBotSettings", (std::min)(ImGui::GetFontSize() * 58, display.x - 60), 0, LabUi::Icon_Settings))
		return;
	if (!found)
	{
		ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
		return;
	}
	const BotEntry& b = *found;
	DrawConfigureBody(&b);
	ImGui::Dummy(ImVec2(0, 4));
	ImGui::Separator();
	// What the bot is made of.
	ImGui::TextColored(Muted(), "%s", (Commas(b.replays) + " " + L("replays") + ", " + Commas(b.frames) + " " + L("situations")).c_str());
	if (b.dateFrom || b.dateTo)
	{
		char range[96];
		if (b.dateFrom && b.dateTo)
			sprintf_s(range, L("Replays from %s to %s only").c_str(), DateLong(b.dateFrom).c_str(), DateLong(b.dateTo).c_str());
		else if (b.dateFrom)
			sprintf_s(range, L("Replays from %s on only").c_str(), DateLong(b.dateFrom).c_str());
		else
			sprintf_s(range, L("Replays up to %s only").c_str(), DateLong(b.dateTo).c_str());
		ImGui::TextColored(Muted(), "%s", range);
	}
	if (b.winsOnly)
		ImGui::TextColored(Muted(), "%s", L("Built only from matches the player won.").c_str());
	ImGui::TextColored(Muted(), "%s", L("Changes apply the next time the bot is loaded (Fight).").c_str());
	ImGui::Dummy(ImVec2(0, 6));
	ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - 140);
	if (BigButton(L("Done").c_str(), Accent(), 140))
	{
		if (b.title != m_renameText)
		{
			BotData::WriteCustom(b.steamId, b.character, L"Title", utf8_to_utf16(m_renameText));
			m_botsReadMs = 0;
		}
		ImGui::CloseCurrentPopup();
	}
	ImGui::EndPopup();
	DrawBotPaletteModal();   // its Colours button
}

// The bot's colours, picked from pictures of it as the palettes are in F2 and Look & Sound:
// the game's 24 colours (or the player's own pick), or one of this PC's custom palettes.
void ReplayAiWindow::DrawBotPaletteModal()
{
	if (m_openPalette)
	{
		ImGui::OpenPopup("###ReplayAiBotPalette");
		m_openPalette = false;
	}
	const ImVec2 display = ImGui::GetIO().DisplaySize;
	if (!BeginModal(L("Color palette"), "ReplayAiBotPalette", (std::max)(720.0f, display.x * 0.6f), display.y * 0.8f, LabUi::Icon_Grid))
		return;
	// The bot-to-be of the wizard (its colours are kept until its build starts), or a bot.
	BotEntry pending;
	if (m_palettePending)
	{
		pending.steamId = m_steamId;
		pending.character = m_character;
		pending.name = m_playerName;
		pending.colour = m_pendingColour;
		pending.palette = m_pendingPalette;
	}
	const BotEntry* found = m_palettePending ? &pending : Find(m_paletteBot);
	if (!found)
	{
		ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
		return;
	}
	const BotEntry& b = *found;
	const int c = b.character;
	const std::string whose = b.name + "'s " + CharName(c);
	Heading((b.title.empty() ? whose : b.title).c_str(), 1.2f);

	// Default colours / custom colours, as two halves of one switch.
	const IMPL_data_t* wearing = CustomPalette(c, b.palette);
	{
		// both halves as wide as the longer label (9 font sizes cut the Spanish "Colores personalizados")
		const float half = (std::max)(ImGui::GetFontSize() * 9, (std::max)(ImGui::CalcTextSize(L("Custom colors").c_str()).x,
			ImGui::CalcTextSize(L("Default colors").c_str()).x) + ImGui::GetStyle().FramePadding.x * 2);
		for (int tab = 0; tab < 2; ++tab)
		{
			if (tab)
				ImGui::SameLine(0, 4);
			const bool on = (tab == 1) == m_paletteCustomTab;
			ImGui::PushStyleColor(ImGuiCol_Button, on ? Accent() : ImGui::GetStyleColorVec4(ImGuiCol_FrameBg));
			if (ImGui::Button(tab ? L("Custom colors").c_str() : L("Default colors").c_str(), ImVec2(half, 0)))
				m_paletteCustomTab = tab == 1;
			ImGui::PopStyleColor();
		}
		ImGui::SameLine(0, 16);
		ImGui::AlignTextToFramePadding();
		const std::string now = wearing ? b.palette : b.colour < 0 ? L("As the player") : FormatText(L("Color %02d").c_str(), b.colour + 1);
		ImGui::TextColored(Muted(), "%s %s", L("Wearing:").c_str(), now.c_str());
	}
	ImGui::Separator();

	const float footer = ImGui::GetFrameHeightWithSpacing() * 2 + 8;
	ImGui::BeginChild("##palgrid", ImVec2(0, -footer), ImGuiChildFlags_None);
	const float cellW = 108.0f, spriteH = 132.0f;
	const float labelH = ImGui::GetTextLineHeight() * 2.0f + 2.0f;
	const float spacing = ImGui::GetStyle().ItemSpacing.x;
	int columns = (int)((ImGui::GetContentRegionAvail().x + spacing) / (cellW + spacing));
	if (columns < 1)
		columns = 1;
	int drawn = 0;
	// One picture: the bot in `colours`, its name under it; true when clicked.
	auto cell = [&](const char* id, const char* colours, const std::string& key, const std::string& name, bool selected) {
		if (drawn++ % columns)
			ImGui::SameLine();
		const ImVec2 at = ImGui::GetCursorScreenPos();
		const bool clicked = ImGui::InvisibleButton(id, ImVec2(cellW, spriteH + labelH));
		const bool hovered = ImGui::IsItemHovered();
		if (!ImGui::IsItemVisible())
			return clicked;
		ImDrawList* draw = ImGui::GetWindowDrawList();
		if (selected || hovered)
			draw->AddRectFilled(at, ImVec2(at.x + cellW, at.y + spriteH + labelH), ImGui::GetColorU32(selected ? ImGuiCol_Header : ImGuiCol_HeaderHovered), 3.0f);
		if (selected)
			draw->AddRect(at, ImVec2(at.x + cellW, at.y + spriteH + labelH), ImGui::GetColorU32(Accent()), 3.0f, 0, 2.0f);
		DrawCharacterIcon(draw, c, ImVec2(at.x + 4, at.y + 4), ImVec2(at.x + cellW - 4, at.y + spriteH), colours, key);
		// the name, centred, on up to two lines
		ImFont* font = ImGui::GetFont();
		const char* text = name.c_str();
		const char* end = text + name.size();
		for (int line = 0; line < 2 && text < end; ++line)
		{
			const char* cut = font->CalcWordWrapPosition(ImGui::GetFontSize(), text, end, cellW - 4);
			if (cut == text)
				cut = text + 1;
			std::string piece(text, cut);
			if (line == 1 && cut < end)
			{
				while (!piece.empty() && ImGui::CalcTextSize((piece + "...").c_str()).x > cellW - 4)
					piece.pop_back();
				piece += "...";
			}
			const float tw = ImGui::CalcTextSize(piece.c_str()).x;
			draw->AddText(ImVec2(at.x + (cellW - tw) * 0.5f, at.y + spriteH + line * ImGui::GetTextLineHeight()), ImGui::GetColorU32(ImGuiCol_Text), piece.c_str());
			text = cut;
			while (text < end && *text == ' ')
				++text;
		}
		return clicked;
	};
	auto choose = [&](int colour, const std::string& palette) {
		if (m_palettePending)
		{
			m_pendingColour = colour;
			m_pendingPalette = palette;
			return;
		}
		BotData::WriteCustom(b.steamId, b.character, L"Colour", std::to_wstring(colour));
		BotData::WriteCustom(b.steamId, b.character, L"Palette", utf8_to_utf16(palette));
		m_botsReadMs = 0;
	};

	if (!m_paletteCustomTab)
	{
		// As the player: each match one of the colours they used; pictured in the one they used most.
		{
			const char* colours = NativeColour(c, b.playerColour);
			if (cell("##asplayer", colours, "\x01native" + std::to_string(b.playerColour), L("As the player"), !wearing && b.colour < 0))
				choose(-1, std::string());
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("%s", (L("Recommended.") + " " + L("Each match the bot picks one of the colours the player used, as often as they used it. Pictured in the one they used most.")).c_str());
		}
		for (int k = 0; k < NativePalettes::ColorCount(); ++k)
		{
			char id[16];
			sprintf_s(id, "##col%d", k);
			if (cell(id, NativeColour(c, k), "\x01native" + std::to_string(k), FormatText(L("Color %02d").c_str(), k + 1), !wearing && b.colour == k))
				choose(k, std::string());
			if (ImGui::IsItemHovered() && k == b.playerColour)
				ImGui::SetTooltip("%s", L("The colour the player used most.").c_str());
		}
	}
	else
	{
		const auto* all = g_interfaces.pPaletteManager ? &g_interfaces.pPaletteManager->GetCustomPalettesVector() : nullptr;
		const size_t count = all && (size_t)c < all->size() ? (*all)[c].size() : 0;
		if (count <= 1)
		{
			ImGui::PushTextWrapPos(0);
			ImGui::TextColored(Muted(), "%s", L("No custom palettes of this character on this PC. Add some from Look & Sound > Palettes.").c_str());
			ImGui::PopTextWrapPos();
		}
		for (size_t k = 1; k < count; ++k)   // 0 is the "Default" placeholder
		{
			const IMPL_data_t& pal = (*all)[c][k];
			const std::string name(pal.palInfo.palName, strnlen(pal.palInfo.palName, IMPL_PALNAME_LENGTH));
			ImGui::PushID((int)k);
			if (cell("##pal", pal.file0, "\x01botpal:" + name, name, wearing == &pal))
				choose(b.colour, name);
			// The palettes' own tooltip: who made it, what it is, bloom.
			if (ImGui::IsItemHovered())
			{
				ImGui::BeginTooltip();
				ImGui::PushTextWrapPos(300.0f);
				ImGui::TextUnformatted(name.c_str());
				const size_t creator = strnlen(pal.palInfo.creator, IMPL_CREATOR_LENGTH), desc = strnlen(pal.palInfo.desc, IMPL_DESC_LENGTH);
				if (creator)
					ImGui::TextUnformatted(FormatText(L("Creator: %s").c_str(), std::string(pal.palInfo.creator, creator).c_str()).c_str());
				if (desc)
					ImGui::TextUnformatted(FormatText(L("Description: %s").c_str(), std::string(pal.palInfo.desc, desc).c_str()).c_str());
				if (pal.palInfo.hasBloom)
					ImGui::TextColored(ImVec4(1.0f, 0.0f, 0.0f, 1.0f), "%s", L("Has bloom effect").c_str());
				ImGui::PopTextWrapPos();
				ImGui::EndTooltip();
			}
			ImGui::PopID();
		}
	}
	ImGui::EndChild();

	ImGui::Separator();
	ImGui::PushTextWrapPos(0);
	ImGui::TextColored(Muted(), "%s", (m_paletteCustomTab
		? L("Replays only record which of the game's 24 colours the player picked; a custom palette is put on the bot when it starts playing. Picking a default color takes it off.")
		: L("Changes apply the next time the bot is loaded (Fight).")).c_str());
	ImGui::PopTextWrapPos();
	ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - 140);
	if (BigButton(L("Done").c_str(), Accent(), 140) || ImGui::IsKeyPressed(ImGuiKey_Escape))
	{
		m_palettePending = false;
		ImGui::CloseCurrentPopup();
	}
	ImGui::EndPopup();
}

void ReplayAiWindow::DrawDeleteModal()
{
	if (m_openDelete)
	{
		ImGui::OpenPopup("###ReplayAiBotDelete");
		m_openDelete = false;
	}
	const BotEntry* found = Find(m_deleteBot);
	const ImVec4 deleteTint = Bad();
	if (!BeginModal(L("Delete this bot?"), "ReplayAiBotDelete", 520 * LabUi::Em(), 0, LabUi::Icon_Trash, &deleteTint))
		return;
	if (!found)
	{
		ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
		return;
	}
	const BotEntry& b = *found;
	ImGui::PushTextWrapPos(0);
	ImGui::TextUnformatted(((b.title.empty() ? b.name + "'s " + CharName(b.character) : b.title) + ": " +
		L("its recordings, training and scorecard are deleted from this PC. This cannot be undone.")).c_str());
	ImGui::PopTextWrapPos();
	ImGui::Dummy(ImVec2(0, 6));
	if (BigButton(L("Yes, delete").c_str(), Bad(), 160))
	{
		const BotRuntime::Status rt0 = BotRuntime::GetStatus(0), rt1 = BotRuntime::GetStatus(1);
		if ((BotRuntime::Active(0) && rt0.steamId == b.steamId && rt0.character == b.character) ||
			(BotRuntime::Active(1) && rt1.steamId == b.steamId && rt1.character == b.character))
			BotRuntime::Stop();
		DeleteFolder(b.folder);
		m_botsReadMs = 0;
		ImGui::CloseCurrentPopup();
	}
	ImGui::SameLine();
	if (BigButton(L("Keep it").c_str(), ImGui::GetStyleColorVec4(ImGuiCol_Button), 160))
		ImGui::CloseCurrentPopup();
	ImGui::EndPopup();
}

void ReplayAiWindow::DrawScorecardModal()
{
	if (m_openScorecard)
	{
		ImGui::OpenPopup("###ReplayAiScorecard");
		m_openScorecard = false;
	}
	const ImVec2 display = ImGui::GetIO().DisplaySize;
	const BotEntry* found = Find(m_scorecardBot);
	const bool has = found && m_card.loaded;
	if (!BeginModal(L("Scorecard"), "ReplayAiScorecard", (std::max)(820.0f, display.x * 0.55f), has ? display.y * 0.85f : 0, LabUi::Icon_Chart))
		return;
	if (!found)
	{
		ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
		return;
	}
	const BotEntry& b = *found;
	{
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ImVec2 p = ImGui::GetCursorScreenPos();
		{ std::string key; const char* colours = BotPaletteData(b, key); DrawCharacterIcon(draw, b.character, p, ImVec2(p.x + 40, p.y + 40), colours, key); }
		ImGui::Dummy(ImVec2(40, 40));
		ImGui::SameLine(0, 10);
		ImGui::BeginGroup();
		Heading((b.title.empty() ? b.name + "'s " + CharName(b.character) : b.title).c_str(), 1.3f);
		ImGui::TextColored(Muted(), "%s", ((b.title.empty() ? "" : b.name + "'s " + CharName(b.character) + "  |  ") + Commas(b.replays) + " " + L("replays")).c_str());
		ImGui::EndGroup();
	}
	ImGui::Separator();
	ImGui::Dummy(ImVec2(0, 4));
	const float footer = ImGui::GetFrameHeight() * 1.15f + ImGui::GetStyle().ItemSpacing.y * 3;
	if (has)
		ReplayAiScorecard::Draw(m_card, b.name, m_cardView, footer);
	else
	{
		ImGui::PushTextWrapPos(ImGui::GetFontSize() * 40);
		ImGui::TextUnformatted(L("This bot has not been tested yet.").c_str());
		ImGui::TextColored(Muted(), "%s", L("A test plays the bot in the player's seat in replays it never learned from, at moments of every kind, and compares what it does with what the player really did: combos and drops, neutral, the moves it uses, defence, offence, and whether its play can be told apart from the player's. The result is its scorecard.").c_str());
		ImGui::PopTextWrapPos();
	}
	ImGui::Dummy(ImVec2(0, 2));
	ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - 140);
	if (BigButton(L("Close").c_str(), Accent(), 140))
		ImGui::CloseCurrentPopup();
	ImGui::EndPopup();
}

// What the training tools are doing, the result of the last training, and the way to remove
// the tools.
void ReplayAiWindow::DrawTrainerCard()
{
	const BotTrainer::Status st = BotTrainer::GetStatus();
	static BotTrainer::Phase lastPhase = BotTrainer::Phase_Idle;
	if (lastPhase != BotTrainer::Phase_Idle && st.phase == BotTrainer::Phase_Idle)
		m_botsReadMs = 0;   // a bot may have just become trained
	lastPhase = st.phase;
	if (st.phase == BotTrainer::Phase_Idle && st.error.empty() && !st.lastTrainingDone && !st.installed)
		return;
	// On the Ghost Bots page the tools only show while they are doing something (or being removed).
	if (m_onPage && st.phase == BotTrainer::Phase_Idle && st.error.empty() && !st.lastTrainingDone && !m_confirmRemoveTools)
		return;
	if (!BeginCard("##card_trainer"))
	{
		EndCard();
		return;
	}
	std::string who;
	for (const BotEntry& b : m_bots)
		if (b.steamId == st.steamId && b.character == st.character)
			who = b.name + "'s " + CharName(b.character);
	if (st.phase != BotTrainer::Phase_Idle)
	{
		const char* title = st.phase == BotTrainer::Phase_Installing ? "Getting the training tools" :
			st.phase == BotTrainer::Phase_Training ? "Training" : "Removing the training tools";
		Heading((L(title) + (st.phase == BotTrainer::Phase_Training && !who.empty() ? " " + who : "")).c_str(), 1.15f);
		if (st.phase != BotTrainer::Phase_Removing)
		{
			char overlay[32];
			sprintf_s(overlay, "%d%%", (int)(st.progress * 100));
			Seasonal::ProgressBar(st.progress, ImVec2(-FLT_MIN, ImGui::GetFrameHeight() * 1.2f), overlay);
		}
		ImGui::PushTextWrapPos(0);
		ImGui::TextColored(Muted(), "%s", st.message.c_str());
		if (st.phase == BotTrainer::Phase_Installing)
			ImGui::TextColored(Muted(), "%s", L("You can keep playing meanwhile. The download goes into BBCF_IM\\ReplayAI\\Trainer.").c_str());
		else if (st.phase == BotTrainer::Phase_Training)
			ImGui::TextColored(Muted(), "%s", L("Training uses your PC heavily: the game may stutter until it is done. Closing the game stops it.").c_str());
		if (st.phase == BotTrainer::Phase_Training && !st.gpuFallback.empty())
			ImGui::TextColored(Bad(), "%s", (L("The graphics card did not work, so this training runs on the processor (slower): ") + st.gpuFallback).c_str());
		else if (st.phase == BotTrainer::Phase_Training && !st.processorWhy.empty())
			ImGui::TextColored(Muted(), "%s", (L("This training runs on the processor (slower): ") + st.processorWhy).c_str());
		ImGui::PopTextWrapPos();
		if (st.phase != BotTrainer::Phase_Removing && ImGui::Button(L("Cancel").c_str()))
			BotTrainer::Cancel();
	}
	else
	{
		ImGui::PushTextWrapPos(0);
		if (!st.error.empty())
		{
			ImGui::TextColored(Bad(), "%s", (L("Training tools: ") + st.error).c_str());
			// a graphics card failure: what to do about it (the job card offers the processor)
			const BotTrainer::CudaFailure cuda = BotTrainer::ClassifyCudaError(st.error);
			if (cuda != BotTrainer::Cuda_None)
				ImGui::TextColored(Muted(), "%s", BotTrainer::CudaAdvice(cuda).c_str());
		}
		else if (st.lastTrainingDone && !who.empty())
			ImGui::TextColored(Good(), "%s", (who + " " + L("is trained. Press Fight to play against it.")).c_str());
		if (!st.gpuFallback.empty())
			ImGui::TextColored(Bad(), "%s", (L("The graphics card did not work, so the last training ran on the processor (slower): ") + st.gpuFallback).c_str());
		if (st.installed)
		{
			ImGui::TextColored(Muted(), "%s", (st.gpuBuild ? L("Training tools installed (graphics card build) in BBCF_IM\\ReplayAI\\Trainer.")
				: L("Training tools installed (processor build) in BBCF_IM\\ReplayAI\\Trainer.")).c_str());
			ImGui::SameLine();
			if (!m_confirmRemoveTools)
			{
				if (ImGui::SmallButton(L("Remove training tools").c_str()))
					m_confirmRemoveTools = true;
			}
			else
			{
				ImGui::TextColored(Bad(), "%s", L("Delete them? Trained bots keep working; training again downloads them again.").c_str());
				ImGui::SameLine();
				if (ImGui::SmallButton(L("Yes, remove").c_str()))
				{
					BotTrainer::Remove();
					m_confirmRemoveTools = false;
				}
				ImGui::SameLine();
				if (ImGui::SmallButton(L("Keep them").c_str()))
					m_confirmRemoveTools = false;
			}
		}
		ImGui::PopTextWrapPos();
	}
	EndCard();
}

// The question before anything is downloaded: what, from where, how big, where it goes and
// how to get rid of it.
void ReplayAiWindow::DrawTrainConsent()
{
	if (m_trainAskOpen)
	{
		ImGui::OpenPopup("###ReplayAiTrainAsk");
		m_trainAskOpen = false;
	}
	const float em = LabUi::Em();
	ImGui::SetNextWindowSize(ImVec2(640.0f * em, 0), ImGuiCond_Always);
	const ImVec2 centre = ImGui::GetIO().DisplaySize;
	// Always from the menu: its height changes with the tools' state while it is open
	// (a download finishing), and a window placed once stayed high on screen.
	ImGui::SetNextWindowPos(ImVec2(centre.x * 0.5f, centre.y * 0.5f), m_trainAskToolsOnly ? ImGuiCond_Always : ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
	ImGui::SetNextWindowBgAlpha(1.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f * em, 14.0f * em));
	ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 10.0f * em);
	ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);
	const std::string askTitle = m_trainAskToolsOnly ? L("Training tools") : L("Train this bot");
	const bool trainOpen = ImGui::BeginPopupModal((askTitle + "###ReplayAiTrainAsk").c_str(), nullptr,
		ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoTitleBar);
	ImGui::PopStyleVar(3);
	if (!trainOpen)
		return;
	auto bullet = [](const std::string& text) {
		ImGui::Bullet();
		ImGui::SameLine();
		ImGui::TextWrapped("%s", text.c_str());
	};
	const BotTrainer::Status tools = BotTrainer::GetStatus();
	// From the page's "..." menu: the same window says where the tools stand. Installed,
	// being downloaded or removed: what they are and Remove / Cancel. Not installed: the
	// download below, with why the last try failed if it did.
	if (m_trainAskToolsOnly && (tools.installed || tools.phase != BotTrainer::Phase_Idle))
	{
		static bool s_confirmRemove = false;
		const bool installing = tools.phase == BotTrainer::Phase_Installing;
		const bool removing = tools.phase == BotTrainer::Phase_Removing;
		DialogTitle(installing ? LabUi::Icon_Download : LabUi::Icon_Bot, askTitle, Accent());
		ImGui::PushTextWrapPos(0);
		if (installing || removing)
		{
			ImGui::TextUnformatted((installing ? L("Downloading the training tools...") : L("Removing the training tools...")).c_str());
			if (installing)
			{
				char overlay[32];
				sprintf_s(overlay, "%d%%", (int)(tools.progress * 100));
				Seasonal::ProgressBar(tools.progress, ImVec2(-FLT_MIN, ImGui::GetFrameHeight() * 1.2f), overlay);
				ImGui::TextColored(Muted(), "%s", tools.message.c_str());
				ImGui::TextColored(Muted(), "%s", L("You can close this and keep playing: the download carries on, and a bot waiting for the tools carries on by itself once they are in.").c_str());
			}
		}
		else
		{
			ImGui::TextColored(Good(), "%s", (tools.gpuBuild ? L("Installed and ready: the version for NVIDIA graphics cards.")
				: L("Installed and ready: the processor-only version.")).c_str());
			{
				bool good = false;
				const std::string line = BotTrainer::CardLine(good);
				ImGui::TextColored(good ? Muted() : Bad(), "%s", line.c_str());
			}
			ImGui::Dummy(ImVec2(0, 4));
			bullet(L("Where: BBCF_IM\\ReplayAI\\Trainer, in the game's folder. Nothing is installed in Windows."));
			bullet(L("The game does not load them: training runs as a separate hidden program that closes with the game."));
			bullet(L("Only training needs them. Playing, exporting and importing bots never does."));
			bullet(L("Removing them frees the disk space. Trained bots keep working; training again downloads them again."));
			if (tools.phase != BotTrainer::Phase_Idle)
				ImGui::TextColored(Muted(), "%s", L("They are in use right now: they can be removed once the training is done.").c_str());
		}
		ImGui::PopTextWrapPos();
		ImGui::Dummy(ImVec2(0, 6));
		if (installing)
		{
			if (BigButton(L("Cancel the download").c_str(), Bad(), 220))
				BotTrainer::Cancel();
			ImGui::SameLine();
		}
		else if (!removing)
		{
			const bool idle = tools.phase == BotTrainer::Phase_Idle;
			if (!s_confirmRemove)
			{
				if (!idle)
					ImGui::BeginDisabled();
				if (BigButton(L("Remove them").c_str(), Bad(), 160))
					s_confirmRemove = true;
				if (!idle)
					ImGui::EndDisabled();
			}
			else
			{
				if (BigButton(L("Yes, remove").c_str(), Bad(), 160))
				{
					BotTrainer::Remove();
					s_confirmRemove = false;
				}
				ImGui::SameLine();
				if (BigButton(L("Keep them").c_str(), ImGui::GetStyleColorVec4(ImGuiCol_Button), 120))
					s_confirmRemove = false;
			}
			ImGui::SameLine();
		}
		if (BigButton(L("Close").c_str(), ImGui::GetStyleColorVec4(ImGuiCol_Button), 120))
		{
			s_confirmRemove = false;
			m_trainAskToolsOnly = false;
			ImGui::CloseCurrentPopup();
		}
		ImGui::EndPopup();
		return;
	}
	DialogTitle(LabUi::Icon_Download, askTitle, Accent());
	if (m_trainAskToolsOnly)
	{
		ImGui::TextColored(Muted(), "%s", L("Not installed.").c_str());
		if (tools.outdated)
			ImGui::TextColored(Bad(), "%s", L("The installed tools are too old for this PC's graphics card (RTX 50 series). Download replaces them with the version for it.").c_str());
		if (!tools.error.empty())
			ImGui::TextColored(Bad(), "%s", (L("The last download did not finish: ") + tools.error).c_str());
	}
	// From the menu it is a status window, not a question before a bot's training.
	ImGui::TextWrapped("%s", (m_trainAskToolsOnly ? L("Training teaches a bot a small network from its recordings, so it plays closer to the player. It needs tools the mod does not include; Download gets them:")
		: L("Training teaches the bot a small network from its recordings, so it plays closer to the player. It needs tools the mod does not include. If you continue, the mod downloads them for you:")).c_str());
	ImGui::Dummy(ImVec2(0, 4));
	bullet(L("What: Python (from python.org) and the PyTorch library (from pytorch.org)."));
	bullet(L("Where: only into the mod's folder BBCF_IM\\ReplayAI\\Trainer. Nothing is installed in Windows and no system setting is changed."));
	bullet(L("The game does not load them: training runs as a separate hidden program that closes with the game."));
	if (!m_trainAskToolsOnly)
		bullet(L("Removing them: \"Training tools...\" in the Ghost Bots page's \"...\" menu, or delete that folder. Trained bots keep working."));
	bullet(L("Only training needs them. Playing, exporting and importing bots never does."));
	ImGui::Dummy(ImVec2(0, 6));
	// tools from before RTX 50 cards had their own build, asked for again from a bot (the tools window says it above)
	if (!m_trainAskToolsOnly && tools.outdated)
	{
		ImGui::TextColored(Bad(), "%s", L("The installed tools are too old for this PC's graphics card (RTX 50 series). Download replaces them with the version for it.").c_str());
		ImGui::Dummy(ImVec2(0, 4));
	}
	const bool nvidia = BotTrainer::HasNvidiaCard();
	const bool newGpu = BotTrainer::NeedsNewGpuBuild();   // RTX 50 or newer: the larger CUDA 12.8 build
	const uint64_t freeMb = BotTrainer::FreeDiskMb();
	// This PC's card, said before anything is chosen: whether it trains, or why the processor does.
	// The check runs on a thread; the choice follows its answer when it arrives while this is open.
	const BotTrainer::CardInfo card = BotTrainer::GetCardInfo();
	static BotTrainer::CardVerdict s_cardSeen = BotTrainer::Card_Checking;
	if (card.verdict != s_cardSeen)
	{
		if (s_cardSeen == BotTrainer::Card_Checking)
			m_trainGpu = BotTrainer::CardTrains();
		s_cardSeen = card.verdict;
	}
	// a card no build can drive: only the processor version
	const bool cardUnsupported = card.verdict == BotTrainer::Card_TooOld || card.verdict == BotTrainer::Card_TooNew;
	if (cardUnsupported)
		m_trainGpu = false;
	{
		bool good = false;
		const std::string line = BotTrainer::CardLine(good);
		ImGui::PushTextWrapPos(0);
		ImGui::TextColored(card.verdict == BotTrainer::Card_Checking ? Muted() : good ? Good() : Bad(), "%s", line.c_str());
		ImGui::PopTextWrapPos();
		ImGui::Dummy(ImVec2(0, 4));
	}
	ImGui::PushStyleColor(ImGuiCol_Text, Muted());
	LabUi::PushFontPx(ImGui::GetFontSize() * 0.85f);
	ImGui::TextUnformatted(L("WHICH VERSION").c_str());
	ImGui::PopFont();
	ImGui::PopStyleColor();
	if (cardUnsupported)
		ImGui::BeginDisabled();
	if (Radio(L("For NVIDIA graphics cards").c_str(), m_trainGpu))
		m_trainGpu = true;
	if (cardUnsupported)
		ImGui::EndDisabled();
	ImGui::Indent(28);
	ImGui::PushStyleColor(ImGuiCol_Text, Muted());
	ImGui::TextWrapped("%s", (newGpu ? L("About 3.3 GB to download and 6 GB on disk (the version for RTX 50 series cards). Training takes a few minutes per bot.")
		: L("About 2.5 GB to download and 5 GB on disk. Training takes a few minutes per bot.")).c_str());
	ImGui::PopStyleColor();
	if (!nvidia)
		ImGui::TextColored(Bad(), "%s", L("No NVIDIA card was found on this PC: this version would be no faster here.").c_str());
	ImGui::Unindent(28);
	if (Radio(L("Processor only").c_str(), !m_trainGpu))
		m_trainGpu = false;
	ImGui::Indent(28);
	ImGui::PushStyleColor(ImGuiCol_Text, Muted());
	ImGui::TextWrapped("%s", L("About 250 MB to download and 1.5 GB on disk. Training can take two hours or more per bot.").c_str());
	ImGui::PopStyleColor();
	ImGui::Unindent(28);
	ImGui::Dummy(ImVec2(0, 4));
	// the download and the unpacked files side by side (old tools are deleted before the download starts)
	const uint64_t needMb = m_trainGpu ? (newGpu ? 10000 : 8500) : 1800;
	char space[200];
	sprintf_s(space, L("Free space on this drive: %.1f GB.").c_str(), freeMb / 1024.0);
	ImGui::TextColored(freeMb >= needMb ? Muted() : Bad(), "%s%s", space, freeMb >= needMb ? "" : (" " + L("Not enough for this version.")).c_str());
	ImGui::Dummy(ImVec2(0, 6));
	if (freeMb < needMb)
		ImGui::BeginDisabled();
	if (BigButton((m_trainAskToolsOnly ? L("Download") : L("Download and train")).c_str(), Good(), 220))
	{
		// From the menu, the window stays up and shows the download; otherwise it closes.
		const bool keepOpen = m_trainAskToolsOnly;
		const BotRuntime::Status rt = BotRuntime::GetStatus();
		if (BotRuntime::Active() && rt.steamId == m_trainAskSteam && rt.character == m_trainAskCharacter)
			BotRuntime::Stop();
		if (m_trainAskForPipeline)
			BotTrainer::Install(m_trainGpu);   // the bot's steps carry on by themselves once the tools are in
		else
			BotTrainer::Install(m_trainGpu, m_trainAskSteam, m_trainAskCharacter);
		if (!keepOpen)
			ImGui::CloseCurrentPopup();
	}
	if (freeMb < needMb)
		ImGui::EndDisabled();
	ImGui::SameLine();
	if (BigButton((m_trainAskToolsOnly ? L("Close") : L("Not now")).c_str(), ImGui::GetStyleColorVec4(ImGuiCol_Button), 120))
	{
		m_trainAskToolsOnly = false;
		ImGui::CloseCurrentPopup();
	}
	ImGui::EndPopup();
}

void ReplayAiWindow::DrawRuntimeCard()
{
	const BotRuntime::Status rt = BotRuntime::GetStatus();
	if (rt.state == BotRuntime::State_Off)
	{
		return;   // nothing to say until a bot is chosen (how to is in the help marker by "Add a bot")
	}
	if (!BeginCard("##card_runtime"))
	{
		EndCard();
		return;
	}
	const std::string who = rt.botName + "'s " + CharName(rt.character);
	switch (rt.state)
	{
	case BotRuntime::State_Loading:
		Spinner((L("Loading") + " " + who + "...").c_str());
		break;
	case BotRuntime::State_Failed:
		ImGui::TextColored(Bad(), "%s", (L("The bot could not load: ") + rt.message).c_str());
		break;
	case BotRuntime::State_Ready:
		Heading((who + " " + DriverHeading(false, L("is ready"))).c_str(), 1.15f);
		ImGui::TextColored(Muted(), "%s", (L("To fight it:") + " " + rt.message + ".").c_str());
		break;
	case BotRuntime::State_Playing:
		Heading((who + " " + DriverHeading(true, L("is playing"))).c_str(), 1.15f);
		ImGui::TextColored(Muted(), L("Following a recording %d%% of the time, %d switches so far").c_str(),
			rt.followed + rt.switches > 0 ? rt.followed * 100 / (rt.followed + rt.switches) : 0, rt.switches);
		break;
	default:
		break;
	}
	// The second bot of a bot against bot match.
	const BotRuntime::Status rt2 = BotRuntime::GetStatus(1);
	if (rt2.state != BotRuntime::State_Off)
	{
		const std::string who2 = rt2.botName + "'s " + CharName(rt2.character);
		ImGui::Separator();
		switch (rt2.state)
		{
		case BotRuntime::State_Loading:
			Spinner((L("Loading") + " " + who2 + "...").c_str());
			break;
		case BotRuntime::State_Failed:
			ImGui::TextColored(Bad(), "%s", (L("The bot could not load: ") + rt2.message).c_str());
			break;
		case BotRuntime::State_Ready:
			ImGui::Text("%s", (L("Second bot:") + " " + who2 + " " + L("is ready")).c_str());
			ImGui::TextColored(Muted(), "%s", (rt2.message + ".").c_str());
			break;
		case BotRuntime::State_Playing:
			ImGui::Text("%s", (L("Second bot:") + " " + who2 + " " + L("is playing")).c_str());
			break;
		default:
			break;
		}
		if (ImGui::SmallButton(L("Remove the second bot").c_str()))
			BotRuntime::StopBot(1);
	}
	EndCard();
}
