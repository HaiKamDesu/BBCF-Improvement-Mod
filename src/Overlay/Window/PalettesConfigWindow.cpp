#include "PalettesConfigWindow.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Widget/SteamUserMenu.h"
#include "Overlay/Seasonal.h"
#include "Overlay/Window/DisplayConfirm.h"

#include "Core/NativeFileDialog.h"

#include "Core/interfaces.h"
#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Core/utils.h"
#include "Network/TestLink.h"
#include "Game/characters.h"
#include "Game/ReplayAi/ReplayBrowser.h"
#include "Game/ReplayAi/ReplayDb.h"
#include "Overlay/SteamAvatars.h"
#include "Overlay/imgui_utils.h"
#include "Overlay/Logger/ImGuiLogger.h"
#include "Palette/impl_templates.h"
#include "Palette/PaletteBlockList.h"
#include "Palette/PaletteManager.h"
#include "Palette/PaletteSlots.h"
#include "Overlay/NotificationBar/NotificationBar.h"
#include "Palette/PaletteSheet.h"
#include "Palette/PaletteThumbnails.h"
#include "Palette/PngPalette.h"

#include "imgui_internal.h"

#include <Windows.h>

#include <cfloat>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <mutex>
#include <thread>

namespace
{
	// In-game color slots per character: 24, or 48/100 with the PaletteSlotCount setting.
	int SlotCount()
	{
		return PaletteSlots::Count();
	}
	const int kSwatchColorCount = 10;    // preview colors shown per palette

	bool NamesEqual(const std::string& a, const std::string& b)
	{
		return _stricmp(a.c_str(), b.c_str()) == 0;
	}

	// palettes.ini values resolved by PaletteManager::ApplyDefaultCustomPalette
	// at color-select time; they have no palette file behind them.
	const char* kRandomIniValue = "Random";
	const char* kRandomExcludeDefaultIniValue = "Random_Exclude_Default";

	std::string DisplayNameForSlotValue(const std::string& value)
	{
		if (NamesEqual(value, kRandomIniValue))
			return Messages.Palette_random_label();
		if (NamesEqual(value, kRandomExcludeDefaultIniValue))
			return Messages.Palette_random_exclude_label();
		return value;
	}

	std::string FileNameFromPath(const std::string& path)
	{
		const size_t slash = path.find_last_of("\\/");
		return slash == std::string::npos ? path : path.substr(slash + 1);
	}

	bool HasExtension(const std::string& fileName, const char* extension)
	{
		const size_t dot = fileName.rfind('.');
		if (dot == std::string::npos)
			return false;
		return _stricmp(fileName.c_str() + dot, extension) == 0;
	}

	// PNG palette interchange (PLTE chunk), the format UNI2 Improvement Mod and unPAC use.
	constexpr const char* kPngFileExtension = ".png";

	// The width of the detail panel is window geometry, so it lives with the window
	// geometry - in ImGui's own menus.ini, next to the size and position of the window it
	// belongs to - rather than in settings.ini, where it would show up as a row asking the
	// user to type a pixel count.
	//
	// ImGui parses that file on the first frame, so the handler has to be registered
	// during init; a handler added later never sees the lines it was meant to read.
	float g_detailPanelWidth = 340.0f;

	void* PalettesLayout_ReadOpen(ImGuiContext*, ImGuiSettingsHandler*, const char* name)
	{
		return strcmp(name, "Layout") == 0 ? (void*)1 : nullptr;
	}

	void PalettesLayout_ReadLine(ImGuiContext*, ImGuiSettingsHandler*, void*, const char* line)
	{
		float width = 0.0f;
		if (sscanf_s(line, "DetailPanelWidth=%f", &width) == 1 && width > 0.0f)
			g_detailPanelWidth = width;
	}

	void PalettesLayout_WriteAll(ImGuiContext*, ImGuiSettingsHandler* handler, ImGuiTextBuffer* buf)
	{
		buf->appendf("[%s][Layout]\n", handler->TypeName);
		buf->appendf("DetailPanelWidth=%.0f\n\n", g_detailPanelWidth);
	}

	constexpr const char* kFileDialogOwner = "palettes_window";
	constexpr int kFileDialogExportPalette = 0;
	constexpr int kFileDialogImportPalette = 1;

	// The picker thread only asks for a path; the palette waits here and is written on the
	// UI thread once the answer comes back. IMPL_t is not copy-assignable, so it is held as
	// raw bytes rather than a value.
	std::vector<unsigned char> g_pendingExportPaletteBytes;
	std::string g_pendingExportPalName;

	// Palettes can sit in subfolders and exist as .cfpl or legacy .hpl; legacy
	// ones may also have companion "<name>_effect0X.hpl" / "<name>_effectbloom.hpl"
	// files that would turn into load errors if left behind, so those go too.
	bool MatchesPaletteOrCompanion(const std::string& baseName, const std::string& palName)
	{
		if (NamesEqual(baseName, palName))
			return true;

		if (baseName.size() <= palName.size() ||
			_strnicmp(baseName.c_str(), palName.c_str(), palName.size()) != 0)
			return false;

		const char* suffix = baseName.c_str() + palName.size();
		return _strnicmp(suffix, "_effect0", 8) == 0 || _stricmp(suffix, "_effectbloom") == 0;
	}

	// Every file of a palette under a folder (subfolders too): the .cfpl / .hpl itself and its
	// _effect0X / _effectbloom companions - the same set DeletePaletteFilesRecursive removes.
	// The characters a palette name may have: the same set the editor's Save palette field allows.
	int FilterPaletteNameChars(ImGuiInputTextCallbackData* data)
	{
		if (data->EventChar < 256 && strchr(" qwertzuiopasdfghjklyxcvbnmQWERTZUIOPASDFGHJKLYXCVBNM0123456789_.()[]!@&+-'^,;{}$=", (char)data->EventChar))
			return 0;
		return 1;
	}

	void CollectPaletteFilesRecursive(const std::string& folder, const std::string& palName, std::vector<std::string>& out)
	{
		WIN32_FIND_DATAA data;
		HANDLE hFind = FindFirstFileA((folder + "*").c_str(), &data);
		if (hFind == INVALID_HANDLE_VALUE)
			return;
		do
		{
			if (strcmp(data.cFileName, ".") == 0 || strcmp(data.cFileName, "..") == 0)
				continue;
			if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
			{
				CollectPaletteFilesRecursive(folder + data.cFileName + "\\", palName, out);
				continue;
			}
			const std::string fileName = data.cFileName;
			if (!HasExtension(fileName, IMPL_FILE_EXTENSION) && !HasExtension(fileName, LEGACY_HPL_FILE_EXTENSION))
				continue;
			if (MatchesPaletteOrCompanion(fileName.substr(0, fileName.rfind('.')), palName))
				out.push_back(folder + fileName);
		} while (FindNextFileA(hFind, &data));
		FindClose(hFind);
	}

	void DeletePaletteFilesRecursive(const std::string& folder, const std::string& palName, int& deletedCount)
	{
		WIN32_FIND_DATAA data;
		HANDLE hFind = FindFirstFileA((folder + "*").c_str(), &data);
		if (hFind == INVALID_HANDLE_VALUE)
			return;

		do
		{
			if (strcmp(data.cFileName, ".") == 0 || strcmp(data.cFileName, "..") == 0)
				continue;

			if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
			{
				DeletePaletteFilesRecursive(folder + data.cFileName + "\\", palName, deletedCount);
				continue;
			}

			const std::string fileName = data.cFileName;
			if (!HasExtension(fileName, IMPL_FILE_EXTENSION) &&
				!HasExtension(fileName, LEGACY_HPL_FILE_EXTENSION))
				continue;

			const std::string baseName = fileName.substr(0, fileName.rfind('.'));
			if (!MatchesPaletteOrCompanion(baseName, palName))
				continue;

			if (DeleteFileA((folder + fileName).c_str()))
			{
				++deletedCount;
				g_imGuiLogger->Log("[system] Deleted palette file '%s'\n", (folder + fileName).c_str());
			}
			else
			{
				g_imGuiLogger->Log("[error] Failed to delete palette file '%s'\n", (folder + fileName).c_str());
			}
		} while (FindNextFileA(hFind, &data));
		FindClose(hFind);
	}
}

void PalettesConfigWindow::RegisterLayoutSettings()
{
	// AddSettingsHandler asserts if the type is already registered, and initialization can
	// run again after a device loss.
	if (ImGui::FindSettingsHandler("BBCFIMPalettes"))
		return;

	ImGuiSettingsHandler handler;
	handler.TypeName = "BBCFIMPalettes";
	handler.TypeHash = ImHashStr("BBCFIMPalettes");
	handler.ReadOpenFn = PalettesLayout_ReadOpen;
	handler.ReadLineFn = PalettesLayout_ReadLine;
	handler.WriteAllFn = PalettesLayout_WriteAll;
	ImGui::AddSettingsHandler(&handler);

	PaletteEditorModal::RegisterLayoutSettings();
}

void PalettesConfigWindow::Open()
{
	BuildRows();
	// "###" keeps the popup ID stable regardless of the UI language.
	ImGui::OpenPopup("###palettes_modal");
}

void PalettesConfigWindow::BuildRows()
{
	m_draftSlots.clear();
	m_filter.Clear();
	m_draftAllowDownloads = Settings::settingsIni.allowPaletteDownloads;
	m_draftSlotCount = SavedSlotCount();

	PaletteManager* paletteManager = g_interfaces.pPaletteManager;
	if (!paletteManager)
	{
		m_groups.clear();
		return;
	}

	m_draftSlots = paletteManager->GetPaletteSlots();
	RebuildGroupsFromDraft();
}

void PalettesConfigWindow::RebuildGroupsFromDraft()
{
	m_groups.clear();

	PaletteManager* paletteManager = g_interfaces.pPaletteManager;
	if (!paletteManager)
		return;

	m_draftSlots.resize(getCharactersCount());
	for (auto& charSlots : m_draftSlots)
		charSlots.resize(SlotCount());

	const auto& customPalettes = paletteManager->GetCustomPalettesVector();
	for (int i = 0; i < getCharactersCount() && i < (int)customPalettes.size(); i++)
	{
		// Index 0 is the built-in "Default" entry; palettes past the online start
		// index were downloaded from opponents mid-session and have no local file.
		const int localPalCount = (std::min)((int)customPalettes[i].size(),
			paletteManager->GetOnlinePalsStartIndex((CharIndex)i));
		if (localPalCount <= 1)
			continue;

		CharacterGroup group;
		group.charIndex = i;
		group.charName = getCharacterNameByIndexA(i);

		// The two Random pseudo-entries lead the list so they can be assigned
		// to a color like any palette; the engine resolves them on selection.
		const char* specialValues[] = { kRandomIniValue, kRandomExcludeDefaultIniValue };
		for (int s = 0; s < 2; s++)
		{
			PaletteRow row;
			row.palIndex = -1 - s;
			row.isSpecial = true;
			row.name = specialValues[s];

			for (int slot = 1; slot <= SlotCount(); slot++)
			{
				if (NamesEqual(m_draftSlots[i][slot - 1], row.name))
				{
					row.assignedSlot = slot;
					break;
				}
			}

			group.rows.push_back(row);
		}

		for (int palIndex = 1; palIndex < localPalCount; palIndex++)
		{
			PaletteRow row;
			row.palIndex = palIndex;
			const char* palName = customPalettes[i][palIndex].palInfo.palName;
			row.name.assign(palName, strnlen(palName, IMPL_PALNAME_LENGTH));

			for (int slot = 1; slot <= SlotCount(); slot++)
			{
				if (NamesEqual(m_draftSlots[i][slot - 1], row.name))
				{
					row.assignedSlot = slot;
					break;
				}
			}

			group.rows.push_back(row);
		}

		m_groups.push_back(group);
	}

	// The grid was just rebuilt, so any selection points at a row that may no longer
	// exist. Drop it rather than risk indexing past the end.
	m_selectedRow = -1;
	if (m_selectedGroup < 0 || m_selectedGroup >= (int)m_groups.size())
		m_selectedGroup = 0;
}

void PalettesConfigWindow::AssignSlot(CharacterGroup& group, PaletteRow& row, int newSlot)
{
	if (newSlot == row.assignedSlot)
		return;

	std::vector<std::string>& charSlots = m_draftSlots[group.charIndex];

	if (row.assignedSlot > 0)
		charSlots[row.assignedSlot - 1].clear();

	if (newSlot > 0)
	{
		// A color can only hold one palette, so whoever occupied it gets unassigned.
		for (PaletteRow& other : group.rows)
			if (other.assignedSlot == newSlot)
				other.assignedSlot = 0;

		charSlots[newSlot - 1] = row.name;
	}

	row.assignedSlot = newSlot;
}

namespace
{
	// Import and export used to report only through g_imGuiLogger, which lives in the Log
	// window almost nobody has open - so a failed import looked exactly like the button
	// doing nothing at all. Every outcome now also goes to the on-screen notification bar,
	// which is visible whatever window has focus.
	// ImportFilesQuietly: outcomes are collected for one summary instead of a notification each.
	bool g_quietImport = false;
	std::vector<std::string>* g_quietFailures = nullptr;

	void ReportPaletteOutcome(const char* logLine, const std::string& notification)
	{
		if (g_imGuiLogger)
			g_imGuiLogger->Log("%s", logLine);
		if (g_quietImport)
		{
			if (g_quietFailures && strncmp(logLine, "[error]", 7) == 0)
				g_quietFailures->push_back(notification);
			return;
		}
		if (g_notificationBar)
			g_notificationBar->AddNotification(notification.c_str());
	}

