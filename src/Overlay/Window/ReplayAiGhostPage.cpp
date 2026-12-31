// The Ghost Bots page of the replay database window: the bots (ReplayAiWindow's list) as a grid
// of cards, in folders the user makes, with "Create a ghost bot" on the same page. The folders
// are the user's own arrangement only: a bot's folder is a line in its custom.ini ("Folder"),
// the list of folders is BBCF_IM\ReplayAI\Folders.txt; no bot file ever moves.
#include "ReplayAiWindow.h"

#include "DbTheme.h"
#include "Overlay/Widget/LabUi.h"
#include "Core/LaaExe.h"
#include "Core/LargeAddressAware.h"
#include "Core/Localization.h"
#include "Core/RuntimePlatform.h"
#include "Core/Settings.h"
#include "Core/NativeFileDialog.h"
#include "Core/utils.h"
#include "Game/ReplayAi/BotBuilder.h"
#include "Game/ReplayAi/BotData.h"
#include "Game/ReplayAi/BotPipeline.h"
#include "Game/ReplayAi/BotRuntime.h"
#include "Game/ReplayAi/BotTiming.h"
#include "Game/ReplayAi/BotTrainer.h"
#include "Game/ReplayAi/ReplayBrowser.h"
#include "Game/characters.h"
#include "Overlay/Seasonal.h"
#include "Overlay/SteamAvatars.h"
#include "Overlay/imgui_utils.h"
#include "Palette/PaletteManager.h"
#include "Palette/PaletteThumbnails.h"
#include "Palette/impl_format.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <Windows.h>
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <set>
#include <string>
#include <vector>

extern const char* implTemplates[];

namespace
{
	const DbTheme::Palette& Pal() { return DbTheme::P(); }
	ImU32 Col(const ImVec4& c, float a = 1.0f) { return DbTheme::Col(c, a); }
	float Em() { return ImGui::GetFontSize(); }
	std::string CharName(int c) { return c >= 0 && c < getCharactersCount() ? getCharacterNameByIndexA(c) : std::string(); }
	std::string Lower(std::string s)
	{
		for (char& ch : s)
			if ((unsigned char)ch < 0x80)
				ch = (char)tolower((unsigned char)ch);
		return s;
	}
	std::string Commas(long long v)
	{
		std::string digits = std::to_string(v), out;
		for (size_t i = 0; i < digits.size(); ++i)
		{
			if (i && (digits.size() - i) % 3 == 0)
				out += ',';
			out += digits[i];
		}
		return out;
	}
	std::string Leaf(const std::string& path)
	{
		const size_t slash = path.rfind('/');
		return slash == std::string::npos ? path : path.substr(slash + 1);
	}
	std::string Parent(const std::string& path)
	{
		const size_t slash = path.rfind('/');
		return slash == std::string::npos ? std::string() : path.substr(0, slash);
	}
	// path is `folder` itself or inside it
	bool Within(const std::string& path, const std::string& folder)
	{
		return folder.empty() || path == folder || (path.size() > folder.size() && path.compare(0, folder.size(), folder) == 0 && path[folder.size()] == '/');
	}

	// Text cut to a width with "..." (whole UTF-8 letters).
	std::string Fit(const std::string& s, float width)
	{
		if (ImGui::CalcTextSize(s.c_str()).x <= width)
			return s;
		const float dots = ImGui::CalcTextSize("...").x;
		size_t n = s.size();
		while (n > 0)
		{
			do { --n; } while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80);
			if (ImGui::CalcTextSize(s.c_str(), s.c_str() + n).x + dots <= width)
				break;
		}
		return s.substr(0, n) + "...";
	}

	// The character as the game draws it, in `colours` (a palette's file0, cached under `key`)
	// or its first colour, fitted into a box, feet on the bottom.
	void CharacterArt(ImDrawList* draw, int c, ImVec2 min, ImVec2 max, const char* colours = nullptr, const std::string& key = std::string())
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
			// Bigger than the thumbnail: the full-size sprite, framed the same (not stretched).
			ImVec2 uv0(0, 0), uv1(1, 1);
			if (scale > 1.05f)
			{
				const char* palette = colours ? colours : implTemplates[c] + offsetof(IMPL_t, palData) + offsetof(IMPL_data_t, file0);
				if (ImTextureID big = PaletteThumbnails::GetLarge(c, colours ? key : std::string("\x01template"), palette, uv0, uv1))
				{
					draw->AddImage(big, a, ImVec2(a.x + dw, a.y + dh), uv0, uv1);
					Seasonal::HatOnLargeSprite(draw, c, a, ImVec2(a.x + dw, a.y + dh), uv0, uv1);
					return;
				}
			}
			draw->AddImage(tex, a, ImVec2(a.x + dw, a.y + dh));
			Seasonal::HatOnSprite(draw, c, a, ImVec2(a.x + dw, a.y + dh));
			return;
		}
		const std::string initials = CharName(c).substr(0, 2);
		LabUi::PushFontPx(bh * 0.3f);
		const ImVec2 ts = ImGui::CalcTextSize(initials.c_str());
		draw->AddText(ImVec2(min.x + (bw - ts.x) * 0.5f, min.y + (bh - ts.y) * 0.5f), Col(Pal().textFaint), initials.c_str());
		ImGui::PopFont();
	}

	// A folder drawn with shapes: a tab and a body.
	void FolderGlyph(ImDrawList* draw, ImVec2 min, ImVec2 max, bool open)
	{
		const float w = max.x - min.x, h = max.y - min.y;
		const ImVec4 a = Pal().accent;
		const ImU32 back = Col(ImVec4(a.x * 0.55f, a.y * 0.55f, a.z * 0.55f, 1));
		const ImU32 front = Col(ImVec4(a.x * 0.8f, a.y * 0.8f, a.z * 0.8f, 1), open ? 1.0f : 0.92f);
		draw->AddRectFilled(ImVec2(min.x, min.y), ImVec2(min.x + w * 0.42f, min.y + h * 0.2f), back, h * 0.06f, ImDrawFlags_RoundCornersTop);
		draw->AddRectFilled(ImVec2(min.x, min.y + h * 0.12f), max, back, h * 0.07f);
		draw->AddRectFilled(ImVec2(min.x, min.y + h * (open ? 0.34f : 0.26f)), max, front, h * 0.07f);
	}

	bool PrimaryButton(const std::string& label, ImVec2 size, const ImVec4& colour)
	{
		ImGui::PushStyleColor(ImGuiCol_Button, colour);
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4((std::min)(1.0f, colour.x * 1.15f), (std::min)(1.0f, colour.y * 1.15f), (std::min)(1.0f, colour.z * 1.15f), 1));
		ImGui::PushStyleColor(ImGuiCol_ButtonActive, colour);
		ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
		// A label wider than the button ("Fight against loaded" on a narrow tile, or a longer
		// language) is drawn smaller to fit, never cut off.
		const float room = size.x - ImGui::GetStyle().FramePadding.x * 2;
		const float textW = ImGui::CalcTextSize(label.c_str(), nullptr, true).x;
		const bool shrink = size.x > 0 && textW > room && room > 0;
		if (shrink)
			LabUi::PushFontPx(ImGui::GetFontSize() * (std::max)(0.6f, room / textW));
		const bool clicked = ImGui::Button(label.c_str(), size);
		if (shrink)
			ImGui::PopFont();
		ImGui::PopStyleColor(4);
		return clicked;
	}

	// "..." (more) button: three dots.
	bool MoreButton(const char* id, float size)
	{
		return LabUi::IconButton(id, LabUi::Icon_More, size, Col(Pal().text), nullptr, true);
	}

	// "< Back to ...": a left chevron and the words, on a field-coloured button.
	bool BackButton(const char* id, const std::string& label)
	{
		const float em = LabUi::Em();
		const ImVec2 ts = ImGui::CalcTextSize(label.c_str());
		const float h = ImGui::GetFrameHeight();
		const ImVec2 size(ts.x + 34.0f * em, h);
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const bool pressed = ImGui::InvisibleButton(id, size);
		const bool hovered = ImGui::IsItemHovered();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		draw->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), hovered ? LabUi::FieldHover() : LabUi::Field(), 5.0f * em);
		const float cx = pos.x + 14.0f * em, cy = pos.y + h * 0.5f, r = 4.5f * em;
		const ImVec2 chevron[3] = { ImVec2(cx + r * 0.5f, cy - r), ImVec2(cx - r * 0.5f, cy), ImVec2(cx + r * 0.5f, cy + r) };
		draw->AddPolyline(chevron, 3, hovered ? LabUi::Text() : LabUi::Soft(), ImDrawFlags_None, 1.8f * em);
		draw->AddText(ImVec2(pos.x + 26.0f * em, pos.y + (h - ts.y) * 0.5f), LabUi::Text(), label.c_str());
		return pressed;
	}

	// A dialog's title row: the icon on a tinted square, then the title.
	void DialogTitle(LabUi::Icon icon, const std::string& title, const ImVec4& tint)
	{
		const float em = LabUi::Em();
		const float side = ImGui::GetFrameHeight();
		const ImVec2 p = ImGui::GetCursorScreenPos();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		draw->AddRectFilled(p, ImVec2(p.x + side, p.y + side), Col(tint, 0.18f), 6.0f * em);
		LabUi::DrawIcon(draw, icon, ImVec2(p.x + side * 0.5f, p.y + side * 0.5f), side * 0.6f, Col(tint));
		ImGui::Dummy(ImVec2(side, side));
		ImGui::SameLine(0, 10.0f * em);
		LabUi::PushFontPx(ImGui::GetFontSize() * 1.15f);
		ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (side - ImGui::GetFontSize()) * 0.5f);
		ImGui::TextUnformatted(title.c_str());
		ImGui::PopFont();
		ImGui::Dummy(ImVec2(0, 2.0f * em));
	}

	// Right-aligned dialog buttons: widths of LabUi::Button (its label plus the frame padding).
	float ButtonWidth(const std::string& label)
	{
		return ImGui::CalcTextSize(label.c_str(), nullptr, true).x + ImGui::GetStyle().FramePadding.x * 2;
	}

	// A tile's corner tag ("Trained", "Loaded").
	void Tag(ImDrawList* draw, ImVec2 at, const std::string& text, const ImVec4& c)
	{
		LabUi::PushFontPx(ImGui::GetFontSize() * 0.78f);
		const ImVec2 ts = ImGui::CalcTextSize(text.c_str());
		draw->AddRectFilled(at, ImVec2(at.x + ts.x + 14, at.y + ts.y + 6), Col(c, 0.2f), 99.0f);
		draw->AddRect(at, ImVec2(at.x + ts.x + 14, at.y + ts.y + 6), Col(c, 0.6f), 99.0f);
		draw->AddText(ImVec2(at.x + 7, at.y + 3), Col(c), text.c_str());
		ImGui::PopFont();
	}

	// What is dragged is the selection (ReplayAiWindow::m_selected): bots and folders together.
	const char* kDragItems = "GHOST_ITEMS";
}

// ---- folders ------------------------------------------------------------------------------------

void ReplayAiWindow::ReadFolders()
{
	m_foldersRead = true;
	std::set<std::string> all;
	FILE* f = nullptr;
	if (_wfopen_s(&f, GamePathW(L"BBCF_IM\\ReplayAI\\Folders.txt").c_str(), L"rb") == 0 && f)
	{
		char line[512];
		while (fgets(line, sizeof(line), f))
		{
			std::string p(line, strcspn(line, "\r\n"));
			if (!p.empty())
				all.insert(p);
		}
		fclose(f);
	}
	// a bot's folder, and every folder above it, is a folder even when the file does not say
	for (const BotEntry& b : m_bots)
		for (std::string p = b.folderPath; !p.empty(); p = Parent(p))
			all.insert(p);
	for (std::string p : std::vector<std::string>(all.begin(), all.end()))
		for (p = Parent(p); !p.empty(); p = Parent(p))
			all.insert(p);
	m_folders.assign(all.begin(), all.end());
}

void ReplayAiWindow::SaveFolders()
{
	FILE* f = nullptr;
	if (_wfopen_s(&f, GamePathW(L"BBCF_IM\\ReplayAI\\Folders.txt").c_str(), L"wb") != 0 || !f)
		return;
	for (const std::string& p : m_folders)
		fprintf(f, "%s\n", p.c_str());
	fclose(f);
}

void ReplayAiWindow::MoveBot(const BotEntry& b, const std::string& folder)
{
	BotData::WriteCustom(b.steamId, b.character, L"Folder", utf8_to_utf16(folder));
	for (BotEntry& e : m_bots)
		if (e.steamId == b.steamId && e.character == b.character)
			e.folderPath = folder;
}

void ReplayAiWindow::MoveFolder(const std::string& from, const std::string& to)
{
	if (from.empty() || to.empty() || from == to || Within(to, from))
		return;
	// the folder, its folders and every bot in them
	for (std::string& f : m_folders)
		if (Within(f, from))
			f = to + f.substr(from.size());
	for (const BotEntry& b : std::vector<BotEntry>(m_bots))
		if (Within(b.folderPath, from))
			MoveBot(b, to + b.folderPath.substr(from.size()));
	if (Within(m_currentFolder, from))
		m_currentFolder = to + m_currentFolder.substr(from.size());
	for (std::string p = to; !p.empty(); p = Parent(p))
		m_folders.push_back(p);
	std::sort(m_folders.begin(), m_folders.end());
	m_folders.erase(std::unique(m_folders.begin(), m_folders.end()), m_folders.end());
	SaveFolders();
}

std::string ReplayAiWindow::ItemKey(const BotEntry& b)
{
	return "b:" + std::to_string(b.steamId) + "_" + std::to_string(b.character);
}

void ReplayAiWindow::ClickItem(const std::string& key)
{
	const ImGuiIO& io = ImGui::GetIO();
	if (io.KeyShift && !m_selAnchor.empty())
	{
		// from the last click to this one, in the order the grid shows them
		auto a = std::find(m_gridOrder.begin(), m_gridOrder.end(), m_selAnchor);
		auto b = std::find(m_gridOrder.begin(), m_gridOrder.end(), key);
		if (a != m_gridOrder.end() && b != m_gridOrder.end())
		{
			if (a > b)
				std::swap(a, b);
			if (!io.KeyCtrl)
				m_selected.clear();
			for (auto it = a; it <= b; ++it)
				m_selected.insert(*it);
			return;
		}
	}
	if (io.KeyCtrl)
	{
		if (!m_selected.erase(key))
			m_selected.insert(key);
	}
	else
	{
		m_selected.clear();
		m_selected.insert(key);
	}
	m_selAnchor = key;
}

void ReplayAiWindow::MoveSelectionTo(const std::string& folder)
{
	std::vector<std::string> folders;
	for (const std::string& key : m_selected)
		if (key.compare(0, 2, "f:") == 0)
			folders.push_back(key.substr(2));
		else
			for (const BotEntry& b : std::vector<BotEntry>(m_bots))
				if (ItemKey(b) == key)
					MoveBot(b, folder);
	for (const std::string& f : folders)
		if (!Within(folder, f) && Parent(f) != folder)   // never into itself or below itself
			MoveFolder(f, folder.empty() ? Leaf(f) : folder + "/" + Leaf(f));
	m_selected.clear();
	m_selAnchor.clear();
}

// ---- page -----------------------------------------------------------------------------------------

void ReplayAiWindow::BeginCreateFromPlayer(uint64_t steamId, const std::string& name, int character)
{
	SelectPlayer(steamId, name, {});
	if (character >= 0)
	{
		m_character = character;
		ReplayBrowser::LoadCharacter(steamId, character);
	}
	m_step = character >= 0 ? 2 : 1;
	m_createMode = Create_FromPlayer;
}

bool ReplayAiWindow::TakeBuildStarted()
{
	// Only a start of the last moments: the window that asks may be opened much later.
	const bool started = m_buildStarted && GetTickCount64() - m_buildStartedMs < 2000;
	m_buildStarted = false;
	return started;
}

void ReplayAiWindow::DrawGhostPage()
{
	ApplyScannedBots();
	if (GetTickCount64() - m_botsReadMs > 3000)
	{
		ReadBots();
		ReadFolders();
	}
	else if (!m_foldersRead)
		ReadFolders();
	m_onPage = true;
	struct Off { bool& f; ~Off() { f = false; } } off{ m_onPage };

	// The bots keep their recordings in memory; the stock 2 GB game fits a third of one.
	// (ReplayAI\simulate2gb.txt: shows it in 4 GB mode too, to test the page; read once)
	static const bool simulate2gb = GetFileAttributesW(GamePathW(L"BBCF_IM\\ReplayAI\\simulate2gb.txt").c_str()) != INVALID_FILE_ATTRIBUTES;
	if ((!LargeAddressAware::HasLargeAddressSpace() || simulate2gb) && !m_devNoGate)
	{
		DrawMemoryGate();
		return;
	}

	if (m_createMode == Create_FromPlayer)
	{
		// The create steps on the page itself.
		const bool adding = m_addTarget.Set();
		if (BackButton("##back", L("Back to my bots")))
		{
			m_createMode = Create_None;
			m_addTarget = BotRef();
			m_addOnly = false;
			m_minStep = 0;
		}
		ImGui::SameLine(0, Em());
		ImGui::AlignTextToFramePadding();
		ImGui::TextColored(Pal().textFaint, "%s", (adding ? L("Add a player's replays to a ghost bot") : L("Create a ghost bot from a player's replays")).c_str());
		ImGui::Dummy(ImVec2(0, 4));
		m_embedded = true;
		ImGui::BeginChild("##ghost_create", ImVec2(0, 0));
		DrawWizard();
		ImGui::EndChild();
		m_embedded = false;
		DrawBotPaletteModal();   // the wizard's "Colour" button
		return;
	}

	if (m_createMode == Create_ConfigureSearch)
	{
		// The search chose the replays: the last step, on the page.
		if (BackButton("##back", L("Back to the search")))
			m_createMode = Create_FromSearch;
		ImGui::SameLine(0, Em());
		ImGui::AlignTextToFramePadding();
		ImGui::TextColored(Pal().textFaint, "%s", L("Create a ghost bot from a replay search").c_str());
		ImGui::Dummy(ImVec2(0, 4));
		ImGui::BeginChild("##ghost_configure", ImVec2(0, 0));
		DrawConfigureCard();
		ImGui::EndChild();
		DrawBotPaletteModal();
		return;
	}

	DrawGhostHeader();
	DrawShareBar(false);   // import / export results, "replace your bot?"
	if (!m_dataNotice.empty())
	{
		ImGui::TextColored(Pal().bad, "%s", m_dataNotice.c_str());
		ImGui::SameLine();
		if (ImGui::SmallButton("x##notice"))
			m_dataNotice.clear();
	}
	DrawMemoryNotice();
	DrawPipelineCard();
	DrawBotHealthCard(0);
	DrawBotHealthCard(1);
	if (!BotPipeline::GetStatus().active)   // (its training shows in the steps card)
		DrawTrainerCard();
	DrawTrainConsent();
	DrawGhostGrid();
	DrawBotSettingsModal();
	DrawBotPaletteModal();
	DrawDeleteModal();
	DrawScorecardModal();
	DrawFolderModals();
	DrawMemoryErrorModal();
}

// ---- memory ---------------------------------------------------------------------------------------

