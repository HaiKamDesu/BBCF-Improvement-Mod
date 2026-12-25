#include "JukeboxWindow.h"

#include "Audio/AudioDecode.h"
#include "Audio/BgmReplacementManager.h"
#include "Audio/JukeboxLibrary.h"
#include "Audio/JukeboxPlayer.h"
#include "Overlay/Widget/JukeboxNowPlaying.h"
#include "Audio/MusicCatalog.h"
#include "Audio/MusicManager.h"
#include "Audio/MusicPackage.h"
#include "Audio/MusicShare.h"
#include "Core/interfaces.h"
#include "Game/gamestates.h"
#include "Core/HotkeyManager.h"
#include "Core/Localization.h"
#include "Core/logger.h"
#include "Core/NativeFileDialog.h"
#include "Core/utils.h"
#include "Overlay/imgui_utils.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Window/JukeboxCdComposer.h"
#include "Overlay/Window/JukeboxImportDialog.h"
#include "Overlay/Window/ListeningPartyWindow.h"
#include "Overlay/WindowContainer/WindowType.h"
#include "Overlay/WindowManager.h"
#include "Network/TestLink.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <vector>

// Layout (docs/JukeboxRedesign.md): the shelf of CDs and the playlists / replacements side by
// side (a draggable divider between them), the song playing below, the options at the bottom.
// CDs move by ImGui drag and drop: into a playlist, onto a replacement row, onto a folder.
namespace
{
	using namespace JukeboxLibrary;

	const char* const kAddSongsOwner = "jukebox_add_songs";
	const char* const kExportOwner = "jukebox_export";
	const char* const kImportOwner = "jukebox_import";
	const char* const kCdPayload = "JB_CD";       // one or more CD keys, separated by '\n' (char string)

	std::string Lower(std::string s)
	{
		std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
		return s;
	}

	using JukeboxUi::DrawCdArt;
	using JukeboxUi::PanelOf;
	using JukeboxUi::NowState;
	using JukeboxUi::NowPlayingState;
	using JukeboxUi::ProgressBar;

	std::string TitleOf(const std::string& key)
	{
		const Cd* cd = FindCd(key);
		return cd ? cd->title : key;
	}

	// Bang's Overdrive (Fu-Rin-Ka-Zan) plays one theme of its own over the match's song: the game
	// loads 088_btl_bangthem2_short for it every match (0x555A20, file slot 0x40), never his other
	// themes. Said where those CDs are shown, so a replacement goes on the right one.
	const char* const kBangOverdriveKey = "ost:088_btl_bangthem2_short";
	std::string BangHint(const std::string& key)
	{
		if (key == kBangOverdriveKey)
			return L("Plays during Bang's Overdrive (Fu-Rin-Ka-Zan), over the match's song. Replace this one to change his Overdrive theme.");
		if (key == "ost:083_btl_bangthem" || key == "ost:084_btl_bangthem_short" || key == "ost:087_btl_bangthem2")
			return FormatText(L("Replacing this one does not change Bang's Overdrive theme: that one is %s.").c_str(), TitleOf(kBangOverdriveKey).c_str());
		return "";
	}

	std::string Time(int frames)
	{
		const int s = (std::max)(0, frames / 60);
		char text[16];
		sprintf_s(text, "%d:%02d", s / 60, s % 60);
		return text;
	}

	// Word wrap into lines no wider than `width` (a word longer than that is broken).
	std::vector<std::string> WrapLines(const std::string& text, float width)
	{
		std::vector<std::string> lines;
		std::string line;
		size_t i = 0;
		while (i < text.size())
		{
			size_t j = text.find(' ', i);
			if (j == std::string::npos) j = text.size();
			const std::string word = text.substr(i, j - i);
			const std::string tryLine = line.empty() ? word : line + " " + word;
			if (ImGui::CalcTextSize(tryLine.c_str()).x <= width || line.empty())
			{
				if (ImGui::CalcTextSize(tryLine.c_str()).x > width && line.empty())
				{
					// One long word: break it by characters.
					std::string part;
					for (char c : word)
					{
						if (ImGui::CalcTextSize((part + c).c_str()).x > width && !part.empty()) { lines.push_back(part); part.clear(); }
						part += c;
					}
					line = part;
				}
				else
					line = tryLine;
			}
			else
			{
				lines.push_back(line);
				line = word;
			}
			i = j + 1;
		}
		if (!line.empty()) lines.push_back(line);
		return lines;
	}

	// Centred lines; returns the height used.
	float DrawCentered(ImDrawList* draw, const std::vector<std::string>& lines, float x, float width, float y, ImU32 colour)
	{
		const float lh = ImGui::GetTextLineHeight();
		for (size_t i = 0; i < lines.size(); ++i)
		{
			const float w = ImGui::CalcTextSize(lines[i].c_str()).x;
			draw->AddText(ImVec2(x + (width - w) * 0.5f, y + lh * i), colour, lines[i].c_str());
		}
		return lh * lines.size();
	}

	// The CD playing: its clock and progress along the foot of its picture (paused: the bars).
	void NowStrip(ImDrawList* draw, const ImVec2& artMin, const ImVec2& artMax, const NowState& now, bool paused)
	{
		const float em = LabUi::Em();
		const float lh = ImGui::GetTextLineHeight();
		const float stripH = lh + 6.0f * em;
		const ImVec2 sMin(artMin.x, artMax.y - stripH);
		draw->AddRectFilled(sMin, artMax, IM_COL32(0, 0, 0, 170), 4.0f * em, ImDrawFlags_RoundCornersBottom);
		LabUi::DrawIcon(draw, paused ? LabUi::Icon_Pause : LabUi::Icon_Play, ImVec2(sMin.x + 6.0f * em + lh * 0.4f, sMin.y + stripH * 0.5f - 1.0f * em), lh * 0.8f,
			paused ? LabUi::Gold() : LabUi::Good());
		const std::string t = now.length > 0.0 ? JukeboxUi::Time(now.played) + " / " + JukeboxUi::Time(now.length) : JukeboxUi::Time(now.played);
		LabUi::TextEllipsis(draw, ImVec2(sMin.x + 10.0f * em + lh * 0.8f, sMin.y + 2.0f * em), artMax.x - 4.0f * em, t.c_str(), IM_COL32(255, 255, 255, 235));
		const float by = artMax.y - 3.0f * em;
		draw->AddRectFilled(ImVec2(artMin.x, by), ImVec2(artMax.x, artMax.y), LabUi::Field());
		if (now.length > 0.0)
			draw->AddRectFilled(ImVec2(artMin.x, by), ImVec2(artMin.x + (artMax.x - artMin.x) * (float)((std::min)(now.played, now.length) / now.length), artMax.y),
				paused ? LabUi::Gold() : LabUi::Good());
	}

	// A small bin: every remove / delete button of the Jukebox (2026-12-18: bins, not crosses).
	// "+3.0 dB", "-4.5 dB", "0 dB".
	std::string DbText(float db)
	{
		if (std::fabs(db) < 0.05f) return "0 dB";
		char text[24];
		_snprintf_s(text, _TRUNCATE, "%+.1f dB", db);
		return text;
	}

	bool SmallTrash(const char* id, float size)
	{
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const bool clicked = ImGui::InvisibleButton(id, ImVec2(size, size));
		const bool hovered = ImGui::IsItemHovered();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		if (hovered)
			draw->AddRectFilled(p, ImVec2(p.x + size, p.y + size), LabUi::FieldHover(), 4.0f * LabUi::Em());
		LabUi::DrawIcon(draw, LabUi::Icon_Trash, ImVec2(p.x + size * 0.5f, p.y + size * 0.5f), size * 0.78f, hovered ? LabUi::Bad() : LabUi::Faint());
		return clicked;
	}

	// The CD keys a drag carries (one, or the whole selection).
	std::vector<std::string> KeysOf(const ImGuiPayload* payload)
	{
		std::vector<std::string> keys;
		std::string cur;
		for (const char* c = (const char*)payload->Data; *c; ++c)
		{
			if (*c == '\n') { if (!cur.empty()) keys.push_back(cur); cur.clear(); }
			else cur += *c;
		}
		if (!cur.empty()) keys.push_back(cur);
		return keys;
	}

	// keys: the CDs this drag carries, `cd` first among them (the one under the mouse).
	void CdDragSource(const Cd& cd, const std::vector<std::string>& keys)
	{
		if (!ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceAllowNullID))
			return;
		std::string data;
		for (const std::string& k : keys) { if (!data.empty()) data += '\n'; data += k; }
		ImGui::SetDragDropPayload(kCdPayload, data.c_str(), data.size() + 1);
		const float em = LabUi::Em();
		const ImVec2 p = ImGui::GetCursorScreenPos();
		ImGui::Dummy(ImVec2(96.0f * em, 48.0f * em));
		DrawCdArt(ImGui::GetWindowDrawList(), &cd, p, ImVec2(p.x + 96.0f * em, p.y + 48.0f * em));
		if (keys.size() > 1)
			ImGui::TextUnformatted(FormatText(L("%d CDs").c_str(), (int)keys.size()).c_str());
		else
			ImGui::TextUnformatted(cd.title.c_str());
		ImGui::EndDragDropSource();
	}

	std::vector<std::string> AcceptCds()
	{
		std::vector<std::string> keys;
		if (ImGui::BeginDragDropTarget())
		{
			if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(kCdPayload))
				keys = KeysOf(payload);
			ImGui::EndDragDropTarget();
		}
		return keys;
	}

	// A slot that takes one CD: the first of a drag.
	std::string AcceptCd()
	{
		const std::vector<std::string> keys = AcceptCds();
		return keys.empty() ? std::string() : keys[0];
	}

	// Character select's music menu offers this CD (a game song with a panel there).
	int CssTrackId(const Cd& cd)
	{
		if (cd.key == kRandomKey) return 0x100;
		if (cd.key == kAutoKey) return 0x200;
		if (cd.mine || cd.catalogIndex < 0) return -1;
		const int id = MusicCatalog::Get(cd.catalogIndex).id;
		return id == 0x100 || id == 0x200 ? -1 : id;
	}

	// The theme's panel colour is see-through; a popup over the busy shelf needs it solid.
	struct SolidPopup
	{
		SolidPopup()
		{
			ImVec4 c = ImGui::GetStyleColorVec4(ImGuiCol_PopupBg);
			c.w = 1.0f;
			ImGui::PushStyleColor(ImGuiCol_PopupBg, c);
			ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);   // the overlay's own see-through setting too
		}
		~SolidPopup() { ImGui::PopStyleVar(); ImGui::PopStyleColor(); }
	};

	// A shelf section's header: chevron, title, count, a rule. Click to open/close.
	bool SectionHeader(const std::string& id, const std::string& title, int count)
	{
		const float em = LabUi::Em();
		UiState& ui = Ui();
		const bool open = !ui.collapsed.count(id);
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const float w = ImGui::GetContentRegionAvail().x;
		const float h = ImGui::GetTextLineHeight() + 10.0f * em;
		ImGui::PushID(id.c_str());
		if (ImGui::InvisibleButton("##section", ImVec2(w, h)))
		{
			if (open) ui.collapsed.insert(id); else ui.collapsed.erase(id);
			SaveSoon();
		}
		const bool hovered = ImGui::IsItemHovered();
		ImGui::PopID();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		if (hovered)
			draw->AddRectFilled(p, ImVec2(p.x + w, p.y + h), LabUi::RowHover(0.6f), 5.0f * em);
		const float cy = p.y + h * 0.5f, c = 4.0f * em;
		const ImVec2 cc(p.x + 8.0f * em, cy);
		if (open)
			draw->AddTriangleFilled(ImVec2(cc.x - c, cc.y - c * 0.5f), ImVec2(cc.x + c, cc.y - c * 0.5f), ImVec2(cc.x, cc.y + c * 0.7f), LabUi::Soft());
		else
			draw->AddTriangleFilled(ImVec2(cc.x - c * 0.5f, cc.y - c), ImVec2(cc.x - c * 0.5f, cc.y + c), ImVec2(cc.x + c * 0.7f, cc.y), LabUi::Soft());
		const float ty = cy - ImGui::GetFontSize() * 0.5f;
		draw->AddText(ImVec2(p.x + 18.0f * em, ty), LabUi::Text(), title.c_str());
		char num[16];
		sprintf_s(num, "%d", count);
		const float tx = p.x + 18.0f * em + ImGui::CalcTextSize(title.c_str()).x + 8.0f * em;
		draw->AddText(ImVec2(tx, ty), LabUi::Faint(), num);
		const float lx = tx + ImGui::CalcTextSize(num).x + 10.0f * em;
		if (lx < p.x + w - 4.0f * em)
			draw->AddLine(ImVec2(lx, cy), ImVec2(p.x + w - 4.0f * em, cy), LabUi::Line());
		return open;
	}
}

bool JukeboxWindow::s_pickMode = false;

namespace
{
	// Test commands (TestLink, dev builds): what a click would do, for focus-free tests.
	int g_testPlaylist = -1;          // "ui.jbplaylist <n>"
	std::vector<int> g_testSelect;    // "ui.jbselect <pos,pos,...>"
	bool g_testSelectNow = false;
	int g_testRename = -1;            // "ui.jbrename <n>"
	std::string g_testCd;             // "ui.jbcd <key> [dB]"
	float g_testCdDraft = -1000.0f;

	void RegisterWindowTestCommands()
	{
		static bool s_done = false;
		if (s_done || !TestLink::Active()) return;
		s_done = true;
		TestLink::RegisterCommand("ui.jbplaylist", [](const std::string& a) { g_testPlaylist = atoi(a.c_str()); });
		TestLink::RegisterCommand("ui.jbselect", [](const std::string& a) {
			g_testSelect.clear();
			size_t at = 0;
			while (at < a.size())
			{
				const size_t comma = a.find(',', at);
				g_testSelect.push_back(atoi(a.substr(at, comma == std::string::npos ? std::string::npos : comma - at).c_str()));
				if (comma == std::string::npos) break;
				at = comma + 1;
			}
			g_testSelectNow = true;
		});
		TestLink::RegisterCommand("ui.jbrename", [](const std::string& a) { g_testRename = atoi(a.c_str()); });
		// "ui.jbcd <cd key> [dB]": that CD's options open (as a right-click on it), its volume
		// slider moved to dB when given.
		TestLink::RegisterCommand("ui.jbcd", [](const std::string& a) {
			const size_t sp = a.find(' ');
			g_testCd = a.substr(0, sp);
			g_testCdDraft = sp == std::string::npos ? -1000.0f : (float)atof(a.c_str() + sp + 1);
		});
	}
}

void JukeboxWindow::SetPickMode(bool pick) { s_pickMode = pick; }

JukeboxWindow::JukeboxWindow(const std::string& windowTitle, bool windowClosable, ImGuiWindowFlags windowFlags)
	: IWindow(windowTitle, windowClosable, windowFlags)
{
}