	// --- The mod's current look (LabUi), for this window and its dialogs ---------------------

	// Popups at full opacity: the overlay's see-through setting would let the game show through
	// the text of a question that has to be answered.
	struct SolidPopup
	{
		SolidPopup()
		{
			ImVec4 c = ImGui::GetStyleColorVec4(ImGuiCol_PopupBg);
			c.w = 1.0f;
			ImGui::PushStyleColor(ImGuiCol_PopupBg, c);
			ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);
		}
		~SolidPopup() { ImGui::PopStyleVar(); ImGui::PopStyleColor(); }
	};

	// A dialog's title line: icon, title, and (faint, cut to fit) what it is about. With a close
	// id, an x at the right that returns true when clicked.
	bool DialogTitle(LabUi::Icon icon, ImU32 iconColour, const char* title, const char* subtitle = nullptr,
		const char* closeId = nullptr, const char* closeTip = nullptr)
	{
		const float em = LabUi::Em();
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const float side = ImGui::GetFrameHeight();
		LabUi::DrawIcon(ImGui::GetWindowDrawList(), icon, ImVec2(p.x + side * 0.5f, p.y + side * 0.5f), side * 0.78f, iconColour);
		ImGui::Dummy(ImVec2(side, side));
		ImGui::SameLine(0.0f, 8.0f * em);
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(title);
		const float closeW = closeId ? side + 6.0f * em : 0.0f;
		if (subtitle && *subtitle)
		{
			ImGui::SameLine(0.0f, 12.0f * em);
			const ImVec2 at = ImGui::GetCursorScreenPos();
			const float maxX = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x - closeW;
			LabUi::TextEllipsis(ImGui::GetWindowDrawList(), ImVec2(at.x, at.y + ImGui::GetStyle().FramePadding.y), maxX, subtitle, LabUi::Faint());
			ImGui::Dummy(ImVec2(1.0f, side));
		}
		bool close = false;
		if (closeId)
		{
			LabUi::SameLineRight(side);
			close = LabUi::IconButton(closeId, LabUi::Icon_Close, side, LabUi::Soft(), closeTip, false);
		}
		return close;
	}

	// A thin rule across the window, for between a dialog's parts.
	void Rule(float above = 2.0f, float below = 6.0f)
	{
		const float em = LabUi::Em();
		ImGui::Dummy(ImVec2(1.0f, above * em));
		const ImVec2 a = ImGui::GetCursorScreenPos();
		ImGui::GetWindowDrawList()->AddLine(a, ImVec2(a.x + ImGui::GetContentRegionAvail().x, a.y), LabUi::Line());
		ImGui::Dummy(ImVec2(1.0f, below * em));
	}

	// How wide a LabUi::Button / IconTextButton with this label is, for right-aligning a row.
	float ButtonWidth(const char* label)
	{
		return ImGui::CalcTextSize(label, nullptr, true).x + ImGui::GetStyle().FramePadding.x * 2.0f;
	}
	float IconTextButtonWidth(const char* label)
	{
		const float em = LabUi::Em();
		return 10.0f * em + 16.0f * em + 6.0f * em + ImGui::CalcTextSize(label, nullptr, true).x + 10.0f * em;
	}

	// The next item starts `width` before the window's right edge, on a line of its own (a
	// dialog's row of buttons).
	void RightAlign(float width)
	{
		ImGui::SetCursorPosX((std::max)(ImGui::GetCursorPosX(), ImGui::GetWindowContentRegionMax().x - width));
	}

	// A button that deletes something: filled with the warning red.
	bool DangerButton(const char* label, const ImVec2& size = ImVec2(0.0f, 0.0f))
	{
		ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(LabUi::Bad(0.80f)));
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertU32ToFloat4(LabUi::Bad(0.95f)));
		ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImGui::ColorConvertU32ToFloat4(LabUi::Bad(0.70f)));
		ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
		const bool pressed = ImGui::Button(label, size);
		ImGui::PopStyleColor(4);
		return pressed;
	}

	// A full-width row button with an icon, for the detail panel's actions.
	// tone: 0 plain, 1 accent (the main action), 2 danger (red text).
	bool WideButton(const char* id, LabUi::Icon icon, const char* label, int tone, const char* tooltip)
	{
		const float em = LabUi::Em();
		const float h = ImGui::GetFrameHeight();
		const ImVec2 size(ImGui::GetContentRegionAvail().x, h);
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const bool pressed = ImGui::InvisibleButton(id, size);
		const bool hovered = ImGui::IsItemHovered();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		ImU32 bg = hovered ? LabUi::FieldHover() : LabUi::Field();
		ImU32 fg = LabUi::Text();
		ImU32 iconColour = LabUi::Soft();
		if (tone == 1)
		{
			bg = LabUi::Accent(hovered ? 0.85f : 1.0f);
			fg = IM_COL32(255, 255, 255, 255);
			iconColour = fg;
		}
		else if (tone == 2)
		{
			bg = hovered ? LabUi::Bad(0.22f) : LabUi::Field();
			fg = LabUi::Bad();
			iconColour = fg;
		}
		draw->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), bg, 5.0f * em);
		const float iconW = 16.0f * em;
		LabUi::DrawIcon(draw, icon, ImVec2(pos.x + 10.0f * em + iconW * 0.5f, pos.y + h * 0.5f), iconW * 0.85f, iconColour);
		LabUi::TextEllipsis(draw, ImVec2(pos.x + 10.0f * em + iconW + 8.0f * em, pos.y + (h - ImGui::GetTextLineHeight()) * 0.5f),
			pos.x + size.x - 6.0f * em, label, fg);
		if (tooltip)
			LabUi::ItemTip(tooltip);
		return pressed;
	}

	// A character's heading in the grid: chevron, name, a faint count, a rule. Click to fold it.
	// Open by default; the state is kept for the session in ImGui's storage.
	bool SectionHeader(const char* id, const char* title, const char* desc)
	{
		const float em = LabUi::Em();
		ImGuiStorage* storage = ImGui::GetStateStorage();
		const ImGuiID key = ImGui::GetID(id);
		bool open = storage->GetBool(key, true);
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const float w = ImGui::GetContentRegionAvail().x;
		const float h = ImGui::GetFrameHeight();
		if (ImGui::InvisibleButton(id, ImVec2(w, h)))
		{
			open = !open;
			storage->SetBool(key, open);
		}
		const bool hovered = ImGui::IsItemHovered();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		if (hovered)
			draw->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), LabUi::RowHover(), 5.0f * em);
		const float textY = pos.y + (h - ImGui::GetTextLineHeight()) * 0.5f;
		ImGui::RenderArrow(draw, ImVec2(pos.x + 6.0f * em, textY), hovered ? LabUi::Text() : LabUi::Soft(),
			open ? ImGuiDir_Down : ImGuiDir_Right, 0.8f);
		const float titleX = pos.x + 24.0f * em;
		draw->AddText(ImVec2(titleX, textY), LabUi::Text(), title);
		if (desc && *desc)
			draw->AddText(ImVec2(titleX + ImGui::CalcTextSize(title).x + 10.0f * em, textY), LabUi::Faint(), desc);
		draw->AddLine(ImVec2(pos.x, pos.y + h), ImVec2(pos.x + w, pos.y + h), LabUi::Line());
		ImGui::Dummy(ImVec2(1.0f, 2.0f * em));
		return open;
	}

	// A small label on a dark pill, top-right corner at `corner` (the colour badge on a cell).
	void PillTopRight(ImDrawList* draw, const ImVec2& corner, const char* text, ImU32 colour)
	{
		const float em = LabUi::Em();
		const ImVec2 size = ImGui::CalcTextSize(text);
		const ImVec2 a(corner.x - size.x - 10.0f * em, corner.y);
		draw->AddRectFilled(a, ImVec2(corner.x, corner.y + size.y + 4.0f * em), LabUi::Panel(0.90f), 4.0f * em);
		draw->AddText(ImVec2(a.x + 5.0f * em, a.y + 2.0f * em), colour, text);
	}

	// ---- The Blocked dialog's players ----------------------------------------------------------

	// What Steam calls someone now; empty when it has not said yet (SteamAvatars asks it, so a
	// row with a picture fills in its name too).
	std::string SteamName(uint64_t steamId)
	{
		if (!steamId || !g_interfaces.pSteamFriendsWrapper)
			return std::string();
		const char* name = g_interfaces.pSteamFriendsWrapper->GetFriendPersonaName(CSteamID((uint64)steamId));
		if (!name || !*name || strcmp(name, "[unknown]") == 0)
			return std::string();
		return name;
	}

	// "a, b, c" (up to `max`, then "+N").
	std::string JoinNames(const std::vector<std::string>& names, size_t max = 3)
	{
		std::string out;
		for (size_t i = 0; i < names.size() && i < max; ++i)
			out += (out.empty() ? "" : ", ") + names[i];
		if (names.size() > max)
			out += " +" + std::to_string(names.size() - max);
		return out;
	}

	// "120 replays"; "200+ replays" when the database had more pages than were read.
	std::string ReplayCount(const ReplayDb::PlayerMatch& m)
	{
		return FormatText(L(m.partial ? "%d+ replays" : "%d replays").c_str(), m.total);
	}

	// A player search on the replay database (names, past names) or a custom Steam profile
	// link asked of Steam: both take a second or more, so on a worker thread, polled each frame.
	struct BlockLookup
	{
		std::string query;
		int state = 0;   // 0 nothing asked, 1 asking, 2 answered, 3 failed
		bool link = false;
		std::string error;
		std::vector<ReplayDb::PlayerMatch> players;
	};
	std::mutex g_blockLookupMutex;
	BlockLookup g_blockLookup;

	void StartBlockLookup(const std::string& query)
	{
		const bool link = query.find("steamcommunity.com/") != std::string::npos;
		{
			std::lock_guard<std::mutex> lock(g_blockLookupMutex);
			if (g_blockLookup.query == query && g_blockLookup.state != 0)
				return;
			g_blockLookup = BlockLookup();
			g_blockLookup.query = query;
			g_blockLookup.link = link;
			g_blockLookup.state = 1;
		}
		std::thread([query, link]() {
			BlockLookup r;
			r.query = query;
			r.link = link;
			uint64_t id = 0;
			if (link)
			{
				if (ReplayDb::ResolveSteamLink(query, id))
				{
					ReplayDb::PlayerMatch m;
					m.steamId = id;
					r.players.push_back(m);
					r.state = 2;
				}
				else
					r.state = 3;
			}
			else
				r.state = ReplayDb::SearchPlayers(query, 2, r.players, r.error) ? 2 : 3;
			std::lock_guard<std::mutex> lock(g_blockLookupMutex);
			if (g_blockLookup.query == query)
				g_blockLookup = r;
		}).detach();
	}

	BlockLookup GetBlockLookup()
	{
		std::lock_guard<std::mutex> lock(g_blockLookupMutex);
		return g_blockLookup;
	}

	// The people Steam says you played with lately, newest first.
	std::vector<uint64_t> RecentPlayers(size_t max)
	{
		std::vector<std::pair<int, uint64_t>> found;
		if (SteamFriendsWrapper* steam = g_interfaces.pSteamFriendsWrapper)
		{
			const int count = steam->GetCoplayFriendCount();
			for (int i = 0; i < count; ++i)
			{
				const CSteamID id = steam->GetCoplayFriend(i);
				found.push_back({ steam->GetFriendCoplayTime(id), id.ConvertToUint64() });
			}
		}
		std::sort(found.begin(), found.end(), [](const std::pair<int, uint64_t>& a, const std::pair<int, uint64_t>& b) { return a.first > b.first; });
		std::vector<uint64_t> out;
		for (size_t i = 0; i < found.size() && i < max; ++i)
			out.push_back(found[i].second);
		return out;
	}

	// A small heading over a list: icon, label, and a faint count.
	void ListHeading(LabUi::Icon icon, const char* label, int count = -1)
	{
		const float em = LabUi::Em();
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const float h = ImGui::GetTextLineHeight();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		LabUi::DrawIcon(draw, icon, ImVec2(p.x + 8.0f * em, p.y + h * 0.5f), 14.0f * em, LabUi::Soft());
		draw->AddText(ImVec2(p.x + 22.0f * em, p.y), LabUi::Soft(), label);
		if (count >= 0)
		{
			const std::string n = std::to_string(count);
			draw->AddText(ImVec2(p.x + 22.0f * em + ImGui::CalcTextSize(label).x + 8.0f * em, p.y), LabUi::Faint(), n.c_str());
		}
		ImGui::Dummy(ImVec2(1.0f, h + 4.0f * em));
	}

	// One person: Steam picture, name, a faint line under it, and a button at the right. The
	// same row for the blocked list and for the search results. True when the button is pressed.
	bool PersonRow(const char* id, uint64_t steamId, const std::string& name, bool nameKnown, const std::string& sub,
		const std::string& tip, LabUi::Icon icon, const char* button, const char* buttonTip, bool accent, bool disabled)
	{
		const float em = LabUi::Em();
		ImGui::PushID(id);
		const float rowH = 46.0f * em;
		const float rowW = ImGui::GetContentRegionAvail().x;
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const ImVec2 end(pos.x + rowW, pos.y + rowH);
		if (!ImGui::IsRectVisible(pos, end))
		{
			// Scrolled away: only its space (a long friends list must not ask Steam for every picture).
			ImGui::Dummy(ImVec2(rowW, rowH + 4.0f * em));
			ImGui::PopID();
			return false;
		}
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const bool hovered = ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(pos, end);
		draw->AddRectFilled(pos, end, hovered ? LabUi::RowHover() : LabUi::Row(), 6.0f * em);

		const float pic = 34.0f * em;
		const ImVec2 a(pos.x + 6.0f * em, pos.y + (rowH - pic) * 0.5f);
		SteamAvatars::Draw(draw, steamId, a, ImVec2(a.x + pic, a.y + pic));

		const float buttonW = IconTextButtonWidth(button);
		const float textX = a.x + pic + 10.0f * em;
		const float maxX = end.x - buttonW - 16.0f * em;
		const float line = ImGui::GetTextLineHeight();
		const float mid = pos.y + rowH * 0.5f;
		const float nameY = sub.empty() ? mid - line * 0.5f : mid - line - 1.0f * em;
		LabUi::TextEllipsis(draw, ImVec2(textX, nameY), maxX, name.c_str(), nameKnown ? LabUi::Text() : LabUi::Faint());
		if (!sub.empty())
			LabUi::TextEllipsis(draw, ImVec2(textX, mid + 1.0f * em), maxX, sub.c_str(), LabUi::Faint());
		// The picture and the text, for the tooltip with everything the row cuts short.
		ImGui::SetCursorScreenPos(pos);
		ImGui::InvisibleButton("##who", ImVec2((std::max)(1.0f, maxX - pos.x), rowH));
		LabUi::ItemTip(tip.c_str());
		SteamUserMenu::Attach(steamId, nameKnown ? name : std::string());

		ImGui::SetCursorScreenPos(ImVec2(end.x - buttonW - 6.0f * em, pos.y + (rowH - ImGui::GetFrameHeight()) * 0.5f));
		const bool pressed = LabUi::IconTextButton("##act", icon, button, accent, disabled);
		if (buttonTip)
			LabUi::ItemTip(buttonTip);
		ImGui::SetCursorScreenPos(ImVec2(pos.x, end.y + 4.0f * em));
		ImGui::Dummy(ImVec2(rowW, 0.0f));
		ImGui::PopID();
		return pressed;
	}
}