namespace
{
	// A memory chip drawn with shapes: the body, a notch, pins down both sides.
	void ChipGlyph(ImDrawList* draw, ImVec2 c, float size, const ImVec4& colour)
	{
		const float w = size * 0.62f, h = size * 0.8f;
		const ImVec2 a(c.x - w * 0.5f, c.y - h * 0.5f), b(c.x + w * 0.5f, c.y + h * 0.5f);
		const int pins = 5;
		for (int i = 0; i < pins; ++i)
		{
			const float y = a.y + h * (0.16f + 0.68f * i / (pins - 1));
			draw->AddRectFilled(ImVec2(a.x - size * 0.13f, y - size * 0.025f), ImVec2(a.x, y + size * 0.025f), Col(colour, 0.85f), 1.0f);
			draw->AddRectFilled(ImVec2(b.x, y - size * 0.025f), ImVec2(b.x + size * 0.13f, y + size * 0.025f), Col(colour, 0.85f), 1.0f);
		}
		draw->AddRectFilled(a, b, Col(colour, 0.18f), size * 0.08f);
		draw->AddRect(a, b, Col(colour), size * 0.08f, 0, (std::max)(1.5f, size * 0.035f));
		draw->AddCircleFilled(ImVec2(c.x, a.y + h * 0.14f), size * 0.045f, Col(colour));
		LabUi::PushFontPx(size * 0.26f);
		const char* label = "4GB";
		const ImVec2 ts = ImGui::CalcTextSize(label);
		draw->AddText(ImVec2(c.x - ts.x * 0.5f, c.y - ts.y * 0.35f), Col(colour), label);
		ImGui::PopFont();
	}

	// One labelled bar of the 2 GB / 4 GB comparison: how much of a bot fits.
	void FitBar(ImDrawList* draw, ImVec2 at, float width, const std::string& label, const std::string& note, float fill, const ImVec4& colour)
	{
		const float em = ImGui::GetFontSize();
		draw->AddText(at, Col(Pal().text), label.c_str());
		const float barY = at.y + em * 1.35f, barH = em * 0.7f;
		draw->AddRectFilled(ImVec2(at.x, barY), ImVec2(at.x + width, barY + barH), Col(Pal().barTrack), barH * 0.5f);
		draw->AddRectFilled(ImVec2(at.x, barY), ImVec2(at.x + width * fill, barY + barH), Col(colour), barH * 0.5f);
		draw->AddText(ImGui::GetFont(), em, ImVec2(at.x, barY + barH + em * 0.3f), Col(Pal().textFaint), note.c_str(), nullptr, width);   // wrapped to the bar
	}
}

void ReplayAiWindow::DrawMemoryGate()
{
	const bool possible = LaaExe::IsPossible();
	const bool onButNotRunning = Settings::settingsIni.largeAddressSpace == 1;   // on, but this start went without it
	const ImVec2 avail = ImGui::GetContentRegionAvail();
	const float em = Em();
	const float cardW = (std::min)(avail.x - em * 2, em * 40);
	ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (avail.x - cardW) * 0.5f);
	ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (std::max)(em, avail.y * 0.07f));
	ImGui::PushStyleColor(ImGuiCol_ChildBg, Pal().panel);
	ImGui::PushStyleColor(ImGuiCol_Border, Pal().line);
	ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(em * 2, em * 1.6f));
	ImGui::BeginChild("##ghost_memory_gate", ImVec2(cardW, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_AutoResizeY);
	ImDrawList* draw = ImGui::GetWindowDrawList();
	const float inner = ImGui::GetContentRegionAvail().x;

	// the chip, then the title, both centred
	{
		const float glyph = em * 4.2f;
		const ImVec2 p = ImGui::GetCursorScreenPos();
		ChipGlyph(draw, ImVec2(p.x + inner * 0.5f, p.y + glyph * 0.5f), glyph, possible ? Pal().accent : Pal().bad);
		ImGui::Dummy(ImVec2(inner, glyph + em * 0.6f));
		const std::string title = possible ? L("Ghost Bots need 4 GB mode") : L("Ghost Bots need 64-bit Windows");
		LabUi::PushFontPx(em * 1.55f);
		ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (inner - ImGui::CalcTextSize(title.c_str()).x) * 0.5f);
		ImGui::TextUnformatted(title.c_str());
		ImGui::PopFont();
		ImGui::Dummy(ImVec2(0, em * 0.4f));
	}

	ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + inner);
	ImGui::PushStyleColor(ImGuiCol_Text, Pal().textSoft);
	if (!possible)
		ImGui::TextUnformatted(L("A ghost bot keeps its player's replays in memory to decide what to do every frame. BBCF is a 32-bit game: on 32-bit Windows it only ever gets 2 GB, which holds about a third of one bot. Ghost Bots cannot run on this PC.").c_str());
	else if (onButNotRunning)
		ImGui::TextUnformatted(L("4 GB mode is turned on, but this time the game started without it (Steam may have put the original BBCF.exe back, or the mod could not change it; LargeAddressSpace.log in the BBCF_IM folder says which). Restart it in 4 GB mode to use Ghost Bots.").c_str());
	else
		ImGui::TextUnformatted(L("A ghost bot keeps its player's replays in memory to decide what to do every frame. In the game's normal 2 GB only part of them fit: the bot plays from a third of what it learned or less, and a second bot for bot against bot hardly loads at all.").c_str());
	ImGui::PopStyleColor();
	ImGui::PopTextWrapPos();
	ImGui::Dummy(ImVec2(0, em * 0.8f));

	// how much of a bot fits, now and in 4 GB mode
	if (possible)
	{
		const float barW = (inner - em * 2) * 0.5f;
		const ImVec2 p = ImGui::GetCursorScreenPos();
		FitBar(draw, p, barW, L("Now (2 GB)"), L("About a third of a bot"), 0.33f, Pal().bad);
		FitBar(draw, ImVec2(p.x + barW + em * 2, p.y), barW, L("4 GB mode"), L("Whole bots, two at once for bot against bot"), 1.0f, Pal().good);
		ImGui::Dummy(ImVec2(inner, em * 4.6f));   // (two lines of note under a bar)
		ImGui::Dummy(ImVec2(0, em * 0.4f));

		ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + inner);
		for (const char* line : {
			"The mod changes one setting in BBCF.exe so Windows gives the game 4 GB. Uninstalling the mod puts it back.",
			"Saves, settings, online play and Steam work as before.",
			"The game closes and starts again by itself, once, right now. You can turn it off any time in the mod's Settings (4 GB mode)." })
		{
			ImGui::TextColored(Pal().accent, "-");
			ImGui::SameLine(0, em * 0.6f);
			ImGui::TextColored(Pal().textFaint, "%s", L(line).c_str());
		}
		if (IsWineOrProton())
		{
			ImGui::Dummy(ImVec2(0, em * 0.3f));
			ImGui::TextColored(Pal().gold, "%s", L("You are running the game through Wine or Proton. 4 GB mode has not been tested there. If the game does not start afterwards, set LargeAddressSpace=0 in settings.ini.").c_str());
		}
		ImGui::PopTextWrapPos();
		ImGui::Dummy(ImVec2(0, em * 0.9f));

		const std::string label = onButNotRunning ? L("Restart in 4 GB mode") : L("Turn on 4 GB mode and restart");
		const float bw = (std::min)(inner, ImGui::CalcTextSize(label.c_str()).x + em * 4);
		ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (inner - bw) * 0.5f);
		if (PrimaryButton(label, ImVec2(bw, ImGui::GetFrameHeight() * 1.5f), Pal().accent))
		{
			m_laaError.clear();
			// Does not return when it works: the game closes and starts again in 4 GB mode.
			LaaExe::AcceptAndRestart(m_laaError);
		}
		if (!m_laaError.empty())
		{
			ImGui::Dummy(ImVec2(0, em * 0.4f));
			ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + inner);
			ImGui::TextColored(Pal().bad, "%s %s", L("Could not switch to 4 GB mode:").c_str(), m_laaError.c_str());
			ImGui::PopTextWrapPos();
		}
	}
	ImGui::EndChild();
	ImGui::PopStyleVar(2);
	ImGui::PopStyleColor(2);
}

namespace
{
	// A load is too small to play from when it holds under a quarter of what it meant to take,
	// or under 30 replays (a player's habits need a few hundred to show; 30 is barely a sketch).
	bool TooLittleToPlay(int replays, int planned)
	{
		return replays < 30 || replays * 4 < planned;
	}
}

void ReplayAiWindow::DrawMemoryNotice()
{
	for (int bot = 0; bot < 2; ++bot)
	{
		const BotRuntime::Status st = BotRuntime::GetStatus(bot);
		if ((st.state != BotRuntime::State_Ready && st.state != BotRuntime::State_Playing) || !st.cutByMemory || st.replaysPlanned <= 0)
		{
			if (st.state == BotRuntime::State_Off)
				m_memoryShownKey[bot].clear();
			continue;
		}
		const std::string key = std::to_string(st.steamId) + "_" + std::to_string(st.character) + "_" + std::to_string(st.replays);
		if (m_memoryShownKey[bot] == key)
			continue;
		const std::string who = st.botName + "'s " + CharName(st.character);
		if (TooLittleToPlay(st.replays, st.replaysPlanned))
		{
			// Too little to be the player: it is unloaded and the modal says why.
			m_memoryShownKey[bot] = key;
			m_memoryError = { st.steamId, st.character, bot, st.replays, st.replaysPlanned, who };
			if (bot == 0)
				BotRuntime::Stop();
			else
				BotRuntime::StopBot(1);
			m_openMemoryError = true;
			continue;
		}

		// The banner: gold, the bot's numbers, what to do about it.
		const float em = Em();
		const bool second = BotRuntime::Active(1 - bot);
		ImGui::PushID(bot);
		ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(Pal().gold.x * 0.22f, Pal().gold.y * 0.22f, Pal().gold.z * 0.22f, 1));
		ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(Pal().gold.x, Pal().gold.y, Pal().gold.z, 0.55f));
		ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 8.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(em, em * 0.7f));
		ImGui::BeginChild("##ghost_memory_banner", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_AutoResizeY);
		ImDrawList* draw = ImGui::GetWindowDrawList();
		{
			const ImVec2 p = ImGui::GetCursorScreenPos();
			const float r = em * 0.75f;
			draw->AddCircleFilled(ImVec2(p.x + r, p.y + r), r, Col(Pal().gold));
			LabUi::PushFontPx(em * 1.1f);
			const ImVec2 ts = ImGui::CalcTextSize("!");
			draw->AddText(ImVec2(p.x + r - ts.x * 0.5f, p.y + r - ts.y * 0.5f), IM_COL32(20, 20, 20, 255), "!");
			ImGui::PopFont();
			ImGui::Dummy(ImVec2(r * 2, r * 2));
		}
		ImGui::SameLine(0, em * 0.8f);
		ImGui::BeginGroup();
		char head[256];
		snprintf(head, sizeof(head), L("%s loaded %d of %d replays").c_str(), who.c_str(), st.replays, st.replaysPlanned);
		ImGui::TextColored(Pal().text, "%s", head);
		ImGui::PushTextWrapPos(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() - em * 0.5f);
		ImGui::TextColored(Pal().textSoft, "%s", (second
			? L("The game ran short of memory with two bots loaded, so this one plays from part of what it learned. Removing the other bot and loading it again gives it all of its replays.")
			: L("The game ran short of memory, so this bot plays from part of what it learned. Loading it again after a restart of the game usually gives it all of its replays.")).c_str());
		ImGui::PopTextWrapPos();
		ImGui::Dummy(ImVec2(0, em * 0.2f));
		if (second)
		{
			if (PrimaryButton(L("Remove the other bot and reload this one"), ImVec2(0, 0), Pal().accent))
			{
				const uint64_t steam = st.steamId;
				const int ch = st.character;
				BotRuntime::Stop();   // both (bot 1 cannot stay without bot 0)
				BotRuntime::Use(steam, ch);
			}
			ImGui::SameLine(0, em * 0.5f);
		}
		else
		{
			if (PrimaryButton(L("Reload it"), ImVec2(0, 0), Pal().accent))
			{
				const uint64_t steam = st.steamId;
				const int ch = st.character;
				BotRuntime::Stop();
				BotRuntime::Use(steam, ch);
			}
			ImGui::SameLine(0, em * 0.5f);
		}
		ImGui::PushStyleColor(ImGuiCol_Button, Pal().field);
		if (ImGui::Button(L("Keep it like this").c_str()))
			m_memoryShownKey[bot] = key;
		ImGui::PopStyleColor();
		ImGui::EndGroup();
		ImGui::EndChild();
		ImGui::PopStyleVar(2);
		ImGui::PopStyleColor(2);
		ImGui::PopID();
		ImGui::Dummy(ImVec2(0, em * 0.3f));
	}
}

void ReplayAiWindow::DrawMemoryErrorModal()
{
	if (m_openMemoryError)
	{
		ImGui::OpenPopup("###GhostMemoryError");
		m_openMemoryError = false;
	}
	const float em = Em();
	const ImVec2 display = ImGui::GetIO().DisplaySize;
	ImGui::SetNextWindowSize(ImVec2((std::min)(em * 34, display.x - 40), 0), ImGuiCond_Always);
	ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	ImGui::SetNextWindowBgAlpha(1.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f * LabUi::Em(), 14.0f * LabUi::Em()));
	ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 10.0f * LabUi::Em());
	ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);   // the overlay's own see-through setting too
	const bool memOpen = ImGui::BeginPopupModal((L("This bot could not load") + "###GhostMemoryError").c_str(), nullptr,
		ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoTitleBar);
	ImGui::PopStyleVar(3);
	if (!memOpen)
		return;
	DialogTitle(LabUi::Icon_Bot, L("This bot could not load"), Pal().bad);
	const MemoryCut& m = m_memoryError;
	ImGui::Dummy(ImVec2(0, em * 0.2f));
	{
		const ImVec2 p = ImGui::GetCursorScreenPos();
		ChipGlyph(ImGui::GetWindowDrawList(), ImVec2(p.x + em * 1.6f, p.y + em * 1.7f), em * 3.0f, Pal().bad);
		ImGui::Dummy(ImVec2(em * 3.4f, em * 3.4f));
	}
	ImGui::SameLine(0, em);
	ImGui::BeginGroup();
	ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x);
	char line[320];
	snprintf(line, sizeof(line), L("There was not enough memory left for %s: it got %d of its %d replays, too few to play like its player, so it was not loaded.").c_str(),
		m.name.c_str(), m.replays, m.planned);
	ImGui::TextColored(Pal().text, "%s", line);
	ImGui::Dummy(ImVec2(0, em * 0.3f));
	ImGui::TextColored(Pal().textSoft, "%s", (m.bot == 1
		? L("Memory runs short when two bots are loaded for bot against bot, or after a long session. Try it again with one bot, or restart the game first.")
		: L("Memory runs short after a long session or with another bot loaded. Try again; if it happens again, restart the game first.")).c_str());
	ImGui::PopTextWrapPos();
	ImGui::EndGroup();
	ImGui::Dummy(ImVec2(0, em * 0.6f));
	const bool other = m.bot == 1 ? BotRuntime::Active(0) : BotRuntime::Active(1);
	// Close, then the way out (the main button last), on the right.
	{
		const std::string mainLabel = m.bot == 0 ? (other ? L("Remove the other bot and try again") : L("Try again")) : std::string();
		const float gapB = em * 0.5f;
		const float total = ButtonWidth(L("Close")) + (mainLabel.empty() ? 0.0f : ButtonWidth(mainLabel) + gapB);
		ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - total);
	}
	if (LabUi::Button(L("Close").c_str()))
		ImGui::CloseCurrentPopup();
	if (m.bot == 0)
		ImGui::SameLine(0, em * 0.5f);
	if (m.bot == 0 && other)
	{
		if (LabUi::Button(L("Remove the other bot and try again").c_str(), true))
		{
			BotRuntime::Stop();
			BotRuntime::Use(m.steamId, m.character);
			m_memoryShownKey[0].clear();
			ImGui::CloseCurrentPopup();
		}
		ImGui::SameLine(0, em * 0.5f);
	}
	else if (m.bot == 0)
	{
		if (LabUi::Button(L("Try again").c_str(), true))
		{
			BotRuntime::Use(m.steamId, m.character);
			m_memoryShownKey[0].clear();
			ImGui::CloseCurrentPopup();
		}
	}
	ImGui::EndPopup();
}

