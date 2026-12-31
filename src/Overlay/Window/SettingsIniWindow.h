#pragma once

#include "Core/HotkeyManager.h"
#include "Core/Settings.h"
#include "Overlay/Window/MaintenanceDialogs.h"

#include "imgui.h"

#include <functional>
#include <string>
#include <vector>

class SettingsIniWindow
{
public:
	void DrawOpenButton();

	// Opens the popup without a button, optionally pre-filtered. Used by the mod menu's
	// feature search, so searching for something that turned out to be a setting still takes
	// you to it. Must be called from the same window DrawModal() is called in.
	void Open(const char* initialFilter = nullptr);

	void DrawModal();

	// Relaunches the game (through Steam when it can) and exits this copy.
	static void RestartGameNow();

private:
	struct SettingRow
	{
		std::string name;
		std::string displayName;
		std::string category;
		std::string tooltip;
		std::string defaultValue;
		std::function<bool()> draw;
		std::function<bool()> differsFromOriginal;
		std::function<void()> resetToDefault;
		bool isRestartRequired;
		// Drawn before the rest of its category. Used for the one or two settings people go
		// looking for by name rather than by scrolling.
		bool pinnedFirst;
		// The category in the chosen language, for the search (category stays English: it is a key).
		std::string categoryShown;
	};

	void BuildRows();

	bool RowMatchesFilter(const SettingRow& row) const;
	int  VisibleRowCount(const char* category) const;
	void DrawRow(SettingRow& row, bool& restartRowChanged);
	void DrawCategoryTable(const char* category, bool& restartRowChanged);
	void DrawNav(float width, float height);
	void DrawPageBody(bool& restartRowChanged);
	void DrawSearchResults(bool& restartRowChanged);

	settingsIni_t m_settingsDraft{};
	bool m_needsRestart = false;
	ImGuiTextFilter m_settingsFilter;
	std::vector<SettingRow> m_settingRows;
	// RowMatchesFilter's answers for the current search text, one per row (see there).
	mutable std::vector<char> m_rowMatches;
	mutable std::string m_rowMatchesFilter;
	mutable int m_rowMatchesBuild = -1;
	int m_rowsBuild = 0;
	// Survives closing the popup, so reopening it lands where you left off.
	int m_currentPage = 0;
	MaintenanceDialogs m_maintenance;
};