bool PalettesConfigWindow::ImportPaletteFile(const std::string& sourcePath, int charIndex)
{
	const std::string fileName = FileNameFromPath(sourcePath);
	const std::string folder = std::string("BBCF_IM\\Palettes\\") + getCharacterNameByIndexA(charIndex) + "\\";

	const bool isPng = HasExtension(fileName, kPngFileExtension);

	std::string baseName = fileName;
	std::string extension;
	const size_t dot = fileName.rfind('.');
	if (dot != std::string::npos)
	{
		baseName = fileName.substr(0, dot);
		extension = fileName.substr(dot);
	}

	if (isPng)
	{
		// A PNG is converted on the way in; what lands in the folder is a .cfpl whose
		// name has to survive the palInfo.palName field WritePaletteToFile builds its
		// path from.
		extension = IMPL_FILE_EXTENSION;
		baseName = baseName.substr(0, IMPL_PALNAME_LENGTH - 5);
	}

	std::string finalName = baseName;
	for (int suffix = 2; suffix < 1000; ++suffix)
	{
		const std::string candidate = folder + finalName + extension;
		if (GetFileAttributesW(utf8_to_utf16(candidate).c_str()) == INVALID_FILE_ATTRIBUTES)
			break;

		finalName = baseName + "_" + std::to_string(suffix);
	}

	const std::string destPath = folder + finalName + extension;

	if (isPng)
	{
		PngPalette::Imported imported;
		std::string error;
		if (!PngPalette::ReadPaletteFileEx(sourcePath, imported, error))
		{
			ReportPaletteOutcome(("[error] Unable to import '" + fileName + "' : " + error + "\n").c_str(),
				"Could not import " + fileName + ": " + error);
			return false;
		}

		// One page of a palette exported from the editor, not a palette: taken as the
		// character colours it would turn effect colours into a very strange palette.
		if (imported.paletteFile > 0)
		{
			const std::string message = FormatText(L("'%s' is the Effect %d page of a palette, not a whole palette. Open a palette in the editor, go to that effect file and use Import page.").c_str(),
				fileName.c_str(), imported.paletteFile);
			ReportPaletteOutcome(("[error] " + message + "\n").c_str(), message);
			return false;
		}

		// A PNG carries only the 1024 bytes of character colors - not the seven effect
		// files, and not the creator/description/bloom metadata. Where that data comes
		// from decides how lossy an import is.
		//
		// The usual workflow is export a palette, recolor it, import it back, and in that
		// case the original is still installed under the same name: base on it, so
		// everything a PNG cannot carry survives and only the colors change. Falling back
		// to the character's built-in template is for a PNG that came from somewhere else.
		IMPL_data_t palData;
		bool built = false;

		// Best case: the PNG carries everything itself, so the import is lossless no
		// matter whose machine it is on or whether the original .cfpl was ever here.
		if (imported.hasExtras)
		{
			palData.palInfo = imported.info;
			memcpy(palData.file0, imported.characterFile, IMPL_PALETTE_DATALEN);
			char* files[IMPL_PALETTE_FILES_COUNT - 1] = {
				palData.file1, palData.file2, palData.file3,
				palData.file4, palData.file5, palData.file6, palData.file7
			};
			for (int i = 0; i < IMPL_PALETTE_FILES_COUNT - 1; i++)
				memcpy(files[i], imported.effects[i], IMPL_PALETTE_DATALEN);
			built = true;
		}

		const int existingIndex = built ? -1 :
			g_interfaces.pPaletteManager->FindCustomPalIndex((CharIndex)charIndex, baseName.c_str());
		if (existingIndex >= 0)
		{
			const IMPL_data_t* existing =
				g_interfaces.pPaletteManager->GetCustomPalData((CharIndex)charIndex, existingIndex);
			if (existing)
			{
				palData = *existing;
				memcpy(palData.file0, imported.characterFile, IMPL_PALETTE_DATALEN);
				memset(palData.palInfo.palName, 0, IMPL_PALNAME_LENGTH);
				strncpy(palData.palInfo.palName, finalName.c_str(), IMPL_PALNAME_LENGTH - 1);
				built = true;
			}
		}

		if (!built)
		{
			built = g_interfaces.pPaletteManager->CreatePaletteFromCharacterFile(
				(CharIndex)charIndex, finalName, imported.characterFile, palData);
		}

		// Whatever the source, the file on disk is named after where it landed.
		memset(palData.palInfo.palName, 0, IMPL_PALNAME_LENGTH);
		strncpy(palData.palInfo.palName, finalName.c_str(), IMPL_PALNAME_LENGTH - 1);

		if (!built ||
			!g_interfaces.pPaletteManager->WritePaletteToFile((CharIndex)charIndex, &palData))
		{
			ReportPaletteOutcome(("[error] Failed to import palette '" + fileName + "' into '" + destPath + "'\n").c_str(),
				"Could not save the imported palette to " + destPath);
			return false;
		}
	}
	// Wide: an imported file can be named anything the user's filesystem allows.
	else if (CopyFileW(utf8_to_utf16(sourcePath).c_str(), utf8_to_utf16(destPath).c_str(), TRUE) != TRUE)
	{
		ReportPaletteOutcome(("[error] Failed to import palette '" + fileName + "' into '" + destPath + "'\n").c_str(),
			"Could not copy the palette to " + destPath);
		return false;
	}

	ReportPaletteOutcome(("[system] Imported palette '" + finalName + extension + "' for " +
			getCharacterNameByIndexA(charIndex) + "\n").c_str(),
		"Imported " + finalName + extension + " for " + getCharacterNameByIndexA(charIndex));

	// Register the new file. This re-reads palette folders and palettes.ini, but
	// the modal keeps its own draft, so unsaved assignment edits survive.
	if (!g_quietImport)   // (a batch reloads once, at its end)
		g_interfaces.pPaletteManager->ReloadAllPalettes([this]() { RebuildGroupsFromDraft(); });
	return true;
}

void PalettesConfigWindow::DeletePalette(int charIndex, const std::string& palName)
{
	const std::string folder = std::string("BBCF_IM\\Palettes\\") + getCharacterNameByIndexA(charIndex) + "\\";

	int deletedCount = 0;
	DeletePaletteFilesRecursive(folder, palName, deletedCount);

	if (deletedCount == 0)
	{
		g_imGuiLogger->Log("[error] No file found for palette '%s' (%s); nothing was deleted\n",
			palName.c_str(), getCharacterNameByIndexA(charIndex).c_str());
		return;
	}

	// Drop any draft color assignment pointing at the deleted palette.
	if (charIndex < (int)m_draftSlots.size())
	{
		for (std::string& slotValue : m_draftSlots[charIndex])
			if (NamesEqual(slotValue, palName))
				slotValue.clear();
	}

	g_interfaces.pPaletteManager->ReloadAllPalettes([this]() { RebuildGroupsFromDraft(); });
}

void PalettesConfigWindow::RequestRename(int charIndex, const std::string& palName)
{
	m_pendingRenameCharIndex = charIndex;
	m_pendingRenamePalName = palName;
	strncpy_s(m_renameBuf, sizeof(m_renameBuf), palName.c_str(), _TRUNCATE);
	m_renameError.clear();
	m_openRename = true;
}

void PalettesConfigWindow::RequestDelete(int charIndex, const std::string& palName)
{
	m_pendingDeleteCharIndex = charIndex;
	m_pendingDeletePalName = palName;
	m_openDeleteConfirm = true;
}

std::string PalettesConfigWindow::RenamePalette(int charIndex, const std::string& oldName, const std::string& requested)
{
	// The name as the user typed it, without the spaces around it.
	std::string newName = requested;
	while (!newName.empty() && (newName.back() == ' ' || newName.back() == '.'))
		newName.pop_back();
	while (!newName.empty() && newName.front() == ' ')
		newName.erase(newName.begin());

	if (newName.empty())
		return L("Enter a name.");
	if (newName == oldName)
		return "";
	if (NamesEqual(newName, "Default") || NamesEqual(newName, kRandomIniValue) || NamesEqual(newName, kRandomExcludeDefaultIniValue))
		return L("That name is not allowed.");
	if (newName.find_first_of("\\/:*?\"<>|") != std::string::npos)
		return L("The name has a character a file name cannot use.");

	// Another palette of this character already has the name (a case-only change of this one is fine).
	const auto& customPalettes = g_interfaces.pPaletteManager->GetCustomPalettesVector();
	if (charIndex < (int)customPalettes.size())
		for (const IMPL_data_t& pal : customPalettes[charIndex])
			if (NamesEqual(pal.palInfo.palName, newName) && !NamesEqual(pal.palInfo.palName, oldName))
				return L("A palette with that name already exists for this character.");

	const std::string folder = std::string("BBCF_IM\\Palettes\\") + getCharacterNameByIndexA(charIndex) + "\\";
	std::vector<std::string> files;
	CollectPaletteFilesRecursive(folder, oldName, files);
	if (files.empty())
		return L("Could not rename the palette's files.");

	// Each file keeps its folder, extension and companion suffix; only the name part changes.
	std::vector<std::pair<std::string, std::string>> moves;
	for (const std::string& path : files)
	{
		const size_t slash = path.rfind('\\');
		const std::string dir = path.substr(0, slash + 1);
		const std::string fileName = path.substr(slash + 1);
		const std::string target = dir + newName + fileName.substr(oldName.size());
		// A case-only rename is the same file on Windows; anything else must not exist yet.
		if (!NamesEqual(target, path) && GetFileAttributesA(target.c_str()) != INVALID_FILE_ATTRIBUTES)
			return L("A palette with that name already exists for this character.");
		moves.emplace_back(path, target);
	}

	for (size_t i = 0; i < moves.size(); ++i)
	{
		if (!MoveFileExA(moves[i].first.c_str(), moves[i].second.c_str(), 0))
		{
			g_imGuiLogger->Log("[error] Could not rename palette file '%s' to '%s' (error %lu)\n",
				moves[i].first.c_str(), moves[i].second.c_str(), GetLastError());
			// Put back the ones already moved, so the palette is never left half renamed.
			for (size_t j = i; j-- > 0;)
				MoveFileExA(moves[j].second.c_str(), moves[j].first.c_str(), 0);
			return L("Could not rename the palette's files.");
		}
	}

	// The .cfpl stores its own name too (shown in the editor and sent with shared palettes).
	for (const auto& move : moves)
	{
		const std::string fileName = move.second.substr(move.second.rfind('\\') + 1);
		if (!HasExtension(fileName, IMPL_FILE_EXTENSION) || !NamesEqual(fileName.substr(0, fileName.rfind('.')), newName))
			continue;
		FILE* file = nullptr;
		if (fopen_s(&file, move.second.c_str(), "r+b") != 0 || !file)
			continue;
		IMPL_header_t header{};
		if (fread(&header, sizeof(header), 1, file) == 1 && header.headerLen >= sizeof(IMPL_header_t))
		{
			char nameField[IMPL_PALNAME_LENGTH] = {};
			strncpy_s(nameField, sizeof(nameField), newName.c_str(), _TRUNCATE);
			// IMPL_data_t starts with IMPL_info_t, whose first field is the name.
			fseek(file, (long)header.headerLen, SEEK_SET);
			fwrite(nameField, sizeof(nameField), 1, file);
		}
		fclose(file);
	}

	// Its in-game color moves with it: in the saved palettes.ini now (the rename is already on disk,
	// so Cancel must not leave the slot pointing at a file that is gone) and in this window's draft.
	auto renameIn = [&](std::vector<std::vector<std::string>>& slots) {
		if (charIndex < (int)slots.size())
			for (std::string& value : slots[charIndex])
				if (NamesEqual(value, oldName))
					value = newName;
	};
	std::vector<std::vector<std::string>> saved = g_interfaces.pPaletteManager->GetPaletteSlots();
	renameIn(saved);
	if (!g_interfaces.pPaletteManager->SavePaletteSettingsFile(saved))
		g_imGuiLogger->Log("[error] Renamed palette '%s' but could not update palettes.ini\n", oldName.c_str());
	renameIn(m_draftSlots);

	g_imGuiLogger->Log("[system] Renamed palette '%s' to '%s' (%s, %zu file(s))\n", oldName.c_str(), newName.c_str(),
		getCharacterNameByIndexA(charIndex).c_str(), moves.size());
	g_interfaces.pPaletteManager->ReloadAllPalettes([this]() { RebuildGroupsFromDraft(); });
	return "";
}