void ReplayAiWindow::DrawGhostHeader()
{
	{
		const float mark = ImGui::GetFontSize() * 1.5f;
		const ImVec2 p = ImGui::GetCursorScreenPos();
		LabUi::DrawIcon(ImGui::GetWindowDrawList(), LabUi::Icon_Bot, ImVec2(p.x + mark * 0.5f, p.y + mark * 0.5f), mark * 0.85f, Col(Pal().accent));
		ImGui::Dummy(ImVec2(mark, mark));
		ImGui::SameLine(0, 8.0f * LabUi::Em());
		LabUi::PushFontPx(ImGui::GetFontSize() * 1.5f);
		ImGui::TextUnformatted(L("Ghost Bots").c_str());
		ImGui::PopFont();
	}
	const float subtitleY = ImGui::GetCursorPosY();
	ImGui::PushTextWrapPos(0.0f);   // wraps when the window is narrow for it (a big Mod GUI scale)
	ImGui::TextColored(Pal().textFaint, "%s", L("Bots that play like real players, learned from their replays. Fight one in training mode with the dummy on its character.").c_str());
	ImGui::PopTextWrapPos();

	// Right side of the title: New folder, Create a ghost bot.
	{
		const std::string create = L("Create a ghost bot");
		const std::string folder = L("New folder");
		const float cw = ImGui::CalcTextSize(create.c_str()).x + 42.0f * LabUi::Em(), fw = ImGui::CalcTextSize(folder.c_str()).x + 42.0f * LabUi::Em();
		const float bh = ImGui::GetFrameHeight() * 1.15f;
		const ImVec2 keep = ImGui::GetCursorPos();
		const float side = ImGui::GetFrameHeight();
		// on the title's row, measured from the subtitle's first line (it may have wrapped)
		const float rowY = subtitleY + ImGui::GetTextLineHeightWithSpacing();
		ImGui::SetCursorPos(ImVec2(ImGui::GetWindowContentRegionMax().x - cw - fw - side - 20, rowY - ImGui::GetFrameHeight() * 1.9f));
		(void)bh;
		if (MoreButton("##ghost_more", side))
			ImGui::OpenPopup("##ghost_page_menu");
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("%s", L("More").c_str());
		ImGui::SetNextWindowBgAlpha(1.0f);
		if (ImGui::BeginPopup("##ghost_page_menu"))
		{
			const BotTrainer::Status st = BotTrainer::GetStatus();
			if (ImGui::MenuItem(L("Import a bot file...").c_str(), nullptr, false, !NativeFileDialog::IsOpen()))
			{
				NativeFileDialog::Request request;
				request.title = L("Import a ghost bot");
				request.filters.push_back({ L("Ghost bot") + " (*.bbcfbot)", "*.bbcfbot" });
				request.defaultExtension = "bbcfbot";
				NativeFileDialog::Open("ReplayAiImport", request);
			}
			ImGui::Separator();
			// One place to see where the training tools stand, get them, or remove them (Kam
			// 2026-12-21): before, they could only be downloaded by a bot that needed training,
			// and a missed question left a build waiting with no other way to get them.
			if (ImGui::MenuItem(L("Training tools...").c_str()))
			{
				m_trainAskSteam = 0;
				m_trainAskCharacter = -1;
				m_trainGpu = BotTrainer::CardTrains();
				m_trainAskForPipeline = true;   // install only; a build waiting on them carries on by itself
				m_trainAskToolsOnly = true;
				m_trainAskOpen = true;
			}
			LabUi::ItemTip((st.installed ? L("Installed. See them or remove them.")
					: st.phase == BotTrainer::Phase_Installing ? L("Downloading them now.")
					: L("Not installed. The tools that train bots: Python and PyTorch, into the mod's own folder. Building a bot asks for them when it gets to training; this gets them now.")).c_str());   // ItemTip wraps; SetTooltip ran one 1500 px line
			ImGui::EndPopup();
		}
		ImGui::SameLine(0, 10);
		if (LabUi::IconTextButton("##new_folder", LabUi::Icon_Plus, folder.c_str()))
		{
			m_renameFolder.clear();
			m_folderName[0] = 0;
			m_openFolderName = true;
		}
		ImGui::SameLine(0, 10);
		if (LabUi::IconTextButton("##create_bot", LabUi::Icon_Bot, create.c_str(), true) || m_openCreateChoice)
			ImGui::OpenPopup("##ghost_create_choice");
		m_openCreateChoice = false;
		DrawCreateChooser();
		ImGui::SetCursorPos(keep);
	}
	ImGui::Dummy(ImVec2(0, 6));

	// Where we are (each part a link, and a place to drop a bot), then search and order.
	ImDrawList* draw = ImGui::GetWindowDrawList();
	std::vector<std::string> crumbs{ std::string() };
	for (std::string p = m_currentFolder; !p.empty(); p = Parent(p))
		crumbs.insert(crumbs.begin() + 1, p);
	LabUi::PushFontPx(ImGui::GetFontSize() * 1.1f);
	if (m_view == 1)
		crumbs.clear();   // the list: every bot, no folders
	if (m_view == 1)
		ImGui::TextUnformatted(L("Every bot").c_str());
	for (size_t i = 0; i < crumbs.size(); ++i)
	{
		if (i)
		{
			ImGui::SameLine(0, 8);
			ImGui::TextColored(Pal().textFaint, ">");
			ImGui::SameLine(0, 8);
		}
		const std::string label = i == 0 ? L("All bots") : Leaf(crumbs[i]);
		const bool current = crumbs[i] == m_currentFolder;
		const ImVec2 at = ImGui::GetCursorScreenPos();
		const ImVec2 ts = ImGui::CalcTextSize(label.c_str());
		ImGui::PushID((int)i);
		if (ImGui::InvisibleButton("crumb", ImVec2(ts.x, ts.y + 4)))
			m_currentFolder = crumbs[i];
		const bool hovered = ImGui::IsItemHovered();
		if (ImGui::BeginDragDropTarget())
		{
			if (ImGui::AcceptDragDropPayload(kDragItems))
				MoveSelectionTo(crumbs[i]);
			ImGui::EndDragDropTarget();
		}
		ImGui::PopID();
		draw->AddText(at, Col(current ? Pal().text : hovered ? Pal().accentHover : Pal().textSoft), label.c_str());
		if (hovered && !current)
			draw->AddLine(ImVec2(at.x, at.y + ts.y + 1), ImVec2(at.x + ts.x, at.y + ts.y + 1), Col(Pal().accentHover));
	}
	ImGui::PopFont();

	// view, search and order, right-aligned on the same line
	const float sortW = m_view == 0 ? Em() * 10 : -10.0f, searchW = Em() * 16;   // (no sort box in the list)
	const std::string vFolders = L("Folders"), vList = L("List");
	const float vw = ImGui::CalcTextSize(vFolders.c_str()).x + ImGui::CalcTextSize(vList.c_str()).x + ImGui::GetStyle().FramePadding.x * 4 + 2;
	ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - sortW - searchW - vw - 30);
	for (int v = 0; v < 2; ++v)
	{
		if (v)
			ImGui::SameLine(0, 2);
		const bool on = m_view == v;
		ImGui::PushStyleColor(ImGuiCol_Button, on ? Pal().accent : Pal().field);
		ImGui::PushStyleColor(ImGuiCol_Text, on ? ImVec4(1, 1, 1, 1) : Pal().textSoft);
		if (ImGui::Button(v ? vList.c_str() : vFolders.c_str()))
			m_view = v;
		ImGui::PopStyleColor(2);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("%s", (v ? L("Every bot at once: find one by its replays against a character, its score...")
				: L("Your bots in their folders.")).c_str());
	}
	ImGui::SameLine(0, 20);
	ImGui::SetNextItemWidth(searchW);
	ImGui::InputTextWithHint("##ghost_search", L("Search every bot...").c_str(), m_search, sizeof(m_search));
	if (m_view == 0)
		ImGui::SameLine(0, 10);
	static const char* const kSorts[] = { "Name", "Character", "Most replays", "Best score", "Newest" };
	ImGui::SetNextItemWidth(sortW);
	ImGui::SetNextWindowBgAlpha(1.0f);
	// (the list sorts by its column titles)
	if (m_view == 0 && ImGui::BeginCombo("##ghost_sort", (L("Sort:") + " " + L(kSorts[m_sort])).c_str()))
	{
		for (int i = 0; i < 5; ++i)
			if (ImGui::Selectable(L(kSorts[i]).c_str(), m_sort == i))
				m_sort = i;
		ImGui::EndCombo();
	}
	const ImVec2 lp = ImGui::GetCursorScreenPos();
	draw->AddLine(ImVec2(lp.x, lp.y + 2), ImVec2(lp.x + ImGui::GetContentRegionAvail().x, lp.y + 2), Col(Pal().line));
	ImGui::Dummy(ImVec2(0, 8));
}

// "Create a ghost bot": three ways, each a big clear choice.
void ReplayAiWindow::DrawCreateChooser()
{
	ImGui::SetNextWindowBgAlpha(1.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14, 14));
	if (ImGui::BeginPopup("##ghost_create_choice"))
	{
		struct Way { std::string title, text; bool enabled; };
		const bool shareBusy = NativeFileDialog::IsOpen();
		const Way ways[] = {
			{ L("From a player"), L("Pick someone on the replay database: the bot learns how they play one character."), true },
			{ L("From a replay search"), L("Filter replays exactly like the Replays page (\"Ruler Ragna\", \"Kokonoe vs Ragna this year\"...) and the bot learns from all of them."), true },
			{ L("Import a bot file"), L("A .bbcfbot someone exported: ready to fight, nothing to build."), !shareBusy },
		};
		const float w = Em() * 26;
		for (int i = 0; i < 3; ++i)
		{
			ImGui::PushID(i);
			const ImVec2 at = ImGui::GetCursorScreenPos();
			LabUi::PushFontPx(ImGui::GetFontSize() * 0.9f);
			const float textH = ImGui::CalcTextSize(ways[i].text.c_str(), nullptr, false, w - 24).y;
			ImGui::PopFont();
			const float h = Em() * 1.4f + textH + 22;
			if (!ways[i].enabled)
				ImGui::BeginDisabled();
			const bool clicked = ImGui::InvisibleButton("way", ImVec2(w, h));
			if (!ways[i].enabled)
				ImGui::EndDisabled();
			const bool hovered = ImGui::IsItemHovered();
			ImDrawList* draw = ImGui::GetWindowDrawList();
			draw->AddRectFilled(at, ImVec2(at.x + w, at.y + h), Col(hovered ? Pal().rowHover : Pal().row), 10.0f);
			if (hovered)
				draw->AddRect(at, ImVec2(at.x + w, at.y + h), Col(Pal().accent), 10.0f, 0, 1.5f);
			draw->AddText(ImVec2(at.x + 12, at.y + 10), Col(ways[i].enabled ? Pal().text : Pal().textFaint), ways[i].title.c_str());
			LabUi::PushFontPx(ImGui::GetFontSize() * 0.9f);
			draw->AddText(nullptr, 0.0f, ImVec2(at.x + 12, at.y + 14 + Em() / 0.9f * 1.0f), Col(Pal().textFaint), ways[i].text.c_str(), nullptr, w - 24);
			ImGui::PopFont();
			ImGui::PopID();
			if (clicked)
			{
				ImGui::CloseCurrentPopup();
				if (i == 0)
				{
					ResetSelection();
					m_step = 0;
					m_createMode = Create_FromPlayer;
				}
				else if (i == 1)
					m_createMode = Create_FromSearch;
				else
				{
					NativeFileDialog::Request request;
					request.title = L("Import a ghost bot");
					request.filters.push_back({ L("Ghost bot") + " (*.bbcfbot)", "*.bbcfbot" });
					request.defaultExtension = "bbcfbot";
					NativeFileDialog::Open("ReplayAiImport", request);
				}
			}
		}
		ImGui::EndPopup();
	}
	ImGui::PopStyleVar();
}

bool ReplayAiWindow::BotMatchesSearch(const BotEntry& b, const std::string& query) const
{
	if (query.empty())
		return true;
	const std::string hay = b.name + " " + b.title + " " + CharName(b.character) + " " + b.folderPath + " " + std::to_string(BotData::RealSteam(b.steamId));
	return Lower(hay).find(query) != std::string::npos;
}

void ReplayAiWindow::DrawEmptySpaceMenu()
{
	if (ImGui::IsWindowHovered() && !ImGui::IsAnyItemHovered() && ImGui::IsMouseReleased(ImGuiMouseButton_Right))
		ImGui::OpenPopup("##ghost_empty_menu");
	ImGui::SetNextWindowBgAlpha(1.0f);
	if (ImGui::BeginPopup("##ghost_empty_menu"))
	{
		if (ImGui::MenuItem(L("New folder...").c_str()))
		{
			m_renameFolder.clear();
			m_folderName[0] = 0;
			m_openFolderName = true;
		}
		if (ImGui::MenuItem(L("Create a ghost bot...").c_str()))
			m_openCreateChoice = true;
		ImGui::EndPopup();
	}
}

namespace
{
	constexpr int kListCharacters = 40;   // BotEntry::replaysPerOpponent

	// A picker button for a character: its face, a caption and the chosen name. The popup is a
	// grid of every character's portrait, "Any" first.
	bool CharacterPicker(const char* id, int* value, const std::string& caption, const std::string& anyLabel)
	{
		bool changed = false;
		ImGui::PushID(id);
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const float h = ImGui::GetFrameHeight() * 1.5f;
		const std::string name = *value >= 0 ? CharName(*value) : anyLabel;
		LabUi::PushFontPx(ImGui::GetFontSize() * 0.8f);
		const float capW = ImGui::CalcTextSize(caption.c_str()).x;
		ImGui::PopFont();
		const float w = h + 18 + (std::max)(capW, ImGui::CalcTextSize(name.c_str()).x) + 34;
		const ImVec2 at = ImGui::GetCursorScreenPos();
		if (ImGui::InvisibleButton("btn", ImVec2(w, h)))
			ImGui::OpenPopup("##pick");
		const bool hovered = ImGui::IsItemHovered();
		const bool open = ImGui::IsPopupOpen("##pick");
		draw->AddRectFilled(at, ImVec2(at.x + w, at.y + h), Col(hovered || open ? Pal().fieldHover : Pal().field), 10.0f);
		if (*value >= 0)
			draw->AddRect(at, ImVec2(at.x + w, at.y + h), Col(Pal().accent, 0.7f), 10.0f, 0, 1.5f);
		// the face (or a ring of dots for "any")
		const ImVec2 fa(at.x + 6, at.y + 4), fz(at.x + 6 + h - 8, at.y + h - 4);
		draw->AddRectFilledMultiColor(fa, fz, Col(Pal().panel, 0.6f), Col(Pal().panel, 0.6f), Col(Pal().accent, 0.25f), Col(Pal().accent, 0.25f));
		if (*value >= 0)
		{
			draw->PushClipRect(fa, fz, true);
			CharacterArt(draw, *value, ImVec2(fa.x - 4, fa.y), ImVec2(fz.x + 4, fz.y + (fz.y - fa.y) * 0.9f));
			draw->PopClipRect();
		}
		else
		{
			const ImVec2 c((fa.x + fz.x) * 0.5f, (fa.y + fz.y) * 0.5f);
			const float r = (fz.y - fa.y) * 0.28f;
			for (int k = 0; k < 6; ++k)
				draw->AddCircleFilled(ImVec2(c.x + r * cosf(k * 1.0472f), c.y + r * sinf(k * 1.0472f)), r * 0.28f, Col(Pal().textSoft));
		}
		const float tx = fz.x + 12;
		LabUi::PushFontPx(ImGui::GetFontSize() * 0.8f);
		draw->AddText(ImVec2(tx, at.y + h * 0.5f - ImGui::GetFontSize() - 1), Col(Pal().textFaint), caption.c_str());
		ImGui::PopFont();
		draw->AddText(ImVec2(tx, at.y + h * 0.5f + 1), Col(*value >= 0 ? Pal().text : Pal().textSoft), name.c_str());
		// the open arrow
		const float ax = at.x + w - 18, ay = at.y + h * 0.5f;
		draw->AddTriangleFilled(ImVec2(ax - 5, ay - 2), ImVec2(ax + 5, ay - 2), ImVec2(ax, ay + 4), Col(Pal().textSoft));

		ImGui::SetNextWindowPos(ImVec2(at.x, at.y + h + 4));
		ImGui::SetNextWindowBgAlpha(1.0f);
		if (ImGui::BeginPopup("##pick"))
		{
			const int count = getCharactersCount();
			const float cw = Em() * 4.6f, ch = Em() * 5.6f, gap = 6;
			const int columns = 9;
			for (int k = -1; k < count; ++k)
			{
				const int n = k + 1;
				if (n % columns)
					ImGui::SameLine(0, gap);
				const ImVec2 ca = ImGui::GetCursorScreenPos();
				ImGui::PushID(k);
				if (ImGui::InvisibleButton("cell", ImVec2(cw, ch)))
				{
					*value = k;
					changed = true;
					ImGui::CloseCurrentPopup();
				}
				const bool hov = ImGui::IsItemHovered();
				ImGui::PopID();
				ImDrawList* pd = ImGui::GetWindowDrawList();
				const bool on = *value == k;
				pd->AddRectFilled(ca, ImVec2(ca.x + cw, ca.y + ch), Col(on ? Pal().accent : hov ? Pal().fieldHover : Pal().field, on ? 0.35f : 1.0f), 8.0f);
				if (on)
					pd->AddRect(ca, ImVec2(ca.x + cw, ca.y + ch), Col(Pal().accent), 8.0f, 0, 2.0f);
				const ImVec2 aa(ca.x + 4, ca.y + 4), az(ca.x + cw - 4, ca.y + ch - Em() * 1.5f);
				if (k >= 0)
				{
					pd->PushClipRect(aa, az, true);
					CharacterArt(pd, k, aa, az);
					pd->PopClipRect();
				}
				else
				{
					const ImVec2 c((aa.x + az.x) * 0.5f, (aa.y + az.y) * 0.5f);
					const float r = (az.y - aa.y) * 0.22f;
					for (int d = 0; d < 6; ++d)
						pd->AddCircleFilled(ImVec2(c.x + r * cosf(d * 1.0472f), c.y + r * sinf(d * 1.0472f)), r * 0.28f, Col(Pal().textSoft));
				}
				LabUi::PushFontPx(ImGui::GetFontSize() * 0.78f);
				const std::string label = Fit(k >= 0 ? CharName(k) : L("Any"), cw - 6);
				const float lw = ImGui::CalcTextSize(label.c_str()).x;
				pd->AddText(ImVec2(ca.x + (cw - lw) * 0.5f, ca.y + ch - Em() * 1.25f), Col(on || hov ? Pal().text : Pal().textSoft), label.c_str());
				ImGui::PopFont();
			}
			ImGui::EndPopup();
		}
		ImGui::PopID();
		return changed;
	}

	// A month and day the way people say it, from a FILETIME count.
	std::string MadeDate(unsigned long long madeTime)
	{
		if (!madeTime)
			return std::string();
		FILETIME ft = { (DWORD)(madeTime & 0xFFFFFFFF), (DWORD)(madeTime >> 32) }, local;
		SYSTEMTIME st;
		if (!FileTimeToLocalFileTime(&ft, &local) || !FileTimeToSystemTime(&local, &st))
			return std::string();
		static const char* const kMonths[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
		char text[32];
		sprintf_s(text, "%s %d, %d", L(kMonths[(st.wMonth + 11) % 12]).c_str(), st.wDay, st.wYear);
		return text;
	}
}

void ReplayAiWindow::DrawGhostList()
{
	const std::string query = Lower(m_search);

	// ---- the filters: which bots, and the character the "against" stat counts ----
	if (CharacterPicker("##list_char", &m_listChar, L("Bots playing"), L("Any character")))
		m_selected.clear();
	if (ImGui::IsItemHovered())
		ImGui::SetTooltip("%s", L("Show only the bots that play this character.").c_str());
	ImGui::SameLine(0, Em() * 0.6f);
	if (CharacterPicker("##list_opp", &m_listOpp, L("Most replays against"), L("Each bot's top matchup")) && m_listOpp >= 0)
	{
		m_listSort = 1;   // that is what the pick is for: who has the most replays against them
		m_listDesc = true;
	}
	if (ImGui::IsItemHovered())
		ImGui::SetTooltip("%s", L("Pick a character to see how many replays each bot learned against them, most first.").c_str());

	std::vector<int> rows;
	for (int i = 0; i < (int)m_bots.size(); ++i)
		if ((m_listChar < 0 || m_bots[i].character == m_listChar) && BotMatchesSearch(m_bots[i], query))
			rows.push_back(i);
	{
		const std::string count = rows.size() == 1 ? L("1 bot") : FormatText(L("%d bots").c_str(), (int)rows.size());
		ImGui::SameLine(0, Em());
		ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (ImGui::GetFrameHeight() * 1.5f - ImGui::GetTextLineHeight()) * 0.5f);
		ImGui::TextColored(Pal().textFaint, "%s", count.c_str());
	}
	ImGui::Dummy(ImVec2(0, 2));

	// against: the chosen character, or each bot's own most played matchup
	auto against = [this](const BotEntry& b, int* who) {
		if (m_listOpp >= 0)
		{
			if (who) *who = m_listOpp;
			return m_listOpp < kListCharacters ? b.replaysPerOpponent[m_listOpp] : 0;
		}
		int best = -1, most = 0;
		for (int c = 0; c < kListCharacters; ++c)
			if (b.replaysPerOpponent[c] > most)
				most = b.replaysPerOpponent[c], best = c;
		if (who) *who = best;
		return most;
	};
	auto title = [this](const BotEntry& b) {
		return b.title.empty() ? (BotData::IsList(b.steamId) ? CharName(b.character) + "  -  " + L("from a replay search") : b.name + "'s " + CharName(b.character)) : b.title;
	};
	std::stable_sort(rows.begin(), rows.end(), [&](int x, int y) {
		const BotEntry& a = m_bots[x];
		const BotEntry& b = m_bots[y];
		double d = 0;
		switch (m_listSort)
		{
		case 1: d = against(a, nullptr) - against(b, nullptr); break;
		case 2: d = a.replays - b.replays; break;
		case 3: d = a.score - b.score; break;
		case 4: d = (double)a.madeTime - (double)b.madeTime; break;
		default: d = -(double)Lower(title(b)).compare(Lower(title(a))); break;
		}
		if (d != 0)
			return m_listDesc ? d > 0 : d < 0;
		return Lower(title(a)) < Lower(title(b));
	});
	int most = 1;
	for (int i : rows)
		most = (std::max)(most, against(m_bots[i], nullptr));

	// ---- the layout, shared by the column titles and the rows ----
	const float full = ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ScrollbarSize - 4;
	const float rh = Em() * 4.6f, pad = 8;
	struct Cols { float rank, art, info, vs, replays, score, made, act; } c;
	c.rank = m_listSort != 0 ? Em() * 2.4f : Em() * 0.2f;   // the place in the order, when the order is a measure
	c.art = rh * 1.25f;
	c.act = Em() * 9.5f;
	c.vs = Em() * 15.0f;
	c.replays = Em() * 6.5f;
	c.score = Em() * 6.0f;
	c.made = Em() * 8.0f;
	float rest = full - c.rank - c.art - c.act - c.vs - c.replays - c.score - c.made - pad * 2;
	if (rest < Em() * 14) { rest += c.made; c.made = 0; }
	if (rest < Em() * 14) { rest += c.replays; c.replays = 0; }
	// a wide window: the name gets enough, the rest goes to the stats so they do not sit far right
	c.info = (std::max)(Em() * 8, (std::min)(rest, Em() * 28));
	float extra = rest - c.info;
	if (extra > 0)
	{
		const float more = (std::min)(extra, Em() * 8);
		c.vs += more;
		extra -= more;
		const int spread = (c.replays > 0) + 1 + (c.made > 0);
		if (c.replays > 0) c.replays += extra / spread;
		c.score += extra / spread;
		if (c.made > 0) c.made += extra / spread;
	}
	const float xInfo = pad + c.rank + c.art + Em() * 0.8f;
	const float xVs = pad + c.rank + c.art + c.info;
	const float xReplays = xVs + c.vs, xScore = xReplays + c.replays, xMade = xScore + c.score, xAct = xMade + c.made;

