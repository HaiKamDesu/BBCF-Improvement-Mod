#pragma once
#include "IWindow.h"
#include "Updater/UpdateModels.h"

#include <string>
#include <vector>
#include <Windows.h>

class ReleaseCheckerWindow : public IWindow
{
public:
	ReleaseCheckerWindow(const std::string& windowTitle, bool windowClosable,
		ImGuiWindowFlags windowFlags);
	~ReleaseCheckerWindow() override;
	void Update() override;

protected:
	void BeforeDraw() override;
	void Draw() override;

private:
	enum class FetchState { Idle, Fetching, Loaded, Error };

	// forceRefresh=true bypasses the releases cache; used by the Refresh button so the user
	// can always pull fresh data, while the automatic first fetch reuses the startup check's.
	void StartFetch(bool forceRefresh = false);
	void DrawRelease(const Updater::GitHubRelease& release, size_t idx,
		bool isCurrent, int versionCmp, bool coordinatorBusy);
	// One release in the list on the left; returns true when it is clicked (picked).
	bool DrawReleaseRow(const Updater::GitHubRelease& release, size_t idx, bool selected, int standing);

	static DWORD WINAPI FetchThreadProc(LPVOID param);
	void FetchThread();
	bool m_forceRefresh = false;

	CRITICAL_SECTION m_lock;
	FetchState m_fetchState = FetchState::Idle;
	std::vector<Updater::GitHubRelease> m_releases;
	std::string m_fetchError;
	bool m_fetchStarted = false;

	bool m_openManualPopup = false;
	std::string m_manualPopupUrl;
	std::string m_manualPopupTag;

	// The release shown on the right (its tag, so a refresh keeps it); empty = pick one.
	std::string m_selectedTag;
};
