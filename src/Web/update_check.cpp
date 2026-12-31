#include "Game/ReplayAi/ReplaySim.h"
#include "update_check.h"

#include "url_downloader.h"

#include "Core/info.h"
#include "Core/logger.h"
#include "Core/interfaces.h"
#include "Overlay/Logger/ImGuiLogger.h"
#include "Overlay/WindowManager.h"
#include "Updater/GitHubReleaseClient.h"
#include "Updater/UpdateCoordinator.h"

#include <handleapi.h>
#include <processthreadsapi.h>

std::string newVersionNum = "";
std::wstring newVersionReleaseUrl = Updater::GetGitHubReleasesPageUrl();

std::string GetNewVersionNum()
{
	if (newVersionNum != "")
	{
		return newVersionNum;
	}

	return "";
}

const wchar_t* GetNewVersionReleaseUrl()
{
	Updater::UpdateUiSnapshot snapshot = Updater::UpdateCoordinator::GetInstance().GetSnapshot();
	static std::wstring releaseUrl;
	if (!snapshot.releaseUrl.empty())
	{
		releaseUrl.assign(snapshot.releaseUrl.begin(), snapshot.releaseUrl.end());
		return releaseUrl.c_str();
	}

	if (!newVersionReleaseUrl.empty())
		return newVersionReleaseUrl.c_str();

	return Updater::GetGitHubReleasesPageUrl();
}

void CheckUpdate()
{
	Updater::SemVersion currentVersion;
	if (!Updater::TryParseSemVersion(MOD_VERSION, currentVersion))
	{
		LOG(2, "Update check skipped. Current version is not semantic version text: %s\n", MOD_VERSION);
		return;
	}

	Updater::GitHubReleaseClient client;
	Updater::UpdateCheckResult result = client.CheckForUpdates(
		currentVersion,
		IsDebuggerPresent() || Settings::settingsIni.enableInDevelopmentFeatures);
	if (result.status == Updater::UpdateCheckStatus_UpdateAvailable)
	{
		newVersionNum = result.update.release.tagName;
		newVersionReleaseUrl.assign(
			result.update.release.htmlUrl.begin(),
			result.update.release.htmlUrl.end());
		if (newVersionReleaseUrl.empty())
			newVersionReleaseUrl = Updater::GetGitHubReleasesPageUrl();

		LOG(2, "New version found: %s\n", newVersionNum.c_str());
		g_imGuiLogger->Log("[system] Update available: BBCF Improvement Mod %s has been released!(current: %s)\n",
			newVersionNum.c_str(), MOD_VERSION_NUM);

		WindowManager::GetInstance().GetWindowContainer()->GetWindow(WindowType_UpdateNotifier)->Open();
		return;
	}

	if (result.status == Updater::UpdateCheckStatus_NoUpdate)
	{
		if (!result.update.release.tagName.empty())
			newVersionNum = result.update.release.tagName;

		g_imGuiLogger->Log("[system] BBCF Improvement Mod is up-to-date, current: %s, latest: %s\n",
		   MOD_VERSION_NUM, newVersionNum.c_str());
		return;
	}

	LOG(2, "Update check failed silently. Status: %d, message: %s\n", result.status, result.message.c_str());
}

void StartAsyncUpdateCheck()
{
	Updater::UpdateCoordinator::GetInstance().StartAsyncCheck();
}




	// Function to send a POST request with the provided bytes as the body






bool ReplayUploadAllowed(std::string& consent)
{
	// Only on a yes (1): -1 is "not chosen yet", which must never upload (it passed the old !value check).
	if (Settings::settingsIni.uploadReplayData <= 0 || g_modVals.uploadReplayDataVeto) {
		return false;
	}
	// A Ghost Bot match saved by RecordBotMatches is half a bot's inputs: kept locally (offline testing), never uploaded
	// (2026-12-13: the recording tests had sent such matches to the database as "Offline player" vs "Offline player").
	if (ReplaySim::RecordingBotMatch()) {
		LOG(1, "[Upload] skipped: a recorded Ghost Bot match is not uploaded\n");
		return false;
	}
	// Saved with the replay if the server is down and it has to wait (UploadQueue).
	consent = "UploadReplayData=1; no opponent veto; not a Ghost Bot recording";
	return true;
}

void StartAsyncReplayUpload() {
	std::string consent;
	if (!ReplayUploadAllowed(consent))
		return;
	CloseHandle(CreateThread(nullptr, 0, UploadReplayBinary, new std::string(consent), 0, nullptr));
}