	// column titles: click to sort, again to turn it around
	{
		const ImVec2 at = ImGui::GetCursorScreenPos();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const float hh = Em() * 1.6f;
		struct H { float x, w; std::string label; int sort; bool descFirst; };
		const std::string vsLabel = m_listOpp >= 0 ? FormatText(L("Against %s").c_str(), CharName(m_listOpp).c_str()) : L("Top matchup");
		std::vector<H> heads = { { xInfo, c.info, L("Bot"), 0, false }, { xVs, c.vs, vsLabel, 1, true } };
		if (c.replays > 0) heads.push_back({ xReplays, c.replays, L("Replays"), 2, true });
		heads.push_back({ xScore, c.score, L("Score"), 3, true });
		if (c.made > 0) heads.push_back({ xMade, c.made, L("Made"), 4, true });
		LabUi::PushFontPx(ImGui::GetFontSize() * 0.85f);
		for (const H& hd : heads)
		{
			ImGui::SetCursorScreenPos(ImVec2(at.x + hd.x, at.y));
			ImGui::PushID(hd.sort);
			const ImVec2 ts = ImGui::CalcTextSize(hd.label.c_str());
			if (ImGui::InvisibleButton("head", ImVec2(ts.x + 18, hh)))
			{
				if (m_listSort == hd.sort)
					m_listDesc = !m_listDesc;
				else
					m_listSort = hd.sort, m_listDesc = hd.descFirst;
			}
			const bool hov = ImGui::IsItemHovered();
			if (hov)
			{
				static const char* const kHeadTips[] = {
					"The bot's name. Click to sort by it.",
					"Replays it learned from against the character picked above (or its most played matchup). Click to sort, most first.",
					"Replays it learned from, all matchups. Click to sort, most first.",
					"How close it plays to its player, from a test in replays it never learned from. Click to sort, best first.",
					"When it was made. Click to sort, newest first." };
				ImGui::SetTooltip("%s", (L(kHeadTips[hd.sort]) + (m_listSort == hd.sort ? "\n" + L("Click again to turn the order around.") : std::string())).c_str());
			}
			ImGui::PopID();
			const bool on = m_listSort == hd.sort;
			const ImVec2 tp(at.x + hd.x, at.y + (hh - ts.y) * 0.5f);
			draw->AddText(tp, Col(on ? Pal().accentHover : hov ? Pal().text : Pal().textFaint), hd.label.c_str());
			if (on)
			{
				const float ax = tp.x + ts.x + 9, ay = at.y + hh * 0.5f;
				if (m_listDesc)
					draw->AddTriangleFilled(ImVec2(ax - 4, ay - 2), ImVec2(ax + 4, ay - 2), ImVec2(ax, ay + 3), Col(Pal().accentHover));
				else
					draw->AddTriangleFilled(ImVec2(ax - 4, ay + 2), ImVec2(ax + 4, ay + 2), ImVec2(ax, ay - 3), Col(Pal().accentHover));
			}
		}
		ImGui::PopFont();
		ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + hh + 2));
	}

	// ---- the rows ----
	const std::string where = "list\n" + query + "\n" + std::to_string(m_listChar);
	if (where != m_selFolder)
	{
		m_selFolder = where;
		m_selected.clear();
		m_selAnchor.clear();
	}
	m_gridOrder.clear();
	for (int i : rows)
		m_gridOrder.push_back(ItemKey(m_bots[i]));

	ImGui::BeginChild("##ghost_list", ImVec2(0, 0));
	if (rows.empty())
	{
		const std::string text = !query.empty() || m_listChar >= 0 ? L("No bot matches.")
			: !m_botsEverRead ? L("Reading your bots...") : L("No ghost bots yet. Press \"Create a ghost bot\" to make your first one.");
		const ImVec2 avail = ImGui::GetContentRegionAvail();
		const ImVec2 ts = ImGui::CalcTextSize(text.c_str());
		ImGui::SetCursorPos(ImVec2((avail.x - ts.x) * 0.5f, avail.y * 0.3f));
		ImGui::TextColored(Pal().textSoft, "%s", text.c_str());
	}
	const BotRuntime::Status rt0 = BotRuntime::GetStatus(0);
	const BotRuntime::Status rt1 = BotRuntime::GetStatus(1);
	const BotPipeline::Status ps = BotPipeline::GetStatus();
	const bool ranked = m_listSort != 0;
	ImGuiListClipper clipper;
	clipper.Begin((int)rows.size(), rh + ImGui::GetStyle().ItemSpacing.y);
	while (clipper.Step())
		for (int r = clipper.DisplayStart; r < clipper.DisplayEnd; ++r)
		{
			const int i = rows[r];
			const BotEntry& b = m_bots[i];
			ImGui::PushID(i);
			const ImVec2 at = ImGui::GetCursorScreenPos();
			const float w = full;
			ImDrawList* draw = ImGui::GetWindowDrawList();
			const std::string key = ItemKey(b);
			ImGui::SetNextItemAllowOverlap();
			if (ImGui::InvisibleButton("row", ImVec2(w, rh)))
				ClickItem(key);
			const ImGuiID rowId = ImGui::GetItemID();
			const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenOverlappedByItem);
			const bool selected = m_selected.count(key) != 0;
			if (ImGui::BeginDragDropSource())
			{
				if (!selected)
				{
					m_selected.clear();
					m_selected.insert(key);
					m_selAnchor = key;
				}
				ImGui::SetDragDropPayload(kDragItems, nullptr, 0);
				ImGui::Text("%s", m_selected.size() == 1 ? title(b).c_str() : FormatText(L("%d items").c_str(), (int)m_selected.size()).c_str());
				ImGui::EndDragDropSource();
			}
			if (hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Right))
				ImGui::OpenPopup("##botmenu");
			const bool isFirst = BotRuntime::Active(0) && rt0.steamId == b.steamId && rt0.character == b.character;
			const bool isSecond = BotRuntime::Active(1) && rt1.steamId == b.steamId && rt1.character == b.character;
			const bool loaded = isFirst || isSecond;
			const bool working = ps.active && ps.steamId == b.steamId && ps.character == b.character;

			// the card
			const ImVec2 az(at.x + w, at.y + rh);
			draw->AddRectFilled(at, az, Col(hovered ? Pal().rowHover : Pal().panel), 12.0f);
			if (selected)
				draw->AddRectFilled(at, az, Col(Pal().accent, 0.14f), 12.0f);
			draw->AddRect(at, az, Col(loaded ? Pal().good : hovered || selected ? Pal().accent : Pal().line, loaded || hovered || selected ? 1.0f : 0.7f),
				12.0f, 0, loaded || selected ? 2.0f : 1.0f);

			// the place in the order
			if (ranked)
			{
				LabUi::PushFontPx(ImGui::GetFontSize() * (r < 3 ? 1.25f : 1.0f));
				const std::string place = std::to_string(r + 1);
				const ImVec2 ts = ImGui::CalcTextSize(place.c_str());
				draw->AddText(ImVec2(at.x + pad + (c.rank - ts.x) * 0.5f, at.y + (rh - ts.y) * 0.5f), Col(r < 3 ? Pal().gold : Pal().textFaint), place.c_str());
				ImGui::PopFont();
			}

			// the bot as it looks, with its player
			const ImVec2 sa(at.x + pad + c.rank, at.y + 6), sz(sa.x + c.art, at.y + rh - 6);
			draw->AddRectFilledMultiColor(sa, sz, Col(Pal().field, 0.35f), Col(Pal().field, 0.35f), Col(Pal().accent, 0.18f), Col(Pal().accent, 0.18f));
			{
				std::string pkey;
				const char* colours = BotPaletteData(b, pkey);
				draw->PushClipRect(sa, sz, true);
				CharacterArt(draw, b.character, ImVec2(sa.x + 4, sa.y + 2), ImVec2(sz.x - 4, sz.y), colours, pkey);
				draw->PopClipRect();
			}
			const uint64_t player = BotData::RealSteam(b.steamId);
			if (player > 76561190000000000ull && !b.mixed)
			{
				const float av = Em() * 1.5f;
				const ImVec2 aa(sa.x + 4, sz.y - av - 4);
				draw->AddRectFilled(ImVec2(aa.x - 2, aa.y - 2), ImVec2(aa.x + av + 2, aa.y + av + 2), Col(Pal().panel), 5.0f);
				SteamAvatars::Draw(draw, player, aa, ImVec2(aa.x + av, aa.y + av));
			}

			// name, whose it is, where it is
			{
				const float x = at.x + xInfo, iw = c.info - Em();
				float y = at.y + rh * 0.5f - Em() * 1.55f;
				LabUi::PushFontPx(ImGui::GetFontSize() * 1.1f);
				draw->AddText(ImVec2(x, y), Col(Pal().text), Fit(title(b), iw).c_str());
				y += ImGui::GetFontSize() + 3;
				ImGui::PopFont();
				const std::string whose = BotData::IsList(b.steamId) ? L("From a replay search") : b.title.empty() ? CharName(b.character) : b.name + "'s " + CharName(b.character);
				draw->AddText(ImVec2(x, y), Col(Pal().textSoft), Fit(whose, iw).c_str());
				y += Em() + 4;
				float fx = x;
				if (loaded || working || !b.finished || b.outdated)
				{
					const std::string tag = loaded ? (isSecond ? L("Your side") : L("Loaded")) : working ? L("In progress") : !b.finished ? L("Unfinished") : L("Outdated");
					const ImVec4 tc = loaded ? Pal().good : working ? Pal().accentHover : Pal().gold;
					Tag(draw, ImVec2(fx, y - 1), tag, tc);
					LabUi::PushFontPx(ImGui::GetFontSize() * 0.78f);
					fx += ImGui::CalcTextSize(tag.c_str()).x + 22;
					ImGui::PopFont();
				}
				const float g = Em() * 0.9f;
				FolderGlyph(draw, ImVec2(fx, y + 1), ImVec2(fx + g * 1.2f, y + 1 + g), false);
				LabUi::PushFontPx(ImGui::GetFontSize() * 0.88f);
				draw->AddText(ImVec2(fx + g * 1.2f + 6, y), Col(Pal().textFaint), Fit(b.folderPath.empty() ? L("No folder") : b.folderPath, x + iw - fx - g * 1.2f - 6).c_str());
				ImGui::PopFont();
			}

			// against: the opponent's face, the count, a bar against the most in the list
			bool overAgainst = false;
			{
				int who = -1;
				const int n = against(b, &who);
				overAgainst = ImGui::IsMouseHoveringRect(ImVec2(at.x + xVs, at.y), ImVec2(at.x + xVs + c.vs, at.y + rh)) && hovered;
				if (overAgainst && !ImGui::IsPopupOpen("##botmenu"))
					ImGui::SetTooltip("%s", (who < 0 ? L("No replays against anyone yet.")
						: FormatText(L("%d of its %d replays are against %s (%d%%). The bar compares it with the bot in this list that has the most.").c_str(),
							n, b.replays, CharName(who).c_str(), b.replays ? (int)(100.0 * n / b.replays + 0.5) : 0)).c_str());
				const float x = at.x + xVs, fh = rh - 18;
				const ImVec2 fa(x, at.y + 9), fz(x + fh, at.y + 9 + fh);
				draw->AddRectFilled(fa, fz, Col(Pal().field, 0.8f), 8.0f);
				if (who >= 0)
				{
					draw->PushClipRect(fa, fz, true);
					CharacterArt(draw, who, ImVec2(fa.x - fh * 0.15f, fa.y + 2), ImVec2(fz.x + fh * 0.15f, fz.y + fh * 0.55f));
					draw->PopClipRect();
				}
				const float tx = fz.x + 10, bw = c.vs - fh - 10 - Em() * 1.2f;
				LabUi::PushFontPx(ImGui::GetFontSize() * 1.35f);
				const std::string num = Commas(n);
				draw->AddText(ImVec2(tx, fa.y - 2), Col(n ? Pal().text : Pal().textFaint), num.c_str());
				const float numW = ImGui::CalcTextSize(num.c_str()).x;
				const float numH = ImGui::GetFontSize();
				ImGui::PopFont();
				LabUi::PushFontPx(ImGui::GetFontSize() * 0.82f);
				const std::string side = m_listOpp >= 0 ? (b.replays ? FormatText(L("%d%% of its replays").c_str(), (int)(100.0 * n / b.replays + 0.5)) : std::string())
					: who >= 0 ? L("vs") + " " + CharName(who) : L("no replays");
				draw->AddText(ImVec2(tx + numW + 8, fa.y + numH - ImGui::GetFontSize() - 2), Col(Pal().textFaint), Fit(side, bw - numW - 8).c_str());
				ImGui::PopFont();
				const float by = fz.y - 7;
				draw->AddRectFilled(ImVec2(tx, by), ImVec2(tx + bw, by + 6), Col(Pal().barTrack), 3.0f);
				if (n > 0)
					draw->AddRectFilled(ImVec2(tx, by), ImVec2(tx + (std::max)(6.0f, bw * n / most), by + 6), Col(m_listSort == 1 ? Pal().accent : Pal().textSoft, m_listSort == 1 ? 1.0f : 0.6f), 3.0f);
			}

			// replays it learned from
			if (c.replays > 0)
			{
				LabUi::PushFontPx(ImGui::GetFontSize() * 1.2f);
				const std::string num = Commas(b.replays);
				draw->AddText(ImVec2(at.x + xReplays, at.y + rh * 0.5f - ImGui::GetFontSize() + 2), Col(Pal().text), num.c_str());
				ImGui::PopFont();
				LabUi::PushFontPx(ImGui::GetFontSize() * 0.82f);
				draw->AddText(ImVec2(at.x + xReplays, at.y + rh * 0.5f + 4), Col(Pal().textFaint), L("replays").c_str());
				ImGui::PopFont();
			}

			// the score, as on the tiles (click: the scorecard)
			if (b.score >= 0 || (b.finished && !working))
			{
				LabUi::PushFontPx(ImGui::GetFontSize() * 0.95f);
				const float badgeH = ImGui::GetFrameHeight() * 0.95f;
				ImGui::SetCursorScreenPos(ImVec2(at.x + xScore, at.y + (rh - badgeH) * 0.5f));
				if (ReplayAiScorecard::Badge("##score", b.score, badgeH))
					OpenScorecard(b);
				if (ImGui::IsItemHovered())
					ImGui::SetTooltip("%s", (b.score >= 0
						? L("How close it plays to the player, from a test in replays it never learned from. Click for the scorecard.")
						: L("No scorecard yet. Click for more.")).c_str());
				ImGui::PopFont();
			}

			// when it was made
			if (c.made > 0)
			{
				const std::string made = MadeDate(b.madeTime);
				draw->AddText(ImVec2(at.x + xMade, at.y + (rh - Em()) * 0.5f), Col(Pal().textSoft), made.c_str());
			}

			// Fight (or what it needs) and "..."
			{
				const float bh = ImGui::GetFrameHeight() * 1.1f;
				const float mw = c.act - bh - 6 - pad;
				ImGui::SetCursorScreenPos(ImVec2(at.x + xAct, at.y + (rh - bh) * 0.5f));
				DrawBotMainButton(i, ImVec2(mw, bh));
				ImGui::SameLine(0, 6);
				if (MoreButton("##more", bh))
					ImGui::OpenPopup("##botmenu");
				if (ImGui::IsItemHovered())
					ImGui::SetTooltip("%s", L("Scorecard, settings, train, add replays, move, export, delete").c_str());
			}

			ImGui::SetNextWindowBgAlpha(1.0f);
			if (ImGui::BeginPopup("##botmenu"))
			{
				ImGui::TextUnformatted(Fit(title(b), Em() * 16).c_str());
				ImGui::Separator();
				DrawBotMenuItems(i);
				ImGui::EndPopup();
			}
			// the bot, as its tile shows it, over the row itself (not its buttons or the "against" stat)
			if (hovered && !overAgainst && ImGui::GetHoveredID() == rowId && !ImGui::IsMouseDragging(ImGuiMouseButton_Left) && !ImGui::IsPopupOpen("##botmenu"))
			{
				const std::string whose = BotData::IsList(b.steamId) ? CharName(b.character) + "  -  " + L("from a replay search") : b.name + "'s " + CharName(b.character);
				DrawBotInfoTooltip(b, title(b), whose, Commas(b.replays) + " " + L("replays"));
			}
			ImGui::SetCursorScreenPos(at);
			ImGui::Dummy(ImVec2(w, rh));
			ImGui::PopID();
		}
	ImGui::Dummy(ImVec2(0, Em()));
	if (ImGui::IsWindowHovered() && !ImGui::IsAnyItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !ImGui::GetIO().KeyCtrl && !ImGui::GetIO().KeyShift)
		m_selected.clear();
	DrawEmptySpaceMenu();
	ImGui::EndChild();
}