void JukeboxWindow::BeforeDraw()
{
	const ImVec2 display = ImGui::GetIO().DisplaySize;
	const ImVec2 size((std::min)(1180.0f, display.x * 0.9f), (std::min)(760.0f, display.y * 0.88f));
	ImGui::SetNextWindowSize(size, ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowPos(ImVec2((display.x - size.x) * 0.5f, (display.y - size.y) * 0.5f), ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowSizeConstraints(ImVec2(700, 460), ImVec2(4000, 4000));
}

void JukeboxWindow::Draw()
{
	LabUi::Scope look;
	PollDialogs();
	GetMusicManager().PollPlaylistJobs();
	if (!IsInitialized())
	{
		LabUi::Hint(L("Loading the Jukebox...").c_str());
		return;
	}
	UiState& ui = Ui();
	RegisterWindowTestCommands();
	if (g_testPlaylist >= 0)
	{
		ui.selectedPlaylist = g_testPlaylist;
		g_testPlaylist = -1;
	}
	if (ui.selectedPlaylist < 0 || ui.selectedPlaylist >= (int)Playlists().size())
		ui.selectedPlaylist = 0;
	if (g_testSelectNow)
	{
		g_testSelectNow = false;
		m_itemSel = std::set<int>(g_testSelect.begin(), g_testSelect.end());
		m_itemSelFor = ui.selectedPlaylist;
		m_itemAnchor = g_testSelect.empty() ? -1 : g_testSelect.back();
	}
	if (g_testRename >= 0 && g_testRename < (int)Playlists().size())
	{
		m_plRename = g_testRename;
		m_openPlRename = true;
		strncpy_s(m_plRenameBuf, Playlists()[g_testRename].name.c_str(), _TRUNCATE);
		g_testRename = -1;
	}
	if (!g_testCd.empty())
	{
		OpenOptions(g_testCd);
		m_volumeFor = g_testCd;
		m_volumeDraft = g_testCdDraft > -999.0f ? g_testCdDraft : SongVolumeDb(g_testCd);
		g_testCd.clear();
	}

	const float em = LabUi::Em();
	m_now = NowPlayingState();
	m_paused = JukeboxPlayer::IsPaused();
	// Character select's pick mode follows character select: it starts when character select
	// does with the Jukebox already open (or the Jukebox is opened during it any other way),
	// once per character select, so "Done" keeps it off until the next one (Kam 2026-12-15:
	// the Jukebox left open into character select never switched).
	static bool s_cssSeen = false;
	static int s_lastDrawn = -10;
	if (ImGui::GetFrameCount() - s_lastDrawn > 1) s_cssSeen = false;   // just opened: as if it started now
	s_lastDrawn = ImGui::GetFrameCount();
	// Character select itself, not just its music menu still being in memory: that stays
	// built after it (into training, Kam 2026-12-15), which left the mode on.
	const bool inCss = MusicCatalog::MenuReady() && g_gameVals.pGameState && *g_gameVals.pGameState == GameState_CharacterSelectionScreen;
	if (inCss && !s_cssSeen) s_pickMode = true;
	s_cssSeen = inCss;
	if (s_pickMode && !inCss)
		s_pickMode = false;   // character select is over
	if (s_pickMode)
		DrawPickBanner();
	DrawSharingStrip();
	{
		std::string shareMessage;
		if (MusicShare::ConsumeMessage(shareMessage))
			m_message = shareMessage;
	}
	// Now playing and the footer take what they took last frame (measured below), so the
	// halves above end exactly where they start: a guess a few pixels short made the whole
	// window scroll under the mouse wheel (Kam 2026-12-20: the footer moved up and down).
	const float bottomH = m_bottomH > 0.0f ? m_bottomH : 74.0f * em + 16.0f * em + ImGui::GetFrameHeight() * 2.0f + 26.0f * em;
	const float h = (std::max)(140.0f * em, ImGui::GetContentRegionAvail().y - bottomH - 1.0f);
	const float w = ImGui::GetContentRegionAvail().x;
	const float bar = 8.0f * em;
	const float left = (std::max)(220.0f * em, (std::min)(w - 260.0f * em, (w - bar) * ui.split));
	DrawShelf(left, h);
	// The divider: drag to give either half more room.
	ImGui::SameLine(0.0f, 0.0f);
	const ImVec2 bp = ImGui::GetCursorScreenPos();
	ImGui::InvisibleButton("##jb_split", ImVec2(bar, h));
	if (ImGui::IsItemActive())
	{
		ui.split = (std::min)(0.85f, (std::max)(0.2f, ui.split + ImGui::GetIO().MouseDelta.x / (w - bar)));
		SaveSoon();
	}
	if (ImGui::IsItemHovered() || ImGui::IsItemActive())
		ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
	ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(bp.x + bar * 0.5f - 1.0f, bp.y + 12.0f * em), ImVec2(bp.x + bar * 0.5f + 1.0f, bp.y + h - 12.0f * em),
		ImGui::IsItemHovered() || ImGui::IsItemActive() ? LabUi::Accent() : LabUi::Line());
	ImGui::SameLine(0.0f, 0.0f);
	DrawRightPane(w - left - bar, h);
	const float bottomFrom = ImGui::GetCursorPosY();
	DrawNowPlaying();
	DrawFooter();
	m_bottomH = ImGui::GetCursorPosY() - bottomFrom;
	DrawCdPopup();
	DrawMultiMenu();
	JukeboxCdComposer::Draw(m_message);
	JukeboxImportDialog::Draw(m_message);
	DrawConfirmModals();
	// A drag of playlist rows is over (dropped or let go anywhere).
	if (!ImGui::GetDragDropPayload())
	{
		m_itemDragList = -1;
		m_itemDragPos.clear();
	}
}

// ---- the shelf ---------------------------------------------------------------------------

void JukeboxWindow::DrawShelf(float width, float height)
{
	const float em = LabUi::Em();
	UiState& ui = Ui();
	ImGui::BeginChild("##jb_shelf", ImVec2(width, height), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
	LabUi::BeginCard("##jb_shelf_card", 0.0f, height - 2.0f, -1.0f, false);
	// Three shelves; what others shared is a section of the user's songs (2026-12-15).
	static const char* const kShelves[] = { "All", "Vanilla OST", "Custom OST" };
	const char* shelves[3] = { L(kShelves[0]).c_str(), L(kShelves[1]).c_str(), L(kShelves[2]).c_str() };
	int shelf = (std::min)(2, (std::max)(0, ui.shelf));
	if (LabUi::Segment("##jb_shelfseg", shelves, 3, &shelf) || shelf != ui.shelf)
	{
		ui.shelf = shelf;
		SaveSoon();
	}

	// Search, then adding songs and folders.
	const std::string add = L("Add songs..."), folder = L("New folder");
	const float buttonsW = ImGui::CalcTextSize(add.c_str()).x + ImGui::CalcTextSize(folder.c_str()).x + 90.0f * em;
	ImGui::SetNextItemWidth((std::max)(80.0f * em, ImGui::GetContentRegionAvail().x - buttonsW));
	ImGui::InputTextWithHint("##jb_search", L("Search CDs...").c_str(), m_search, sizeof(m_search));
	ImGui::SameLine(0.0f, 6.0f * em);
	ImGui::BeginDisabled(NativeFileDialog::IsOpen());
	if (LabUi::IconTextButton("##jb_add", LabUi::Icon_Plus, add.c_str()))
	{
		NativeFileDialog::Request request;
		request.title = "Add songs to the Jukebox";
		request.filters.push_back({ AudioDecode::FilterDescription(), AudioDecode::FilterPattern() });
		request.allowMultiple = true;
		NativeFileDialog::Open(kAddSongsOwner, request);
	}
	ImGui::EndDisabled();
	LabUi::ItemTip(L("Copies songs into the Jukebox's songs folder (so they stay even if you move the originals) and converts them. Every format the mod can read works, not only MP3.").c_str());
	ImGui::SameLine(0.0f, 6.0f * em);
	if (LabUi::IconTextButton("##jb_folder", LabUi::Icon_Grid, folder.c_str()))
	{
		const int f = AddFolder(L("New folder"));
		m_folderEditFor = f;
		strncpy_s(m_folderEdit, L("New folder").c_str(), _TRUNCATE);
	}
	LabUi::ItemTip(L("A folder to sort your songs into: drag your CDs onto its title.").c_str());

	ImGui::BeginChild("##jb_grid", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);
	m_orderNow.clear();
	const std::string filter = Lower(m_search);
	const std::vector<Cd>& cds = Cds();
	auto matches = [&](const Cd& cd) { return filter.empty() || Lower(cd.title).find(filter) != std::string::npos; };
	int shown = 0;
	if (ui.shelf != 2)
	{
		// The game's soundtrack, by section, in the game's order.
		std::vector<std::string> order;
		std::map<std::string, std::vector<int>> sections;
		for (int i = 0; i < (int)cds.size(); ++i)
			if (!cds[i].mine && !cds[i].shared && matches(cds[i]) && (cds[i].key != kAutoKey || s_pickMode))   // Auto: character select's only
			{
				if (!sections.count(cds[i].category)) order.push_back(cds[i].category);
				sections[cds[i].category].push_back(i);
			}
		for (const std::string& s : order)
		{
			DrawShelfSection("ost_" + s, L(s), sections[s], -1);
			shown += (int)sections[s].size();
		}
	}
	if (ui.shelf != 1)
	{
		// The user's songs: each folder, then the ones in none.
		const std::vector<Folder>& folders = Folders();
		std::vector<std::vector<int>> inFolder(folders.size());
		std::vector<int> loose, sharedWithYou;
		for (int i = 0; i < (int)cds.size(); ++i)
		{
			if ((!cds[i].mine && !cds[i].shared) || !matches(cds[i])) continue;
			const int f = FolderOf(cds[i].key);
			if (f >= 0) inFolder[f].push_back(i);
			else if (InSharedWithYou(cds[i].key)) sharedWithYou.push_back(i);
			else loose.push_back(i);
		}
		for (int f = 0; f < (int)folders.size(); ++f)
		{
			if (!filter.empty() && inFolder[f].empty())
				continue;   // searching: only what has a match
			DrawShelfSection("folder_" + folders[f].name, folders[f].name, inFolder[f], f);
			shown += (int)inFolder[f].size();
		}
		// What other players shared: there only while it holds something; CDs can be moved out
		// of it (into a folder, or with the songs in none) but not into it.
		if (!sharedWithYou.empty())
		{
			DrawShelfSection("sharedwithyou", L("Shared with you"), sharedWithYou, -3);
			shown += (int)sharedWithYou.size();
		}
		if (filter.empty() || !loose.empty())
			DrawShelfSection("mine", folders.empty() ? L("Your songs") : L("Your songs (no folder)"), loose, -2);
		shown += (int)loose.size();
	}
	if (shown == 0 && !filter.empty())
		LabUi::Hint(L("No CD has that in its name.").c_str());
	// A click on the shelf's empty space (or Escape) clears the selection.
	if (ImGui::IsWindowHovered() && !ImGui::IsAnyItemHovered() && ImGui::IsMouseReleased(ImGuiMouseButton_Left)
			&& ImGui::GetIO().MouseDragMaxDistanceSqr[0] < 36.0f)
		m_selected.clear();
	// Keys: Escape clears the selection, Ctrl+A selects every CD shown, Delete asks to delete
	// the selected songs of the user's (the game's own cannot be deleted).
	if (ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows) && !ImGui::GetIO().WantTextInput)
	{
		if (ImGui::IsKeyPressed(ImGuiKey_Escape))
			m_selected.clear();
		if (ImGui::GetIO().KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_A))
			m_selected = std::set<std::string>(m_orderNow.begin(), m_orderNow.end());
		if (!m_selected.empty() && ImGui::IsKeyPressed(ImGuiKey_Delete))
		{
			std::vector<std::string> theirs;
			for (const std::string& k : SelectedInOrder())
				if (const Cd* c = FindCd(k)) if (c->mine || c->shared) theirs.push_back(k);
			if (theirs.empty()) m_message = L("Only your own songs can be deleted; the game's stay.");
			else AskDelete(theirs);
		}
	}
	m_lastOrder = m_orderNow;
	ImGui::EndChild();
	LabUi::EndCard();
	ImGui::EndChild();
}

// One collapsible section of CDs. folder: >= 0 a folder of the user's (renamable, a drop
// target), -2 the user's songs in no folder (a drop target too), -1 a soundtrack section.
void JukeboxWindow::DrawShelfSection(const std::string& id, const std::string& title, const std::vector<int>& cds, int folder)
{
	// The whole section (its title, its CDs and the space between them) takes a dropped CD:
	// one of the user's songs goes into that folder; the game's sections and the game's songs
	// say why they cannot.
	ImGui::BeginGroup();
	DrawShelfSectionBody(id, title, cds, folder);
	ImGui::EndGroup();
	const ImGuiPayload* drag = ImGui::GetDragDropPayload();
	if (!drag || !drag->IsDataType(kCdPayload))
		return;
	const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
	if (!ImGui::IsMouseHoveringRect(a, b) || !ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem))
		return;
	const std::vector<std::string> keys = KeysOf(drag);
	// "Your songs (no folder)" takes CDs out of their folders; CDs in none have nowhere to go,
	// so it only lights up for a drag that would change something (and says what it did).
	if (folder == -2)
	{
		bool inFolder = false;
		for (const std::string& k : keys) inFolder = inFolder || FolderOf(k) >= 0 || InSharedWithYou(k);
		if (!inFolder)
			return;
	}
	bool mine = !keys.empty();
	for (const std::string& k : keys) { const Cd* c = FindCd(k); mine = mine && c && (c->mine || c->shared); }
	const bool ok = mine && folder != -1 && folder != -3;
	ImDrawList* draw = ImGui::GetWindowDrawList();
	const float em = LabUi::Em();
	draw->AddRect(ImVec2(a.x - 2.0f * em, a.y - 2.0f * em), ImVec2(b.x + 2.0f * em, b.y + 2.0f * em), ok ? LabUi::Accent() : LabUi::Bad(), 6.0f * em, 0, 2.0f);
	if (!ok)
		ImGui::SetTooltip("%s", folder == -3 ? L("Songs other players shared come here by themselves; nothing can be put in it. You can move them out of it, to sort them.").c_str()
			: folder == -1 ? L("This is a Vanilla OST section: it only holds the game's own songs, so CDs cannot be put in it. Drop your songs on one of your folders.").c_str()
			: L("Only your own songs go in folders; the game's songs stay in the Vanilla OST.").c_str());
	else
		ImGui::SetTooltip("%s", keys.size() > 1 ? FormatText(L("Put %d CDs in \"%s\"").c_str(), (int)keys.size(), title.c_str()).c_str()
			: FormatText(L("Put it in \"%s\"").c_str(), title.c_str()).c_str());
	if (ImGui::IsMouseReleased(ImGuiMouseButton_Left))
	{
		if (ok)
		{
			for (const std::string& k : keys) MoveToFolder(k, folder >= 0 ? folder : -1);
			m_message = keys.size() > 1 ? FormatText(L("Put %d CDs in \"%s\".").c_str(), (int)keys.size(), title.c_str())
				: FormatText(L("Put \"%s\" in \"%s\".").c_str(), TitleOf(keys[0]).c_str(), title.c_str());
		}
		else
			m_message = folder == -3 ? L("Nothing can be put in \"Shared with you\": shared songs come there by themselves.")
				: folder == -1 ? L("CDs cannot go in a Vanilla OST section: drop your songs on one of your folders.") : L("Only your own songs go in folders.");
	}
}

void JukeboxWindow::DrawShelfSectionBody(const std::string& id, const std::string& title, const std::vector<int>& cds, int folder)
{
	const float em = LabUi::Em();
	const bool open = SectionHeader(id, title, (int)cds.size());
	if (folder >= 0)
	{
		ImGui::PushID(id.c_str());
		if (ImGui::BeginPopupContextItem("##folder_menu"))
		{
			if (m_folderEditFor != folder)
			{
				m_folderEditFor = folder;
				strncpy_s(m_folderEdit, title.c_str(), _TRUNCATE);
			}
			ImGui::SetNextItemWidth(180.0f * em);
			if (ImGui::InputText("##rename", m_folderEdit, sizeof(m_folderEdit), ImGuiInputTextFlags_EnterReturnsTrue))
			{
				RenameFolder(folder, m_folderEdit);
				ImGui::CloseCurrentPopup();
			}
			if (LabUi::Button(L("Rename").c_str()))
			{
				RenameFolder(folder, m_folderEdit);
				ImGui::CloseCurrentPopup();
			}
			ImGui::SameLine();
			if (LabUi::Button(L("Export...").c_str(), false, FileBusy() || NativeFileDialog::IsOpen()))
			{
				AskExport((int)FileScope::Folder, folder, std::string(), title);
				ImGui::CloseCurrentPopup();
			}
			ImGui::SameLine();
			if (LabUi::Button(L("Delete folder").c_str()))
			{
				RemoveFolder(folder);
				ImGui::CloseCurrentPopup();
			}
			LabUi::ItemTip(L("Its songs stay, in no folder.").c_str());
			ImGui::EndPopup();
		}
		ImGui::PopID();
		LabUi::ItemTip(L("Drag your CDs anywhere onto this folder to put them in it. Right-click its title to rename or delete it.").c_str());
	}
	if (!open)
		return;
	if (cds.empty())
	{
		if (m_search[0])
			return;   // nothing in it matches the search
		LabUi::Hint(folder >= 0 ? L("Empty: drag your CDs here.").c_str()
			: folder == -2 ? L("No songs of yours yet. \"Add songs...\" brings them in.").c_str() : "");
		return;
	}
	const float gap = 6.0f * em;
	const float avail = ImGui::GetContentRegionAvail().x;
	const int columns = (std::max)(1, (int)((avail + gap) / (150.0f * em + gap)));
	const float cellW = (avail - gap * (columns - 1)) / columns;
	const float artH = (cellW - 8.0f * em) * 0.5f;
	// Every tile in the section is as tall as its longest name and note need (names wrap).
	const float textW = cellW - 12.0f * em;
	// Wrapping every name is the costly part of the shelf: measured again only when the
	// section, its width or its CDs change, or every half second (a replacement's note).
	struct Lines { float textW = 0.0f; size_t count = 0, first = 0; int frame = -1000, lines = 1; };
	static std::map<std::string, Lines> s_lines;
	Lines& cached = s_lines[id];
	const int frame = ImGui::GetFrameCount();
	const size_t first = cds.empty() ? 0 : (size_t)cds.front() * 31 + (size_t)cds.back();
	if (cached.textW != textW || cached.count != cds.size() || cached.first != first || frame - cached.frame > 30)
	{
		int lines = 1;
		for (int i : cds)
		{
			const Cd& cd = Cds()[i];
			int n = (int)WrapLines(cd.title, textW).size();
			if (!cd.mine && !PlaysInsteadOf(cd.key).empty()) n += 1;
			lines = (std::max)(lines, (std::min)(5, n));
		}
		cached = Lines{ textW, cds.size(), first, frame, lines };
	}
	const float cellH = artH + ImGui::GetTextLineHeight() * cached.lines + 14.0f * em;
	// Rows out of sight are only room (their CDs still count for Shift-click runs); not while
	// something is dragged, so the tile it comes from is always there.
	const bool dragging = ImGui::GetDragDropPayload() != nullptr;
	for (size_t row = 0; row * columns < cds.size(); ++row)
	{
		const size_t from = row * columns, to = (std::min)(cds.size(), from + columns);
		const ImVec2 at = ImGui::GetCursorScreenPos();
		if (!dragging && !ImGui::IsRectVisible(at, ImVec2(at.x + avail, at.y + cellH)))
		{
			for (size_t k = from; k < to; ++k)
				m_orderNow.push_back(Cds()[cds[k]].key);
			ImGui::Dummy(ImVec2(avail, cellH));
			continue;
		}
		for (size_t k = from; k < to; ++k)
		{
			if (k != from)
				ImGui::SameLine(0.0f, gap);
			DrawCdTile(cds[k], cellW, cellH);
		}
	}
	ImGui::Dummy(ImVec2(1.0f, 4.0f * em));
}

void JukeboxWindow::DrawPickBanner()
{
	const float em = LabUi::Em();
	LabUi::BeginCard("##jb_pick", 0.0f, 0.0f, -1.0f, false);
	ImGui::AlignTextToFramePadding();
	ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Gold()), "%s", L("Picking the song for character select").c_str());
	ImGui::SameLine();
	ImGui::TextDisabled("%s", L("double-click a CD to pick it (the gold one is picked now); the star makes one the default").c_str());
	(void)em;   // no "Done": the mode lasts exactly as long as character select does
	LabUi::EndCard();
}

void JukeboxWindow::ClickSelect(const std::string& key)
{
	const ImGuiIO& io = ImGui::GetIO();
	if (io.KeyShift && !m_anchor.empty())
	{
		auto a = std::find(m_lastOrder.begin(), m_lastOrder.end(), m_anchor);
		auto b = std::find(m_lastOrder.begin(), m_lastOrder.end(), key);
		if (a != m_lastOrder.end() && b != m_lastOrder.end())
		{
			if (!io.KeyCtrl) m_selected.clear();
			if (a > b) std::swap(a, b);
			for (auto it = a; it <= b; ++it) m_selected.insert(*it);
			return;
		}
	}
	if (io.KeyCtrl)
	{
		if (!m_selected.erase(key)) m_selected.insert(key);
	}
	else
	{
		const bool only = m_selected.size() == 1 && m_selected.count(key);
		m_selected.clear();
		if (!only) m_selected.insert(key);   // a second click on the only selected CD unselects it
	}
	m_anchor = key;
}

void JukeboxWindow::PickForCss(const std::string& key)
{
	const Cd* cd = FindCd(key);
	if (!cd) return;
	const int id = CssTrackId(*cd);
	if (id >= 0 && MusicCatalog::MenuReady() && MusicCatalog::Select(id, true))
	{
		m_message = FormatText(L("Character select will play %s.").c_str(), cd->title.c_str());
		return;
	}
	m_notPickable = key;
	m_openNotPickable = true;
}