void PalettesConfigWindow::DrawRenameModal()
{
	if (m_openRename)
	{
		ImGui::OpenPopup("###palettes_rename");
		m_openRename = false;
	}

	const float em = LabUi::Em();
	ImGui::SetNextWindowSize(ImVec2(400.0f * em, 0), ImGuiCond_Always);
	ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
	SolidPopup solid;
	if (!ImGui::BeginPopupModal("###palettes_rename", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize))
		return;

	const std::string about = getCharacterNameByIndexA(m_pendingRenameCharIndex) + " - " + m_pendingRenamePalName;
	DialogTitle(LabUi::Icon_Edit, LabUi::Accent(), L("Rename palette").c_str(), about.c_str());
	ImGui::Dummy(ImVec2(1.0f, 2.0f * em));
	ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Soft()), "%s", L("New name").c_str());
	if (ImGui::IsWindowAppearing())
		ImGui::SetKeyboardFocusHere();
	ImGui::SetNextItemWidth(-1.0f);
	const bool enter = ImGui::InputText("##palettes_rename_name", m_renameBuf, sizeof(m_renameBuf),
		ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackCharFilter, FilterPaletteNameChars);
	if (!m_renameError.empty())
	{
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Bad()));
		ImGui::TextWrapped("%s", m_renameError.c_str());
		ImGui::PopStyleColor();
	}
	ImGui::Dummy(ImVec2(1.0f, 4.0f * em));

	const std::string renameLabel = L("Rename");
	const float gap = 6.0f * em;
	RightAlign(ButtonWidth(Messages.Cancel()) + gap + ButtonWidth(renameLabel.c_str()));
	if (LabUi::Button(Messages.Cancel()) || ImGui::IsKeyPressed(ImGuiKey_Escape))
	{
		m_pendingRenamePalName.clear();
		ImGui::CloseCurrentPopup();
	}
	ImGui::SameLine(0.0f, gap);
	if (LabUi::Button(renameLabel.c_str(), true) || enter)
	{
		m_renameError = RenamePalette(m_pendingRenameCharIndex, m_pendingRenamePalName, m_renameBuf);
		if (m_renameError.empty())
		{
			m_pendingRenamePalName.clear();
			ImGui::CloseCurrentPopup();
		}
	}
	ImGui::EndPopup();
}

void PalettesConfigWindow::DrawDeleteConfirmModal()
{
	if (m_openDeleteConfirm)
	{
		ImGui::OpenPopup("###palettes_delete_confirm");
		m_openDeleteConfirm = false;
	}

	const float em = LabUi::Em();
	ImGui::SetNextWindowSize(ImVec2(400.0f * em, 0), ImGuiCond_Always);
	ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
	SolidPopup solid;
	if (!ImGui::BeginPopupModal("###palettes_delete_confirm", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize))
		return;

	DialogTitle(LabUi::Icon_Trash, LabUi::Bad(), Messages.Delete_palette());
	ImGui::Dummy(ImVec2(1.0f, 2.0f * em));
	ImGui::TextWrapped(Messages.Palette_delete_confirm(), m_pendingDeletePalName.c_str(),
		getCharacterNameByIndexA(m_pendingDeleteCharIndex).c_str());
	LabUi::Hint(Messages.Palette_delete_details());
	ImGui::Dummy(ImVec2(1.0f, 4.0f * em));

	const float gap = 6.0f * em;
	RightAlign(ButtonWidth(Messages.Cancel()) + gap + ButtonWidth(Messages.Delete()));
	if (LabUi::Button(Messages.Cancel()) || ImGui::IsKeyPressed(ImGuiKey_Escape))
	{
		m_pendingDeletePalName.clear();
		ImGui::CloseCurrentPopup();
	}
	ImGui::SameLine(0.0f, gap);
	if (DangerButton(Messages.Delete()))
	{
		DeletePalette(m_pendingDeleteCharIndex, m_pendingDeletePalName);
		m_pendingDeletePalName.clear();
		ImGui::CloseCurrentPopup();
	}

	ImGui::EndPopup();
}

void PalettesConfigWindow::ConsumeFinishedFileDialog()
{
	NativeFileDialog::Result result;
	if (!NativeFileDialog::Consume(kFileDialogOwner, &result) || !result.accepted)
		return;

	const std::string path = result.path;

	if (result.contextId == kFileDialogExportPalette)
	{
		bool written = false;
		std::string error;

		if (g_pendingExportPaletteBytes.size() == sizeof(IMPL_t))
		{
			if (HasExtension(FileNameFromPath(path), kPngFileExtension))
			{
				// A PNG palette only holds the character colors, so the effect files are
				// dropped; .cfpl stays the lossless format.
				const IMPL_t* paletteFile = (const IMPL_t*)g_pendingExportPaletteBytes.data();
				const IMPL_data_t& palData = paletteFile->palData;
				const int charIndex = paletteFile->header.charIndex;

				// Paint the palette onto the character's reference sheet: recolouring a
				// picture of the character beats recolouring 256 numbered squares. Falls
				// back to a plain swatch grid if the sheet is somehow unavailable, so an
				// export always produces something importable.
				written = PaletteSheet::Write(charIndex, palData, path, error);
				if (!written)
				{
					g_imGuiLogger->Log("[system] No reference sheet for this character (%s); exporting a swatch grid instead.\n",
						error.c_str());
					error.clear();
					written = PngPalette::WritePaletteFile(path, palData.file0, error, charIndex, &palData);
				}
			}
			else
			{
				written = utils_WriteFile(path.c_str(), g_pendingExportPaletteBytes.data(), sizeof(IMPL_t), true);
			}
		}

		if (written)
		{
			ReportPaletteOutcome(("[system] Exported palette '" + g_pendingExportPalName + "' to '" + path + "'\n").c_str(),
				"Exported " + g_pendingExportPalName + " to " + FileNameFromPath(path));
		}
		else
		{
			const std::string why = error.empty() ? std::string("unable to write the file") : error;
			ReportPaletteOutcome(("[error] Failed to export palette '" + g_pendingExportPalName + "' to '" + path + "' : " + why + "\n").c_str(),
				"Could not export " + g_pendingExportPalName + ": " + why);
		}
		return;
	}

	if (result.contextId != kFileDialogImportPalette || result.paths.empty())
		return;

	for (const std::string& picked : result.paths)
	{
		if (picked.empty())
			continue;
		ImportPickedFile(picked);
	}
}

int PalettesConfigWindow::ImportFilesQuietly(const std::vector<std::pair<std::string, int>>& files, std::vector<std::string>* failures)
{
	if (!g_interfaces.pPaletteManager)
		return 0;
	g_quietImport = true;
	g_quietFailures = failures;
	int imported = 0;
	for (const auto& f : files)
	{
		if (isCharacterIndexOutOfBound(f.second))
		{
			if (failures)
				failures->push_back(FileNameFromPath(f.first) + ": no character");
			continue;
		}
		if (ImportPaletteFile(f.first, f.second))
			++imported;
	}
	g_quietImport = false;
	g_quietFailures = nullptr;
	if (imported > 0)
		g_interfaces.pPaletteManager->ReloadAllPalettes([this]() { RebuildGroupsFromDraft(); });
	return imported;
}

// One picked file. Split out of the dialog handler so the handler can simply run it over
// every file the user selected.
void PalettesConfigWindow::ImportPickedFile(const std::string& path)
{
	const std::string fileName = FileNameFromPath(path);

	if (HasExtension(fileName, IMPL_FILE_EXTENSION))
	{
		// .cfpl headers carry the character index, so no character prompt is needed.
		IMPL_t fileContents;
		if (!utils_ReadFile(path.c_str(), &fileContents, sizeof(fileContents), true))
		{
			ReportPaletteOutcome(("[error] Unable to open '" + fileName + "' : " + strerror(errno) + "\n").c_str(),
				"Could not open " + fileName);
			return;
		}

		if (strncmp(fileContents.header.fileSig, IMPL_FILESIG, sizeof(fileContents.header.fileSig)) != 0 ||
			fileContents.header.dataLen != sizeof(IMPL_data_t))
		{
			ReportPaletteOutcome(("[error] '" + fileName + "' unrecognized palette file format!\n").c_str(),
				fileName + " is not a palette file this build recognises");
			return;
		}

		if (isCharacterIndexOutOfBound(fileContents.header.charIndex))
		{
			ReportPaletteOutcome(("[error] '" + fileName + "' has an invalid character index in the header\n").c_str(),
				fileName + " names a character this build does not know");
			return;
		}

		ImportPaletteFile(path, fileContents.header.charIndex);
	}
	else if (HasExtension(fileName, LEGACY_HPL_FILE_EXTENSION) ||
		HasExtension(fileName, kPngFileExtension))
	{
		// Legacy .hpl files and PNG palettes carry no character info: ask the user.
		// A PNG we exported ourselves names its character, so a round trip needs no prompt
		// at all. Anything else - a PNG from another tool, or one an editor stripped the
		// marker from, or a legacy .hpl - still has to be asked about.
		if (HasExtension(fileName, kPngFileExtension))
		{
			PngPalette::Imported probe;
			std::string probeError;
			if (PngPalette::ReadPaletteFileEx(path, probe, probeError) &&
				probe.charIndex >= 0 && !isCharacterIndexOutOfBound(probe.charIndex))
			{
				ImportPaletteFile(path, probe.charIndex);
				return;
			}
			if (!probeError.empty())
			{
				ReportPaletteOutcome(("[error] Unable to import '" + fileName + "' : " + probeError + "\n").c_str(),
					"Could not import " + fileName + ": " + probeError);
				return;
			}
		}

		// No character on the file, so the import is finished in the character-select
		// popup. Say so: if that popup ever fails to appear, the user still sees that the
		// file arrived rather than nothing at all.
		m_pendingImportPaths.push_back(path);
		m_openImportCharSelect = true;
		if (g_notificationBar)
			g_notificationBar->AddNotification(("Pick a character for " + fileName).c_str());
	}
	else
	{
		ReportPaletteOutcome(("[error] Unable to import '" + fileName + "' : not a " + IMPL_FILE_EXTENSION +
				", " + LEGACY_HPL_FILE_EXTENSION + " or " + kPngFileExtension + " file\n").c_str(),
			fileName + " is not a palette file (.cfpl, .hpl or .png)");
	}
}

void PalettesConfigWindow::DrawImportCharSelectModal()
{
	if (m_openImportCharSelect)
	{
		if (m_pendingImportPaths.empty())
		{
			m_openImportCharSelect = false;
			return;
		}
		m_pendingImportCharIndex = 0;
		ImGui::OpenPopup("###palettes_import_charselect");
		m_openImportCharSelect = false;
	}

	if (m_pendingImportPaths.empty())
		return;

	const float em = LabUi::Em();
	ImGui::SetNextWindowSize(ImVec2(400.0f * em, 0), ImGuiCond_Always);
	ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
	SolidPopup solid;
	if (!ImGui::BeginPopupModal("###palettes_import_charselect", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize))
		return;

	// Only when there is a queue behind this one: on a single import the line would be
	// noise, and on a batch it is the difference between "did it take the rest?" and
	// knowing exactly how many answers are still coming.
	const std::string more = m_pendingImportPaths.size() > 1
		? FormatText(L("%d more file(s) to go after this one.").c_str(), (int)m_pendingImportPaths.size() - 1)
		: std::string();
	DialogTitle(LabUi::Icon_Import, LabUi::Accent(), Messages.Import_palette_title(), more.c_str());
	ImGui::Dummy(ImVec2(1.0f, 2.0f * em));
	ImGui::TextWrapped(Messages.Palette_import_legacy_prompt(),
		FileNameFromPath(m_pendingImportPaths.front()).c_str());
	ImGui::Dummy(ImVec2(1.0f, 2.0f * em));
	ImGui::AlignTextToFramePadding();
	ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Soft()), "%s", Messages.Import_it_for());
	ImGui::SameLine(0.0f, 8.0f * em);

	ImGui::PushItemWidth(-1);
	if (ImGui::BeginCombo("##import_char", getCharacterNameByIndexA(m_pendingImportCharIndex).c_str(), ImGuiComboFlags_HeightLarge))
	{
		for (int i = 0; i < getCharactersCount(); i++)
		{
			if (ImGui::Selectable(getCharacterNameByIndexA(i).c_str(), i == m_pendingImportCharIndex))
				m_pendingImportCharIndex = i;
		}
		ImGui::EndCombo();
	}
	ImGui::PopItemWidth();

	ImGui::Dummy(ImVec2(1.0f, 4.0f * em));

	const float gap = 6.0f * em;
	RightAlign(ButtonWidth(Messages.Cancel()) + gap + ButtonWidth(Messages.Import()));
	// Cancel drops the whole batch rather than only this file: someone who opened the
	// picker by mistake wants out, not to press Cancel once per file.
	if (LabUi::Button(Messages.Cancel()))
	{
		m_pendingImportPaths.clear();
		ImGui::CloseCurrentPopup();
	}

	ImGui::SameLine(0.0f, gap);

	if (LabUi::Button(Messages.Import(), true))
	{
		ImportPaletteFile(m_pendingImportPaths.front(), m_pendingImportCharIndex);
		m_pendingImportPaths.erase(m_pendingImportPaths.begin());
		ImGui::CloseCurrentPopup();
		// Straight on to the next one that still needs an answer.
		if (!m_pendingImportPaths.empty())
		{
			m_openImportCharSelect = true;
		}
	}

	ImGui::EndPopup();
}