void ReplayAiWindow::DrawGhostGrid()
{
	if (m_view == 1)
	{
		DrawGhostList();
		return;
	}
	// What this folder shows: its folders, then its bots. A search looks through every folder.
	const std::string query = Lower(m_search);
	std::vector<std::string> folders;
	if (query.empty())
		for (const std::string& f : m_folders)
			if (Parent(f) == m_currentFolder)
				folders.push_back(f);
	std::vector<int> shown;
	for (int i = 0; i < (int)m_bots.size(); ++i)
	{
		const BotEntry& b = m_bots[i];
		if (query.empty())
		{
			if (b.folderPath != m_currentFolder)
				continue;
		}
		else if (!BotMatchesSearch(b, query))
			continue;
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
	std::sort(folders.begin(), folders.end(), [](const std::string& a, const std::string& b) { return Lower(a) < Lower(b); });

	ImGui::BeginChild("##ghost_grid", ImVec2(0, 0));
	if (folders.empty() && shown.empty())
	{
		const std::string text = !query.empty() ? L("No bot matches the search.")
			: m_bots.empty() && !m_botsEverRead ? L("Reading your bots...")
			: m_bots.empty() ? L("No ghost bots yet. Press \"Create a ghost bot\" to make your first one.")
			: L("This folder is empty. Drag bots onto it, or use \"Move to\" on a bot.");
		const ImVec2 avail = ImGui::GetContentRegionAvail();
		const ImVec2 ts = ImGui::CalcTextSize(text.c_str());
		ImGui::SetCursorPos(ImVec2((avail.x - ts.x) * 0.5f, avail.y * 0.35f));
		ImGui::TextColored(Pal().textSoft, "%s", text.c_str());
	}
	const float gap = Em() * 0.8f;
	// Room for the scrollbar whether it shows or not: measured without it, the last column
	// went past the edge as soon as the list grew long enough to scroll.
	const float avail = ImGui::GetContentRegionAvail().x - 4 - (ImGui::GetScrollMaxY() > 0 ? 0.0f : ImGui::GetStyle().ScrollbarSize);
	const int columns = (std::max)(1, (int)((avail + gap) / (Em() * 13.5f + gap)));
	const float w = (avail - gap * (columns - 1)) / columns;
	const float h = w * 1.32f;
	int n = 0;
	auto place = [&]() {
		if (n % columns)
			ImGui::SameLine(0, gap);
		else if (n)
			ImGui::Dummy(ImVec2(0, gap - ImGui::GetStyle().ItemSpacing.y));
		++n;
	};
	// The selection belongs to the folder (or search) it was made in.
	const std::string where = m_currentFolder + "\n" + query;
	if (where != m_selFolder)
	{
		m_selFolder = where;
		m_selected.clear();
		m_selAnchor.clear();
	}
	m_gridOrder.clear();
	for (const std::string& f : folders)
		m_gridOrder.push_back("f:" + f);
	for (int i : shown)
		m_gridOrder.push_back(ItemKey(m_bots[i]));
	std::string open;
	for (const std::string& f : folders)
	{
		place();
		if (DrawFolderTile(f, w, h))
			open = f;
	}
	for (int i : shown)
	{
		place();
		DrawBotTile(i, w, h);
	}
	ImGui::Dummy(ImVec2(0, gap));
	// a click on empty space clears the selection
	if (ImGui::IsWindowHovered() && !ImGui::IsAnyItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !ImGui::GetIO().KeyCtrl && !ImGui::GetIO().KeyShift)
		m_selected.clear();
	DrawEmptySpaceMenu();
	ImGui::EndChild();
	if (!open.empty())
		m_currentFolder = open;
}

bool ReplayAiWindow::DrawFolderTile(const std::string& path, float w, float h)
{
	ImGui::PushID(path.c_str());
	const ImVec2 at = ImGui::GetCursorScreenPos();
	const std::string key = "f:" + path;
	const bool pressed = ImGui::InvisibleButton("folder", ImVec2(w, h));
	const bool hovered = ImGui::IsItemHovered();
	const bool selected = m_selected.count(key) != 0;
	// A plain click opens it; Ctrl or Shift selects it, as in a file explorer.
	bool clicked = false;
	if (pressed)
	{
		if (ImGui::GetIO().KeyCtrl || ImGui::GetIO().KeyShift)
			ClickItem(key);
		else
			clicked = true;
	}
	if (ImGui::BeginDragDropSource())
	{
		if (!selected)
		{
			m_selected.clear();
			m_selected.insert(key);
			m_selAnchor = key;
		}
		ImGui::SetDragDropPayload(kDragItems, nullptr, 0);
		ImGui::Text("%s", m_selected.size() == 1 ? Leaf(path).c_str() : FormatText(L("%d items").c_str(), (int)m_selected.size()).c_str());
		ImGui::TextColored(Pal().textFaint, "%s", L("Drop on a folder to move it").c_str());
		ImGui::EndDragDropSource();
	}
	bool dropHere = false;
	if (!selected && ImGui::BeginDragDropTarget())
	{
		dropHere = true;
		if (ImGui::AcceptDragDropPayload(kDragItems))
			MoveSelectionTo(path);
		ImGui::EndDragDropTarget();
	}
	if (hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Right))
		ImGui::OpenPopup("##foldermenu");
	// what is inside: bots in it and below it
	int count = 0;
	std::vector<const BotEntry*> faces;
	for (const BotEntry& b : m_bots)
		if (Within(b.folderPath, path))
		{
			++count;
			if (faces.size() < 4)
				faces.push_back(&b);
		}
	ImDrawList* draw = ImGui::GetWindowDrawList();
	draw->AddRectFilled(at, ImVec2(at.x + w, at.y + h), Col(hovered || dropHere ? Pal().rowHover : Pal().panel), 14.0f);
	if (selected)
		draw->AddRectFilled(at, ImVec2(at.x + w, at.y + h), Col(Pal().accent, 0.14f), 14.0f);
	draw->AddRect(at, ImVec2(at.x + w, at.y + h), Col(dropHere || selected ? Pal().accent : Pal().line), 14.0f, 0, dropHere || selected ? 2.0f : 1.0f);
	const float art = w * 0.62f;
	const ImVec2 fa(at.x + (w - art) * 0.5f, at.y + h * 0.12f), fz(fa.x + art, fa.y + art * 0.78f);
	FolderGlyph(draw, fa, fz, hovered || dropHere);
	// up to four of its bots' faces on the folder, spread over its width and kept inside it (a fourth
	// face used to stick out past the folder's right edge)
	const float face = art * 0.3f, left = fa.x + art * 0.08f, right = fz.x - art * 0.08f;
	const float step = faces.size() > 1 ? (std::min)(face * 0.8f, (right - left - face) / (faces.size() - 1)) : 0.0f;
	draw->PushClipRect(fa, fz, true);
	for (size_t k = 0; k < faces.size(); ++k)
	{
		const ImVec2 fp(left + k * step, fz.y - face - art * 0.06f);
		// in that bot's own colours, as on its card
		std::string key;
		const char* colours = BotPaletteData(*faces[k], key);
		CharacterArt(draw, faces[k]->character, fp, ImVec2(fp.x + face, fp.y + face), colours, key);
	}
	draw->PopClipRect();
	const float tx = at.x + 14, ty = at.y + h * 0.12f + art * 0.78f + Em() * 0.9f;
	LabUi::PushFontPx(ImGui::GetFontSize() * 1.1f);
	draw->AddText(ImVec2(tx, ty), Col(Pal().text), Fit(Leaf(path), w - 28).c_str());
	ImGui::PopFont();
	const std::string sub = count == 1 ? L("1 bot") : FormatText(L("%d bots").c_str(), count);
	draw->AddText(ImVec2(tx, ty + Em() * 1.4f), Col(Pal().textFaint), sub.c_str());
	if (hovered)
	{
		ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
		ImGui::SetTooltip("%s\n%s", path.c_str(), L("Click to open, Ctrl or Shift+click to select. Right-click to rename or delete. Drag onto a folder to move it.").c_str());
	}
	ImGui::SetNextWindowBgAlpha(1.0f);
	if (ImGui::BeginPopup("##foldermenu"))
	{
		if (ImGui::MenuItem(L("Open").c_str()))
			m_currentFolder = path;
		if (ImGui::MenuItem(L("Rename...").c_str()))
		{
			m_renameFolder = path;
			strncpy_s(m_folderName, Leaf(path).c_str(), _TRUNCATE);
			m_openFolderName = true;
		}
		if (ImGui::MenuItem(L("Delete folder...").c_str()))
		{
			m_deleteFolder = path;
			m_openDeleteFolder = true;
		}
		ImGui::EndPopup();
	}
	ImGui::PopID();
	return clicked;
}

void ReplayAiWindow::DrawMoveMenu(const BotEntry& b)
{
	// A bot that is part of a bigger selection moves the whole selection.
	const bool many = m_selected.size() > 1 && m_selected.count(ItemKey(b));
	auto MoveBot = [&](const BotEntry& bot, const std::string& folder) {
		if (many)
			MoveSelectionTo(folder);
		else
			this->MoveBot(bot, folder);
	};
	if (!ImGui::BeginMenu((many ? FormatText(L("Move %d items to").c_str(), (int)m_selected.size()) : L("Move to")).c_str()))
		return;
	if (ImGui::MenuItem(L("All bots (top level)").c_str(), nullptr, b.folderPath.empty()))
		MoveBot(b, std::string());
	if (!m_folders.empty())
		ImGui::Separator();
	for (const std::string& f : m_folders)
	{
		// indented by depth
		const int depth = (int)std::count(f.begin(), f.end(), '/');
		if (ImGui::MenuItem((std::string(depth * 3, ' ') + Leaf(f)).c_str(), nullptr, b.folderPath == f))
			MoveBot(b, f);
	}
	ImGui::Separator();
	if (ImGui::MenuItem(L("New folder here...").c_str()))
	{
		m_renameFolder.clear();
		m_folderName[0] = 0;
		m_openFolderName = true;
	}
	ImGui::EndMenu();
}

// The bot's main button, on its tile and its list row: Fight, Fight against loaded, Stop, or
// Finish it / the step it is on.
void ReplayAiWindow::DrawBotMainButton(int i, ImVec2 size)
{
	const BotEntry& b = m_bots[i];
	const BotRuntime::Status rt0 = BotRuntime::GetStatus(0);
	const BotRuntime::Status rt1 = BotRuntime::GetStatus(1);
	const bool isFirst = BotRuntime::Active(0) && rt0.steamId == b.steamId && rt0.character == b.character;
	const bool isSecond = BotRuntime::Active(1) && rt1.steamId == b.steamId && rt1.character == b.character;
	const BotPipeline::Status ps = BotPipeline::GetStatus();
	const bool working = ps.active && ps.steamId == b.steamId && ps.character == b.character;
	const float mainW = size.x, bh = size.y;
	if (working || !b.finished)
	{
		// Not finished: it cannot fight until it is recorded, trained, tested and scored.
		static const char* const kSteps[] = { "", "Recording...", "Training...", "Preparing its test...", "Testing...", "Scoring...", "Final training...", "" };
		const std::string label = working ? L(kSteps[ps.step]) : L("Finish it");
		// While it works, the button brings back the job's window: "Hide" on it had no way
		// back until the step changed (crippov 2026-12-21).
		if (PrimaryButton(label, ImVec2(mainW, bh), working ? Pal().field : ImVec4(0.80f, 0.55f, 0.12f, 1)))
		{
			if (working)
				m_jobHiddenFor = 0;
			else
			{
				std::string why;
				if (!BotPipeline::Finish(b.steamId, b.character, why))
					m_dataNotice = why;
			}
		}
		if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
			ImGui::SetTooltip("%s", working ? (ps.message + "\n" + L("Click to show its progress window.")).c_str()
				: (L("Every bot is recorded, trained, tested and scored before it can fight. This one:") + " " + b.missing + ".\n" +
					L("Finishing it trains and tests it: a few minutes of training, and about 5 minutes of testing in the replay theater from the main menu.")).c_str());
	}
	else if (isFirst || isSecond)
	{
		if (PrimaryButton(L("Stop"), ImVec2(mainW, bh), Pal().bad))
		{
			if (isFirst) BotRuntime::Stop();
			else BotRuntime::StopBot(1);
		}
	}
	else if (BotRuntime::Active(0))
	{
		if (PrimaryButton(L("Fight against loaded"), ImVec2(mainW, bh), Pal().accent))
			BotRuntime::Use(b.steamId, b.character, 0, 0, false, 1);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("%s %s", L("Bot against bot: this one plays your character against").c_str(), rt0.botName.c_str());
	}
	else if (PrimaryButton(L("Fight"), ImVec2(mainW, bh), ImVec4(0.20f, 0.62f, 0.38f, 1)))
		BotRuntime::Use(b.steamId, b.character);
}

// The whole bot, on hover (its tile and its row in the list): the full name (long ones are cut),
// who made it, what it is, its replays and version.
void ReplayAiWindow::DrawBotInfoTooltip(const BotEntry& b, const std::string& title, const std::string& whose, const std::string& replays)
{
	ImGui::BeginTooltip();
	ImGui::PushTextWrapPos(Em() * 22);
	ImGui::TextUnformatted(FormatText(L("Name: %s").c_str(), title.c_str()).c_str());
	if (title != whose)
		ImGui::TextColored(Pal().textSoft, "%s", whose.c_str());
	if (!b.creator.empty())
		ImGui::TextUnformatted(FormatText(L("Creator: %s").c_str(), b.creator.c_str()).c_str());
	if (!b.description.empty())
		ImGui::TextUnformatted(FormatText(L("Description: %s").c_str(), b.description.c_str()).c_str());
	ImGui::TextColored(Pal().textSoft, "%s", replays.c_str());
	ImGui::TextColored(b.outdated ? Pal().gold : Pal().textSoft, "%s", BotVersionText(b).c_str());
	if (b.outdated)
		ImGui::TextColored(Pal().textSoft, "%s", L("Outdated: \"Retrain and rescore\" records it again and trains it with what this version of the mod sees.").c_str());
	ImGui::Dummy(ImVec2(0, 2));
	ImGui::TextColored(Pal().textFaint, "%s", L("Right-click for more. Drag onto a folder to move it.").c_str());
	ImGui::PopTextWrapPos();
	ImGui::EndTooltip();
}

void ReplayAiWindow::DrawBotTile(int i, float w, float h)
{
	const BotEntry& b = m_bots[i];
	ImGui::PushID(i);
	const BotRuntime::Status rt0 = BotRuntime::GetStatus(0);
	const BotRuntime::Status rt1 = BotRuntime::GetStatus(1);
	const bool isFirst = BotRuntime::Active(0) && rt0.steamId == b.steamId && rt0.character == b.character;
	const bool isSecond = BotRuntime::Active(1) && rt1.steamId == b.steamId && rt1.character == b.character;
	const ImVec2 at = ImGui::GetCursorScreenPos();
	ImDrawList* draw = ImGui::GetWindowDrawList();

	// The card itself: a button under everything (right-click menu, drag to a folder).
	ImGui::SetNextItemAllowOverlap();
	const std::string key = ItemKey(b);
	if (ImGui::InvisibleButton("tile", ImVec2(w, h)))
		ClickItem(key);
	const ImGuiID tileId = ImGui::GetItemID();
	const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenOverlappedByItem);
	const bool selected = m_selected.count(key) != 0;
	if (ImGui::BeginDragDropSource())
	{
		if (!selected)
		{
			m_selected.clear();
			m_selected.insert(key);
			m_selAnchor = key;
		}
		ImGui::SetDragDropPayload(kDragItems, nullptr, 0);
		ImGui::Text("%s", m_selected.size() == 1 ? (b.title.empty() ? b.name + "'s " + CharName(b.character) : b.title).c_str()
			: FormatText(L("%d items").c_str(), (int)m_selected.size()).c_str());
		ImGui::TextColored(Pal().textFaint, "%s", L("Drop on a folder to move it").c_str());
		ImGui::EndDragDropSource();
	}
	if (hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Right))
		ImGui::OpenPopup("##botmenu");
	const bool loaded = isFirst || isSecond;
	draw->AddRectFilled(at, ImVec2(at.x + w, at.y + h), Col(hovered ? Pal().rowHover : Pal().panel), 14.0f);
	if (selected)
		draw->AddRectFilled(at, ImVec2(at.x + w, at.y + h), Col(Pal().accent, 0.14f), 14.0f);
	draw->AddRect(at, ImVec2(at.x + w, at.y + h), Col(loaded ? Pal().good : hovered || selected ? Pal().accent : Pal().line, loaded || hovered || selected ? 1.0f : 0.8f),
		14.0f, 0, loaded || selected ? 2.0f : 1.0f);

	// Art: the character on a soft stage.
	const float pad = 10;
	const ImVec2 sa(at.x + pad, at.y + pad), sz(at.x + w - pad, at.y + w * 0.78f);
	draw->AddRectFilledMultiColor(sa, sz, Col(Pal().field, 0.35f), Col(Pal().field, 0.35f), Col(Pal().accent, 0.16f), Col(Pal().accent, 0.16f));
	{
		std::string key;
		const char* colours = BotPaletteData(b, key);
		CharacterArt(draw, b.character, ImVec2(sa.x + 6, sa.y + 6), ImVec2(sz.x - 6, sz.y - 2), colours, key);
	}
	// the player's picture, bottom-left of the art
	const uint64_t player = BotData::RealSteam(b.steamId);
	if (player > 76561190000000000ull && !b.mixed)
	{
		const float av = Em() * 2.1f;
		const ImVec2 aa(sa.x + 8, sz.y - av - 8);
		draw->AddRectFilled(ImVec2(aa.x - 2, aa.y - 2), ImVec2(aa.x + av + 2, aa.y + av + 2), Col(Pal().panel), 6.0f);
		SteamAvatars::Draw(draw, player, aa, ImVec2(aa.x + av, aa.y + av));
	}
	// tags: top-left status, top-right score
	const BotPipeline::Status ps = BotPipeline::GetStatus();
	const bool working = ps.active && ps.steamId == b.steamId && ps.character == b.character;
	if (isFirst || isSecond)
		Tag(draw, ImVec2(sa.x + 8, sa.y + 8), isSecond ? L("Your side") : L("Loaded"), Pal().good);
	else if (working)
		Tag(draw, ImVec2(sa.x + 8, sa.y + 8), L("In progress"), Pal().accentHover);
	else if (!b.finished)
		Tag(draw, ImVec2(sa.x + 8, sa.y + 8), L("Unfinished"), Pal().gold);
	else if (b.outdated)
		Tag(draw, ImVec2(sa.x + 8, sa.y + 8), L("Outdated"), Pal().gold);
	// (an unfinished or working bot has no score yet: its tag says so, no "Not tested" beside it)
	if (b.score >= 0 || (b.finished && !working))
	{
		LabUi::PushFontPx(ImGui::GetFontSize() * 0.95f);
		const float badgeH = ImGui::GetFrameHeight() * 0.9f;
		char badgeText[32];
		if (b.score >= 0) _snprintf_s(badgeText, _TRUNCATE, "%.0f%%", b.score);
		else strcpy_s(badgeText, L("Not tested").c_str());
		const float badgeW = ImGui::CalcTextSize(badgeText).x + badgeH;
		ImGui::SetCursorScreenPos(ImVec2(sz.x - badgeW - 8, sa.y + 8));
		if (ReplayAiScorecard::Badge("##score", b.score, badgeH))
			OpenScorecard(b);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("%s", (b.score >= 0
				? L("How close it plays to the player, from a test in replays it never learned from. Click for the scorecard.")
				: L("No scorecard yet. Click for more.")).c_str());
		ImGui::PopFont();
	}

	// Name and what it is.
	const bool fromSearch = BotData::IsList(b.steamId);
	const std::string whose = fromSearch ? CharName(b.character) + "  -  " + L("from a replay search") : b.name + "'s " + CharName(b.character);
	const std::string title = b.title.empty() ? whose : b.title;
	float ty = sz.y + 10;
	LabUi::PushFontPx(ImGui::GetFontSize() * 1.08f);
	draw->AddText(ImVec2(at.x + 14, ty), Col(Pal().text), Fit(title, w - 28).c_str());
	ty += ImGui::GetFontSize() + 4;
	ImGui::PopFont();
	// Two quiet lines: whose bot it is (or the folder, in a search), and how much it learned from.
	const std::string line1 = m_search[0] && !b.folderPath.empty() ? b.folderPath
		: fromSearch ? L("From a replay search") : b.title.empty() ? CharName(b.character) : whose;
	const std::string line2 = Commas(b.replays) + " " + L("replays");
	draw->AddText(ImVec2(at.x + 14, ty), Col(Pal().textSoft), Fit(line1, w - 28).c_str());
	draw->AddText(ImVec2(at.x + 14, ty + Em() + 2), Col(Pal().textFaint), Fit(line2, w - 28).c_str());
	// The whole card, as the palettes show theirs: the full name (long ones are cut on the
	// card), who made it and what it is. Not over its buttons, which have their own.
	const bool showInfo = hovered && ImGui::GetHoveredID() == tileId && !ImGui::IsMouseDragging(ImGuiMouseButton_Left);
	const std::string infoTitle = title, infoWhose = whose, infoReplays = line2;


	// Fight (or Stop) and "..." at the bottom.
	const float bh = ImGui::GetFrameHeight() * 1.1f;
	const float bottom = at.y + h - bh - 10;
	const float more = bh;
	ImGui::SetCursorScreenPos(ImVec2(at.x + 10, bottom));
	const float mainW = w - 20 - more - 6;
	DrawBotMainButton(i, ImVec2(mainW, bh));
	ImGui::SameLine(0, 6);
	if (MoreButton("##more", more))
		ImGui::OpenPopup("##botmenu");
	if (ImGui::IsItemHovered())
		ImGui::SetTooltip("%s", L("Scorecard, settings, train, add replays, move, export, delete").c_str());

	ImGui::SetNextWindowBgAlpha(1.0f);
	if (ImGui::BeginPopup("##botmenu"))
	{
		ImGui::TextUnformatted(Fit(title, Em() * 16).c_str());
		ImGui::Separator();
		DrawBotMenuItems(i);
		ImGui::EndPopup();
	}
	if (showInfo && !ImGui::IsPopupOpen("##botmenu"))
		DrawBotInfoTooltip(b, infoTitle, infoWhose, infoReplays);
	ImGui::SetCursorScreenPos(at);
	ImGui::Dummy(ImVec2(w, h));
	ImGui::PopID();
}