void JukeboxWindow::DrawCdTile(int cdIndex, float cellW, float cellH)
{
	const float em = LabUi::Em();
	const Cd& cd = Cds()[cdIndex];
	ImGui::PushID(cd.key.c_str());
	const ImVec2 pos = ImGui::GetCursorScreenPos();
	ImGui::InvisibleButton("##cd", ImVec2(cellW, cellH), ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight);
	const bool hovered = ImGui::IsItemHovered();
	const float gearSide = 20.0f * em;
	const ImVec2 gearMin(pos.x + cellW - gearSide - 6.0f * em, pos.y + 6.0f * em), gearMax(gearMin.x + gearSide, gearMin.y + gearSide);
	const bool onGear = hovered && ImGui::IsMouseHoveringRect(gearMin, gearMax);
	const ImVec2 playMin(pos.x + 6.0f * em, pos.y + 6.0f * em), playMax(playMin.x + gearSide, playMin.y + gearSide);
	const bool onPlay = hovered && ImGui::IsMouseHoveringRect(playMin, playMax);
	const bool canPlay = CanPlay(cd.key);
	// The star: character select's default song, on the CDs its music menu offers.
	const int cssId = CssTrackId(cd);
	const bool isDefault = cssId >= 0 && cssId == MusicCatalog::DefaultTrack();
	const ImVec2 starMin(gearMin.x - gearSide - 4.0f * em, gearMin.y), starMax(gearMin.x - 4.0f * em, gearMax.y);
	const bool onStar = hovered && cssId >= 0 && ImGui::IsMouseHoveringRect(starMin, starMax);
	m_orderNow.push_back(cd.key);
	const bool selected = m_selected.count(cd.key) != 0;
	const bool click = hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Left) && ImGui::GetIO().MouseDragMaxDistanceSqr[0] < 36.0f;
	// One click selects (Ctrl adds or takes away, Shift selects a run); double-click plays it
	// (or, picking for character select, picks it); right-click or the gear: its options.
	if (click && onGear)
		OpenOptions(cd.key);
	else if (click && onStar)
		MusicCatalog::SetDefaultTrack(isDefault ? -1 : cssId);
	else if (click && onPlay)
	{
		// The CD playing: pause / resume. Any other: play it.
		if (m_now.key == cd.key) JukeboxPlayer::SetPaused(!m_paused);
		else if (canPlay) PlayOrAsk(cd.key);
	}
	else if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
	{
		if (s_pickMode) PickForCss(cd.key);
		else PlayOrAsk(cd.key);
	}
	else if (click)
		ClickSelect(cd.key);
	// Right-click on a CD of a selection of several: the selection's menu (what can be done to
	// all of them at once). The gear stays this one CD's own options.
	if (hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Right))
	{
		if (selected && m_selected.size() > 1) m_openMulti = true;
		else OpenOptions(cd.key);
	}
	{
		// A drag carries the whole selection when the CD is part of it.
		std::vector<std::string> keys{ cd.key };
		if (selected && m_selected.size() > 1)
			for (const std::string& k : m_lastOrder)
				if (k != cd.key && m_selected.count(k)) keys.push_back(k);
		CdDragSource(cd, keys);
	}
	if (ImGui::IsItemVisible())
	{
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const bool picked = s_pickMode && cssId >= 0 && cssId == MusicCatalog::SelectedId();
		draw->AddRectFilled(pos, ImVec2(pos.x + cellW, pos.y + cellH), selected ? LabUi::Accent(0.28f) : hovered ? LabUi::RowHover() : LabUi::Row(), 6.0f * em);
		if (selected || picked)
			draw->AddRect(pos, ImVec2(pos.x + cellW, pos.y + cellH), picked ? LabUi::Gold() : LabUi::Accent(), 6.0f * em, 0, 1.5f * em);
		const float artH = (cellW - 8.0f * em) * 0.5f;
		const ImVec2 artMin(pos.x + 4.0f * em, pos.y + 4.0f * em), artMax(pos.x + cellW - 4.0f * em, pos.y + 4.0f * em + artH);
		DrawCdArt(draw, &cd, artMin, artMax);
		// The CD playing right now: outlined, with its clock and progress along the picture's foot.
		if (m_now.key == cd.key)
		{
			draw->AddRect(pos, ImVec2(pos.x + cellW, pos.y + cellH), LabUi::Good(), 6.0f * em, 0, 2.0f * em);
			NowStrip(draw, artMin, artMax, m_now, m_paused);
		}
		// Asked the party's owner to play it: marked until they answer (a moment after).
		const MusicShare::Asked asked = MusicShare::SuggestionState(cd.key);
		if (asked != MusicShare::Asked::None)
		{
			const std::string tag = asked == MusicShare::Asked::Waiting ? L("Requested") : asked == MusicShare::Asked::Queued ? L("Up next")
				: asked == MusicShare::Asked::Played ? L("Playing it") : L("Passed");
			const ImU32 col = asked == MusicShare::Asked::Waiting ? LabUi::Gold() : asked == MusicShare::Asked::Declined ? LabUi::Faint() : LabUi::Good();
			const ImVec2 ts = ImGui::CalcTextSize(tag.c_str());
			const ImVec2 b0(artMin.x + 3.0f * em, artMax.y - ts.y - 7.0f * em), b1(b0.x + ts.x + 10.0f * em, artMax.y - 3.0f * em);
			draw->AddRectFilled(b0, b1, IM_COL32(15, 15, 20, 225), 4.0f * em);
			draw->AddRect(b0, b1, col, 4.0f * em);
			draw->AddText(ImVec2(b0.x + 5.0f * em, b0.y + 2.0f * em), col, tag.c_str());
		}
		// Its own volume, when it is not the original's: a small speaker and the dB in the picture's
		// top-right corner (the gear takes that corner while the tile is hovered).
		if (!hovered)
		{
			const float vol = CdVolumeDb(cd);
			if (vol != 0.0f)
			{
				const std::string text = DbText(vol);
				const ImVec2 ts = ImGui::CalcTextSize(text.c_str());
				const float icon = ts.y;
				const ImVec2 b1(artMax.x - 3.0f * em, artMin.y + ts.y + 7.0f * em), b0(b1.x - ts.x - icon - 12.0f * em, artMin.y + 3.0f * em);
				draw->AddRectFilled(b0, b1, IM_COL32(15, 15, 20, 225), 4.0f * em);
				LabUi::DrawIcon(draw, LabUi::Icon_Volume, ImVec2(b0.x + 4.0f * em + icon * 0.5f, (b0.y + b1.y) * 0.5f), icon, LabUi::Gold());
				draw->AddText(ImVec2(b0.x + 7.0f * em + icon, b0.y + 2.0f * em), LabUi::Gold(), text.c_str());
			}
		}
		float y = pos.y + 4.0f * em + artH + 5.0f * em;
		y += DrawCentered(draw, WrapLines(cd.title, cellW - 12.0f * em), pos.x, cellW, y, hovered ? LabUi::Text() : LabUi::Soft());
		// What plays in this game song's place, under its name rather than over the picture.
		if (!cd.mine)
		{
			int via = -1;
			const std::string instead = PlaysInsteadOf(cd.key, &via);
			if (!instead.empty())
			{
				std::vector<std::string> note = WrapLines("> " + (via >= 0 ? Playlists()[via].name : TitleOf(instead)), cellW - 12.0f * em);
				if (note.size() > 1) { note.resize(1); note[0] += "..."; }
				DrawCentered(draw, note, pos.x, cellW, y, HasConflict(cd.key) ? LabUi::Bad() : LabUi::Gold());
			}
		}
		if (cssId >= 0 && (hovered || isDefault))
		{
			draw->AddRectFilled(starMin, starMax, onStar ? LabUi::FieldHover() : LabUi::Field(0.9f), 5.0f * em);
			LabUi::DrawIcon(draw, isDefault ? LabUi::Icon_StarFilled : LabUi::Icon_Star, ImVec2((starMin.x + starMax.x) * 0.5f, (starMin.y + starMax.y) * 0.5f),
				gearSide * 0.66f, isDefault ? LabUi::Gold() : LabUi::Text());
		}
		if (hovered)
		{
			draw->AddRectFilled(gearMin, gearMax, onGear ? LabUi::FieldHover() : LabUi::Field(0.9f), 5.0f * em);
			LabUi::DrawIcon(draw, LabUi::Icon_Settings, ImVec2((gearMin.x + gearMax.x) * 0.5f, (gearMin.y + gearMax.y) * 0.5f), gearSide * 0.62f, LabUi::Text());
			draw->AddRectFilled(playMin, playMax, onPlay && canPlay ? LabUi::FieldHover() : LabUi::Field(0.9f), 5.0f * em);
			const bool isNow = m_now.key == cd.key;
			LabUi::DrawIcon(draw, isNow && !m_paused ? LabUi::Icon_Pause : LabUi::Icon_Play, ImVec2((playMin.x + playMax.x) * 0.5f, (playMin.y + playMax.y) * 0.5f), gearSide * 0.62f,
				canPlay || isNow ? LabUi::Good() : LabUi::Faint());
			// Short: the rest is in plain sight (the gear, the corners, dragging).
			std::string tip = s_pickMode ? (cssId >= 0 ? L("Double-click to pick it.") : L("Character select cannot play this one; double-click to hear it."))
				: L("Double-click to play it.");
			if (cd.key == kRandomKey)
				tip = L("Random: a different music-menu song each time.") + "\n" + tip;
			else if (cd.key == kAutoKey)
				tip = L("Auto: the stage's own song.") + "\n" + tip;
			else if (!BangHint(cd.key).empty())
				tip = BangHint(cd.key) + "\n" + tip;
			if (onStar)
				ImGui::SetTooltip("%s", isDefault ? L("Character select's default song: it starts on it. Click to stop.").c_str()
					: L("Make this character select's default song: it starts on it, so pressing confirm takes it.").c_str());
			else
			ImGui::SetTooltip("%s", onGear ? L("Options").c_str() : onPlay ? (isNow ? (m_paused ? L("Resume") : L("Pause")).c_str() : canPlay ? L("Play").c_str()
				: L("Not playable yet (converting, or the file is gone).").c_str()) : tip.c_str());
		}
	}
	ImGui::PopID();
}

// ---- the right half: playlists and replacements ------------------------------------------

void JukeboxWindow::DrawRightPane(float width, float height)
{
	UiState& ui = Ui();
	ImGui::BeginChild("##jb_right", ImVec2(width, height), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
	LabUi::BeginCard("##jb_right_card", 0.0f, height - 2.0f, -1.0f, false);
	static const char* const kTabs[] = { "Playlists", "Replacements" };
	const char* tabs[2] = { L(kTabs[0]).c_str(), L(kTabs[1]).c_str() };
	int tab = ui.rightTab == 1 ? 1 : 0;
	if (LabUi::Segment("##jb_righttab", tabs, 2, &tab))
	{
		ui.rightTab = tab;
		SaveSoon();
	}
	if (tab == 0)
		DrawPlaylists(ImGui::GetContentRegionAvail().y);
	else
		DrawReplacements();
	LabUi::EndCard();
	ImGui::EndChild();
}

void JukeboxWindow::DrawPlaylists(float height)
{
	const float em = LabUi::Em();
	UiState& ui = Ui();
	const float avail = ImGui::GetContentRegionAvail().x;
	const float listW = (std::max)(90.0f * em, (std::min)(avail * 0.6f, ui.listWidth * em));
	ImGui::BeginChild("##jb_plist", ImVec2(listW, height), ImGuiChildFlags_None);
	const std::vector<Playlist>& lists = Playlists();
	const float rowW = ImGui::GetContentRegionAvail().x;
	for (int i = 0; i < (int)lists.size(); ++i)
	{
		const Playlist& p = lists[i];
		ImGui::PushID(i);
		const bool sel = i == ui.selectedPlaylist;
		const bool every = EveryMatchPlaylist() == i;
		const std::string name = p.autoKind ? L(p.name.c_str()) : p.name;
		std::string sub;
		if (!p.playsFor.empty())
			sub = FormatText(L("for %s").c_str(), TitleOf(p.playsFor[0]).c_str()) + (p.playsFor.size() > 1 ? FormatText(" +%d", (int)p.playsFor.size() - 1) : "");
		if (every)
			sub = sub.empty() ? L("every match") : L("every match") + ", " + sub;
		if (sub.empty())
			sub = L("plays nowhere yet");
		const float playSide = ImGui::GetFrameHeight();
		const std::vector<std::string> nameLines = WrapLines(name, rowW - playSide - 18.0f * em);
		const std::vector<std::string> subLines = WrapLines(sub, rowW - playSide - 18.0f * em);
		const float rowH = ImGui::GetTextLineHeight() * (nameLines.size() + subLines.size()) + 12.0f * em;
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		if (ImGui::InvisibleButton("##pl", ImVec2(rowW - playSide - 4.0f * em, rowH)))
		{
			ui.selectedPlaylist = i;
			SaveSoon();
		}
		const bool hovered = ImGui::IsItemHovered();
		if (hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Right))
			ImGui::OpenPopup("##pl_menu");
		const std::vector<std::string> droppedKeys = AcceptCds();
		const bool fromItself = m_itemDragList == i;   // its own rows dropped on its name: nothing to do
		for (const std::string& dropped : droppedKeys)
		{
			if (fromItself)
				break;
			if (p.autoKind)
				m_message = L("A ready-made playlist fills itself from the shelf: drag its own CDs to put them in another order.");
			else if (dropped == kRandomKey || dropped == kAutoKey)
				m_message = L("Random and Auto cannot go in a playlist (Shuffle mixes a playlist up).");
			else
				InsertItem(i, -1, dropped);
		}
		ImDrawList* draw = ImGui::GetWindowDrawList();
		if (sel || hovered)
			draw->AddRectFilled(pos, ImVec2(pos.x + rowW, pos.y + rowH), sel ? LabUi::Field() : LabUi::RowHover(), 5.0f * em);
		if (sel)
			draw->AddRectFilled(pos, ImVec2(pos.x + 2.0f * em, pos.y + rowH), LabUi::Accent());
		float y = pos.y + 5.0f * em;
		for (const std::string& l : nameLines) { draw->AddText(ImVec2(pos.x + 8.0f * em, y), sel ? LabUi::Text() : LabUi::Soft(), l.c_str()); y += ImGui::GetTextLineHeight(); }
		for (const std::string& l : subLines) { draw->AddText(ImVec2(pos.x + 8.0f * em, y), every ? LabUi::Gold() : LabUi::Faint(), l.c_str()); y += ImGui::GetTextLineHeight(); }
		// Play button: the playlist from its first CD, now.
		ImGui::SameLine(0.0f, 4.0f * em);
		ImGui::SetCursorScreenPos(ImVec2(pos.x + rowW - playSide, pos.y + (rowH - playSide) * 0.5f));
		const bool canPlay = !p.items.empty() && (GetMusicManager().IsInMatch() || CanPlay(p.items[0]));
		// The playlist playing: pause / resume.
		const bool playingThis = PlayingPlaylist() == i && !m_now.key.empty();
		if (playingThis)
		{
			if (LabUi::IconButton("##plplay", m_paused ? LabUi::Icon_Play : LabUi::Icon_Pause, playSide, LabUi::Good(), (m_paused ? L("Resume") : L("Pause")).c_str()))
				JukeboxPlayer::SetPaused(!m_paused);
		}
		else if (LabUi::IconButton("##plplay", LabUi::Icon_Play, playSide, canPlay ? LabUi::Good() : LabUi::Faint(),
				p.items.empty() ? L("Drop CDs into it to play it.").c_str() : L("Play this playlist now, from its first CD (or a random one when shuffled).").c_str(), false, !canPlay))
			PlayPlaylistOrAsk(i);
		ImGui::SetCursorScreenPos(ImVec2(pos.x, pos.y + rowH + 3.0f * em));
		ImGui::Dummy(ImVec2(0.0f, 0.0f));
		// Last: duplicating from the menu can move the list this row read from.
		DrawPlaylistMenu(i);
		ImGui::PopID();
	}
	if (LabUi::IconTextButton("##jb_newpl", LabUi::Icon_Plus, L("New playlist").c_str()))
	{
		ui.selectedPlaylist = AddPlaylist(L("New playlist"));
		SaveSoon();
	}
	ImGui::EndChild();
	// The column's edge: drag to make the names wider or narrower.
	ImGui::SameLine(0.0f, 0.0f);
	const ImVec2 bp = ImGui::GetCursorScreenPos();
	const float bar = 8.0f * em;
	ImGui::InvisibleButton("##jb_listsplit", ImVec2(bar, height));
	if (ImGui::IsItemActive())
	{
		ui.listWidth = (std::max)(90.0f, ui.listWidth + ImGui::GetIO().MouseDelta.x / em);
		SaveSoon();
	}
	if (ImGui::IsItemHovered() || ImGui::IsItemActive())
		ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
	ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(bp.x + bar * 0.5f - 0.5f, bp.y + 8.0f * em), ImVec2(bp.x + bar * 0.5f + 0.5f, bp.y + height - 8.0f * em),
		ImGui::IsItemHovered() || ImGui::IsItemActive() ? LabUi::Accent() : LabUi::Line());
	ImGui::SameLine(0.0f, 0.0f);
	ImGui::BeginChild("##jb_pdetail", ImVec2(0.0f, height), ImGuiChildFlags_None);
	DrawPlaylistDetail(ui.selectedPlaylist);
	ImGui::EndChild();
}