void PalettesConfigWindow::DrawImportButton()
{
	// The search on the left, what you can add on the right: New palette (the main thing),
	// Import, and the block list.
	const float em = LabUi::Em();
	const std::string newLabel = L("New palette");
	const std::string importLabel = L("Import");
	const size_t blockedCount = PaletteBlockList::Palettes().size() + PaletteBlockList::Users().size();
	const std::string blockedLabel = blockedCount
		? FormatText(L("Blocked (%d)").c_str(), (int)blockedCount)
		: L("Blocked");
	const float gap = 6.0f * em;
	const float buttonsW = IconTextButtonWidth(newLabel.c_str()) + IconTextButtonWidth(importLabel.c_str()) +
		IconTextButtonWidth(blockedLabel.c_str()) + gap * 2.0f;

	ImGui::SetNextItemWidth((std::max)(160.0f * em, ImGui::GetContentRegionAvail().x - buttonsW - 12.0f * em));
	if (ImGui::InputTextWithHint("##palettes_filter", Messages.Palettes_search_hint(), m_filter.InputBuf, IM_ARRAYSIZE(m_filter.InputBuf)))
		m_filter.Build();
	LabUi::SameLineRight(buttonsW);

	// Starts on whichever character's grid is showing, since that is usually the one
	// you want another palette for.
	if (LabUi::IconTextButton("##palettes_new", LabUi::Icon_Plus, newLabel.c_str(), true))
	{
		const int charIndex = (m_selectedGroup >= 0 && m_selectedGroup < (int)m_groups.size())
			? m_groups[m_selectedGroup].charIndex : 0;
		m_editor.OpenNew(charIndex);
	}
	LabUi::ItemTip(L("Make a palette from scratch, starting from one of the game's colors.").c_str());
	ImGui::SameLine(0.0f, gap);

	const bool dialogBusy = NativeFileDialog::IsOpen();
	if (LabUi::IconTextButton("##palettes_import", LabUi::Icon_Import, importLabel.c_str(), false, dialogBusy))
	{
		NativeFileDialog::Request request;
		request.title = L("Import palette");
		request.filters.push_back({ L("BBCF palettes") + " (*.cfpl;*.hpl;*.png)", "*.cfpl;*.hpl;*.png" });
		request.contextId = kFileDialogImportPalette;
		// Palettes arrive in folders, not one at a time.
		request.allowMultiple = true;
		NativeFileDialog::Open(kFileDialogOwner, request);
	}
	LabUi::ItemTip(Messages.Palette_import_help());
	ImGui::SameLine(0.0f, gap);

	if (LabUi::IconTextButton("##palettes_blocked_button", LabUi::Icon_Block, blockedLabel.c_str()))
		m_openBlocked = true;
	LabUi::ItemTip(L("Palettes and players whose custom palettes you never want to see online. Block them from a match's palette section; unblock them here.").c_str());
}

// Export is reachable from the detail panel; kept separate so the panel stays readable.
void PalettesConfigWindow::ExportPalette(const CharacterGroup& group, const PaletteRow& row, bool asPng)
{
	if (NativeFileDialog::IsOpen())
		return;

	const auto& customPalettes = g_interfaces.pPaletteManager->GetCustomPalettesVector();

	IMPL_t paletteFile{};
	paletteFile.header.headerLen = sizeof(IMPL_header_t);
	paletteFile.header.dataLen = sizeof(IMPL_data_t);
	paletteFile.header.charIndex = (short)group.charIndex;
	paletteFile.palData = customPalettes[group.charIndex][row.palIndex];

	g_pendingExportPaletteBytes.resize(sizeof(IMPL_t));
	std::memcpy(g_pendingExportPaletteBytes.data(), &paletteFile, sizeof(IMPL_t));
	g_pendingExportPalName = row.name;

	NativeFileDialog::Request request;
	request.save = true;
	request.title = L("Export palette");
	// One button per format, so the format is chosen before the dialog rather than by
	// remembering to change the extension inside it.
	if (asPng)
	{
		request.filters.push_back({ L("PNG palette") + " (*.png)", "*.png" });
		request.defaultExtension = "png";
		request.initialPath = row.name + ".png";
	}
	else
	{
		request.filters.push_back({ L("BBCF palette") + " (*.cfpl)", "*.cfpl" });
		request.defaultExtension = "cfpl";
		request.initialPath = row.name + IMPL_FILE_EXTENSION;
	}
	request.contextId = kFileDialogExportPalette;
	NativeFileDialog::Open(kFileDialogOwner, request);
}

void PalettesConfigWindow::DrawSlotCombo(CharacterGroup& group, PaletteRow& row, float width)
{
	std::vector<std::string>& charSlots = m_draftSlots[group.charIndex];

	char preview[64];
	if (row.assignedSlot > 0)
		snprintf(preview, sizeof(preview), Messages.Color_d(), row.assignedSlot);
	else
		snprintf(preview, sizeof(preview), "%s", Messages.Not_assigned());

	if (row.assignedSlot > 0)
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Good()));

	ImGui::PushItemWidth(width);
	const bool comboOpen = ImGui::BeginCombo("##slot", preview);
	if (row.assignedSlot > 0)
		ImGui::PopStyleColor();

	if (comboOpen)
	{
		if (ImGui::Selectable(Messages.Not_assigned(), row.assignedSlot == 0))
			AssignSlot(group, row, 0);

		for (int slot = 1; slot <= SlotCount() && slot <= (int)charSlots.size(); slot++)
		{
			// The mod's extra colours (PaletteSlots): the game has no palette for most of them,
			// so they look like colour 1 until something is assigned here.
			if (slot == PaletteSlots::kVanillaCount + 1)
			{
				ImGui::SeparatorText(L("Extra colours (mod)").c_str());
				if (ImGui::IsItemHovered())
					ImGui::SetTooltip("%s", L("Colours past the game's 24, from the Colour slots per character setting. Online and in replays the game plays them as colour 1; mod users still see the palette you put here.").c_str());
			}

			const std::string& occupant = charSlots[slot - 1];
			char label[128];
			if (!occupant.empty() && !NamesEqual(occupant, row.name))
				snprintf(label, sizeof(label), Messages.Color_used_by(),
					slot, DisplayNameForSlotValue(occupant).c_str());
			else
				snprintf(label, sizeof(label), Messages.Color_d(), slot);

			if (ImGui::Selectable(label, row.assignedSlot == slot))
				AssignSlot(group, row, slot);
		}
		ImGui::EndCombo();
	}
	ImGui::PopItemWidth();
}

// One character: a header, the Random entries as plain rows (they have no sprite to
// show, so a grid cell would be a lie), then the palettes themselves as a grid.
void PalettesConfigWindow::DrawSection(int groupIndex)
{
	CharacterGroup& group = m_groups[groupIndex];
	const auto& customPalettes = g_interfaces.pPaletteManager->GetCustomPalettesVector();
	const float em = LabUi::Em();

	// Collect what passes the filter first, so a character with nothing matching is
	// skipped entirely rather than leaving an empty heading behind.
	std::vector<int> specials;
	std::vector<int> palettes;
	for (int i = 0; i < (int)group.rows.size(); i++)
	{
		const PaletteRow& row = group.rows[i];
		const std::string displayName = row.isSpecial ? DisplayNameForSlotValue(row.name) : row.name;
		if (!m_filter.PassFilter(displayName.c_str()) && !m_filter.PassFilter(group.charName.c_str()))
			continue;
		(row.isSpecial ? specials : palettes).push_back(i);
	}
	if (specials.empty() && palettes.empty())
		return;

	ImGui::PushID(groupIndex);

	int assignedCount = 0;
	for (const PaletteRow& row : group.rows)
		if (row.assignedSlot > 0)
			++assignedCount;

	// "Ragna   3 palettes, 1 assigned"
	const std::string count = (palettes.size() == 1 ? L("1 palette") : FormatText(L("%d palettes").c_str(), (int)palettes.size())) +
		(assignedCount > 0 ? ", " + FormatText(L("%d assigned").c_str(), assignedCount) : std::string());
	char headerId[32];
	snprintf(headerId, sizeof(headerId), "##palsec_%d", group.charIndex);

	if (SectionHeader(headerId, group.charName.c_str(), count.c_str()))
	{
		// Random and Random_Exclude_Default are controls, not palettes: there is nothing to
		// preview and nothing to export or delete, so they are a row with a combo box and
		// are deliberately not selectable.
		const float labelW = 190.0f * em;
		for (int index : specials)
		{
			PaletteRow& row = group.rows[index];
			ImGui::PushID(index);

			ImGui::AlignTextToFramePadding();
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Soft()), "%s", DisplayNameForSlotValue(row.name).c_str());
			LabUi::ItemTip(NamesEqual(row.name, kRandomIniValue)
				? Messages.Palette_random_tooltip()
				: Messages.Palette_random_exclude_tooltip());

			ImGui::SameLine(labelW);
			DrawSlotCombo(group, row, (std::min)(260.0f * em, ImGui::GetContentRegionAvail().x));

			ImGui::PopID();
		}

		if (!specials.empty() && !palettes.empty())
			ImGui::Dummy(ImVec2(1.0f, 2.0f * em));

		DrawPaletteCells(groupIndex, palettes, customPalettes);

		// Entries typed into palettes.ini by hand - comma lists, missing files, names that
		// match no palette - have no cell to appear in. Keep them visible under their own
		// character so saving does not quietly discard them.
		std::vector<std::string>& charSlots = m_draftSlots[group.charIndex];
		for (int slot = 1; slot <= SlotCount(); slot++)
		{
			const std::string& value = charSlots[slot - 1];
			if (value.empty())
				continue;

			bool matchesRow = false;
			for (const PaletteRow& existing : group.rows)
				if (NamesEqual(value, existing.name) && existing.assignedSlot == slot)
				{
					matchesRow = true;
					break;
				}

			if (!matchesRow)
			{
				char line[256];
				snprintf(line, sizeof(line), Messages.Palette_manual_entry(), slot, value.c_str());
				LabUi::Hint(line);
			}
		}
	}

	ImGui::PopID();
	ImGui::Dummy(ImVec2(1.0f, 6.0f * em));
}