void ReplayAiWindow::DrawFolderModals()
{
	auto modal = [](const char* id, float width) {
		const ImVec2 display = ImGui::GetIO().DisplaySize;
		const float em = LabUi::Em();
		ImGui::SetNextWindowSize(ImVec2(width, 0), ImGuiCond_Always);
		ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
		ImGui::SetNextWindowBgAlpha(1.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f * em, 14.0f * em));
		ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 10.0f * em);
		ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);
		const bool open = ImGui::BeginPopupModal(id, nullptr, ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoTitleBar);
		ImGui::PopStyleVar(3);
		return open;
	};
	if (m_openFolderName)
	{
		ImGui::OpenPopup("##ghost_folder_name");
		m_openFolderName = false;
	}
	if (modal("##ghost_folder_name", Em() * 24))
	{
		const bool renaming = !m_renameFolder.empty();
		DialogTitle(renaming ? LabUi::Icon_Edit : LabUi::Icon_Plus, renaming ? L("Rename folder") : L("New folder"), Pal().accent);
		if (!renaming)
			ImGui::TextColored(Pal().textFaint, "%s", (m_currentFolder.empty() ? L("In: All bots") : L("In:") + " " + m_currentFolder).c_str());
		if (ImGui::IsWindowAppearing())
			ImGui::SetKeyboardFocusHere();
		ImGui::SetNextItemWidth(-FLT_MIN);
		const bool enter = ImGui::InputTextWithHint("##name", L("Folder name").c_str(), m_folderName, sizeof(m_folderName), ImGuiInputTextFlags_EnterReturnsTrue);
		std::string name = m_folderName;
		for (char& c : name)
			if (c == '/' || c == '\\')
				c = '-';
		while (!name.empty() && name.back() == ' ') name.pop_back();
		while (!name.empty() && name.front() == ' ') name.erase(name.begin());
		const std::string target = renaming ? (Parent(m_renameFolder).empty() ? name : Parent(m_renameFolder) + "/" + name)
			: (m_currentFolder.empty() ? name : m_currentFolder + "/" + name);
		const bool taken = std::find(m_folders.begin(), m_folders.end(), target) != m_folders.end() && target != m_renameFolder;
		if (taken)
			ImGui::TextColored(Pal().bad, "%s", L("There is already a folder with that name here.").c_str());
		ImGui::Dummy(ImVec2(0, 4));
		const std::string go = renaming ? L("Rename") : L("Create");
		ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - ButtonWidth(L("Cancel")) - ButtonWidth(go) - 6.0f * LabUi::Em());
		if (LabUi::Button(L("Cancel").c_str()) || ImGui::IsKeyPressed(ImGuiKey_Escape))
			ImGui::CloseCurrentPopup();
		ImGui::SameLine(0, 6.0f * LabUi::Em());
		const bool can = !name.empty() && !taken;
		if (LabUi::Button(go.c_str(), true, !can) || (enter && can))
		{
			if (renaming)
				MoveFolder(m_renameFolder, target);
			else
				m_folders.push_back(target);
			std::sort(m_folders.begin(), m_folders.end());
			m_folders.erase(std::unique(m_folders.begin(), m_folders.end()), m_folders.end());
			SaveFolders();
			ImGui::CloseCurrentPopup();
		}
		ImGui::EndPopup();
	}

	if (m_openDeleteFolder)
	{
		ImGui::OpenPopup("##ghost_folder_delete");
		m_openDeleteFolder = false;
	}
	if (modal("##ghost_folder_delete", Em() * 26))
	{
		int count = 0;
		for (const BotEntry& b : m_bots)
			if (Within(b.folderPath, m_deleteFolder))
				++count;
		DialogTitle(LabUi::Icon_Trash, FormatText(L("Delete the folder \"%s\"?").c_str(), Leaf(m_deleteFolder).c_str()), Pal().bad);
		ImGui::PushTextWrapPos(0);
		ImGui::TextColored(Pal().textSoft, "%s", (count ? FormatText(L("Its %d bots are kept: they move to the folder above it.").c_str(), count)
			: L("It is empty.")).c_str());
		ImGui::PopTextWrapPos();
		ImGui::Dummy(ImVec2(0, 4));
		ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - ButtonWidth(L("Cancel")) - ButtonWidth(L("Delete")) - 6.0f * LabUi::Em());
		if (LabUi::Button(L("Cancel").c_str()) || ImGui::IsKeyPressed(ImGuiKey_Escape))
			ImGui::CloseCurrentPopup();
		ImGui::SameLine(0, 6.0f * LabUi::Em());
		if (PrimaryButton(L("Delete"), ImVec2(ButtonWidth(L("Delete")), 0), Pal().bad))
		{
			const std::string up = Parent(m_deleteFolder);
			for (const BotEntry& b : std::vector<BotEntry>(m_bots))
				if (Within(b.folderPath, m_deleteFolder))
					MoveBot(b, up);
			m_folders.erase(std::remove_if(m_folders.begin(), m_folders.end(), [&](const std::string& f) { return Within(f, m_deleteFolder); }), m_folders.end());
			if (Within(m_currentFolder, m_deleteFolder))
				m_currentFolder = up;
			SaveFolders();
			ImGui::CloseCurrentPopup();
		}
		ImGui::EndPopup();
	}
}

// ---- training data (drawn by the replay browser) -------------------------------------------------

std::string ReplayAiWindow::DataTitle() const
{
	if (const BotEntry* b = Find(m_dataBot))
		return b->title.empty() ? (BotData::IsList(b->steamId) ? CharName(b->character) : b->name + "'s " + CharName(b->character)) : b->title;
	return std::string();
}

int ReplayAiWindow::DataReplays() const
{
	const BotEntry* b = Find(m_dataBot);
	return b ? b->replays : 0;
}

void ReplayAiWindow::TrainBot(uint64_t steamId, int character)
{
	if (const BotEntry* b = Find({ steamId, character }))
		StartTraining(*b);
}

bool ReplayAiWindow::DataTrained() const
{
	const BotEntry* b = Find(m_dataBot);
	return b && b->trained;
}

namespace
{
	std::string Dur(double seconds)
	{
		seconds = (std::max)(0.0, seconds);
		char buf[64];
		if (seconds < 60)
			sprintf_s(buf, L("%d s").c_str(), (int)(seconds + 0.5));
		else if (seconds < 3600)
			sprintf_s(buf, L("%d min").c_str(), (int)(seconds / 60 + 0.5));
		else
			sprintf_s(buf, L("%d h %02d min").c_str(), (int)(seconds / 3600), (int)((int)seconds % 3600 / 60));
		return buf;
	}

	// Watching speed at a glance: time since the build started, and the average time per replay
	// over every copy together (what a change to the recording speed moves).
	std::string Pace(double elapsedSeconds, double secondsPerReplay)
	{
		const int e = (int)(std::max)(0.0, elapsedSeconds);
		char buf[96];
		if (secondsPerReplay > 0)
			sprintf_s(buf, "%d:%02d %s   %.2f s %s (%.0f %s)", e / 60, e % 60, L("elapsed").c_str(), secondsPerReplay,
				L("per replay").c_str(), 60.0 / secondsPerReplay, L("per minute").c_str());
		else
			sprintf_s(buf, "%d:%02d %s", e / 60, e % 60, L("elapsed").c_str());
		return buf;
	}

	// The steps of making a bot as the user sees them: names and what each one does.
	struct JobStep { BotPipeline::Step step; const char* name; const char* tip; };
	const JobStep kJobSteps[] = {
		{ BotPipeline::Step_Record, "Watch their replays",
			"The game plays each of their replays at high speed, with hidden copies of the game helping, and writes down every situation and what the player pressed in it. The replays are downloaded as they are needed." },
		{ BotPipeline::Step_TrainTest, "Practice training",
			"Trains a first version of the bot's brain on four of every five replays. The fifth replay stays unseen, so the exam can check the bot on matches it never learned from." },
		{ BotPipeline::Step_Routes, "Combo routes",
			"Plays the combo moments of the unseen replays again, trying every route the player had there from the same spot, and learns which routes work from where. The bot uses it to pick its combos." },
		{ BotPipeline::Step_Edges, "Combo edges",
			"Plays hits of the player's combos again from the same spot with the distance, the timing and the opponent's height pushed until the rest of the combo stops working. The bot uses it to know which combos still work from where it is." },
		{ BotPipeline::Step_Plan, "Pick the exam moments",
			"Chooses the moments of the unseen replays the bot is examined on: neutral, combos, pressure, blocking, wake-up, finishing a round and more." },
		{ BotPipeline::Step_Test, "Exam",
			"The game plays the unseen replays; at each exam moment the practice bot takes over the player's side for a few seconds, and what it does is compared with what the player really did." },
		{ BotPipeline::Step_Score, "Scorecard",
			"Turns the exam into the scorecard: how close the bot plays to the player, line by line." },
		{ BotPipeline::Step_TrainFull, "Final training",
			"Trains the brain the bot fights with, on every replay. The bot is ready when this ends." },
	};

	// A check mark, a dot or a ring: done, now, to do.
	void StepMark(ImDrawList* draw, ImVec2 c, float r, int state)
	{
		if (state == 0)
		{
			draw->AddCircleFilled(c, r, Col(Pal().good));
			draw->AddLine(ImVec2(c.x - r * 0.45f, c.y), ImVec2(c.x - r * 0.1f, c.y + r * 0.38f), IM_COL32(255, 255, 255, 255), 2.0f);
			draw->AddLine(ImVec2(c.x - r * 0.1f, c.y + r * 0.38f), ImVec2(c.x + r * 0.5f, c.y - r * 0.4f), IM_COL32(255, 255, 255, 255), 2.0f);
		}
		else if (state == 1)
		{
			draw->AddCircle(c, r, Col(Pal().accent), 0, 2.0f);
			const float t = (float)ImGui::GetTime() * 4.0f;
			draw->PathArcTo(c, r, t, t + 2.2f, 16);
			draw->PathStroke(Col(Pal().accentHover), 0, 3.0f);
		}
		else
			draw->AddCircle(c, r, Col(Pal().textFaint, 0.7f), 0, 1.5f);
	}

	void Bar(float fraction, float height, const ImVec4& colour, const std::string& text)
	{
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ImVec2 a = ImGui::GetCursorScreenPos();
		const float w = ImGui::GetContentRegionAvail().x;
		fraction = (std::min)(1.0f, (std::max)(0.0f, fraction));
		draw->AddRectFilled(a, ImVec2(a.x + w, a.y + height), Col(Pal().barTrack), height * 0.5f);
		if (fraction > 0)
			draw->AddRectFilled(a, ImVec2(a.x + (std::max)(height, w * fraction), a.y + height), Col(colour), height * 0.5f);
		if (!text.empty())
		{
			const ImVec2 ts = ImGui::CalcTextSize(text.c_str());
			draw->AddText(ImVec2(a.x + (w - ts.x) * 0.5f, a.y + (height - ts.y) * 0.5f), IM_COL32(255, 255, 255, 235), text.c_str());
		}
		ImGui::Dummy(ImVec2(w, height));
	}
}

// One card for making a bot from start to end (BotBuilder records, then BotPipeline trains,
// examines and scores it): which bot, every step with what it does, what each took or will
// take, a bar for the step and one for the whole job, Stop. floating: the small window over
// the game (Hide and Close there); else on the Ghost Bots page.
namespace
{
	// A bot's replay count now, from its bot.ini (read again every 2 s): the list entry the job
	// card has was read when the bot first appeared and said "1 replays" for the whole job
	// (2026-11-22). bot.ini is rewritten after every replay.
	int LiveReplays(const std::wstring& botFolder, int fallback)
	{
		static std::wstring folder;
		static int count = 0;
		static ULONGLONG readMs = 0;
		if (folder != botFolder || GetTickCount64() - readMs > 2000)
		{
			folder = botFolder;
			readMs = GetTickCount64();
			count = (int)GetPrivateProfileIntW(L"Bot", L"Replays", fallback, (botFolder + L"\\bot.ini").c_str());
		}
		return count;
	}
}