void JukeboxWindow::DrawPlaylistDetail(int index)
{
	const float em = LabUi::Em();
	if (index < 0 || index >= (int)Playlists().size())
		return;
	const Playlist& p = Playlists()[index];
	const bool every = EveryMatchPlaylist() == index;

	{
		// Its name; rename and delete beside it (a ready-made one is named and filled by the shelf,
		// only what it plays for is the user's).
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(p.autoKind ? L(p.name.c_str()).c_str() : p.name.c_str());
		if (!p.autoKind)
		{
			const float side = ImGui::GetFrameHeight();
			LabUi::SameLineRight(side * 2.0f + 6.0f * em);
			if (LabUi::IconButton("##jb_renpl", LabUi::Icon_Edit, side, LabUi::Text(), L("Rename this playlist").c_str()))
			{
				m_plRename = index;
				m_openPlRename = true;
				strncpy_s(m_plRenameBuf, p.name.c_str(), _TRUNCATE);
			}
			ImGui::SameLine(0.0f, 6.0f * em);
			if (LabUi::IconButton("##jb_delpl", LabUi::Icon_Trash, side, LabUi::Bad(), L("Delete this playlist. Its songs stay on the shelf.").c_str()))
			{
				m_plDelete = index;
				m_openPlDelete = true;
			}
		}
		else
			LabUi::Hint(FormatText(p.autoKind == 1 ? L("Ready-made: every CD on your shelf (%d). New ones join at the end; drag them into any order.").c_str()
				: p.autoKind == 2 ? L("Ready-made: every song of the game's soundtrack (%d). Drag them into any order.").c_str()
				: L("Ready-made: every song of yours (%d). New ones join at the end; drag them into any order.").c_str(), (int)p.items.size()).c_str());
	}
	{

		// "Plays in place of": a drop box, so it is seen without reading. It lights up while a
		// Vanilla OST song is being dragged anywhere.
		bool dragOst = false;
		if (const ImGuiPayload* drag = ImGui::GetDragDropPayload())
			if (drag->IsDataType(kCdPayload))
				for (const std::string& k : KeysOf(drag)) dragOst = dragOst || k.rfind("ost:", 0) == 0;
		const ImVec2 boxMin = ImGui::GetCursorScreenPos();
		const float boxW = ImGui::GetContentRegionAvail().x;
		const float pad = 8.0f * em;
		ImGui::Dummy(ImVec2(boxW, pad * 0.5f));
		ImGui::Indent(pad);
		ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + boxW - pad * 2.0f);
		{
			const ImVec2 ip = ImGui::GetCursorScreenPos();
			const float lh = ImGui::GetTextLineHeight();
			LabUi::DrawIcon(ImGui::GetWindowDrawList(), LabUi::Icon_Swap, ImVec2(ip.x + lh * 0.5f, ip.y + lh * 0.5f), lh, dragOst ? LabUi::Accent() : LabUi::Soft());
			ImGui::Dummy(ImVec2(lh + 4.0f * em, lh));
			ImGui::SameLine(0.0f, 0.0f);
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(dragOst ? LabUi::Accent() : LabUi::Text()), "%s", L("Plays in place of").c_str());
			// Every match: the one playlist that plays in every match (the rotation), any of them.
			const std::string everyLabel = every ? L("Plays every match") : L("Play every match");
			LabUi::SameLineRight(ImGui::CalcTextSize(everyLabel.c_str()).x + 44.0f * em + pad);
			if (LabUi::IconTextButton("##jb_every", LabUi::Icon_Refresh, everyLabel.c_str(), every))
				SetEveryMatchPlaylist(every ? -1 : index);
			LabUi::ItemTip(every ? L("This playlist plays in every match, moving on to the next CD when a song ends. Click to stop: the game picks the song again (a game song with a playlist or replacement of its own still plays that).").c_str()
				: EveryMatchPlaylist() >= 0 ? FormatText(L("Make this the playlist that plays in every match, moving on to the next CD when a song ends. \"%s\" plays every match now; it stops.").c_str(),
					Playlists()[EveryMatchPlaylist()].name.c_str()).c_str()
				: L("Make this the playlist that plays in every match, moving on to the next CD when a song ends. You can also right-click any playlist.").c_str());
		}
		if (every)
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Gold()), "%s", L("Every match: this playlist plays in every match, its next CD when a song ends.").c_str());
		std::string removeKey;
		if (p.playsFor.empty())
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Faint()), "%s",
				L("Drag a Vanilla OST song here and this playlist plays instead of it (shuffled: a random CD of it each time).").c_str());
		else
		{
			LabUi::BeginChips();
			for (const std::string& k : p.playsFor)
			{
				ImGui::PushID(k.c_str());
				const bool conflict = HasConflict(k);
				if (LabUi::Chip((TitleOf(k) + (conflict ? "  (!)" : "") + "  x").c_str(), true,
						conflict ? L("A replacement also plays for this song; this playlist wins. Click to stop the playlist playing for it.").c_str()
						: L("Click to stop it playing for this song (the game's own plays again).").c_str()))
					removeKey = k;
				ImGui::PopID();
			}
		}
		ImGui::PopTextWrapPos();
		ImGui::Unindent(pad);
		ImGui::Dummy(ImVec2(boxW, pad * 0.5f));
		const ImVec2 boxMax(boxMin.x + boxW, ImGui::GetCursorScreenPos().y - ImGui::GetStyle().ItemSpacing.y * 0.5f);
		{
			ImDrawList* draw = ImGui::GetWindowDrawList();
			if (dragOst)
				draw->AddRectFilled(boxMin, boxMax, LabUi::Accent(0.12f), 6.0f * em);
			// A dashed edge: the look of "drop here".
			const ImU32 edge = dragOst ? LabUi::Accent() : p.playsFor.empty() ? LabUi::Gold(0.8f) : LabUi::Line();
			const float dash = 6.0f * em, gap = 4.0f * em, t = dragOst ? 2.0f * em : 1.2f * em;
			for (float x = boxMin.x; x < boxMax.x; x += dash + gap)
			{
				draw->AddLine(ImVec2(x, boxMin.y), ImVec2((std::min)(x + dash, boxMax.x), boxMin.y), edge, t);
				draw->AddLine(ImVec2(x, boxMax.y), ImVec2((std::min)(x + dash, boxMax.x), boxMax.y), edge, t);
			}
			for (float y = boxMin.y; y < boxMax.y; y += dash + gap)
			{
				draw->AddLine(ImVec2(boxMin.x, y), ImVec2(boxMin.x, (std::min)(y + dash, boxMax.y)), edge, t);
				draw->AddLine(ImVec2(boxMax.x, y), ImVec2(boxMax.x, (std::min)(y + dash, boxMax.y)), edge, t);
			}
		}
		if (ImGui::BeginDragDropTargetCustom(ImRect(boxMin, boxMax), ImGui::GetID("##jb_playsfor")))
		{
			if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(kCdPayload, ImGuiDragDropFlags_AcceptNoDrawDefaultRect))
				for (const std::string& key : KeysOf(payload))
					if (key.rfind("ost:", 0) == 0)
						SetPlaysFor(index, key, true);
			ImGui::EndDragDropTarget();
		}
		if (!removeKey.empty())
			SetPlaysFor(index, removeKey, false);
	}

	static const char* const kOrder[] = { "In order", "Shuffle" };
	static const char* const kEnd[] = { "then loop", "then repeat the last" };
	const char* order[2] = { L(kOrder[0]).c_str(), L(kOrder[1]).c_str() };
	const char* end[2] = { L(kEnd[0]).c_str(), L(kEnd[1]).c_str() };
	int o = p.order == Order::Shuffle ? 1 : 0, e = p.atEnd == AtEnd::Stop ? 1 : 0;
	if (LabUi::Segment("##jb_order", order, 2, &o))
		SetOrder(index, o ? Order::Shuffle : Order::InOrder);
	ImGui::SameLine();
	if (ImGui::GetContentRegionAvail().x < ImGui::CalcTextSize(end[1]).x + ImGui::CalcTextSize(end[0]).x + 40.0f * em)
		ImGui::NewLine();
	if (LabUi::Segment("##jb_end", end, 2, &e))
		SetAtEnd(index, e ? AtEnd::Stop : AtEnd::Loop);

	// The list. Ready-made playlists show every CD too: they can be put in another order (new
	// CDs join at the end) but not added to or taken from. Rows are selected like the shelf's
	// CDs (click, Ctrl adds, Shift a run); a drag carries the selection: within the list it
	// moves them, onto another playlist (its name on the left) it copies them there.
	const bool ready = p.autoKind != 0;
	if (m_itemSelFor != index)
	{
		m_itemSel.clear();
		m_itemAnchor = -1;
		m_itemSelFor = index;
	}
	for (auto it = m_itemSel.begin(); it != m_itemSel.end();)
		it = *it >= (int)p.items.size() ? m_itemSel.erase(it) : std::next(it);
	ImGui::SetNextItemWidth(-1.0f);
	ImGui::InputTextWithHint("##jb_pl_search", L("Search this playlist...").c_str(), m_plSearch, sizeof(m_plSearch));
	const std::string plFilter = Lower(m_plSearch);
	ImGui::BeginChild("##jb_items", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);
	const float rowH = 30.0f * em, rowGap = 3.0f * em;
	std::vector<int> removeAt;
	int dropAt = -2, moveTo = -1;
	std::vector<std::string> dropKeys;
	// A drag over the list shows where it would land: a line between two rows.
	const ImGuiPayload* drag = ImGui::GetDragDropPayload();
	const bool draggingCd = drag && drag->IsDataType(kCdPayload);
	const bool ownRows = draggingCd && m_itemDragList == index;   // this list's own rows: a move
	float lineY = -1.0f;
	bool refuse = false;   // a CD over a ready-made playlist, or Random / Auto
	std::string refuseWhy;
	auto refusal = [&](const std::vector<std::string>& keys) -> std::string {
		if (ownRows) return "";
		if (ready) return L("A ready-made playlist fills itself from the shelf: drag its own CDs to put them in another order.");
		for (const std::string& k : keys)
			if (k == kRandomKey || k == kAutoKey)
				return L("Random and Auto cannot go in a playlist (Shuffle mixes a playlist up).");
		return "";
	};
	// Takes a drop at `at` (an index into the items).
	auto target = [&](int at, float y) {
		const ImGuiDragDropFlags flags = ImGuiDragDropFlags_AcceptBeforeDelivery | ImGuiDragDropFlags_AcceptNoDrawDefaultRect;
		if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(kCdPayload, flags))
		{
			const std::vector<std::string> keys = KeysOf(payload);
			const std::string why = refusal(keys);
			if (!why.empty()) { refuse = true; refuseWhy = why; }
			else
			{
				lineY = y;
				if (payload->IsDelivery())
				{
					if (ownRows) moveTo = at;
					else { dropAt = at; dropKeys = keys; }
				}
			}
		}
	};
	std::vector<int> shown;
	for (int k = 0; k < (int)p.items.size(); ++k)
	{
		const Cd* cd = FindCd(p.items[k]);
		if (plFilter.empty() || Lower(cd ? cd->title : p.items[k]).find(plFilter) != std::string::npos)
			shown.push_back(k);
	}
	const ImVec2 listMin = ImGui::GetCursorScreenPos();
	const float listW = ImGui::GetContentRegionAvail().x;
	bool rowHovered = false;
	for (int k : shown)
	{
		const Cd* cd = FindCd(p.items[k]);
		const std::string itemTitle = cd ? cd->title : p.items[k];
		ImGui::PushID(k);
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const float rowW = ImGui::GetContentRegionAvail().x;
		const bool playing = m_now.key == p.items[k];
		const bool selected = m_itemSel.count(k) != 0;
		ImGui::InvisibleButton("##it", ImVec2(ready ? rowW : rowW - 24.0f * em, rowH), ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight);
		const bool hovered = ImGui::IsItemHovered();
		rowHovered = rowHovered || hovered;
		if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
			PlayOrAsk(p.items[k]);
		else if (hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Left) && ImGui::GetIO().MouseDragMaxDistanceSqr[0] < 36.0f)
			ClickSelectItem(k, shown);
		if (hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Right) && cd)
			OpenOptions(p.items[k]);
		if (ImGui::BeginDragDropSource())
		{
			// The selection when this row is in it, else this row alone.
			std::vector<int> rows;
			if (selected && m_itemSel.size() > 1) rows.assign(m_itemSel.begin(), m_itemSel.end());
			else rows.push_back(k);
			m_itemDragList = index;
			m_itemDragPos = rows;
			std::string data;
			for (int r : rows) { if (!data.empty()) data += '\n'; data += p.items[r]; }
			ImGui::SetDragDropPayload(kCdPayload, data.c_str(), data.size() + 1);
			const ImVec2 dp = ImGui::GetCursorScreenPos();
			ImGui::Dummy(ImVec2(96.0f * em, 48.0f * em));
			DrawCdArt(ImGui::GetWindowDrawList(), cd, dp, ImVec2(dp.x + 96.0f * em, dp.y + 48.0f * em));
			ImGui::TextUnformatted(rows.size() > 1 ? FormatText(L("%d CDs").c_str(), (int)rows.size()).c_str() : itemTitle.c_str());
			ImGui::EndDragDropSource();
		}
		if (ImGui::BeginDragDropTarget())
		{
			const bool upper = ImGui::GetMousePos().y < pos.y + rowH * 0.5f;
			target(upper ? k : k + 1, upper ? pos.y - rowGap * 0.5f : pos.y + rowH + rowGap * 0.5f);
			ImGui::EndDragDropTarget();
		}
		ImDrawList* draw = ImGui::GetWindowDrawList();
		draw->AddRectFilled(pos, ImVec2(pos.x + rowW, pos.y + rowH),
			selected ? LabUi::Accent(0.28f) : playing ? LabUi::Good(0.16f) : hovered ? LabUi::RowHover() : LabUi::Row(), 5.0f * em);
		if (selected)
			draw->AddRect(pos, ImVec2(pos.x + rowW, pos.y + rowH), LabUi::Accent(), 5.0f * em, 0, 1.2f * em);
		const float textY = pos.y + (rowH - ImGui::GetTextLineHeight()) * 0.5f;
		if (playing)
			LabUi::DrawIcon(draw, LabUi::Icon_Play, ImVec2(pos.x + 12.0f * em, pos.y + rowH * 0.5f), ImGui::GetTextLineHeight() * 0.8f, LabUi::Good());
		else
		{
			char num[8];
			sprintf_s(num, "%d", k + 1);
			draw->AddText(ImVec2(pos.x + 6.0f * em, textY), LabUi::Faint(), num);
		}
		const float artW = (rowH - 4.0f * em) * 2.0f;
		DrawCdArt(draw, cd, ImVec2(pos.x + 26.0f * em, pos.y + 2.0f * em), ImVec2(pos.x + 26.0f * em + artW, pos.y + rowH - 2.0f * em));
		const float textX = pos.x + 32.0f * em + artW;
		const float rightW = ready ? 74.0f * em : 96.0f * em;
		LabUi::TextEllipsis(draw, ImVec2(textX, textY), pos.x + rowW - rightW,
			itemTitle.c_str(), cd && !cd->exists ? LabUi::Bad() : playing ? LabUi::Good() : LabUi::Text());
		// The playing one shows its clock where the others say where they come from.
		const std::string right = playing ? JukeboxUi::Time(m_now.played) + (m_now.length > 0.0 ? " / " + JukeboxUi::Time(m_now.length) : std::string())
			: L(cd && cd->mine ? "yours" : "OST");
		const float rw = ImGui::CalcTextSize(right.c_str()).x;
		draw->AddText(ImVec2(pos.x + rowW - (ready ? 8.0f * em : 30.0f * em) - rw, textY), playing ? LabUi::Good() : LabUi::Faint(), right.c_str());
		if (hovered && !drag)
			ImGui::SetTooltip("%s", (itemTitle + "\n" + L("Click to select (Ctrl: add, Shift: a run). Drag to move them, or onto another playlist to copy them there. Double-click to play it.")).c_str());
		if (!ready)
		{
			ImGui::SameLine(0.0f, 0.0f);
			ImGui::SetCursorScreenPos(ImVec2(pos.x + rowW - 22.0f * em, pos.y + (rowH - 18.0f * em) * 0.5f));
			const bool many = selected && m_itemSel.size() > 1;
			if (SmallTrash("##rm", 18.0f * em))
			{
				if (many) removeAt.assign(m_itemSel.begin(), m_itemSel.end());
				else removeAt.push_back(k);
			}
			LabUi::ItemTip(many ? FormatText(L("Take the %d selected CDs out of the playlist.").c_str(), (int)m_itemSel.size()).c_str()
				: L("Take it out of the playlist.").c_str());
		}
		ImGui::SetCursorScreenPos(ImVec2(pos.x, pos.y + rowH + rowGap));
		ImGui::Dummy(ImVec2(0.0f, 0.0f));
		ImGui::PopID();
	}
	if (shown.empty() && !plFilter.empty())
		LabUi::Hint(L("No CD in this playlist has that in its name.").c_str());
	const ImVec2 rest = ImGui::GetCursorScreenPos();
	const float restH = (std::max)(40.0f * em, ImGui::GetContentRegionAvail().y);
	ImGui::InvisibleButton("##jb_rest", ImVec2((std::max)(1.0f, ImGui::GetContentRegionAvail().x), restH));
	if (ImGui::IsItemHovered() && ImGui::IsMouseReleased(ImGuiMouseButton_Left) && ImGui::GetIO().MouseDragMaxDistanceSqr[0] < 36.0f)
		m_itemSel.clear();   // a click below the rows: nothing selected
	if (p.items.empty())
	{
		const std::string hint = L("Drag CDs here. The same CD can go in more than once.");
		ImGui::GetWindowDrawList()->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(rest.x + 8.0f * em, rest.y + 12.0f * em),
			LabUi::Faint(), hint.c_str(), nullptr, ImGui::GetItemRectSize().x - 16.0f * em);
	}
	if (ImGui::BeginDragDropTarget())
	{
		target((int)p.items.size(), p.items.empty() ? rest.y + 4.0f * em : rest.y - rowGap * 0.5f);
		ImGui::EndDragDropTarget();
	}
	// The line where the drop would land (or the reason it cannot).
	if (lineY >= 0.0f && draggingCd)
	{
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const float t = 2.0f * em;
		draw->AddRectFilled(ImVec2(listMin.x, lineY - t * 0.5f), ImVec2(listMin.x + listW, lineY + t * 0.5f), LabUi::Accent(), t);
		draw->AddCircleFilled(ImVec2(listMin.x + 3.0f * em, lineY), 4.0f * em, LabUi::Accent());
	}
	if (refuse)
		ImGui::SetTooltip("%s", refuseWhy.c_str());
	// Keys: Delete takes the selection out, Escape clears it, Ctrl+A selects every row shown.
	if (ImGui::IsWindowFocused() && !ImGui::GetIO().WantTextInput)
	{
		if (ImGui::IsKeyPressed(ImGuiKey_Escape)) m_itemSel.clear();
		if (ImGui::GetIO().KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_A)) m_itemSel = std::set<int>(shown.begin(), shown.end());
		if (!ready && !m_itemSel.empty() && ImGui::IsKeyPressed(ImGuiKey_Delete)) removeAt.assign(m_itemSel.begin(), m_itemSel.end());
	}
	ImGui::EndChild();
	(void)rowHovered;

	if (refuse && ImGui::IsMouseReleased(ImGuiMouseButton_Left))
		m_message = refuseWhy;
	if (!removeAt.empty())
	{
		RemoveItems(index, removeAt);
		m_itemSel.clear();
		m_itemAnchor = -1;
	}
	else if (moveTo >= 0 && !m_itemDragPos.empty())
	{
		// The rows move together; they stay selected where they land.
		int landing = moveTo;
		for (int r : m_itemDragPos) if (r < moveTo) --landing;
		MoveItems(index, m_itemDragPos, moveTo);
		m_itemSel.clear();
		for (int i = 0; i < (int)m_itemDragPos.size(); ++i) m_itemSel.insert(landing + i);
		m_itemAnchor = landing;
	}
	else if (dropAt >= 0 && !dropKeys.empty())
		for (size_t d = 0; d < dropKeys.size(); ++d)
			InsertItem(index, dropAt + (int)d, dropKeys[d]);
}