void PalettesConfigWindow::DrawPaletteCells(int groupIndex, const std::vector<int>& rowIndices,
	const std::vector<std::vector<IMPL_data_t>>& customPalettes)
{
	CharacterGroup& group = m_groups[groupIndex];
	const float em = LabUi::Em();

	// Tiles like the stage picker's: a rounded panel, the sprite, the name under it, the accent
	// on the selected one. The cells widen to fill the row rather than leaving a ragged strip.
	const float minCellWidth = 112.0f * em;
	const float spriteHeight = 132.0f * em;
	const float pad = 4.0f * em;
	// Two lines of name under the sprite, so a longer one wraps instead of vanishing.
	const float labelHeight = ImGui::GetTextLineHeight() * 2.0f + 2.0f * em;
	const float spacing = 6.0f * em;
	const float available = ImGui::GetContentRegionAvail().x;
	int columns = (int)((available + spacing) / (minCellWidth + spacing));
	if (columns < 1)
		columns = 1;
	const float cellWidth = (std::max)(minCellWidth, (available - spacing * (columns - 1)) / columns);

	int drawn = 0;
	for (int index : rowIndices)
	{
		PaletteRow& row = group.rows[index];

		if (drawn % columns != 0)
			ImGui::SameLine(0.0f, spacing);
		drawn++;

		ImGui::PushID(index);
		ImGui::BeginGroup();

		const bool selected = (groupIndex == m_selectedGroup && index == m_selectedRow);
		const ImVec2 cursor = ImGui::GetCursorScreenPos();
		const ImVec2 cellSize(cellWidth, pad + spriteHeight + labelHeight + pad);

		if (ImGui::InvisibleButton("##cell", cellSize))
		{
			m_selectedGroup = groupIndex;
			m_selectedRow = index;
		}
		const bool hovered = ImGui::IsItemHovered();
		// Double-click: straight into the editor, the most common thing to want from a palette.
		if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
			m_editor.OpenExisting(group.charIndex, customPalettes[group.charIndex][row.palIndex]);
		// Right-click: the detail panel's actions, on the palette under the mouse (it becomes the
		// selected one). Rename and Delete only queue their dialog - the list must not change mid-loop.
		if (ImGui::BeginPopupContextItem("##cell_menu"))
		{
			m_selectedGroup = groupIndex;
			m_selectedRow = index;
			ImGui::TextDisabled("%s", row.name.c_str());
			ImGui::Separator();
			if (ImGui::MenuItem(L("Edit palette").c_str()))
				m_editor.OpenExisting(group.charIndex, customPalettes[group.charIndex][row.palIndex]);
			if (ImGui::MenuItem(L("Rename...").c_str()))
				RequestRename(group.charIndex, row.name);
			if (ImGui::MenuItem(Messages.Palette_export_cfpl()))
				ExportPalette(group, row, false);
			if (ImGui::MenuItem(Messages.Palette_export_png()))
				ExportPalette(group, row, true);
			ImGui::Separator();
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Bad()));
			if (ImGui::MenuItem(Messages.Delete()))
				RequestDelete(group.charIndex, row.name);
			ImGui::PopStyleColor();
			ImGui::EndPopup();
		}

		// A character can easily have several hundred palettes and every group starts
		// expanded, so drawing every cell would ask PaletteThumbnails for a texture per
		// palette per frame - thousands of them, when the cache is sized for a screenful.
		// Cells scrolled out of view are clipped by ImGui anyway; skipping their contents
		// keeps the per-frame texture count down to what is actually on screen. The
		// InvisibleButton above still runs, so layout, scroll extent and clicks are
		// unchanged.
		const bool visible = ImGui::IsRectVisible(
			cursor, ImVec2(cursor.x + cellSize.x, cursor.y + cellSize.y));
		if (!visible)
		{
			ImGui::EndGroup();
			ImGui::PopID();
			continue;
		}

		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ImVec2 cellMax(cursor.x + cellSize.x, cursor.y + cellSize.y);
		draw->AddRectFilled(cursor, cellMax,
			selected ? LabUi::Accent(0.30f) : hovered ? LabUi::RowHover() : LabUi::Row(), 6.0f * em);
		if (selected)
			draw->AddRect(cursor, cellMax, LabUi::Accent(), 6.0f * em, 0, 1.5f * em);

		const ImVec2 spriteMin(cursor.x + pad, cursor.y + pad);
		const float spriteWidth = cellWidth - pad * 2.0f;
		int texWidth = 0, texHeight = 0;
		const ImTextureID texture = PaletteThumbnails::Get(group.charIndex, row.name,
			customPalettes[group.charIndex][row.palIndex].file0, &texWidth, &texHeight);

		if (texture && texWidth > 0 && texHeight > 0)
		{
			const float scale = (std::min)(spriteWidth / texWidth, spriteHeight / texHeight);
			const float drawW = texWidth * scale;
			const float drawH = texHeight * scale;
			const ImVec2 topLeft(spriteMin.x + (spriteWidth - drawW) * 0.5f,
				spriteMin.y + (spriteHeight - drawH));
			draw->AddImage(ImTextureRef(texture), topLeft,
				ImVec2(topLeft.x + drawW, topLeft.y + drawH));
			Seasonal::HatOnSprite(draw, group.charIndex, topLeft, ImVec2(topLeft.x + drawW, topLeft.y + drawH));
		}
		else
		{
			// No sprite in this build, or the texture could not be made: show the colours
			// themselves rather than an empty cell.
			const float swatchHeight = spriteHeight / 8.0f;
			for (int i = 0; i < 8; i++)
			{
				const unsigned char* bytes =
					(const unsigned char*)customPalettes[group.charIndex][row.palIndex].file0
					+ (1 + i * 12) * 4;
				draw->AddRectFilled(ImVec2(spriteMin.x + 16.0f * em, spriteMin.y + i * swatchHeight),
					ImVec2(spriteMin.x + spriteWidth - 16.0f * em, spriteMin.y + (i + 1) * swatchHeight),
					IM_COL32(bytes[2], bytes[1], bytes[0], 255));
			}
		}

		// Assignment badge. Spelled out rather than a bare number, which reads as an
		// index into something rather than as the in-game colour it actually is.
		if (row.assignedSlot > 0)
		{
			char badge[32];
			snprintf(badge, sizeof(badge), Messages.Color_d(), row.assignedSlot);
			if (ImGui::CalcTextSize(badge).x > cellWidth - 20.0f * em)
				snprintf(badge, sizeof(badge), "%d", row.assignedSlot);
			PillTopRight(draw, ImVec2(cellMax.x - 5.0f * em, cursor.y + 5.0f * em), badge, LabUi::Good());
		}

		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(selected || hovered ? LabUi::Text() : LabUi::Soft()));
		DrawCellLabel(row.name, ImVec2(cursor.x, cursor.y + pad), cellWidth, spriteHeight + 2.0f * em, labelHeight);
		ImGui::PopStyleColor();

		ImGui::EndGroup();

		if (hovered)
			LabUi::ItemTip((row.name + "\n" + L("Double-click to edit it, right-click for more.")).c_str());

		ImGui::PopID();
	}
}

// Centred, wrapped to at most two lines, with the second line ellipsised. A name too long
// for the cell is common, and clipping it mid-word leaves something unreadable.
void PalettesConfigWindow::DrawCellLabel(const std::string& name, const ImVec2& cursor,
	float cellWidth, float spriteHeight, float labelHeight)
{
	ImDrawList* draw = ImGui::GetWindowDrawList();
	const float maxWidth = cellWidth - 4.0f;
	const float lineHeight = ImGui::GetTextLineHeight();
	const ImU32 colour = ImGui::GetColorU32(ImGuiCol_Text);

	// How much of the name fits on one line.
	const char* begin = name.c_str();
	const char* end = begin + name.size();
	const char* firstEnd = ImGui::GetFont()->CalcWordWrapPosition(
		ImGui::GetFontSize(), begin, end, maxWidth);
	if (firstEnd == begin)
		firstEnd = end; // a single word wider than the cell: let the clip handle it

	auto drawCentred = [&](const char* from, const char* to, float y)
	{
		const ImVec2 size = ImGui::CalcTextSize(from, to);
		const float x = cursor.x + (cellWidth - size.x) * 0.5f;
		draw->AddText(NULL, 0.0f, ImVec2(x, y), colour, from, to);
	};

	const float firstY = cursor.y + spriteHeight + 1.0f;
	if (firstEnd >= end)
	{
		drawCentred(begin, end, firstY);
		return;
	}

	// Second line, ellipsised if the rest still does not fit.
	const char* secondBegin = firstEnd;
	while (secondBegin < end && *secondBegin == ' ')
		secondBegin++;

	const char* secondEnd = ImGui::GetFont()->CalcWordWrapPosition(
		ImGui::GetFontSize(), secondBegin, end, maxWidth);

	draw->PushClipRect(ImVec2(cursor.x, firstY),
		ImVec2(cursor.x + cellWidth, firstY + labelHeight), true);
	drawCentred(begin, firstEnd, firstY);

	if (secondEnd >= end)
	{
		drawCentred(secondBegin, end, firstY + lineHeight);
	}
	else
	{
		std::string tail(secondBegin, secondEnd);
		while (!tail.empty() &&
			ImGui::CalcTextSize((tail + "...").c_str()).x > maxWidth)
		{
			tail.erase(tail.size() - 1);
		}
		tail += "...";
		const ImVec2 size = ImGui::CalcTextSize(tail.c_str());
		draw->AddText(ImVec2(cursor.x + (cellWidth - size.x) * 0.5f, firstY + lineHeight),
			colour, tail.c_str());
	}
	draw->PopClipRect();
}

void PalettesConfigWindow::DrawDetailPanel()
{
	const float em = LabUi::Em();
	if (m_selectedGroup < 0 || m_selectedGroup >= (int)m_groups.size() ||
		m_selectedRow < 0 || m_selectedRow >= (int)m_groups[m_selectedGroup].rows.size() ||
		m_groups[m_selectedGroup].rows[m_selectedRow].isSpecial)
	{
		// Nothing picked yet: say so in the middle of the panel, not in a corner. (Specials are
		// drawn as controls in the grid and are not selectable, so they never land here.)
		const ImVec2 avail = ImGui::GetContentRegionAvail();
		const float iconSide = 40.0f * em;
		const char* hint = Messages.Palette_select_hint();
		const float textW = (std::min)(avail.x - 20.0f * em, 260.0f * em);
		const ImVec2 textSize = ImGui::CalcTextSize(hint, nullptr, false, textW);
		const ImVec2 origin = ImGui::GetCursorScreenPos();
		const float top = origin.y + (std::max)(0.0f, (avail.y - iconSide - 10.0f * em - textSize.y) * 0.45f);
		ImDrawList* draw = ImGui::GetWindowDrawList();
		LabUi::DrawIcon(draw, LabUi::Icon_Grid, ImVec2(origin.x + avail.x * 0.5f, top + iconSide * 0.5f), iconSide * 0.7f, LabUi::Faint());
		draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(),
			ImVec2(origin.x + (avail.x - textSize.x) * 0.5f, top + iconSide + 10.0f * em), LabUi::Faint(), hint, nullptr, textW);
		return;
	}

	CharacterGroup& group = m_groups[m_selectedGroup];
	PaletteRow& row = group.rows[m_selectedRow];

	// Character, then palette, then what it is bound to - most general to most specific.
	ImGui::TextDisabled("%s", group.charName.c_str());
	LabUi::PushFontPx(ImGui::GetFontSize() * 1.2f);
	ImGui::TextWrapped("%s", row.name.c_str());
	ImGui::PopFont();

	// What the palette file says about itself.
	const auto& customPalettes = g_interfaces.pPaletteManager->GetCustomPalettesVector();
	const IMPL_info_t& info = customPalettes[group.charIndex][row.palIndex].palInfo;
	if (info.creator[0])
		ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Soft()), "%s %s", L("by").c_str(), info.creator);
	if (info.desc[0])
	{
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Soft()));
		ImGui::TextWrapped("%s", info.desc);
		ImGui::PopStyleColor();
	}
	ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(info.hasBloom ? LabUi::Gold() : LabUi::Faint()), "%s",
		info.hasBloom ? L("Bloom effect: on").c_str() : L("Bloom effect: off").c_str());

	ImGui::Dummy(ImVec2(1.0f, 2.0f * em));
	ImGui::AlignTextToFramePadding();
	ImGui::TextUnformatted(Messages.Palette_ingame_color());
	ImGui::SameLine(0.0f, 8.0f * em);
	DrawSlotCombo(group, row);
	LabUi::ItemTip(Messages.Palette_assignments_hint());

	const char* paletteData = customPalettes[group.charIndex][row.palIndex].file0;

	// The same sheet the PNG export produces, so what you see here is what you get.
	ImGui::Dummy(ImVec2(1.0f, 2.0f * em));
	int sheetWidth = 0, sheetHeight = 0;
	const ImTextureID sheet = PaletteThumbnails::GetSheet(group.charIndex, row.name,
		paletteData, &sheetWidth, &sheetHeight);

	// Everything below the sheet is pinned to the bottom, so the buttons do not move
	// around as the panel is resized.
	const float buttonHeight = ImGui::GetFrameHeight();
	const float rowGap = ImGui::GetStyle().ItemSpacing.y;
	const float reserved = buttonHeight * 5.0f + rowGap * 5.0f + 6.0f * em;
	const float sheetArea = (std::max)(60.0f * em, ImGui::GetContentRegionAvail().y - reserved);

	// On a darker field of its own, like the editor's canvas.
	ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(LabUi::Field(0.6f)));
	ImGui::BeginChild("##sheet", ImVec2(0, sheetArea), ImGuiChildFlags_AlwaysUseWindowPadding,
		ImGuiWindowFlags_HorizontalScrollbar);
	ImGui::PopStyleColor();
	if (sheet && sheetWidth > 0 && sheetHeight > 0)
	{
		const float width = ImGui::GetContentRegionAvail().x;
		const float scale = width / sheetWidth;
		ImGui::Image(ImTextureRef(sheet), ImVec2(width, sheetHeight * scale));
	}
	else
	{
		LabUi::Hint(Messages.Palette_no_preview());
	}
	ImGui::EndChild();
	ImGui::Dummy(ImVec2(1.0f, 2.0f * em));

	if (WideButton("##detail_edit", LabUi::Icon_Edit, L("Edit palette").c_str(), 1,
			L("Open this palette in the editor. Click on the character to pick the color to change.").c_str()))
		m_editor.OpenExisting(group.charIndex, customPalettes[group.charIndex][row.palIndex]);

	if (WideButton("##detail_rename", LabUi::Icon_List, L("Rename...").c_str(), 0,
			L("Rename this palette. Its files, the name stored inside it and its in-game color move together.").c_str()))
		RequestRename(group.charIndex, row.name);

	if (WideButton("##detail_export_cfpl", LabUi::Icon_Export, Messages.Palette_export_cfpl(), 0, Messages.Palette_export_tooltip()))
		ExportPalette(group, row, false);

	if (WideButton("##detail_export_png", LabUi::Icon_Export, Messages.Palette_export_png(), 0, Messages.Palette_export_png_tooltip()))
		ExportPalette(group, row, true);

	if (WideButton("##detail_delete", LabUi::Icon_Trash, Messages.Delete(), 2, Messages.Palette_delete_tooltip()))
		RequestDelete(group.charIndex, row.name);
}