void ReplayAiWindow::DrawJobCard(bool floating)
{
	BotPipeline::Status live = BotPipeline::GetStatus();
	if (m_devBuildWindow && !live.active && !m_bots.empty())
	{
		// Test command rs.build: a made-up job (training the first bot) for screenshots.
		const unsigned long long now = GetTickCount64();
		live.active = true;
		live.steamId = m_bots[0].steamId;
		live.character = m_bots[0].character;
		live.step = BotPipeline::Step_TrainTest;
		live.firstStep = BotPipeline::Step_Record;
		live.startedMs = now - 9 * 60 * 1000;
		live.stepStartedMs = now - 2 * 60 * 1000;
		live.stepSeconds[BotPipeline::Step_Record] = 7 * 60;
	}
	const BotPipeline::Status last = BotPipeline::GetLast();
	const bool active = live.active;
	const BotPipeline::Status& ps = active ? live : last;
	const BotBuilder::Status bs = BotBuilder::GetStatus();
	const BotTrainer::Status ts = BotTrainer::GetStatus();
	if (!active && BotBuilder::Busy())
	{
		// The game is playing replays outside a bot's steps (a test started by hand): what it
		// plays and how far it is.
		LabUi::PushFontPx(ImGui::GetFontSize() * 1.15f);
		ImGui::TextUnformatted((bs.request.playerName == "evaluation" ? L("Testing a bot") : L("Recording replays")).c_str());
		ImGui::PopFont();
		const std::string count = FormatText(L("%d of %d replays").c_str(), (std::min)(bs.recorded, bs.request.replayCount), bs.request.replayCount);
		Bar(bs.progress, Em() * 1.1f, Pal().accent, count);
		ImGui::TextColored(Pal().textSoft, "%s", (bs.message + "   " + FormatText(L("About %s left").c_str(), Dur(bs.etaSeconds).c_str())).c_str());
		ImGui::TextColored(Pal().textSoft, "%s", Pace(bs.elapsedSeconds, bs.recorded + bs.skipped > 0 ? bs.secondsPerReplay : 0).c_str());
		if (ImGui::Button(L("Stop").c_str()))
			BotBuilder::Cancel();
		return;
	}
	if (!active && !ps.startedMs)
		return;
	const uint64_t steam = active ? ps.steamId : ps.errorSteam ? ps.errorSteam : ps.steamId;
	const int character = active ? ps.character : ps.errorSteam ? ps.errorCharacter : ps.character;
	ApplyScannedBots();
	const BotEntry* b = Find({ steam, character });
	// The job's window shows with the database closed (no page refreshing the bots): a bot made
	// moments ago is read here, so its card has its own name and colours.
	if (!b && GetTickCount64() - m_botsReadMs > 3000)
	{
		ReadBots();
		b = Find({ steam, character });
	}
	const bool failed = !active && !ps.finished;

	if (!floating)
	{
		ImGui::PushStyleColor(ImGuiCol_ChildBg, Pal().panel);
		ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 12.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18, 14));
		ImGui::BeginChild("##job", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_Borders);
		ImGui::PopStyleVar(2);
		ImGui::PopStyleColor();
	}
	ImDrawList* draw = ImGui::GetWindowDrawList();

	// The bot, big, on the left (in its colours), as tall as the card; everything else on the right.
	const float artH = (std::max)(Em() * 14.0f, m_jobCardHeight), artW = artH * 0.6f;
	{
		const ImVec2 p = ImGui::GetCursorScreenPos();
		draw->AddRectFilledMultiColor(p, ImVec2(p.x + artW, p.y + artH), Col(Pal().field, 0.35f), Col(Pal().field, 0.35f), Col(Pal().accent, 0.16f), Col(Pal().accent, 0.16f));
		// the sprite itself, not its frame's empty margins, as tall as the card
		std::string key;
		const char* colours = b ? BotPaletteData(*b, key) : nullptr;
		DrawArt(draw, character, ImVec2(p.x + 10, p.y + 10), ImVec2(p.x + artW - 10, p.y + artH - 8), colours, key);
		ImGui::Dummy(ImVec2(artW, 1));
		ImGui::SameLine(0, 18);
	}
	ImGui::BeginGroup();
	{
		ImGui::BeginGroup();
		// The bot's own name (its title, else whose it is): never the build's internal one
		// ("evaluation" while it takes its exam).
		const std::string player = b ? b->name : !ps.playerName.empty() ? ps.playerName : bs.request.playerName != "evaluation" ? bs.request.playerName : std::string("?");
		const std::string title = b && !b->title.empty() ? b->title : player + "'s " + CharName(character);
		const char* doing = failed ? "Stopped" : !active ? "Ready" : ps.rescoreOnly ? "Scoring" : "Making";
		LabUi::PushFontPx(ImGui::GetFontSize() * 0.9f);
		ImGui::TextColored(failed ? Pal().bad : !active ? Pal().good : Pal().accentHover, "%s", L(doing).c_str());
		ImGui::PopFont();
		LabUi::PushFontPx(ImGui::GetFontSize() * 1.35f);
		ImGui::TextUnformatted(title.c_str());
		ImGui::PopFont();
		std::string sub = CharName(character);
		if (BotData::IsList(steam))
			sub += "  -  " + L("from a replay search");
		else
			sub += "  -  " + FormatText(L("plays like %s").c_str(), player.c_str());
		if (b)
			sub += "  -  " + Commas(LiveReplays(b->folder, b->replays)) + " " + L("replays");
		ImGui::TextColored(Pal().textSoft, "%s", sub.c_str());
		ImGui::EndGroup();
	}
	ImGui::Dummy(ImVec2(0, 6));

	// What it trains on: what the bot has, plus (while recording) the replays still to come.
	// (bot.ini is rewritten after every replay, so it counts the ones recorded.)
	int botReplays = b ? LiveReplays(b->folder, b->replays) : 0;
	if (active && ps.step == BotPipeline::Step_Record)
		botReplays += (std::max)(0, ps.newReplays - bs.recorded);
	// The steps of this job, with what each took, takes or should take.
	std::vector<JobStep> steps;
	// Every step, from watching the replays on: the ones this job did not need show as done.
	for (const JobStep& j : kJobSteps)
	{
		if (ps.rescoreOnly && j.step == BotPipeline::Step_TrainFull)
			continue;
		// Too few replays for route models: the build skips that step.
		if (j.step == BotPipeline::Step_Routes && botReplays < BotPipeline::kMinRouteReplays && ps.stepSeconds[j.step] <= 0)
			continue;
		steps.push_back(j);
	}
	const int stillToRecord = active && ps.step == BotPipeline::Step_Record ? (std::max)(0, ps.newReplays - bs.recorded) : 0;
	const BotTiming::Estimate est = BotTiming::Make((std::max)(stillToRecord, ps.newReplays), (std::max)(1, botReplays));
	auto estimateOf = [&](BotPipeline::Step s) -> double {
		switch (s)
		{
		case BotPipeline::Step_Record: return est.record;
		case BotPipeline::Step_TrainTest: return est.TrainTest();
		case BotPipeline::Step_TrainFull: return est.TrainFull();
		case BotPipeline::Step_Test: return est.test;
		case BotPipeline::Step_Routes: return est.routes;
		case BotPipeline::Step_Edges: return est.test;
		case BotPipeline::Step_Plan: return est.score * 0.5;
		default: return est.score * 0.5;
		}
	};
	const double now = GetTickCount64() / 1000.0;
	const double stepElapsed = active ? now - ps.stepStartedMs / 1000.0 : 0;
	// How far the step being done is, from what it reports.
	float stepFraction = 0;
	double stepLeft = 0;
	std::string stepCount;
	if (active)
	{
		switch (ps.step)
		{
		case BotPipeline::Step_Record:
		case BotPipeline::Step_Test:
			stepFraction = bs.progress;
			if (bs.request.replayCount > 0)
				stepCount = FormatText(L("%d of %d replays").c_str(), (std::min)(bs.doneAll >= 0 ? bs.doneAll : bs.recorded, bs.request.replayCount), bs.request.replayCount);
			break;
		case BotPipeline::Step_TrainTest:
		case BotPipeline::Step_TrainFull:
			stepFraction = ts.phase == BotTrainer::Phase_Training ? ts.progress : 0;
			break;
		case BotPipeline::Step_Routes:
			// Its plays in the theater (nearly all of it), as the pipeline counts them.
			stepFraction = ps.routeFraction;
			if (ps.routePlaysTotal > 0)
				stepCount = FormatText(L("%d of %d replays").c_str(), ps.routePlaysDone, ps.routePlaysTotal);
			break;
		default:
			break;
		}
		const double e = estimateOf(ps.step);
		if (ps.step == BotPipeline::Step_Record && bs.etaSeconds > 0)
			stepLeft = bs.etaSeconds;
		else if (stepFraction > 0.05f)
			stepLeft = stepElapsed * (1 - stepFraction) / stepFraction;
		else
			stepLeft = (std::max)(e - stepElapsed, e * 0.1);
		if (stepFraction <= 0 && e > 0)
			stepFraction = (float)(std::min)(0.95, stepElapsed / e);
	}
	// The final training running alongside the exam: its own progress and time left.
	const bool alongside = active && ps.alongside == BotPipeline::Step_TrainFull;
	const double alongElapsed = alongside ? now - ps.alongsideStartedMs / 1000.0 : 0;
	const float alongFraction = alongside && ts.phase == BotTrainer::Phase_Training ? ts.progress : 0.0f;
	const double alongLeft = !alongside ? 0 : alongFraction > 0.05f ? alongElapsed * (1 - alongFraction) / alongFraction
		: (std::max)(estimateOf(BotPipeline::Step_TrainFull) - alongElapsed, 0.0);
	double done = 0, later = 0;
	for (const JobStep& j : steps)
	{
		if (ps.stepSeconds[j.step] > 0 && (!active || j.step != ps.step))
			done += ps.stepSeconds[j.step];
		else if (active && j.step > ps.step && !(j.step == BotPipeline::Step_TrainFull && (alongside || ps.stepSeconds[j.step] > 0)))
			later += estimateOf(j.step);
	}
	// The exam and the final training overlap: what is left is the longer of the two.
	if (active && !ps.rescoreOnly && ps.step < BotPipeline::Step_Test && ps.stepSeconds[BotPipeline::Step_TrainFull] <= 0)
		later -= (std::min)(estimateOf(BotPipeline::Step_Test), estimateOf(BotPipeline::Step_TrainFull));
	double totalLeft = active ? stepLeft + later : 0;
	if (alongside && ps.step == BotPipeline::Step_Test)
		totalLeft = (std::max)(stepLeft, alongLeft) + later;
	else if (alongside)
		totalLeft = alongLeft + later;   // the exam is over: the scorecard waits for the training
	const double totalSoFar = active ? now - ps.startedMs / 1000.0 : done;
	const float overall = active ? (float)(totalSoFar / (std::max)(1.0, totalSoFar + totalLeft)) : ps.finished ? 1.0f : 0.0f;

	// The whole job.
	{
		std::string head = active ? FormatText(L("About %s left").c_str(), Dur(totalLeft).c_str()) + "   " + FormatText(L("%s so far").c_str(), Dur(totalSoFar).c_str())
			: ps.finished ? FormatText(L("Done in %s").c_str(), Dur(totalSoFar).c_str()) : L("It stopped before the end");
		LabUi::PushFontPx(ImGui::GetFontSize() * 1.1f);
		ImGui::TextColored(failed ? Pal().bad : Pal().text, "%s", head.c_str());
		ImGui::PopFont();
		if (failed)
		{
			// Why, in the job's own words, and that nothing is lost.
			ImGui::PushTextWrapPos(0);
			std::string why = ps.error;
			if (!why.empty())
				why[0] = (char)toupper((unsigned char)why[0]);
			ImGui::TextColored(Pal().text, "%s.", why.c_str());
			// A graphics card failure: what it means in plain words, and the processor as the way
			// out (the button below), so a card the tools cannot use is never a dead end.
			if (BotTrainer::ClassifyCudaError(ps.error) != BotTrainer::Cuda_None)
				ImGui::TextColored(Pal().gold, "%s", BotTrainer::CudaAdvice(BotTrainer::ClassifyCudaError(ps.error)).c_str());
			ImGui::TextColored(Pal().textSoft, "%s", L("Everything done before this point is kept. \"Try again\" carries on from the step it stopped at.").c_str());
			if (!m_retryError.empty() && m_retryErrorFor == ps.startedMs)
				ImGui::TextColored(Pal().bad, "%s", (L("Could not try again:") + " " + m_retryError).c_str());
			ImGui::PopTextWrapPos();
		}
		char pct[32];
		sprintf_s(pct, "%d%%", (int)(overall * 100));
		Bar(overall, Em() * 1.3f, failed ? Pal().bad : !active ? Pal().good : Pal().accent, pct);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("%s", L("The whole job, from the first replay to the bot being ready. The times still to come are estimates from this PC's earlier bots (or our own measurements before its first one).").c_str());
	}
	ImGui::Dummy(ImVec2(0, 6));

	// Every step: done (with its time), now (with its own bar), to come (with its estimate).
	const float rowH = ImGui::GetTextLineHeightWithSpacing() + 6;
	for (size_t k = 0; k < steps.size(); ++k)
	{
		const JobStep& j = steps[k];
		const bool isAlong = alongside && j.step == BotPipeline::Step_TrainFull;
		// The exam is over and the scorecard waits for the final training: that is the step
		// being done (it shows below), not the scorecard, which only starts once it ends. It
		// showed as "now" with the training's own progress under it, twice (2026-11-21).
		const bool waitsForTraining = alongside && ps.step == BotPipeline::Step_Score && j.step == BotPipeline::Step_Score;
		const bool isNow = active && ((j.step == ps.step && !waitsForTraining) || isAlong);
		const bool skipped = j.step < ps.firstStep;   // already done before this job
		const bool isDone = !isNow && (skipped || ps.finished || ps.stepSeconds[j.step] > 0 || (active && j.step < ps.step));
		const int state = isDone ? 0 : isNow ? 1 : 2;
		ImGui::PushID((int)k);
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const float w = ImGui::GetContentRegionAvail().x;
		ImGui::InvisibleButton("##step", ImVec2(w, rowH));
		const bool hovered = ImGui::IsItemHovered();
		if (isNow || hovered)
			draw->AddRectFilled(p, ImVec2(p.x + w, p.y + rowH), Col(isNow ? Pal().accent : Pal().rowHover, isNow ? 0.12f : 1.0f), 8.0f);
		const float r = rowH * 0.28f;
		StepMark(draw, ImVec2(p.x + 10 + r, p.y + rowH * 0.5f), r, state);
		char num[8];
		sprintf_s(num, "%d.", (int)k + 1);
		const float ty = p.y + (rowH - ImGui::GetTextLineHeight()) * 0.5f;
		draw->AddText(ImVec2(p.x + 22 + r * 2, ty), Col(Pal().textFaint), num);
		draw->AddText(ImVec2(p.x + 46 + r * 2, ty), Col(state == 2 ? Pal().textSoft : Pal().text), L(j.name).c_str());
		std::string right;
		if (isDone)
			right = ps.stepSeconds[j.step] > 0 ? Dur(ps.stepSeconds[j.step]) : skipped ? L("already done") : L("done");
		else if (waitsForTraining)
			right = L("after the final training") + "   ~" + Dur(estimateOf(j.step));
		else if (isAlong)
			right = (ps.step == BotPipeline::Step_Test ? L("alongside the exam") + "   " : std::string()) + Dur(alongElapsed) + "  /  ~" + Dur(alongElapsed + alongLeft);
		else if (isNow)
			right = Dur(stepElapsed) + "  /  ~" + Dur(stepElapsed + stepLeft);
		else
			right = "~" + Dur(estimateOf(j.step));
		const ImVec2 rs = ImGui::CalcTextSize(right.c_str());
		draw->AddText(ImVec2(p.x + w - rs.x - 12, ty), Col(isDone ? Pal().good : isNow ? Pal().accentHover : Pal().textFaint), right.c_str());
		if (hovered)
			ImGui::SetTooltip("%s\n\n%s", L(j.name).c_str(), L(j.tip).c_str());
		ImGui::PopID();
		if (isAlong && j.step != ps.step)
		{
			ImGui::Indent(46 + r * 2);
			char pct[16];
			sprintf_s(pct, "%d%%", (int)(alongFraction * 100));
			Bar(alongFraction, Em() * 0.9f, Pal().accentHover, pct);
			// after the card failed the trainer's startup check, its message already says "on the processor"
			ImGui::TextColored(Pal().textSoft, "%s", (ts.message + (!ts.gpuFallback.empty() ? std::string()
				: !ts.processorWhy.empty() ? std::string() : "   (" + (ts.gpuBuild ? L("graphics card") : L("processor only")) + ")")).c_str());
			ImGui::Unindent(46 + r * 2);
			ImGui::Dummy(ImVec2(0, 4));
		}
		else if (isNow)
		{
			// the step being done: its own bar and what it is doing right now
			ImGui::Indent(46 + r * 2);
			const std::string what = ps.step == BotPipeline::Step_Record || ps.step == BotPipeline::Step_Test ? bs.message
				: ps.message.empty() ? ts.message : ps.message;
			char pct[48];
			sprintf_s(pct, "%d%%", (int)(stepFraction * 100));
			Bar(stepFraction, Em() * 0.9f, Pal().accentHover, stepCount.empty() ? std::string(pct) : stepCount);
			std::string detail = what;
			if ((ps.step == BotPipeline::Step_Record || ps.step == BotPipeline::Step_Test) && bs.copies > 1)
				detail += "   " + FormatText(L("%d games working").c_str(), bs.copies);
			if (ps.step == BotPipeline::Step_Test && bs.secondsPerReplay > 0 && (bs.doneAll > 0 || bs.recorded > 0))
				detail += "   " + FormatText(L("%.1f s per replay").c_str(), bs.secondsPerReplay);
			if (ps.step == BotPipeline::Step_Record && bs.recorded + bs.skipped > 0)
			{
				detail += "   " + Pace(stepElapsed, bs.secondsPerReplay);
				detail += "   " + FormatText(L("%s situations").c_str(), Commas(bs.frames).c_str());
				if (bs.skipped)
					detail += "   " + FormatText(L("%d could not be used").c_str(), bs.skipped);
			}
			// (put on the processor, or fallen back to it: the trainer's own message already says "on the processor")
			if ((ps.step == BotPipeline::Step_TrainTest || ps.step == BotPipeline::Step_TrainFull) && ts.phase == BotTrainer::Phase_Training &&
				ts.processorWhy.empty() && ts.gpuFallback.empty())
				detail += "   (" + (ts.gpuBuild ? L("graphics card") : L("processor only")) + ")";
			if (!detail.empty())
			{
				ImGui::PushTextWrapPos(0);
				ImGui::TextColored(ps.waitingForMenu || ps.needsTools ? Pal().gold : Pal().textSoft, "%s", detail.c_str());
				ImGui::PopTextWrapPos();
			}
			// why a training with the graphics card build runs on the processor
			if ((ps.step == BotPipeline::Step_TrainTest || ps.step == BotPipeline::Step_TrainFull) && ts.phase == BotTrainer::Phase_Training &&
				(!ts.processorWhy.empty() || !ts.gpuFallback.empty()))
			{
				ImGui::PushTextWrapPos(0);
				ImGui::TextColored(Pal().gold, "%s", (!ts.gpuFallback.empty()
					? L("The graphics card did not work, so this training runs on the processor (slower): ") + ts.gpuFallback
					: L("This training runs on the processor (slower): ") + ts.processorWhy).c_str());
				ImGui::PopTextWrapPos();
			}
			// The download question is asked once per bot; dismissed or missed, the build
			// waited here with no way to answer it (Seudo Nimm 2026-12-21).
			if (active && ps.needsTools && ts.phase != BotTrainer::Phase_Installing)
			{
				if (PrimaryButton(L("Download the training tools"), ImVec2(0, 0), Pal().accent))
				{
					m_trainAskSteam = ps.steamId;
					m_trainAskCharacter = ps.character;
					m_trainGpu = BotTrainer::CardTrains();
					m_trainAskForPipeline = true;
					m_trainAskOpen = true;
				}
			}
			ImGui::Unindent(46 + r * 2);
			ImGui::Dummy(ImVec2(0, 4));
		}
	}
	ImGui::Dummy(ImVec2(0, 6));

	// Stop / Hide while it runs; the bot, its scorecard, Try again and Close once it is over:
	// on the bottom right.
	{
		struct Btn { std::string label; ImVec4 colour; int id; const char* tip; };
		std::vector<Btn> buttons;
		const ImVec4 grey = Pal().field;
		if (active)
		{
			// Not while the game plays replays for it (Routes and Edges do too): the card cannot
			// be hidden then (JobCardFloats).
			const bool background = ps.step != BotPipeline::Step_Record && ps.step != BotPipeline::Step_Test && !BotBuilder::Busy();
			if (floating && background)
				buttons.push_back({ L("Hide"), grey, 1, "This step runs in the background: play meanwhile. This comes back when the bot is ready or the game is needed." });
			buttons.push_back({ L("Stop"), Pal().bad, 0, "Stops here: everything done so far is kept, and \"Finish it\" on the bot's card carries on from the step it reached." });
		}
		else
		{
			if (failed && ps.error != L("stopped"))
				buttons.push_back({ L("Try again"), Pal().accent, 2, nullptr });
			if (failed && BotTrainer::ClassifyCudaError(ps.error) != BotTrainer::Cuda_None && !BotTrainer::UsesProcessor())
				buttons.push_back({ L("Train on the processor instead"), grey, 6,
					"Carries on from the step it stopped at, with this session's trainings on the processor: slower (two hours or more per bot), but it works on every PC." });
			if (ps.finished && b)
				buttons.push_back({ L("Scorecard"), grey, 3, nullptr });
			if (ps.finished && b && !ps.rescoreOnly)
				buttons.push_back({ L("Fight it"), ImVec4(0.20f, 0.62f, 0.38f, 1), 4, nullptr });
			buttons.push_back({ L("Close"), ps.finished ? ImVec4(0.20f, 0.62f, 0.38f, 1) : grey, 5, nullptr });
		}
		const float bh = ImGui::GetFrameHeight() * 1.15f, gap = 8;
		float total = 0;
		for (const Btn& bt : buttons)
			total += (std::max)(Em() * 7.5f, ImGui::CalcTextSize(bt.label.c_str()).x + Em() * 2) + gap;
		ImGui::Dummy(ImVec2(0, 4));
		ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (std::max)(0.0f, ImGui::GetContentRegionAvail().x - total + gap));
		for (size_t k = 0; k < buttons.size(); ++k)
		{
			const Btn& bt = buttons[k];
			if (k)
				ImGui::SameLine(0, gap);
			ImGui::PushID(bt.id);
			const float w = (std::max)(Em() * 7.5f, ImGui::CalcTextSize(bt.label.c_str()).x + Em() * 2);
			const bool pressed = PrimaryButton(bt.label, ImVec2(w, bh), bt.colour);
			if (bt.tip && ImGui::IsItemHovered())
				ImGui::SetTooltip("%s", L(bt.tip).c_str());
			ImGui::PopID();
			if (!pressed)
				continue;
			switch (bt.id)
			{
			case 0: BotPipeline::Cancel(); break;
			case 1: m_jobHiddenFor = ps.startedMs; break;
			case 6:
				BotTrainer::SetUseProcessor(true);
				// then the same as Try again
			case 2:
			{
				// The card stays when it cannot start, with the reason on it: the reason went to
				// the page's notice, under a closed card in a window not shown, and "Try again"
				// looked like it did nothing (Vega, 2026-12-24).
				std::string why;
				if (BotPipeline::Retry(steam, character, why))
				{
					m_resultClosedFor = ps.startedMs;
					m_retryError.clear();
				}
				else
				{
					m_retryError = why;
					m_retryErrorFor = ps.startedMs;
				}
				break;
			}
			case 3: OpenScorecard(*b); break;
			case 4:
				BotRuntime::Use(b->steamId, b->character);
				m_resultClosedFor = ps.startedMs;
				m_buildResultSeen = true;
				m_databaseClosedForJob = false;   // off to fight it
				break;
			default:
				m_resultClosedFor = ps.startedMs;
				m_buildResultSeen = true;
				if (m_databaseClosedForJob)
				{
					m_databaseClosedForJob = false;
					m_reopenDatabase = true;
				}
				break;
			}
		}
	}
	ImGui::EndGroup();   // the right-hand column
	m_jobCardHeight = ImGui::GetItemRectSize().y;   // the picture fills it from the next frame
	if (!floating)
	{
		ImGui::EndChild();
		ImGui::Dummy(ImVec2(0, 4));
	}
}

// The job card on the Ghost Bots page, while a bot is being made or until its result is closed.
void ReplayAiWindow::DrawPipelineCard()
{
	// The job has its own window (DrawBuildWindow): nothing of it on the page.

}

// ---- the loaded bot and its health ---------------------------------------------------------------

namespace
{
	// Under this many replays against the character it fights, a bot fills that matchup in from
	// its player's other matchups (BotRuntime matchupOnlyMin is where it stops borrowing at all).
	constexpr int kFewMatchupReplays = 20;
	// The share of its live searches the time limit cut short (per mille, over its last 30 s), and
	// what it costs (2026-12-23, paired exams of Heythan's Ragna, 1,068 moments, two seeds x two
	// builds: searches stopped at 5,000 or 2,000 candidates - around half / most of them, against
	// ~4,600-6,600 ranked on average - dealt less damage in 7 of 8 runs, 2.1% on average and 3.6%
	// at most; the same build on another seed moves 0.4-0.7%). So each 1% of searches cut costs at
	// most ~0.07% of its damage:
	//  - up to 2% (0.15% at worst, under what two runs of one bot differ by): no
	//    measurable difference, "runs smoothly" (ordinary PCs measured 0.1-0.7%, 2.0% with a
	//    memory-thrashing program beside it);
	//  - over 2%: still under ~0.7% at 10%, but not its best: "slightly slower than ideal";
	//  - over 10%: measurable (a 3-6x tighter time limit, a PC that much slower, cut 1-55% by bot): "slower than the bot needs".
	// Each is left only well under its line again, so a PC at the line does not flicker.
	constexpr int kSlightSearchPerMille = 20, kSlightSearchClearPerMille = 10;
	constexpr int kSlowSearchPerMille = 100, kSlowSearchClearPerMille = 50;
	// Under this share of its replays with a known date, it chooses among them differently from
	// the bot its maker fights (an undated import loaded about half different replays and was ~8%
	// weaker in combos).
	constexpr int kDatedPercent = 90;

	enum HealthTone { Tone_Good, Tone_Info, Tone_Pending, Tone_Warn, Tone_Bad };

	struct HealthLine
	{
		HealthTone tone;
		std::string text;
		std::string tip;
	};

	ImVec4 ToneColour(HealthTone t)
	{
		switch (t)
		{
		case Tone_Good: return Pal().good;
		case Tone_Info: return Pal().textSoft;   // neutral: the accent is red in the Christmas look
		case Tone_Warn: return Pal().gold;
		case Tone_Bad: return Pal().bad;
		default: return Pal().textFaint;
		}
	}

	// "start training mode..." -> "Start training mode..." (the reason text is a sentence's tail)
	std::string Capital(std::string s)
	{
		if (!s.empty() && (unsigned char)s[0] < 0x80)
			s[0] = (char)toupper((unsigned char)s[0]);
		return s;
	}

	// A status dot: the tone's colour with a soft halo, centred on `c`.
	void ToneDot(ImDrawList* draw, ImVec2 c, float r, HealthTone tone)
	{
		const ImVec4 col = ToneColour(tone);
		if (tone == Tone_Pending)
		{
			// a ring with a turning gap: still measuring
			const float a = (float)ImGui::GetTime() * 4.0f;
			draw->PathArcTo(c, r * 0.85f, a, a + 4.6f, 16);
			draw->PathStroke(Col(col), 0, r * 0.6f);
			return;
		}
		draw->AddCircleFilled(c, r * 1.75f, Col(col, 0.18f), 20);
		draw->AddCircleFilled(c, r, Col(col), 16);
	}