void JukeboxWindow::ClickSelectItem(int position, const std::vector<int>& shown)
{
	const ImGuiIO& io = ImGui::GetIO();
	if (io.KeyShift && m_itemAnchor >= 0)
	{
		auto a = std::find(shown.begin(), shown.end(), m_itemAnchor);
		auto b = std::find(shown.begin(), shown.end(), position);
		if (a != shown.end() && b != shown.end())
		{
			if (!io.KeyCtrl) m_itemSel.clear();
			if (a > b) std::swap(a, b);
			for (auto it = a; it <= b; ++it) m_itemSel.insert(*it);
			return;
		}
	}
	if (io.KeyCtrl)
	{
		if (!m_itemSel.erase(position)) m_itemSel.insert(position);
	}
	else
	{
		const bool only = m_itemSel.size() == 1 && m_itemSel.count(position);
		m_itemSel.clear();
		if (!only) m_itemSel.insert(position);
	}
	m_itemAnchor = position;
}

// A playlist's right-click menu: play it every match, rename, duplicate, export, delete.
void JukeboxWindow::DrawPlaylistMenu(int index)
{
	SolidPopup solid;
	if (!ImGui::BeginPopup("##pl_menu"))
		return;
	const Playlist p = Playlists()[index];   // a copy: duplicating can move the list
	const bool every = EveryMatchPlaylist() == index;
	const std::string name = p.autoKind ? L(p.name.c_str()) : p.name;
	ImGui::TextDisabled("%s", name.c_str());
	ImGui::Separator();
	if (ImGui::MenuItem(L("Play every match").c_str(), nullptr, every))
		SetEveryMatchPlaylist(every ? -1 : index);
	ImGui::SetItemTooltip("%s", every ? L("It plays in every match now. Click to stop: the game picks the song again.").c_str()
		: L("Make it the playlist that plays in every match, moving on to the next CD when a song ends (only one playlist does).").c_str());
	const bool canPlay = !p.items.empty() && (GetMusicManager().IsInMatch() || CanPlay(p.items[0]));
	if (ImGui::MenuItem(L("Play it now").c_str(), nullptr, false, canPlay))
		PlayPlaylistOrAsk(index);
	if (ImGui::MenuItem(L("Rename...").c_str(), nullptr, false, !p.autoKind))
	{
		m_plRename = index;
		m_openPlRename = true;
		strncpy_s(m_plRenameBuf, p.name.c_str(), _TRUNCATE);
	}
	if (ImGui::MenuItem(L("Duplicate").c_str()))
	{
		const int copy = DuplicatePlaylist(index);
		if (copy >= 0)
		{
			Ui().selectedPlaylist = copy;
			SaveSoon();
			m_message = FormatText(L("Copied as \"%s\".").c_str(), Playlists()[copy].name.c_str());
		}
	}
	ImGui::SetItemTooltip("%s", L("A copy of it right below, with the same CDs, order and ending (not what it plays in place of: a game song has one playlist).").c_str());
	if (ImGui::MenuItem(L("Export...").c_str(), nullptr, false, !FileBusy() && !NativeFileDialog::IsOpen()))
		AskExport((int)FileScope::Playlist, index, std::string(), name);
	ImGui::Separator();
	if (ImGui::MenuItem(L("Delete...").c_str(), nullptr, false, !p.autoKind))
	{
		m_plDelete = index;
		m_openPlDelete = true;
	}
	if (p.autoKind)
		ImGui::SetItemTooltip("%s", L("A ready-made playlist cannot be renamed or deleted; duplicate it to have one of your own.").c_str());
	ImGui::EndPopup();
}

// The playlist rename window and the "Delete it?" question.
void JukeboxWindow::DrawPlaylistModals()
{
	const float em = LabUi::Em();
	if (m_openPlRename)
	{
		ImGui::OpenPopup("##jb_plrename");
		m_openPlRename = false;
	}
	ImGui::SetNextWindowSize(ImVec2(400.0f * em, 0.0f), ImGuiCond_Always);
	ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	{
		SolidPopup solid;
		if (ImGui::BeginPopupModal("##jb_plrename", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize))
		{
			const bool valid = m_plRename >= 0 && m_plRename < (int)Playlists().size();
			{
				const ImVec2 ip = ImGui::GetCursorScreenPos();
				const float lh = ImGui::GetTextLineHeight();
				LabUi::DrawIcon(ImGui::GetWindowDrawList(), LabUi::Icon_Edit, ImVec2(ip.x + lh * 0.6f, ip.y + lh * 0.5f), lh * 1.1f, LabUi::Accent());
				ImGui::Dummy(ImVec2(lh * 1.4f, lh));
				ImGui::SameLine();
				ImGui::TextUnformatted(L("Rename playlist").c_str());
				if (valid)
				{
					ImGui::SameLine();
					ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Faint()), "%s", Playlists()[m_plRename].name.c_str());
				}
			}
			ImGui::Dummy(ImVec2(1.0f, 2.0f * em));
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Soft()), "%s", L("New name").c_str());
			if (ImGui::IsWindowAppearing())
				ImGui::SetKeyboardFocusHere();
			ImGui::SetNextItemWidth(-1.0f);
			const bool enter = ImGui::InputText("##plname", m_plRenameBuf, sizeof(m_plRenameBuf), ImGuiInputTextFlags_EnterReturnsTrue);
			const bool empty = m_plRenameBuf[0] == 0;
			if (empty)
				ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Bad()), "%s", L("A playlist needs a name.").c_str());
			ImGui::Dummy(ImVec2(1.0f, 4.0f * em));
			const std::string cancel = L("Cancel"), rename = L("Rename");
			const float buttonsW = ImGui::CalcTextSize(cancel.c_str()).x + ImGui::CalcTextSize(rename.c_str()).x + 46.0f * em;
			ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (std::max)(0.0f, ImGui::GetContentRegionAvail().x - buttonsW));
			if (LabUi::Button(cancel.c_str()) || ImGui::IsKeyPressed(ImGuiKey_Escape) || !valid)
				ImGui::CloseCurrentPopup();
			ImGui::SameLine(0.0f, 6.0f * em);
			if ((LabUi::Button(rename.c_str(), true, empty) || enter) && !empty && valid)
			{
				RenamePlaylist(m_plRename, m_plRenameBuf);
				SaveSoon();
				ImGui::CloseCurrentPopup();
			}
			ImGui::EndPopup();
		}
	}
	if (m_openPlDelete)
	{
		ImGui::OpenPopup("##jb_pldelete");
		m_openPlDelete = false;
	}
	ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	SolidPopup solid;
	if (ImGui::BeginPopupModal("##jb_pldelete", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar))
	{
		const bool valid = m_plDelete >= 0 && m_plDelete < (int)Playlists().size() && !Playlists()[m_plDelete].autoKind;
		const std::string name = valid ? Playlists()[m_plDelete].name : std::string();
		ImGui::TextUnformatted(L("Delete this playlist?").c_str());
		ImGui::PushTextWrapPos(ImGui::GetFontSize() * 26.0f);
		ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Bad()), "%s", FormatText(L("Delete \"%s\"? Its CDs stay on the shelf.").c_str(), name.c_str()).c_str());
		if (valid && EveryMatchPlaylist() == m_plDelete)
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Gold()), "%s", L("It plays every match: after it, the game picks the song again.").c_str());
		ImGui::PopTextWrapPos();
		ImGui::Spacing();
		if (LabUi::Button(L("Delete").c_str(), true) && valid)
		{
			RemovePlaylist(m_plDelete);
			UiState& ui = Ui();
			if (ui.selectedPlaylist >= (int)Playlists().size() || ui.selectedPlaylist == m_plDelete)
				ui.selectedPlaylist = (std::max)(0, (std::min)(m_plDelete, (int)Playlists().size() - 1));
			else if (ui.selectedPlaylist > m_plDelete)
				--ui.selectedPlaylist;
			SaveSoon();
			m_plDelete = -1;
			ImGui::CloseCurrentPopup();
		}
		ImGui::SameLine();
		if (LabUi::Button(L("Cancel").c_str()) || ImGui::IsKeyPressed(ImGuiKey_Escape) || !valid)
			ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
	}
}

// The replacements: a game song on the left, the CD that plays in its place on the right, one
// row each, and an empty row at the bottom for the next one.
void JukeboxWindow::DrawReplacements()
{
	const float em = LabUi::Em();
	LabUi::Hint(L("Drag a Vanilla OST CD into the left slot and the CD to play instead into the right slot. A playlist that plays for the same song wins over its replacement.").c_str());
	ImGui::SetNextItemWidth(-1.0f);
	ImGui::InputTextWithHint("##jb_repl_search", L("Search replacements...").c_str(), m_replSearch, sizeof(m_replSearch));
	const std::string replFilter = Lower(m_replSearch);
	ImGui::BeginChild("##jb_repl", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);
	const float rowH = 52.0f * em;
	const float avail = ImGui::GetContentRegionAvail().x;
	const float arrowW = 26.0f * em, xW = 24.0f * em;
	const float slotW = (avail - arrowW - xW - 12.0f * em) * 0.5f;
	std::vector<Replacement> rows = Replacements();
	// The empty row for the next one; a game song dropped in it waits there for its CD.
	rows.push_back(Replacement{ m_pendingTarget, "" });
	for (int r = 0; r < (int)rows.size(); ++r)
	{
		const Replacement row = rows[r];
		const bool empty = r == (int)rows.size() - 1;
		// The search: either side's name (the empty row always stays, to add one).
		if (!empty && !replFilter.empty() && Lower(TitleOf(row.target)).find(replFilter) == std::string::npos
				&& Lower(TitleOf(row.cd)).find(replFilter) == std::string::npos)
			continue;
		ImGui::PushID(r);
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const bool conflict = !empty && HasConflict(row.target);
		draw->AddRectFilled(pos, ImVec2(pos.x + avail, pos.y + rowH), conflict ? LabUi::Bad(0.18f) : LabUi::Row(), 6.0f * em);
		auto slot = [&](const char* id, const std::string& key, float x, const char* emptyText, bool target) {
			const ImVec2 sp(pos.x + x, pos.y + 4.0f * em);
			const ImVec2 ss(slotW, rowH - 8.0f * em);
			ImGui::SetCursorScreenPos(sp);
			ImGui::InvisibleButton(id, ss, ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight);
			const bool hovered = ImGui::IsItemHovered();
			const std::string dropped = AcceptCd();
			const Cd* cd = key.empty() ? nullptr : FindCd(key);
			if (cd && hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Right))
				OpenOptions(key);
			if (cd && hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
				PlayOrAsk(key);
			if (key.empty())
				draw->AddRect(sp, ImVec2(sp.x + ss.x, sp.y + ss.y), hovered ? LabUi::Accent() : LabUi::Line(), 5.0f * em, 0, 1.0f);
			else
			{
				const float artH = ss.y, artW = artH * 2.0f;
				DrawCdArt(draw, cd, sp, ImVec2(sp.x + artW, sp.y + artH));
				if (m_now.key == key)
				{
					draw->AddRect(ImVec2(sp.x - 2.0f * em, sp.y - 2.0f * em), ImVec2(sp.x + ss.x + 2.0f * em, sp.y + ss.y + 2.0f * em), LabUi::Good(), 5.0f * em, 0, 2.0f * em);
					NowStrip(draw, sp, ImVec2(sp.x + artW, sp.y + artH), m_now, m_paused);
				}
				const std::vector<std::string> lines = WrapLines(cd ? cd->title : key, ss.x - artW - 10.0f * em);
				float ty = sp.y + (ss.y - ImGui::GetTextLineHeight() * (std::min)((size_t)3, lines.size())) * 0.5f;
				for (size_t l = 0; l < lines.size() && l < 3; ++l, ty += ImGui::GetTextLineHeight())
					draw->AddText(ImVec2(sp.x + artW + 6.0f * em, ty), LabUi::Text(), lines[l].c_str());
			}
			if (key.empty())
			{
				const ImVec2 ts = ImGui::CalcTextSize(emptyText, nullptr, false, ss.x - 12.0f * em);
				draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(sp.x + (ss.x - ts.x) * 0.5f, sp.y + (ss.y - ts.y) * 0.5f),
					LabUi::Faint(), emptyText, nullptr, ss.x - 12.0f * em);
			}
			if (hovered)
			{
				std::string tip = target ? L("The game song to replace: drop a Vanilla OST CD here.") : L("What plays in its place: drop any CD here.");
				if (target && !BangHint(key).empty()) tip = BangHint(key) + "\n" + tip;
				ImGui::SetTooltip("%s", tip.c_str());
			}
			return dropped;
		};
		const std::string droppedTarget = slot("##target", row.target, 0.0f, L("drop a game song").c_str(), true);
		// The arrow.
		const float ax = pos.x + slotW + 4.0f * em, ay = pos.y + rowH * 0.5f;
		draw->AddLine(ImVec2(ax + 4.0f * em, ay), ImVec2(ax + arrowW - 6.0f * em, ay), LabUi::Soft(), 2.0f);
		draw->AddTriangleFilled(ImVec2(ax + arrowW - 4.0f * em, ay), ImVec2(ax + arrowW - 10.0f * em, ay - 5.0f * em), ImVec2(ax + arrowW - 10.0f * em, ay + 5.0f * em), LabUi::Soft());
		const std::string droppedCd = slot("##cd", row.cd, slotW + arrowW + 8.0f * em, L("drop the CD to play").c_str(), false);
		if (!empty || !m_pendingTarget.empty())
		{
			ImGui::SetCursorScreenPos(ImVec2(pos.x + avail - xW, pos.y + (rowH - 18.0f * em) * 0.5f));
			if (SmallTrash("##rmrep", 18.0f * em))
			{
				if (empty) m_pendingTarget.clear();
				else SetReplacement(row.target, "");
			}
			LabUi::ItemTip(L("Take this replacement away (the game's own song plays again).").c_str());
		}
		if (conflict)
		{
			ImGui::SetCursorScreenPos(ImVec2(pos.x + 4.0f * em, pos.y + rowH - 4.0f * em));
		}
		// Drops: a game song into the left slot moves the row to that song; any CD on the right.
		if (!droppedTarget.empty() && droppedTarget.rfind("ost:", 0) != 0)
			m_message = L("Only a game song can be replaced: drop a Vanilla OST song into the left slot.");
		if (!droppedTarget.empty() && droppedTarget.rfind("ost:", 0) == 0)
		{
			const std::string cd = row.cd;
			if (!empty) SetReplacement(row.target, "");
			if (!cd.empty()) SetReplacement(droppedTarget, cd);
			else m_pendingTarget = droppedTarget;
		}
		if (droppedCd == kAutoKey)
			m_message = L("Auto only means something at character select (the stage's song); Random can stand in for a song.");
		else if (!droppedCd.empty())
		{
			const std::string target = !empty ? row.target : m_pendingTarget;
			if (!target.empty())
			{
				SetReplacement(target, droppedCd);
				m_pendingTarget.clear();
			}
			else
				m_message = L("Drop the game song into the left slot first.");
		}
		ImGui::SetCursorScreenPos(ImVec2(pos.x, pos.y + rowH + 4.0f * em));
		ImGui::Dummy(ImVec2(0.0f, 0.0f));
		if (conflict && ImGui::IsMouseHoveringRect(pos, ImVec2(pos.x + avail, pos.y + rowH)))
			ImGui::SetTooltip("%s", FormatText(L("The playlist \"%s\" also plays for this song, and it wins: this replacement is not used while it does.").c_str(),
				Playlists()[PlaylistFor(row.target)].name.c_str()).c_str());
		ImGui::PopID();
	}
	ImGui::EndChild();
}

// ---- the song playing --------------------------------------------------------------------

void JukeboxWindow::DrawNowPlaying()
{
	LabUi::BeginCard("##jb_now", 0.0f, 0.0f, -1.0f, false);
	JukeboxUi::NowPlaying("jb_now", false);
	LabUi::EndCard();
}

// ---- the footer --------------------------------------------------------------------------