void PalettesConfigWindow::DrawModal()
{
	// The mod's current look (2026-12-16): a title line, a toolbar, the grid as tiles under
	// character headings, the selected palette on a card at the right.
	LabUi::Scope look;
	const float em = LabUi::Em();
	const ImVec2 display = ImGui::GetIO().DisplaySize;
	// Big, and resizable: the grid wants room, and how much is a matter of how many palettes
	// someone has. FirstUseEver so a resize sticks for the session.
	ImGui::SetNextWindowSize(ImVec2((std::min)(1280.0f * em, display.x * 0.92f), (std::min)(1000.0f * em, display.y * 0.9f)), ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowSizeConstraints(ImVec2(700.0f * em, 480.0f * em), ImVec2(FLT_MAX, FLT_MAX));

	// Not drawn last frame while it was open: the overlay was hidden. Reopen it without
	// BuildRows, so the unsaved assignments and an open palette editor are still there.
	const int frame = ImGui::GetFrameCount();
	if (m_modalOpenLastDraw && m_modalLastDrawFrame != frame - 1 && !ImGui::IsPopupOpen("###palettes_modal"))
		ImGui::OpenPopup("###palettes_modal");
	m_modalLastDrawFrame = frame;

	const std::string modalTitle = std::string(Messages.Palettes()) + "###palettes_modal";
	ImVec4 bg = ImGui::GetStyleColorVec4(ImGuiCol_PopupBg);
	bg.w = (std::max)(bg.w, 0.97f);
	ImGui::PushStyleColor(ImGuiCol_PopupBg, bg);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * em, 12.0f * em));
	m_modalOpenLastDraw = ImGui::BeginPopupModal(modalTitle.c_str(), nullptr, ImGuiWindowFlags_NoTitleBar);
	ImGui::PopStyleVar();
	ImGui::PopStyleColor();
	if (!m_modalOpenLastDraw)
		return;

	if (!g_interfaces.pPaletteManager)
	{
		DialogTitle(LabUi::Icon_Grid, LabUi::Accent(), Messages.Palettes());
		LabUi::Hint(Messages.Palettes_not_loaded());
		if (LabUi::Button(Messages.Close()))
			ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
		return;
	}
	Seasonal::WindowBack();   // no-ops unless a seasonal look is on

	ConsumeFinishedFileDialog();

	// Title: what this is, and what assigning does. The x is Cancel.
	if (DialogTitle(LabUi::Icon_Grid, LabUi::Accent(), Messages.Palettes(), Messages.Palette_assignments_hint(),
			"##palettes_close", L("Close without saving").c_str()))
		ImGui::CloseCurrentPopup();
	ImGui::Dummy(ImVec2(1.0f, 2.0f * em));

	DrawImportButton();
	ImGui::Dummy(ImVec2(1.0f, 2.0f * em));

	// Two footer rows: the download permission, then the colour slots with Cancel / Save.
	const float footerHeight = 2.0f * ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.y + 30.0f * em;

	if (m_groups.empty())
	{
		LabUi::BeginCard("##palettes_empty", 0.0f, (std::max)(80.0f * em, ImGui::GetContentRegionAvail().y - footerHeight), 16.0f * em, false);
		const ImVec2 p = ImGui::GetCursorScreenPos();
		LabUi::DrawIcon(ImGui::GetWindowDrawList(), LabUi::Icon_Grid, ImVec2(p.x + 14.0f * em, p.y + 14.0f * em), 24.0f * em, LabUi::Faint());
		ImGui::Dummy(ImVec2(28.0f * em, 28.0f * em));
		ImGui::SameLine(0.0f, 10.0f * em);
		ImGui::BeginGroup();
		ImGui::TextUnformatted(Messages.Palettes_none_found());
		LabUi::Hint(Messages.Palettes_none_found_help());
		ImGui::EndGroup();
		LabUi::EndCard();
	}
	else
	{
		// Grid on the left, details for whatever is selected on the right, with a
		// draggable divider: how much room each wants depends on how long the palette
		// names are and how big the preview should be, which is the user's call.
		const float splitterWidth = 10.0f * em;
		const float totalWidth = ImGui::GetContentRegionAvail().x;
		const float bodyHeight = ImGui::GetContentRegionAvail().y - footerHeight;
		const float minPanel = 240.0f * em;
		const float maxPanel = (std::max)(minPanel, totalWidth - 260.0f * em);
		g_detailPanelWidth = ImClamp(g_detailPanelWidth, minPanel, maxPanel);

		const float gridWidth = totalWidth - g_detailPanelWidth - splitterWidth;

		ImGui::BeginChild("##palettes_grid", ImVec2(gridWidth, bodyHeight), ImGuiChildFlags_None);
		for (int i = 0; i < (int)m_groups.size(); i++)
			DrawSection(i);
		ImGui::EndChild();

		ImGui::SameLine(0.0f, 0.0f);

		const ImVec2 splitterPos = ImGui::GetCursorScreenPos();
		ImGui::InvisibleButton("##palettes_splitter", ImVec2(splitterWidth, bodyHeight));
		const bool splitterHot = ImGui::IsItemHovered() || ImGui::IsItemActive();
		if (ImGui::IsItemActive() && ImGui::GetIO().MouseDelta.x != 0.0f)
		{
			g_detailPanelWidth -= ImGui::GetIO().MouseDelta.x;
			// Tell ImGui the ini is stale, or the new width is only written if something
			// else happens to dirty it.
			ImGui::MarkIniSettingsDirty();
		}
		if (splitterHot)
			ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
		// A short grip in the middle, brighter while it is being pointed at or dragged.
		{
			const float x = splitterPos.x + splitterWidth * 0.5f;
			const float midY = splitterPos.y + bodyHeight * 0.5f;
			ImGui::GetWindowDrawList()->AddLine(ImVec2(x, midY - 18.0f * em), ImVec2(x, midY + 18.0f * em),
				splitterHot ? LabUi::Accent() : LabUi::Line(), 3.0f * em);
		}

		ImGui::SameLine(0.0f, 0.0f);

		// The selected palette, on a card.
		ImVec4 cardBg = ImGui::ColorConvertU32ToFloat4(LabUi::Panel());
		cardBg.w *= LabUi::kCardAlpha;
		ImGui::PushStyleColor(ImGuiCol_ChildBg, cardBg);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f * em, 12.0f * em));
		ImGui::BeginChild("##palettes_detail", ImVec2(0, bodyHeight), ImGuiChildFlags_AlwaysUseWindowPadding);
		ImGui::PopStyleVar();
		ImGui::PopStyleColor();
		DrawDetailPanel();
		ImGui::EndChild();
	}

	// Footer: the download permission and the colour slots on the left, Cancel and Save on the right.
	Rule(4.0f, 6.0f);
	bool allowDownloads = (m_draftAllowDownloads == 1);
	if (LabUi::Switch("##palettes_allow_downloads", &allowDownloads))
		m_draftAllowDownloads = allowDownloads ? 1 : 0;
	LabUi::ItemTip(Messages.Palette_allow_downloads_help());
	ImGui::SameLine(0.0f, 8.0f * em);
	ImGui::AlignTextToFramePadding();
	ImGui::TextUnformatted(Messages.Palette_allow_downloads());
	LabUi::ItemTip(Messages.Palette_allow_downloads_help());

	// Colour slots per character (PaletteSlots): patched at boot, so a change saves with a restart.
	const bool restartNeeded = DrawSlotCountRow();

	const std::string saveLabel = restartNeeded ? L("Save and restart") : std::string(Messages.Save());
	const float gap = 6.0f * em;
	LabUi::SameLineRight(ButtonWidth(Messages.Cancel()) + gap + ButtonWidth(saveLabel.c_str()));
	if (LabUi::Button(Messages.Cancel()))
		ImGui::CloseCurrentPopup();
	LabUi::ItemTip(L("Close without saving").c_str());
	ImGui::SameLine(0.0f, gap);

	if (LabUi::Button(saveLabel.c_str(), true))
	{
		if (g_interfaces.pPaletteManager->SavePaletteSettingsFile(m_draftSlots))
			g_imGuiLogger->Log("[system] Palette assignments saved to 'palettes.ini'\n");
		else
			g_imGuiLogger->Log("[error] Failed to save palette assignments to 'palettes.ini'\n");

		if (m_draftAllowDownloads != Settings::settingsIni.allowPaletteDownloads)
		{
			Settings::settingsIni.allowPaletteDownloads = m_draftAllowDownloads;
			Settings::changeSetting("AllowPaletteDownloads", std::to_string(m_draftAllowDownloads));
		}

		if (restartNeeded)
		{
			Settings::settingsIni.paletteSlotCount = m_draftSlotCount;
			Settings::changeSetting("PaletteSlotCount", std::to_string(m_draftSlotCount));
			g_imGuiLogger->Log("[system] Colour slots per character set to %d, restarting the game\n", m_draftSlotCount);
		}

		ImGui::CloseCurrentPopup();

		// The same restart the Settings window's "Save and Restart" uses (through Steam).
		if (restartNeeded)
			DisplayConfirm::RestartWhenSaved();
	}
	LabUi::ItemTip(restartNeeded
		? L("Keep the in-game colors you assigned and the settings below the list, then restart the game so the new number of colour slots applies.").c_str()
		: L("Keep the in-game colors you assigned and the download setting.").c_str());

	DrawImportCharSelectModal();
	Seasonal::WindowFront();
	DrawDeleteConfirmModal();
	DrawRenameModal();
	DrawBlockedModal();
	m_editor.Draw([this]() {
		// Register the file just written, the same way an import does.
		g_interfaces.pPaletteManager->ReloadAllPalettes([this]() { RebuildGroupsFromDraft(); });
	});

	ImGui::EndPopup();
}

int PalettesConfigWindow::SavedSlotCount()
{
	// Same reading as PaletteSlots: anything but 48 or 100 means the game's own 24.
	const int v = Settings::settingsIni.paletteSlotCount;
	return (v == 48 || v == 100) ? v : PaletteSlots::kVanillaCount;
}

bool PalettesConfigWindow::DrawSlotCountRow()
{
	const float em = LabUi::Em();
	const std::string tip = L("How many colours character select offers you per character: 24 is the game's own, 48 or 100 add more. A new colour looks like colour 1 until you give it one of your palettes in the list above. Online, a colour past 24 is sent as colour 1: players without the mod, or without this setting, see colour 1 (and get the game's usual different colour when they pick colour 1 of the same character), while mod players see your palette through palette sharing. Replays play it as colour 1. Changing it restarts the game when you save.");

	// Tips on the row's own items: a RowTip would reach under Cancel / Save on the same line.
	ImGui::AlignTextToFramePadding();
	ImGui::TextUnformatted(L("Colour slots per character").c_str());
	LabUi::ItemTip(tip.c_str());
	ImGui::SameLine(0.0f, 8.0f * em);

	char preview[16];
	snprintf(preview, sizeof(preview), "%d", m_draftSlotCount);
	ImGui::SetNextItemWidth(70.0f * em);
	if (ImGui::BeginCombo("##palettes_slot_count", preview))
	{
		const int options[] = { PaletteSlots::kVanillaCount, 48, PaletteSlots::kMaxCount };
		for (int option : options)
		{
			char label[64];
			if (option == PaletteSlots::kVanillaCount)
				snprintf(label, sizeof(label), "%d  (%s)", option, L("the game's own").c_str());
			else
				snprintf(label, sizeof(label), "%d", option);
			if (ImGui::Selectable(label, option == m_draftSlotCount))
				m_draftSlotCount = option;
		}
		ImGui::EndCombo();
	}
	LabUi::ItemTip(tip.c_str());

	const bool changed = m_draftSlotCount != SavedSlotCount();
	if (changed)
	{
		ImGui::SameLine(0.0f, 8.0f * em);
		ImGui::AlignTextToFramePadding();
		ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Gold()), "%s", L("needs a restart").c_str());
		LabUi::ItemTip(tip.c_str());
	}
	else if (m_draftSlotCount != PaletteSlots::kVanillaCount && PaletteSlots::WasRefused())
	{
		// Saved, the game restarted, and the boot patch still said no: a restart will not help.
		ImGui::SameLine(0.0f, 8.0f * em);
		ImGui::AlignTextToFramePadding();
		ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Bad()), "%s", L("not available with this game build - see DEBUG.txt").c_str());
	}
	return changed;
}