	// One line: dot, sentence; the whole row shows its tooltip, and lights up under the mouse so
	// it reads as something to point at.
	void DrawHealthLine(const HealthLine& l, int index, bool strong)
	{
		// (a narrow window or a big Mod GUI scale wraps the sentence under itself, the dot on its first line)
		const float em = Em();
		const float pad = em * 0.45f;
		const float lineH = ImGui::GetTextLineHeight();
		const float dotW = em * 1.3f;
		const float room = (std::max)(em * 6.0f, ImGui::GetContentRegionAvail().x - dotW - em * 0.6f);
		const ImVec2 ts = ImGui::CalcTextSize(l.text.c_str(), nullptr, false, room);
		const float h = ts.y + pad;
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const float w = dotW + ts.x + em * 0.6f;
		ImGui::PushID(index);
		ImGui::InvisibleButton("##health_line", ImVec2(w, h));
		ImGui::PopID();
		const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNone) && !l.tip.empty();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		if (hovered)
			draw->AddRectFilled(ImVec2(p.x - em * 0.3f, p.y), ImVec2(p.x + w, p.y + h), Col(Pal().rowHover), em * 0.35f);
		ToneDot(draw, ImVec2(p.x + em * 0.45f, p.y + (pad + lineH) * 0.5f), em * 0.24f, l.tone);
		draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(p.x + dotW, p.y + pad * 0.5f),
			Col(strong ? Pal().text : Pal().textSoft), l.text.c_str(), nullptr, room);
		LabUi::ItemTip(l.tip.c_str());
	}
}

void ReplayAiWindow::DrawHealthLines(int bot)
{
	const BotRuntime::Health h = BotRuntime::GetHealth(bot);
	if (!h.valid)
		return;
	std::vector<HealthLine> lines;

	// 1. How much of it loaded, and why not all.
	if (h.cutByMemory)
		lines.push_back({ Tone_Warn,
			FormatText(L("%s of its %s replays loaded: the game ran short of memory").c_str(), Commas(h.replays).c_str(), Commas(h.replaysAll).c_str()),
			L("It plays from part of what it learned, so it knows fewer situations than the bot its maker fights. Loading it again after restarting the game usually gives it all of them.") });
	else if (h.capped)
		lines.push_back({ Tone_Info,
			FormatText(L("%s of its %s replays loaded: the most that fit at once").c_str(), Commas(h.replays).c_str(), Commas(h.replaysAll).c_str()),
			L("This bot learned from more than the game can hold at once. It takes every replay against the character it fights first, then the newest ones, so everyone who fights it gets the same ones.") });
	else if (h.replays + h.replaysAway < h.replaysAll)
		// Some of its replays could not be read (a damaged or cut-short frames.bin): the files line says why.
		lines.push_back({ Tone_Warn,
			FormatText(L("%s of its %s replays loaded: some could not be read").c_str(), Commas(h.replays).c_str(), Commas(h.replaysAll).c_str()),
			L("Part of its recordings is damaged or missing, so it plays from fewer replays than it learned from. The line about its files below says what to do.") });
	else
		lines.push_back({ Tone_Good,
			FormatText(L("All %s replays loaded").c_str(), Commas(h.replays).c_str()),
			L("It plays from every replay it learned from.") });

	// 1b. Its files: a copied folder that lost some still loads, and plays weaker without them.
	if (h.filesMissing || h.filesDamaged)
	{
		struct Part { int bit; const char* name; };
		static const Part kParts[] = {
			{ BotRuntime::File_Recordings, "part of its recordings (frames.bin)" },
			{ BotRuntime::File_Network, "its trained network (model.bin)" },
			{ BotRuntime::File_Routes, "its combo routes (the routescore files)" },
			{ BotRuntime::File_StepEdges, "where each hit of its combos works (stepedges.tsv)" },
			{ BotRuntime::File_Moves, "the names of its moves (actions.txt)" },
			{ BotRuntime::File_Mechanics, "its character's mechanics (mech.bin)" },
		};
		auto list = [](int mask) {
			std::string out;
			for (const Part& p : kParts)
				if (mask & p.bit)
					out += "\n  - " + L(p.name);
			return out;
		};
		std::string tip;
		if (h.filesMissing)
			tip += L("Missing:") + list(h.filesMissing);
		if (h.filesDamaged)
			tip += (tip.empty() ? "" : "\n") + L("Damaged:") + list(h.filesDamaged);
		if ((h.filesMissing & BotRuntime::File_Routes) && h.routeModels > 0)
			tip += "\n" + FormatText(L("(%d of its %d route files are there.)").c_str(), h.routeModels, BotRuntime::kRouteModelsMade);
		tip += "\n\n" + L("It still plays, but without these it uses less of what it learned than the same bot does elsewhere. Import its .bbcfbot file again, or copy its whole folder again with every file in it.");
		tip += " " + ((h.filesDamaged & BotRuntime::File_Recordings) ? L("If you made it, Record again in its menu records it anew.")
			: L("If you made it, Retrain and rescore in its menu makes them again."));
		const char* text = h.filesMissing && h.filesDamaged ? "Some of its files are missing or damaged: it plays weaker than it should"
			: h.filesMissing ? "Some of its files are missing: it plays weaker than it should"
			: "Some of its files are damaged: it plays weaker than it should";
		lines.push_back({ Tone_Bad, L(text), tip });
	}
	// 1c. Trained before its replays changed (added or taken out since): its network, routes or
	// combo measurements are of other recordings (what BotPipeline calls unfinished).
	if (h.filesStale)
		lines.push_back({ Tone_Warn, L("Its training is older than its replays"),
			L("Replays were added to it or taken out after it was trained, so part of what it plays from was learned from other recordings. Finish it on its card (or Retrain and rescore in its menu) and load it again.") });
	// 1d. Made by an older mod: it lacks what newer bots learn from.
	if ((h.recordingVersion > 0 && h.recordingVersion < BotData::kSegmentVersion) ||
		(h.networkVersion > 0 && h.networkVersion < BotData::kModelVersion) || h.filesOld)
		lines.push_back({ Tone_Warn, L("Made with an older version of the mod"),
			L("It was recorded or trained before this version of the mod, so it lacks some of what bots learn from now and plays differently from the same bot made today. If you made it, Retrain and rescore in its menu brings it up to date; if it was shared with you, ask its maker to export it again.") });

	// 2. The matchup it is fighting.
	if (h.opponent >= 0)
	{
		const std::string who = CharName(h.opponent);
		const std::string fewTip = FormatText(L("A bot plays a matchup best from its own replays of it. With this few against %s, it fills in from what its player did against other characters, which fits this matchup less well. Adding replays against %s to the bot fixes it.").c_str(), who.c_str(), who.c_str());
		if (h.rereading)
			lines.push_back({ Tone_Pending, FormatText(L("Loading its replays against %s first...").c_str(), who.c_str()),
				L("It has more replays than fit at once, so it reads them again with this matchup first. It keeps playing meanwhile and switches over at a calm moment.") });
		else if (h.vsOpponent == 0)
			lines.push_back({ Tone_Bad, FormatText(L("No replays against %s: it borrows from other matchups here").c_str(), who.c_str()), fewTip });
		else if (h.vsOpponent < kFewMatchupReplays)
			lines.push_back({ Tone_Bad, FormatText(L("Few replays against %s: it borrows from other matchups here").c_str(), who.c_str()),
				(h.vsOpponent == 1 ? FormatText(L("Only one of its replays is against %s.").c_str(), who.c_str())
					: FormatText(L("Only %d of its replays are against %s.").c_str(), h.vsOpponent, who.c_str())) + " " + fewTip });
		else
			lines.push_back({ Tone_Good, FormatText(L("%s replays against %s").c_str(), Commas(h.vsOpponent).c_str(), who.c_str()),
				FormatText(L("It knows this matchup from its player's own games against %s.").c_str(), who.c_str()) });
	}

	// 3. Its replays' dates (an older export left them out).
	if (h.replays > 0)
	{
		if (h.datesKnown == 0)
			lines.push_back({ Tone_Warn, L("Imported from an older file - ask its maker to export it again"),
				L("Its file has no replay dates (files exported before mod 9.0.1 left them out). Without them it cannot tell its player's recent games from old ones, so it plays a little differently from the bot its maker fights. A file exported again carries them.") });
		else if (h.datesKnown * 100 < h.replays * kDatedPercent)
			lines.push_back({ Tone_Warn, FormatText(L("Dates known for only %s of its %s replays").c_str(), Commas(h.datesKnown).c_str(), Commas(h.replays).c_str()),
				L("It prefers its player's recent games, and cannot tell how recent the others are, so it plays a little differently from the bot its maker fights. If it was imported, a file exported again by its maker carries every date.") });
		else
			lines.push_back({ Tone_Good, L("Replay dates known"),
				L("It can tell its player's recent games from old ones and prefers the recent ones, like the bot its maker fights.") });
	}

	// 4. Its settings: Variety is the only one that changes its choices (colour and palette do not).
	{
		const BotRuntime::Status rt = BotRuntime::GetStatus(bot);
		const BotEntry* entry = Find({ rt.steamId, rt.character });
		const std::string tipTail = L("Set it back to 100% in Settings... in its menu to fight it as its player plays. The setting travels with the bot when it is exported.");
		if (h.variety > 100)
			lines.push_back({ Tone_Info, FormatText(L("Set to more variety than its player (%d%%)").c_str(), h.variety),
				FormatText(L("Its Variety setting is %d%%. At 100%% it strays from its player's usual answer as often as its player did; above that it strays more, so it plays less like its player.").c_str(), h.variety) + " " + tipTail });
		else if (h.variety < 100)
			lines.push_back({ Tone_Info, FormatText(L("Set to be more predictable than its player (%d%%)").c_str(), h.variety),
				FormatText(L("Its Variety setting is %d%%. At 100%% it strays from its player's usual answer as often as its player did; below that it strays less, so it plays less like its player.").c_str(), h.variety) + " " + tipTail });
		if (entry && entry->variety != h.variety)
			lines.push_back({ Tone_Info, FormatText(L("Variety changed to %d%%: load it again to use it").c_str(), entry->variety),
				L("A bot reads its settings when it is loaded. Stop it and press Fight again to play with the new one.") });
	}

	// 5. Whether this PC keeps up (only while it fights: that is when it is measured).
	static int speedLevel[2] = {};   // 0 smooth, 1 slightly slower than ideal, 2 slower than it needs
	if (!h.playing || h.searches < 0)
		speedLevel[bot & 1] = 0;
	if (h.playing)
	{
		if (h.searches < 0)
			lines.push_back({ Tone_Pending, L("Checking how it runs on this PC..."),
				L("The first few seconds of a fight show whether this PC gives the bot the time it needs to choose well.") });
		else
		{
			const int perMille = h.searches > 0 ? (h.searchesCut * 1000 + h.searches / 2) / h.searches : 0;
			int& level = speedLevel[bot & 1];
			if (perMille > kSlowSearchPerMille)
				level = 2;
			else if (level == 2 && perMille <= kSlowSearchClearPerMille)
				level = perMille > kSlightSearchClearPerMille ? 1 : 0;
			else if (level == 0 && perMille > kSlightSearchPerMille)
				level = 1;
			else if (level == 1 && perMille <= kSlightSearchClearPerMille)
				level = 0;
			// "1.4%" under 10%, "23%" from there
			const std::string share = perMille < 100 ? FormatText("%d.%d%%", perMille / 10, perMille % 10) : FormatText("%d%%", (perMille + 5) / 10);
			const int seconds = (std::max)(10, h.searchSeconds);
			if (level == 2)
				lines.push_back({ Tone_Warn, L("This PC answers slower than the bot needs"),
					FormatText(L("In the last %d seconds, %s of its choices ran out of time and settled for a quicker answer, so it plays weaker than on a faster PC (with 40-50%% cut it deals 2-4%% less damage). Closing other programs while you fight helps.").c_str(), seconds, share.c_str()) });
			else if (level == 1)
				lines.push_back({ Tone_Warn, L("Runs slightly slower than ideal on this PC"),
					FormatText(L("In the last %d seconds, %s of its choices ran out of time and settled for a quicker answer. At this rate it costs it very little (under 1%% of its damage), but it is not quite its best: under 2%% makes no measurable difference. Closing other programs while you fight helps.").c_str(), seconds, share.c_str()) });
			else
				lines.push_back({ Tone_Good, L("Runs smoothly on this PC"),
					FormatText(L("In the last %d seconds, %s of its choices ran out of time (under 2%% makes no measurable difference), so it plays as well here as on the fastest PC.").c_str(), seconds, share.c_str()) });
		}
	}

	// Everything good folds into one line. A check still running (its speed in a fight's first
	// seconds, a matchup being read) is not "everything looks right" yet: it shows instead.
	bool allGood = true;
	const HealthLine* pending = nullptr;
	for (const HealthLine& l : lines)
	{
		allGood = allGood && (l.tone == Tone_Good || l.tone == Tone_Pending);
		if (l.tone == Tone_Pending && !pending)
			pending = &l;
	}

	ImGui::PushID("health");
	ImGui::PushID(bot);
	if (allGood && !m_healthDetails)
	{
		// Everything fine: one line, the details a click away.
		if (pending)
			DrawHealthLine(*pending, 0, false);
		else
			DrawHealthLine({ Tone_Good, L("Loaded fully, everything looks right"),
				L("Every check passed: it loaded all it can, its files are complete and current, its replay dates are known, its settings are as its player plays, and (while it fights) it knows your matchup and this PC keeps up. Details shows each one.") }, 0, false);
		ImGui::SameLine(0, Em() * 0.6f);
	}
	else
	{
		for (size_t i = 0; i < lines.size(); ++i)
			DrawHealthLine(lines[i], (int)i, lines[i].tone == Tone_Warn || lines[i].tone == Tone_Bad);
	}
	if (allGood)
	{
		// "Details" / "Less": a quiet link.
		const std::string label = m_healthDetails ? L("Less") : L("Details");
		const ImVec2 ts = ImGui::CalcTextSize(label.c_str());
		const float lh = ImGui::GetTextLineHeight() + Em() * 0.45f;
		const ImVec2 p = ImGui::GetCursorScreenPos();
		if (ImGui::InvisibleButton("##health_more", ImVec2(ts.x + Em() * 1.1f, lh)))
			m_healthDetails = !m_healthDetails;
		const bool hovered = ImGui::IsItemHovered();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ImU32 c = Col(hovered ? Pal().accentHover : Pal().textFaint);
		const float y = p.y + (lh - ts.y) * 0.5f;
		draw->AddText(ImVec2(p.x, y), c, label.c_str());
		// a small chevron, down to open, up to close
		const float s = Em() * 0.22f, cx = p.x + ts.x + Em() * 0.55f, cy = p.y + lh * 0.5f;
		if (m_healthDetails)
			draw->AddTriangleFilled(ImVec2(cx - s, cy + s * 0.5f), ImVec2(cx + s, cy + s * 0.5f), ImVec2(cx, cy - s * 0.6f), c);
		else
			draw->AddTriangleFilled(ImVec2(cx - s, cy - s * 0.5f), ImVec2(cx + s, cy - s * 0.5f), ImVec2(cx, cy + s * 0.6f), c);
	}
	ImGui::PopID();
	ImGui::PopID();
}

void ReplayAiWindow::DrawBotHealthCard(int bot)
{
	const BotRuntime::Status rt = BotRuntime::GetStatus(bot);
	if (rt.state == BotRuntime::State_Off)
		return;
	const float em = Em();
	const BotEntry* b = Find({ rt.steamId, rt.character });
	const std::string title = b && !b->title.empty() ? b->title : rt.botName + "'s " + CharName(rt.character);

	ImGui::PushID("bot_health");
	ImGui::PushID(bot);
	ImGui::PushStyleColor(ImGuiCol_ChildBg, Pal().panel);
	ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 12.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(em, em * 0.8f));
	ImGui::BeginChild("##card", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_Borders);
	ImGui::PopStyleVar(2);
	ImGui::PopStyleColor();
	ImDrawList* draw = ImGui::GetWindowDrawList();

	// The bot in its colours on the left, as tall as the words beside it.
	const float artH = (std::max)(em * 5.0f, m_healthCardHeight[bot]), artW = artH * 0.62f;
	{
		const ImVec2 p = ImGui::GetCursorScreenPos();
		draw->AddRectFilledMultiColor(p, ImVec2(p.x + artW, p.y + artH), Col(Pal().field, 0.35f), Col(Pal().field, 0.35f), Col(Pal().accent, 0.16f), Col(Pal().accent, 0.16f));
		std::string key;
		const char* colours = b ? BotPaletteData(*b, key) : nullptr;
		DrawArt(draw, rt.character, ImVec2(p.x + 6, p.y + 6), ImVec2(p.x + artW - 6, p.y + artH - 4), colours, key);
		ImGui::Dummy(ImVec2(artW, 1));
		ImGui::SameLine(0, em * 1.1f);
	}

	ImGui::BeginGroup();
	// What it is doing, small and coloured, over its name (the job card's look).
	BotRuntime::SideDriver* driver = bot == 0 ? BotRuntime::GetSideDriver() : nullptr;
	const char* driverText = driver && driver->Active() ? driver->Heading(rt.state == BotRuntime::State_Playing) : nullptr;
	const char* doing = rt.state == BotRuntime::State_Loading ? "Loading"
		: rt.state == BotRuntime::State_Failed ? "Could not load"
		: rt.state == BotRuntime::State_Playing ? "Playing" : "Ready";
	const ImVec4 doingColour = rt.state == BotRuntime::State_Failed ? Pal().bad
		: rt.state == BotRuntime::State_Playing ? Pal().accentHover
		: rt.state == BotRuntime::State_Ready ? Pal().good : Pal().textFaint;
	LabUi::PushFontPx(em * 0.9f);
	ImGui::TextColored(doingColour, "%s", (bot == 1 ? L("Second bot") + "  -  " + L(doing) : L(doing)).c_str());
	ImGui::PopFont();
	LabUi::PushFontPx(em * 1.3f);
	ImGui::TextUnformatted(title.c_str());
	ImGui::PopFont();

	switch (rt.state)
	{
	case BotRuntime::State_Loading:
	{
		// three dots that breathe while it reads its replays
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const float lh = ImGui::GetTextLineHeight();
		for (int k = 0; k < 3; ++k)
		{
			const float t = (float)ImGui::GetTime() * 3.0f - k * 0.6f;
			const float a = 0.3f + 0.7f * (0.5f + 0.5f * sinf(t));
			draw->AddCircleFilled(ImVec2(p.x + em * (0.3f + k * 0.55f), p.y + lh * 0.5f), em * 0.17f, Col(Pal().accent, a), 12);
		}
		ImGui::Dummy(ImVec2(em * 1.9f, lh));
		ImGui::SameLine(0, em * 0.3f);
		ImGui::TextColored(Pal().textSoft, "%s", L("Reading its replays...").c_str());
		break;
	}
	case BotRuntime::State_Failed:
		ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x);
		ImGui::TextColored(Pal().textSoft, "%s", Capital(rt.message).c_str());
		ImGui::PopTextWrapPos();
		break;
	case BotRuntime::State_Ready:
		// Not an error: where to go to fight it.
		ImGui::TextColored(Pal().textSoft, "%s", (driverText ? std::string(driverText) : Capital(rt.message)).c_str());
		ImGui::Dummy(ImVec2(0, em * 0.2f));
		DrawHealthLines(bot);
		break;
	case BotRuntime::State_Playing:
		ImGui::TextColored(Pal().textSoft, "%s", (driverText ? std::string(driverText)
			: bot == 1 ? L("Playing your side against the other bot")
			: BotRuntime::GetStatus(1).state == BotRuntime::State_Playing ? L("Fighting the second bot") : L("Fighting you now")).c_str());
		ImGui::Dummy(ImVec2(0, em * 0.2f));
		DrawHealthLines(bot);
		break;
	default:
		break;
	}
	if (bot == 1)
	{
		ImGui::Dummy(ImVec2(0, em * 0.2f));
		if (LabUi::Button(L("Remove the second bot").c_str()))
			BotRuntime::StopBot(1);
	}
	ImGui::EndGroup();
	m_healthCardHeight[bot] = ImGui::GetItemRectSize().y;   // the picture matches it from the next frame
	ImGui::EndChild();
	ImGui::PopID();
	ImGui::PopID();
	ImGui::Dummy(ImVec2(0, em * 0.3f));
}