void JukeboxWindow::DrawFooter()
{
	const float em = LabUi::Em();
	MusicManager& mm = GetMusicManager();
	LabUi::BeginCard("##jb_foot", 0.0f, 0.0f, -1.0f, false);
	auto toIndex = [](MatchTrackChoice c) { return c == MatchTrackChoice::CharacterSelectTrack ? 0 : c == MatchTrackChoice::NextPlaylistTrack ? 1 : 2; };
	auto toChoice = [](int i) { return i == 0 ? MatchTrackChoice::CharacterSelectTrack : i == 1 ? MatchTrackChoice::NextPlaylistTrack : MatchTrackChoice::LastPlayedTrack; };
	static const char* const kChoices[] = { "the song picked", "the next CD", "the last song" };
	const char* choices[3] = { L(kChoices[0]).c_str(), L(kChoices[1]).c_str(), L(kChoices[2]).c_str() };
	const std::string tipStart = L("Only matters while a playlist plays every match (right-click a playlist: Play every match). What a match starts with:") + "\n- " +
		L("the song picked: the song chosen at character select (say Rebellion II); the every-match playlist takes over when it ends.") + "\n- " +
		L("the next CD: straight to the next CD of the every-match playlist (match 1 plays CD 1, match 2 plays CD 2...).") + "\n- " +
		L("the last song: the one that was playing when the last match ended, so a song carries on across matches.") + "\n" +
		L("A game song with a replacement or playlist of its own always plays that.");
	const std::string tipRematch = L("The same choice for a rematch (pressing rematch after a match): for example \"the last song\" "
		"keeps the song of the match you just played, \"the next CD\" moves on, \"the song picked\" goes back to character select's choice.");

	ImGui::AlignTextToFramePadding();
	ImGui::TextDisabled("%s", L("A match starts with").c_str());
	LabUi::ItemTip(tipStart.c_str());
	ImGui::SameLine();
	int start = toIndex(mm.GetMatchStartTrackChoice());
	if (LabUi::Segment("##jb_start", choices, 3, &start))
	{
		mm.SetMatchStartTrackChoice(toChoice(start));
		mm.SavePreferences();
	}
	LabUi::ItemTip(tipStart.c_str());
	ImGui::SameLine(0.0f, 14.0f * em);
	ImGui::AlignTextToFramePadding();
	ImGui::TextDisabled("%s", L("Rematch").c_str());
	LabUi::ItemTip(tipRematch.c_str());
	ImGui::SameLine();
	int rematch = toIndex(mm.GetRematchTrackChoice());
	if (LabUi::Segment("##jb_rematch", choices, 3, &rematch))
	{
		mm.SetRematchTrackChoice(toChoice(rematch));
		mm.SavePreferences();
	}
	LabUi::ItemTip(tipRematch.c_str());

	// Music sharing, right-aligned on the same row (above Import / Export / Reset): the two
	// switches and the listening party's own window (who is here, roles, blocked players).
	{
		const std::string shareL = L("Share my music"), listenL = L("Listen along"), partyL = L("Party");
		// A switch and its name, the name clickable too; returns true when it changed.
		auto switchRow = [em](const char* id, const std::string& label, bool* value)
		{
			ImGui::PushID(id);
			const float h = ImGui::GetFrameHeight();
			const ImVec2 at = ImGui::GetCursorScreenPos();
			ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + (h - 15.0f * em) * 0.5f));
			bool changed = LabUi::Switch("##sw", value, 28.0f / 34.0f);
			ImGui::SameLine(0.0f, 6.0f * em);
			ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x, at.y));
			const ImVec2 textAt = ImGui::GetCursorScreenPos();
			if (ImGui::InvisibleButton("##name", ImVec2(ImGui::CalcTextSize(label.c_str()).x, h)))
			{
				*value = !*value;
				changed = true;
			}
			ImGui::GetWindowDrawList()->AddText(ImVec2(textAt.x, textAt.y + (h - ImGui::GetTextLineHeight()) * 0.5f),
				*value ? LabUi::Text() : LabUi::Soft(), label.c_str());
			ImGui::PopID();
			return changed;
		};
		const float sw = 28.0f * em + 6.0f * em;
		const float w = sw * 2.0f + ImGui::CalcTextSize(shareL.c_str()).x + ImGui::CalcTextSize(listenL.c_str()).x
			+ ImGui::CalcTextSize(partyL.c_str()).x + 44.0f * em + 32.0f * em;
		LabUi::SameLineRight(w);
		bool share = MusicShare::SharingOn(), listen = MusicShare::ListenAlongOn();
		ImGui::BeginGroup();
		if (switchRow("##jb_share", shareL, &share)) MusicShare::SetSharingOn(share);
		ImGui::EndGroup();
		LabUi::ItemTip(L("When you own the party, the others hear the CDs you play (your songs are sent to them). Off: they hear their own.").c_str());
		ImGui::SameLine(0.0f, 14.0f * em);
		ImGui::BeginGroup();
		if (switchRow("##jb_listen", listenL, &listen)) MusicShare::SetListenAlongOn(listen);
		ImGui::EndGroup();
		LabUi::ItemTip(L("When someone else owns the party, hear what they play. Their songs arrive in the background and stay in \"Shared with you\".").c_str());
		ImGui::SameLine(0.0f, 12.0f * em);
		if (LabUi::IconTextButton("##jb_party_foot", LabUi::Icon_People, partyL.c_str()))
			if (IWindow* pw = WindowManager::GetInstance().GetWindowContainer()->GetWindow(WindowType_ListeningParty)) pw->Open();
		LabUi::ItemTip(L("The listening party: who is here and listening, roles, blocked players, party settings.").c_str());
	}

	// Second row: conversions (with their progress), then the file buttons.
	std::string status;
	float fraction = -1.0f;
	float fileFraction = 0.0f;
	std::string importLine;
	float importFraction = 0.0f;
	// An import's progress window put away: its line here, and a click brings the window back.
	const bool importHidden = JukeboxImportDialog::MiniStatus(importLine, importFraction);
	if (FileBusy(&fileFraction))
	{
		status = L("Working on the file...");
		fraction = fileFraction;
	}
	if (importHidden)
	{
		status = importLine;
		fraction = importFraction;
	}
	if (!status.empty() || Busy(&status, &fraction))
	{
		const float barW = 160.0f * em;
		const ImVec2 b = ImGui::GetCursorScreenPos();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const float bh = 6.0f * em, by = b.y + (ImGui::GetFrameHeight() - bh) * 0.5f;
		draw->AddRectFilled(ImVec2(b.x, by), ImVec2(b.x + barW, by + bh), LabUi::Field(), bh);
		if (fraction >= 0.0f)
			draw->AddRectFilled(ImVec2(b.x, by), ImVec2(b.x + barW * (std::min)(1.0f, fraction), by + bh), LabUi::Accent(), bh);
		ImGui::Dummy(ImVec2(barW, ImGui::GetFrameHeight()));
		if (importHidden)
		{
			if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
			if (ImGui::IsItemClicked()) JukeboxImportDialog::Show();
		}
		LabUi::ItemTip(importHidden ? L("Click to see the import's progress.").c_str() : L("Songs convert in the background; you can close the Jukebox and come back.").c_str());
		ImGui::SameLine(0.0f, 8.0f * em);
	}
	else
		status = m_message;
	ImGui::AlignTextToFramePadding();
	ImGui::TextDisabled("%s", status.empty() ? " " : status.c_str());
	if (importHidden)
	{
		if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
		if (ImGui::IsItemClicked()) JukeboxImportDialog::Show();
		LabUi::ItemTip(L("Click to see the import's progress.").c_str());
	}

	const std::string imp = L("Import..."), exp = L("Export..."), reset = L("Reset...");
	const float bw = ImGui::CalcTextSize(imp.c_str()).x + ImGui::CalcTextSize(exp.c_str()).x + ImGui::CalcTextSize(reset.c_str()).x + 60.0f * em + 12.0f * em;
	LabUi::SameLineRight(bw);
	const bool busy = NativeFileDialog::IsOpen() || mm.IsPlaylistBusy() || FileBusy();
	const std::string newExt = std::string("*.") + kFileExtension;
	if (LabUi::Button(imp.c_str(), false, busy))
		ImGui::OpenPopup("##jb_import_menu");
	LabUi::ItemTip(L("Open a Jukebox file (a playlist, replacements or a whole Jukebox, yours or someone else's): you see what is in it and choose what to bring in, added to yours or in place of yours, before anything changes. Songs you have already are never copied twice. Old (8.x) playlist and replacement files open the same way. Or make a backup, or put one back (one is made before every import).").c_str());
	{
		SolidPopup solidImport;
		if (ImGui::BeginPopup("##jb_import_menu"))
		{
			if (ImGui::Selectable(L("Open a Jukebox file...").c_str()))
			{
				NativeFileDialog::Request request;
				request.title = "Import a Jukebox file";
				request.filters.push_back({ "Improvement Mod music (" + newExt + ";*." + MusicPackage::kPlaylistExtension + ";*." + MusicPackage::kReplacementExtension + ")",
					newExt + ";*." + MusicPackage::kPlaylistExtension + ";*." + MusicPackage::kReplacementExtension });
				NativeFileDialog::Open(kImportOwner, request);
			}
			if (ImGui::Selectable(L("Make a backup now").c_str()))
			{
				const std::string made = MakeBackupNow();
				m_message = made.empty() ? L("The backup could not be made.") : L("Backup made: Import > Restore a backup... lists it.");
			}
			LabUi::ItemTip(L("Saves your playlists, replacements, folders, names and pictures as they are now. Backups you make yourself are never pushed out by the automatic ones.").c_str());
			if (ImGui::Selectable(L("Restore a backup...").c_str()))
				JukeboxImportDialog::OpenBackups();
			ImGui::EndPopup();
		}
	}
	ImGui::SameLine(0.0f, 6.0f * em);
	if (LabUi::Button(exp.c_str(), false, busy))
		ImGui::OpenPopup("##jb_export");
	LabUi::ItemTip(L("Save a playlist, your replacements or the whole Jukebox as one file to share or keep. The songs of yours and the pictures it uses go inside it.").c_str());
	if (ImGui::BeginPopup("##jb_export"))
	{
		const int sel = Ui().selectedPlaylist;
		const std::string selName = Playlists()[sel].autoKind ? L(Playlists()[sel].name.c_str()) : Playlists()[sel].name;
		auto ask = [&](FileScope scope, const std::string& suggested) {
			AskExport((int)scope, sel, std::string(), suggested);
			ImGui::CloseCurrentPopup();
		};
		if (ImGui::Selectable(FormatText(L("The playlist \"%s\"").c_str(), selName.c_str()).c_str()))
			ask(FileScope::Playlist, selName);
		if (ImGui::Selectable(L("Your replacements").c_str()))
			ask(FileScope::Replacements, "Replacements");
		if (ImGui::Selectable(L("The whole Jukebox").c_str()))
			ask(FileScope::Jukebox, "Jukebox");
		ImGui::EndPopup();
	}
	ImGui::SameLine(0.0f, 6.0f * em);
	if (LabUi::Button(reset.c_str(), false, busy))
		m_openReset = true;
	LabUi::ItemTip(L("Every song back to the game's own: all replacements and playlists emptied (asks first). Your songs stay on the shelf.").c_str());
	LabUi::EndCard();
}

// ---- a CD's options ----------------------------------------------------------------------

void JukeboxWindow::OpenOptions(const std::string& cdKey)
{
	m_popupCd = cdKey;
	m_openPopup = true;
	m_volumeFor.clear();   // the slider starts at the CD's volume
}

void JukeboxWindow::DrawCdPopup()
{
	const float em = LabUi::Em();
	if (m_openPopup)
	{
		ImGui::OpenPopup("##jb_cd");
		m_openPopup = false;
	}
	ImGui::SetNextWindowSize(ImVec2(360.0f * em, 0.0f));
	SolidPopup solid;
	if (!ImGui::BeginPopup("##jb_cd"))
		return;
	const Cd* cd = FindCd(m_popupCd);
	if (!cd)
	{
		ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
		return;
	}
	const std::string key = cd->key;
	const bool kept = key.rfind("file:", 0) == 0;
	ImDrawList* draw = ImGui::GetWindowDrawList();
	const float w = ImGui::GetContentRegionAvail().x;
	// Every playable CD gets a volume column to the right of the picture (the user's songs and,
	// since 2026-12-18, the game's own: one volume per CD, wherever it plays).
	const bool volume = HasVolume(key);
	const float colW = volume ? 46.0f * em : 0.0f;
	const float artW = w - (volume ? colW + 8.0f * em : 0.0f), artH = artW * 0.5f;

	// The picture: hover for the pencil (opens the picture editor); the bin and the gear in
	// its corners, like a tile's.
	const ImVec2 p = ImGui::GetCursorScreenPos();
	ImGui::SetNextItemAllowOverlap();
	const bool artClicked = ImGui::InvisibleButton("##cd_art", ImVec2(artW, artH));
	const bool artHovered = ImGui::IsItemHovered();
	DrawCdArt(draw, cd, p, ImVec2(p.x + artW, p.y + artH));
	if (artHovered)
	{
		const ImVec2 c(p.x + artW * 0.5f, p.y + artH * 0.5f);
		const float r = 20.0f * em;
		draw->AddCircleFilled(c, r, LabUi::Field(0.92f));
		LabUi::DrawIcon(draw, LabUi::Icon_Edit, c, r * 1.1f, LabUi::Text());
		ImGui::SetTooltip("%s", L("Change the picture, or drag it into place").c_str());
	}
	if (artClicked)
	{
		JukeboxCdComposer::Open(key);
		ImGui::CloseCurrentPopup();
	}
	const float corner = 24.0f * em;
	if (cd->mine || cd->shared)
	{
		ImGui::SetCursorScreenPos(ImVec2(p.x + 6.0f * em, p.y + 6.0f * em));
		if (LabUi::IconButton("##cd_delete", LabUi::Icon_Trash, corner, LabUi::Bad(),
				kept ? L("Take it out of the Jukebox (your file stays where it is).").c_str()
				: L("Delete this song: from every playlist and replacement, the songs folder and the disk.").c_str()))
		{
			AskDelete({ key });
			ImGui::CloseCurrentPopup();
		}
	}
	ImGui::SetCursorScreenPos(ImVec2(p.x + artW - corner - 6.0f * em, p.y + 6.0f * em));
	if (LabUi::IconButton("##cd_more", LabUi::Icon_Settings, corner, LabUi::Text(), L("More: rename, duplicate...").c_str()))
		ImGui::OpenPopup("##cd_menu");
	// Export, one click from the right-click: this CD as a file to share.
	if (CanExportCd(*cd))
	{
		ImGui::SetCursorScreenPos(ImVec2(p.x + artW - 2.0f * corner - 10.0f * em, p.y + 6.0f * em));
		if (LabUi::IconButton("##cd_export", LabUi::Icon_Export, corner, LabUi::Text(),
				(cd->mine ? L("Export this song as a file to share: the song, its picture, name and volume.")
					: L("Export what you made of this song as a file to share: what replaces it, its picture and name.")).c_str(),
				false, FileBusy() || NativeFileDialog::IsOpen()))
		{
			AskExport((int)FileScope::Cd, -1, key, cd->title);
			ImGui::CloseCurrentPopup();
		}
	}
	DrawCdMenu(*cd);

	// The volume: a vertical bar beside the picture, the speaker on top, the dB under it.
	// Drag to change; double-click puts it back to 0 dB. Apply / Undo appear once it moved.
	if (volume)
	{
		const float saved = SongVolumeDb(key);
		if (m_volumeFor != key)
		{
			m_volumeFor = key;
			m_volumeDraft = saved;
		}
		const float x0 = p.x + artW + 8.0f * em, cx = x0 + colW * 0.5f;
		LabUi::DrawIcon(draw, LabUi::Icon_Volume, ImVec2(cx, p.y + 9.0f * em), 16.0f * em, LabUi::Soft());
		const float top = p.y + 22.0f * em, bottom = p.y + artH - 18.0f * em;
		ImGui::SetCursorScreenPos(ImVec2(x0, top - 4.0f * em));
		ImGui::InvisibleButton("##cd_volbar", ImVec2(colW, bottom - top + 8.0f * em));
		const bool hovered = ImGui::IsItemHovered(), active = ImGui::IsItemActive();
		const float lo = -12.0f, hi = 12.0f;
		if (active)
		{
			const float f = (bottom - ImGui::GetIO().MousePos.y) / (bottom - top);
			m_volumeDraft = std::round((lo + (hi - lo) * (std::max)(0.0f, (std::min)(1.0f, f))) * 2.0f) / 2.0f;   // 0.5 dB steps
			// No louder than playback can really make it (the game's music has a cap), so the
			// preview never promises more than is heard after Apply.
			const float most = std::floor(MaxHeardVolumeDb(key, hi) * 2.0f) / 2.0f;
			if (m_volumeDraft > most) m_volumeDraft = (std::max)(0.0f, most);
		}
		if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
			m_volumeDraft = 0.0f;
		if (hovered || active)
			ImGui::SetTooltip("%s", L("This CD's volume, wherever it plays: as itself, in place of other songs, in playlists. Drag up or down; double-click for 0 dB (the original). While it plays you hear the change at once; Apply keeps it.").c_str());
		const float tw = 6.0f * em;
		const float fy = bottom - (bottom - top) * (m_volumeDraft - lo) / (hi - lo);
		const float zy = bottom - (bottom - top) * (0.0f - lo) / (hi - lo);
		draw->AddRectFilled(ImVec2(cx - tw * 0.5f, top), ImVec2(cx + tw * 0.5f, bottom), LabUi::Field(), tw);
		draw->AddRectFilled(ImVec2(cx - tw * 0.5f, fy), ImVec2(cx + tw * 0.5f, bottom), m_volumeDraft != saved ? LabUi::Gold() : LabUi::Accent(), tw);
		draw->AddLine(ImVec2(cx - tw, zy), ImVec2(cx + tw, zy), LabUi::Faint(), 1.0f);
		if (saved != m_volumeDraft)
		{
			const float sy = bottom - (bottom - top) * (saved - lo) / (hi - lo);
			draw->AddLine(ImVec2(cx - tw * 1.3f, sy), ImVec2(cx + tw * 1.3f, sy), LabUi::Soft(), 1.5f);
		}
		draw->AddCircleFilled(ImVec2(cx, fy), 7.0f * em, hovered || active ? LabUi::Text() : LabUi::Soft());
		const std::string db = DbText(m_volumeDraft);
		const ImVec2 ts = ImGui::CalcTextSize(db.c_str());
		draw->AddText(ImVec2(cx - ts.x * 0.5f, bottom + 6.0f * em), m_volumeDraft != saved ? LabUi::Gold() : LabUi::Text(), db.c_str());
	}
	ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + artH + 6.0f * em));

	// The title, centred under the picture.
	{
		const std::vector<std::string> lines = WrapLines(cd->title, w - 8.0f * em);
		const ImVec2 tp = ImGui::GetCursorScreenPos();
		const float th = DrawCentered(draw, lines, tp.x, w, tp.y, LabUi::Text());
		ImGui::Dummy(ImVec2(w, th + 4.0f * em));
	}

	// The volume in words: how it compares with the original, whether it is heard now, and
	// Apply / Undo once it moved.
	if (volume)
	{
		PreviewVolume(key, m_volumeDraft);   // the CD playing: heard at once
		const float saved = SongVolumeDb(key);
		const bool moved = m_volumeDraft != saved;
		const float d = m_volumeDraft;
		const std::string how = std::fabs(d) < 0.05f ? L("as loud as the original")
			: d > 0.0f ? L("louder than the original") : L("quieter than the original");
		ImGui::AlignTextToFramePadding();
		ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(moved ? LabUi::Gold() : LabUi::Text()), "%s",
			FormatText(L("Volume: %s").c_str(), DbText(d).c_str()).c_str());
		ImGui::SameLine(0.0f, 6.0f * em);
		ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Faint()), "%s", how.c_str());
		if (moved)
		{
			const std::string apply = L("Apply"), undo = L("Undo");
			LabUi::SameLineRight(ImGui::CalcTextSize(apply.c_str()).x + ImGui::CalcTextSize(undo.c_str()).x + 40.0f * em);
			if (LabUi::Button(apply.c_str(), true))
				SetSongVolumeDb(key, m_volumeDraft);
			LabUi::ItemTip(FormatText(L("Keeps %s for this CD everywhere it plays (from %s). The song is made again at it in the background; you keep hearing the new volume meanwhile.").c_str(),
				DbText(d).c_str(), DbText(saved).c_str()).c_str());
			ImGui::SameLine();
			if (LabUi::Button(undo.c_str()))
				m_volumeDraft = saved;
		}
		// A boost bigger than the song's peaks allow is partly played rather than in its file.
		{
			const float baked = BakedVolumeDb(key, d);
			if (!cd->shared && d > 0.0f && d - baked >= 0.05f)
			{
				ImGui::PushTextWrapPos(0.0f);
				ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Faint()), "%s",
					FormatText(L("%s of it goes into the song's file; the other %s is played by turning the game's music up while it plays.").c_str(),
						DbText(baked).c_str(), DbText(d - baked).c_str()).c_str());
				ImGui::PopTextWrapPos();
			}
		}
		// What happens now, in one line.
		std::string state;
		ImU32 colour = LabUi::Faint();
		const std::string error = VolumeError(key);
		if (!error.empty())
		{
			state = FormatText(L("Could not make it at this volume: %s").c_str(), error.c_str());
			colour = LabUi::Bad();
		}
		else if (moved && CdPlayingNow(key))
			state = L("You are hearing it now. Apply keeps it.");
		else if (moved)
			state = L("Press play below to hear it before you apply it.");
		else if (IsConverting(key) && saved != 0.0f)
			state = L("Making it at this volume... it plays as before until then.");
		if (!state.empty())
		{
			ImGui::PushTextWrapPos(0.0f);
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(colour), "%s", state.c_str());
			ImGui::PopTextWrapPos();
		}
	}

	// Play, and how far along it is when it is the song playing (the same bar as Now playing).
	{
		const NowState now = NowPlayingState();
		const bool playing = now.Is(key);
		const bool inMatch = GetMusicManager().IsInMatch();
		const float side = ImGui::GetFrameHeight();
		if (playing)
		{
			if (LabUi::IconButton("##cd_pause", m_paused ? LabUi::Icon_Play : LabUi::Icon_Pause, side, LabUi::Good(), (m_paused ? L("Resume") : L("Pause")).c_str()))
				JukeboxPlayer::SetPaused(!m_paused);
		}
		else if (LabUi::IconButton("##cd_play", LabUi::Icon_Play, side, CanPlay(key) ? LabUi::Good() : LabUi::Faint(),
				inMatch ? L("Plays it now, for this match.").c_str()
				: L("Plays it now, here in the menus (the game's own music is silenced until you stop it or a match starts).").c_str(), false, !CanPlay(key)))
			PlayOrAsk(key);
		ImGui::SameLine(0.0f, 8.0f * em);
		ProgressBar(now, playing, ImGui::GetContentRegionAvail().x, side);
	}
	ImGui::Separator();

	BgmReplacementManager& brm = BgmReplacementManager::GetInstance();
	ImGui::PushTextWrapPos(0.0f);
	if (cd->mine)
		ImGui::TextDisabled("%s", cd->exists ? (kept ? L("Your song, played from where you keep it.").c_str() : L("Your song.").c_str())
			: L("Your song - its file is gone.").c_str());
	else
	{
		int via = -1;
		const std::string instead = PlaysInsteadOf(key, &via);
		if (key == "ost:AllAstral")
			ImGui::TextDisabled("%s", (instead.empty()
				? L("Not a song: put a CD in its place (Replacements) and it plays for every astral theme that has no replacement of its own.")
				: FormatText(L("Every astral theme without a replacement of its own plays %s.").c_str(), TitleOf(instead).c_str())).c_str());
		else if (!instead.empty())
			ImGui::TextDisabled("%s", via >= 0 ? FormatText(L("The game's song. Plays the playlist \"%s\" instead.").c_str(), Playlists()[via].name.c_str()).c_str()
				: FormatText(L("The game's song. Plays %s instead.").c_str(), TitleOf(instead).c_str()).c_str());
		else if (key == kRandomKey)
			ImGui::TextDisabled("%s", L("Random: one of the music menu's songs. Put it in place of a game song (Replacements) and that song plays a different one every time.").c_str());
		else if (key == kAutoKey)
			ImGui::TextDisabled("%s", L("Auto: character select's choice that plays the stage's own song.").c_str());
		else
			ImGui::TextDisabled("%s", cd->exists ? L("The game's song.").c_str() : L("Not installed on your copy of the game.").c_str());
		if (!BangHint(key).empty())
			ImGui::TextDisabled("%s", BangHint(key).c_str());
		if (cd->tableIndex >= 0)
		{
			const BgmReplacementState state = brm.GetState(cd->tableIndex);
			if (state == BgmReplacementState::Failed || state == BgmReplacementState::Missing)
			{
				ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Bad()), "%s", brm.GetError(cd->tableIndex).c_str());
				if (LabUi::Button(L("Build it again").c_str()))
					brm.Retry(cd->tableIndex);
			}
		}
	}
	if (IsConverting(key) || (cd->tableIndex >= 0 && brm.GetState(cd->tableIndex) == BgmReplacementState::Converting))
		ImGui::TextDisabled("%s", L("Converting...").c_str());
	ImGui::PopTextWrapPos();
	ImGui::EndPopup();
}