void PalettesConfigWindow::DrawBlockedModal()
{
	// "pal.blocked <0 palettes | 1 players>" (TestLink copies): opens this dialog on that tab.
	static bool s_command = false;
	if (!s_command && TestLink::TestCopy())
	{
		s_command = true;
		TestLink::RegisterCommand("pal.blocked", [this](const std::string& a) { m_blockedTab = atoi(a.c_str()) ? 1 : 0; m_openBlocked = true; });
	}
	if (m_openBlocked)
	{
		m_openBlocked = false;
		ImGui::OpenPopup("###palettes_blocked");
	}

	const float em = LabUi::Em();
	const ImVec2 display = ImGui::GetIO().DisplaySize;
	ImGui::SetNextWindowSize(ImVec2((std::min)(900.0f * em, display.x * 0.9f), (std::min)(640.0f * em, display.y * 0.85f)), ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
	SolidPopup solid;
	if (!ImGui::BeginPopupModal("###palettes_blocked", nullptr, ImGuiWindowFlags_NoTitleBar))
		return;

	if (DialogTitle(LabUi::Icon_Block, LabUi::Bad(), L("Blocked palettes").c_str(), nullptr, "##blocked_close", Messages.Close()))
		ImGui::CloseCurrentPopup();
	LabUi::Hint(L("Blocked palettes are never shown online, whoever uses them; blocked players' palettes are never shown, whatever they use. You see their character's original colors instead.").c_str());
	ImGui::Dummy(ImVec2(1.0f, 2.0f * em));

	PaletteBlockList::ResolveMissingNames();
	const auto& palettes = PaletteBlockList::Palettes();
	const auto& users = PaletteBlockList::Users();

	uint64_t unblockPalette = 0;
	uint64_t unblockUser = 0;

	const std::string palettesTab = FormatText(L("Palettes (%d)").c_str(), (int)palettes.size());
	const std::string playersTab = FormatText(L("Players (%d)").c_str(), (int)users.size());
	const char* tabs[2] = { palettesTab.c_str(), playersTab.c_str() };
	LabUi::Segment("##blocked_tabs", tabs, 2, &m_blockedTab);
	ImGui::Dummy(ImVec2(1.0f, 2.0f * em));

	const float footer = ImGui::GetFrameHeight() + 30.0f * em;
	if (m_blockedTab == 0)
	{
		ImGui::BeginChild("##blocked_palettes", ImVec2(0, -footer), ImGuiChildFlags_None);
		if (palettes.empty())
			LabUi::Hint(L("No blocked palettes. Block one from the palette section of an online match (F1 or F2 menu).").c_str());

		// Tiles: the picture kept when it was blocked, then what it is and where it came from.
		const float gap = 6.0f * em;
		const float minWidth = 170.0f * em;
		const float avail = ImGui::GetContentRegionAvail().x;
		const int columns = (std::max)(1, (int)((avail + gap) / (minWidth + gap)));
		const float cardWidth = (avail - gap * (columns - 1)) / columns;
		const float spriteHeight = 180.0f * em;
		const float pad = 8.0f * em;
		for (size_t i = 0; i < palettes.size(); i++)
		{
			const PaletteBlockList::BlockedPalette& p = palettes[i];
			if (i % columns != 0)
				ImGui::SameLine(0.0f, gap);
			ImGui::PushID((int)i);

			// A card per palette, so its button and text stay inside its own edges.
			ImVec4 tileBg = ImGui::ColorConvertU32ToFloat4(LabUi::Row());
			ImGui::PushStyleColor(ImGuiCol_ChildBg, tileBg);
			ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 6.0f * em);
			ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, pad));
			ImGui::BeginChild("##blocked_tile", ImVec2(cardWidth, 0.0f),
				ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding,
				ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
			ImGui::PopStyleVar(2);
			ImGui::PopStyleColor();

			const float innerW = ImGui::GetContentRegionAvail().x;
			const ImVec2 cursor = ImGui::GetCursorScreenPos();
			ImDrawList* draw = ImGui::GetWindowDrawList();
			draw->AddRectFilled(cursor, ImVec2(cursor.x + innerW, cursor.y + spriteHeight), LabUi::Field(0.6f), 4.0f * em);
			if (!p.thumb.empty() && ImGui::IsRectVisible(cursor, ImVec2(cursor.x + innerW, cursor.y + spriteHeight)))
			{
				char key[40];
				sprintf_s(key, "blocked_%016llx", (unsigned long long)p.hash);
				const ImTextureID texture = PaletteThumbnails::GetFromPixels(key, p.thumb.data(), p.thumbWidth, p.thumbHeight);
				if (texture)
				{
					const float scale = (std::min)((innerW - 8.0f * em) / p.thumbWidth, (spriteHeight - 8.0f * em) / p.thumbHeight);
					const ImVec2 size(p.thumbWidth * scale, p.thumbHeight * scale);
					const ImVec2 p0(cursor.x + (innerW - size.x) * 0.5f, cursor.y + spriteHeight - 4.0f * em - size.y);
					draw->AddImage(ImTextureRef(texture), p0, ImVec2(p0.x + size.x, p0.y + size.y));
					Seasonal::HatOnSprite(draw, p.charIndex, p0, ImVec2(p0.x + size.x, p0.y + size.y));
				}
			}
			ImGui::Dummy(ImVec2(innerW, spriteHeight));

			ImGui::TextUnformatted(p.name.empty() ? L("(unnamed)").c_str() : p.name.c_str());
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Soft()));
			ImGui::TextUnformatted(getCharacterNameByIndexA(p.charIndex).c_str());
			ImGui::PopStyleColor();
			if (!p.creator.empty())
				ImGui::TextDisabled("%s %s", L("by").c_str(), p.creator.c_str());
			ImGui::PushTextWrapPos(0.0f);
			ImGui::TextDisabled("%s", FormatText(L("from %s, %s").c_str(),
				p.fromName.empty() ? "?" : p.fromName.c_str(), PaletteBlockList::FormatDate(p.blockedAt).c_str()).c_str());
			ImGui::PopTextWrapPos();
			if (WideButton("##unblock", LabUi::Icon_Eye, L("Unblock").c_str(), 0, L("Show this palette again.").c_str()))
				unblockPalette = p.hash;
			ImGui::EndChild();
			if (!p.desc.empty() && ImGui::IsItemHovered())
				LabUi::ItemTip(p.desc.c_str());
			ImGui::PopID();
		}
		ImGui::EndChild();
	}
	else
	{
		// Two columns: who is blocked, and finding someone to block.
		const float gap = 10.0f * em;
		const float avail = ImGui::GetContentRegionAvail().x;
		const float listH = (std::max)(160.0f * em, ImGui::GetContentRegionAvail().y - footer);
		const float leftW = (float)(int)((avail - gap) * 0.5f);
		const std::string unblockLabel = L("Unblock");

		LabUi::BeginCard("##blocked_players_card", leftW, listH, -1.0f, false);
		ListHeading(LabUi::Icon_Block, L("Blocked players").c_str(), (int)users.size());
		ImGui::BeginChild("##blocked_players", ImVec2(0, 0), ImGuiChildFlags_None);
		if (users.empty())
			LabUi::Hint(L("No blocked players. Block one from the palette section of an online match (F1 or F2 menu), or find them on the right.").c_str());
		for (size_t i = 0; i < users.size(); i++)
		{
			const PaletteBlockList::BlockedUser& u = users[i];
			// The name they had when blocked, and the one Steam has for them now if it changed.
			const std::string now = SteamName(u.steamId);
			const bool known = !u.name.empty() || !now.empty();
			const std::string name = !u.name.empty() ? u.name : !now.empty() ? now : L("(looking up name...)");
			std::string sub = FormatText(L("blocked %s").c_str(), PaletteBlockList::FormatDate(u.blockedAt).c_str());
			if (!u.name.empty() && !now.empty() && now != u.name)
				sub = FormatText(L("now %s").c_str(), now.c_str()) + "  -  " + sub;
			const std::string tip = name + "\nSteamID64: " + std::to_string(u.steamId);
			char id[32];
			sprintf_s(id, "u%llu", (unsigned long long)u.steamId);
			if (PersonRow(id, u.steamId, name, known, sub, tip, LabUi::Icon_Eye, unblockLabel.c_str(),
				L("Show this player's palettes again.").c_str(), false, false))
				unblockUser = u.steamId;
		}
		ImGui::EndChild();
		LabUi::EndCard();

		ImGui::SameLine(0.0f, gap);
		LabUi::BeginCard("##block_lookup_card", avail - leftW - gap, listH, -1.0f, false);
		DrawBlockLookup();
		LabUi::EndCard();
	}

	// After the loops, so the lists they walk are not changed under them.
	if (unblockPalette)
		PaletteBlockList::UnblockPalette(unblockPalette);
	if (unblockUser)
		PaletteBlockList::UnblockUser(unblockUser);

	Rule(2.0f, 6.0f);
	RightAlign(ButtonWidth(Messages.Close()));
	if (LabUi::Button(Messages.Close()) || (ImGui::IsKeyPressed(ImGuiKey_Escape) && !ImGui::IsAnyItemActive()))
		ImGui::CloseCurrentPopup();
	ImGui::EndPopup();
}

// The Blocked dialog's "Block a player": find someone by a name they use or used (the replay
// database), a SteamID64 or a Steam profile link, or pick them from your Steam friends.
void PalettesConfigWindow::DrawBlockLookup()
{
	const float em = LabUi::Em();
	ListHeading(LabUi::Icon_Person, L("Block a player").c_str());
	ImGui::SetNextItemWidth(-1.0f);
	ImGui::InputTextWithHint("##block_lookup", L("Name, past name, SteamID64 or Steam profile link").c_str(),
		m_blockLookup, sizeof(m_blockLookup));
	LabUi::ItemTip(L("A name finds everyone on the replay database who uses or used it. A SteamID64 or a steamcommunity.com/profiles/... or /id/... link finds that one account.").c_str());

	std::string typed = m_blockLookup;
	const size_t first = typed.find_first_not_of(" \t");
	typed = first == std::string::npos ? std::string() : typed.substr(first, typed.find_last_not_of(" \t") - first + 1);
	// Asked once the text has stopped changing for a moment, not once per letter.
	if (typed != m_blockLookupTyped)
	{
		m_blockLookupTyped = typed;
		m_blockLookupTypedAt = ImGui::GetTime();
	}
	const bool settled = ImGui::GetTime() - m_blockLookupTypedAt >= 0.6;
	uint64_t directId = 0;
	const bool direct = ReplayDb::ParseSteamId(typed, directId);
	const bool link = typed.find("steamcommunity.com/") != std::string::npos;
	if (!direct && typed.size() >= 2 && settled)
		StartBlockLookup(typed);
	BlockLookup look = GetBlockLookup();
	if (look.query != typed)
		look = BlockLookup();

	ImGui::Dummy(ImVec2(1.0f, 4.0f * em));
	ImGui::BeginChild("##block_lookup_results", ImVec2(0, 0), ImGuiChildFlags_None);
	const std::string blockLabel = L("Block");
	const std::string blockedLabel = L("Blocked");
	const std::string blockTip = L("Never show this player's palettes.");
	auto row = [&](const char* prefix, uint64_t steamId, std::string name, const std::vector<std::string>& aka, const std::string& extra) {
		if (name.empty())
			name = SteamName(steamId);
		const bool known = !name.empty();
		// The replay count first: a long list of names is what gets cut short.
		std::string sub = extra;
		if (!aka.empty())
			sub += (sub.empty() ? "" : "  -  ") + L("aka") + " " + JoinNames(aka);
		if (sub.empty())
			sub = "SteamID64 " + std::to_string(steamId);
		std::string tip = (known ? name + "\n" : std::string()) + "SteamID64: " + std::to_string(steamId);
		if (!aka.empty())
		{
			tip += "\n\n" + L("Also played as:");
			for (const std::string& a : aka)
				tip += "\n  " + a;
		}
		const bool blocked = PaletteBlockList::IsUserBlocked(steamId);
		char id[48];
		sprintf_s(id, "%s%llu", prefix, (unsigned long long)steamId);
		if (PersonRow(id, steamId, known ? name : L("(looking up name...)"), known, sub, tip, LabUi::Icon_Block,
			blocked ? blockedLabel.c_str() : blockLabel.c_str(), blocked ? nullptr : blockTip.c_str(), false, blocked))
			PaletteBlockList::BlockUser(steamId, name);
	};

	if (typed.empty())
	{
		// Nothing typed: the people you are most likely to mean.
		const std::vector<uint64_t> recent = RecentPlayers(8);
		if (!recent.empty())
		{
			ListHeading(LabUi::Icon_Calendar, L("Recently played with").c_str());
			for (uint64_t id : recent)
				row("r", id, std::string(), {}, std::string());
			ImGui::Dummy(ImVec2(1.0f, 4.0f * em));
		}
		const std::vector<ReplayBrowser::Friend> friends = ReplayBrowser::GetFriends();
		if (!friends.empty())
		{
			ListHeading(LabUi::Icon_People, L("Steam friends").c_str(), (int)friends.size());
			for (const ReplayBrowser::Friend& f : friends)
				row("f", f.steamId, f.name, f.aliases, std::string());
		}
		if (recent.empty() && friends.empty())
			LabUi::Hint(L("Type a name above to find someone on the replay database.").c_str());
	}
	else if (direct)
	{
		ListHeading(LabUi::Icon_Person, L("Steam account").c_str());
		row("s", directId, std::string(), {}, std::string());
	}
	else
	{
		// Friends first (instant, and their earlier Steam names count), then the database. A
		// friend the database found too is shown once, as a friend, with its replay count.
		std::vector<uint64_t> shown;
		if (!link)
			for (const ReplayBrowser::Friend& f : ReplayBrowser::GetFriends())
			{
				if (!ReplayBrowser::FriendMatches(f, typed))
					continue;
				if (shown.empty())
					ListHeading(LabUi::Icon_People, L("Steam friends").c_str());
				shown.push_back(f.steamId);
				std::string extra;
				for (const ReplayDb::PlayerMatch& m : look.players)
					if (m.steamId == f.steamId && m.total > 0)
						extra = ReplayCount(m);
				row("f", f.steamId, f.name, f.aliases, extra);
			}
		if (!shown.empty())
			ImGui::Dummy(ImVec2(1.0f, 4.0f * em));
		std::vector<const ReplayDb::PlayerMatch*> others;
		for (const ReplayDb::PlayerMatch& m : look.players)
			if (std::find(shown.begin(), shown.end(), m.steamId) == shown.end())
				others.push_back(&m);

		// Every database match already listed as a friend: nothing more to show.
		if (look.state != 2 || look.players.empty() || !others.empty())
		{
			ListHeading(link ? LabUi::Icon_Person : LabUi::Icon_Film, link ? L("Steam account").c_str() : L("Replay database").c_str());
			if (typed.size() < 2)
				LabUi::Hint(L("Type at least two letters.").c_str());
			else if (look.state <= 1)
				LabUi::Hint(link ? L("Asking Steam whose profile that is...").c_str() : L("Searching the replay database...").c_str());
			else if (look.state == 3)
				LabUi::Hint(link ? L("Steam does not know that profile link.").c_str()
					: FormatText(L("Could not search the replay database: %s").c_str(), look.error.c_str()).c_str());
			else if (look.players.empty())
				LabUi::Hint(L("No player with that name on the replay database.").c_str());
			else
				for (const ReplayDb::PlayerMatch* m : others)
					row("d", m->steamId, m->name, m->otherNames, m->total > 0 ? ReplayCount(*m) : std::string());
		}
	}
	ImGui::EndChild();
}