// A CD worth a file: a song of the user's, or a game song the user made something of (what
// replaces it, a picture, a name). Random, Auto and shared songs are not theirs to pass on.
bool JukeboxWindow::CanExportCd(const Cd& cd)
{
	if (cd.key == kAutoKey || cd.key == kRandomKey || cd.shared) return false;
	if (cd.mine) return cd.exists;
	int via = -1;
	const std::string instead = PlaysInsteadOf(cd.key, &via);
	return (!instead.empty() && via < 0) || HasArt(cd.key) || HasCustomTitle(cd.key);
}

void JukeboxWindow::AskExport(int scope, int index, const std::string& cd, const std::string& suggestedName)
{
	if (NativeFileDialog::IsOpen() || FileBusy())
		return;
	const std::string ext = std::string("*.") + kFileExtension;
	NativeFileDialog::Request request;
	request.save = true;
	request.title = "Export";
	request.defaultExtension = kFileExtension;
	request.initialPath = MusicPackage::SafeFileName(suggestedName) + "." + kFileExtension;
	request.filters.push_back({ "Improvement Mod Jukebox file (" + ext + ")", ext });
	m_exportScope = scope;
	m_exportIndex = index;
	m_exportCd = cd;
	NativeFileDialog::Open(kExportOwner, request);
}

// The gear's menu in a CD's options: what is handy but not worth a button.
void JukeboxWindow::DrawCdMenu(const Cd& cd)
{
	const float em = LabUi::Em();
	if (!ImGui::BeginPopup("##cd_menu"))
		return;
	const std::string key = cd.key;
	// A CD another player shared: who it came from (only these; the user's own songs say nothing).
	if (cd.shared)
	{
		for (const MusicShare::Song& song : MusicShare::Songs())
			if ("shared:" + song.hash == key)
			{
				ImGui::TextDisabled("%s", FormatText(L("Downloaded from %s").c_str(), song.fromName.empty() ? "?" : song.fromName.c_str()).c_str());
				ImGui::Separator();
				break;
			}
	}
	if (ImGui::MenuItem(L("Play").c_str(), nullptr, false, CanPlay(key)))
		PlayOrAsk(key);
	// Any CD with a volume (the user's songs and the game's): the original volume back.
	if (HasVolume(key))
	{
		if (ImGui::MenuItem(L("Volume back to 0 dB").c_str(), nullptr, false, SongVolumeDb(key) != 0.0f))
		{
			SetSongVolumeDb(key, 0.0f);
			m_volumeFor.clear();
		}
		ImGui::SetItemTooltip("%s", L("The original volume again, everywhere this CD plays.").c_str());
	}
#ifdef BBCF_DEV_TOOLS
	if ((cd.mine || cd.shared) && ImGui::MenuItem("Share test (loopback, Debug)"))
		MusicShare::SelfTest(key);
	if (ImGui::MenuItem("Read ahead, then play (Debug)", nullptr, false, CanPlay(key)))
		MusicShare::SelfTestPreload(key);
#endif
	// Online, when the other side picks the music: ask them to play this one.
	if (MusicShare::CanSuggest() && key != kAutoKey && key != kRandomKey)
	{
		const std::string label = MusicShare::IAmDj() ? L("Play it for everyone (DJ)")
			: FormatText(L("Ask %s to play it").c_str(), MusicShare::OwnerName().c_str());
		if (ImGui::MenuItem(label.c_str(), nullptr, false, MusicShare::CanSuggestCd(key)))
			MusicShare::Suggest(key);
	}
	// Rename: the name shown everywhere in the Jukebox (the file keeps its own).
	if (ImGui::BeginMenu(L("Rename").c_str()))
	{
		if (m_renameFor != key)
		{
			m_renameFor = key;
			strncpy_s(m_renameBuf, cd.title.c_str(), _TRUNCATE);
		}
		ImGui::SetNextItemWidth(220.0f * em);
		if (ImGui::IsWindowAppearing())
			ImGui::SetKeyboardFocusHere();
		const bool enter = ImGui::InputText("##cd_rename", m_renameBuf, sizeof(m_renameBuf), ImGuiInputTextFlags_EnterReturnsTrue);
		if (LabUi::Button(L("Rename").c_str(), true) || enter)
		{
			RenameCd(key, m_renameBuf);
			m_renameFor.clear();
			ImGui::CloseCurrentPopup();
		}
		if (HasCustomTitle(key))
		{
			ImGui::SameLine();
			if (LabUi::Button(L("Original name").c_str()))
			{
				RenameCd(key, "");
				m_renameFor.clear();
				ImGui::CloseCurrentPopup();
			}
		}
		ImGui::EndMenu();
	}
	if (cd.mine)
	{
		if (ImGui::MenuItem(L("Duplicate").c_str(), nullptr, false, cd.exists))
		{
			const std::string copy = DuplicateSong(key);
			m_message = copy.empty() ? L("It could not be copied.") : FormatText(L("Copied as \"%s\". Change its volume, play both, keep the one you like.").c_str(), TitleOf(copy).c_str());
		}
		ImGui::SetItemTooltip("%s", L("A copy of this song (its own file, same volume and picture), to try a different volume next to the original and keep the one you like.").c_str());
		if (ImGui::BeginMenu(L("Move to folder").c_str()))
		{
			const int current = FolderOf(key);
			if (ImGui::MenuItem(L("No folder").c_str(), nullptr, current < 0)) MoveToFolder(key, -1);
			for (int f = 0; f < (int)Folders().size(); ++f)
				if (ImGui::MenuItem((Folders()[f].name + "##f" + std::to_string(f)).c_str(), nullptr, current == f)) MoveToFolder(key, f);
			ImGui::EndMenu();
		}
		if (ImGui::MenuItem(L("Show the file").c_str(), nullptr, false, cd.exists))
		{
			const std::wstring args = L"/select,\"" + utf8_to_utf16(cd.path) + L"\"";
			ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
		}
	}
	else
	{
		int via = -1;
		const std::string instead = PlaysInsteadOf(key, &via);
		if (ImGui::MenuItem(L("Remove the replacement").c_str(), nullptr, false, !instead.empty() && via < 0))
			SetReplacement(key, "");
	}
	if (ImGui::MenuItem(HasArt(key) ? L("Edit the picture...").c_str() : L("Make a picture...").c_str()))
		JukeboxCdComposer::Open(key);
	if (HasArt(key) && ImGui::MenuItem(L("Use the game's picture").c_str()))
		JukeboxCdComposer::AskUseGamePicture(key);   // asks first
	if (ImGui::MenuItem(L("Export the CD's current image...").c_str(), nullptr, false, !NativeFileDialog::IsOpen()))
		JukeboxCdComposer::ExportImage(key);
	ImGui::SetItemTooltip("%s", L("Saves the picture this CD shows now as a PNG file.").c_str());
	// One CD as a file to share: a song of yours with its picture, name and volume; a game song
	// with what replaces it.
	if (CanExportCd(cd) && ImGui::MenuItem(L("Export...").c_str(), nullptr, false, !FileBusy() && !NativeFileDialog::IsOpen()))
		AskExport((int)FileScope::Cd, -1, key, cd.title);
	if (cd.mine)
	{
		ImGui::Separator();
		if (ImGui::MenuItem(key.rfind("file:", 0) == 0 ? L("Remove from the Jukebox...").c_str() : L("Delete...").c_str()))
		{
			AskDelete({ key });
		}
	}
	ImGui::EndPopup();
}

std::vector<std::string> JukeboxWindow::SelectedInOrder() const
{
	std::vector<std::string> keys;
	for (const std::string& k : m_lastOrder)
		if (m_selected.count(k) && std::find(keys.begin(), keys.end(), k) == keys.end())
			keys.push_back(k);
	for (const std::string& k : m_selected)   // selected but not on the shelf now (a search)
		if (std::find(keys.begin(), keys.end(), k) == keys.end() && FindCd(k))
			keys.push_back(k);
	return keys;
}

void JukeboxWindow::AskDelete(const std::vector<std::string>& keys)
{
	if (keys.empty()) return;
	m_deleteCds = keys;
	m_openDelete = true;
}

// The selection's menu: every action that makes sense for several CDs, applied to all of the
// selected ones it fits (Kam 2026-12-20). What only means something for one CD (play, rename,
// the picture editor, show the file, export) stays in each CD's own options (the gear).
void JukeboxWindow::DrawMultiMenu()
{
	if (m_openMulti)
	{
		ImGui::OpenPopup("##jb_multi");
		m_openMulti = false;
	}
	SolidPopup solid;
	if (!ImGui::BeginPopup("##jb_multi"))
		return;
	const std::vector<std::string> keys = SelectedInOrder();
	if (keys.size() < 2)
	{
		ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
		return;
	}
	// Which of the selected CDs each action fits.
	std::vector<std::string> theirs, listable, dupable, loud, replaced, pictured;
	for (const std::string& k : keys)
	{
		const Cd* cd = FindCd(k);
		if (!cd) continue;
		if (cd->mine || cd->shared) theirs.push_back(k);
		if (k != kRandomKey && k != kAutoKey) listable.push_back(k);
		if (cd->mine && !cd->shared && cd->exists) dupable.push_back(k);
		if (HasVolume(k) && SongVolumeDb(k) != 0.0f) loud.push_back(k);
		if (!cd->mine && !cd->shared)
		{
			int via = -1;
			if (!PlaysInsteadOf(k, &via).empty() && via < 0) replaced.push_back(k);
		}
		if (HasArt(k)) pictured.push_back(k);
	}
	const int n = (int)keys.size();
	ImGui::TextDisabled("%s", FormatText(L("%d CDs selected").c_str(), n).c_str());
	ImGui::Separator();
	// A playlist: the CDs join its end, in the shelf's order.
	if (ImGui::BeginMenu(FormatText(L("Add %d to a playlist").c_str(), (int)listable.size()).c_str(), !listable.empty()))
	{
		const std::vector<Playlist>& lists = Playlists();
		int into = -1;
		for (int i = 0; i < (int)lists.size(); ++i)
			if (!lists[i].autoKind && ImGui::MenuItem((lists[i].name + "##pl" + std::to_string(i)).c_str()))
				into = i;
		ImGui::Separator();
		if (ImGui::MenuItem(L("New playlist").c_str()))
		{
			into = AddPlaylist(L("New playlist"));
			Ui().selectedPlaylist = into;
			SaveSoon();
		}
		if (into >= 0)
		{
			for (const std::string& k : listable)
				InsertItem(into, -1, k);
			m_message = FormatText(L("Added %d CDs to \"%s\".").c_str(), (int)listable.size(), Playlists()[into].name.c_str());
		}
		ImGui::EndMenu();
	}
	if (listable.size() < keys.size())
		ImGui::SetItemTooltip("%s", L("Random and Auto cannot go in a playlist (Shuffle mixes a playlist up).").c_str());
	// A folder: only the user's songs (and shared ones) go in folders.
	if (ImGui::BeginMenu(FormatText(L("Move %d to a folder").c_str(), (int)theirs.size()).c_str(), !theirs.empty()))
	{
		int to = -2;
		std::string name;
		if (ImGui::MenuItem(L("No folder").c_str())) { to = -1; name = L("No folder"); }
		for (int f = 0; f < (int)Folders().size(); ++f)
			if (ImGui::MenuItem((Folders()[f].name + "##f" + std::to_string(f)).c_str())) { to = f; name = Folders()[f].name; }
		if (to >= -1)
		{
			for (const std::string& k : theirs)
				MoveToFolder(k, to);
			m_message = FormatText(L("Put %d CDs in \"%s\".").c_str(), (int)theirs.size(), name.c_str());
		}
		ImGui::EndMenu();
	}
	if (theirs.empty())
		ImGui::SetItemTooltip("%s", L("Only your own songs go in folders; the game's songs stay in the Vanilla OST.").c_str());
	if (ImGui::MenuItem(FormatText(L("Duplicate %d").c_str(), (int)dupable.size()).c_str(), nullptr, false, !dupable.empty()))
	{
		int made = 0;
		for (const std::string& k : dupable)
			made += DuplicateSong(k).empty() ? 0 : 1;
		m_message = FormatText(L("Copied %d of %d songs.").c_str(), made, (int)dupable.size());
	}
	ImGui::SetItemTooltip("%s", L("A copy of each of your selected songs (its own file, same volume and picture).").c_str());
	if (ImGui::MenuItem(FormatText(L("Volume back to 0 dB (%d)").c_str(), (int)loud.size()).c_str(), nullptr, false, !loud.empty()))
	{
		for (const std::string& k : loud)
			SetSongVolumeDb(k, 0.0f);
		m_volumeFor.clear();
	}
	ImGui::SetItemTooltip("%s", L("The original volume again, everywhere these CDs play.").c_str());
	if (ImGui::MenuItem(FormatText(L("Remove the replacements (%d)").c_str(), (int)replaced.size()).c_str(), nullptr, false, !replaced.empty()))
		for (const std::string& k : replaced)
			SetReplacement(k, "");
	if (ImGui::MenuItem(FormatText(L("Use the game's picture (%d)...").c_str(), (int)pictured.size()).c_str(), nullptr, false, !pictured.empty()))
	{
		m_gamePicCds = pictured;
		m_openGamePic = true;
	}
	ImGui::Separator();
	if (ImGui::MenuItem(FormatText(L("Delete %d...").c_str(), (int)theirs.size()).c_str(), nullptr, false, !theirs.empty()))
		AskDelete(theirs);
	ImGui::SetItemTooltip("%s", (theirs.size() < keys.size() ? L("Your selected songs only: the game's own cannot be deleted.") + "\n" : std::string()).append(L("Delete key: the same.")).c_str());
	if (ImGui::MenuItem(L("Clear the selection").c_str()))
		m_selected.clear();
	ImGui::EndPopup();
}

void JukeboxWindow::PlayOrAsk(const std::string& key)
{
	// In someone else's listening party: what plays here is theirs to pick, so ask first.
	if (MusicShare::ShouldAskBeforePlaying() && key != kAutoKey)
	{
		m_askKey = key;
		m_askPlaylist = -1;
		m_openAsk = true;
		return;
	}
	PlayCd(key);
}

void JukeboxWindow::PlayPlaylistOrAsk(int index)
{
	if (MusicShare::ShouldAskBeforePlaying())
	{
		m_askKey.clear();
		m_askPlaylist = index;
		m_openAsk = true;
		return;
	}
	PlayPlaylist(index);
}

void JukeboxWindow::DrawAskModal()
{
	if (m_openAsk)
	{
		ImGui::OpenPopup("##jb_ask");
		m_openAsk = false;
	}
	ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	SolidPopup solid;
	if (!ImGui::BeginPopupModal("##jb_ask", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar))
		return;
	const float em = LabUi::Em();
	const std::string owner = MusicShare::OwnerName();
	const Cd* cd = m_askKey.empty() ? nullptr : FindCd(m_askKey);
	const std::string what = cd ? "\"" + cd->title + "\"" : m_askPlaylist >= 0 && m_askPlaylist < (int)Playlists().size()
		? FormatText(L("the playlist \"%s\"").c_str(), Playlists()[m_askPlaylist].name.c_str()) : std::string("-");
	ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 420.0f * em);
	ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Gold()), "%s", FormatText(L("%s picks the music in this listening party").c_str(), owner.c_str()).c_str());
	ImGui::Spacing();
	ImGui::TextUnformatted(FormatText(L("You are listening along with %s. Playing %s yourself means only you hear it, and you stop listening along.").c_str(),
		owner.c_str(), what.c_str()).c_str());
	ImGui::PopTextWrapPos();
	ImGui::Spacing();
	const bool dj = MusicShare::IAmDj();
	const bool canAsk = cd && MusicShare::CanSuggestCd(m_askKey);
	if (MusicShare::IAmListenOnly())
		ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Faint()), "%s",
			FormatText(L("%s set you to listen only in this party, so you cannot ask for songs.").c_str(), owner.c_str()).c_str());
	bool close = false;
	if (canAsk)
	{
		if (LabUi::Button((dj ? L("Play it for everyone") : FormatText(L("Ask %s to play it").c_str(), owner.c_str())).c_str(), true))
		{
			MusicShare::Suggest(m_askKey);
			close = true;
		}
		LabUi::ItemTip(dj ? L("You are a DJ in this party: it plays for everyone, sent from here.").c_str()
			: FormatText(L("%s gets a request to play it or not. If they do, everyone hears it in moments: you send it to whoever lacks it.").c_str(), owner.c_str()).c_str());
		ImGui::SameLine(0.0f, 6.0f * em);
	}
	if (LabUi::Button(L("Play it just for me").c_str()))
	{
		if (cd) PlayCd(m_askKey);
		else if (m_askPlaylist >= 0) PlayPlaylist(m_askPlaylist);
		close = true;
	}
	ImGui::SameLine(0.0f, 6.0f * em);
	if (LabUi::Button(L("Cancel").c_str()) || ImGui::IsKeyPressed(ImGuiKey_Escape))
		close = true;
	if (close)
	{
		m_askKey.clear();
		m_askPlaylist = -1;
		ImGui::CloseCurrentPopup();
	}
	ImGui::EndPopup();
}

void JukeboxWindow::DrawConfirmModals()
{
	DrawAskModal();
	DrawPlaylistModals();
	if (m_openDelete)
	{
		ImGui::OpenPopup("##jb_delete");
		m_openDelete = false;
	}
	ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	SolidPopup solidDelete;
	if (ImGui::BeginPopupModal("##jb_delete", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar))
	{
		// One song: by its name. Several: how many, and what happens to each kind.
		int keptN = 0;
		for (const std::string& k : m_deleteCds) keptN += k.rfind("file:", 0) == 0 ? 1 : 0;
		const int n = (int)m_deleteCds.size(), goneN = n - keptN;
		ImGui::PushTextWrapPos(ImGui::GetFontSize() * 26.0f);
		if (n == 1)
		{
			const bool kept = keptN == 1;
			ImGui::TextUnformatted(kept ? L("Remove this song from the Jukebox?").c_str() : L("Delete this song?").c_str());
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kept ? LabUi::Gold() : LabUi::Bad()), "%s", FormatText(kept ? L("Take \"%s\" out of the Jukebox? Your file stays where it is.").c_str()
				: L("Delete \"%s\"? It goes from every playlist and replacement and from disk.").c_str(), TitleOf(m_deleteCds[0]).c_str()).c_str());
		}
		else
		{
			ImGui::TextUnformatted(FormatText(goneN > 0 ? L("Delete %d songs?").c_str() : L("Remove %d songs from the Jukebox?").c_str(), n).c_str());
			if (goneN > 0)
				ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Bad()), "%s",
					FormatText(L("%d of them go from every playlist and replacement and from disk.").c_str(), goneN).c_str());
			if (keptN > 0)
				ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Gold()), "%s",
					FormatText(L("%d of them are files you keep elsewhere: they only leave the Jukebox, the files stay where they are.").c_str(), keptN).c_str());
		}
		ImGui::PopTextWrapPos();
		ImGui::Spacing();
		const std::string yes = n == 1 ? (keptN == 1 ? L("Remove") : L("Delete"))
			: FormatText(goneN > 0 ? L("Delete %d").c_str() : L("Remove %d").c_str(), n);
		if (LabUi::Button(yes.c_str(), true))
		{
			for (const std::string& k : m_deleteCds)
			{
				DeleteSong(k);
				m_selected.erase(k);
			}
			if (n > 1)
				m_message = FormatText(goneN > 0 ? L("Deleted %d songs.").c_str() : L("Took %d songs out of the Jukebox.").c_str(), n);
			m_deleteCds.clear();
			ImGui::CloseCurrentPopup();
		}
		ImGui::SameLine();
		if (LabUi::Button(L("Cancel").c_str()) || ImGui::IsKeyPressed(ImGuiKey_Escape))
		{
			m_deleteCds.clear();
			ImGui::CloseCurrentPopup();
		}
		ImGui::EndPopup();
	}
	// "Use the game's pictures" for several CDs at once.
	if (m_openGamePic)
	{
		ImGui::OpenPopup("##jb_gamepics");
		m_openGamePic = false;
	}
	ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	{
		SolidPopup solidPics;
		if (ImGui::BeginPopupModal("##jb_gamepics", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar))
		{
			const int n = (int)m_gamePicCds.size();
			ImGui::TextUnformatted(FormatText(L("Use the game's picture for %d CDs?").c_str(), n).c_str());
			ImGui::PushTextWrapPos(ImGui::GetFontSize() * 26.0f);
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Bad()), "%s",
				FormatText(L("%d CDs go back to the game's own picture; the pictures you made for them are removed.").c_str(), n).c_str());
			ImGui::PopTextWrapPos();
			ImGui::Spacing();
			if (LabUi::Button(L("Use the game's picture").c_str(), true))
			{
				for (const std::string& k : m_gamePicCds)
					ClearPicture(k);
				LOG(1, "[Jukebox] CD pictures of %d CDs: back to the game's\n", n);
				m_gamePicCds.clear();
				ImGui::CloseCurrentPopup();
			}
			ImGui::SameLine();
			if (LabUi::Button(L("Cancel").c_str()) || ImGui::IsKeyPressed(ImGuiKey_Escape))
			{
				m_gamePicCds.clear();
				ImGui::CloseCurrentPopup();
			}
			ImGui::EndPopup();
		}
	}
	if (m_openNotPickable)
	{
		ImGui::OpenPopup("##jb_notpick");
		m_openNotPickable = false;
	}
	ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	{
		SolidPopup solidPick;
		if (ImGui::BeginPopupModal("##jb_notpick", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar))
		{
			ImGui::TextUnformatted(L("Character select cannot play this CD").c_str());
			ImGui::PushTextWrapPos(ImGui::GetFontSize() * 26.0f);
			ImGui::TextDisabled("%s", FormatText(L("\"%s\" is not one of the songs character select's music menu offers (only the game's own battle songs are). You can still listen to it, or have it play in place of one of those songs with a replacement or a playlist.").c_str(),
				TitleOf(m_notPickable).c_str()).c_str());
			ImGui::PopTextWrapPos();
			ImGui::Spacing();
			if (LabUi::IconTextButton("##np_listen", LabUi::Icon_Play, L("Listen").c_str(), true, !CanPlay(m_notPickable)))
			{
				PlayCd(m_notPickable);
				ImGui::CloseCurrentPopup();
			}
			ImGui::SameLine();
			if (LabUi::Button(L("OK").c_str()))
				ImGui::CloseCurrentPopup();
			ImGui::EndPopup();
		}
	}
	if (m_openReset)
	{
		ImGui::OpenPopup("##jb_reset");
		m_openReset = false;
	}
	ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	SolidPopup solidReset;
	if (ImGui::BeginPopupModal("##jb_reset", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar))
	{
		ImGui::TextUnformatted(L("Reset the Jukebox?").c_str());
		ImGui::TextDisabled("%s", L("Every replacement and playlist is emptied and every song is the game's own again. Your songs and pictures stay. This cannot be undone.").c_str());
		if (LabUi::Button(L("Reset").c_str(), true))
		{
			ResetAll();
			BgmReplacementManager::GetInstance().UnassignAll();
			ImGui::CloseCurrentPopup();
		}
		ImGui::SameLine();
		if (LabUi::Button(L("Cancel").c_str()))
			ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
	}
}

// ---- file dialogs, and import/export outcomes --------------------------------------------

void JukeboxWindow::PollDialogs()
{
	NativeFileDialog::Result result;
	if (NativeFileDialog::Consume(kAddSongsOwner, &result) && result.accepted && !result.paths.empty())
	{
		const int added = AddSongs(result.paths);
		m_message = FormatText(L("%d song(s) added, converting.").c_str(), added);
	}
	if (NativeFileDialog::Consume(kExportOwner, &result) && result.accepted && !result.path.empty())
		Export(result.path, (FileScope)m_exportScope, m_exportIndex, m_exportCd);
	if (NativeFileDialog::Consume(kImportOwner, &result) && result.accepted && !result.path.empty())
	{
		ImportAnyFile(result.path);
	}
	std::string fileMessage;
	bool fileOk = true;
	if (ConsumeFileMessage(fileMessage, fileOk))
		m_message = fileMessage;
}

// ---- Music sharing ---------------------------------------------------------------------------

// Online only, and only in the Jukebox (never over the game): who picks the music, whether this
// side hears it, what is arriving, and the other player's suggestions.
void JukeboxWindow::DrawSharingStrip()
{
	const MusicShare::Status st = MusicShare::GetStatus();
	const std::vector<MusicShare::Suggestion>& sugg = MusicShare::Suggestions();
	if (!st.online && sugg.empty())
		return;
	const float em = LabUi::Em();
	LabUi::BeginCard("##jb_share", 0.0f, 0.0f, -1.0f, false);
	auto icon = [&](LabUi::Icon i, ImU32 col) {
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const float s = ImGui::GetFrameHeight();
		LabUi::DrawIcon(ImGui::GetWindowDrawList(), i, ImVec2(p.x + s * 0.5f, p.y + s * 0.5f), s * 0.7f, col);
		ImGui::Dummy(ImVec2(s, s));
		ImGui::SameLine(0.0f, 6.0f * em);
		ImGui::AlignTextToFramePadding();
	};
	auto rightButtons = [&](std::initializer_list<std::string> labels) {
		float w = 0.0f;
		for (const std::string& l : labels) w += ImGui::CalcTextSize(l.c_str()).x + 26.0f * em;
		LabUi::SameLineRight(w);
	};
	if (st.deciding)
	{
		icon(LabUi::Icon_People, MusicShare::SharingOn() ? LabUi::Good() : LabUi::Faint());
		if (!MusicShare::SharingOn())
		{
			ImGui::TextUnformatted(L("You pick the music. Sharing is off, so the others hear their own.").c_str());
			const std::string on = L("Share");
			rightButtons({ on });
			if (LabUi::Button(on.c_str(), true)) MusicShare::SetSharingOn(true);
		}
		else if (st.syncing)
		{
			// Waiting for the listeners to start the next song together.
			const std::string line = FormatText(L("Starting \"%s\" together... waiting for %s (%d s at most).").c_str(),
				st.syncTitle.c_str(), st.syncWaitingFor.empty() ? "-" : st.syncWaitingFor.c_str(), (int)(st.syncSecondsLeft + 0.99f));
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Gold()), "%s", line.c_str());
			const std::string now = L("Start now");
			rightButtons({ now });
			if (LabUi::Button(now.c_str(), true)) MusicShare::StartNow();
			LabUi::ItemTip(L("Start it on this side now; whoever is not ready joins as soon as they are.").c_str());
		}
		else
		{
			std::string line = st.listeners == 1 ? L("You pick the music: 1 player listens along.")
				: FormatText(L("You pick the music: %d players listen along.").c_str(), st.listeners);
			if (st.preparing) line += " " + L("Getting your song ready to send...");
			ImGui::TextUnformatted(line.c_str());
		}
	}
	else if (st.deciderId)
	{
		const std::string listen = L("Listen along"), stop = L("Stop listening"), block = L("Block");
		if (!MusicShare::ListenAlongOn())
		{
			icon(LabUi::Icon_People, LabUi::Faint());
			ImGui::TextUnformatted(FormatText(L("%s picks the music. You are not listening along.").c_str(), st.deciderName.c_str()).c_str());
			rightButtons({ listen });
			if (LabUi::Button(listen.c_str(), true)) MusicShare::ListenAlongNow();
		}
		else if (st.overridden)
		{
			icon(LabUi::Icon_People, LabUi::Gold());
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Gold()), "%s", FormatText(L("Not synced: %s plays \"%s\".").c_str(), st.deciderName.c_str(), st.deciderTitle.c_str()).c_str());
			rightButtons({ listen });
			if (LabUi::Button(listen.c_str(), true)) MusicShare::ListenAlongNow();
		}
		else if (!st.mismatch.empty())
		{
			// The same name, a different file: playing "it" would not be what the decider hears.
			icon(LabUi::Icon_People, LabUi::Gold());
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Gold()), "%s",
				FormatText(L("Not synced: %s plays \"%s\", but your game's file of it is different (edited or another version), so yours would not be the same song.").c_str(),
					st.deciderName.c_str(), st.mismatch.c_str()).c_str());
		}
		else if (st.syncing)
		{
			icon(LabUi::Icon_People, st.syncReady ? LabUi::Good() : LabUi::Gold());
			const std::string line = st.syncReady
				? FormatText(L("Ready: starting \"%s\" together with %s...").c_str(), st.deciderTitle.c_str(), st.deciderName.c_str())
				: FormatText(L("%s picked \"%s\": getting it ready to start together...").c_str(), st.deciderName.c_str(), st.deciderTitle.c_str());
			ImGui::TextUnformatted(line.c_str());
		}
		else
		{
			icon(LabUi::Icon_People, st.synced ? LabUi::Good() : LabUi::Soft());
			const std::string line = !st.deciderPlaying ? FormatText(L("%s picks the music.").c_str(), st.deciderName.c_str())
				: st.synced ? FormatText(L("Listening along with %s: \"%s\".").c_str(), st.deciderName.c_str(), st.deciderTitle.c_str())
				: FormatText(L("%s plays \"%s\".").c_str(), st.deciderName.c_str(), st.deciderTitle.c_str());
			LabUi::TextEllipsis(ImGui::GetWindowDrawList(), ImGui::GetCursorScreenPos(), ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x - 220.0f * em, line.c_str(), LabUi::Text());
			ImGui::Dummy(ImVec2(1.0f, ImGui::GetTextLineHeight()));
			rightButtons({ stop, block });
			if (LabUi::Button(stop.c_str())) MusicShare::SetListenAlongOn(false);
			LabUi::ItemTip(L("Hear your own music instead (the Jukebox's \"Shared with you\" shelf turns it back on).").c_str());
			ImGui::SameLine(0.0f, 6.0f * em);
			if (LabUi::Button(block.c_str())) MusicShare::Block(st.deciderId, st.deciderName);
			LabUi::ItemTip(FormatText(L("Never use music from %s (undo on the \"Shared with you\" shelf).").c_str(), st.deciderName.c_str()).c_str());
		}
	}
	else if (st.online)
	{
		icon(LabUi::Icon_People, LabUi::Faint());
		ImGui::TextDisabled("%s", L("Online with other mod players: the one who picks the stage and song shares their music.").c_str());
	}
	if (st.downloading)
	{
		const ImVec2 b = ImGui::GetCursorScreenPos();
		const float w = (std::min)(220.0f * em, ImGui::GetContentRegionAvail().x * 0.4f), bh = 5.0f * em;
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const float by = b.y + (ImGui::GetFrameHeight() - bh) * 0.5f;
		draw->AddRectFilled(ImVec2(b.x, by), ImVec2(b.x + w, by + bh), LabUi::Field(), bh);
		draw->AddRectFilled(ImVec2(b.x, by), ImVec2(b.x + w * st.progress, by + bh), LabUi::Accent(), bh);
		ImGui::Dummy(ImVec2(w, ImGui::GetFrameHeight()));
		ImGui::SameLine(0.0f, 8.0f * em);
		ImGui::AlignTextToFramePadding();
		ImGui::TextDisabled("%s", FormatText(L("Getting \"%s\"... %d%%").c_str(), st.downloadTitle.c_str(), (int)(st.progress * 100.0f)).c_str());
	}
	// Requests, newest first (the toast over the game shows the same).
	if (!sugg.empty())
	{
		ImGui::Spacing();
		if (sugg.size() > 1)
		{
			ImGui::AlignTextToFramePadding();
			ImGui::TextDisabled("%s", FormatText(L("%d song requests").c_str(), (int)sugg.size()).c_str());
			const std::string all = L("No to all");
			rightButtons({ all });
			if (LabUi::Button(all.c_str())) MusicShare::DismissAll();
		}
		const std::vector<MusicShare::Suggestion> list(sugg.rbegin(), sugg.rend());
		for (const MusicShare::Suggestion& r : list)
		{
			ImGui::PushID((int)r.id);
			icon(LabUi::Icon_Note, LabUi::Accent());
			ImGui::TextUnformatted(FormatText(L("%s asks to play \"%s\".").c_str(), r.fromName.c_str(), r.title.c_str()).c_str());
			const std::string play = L("Play now"), next = L("Play next"), no = L("No"), block = L("Block");
			const bool canNext = MusicShare::CanPlayNext();
			if (canNext) rightButtons({ play, next, no, block }); else rightButtons({ play, no, block });
			bool acted = false;
			if (LabUi::Button(play.c_str(), true)) { MusicShare::AcceptSuggestion(r.id, false); acted = true; }
			LabUi::ItemTip(L("Everyone hears it in a moment: it is sent by whoever asked.").c_str());
			if (canNext)
			{
				ImGui::SameLine(0.0f, 6.0f * em);
				if (LabUi::Button(next.c_str())) { MusicShare::AcceptSuggestion(r.id, true); acted = true; }
				LabUi::ItemTip(L("After the song playing now; then your queue goes on.").c_str());
			}
			ImGui::SameLine(0.0f, 6.0f * em);
			if (LabUi::Button(no.c_str())) { MusicShare::DismissSuggestion(r.id); acted = true; }
			ImGui::SameLine(0.0f, 6.0f * em);
			if (LabUi::Button(block.c_str())) { MusicShare::Block(r.fromId, r.fromName); acted = true; }
			ImGui::PopID();
			if (acted) break;
		}
	}
	LabUi::EndCard();
}

