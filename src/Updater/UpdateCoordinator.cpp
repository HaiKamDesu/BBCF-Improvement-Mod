#include "UpdateCoordinator.h"

#include "FileUtil.h"
#include "GitHubReleaseClient.h"
#include "PackageStager.h"
#include "UpdateStateStore.h"

#include "Core/GameBuildGuard.h"
#include "Core/info.h"
#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Core/logger.h"
#include "Network/TestLink.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/WindowContainer/WindowContainer.h"
#include "Overlay/WindowContainer/WindowType.h"
#include "Overlay/WindowManager.h"

#include <imgui.h>
#include <handleapi.h>
#include <processthreadsapi.h>
#include <cstdio>

namespace Updater
{
	namespace
	{
		std::wstring GetUpdaterRoot()
		{
			return CombinePath(GetInstallRoot(), L"BBCF_IM\\Updater");
		}

		std::wstring GetStatePath()
		{
			return CombinePath(GetUpdaterRoot(), L"state.ini");
		}

		std::string BuildUserAgent()
		{
			return std::string("BBCFIM/") + MOD_VERSION;
		}

		// DEV ONLY - MUST BE false IN ANYTHING THAT SHIPS.
		//
		// Forces the footer's "Update IM to X" reminder to draw even when this build is
		// already the newest release, so the thing can be looked at without waiting for a
		// release to exist to be behind. The button is inert while it is standing in for a
		// real update: clicking it would open the announcement popup over an empty release,
		// so the click is swallowed and logged instead.
		constexpr bool kForceShowUpdateReminder = false;
		constexpr const char* kForcedUpdateReminderTag = "v99.9-TEST";

		bool ShouldUseDevelopmentUpdateChannel()
		{
			return IsDebuggerPresent() || Settings::settingsIni.enableInDevelopmentFeatures;
		}
	}

	UpdateCoordinator& UpdateCoordinator::GetInstance()
	{
		static UpdateCoordinator instance;
		return instance;
	}

	UpdateCoordinator::UpdateCoordinator()
	{
		InitializeCriticalSection(&m_lock);
	}

	UpdateCoordinator::~UpdateCoordinator()
	{
		DeleteCriticalSection(&m_lock);
	}

	void UpdateCoordinator::StartAsyncCheck()
	{
		if (MOD_FORCE_DISABLE_UPDATE_CHECK || !Settings::settingsIni.checkupdates)
			return;


		EnterCriticalSection(&m_lock);
		if (m_checkStarted)
		{
			LeaveCriticalSection(&m_lock);
			return;
		}
		m_checkStarted = true;
		m_snapshot.state = UpdateUiState_Checking;
		LeaveCriticalSection(&m_lock);

		CloseHandle(CreateThread(nullptr, 0, CheckThreadProc, this, 0, nullptr));
	}

	void UpdateCoordinator::OpenPopup()
	{
		WindowManager::GetInstance().GetWindowContainer()->GetWindow(WindowType_UpdateNotifier)->Open();
	}

	void UpdateCoordinator::SkipCurrentVersion()
	{
		EnterCriticalSection(&m_lock);
		if (!m_hasUpdate)
		{
			LeaveCriticalSection(&m_lock);
			return;
		}

		UpdateState state;
		UpdateStateStore store(GetStatePath());
		store.Load(state);
		state.skippedReleaseTag = m_update.release.tagName;
		state.skippedReleaseVersion = m_update.manifest.version;
		store.Save(state);

		m_snapshot.skipped = true;
		m_snapshot.state = UpdateUiState_Skipped;
		LeaveCriticalSection(&m_lock);
	}

	void UpdateCoordinator::StartUpdate()
	{
		EnterCriticalSection(&m_lock);
		if (!m_hasUpdate || m_applyStarted)
		{
			LeaveCriticalSection(&m_lock);
			return;
		}
		m_applyStarted = true;
		m_progressPercent = 0;
		m_snapshot.progressPercent = 0;
		m_snapshot.state = UpdateUiState_Downloading;
		m_snapshot.statusText = "Downloading update package...";
		m_snapshot.errorText.clear();
		LeaveCriticalSection(&m_lock);

		CloseHandle(CreateThread(nullptr, 0, ApplyThreadProc, this, 0, nullptr));
	}

	UpdateUiSnapshot UpdateCoordinator::GetSnapshot()
	{
		EnterCriticalSection(&m_lock);
		m_snapshot.progressPercent = static_cast<int>(m_progressPercent);
		UpdateUiSnapshot copy = m_snapshot;
		LeaveCriticalSection(&m_lock);
		return copy;
	}

	void UpdateCoordinator::DrawSkippedLink()
	{
	}

	void UpdateCoordinator::DrawMainMenuUpdateReminder()
	{
		// Test copies only: "update.fake" pretends a newer release exists, so the reminder and
		// the announcement can be looked at. Arguments: nothing = available, a number = an
		// install that far along, "error" = a failed install, "off" = back to no update.
		// Inert: m_hasUpdate stays false, so Update and Skip do nothing.
		static bool s_devCommands = false;
		if (!s_devCommands && TestLink::TestCopy())
		{
			s_devCommands = true;
			TestLink::RegisterCommand("update.fake", [this](const std::string& args) {
				EnterCriticalSection(&m_lock);
				if (args == "off")
				{
					m_snapshot = UpdateUiSnapshot();
					m_progressPercent = 0;
					LeaveCriticalSection(&m_lock);
					return;
				}
				m_snapshot.hasUpdate = true;
				m_snapshot.skipped = false;
				m_snapshot.autoApplySupported = true;
				m_snapshot.tag = "v9.1";
				m_snapshot.version = "9.1";
				m_snapshot.name = "v9.1";
				m_snapshot.errorText.clear();
				m_snapshot.statusText.clear();
				GitHubRelease release;
				release.tagName = "v9.1";
				release.name = "BBCF Improvement Mod v9.1";
				release.publishedAt = "2026-12-20T18:30:00Z";
				release.htmlUrl = "https://github.com/";
				release.body = "## What's new\n\n- A test release, made up so the update window can be looked at.\n"
					"- **Bold** text, `code` and a [link](https://github.com/).\n\n## Fixes\n\n- Nothing was actually fixed.\n";
				m_snapshot.releaseNotes.assign(1, release);
				m_snapshot.state = UpdateUiState_Available;
				if (args == "error")
				{
					m_snapshot.state = UpdateUiState_Error;
					m_snapshot.errorText = "Could not download the update package: the connection was closed.";
				}
				else if (!args.empty())
				{
					m_snapshot.state = UpdateUiState_Downloading;
					m_snapshot.statusText = "Downloading update package...";
					m_progressPercent = atoi(args.c_str());
				}
				LeaveCriticalSection(&m_lock);
			});
		}

		UpdateUiSnapshot snapshot = GetSnapshot();
		const bool forced = !snapshot.hasUpdate && kForceShowUpdateReminder;
		if (!snapshot.hasUpdate && !forced)
			return;

		if (forced)
			snapshot.tag = kForcedUpdateReminderTag;

		// A button, and a coloured one, rather than the dim underlined link this used to
		// be. Somebody who pressed "Later" or "Skip this version" once is otherwise told
		// nothing ever again, and goes on running a build from months ago without knowing
		// it; every open of the menu should say so plainly and be one click from the
		// release notes and the installer.
		char text[192] = {};
		const std::string format = L("Update IM to %s");
		std::snprintf(text, sizeof(text), format.c_str(), snapshot.tag.c_str());

		// In the footer's look (the row after it is drawn in LabUi too): a green pill with a
		// download arrow, the same height as the footer's buttons, and the rest of the footer
		// carries on beside it rather than on a line of its own.
		bool clicked = false;
		{
			LabUi::Scope look;
			const float em = LabUi::Em();
			const float h = ImGui::GetFrameHeight();
			const float iconW = 14.0f * em;
			const ImVec2 textSize = ImGui::CalcTextSize(text);
			const ImVec2 size(9.0f * em + iconW + 6.0f * em + textSize.x + 11.0f * em, h);
			const ImVec2 pos = ImGui::GetCursorScreenPos();
			clicked = ImGui::InvisibleButton("##update_reminder", size);
			const bool hovered = ImGui::IsItemHovered();
			const bool held = ImGui::IsItemActive();
			ImDrawList* draw = ImGui::GetWindowDrawList();
			draw->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), LabUi::Good(held ? 0.7f : hovered ? 1.0f : 0.85f), h * 0.5f);
			const ImU32 fg = IM_COL32(255, 255, 255, 255);
			LabUi::DrawIcon(draw, LabUi::Icon_Download, ImVec2(pos.x + 9.0f * em + iconW * 0.5f, pos.y + h * 0.5f), iconW, fg);
			draw->AddText(ImVec2(pos.x + 9.0f * em + iconW + 6.0f * em, pos.y + (h - textSize.y) * 0.5f), fg, text);
			if (hovered)
				ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

			char tooltip[256] = {};
			const std::string tooltipFormat = L("You are running %s. Click to see what is in the new release and install it.");
			std::snprintf(tooltip, sizeof(tooltip), tooltipFormat.c_str(), MOD_VERSION);
			LabUi::ItemTip(tooltip);
			ImGui::SameLine(0.0f, 6.0f * em);
		}

		if (clicked && forced)
		{
			LOG(1, "[UPDATER] Update reminder clicked, but it is only being shown by "
				"kForceShowUpdateReminder - there is no release to open.\n");
		}
		else if (clicked)
		{
			// Reopening by hand un-skips: the popup refusing to show because of a decision
			// made in an earlier session is exactly what the click is asking to undo.
			EnterCriticalSection(&m_lock);
			m_snapshot.skipped = false;
			if (m_snapshot.state == UpdateUiState_Skipped)
				m_snapshot.state = UpdateUiState_Available;
			LeaveCriticalSection(&m_lock);
			OpenPopup();
		}
	}

	DWORD WINAPI UpdateCoordinator::CheckThreadProc(LPVOID param)
	{
		static_cast<UpdateCoordinator*>(param)->CheckThread();
		return 0;
	}

	DWORD WINAPI UpdateCoordinator::ApplyThreadProc(LPVOID param)
	{
		static_cast<UpdateCoordinator*>(param)->ApplyThread();
		return 0;
	}

	void UpdateCoordinator::CheckThread()
	{
		SemVersion currentVersion;
		if (!TryParseSemVersion(MOD_VERSION, currentVersion))
			return;

		const bool developmentChannel = ShouldUseDevelopmentUpdateChannel();
		GitHubReleaseClient client;
		UpdateCheckResult result = client.CheckForUpdates(currentVersion, developmentChannel);
		UpdateState state;
		UpdateStateStore store(GetStatePath());
		store.Load(state);
		state.lastCheckUtc = GetUtcTimestampForFileName();
		if (result.status != UpdateCheckStatus_UpdateAvailable)
		{
			if (result.status != UpdateCheckStatus_NoUpdate)
			{
				state.lastFailureUtc = state.lastCheckUtc;
				LOG(1, "[UPDATER] Update check failed. status=%d message=%s\n", result.status, result.message.c_str());
			}
			store.Save(state);
			return;
		}

		// A release built for a different game build would switch itself off on this one.
		if (!ManifestSupportsGameBuild(result.update.manifest, GameBuildGuard::CurrentBuildId()))
		{
			LOG(1, "[UPDATER] %s does not support this game build (%s); not offering it.\n",
				result.update.release.tagName.c_str(), GameBuildGuard::CurrentBuildId());
			store.Save(state);
			return;
		}

		state.lastSeenReleaseTag = result.update.release.tagName;
		state.lastSeenReleaseVersion = result.update.manifest.version;
		store.Save(state);

		EnterCriticalSection(&m_lock);
		const bool skipped = state.skippedReleaseTag == result.update.release.tagName &&
			state.skippedReleaseVersion == result.update.manifest.version;
		SetAvailableLocked(result.update, skipped);
		LeaveCriticalSection(&m_lock);

		if (!skipped)
			OpenPopup();
	}

	void UpdateCoordinator::ApplyThread()
	{
		AvailableUpdate update;
		EnterCriticalSection(&m_lock);
		update = m_update;
		LeaveCriticalSection(&m_lock);

		if (!update.autoApplySupported)
		{
			SetErrorLocked(update.autoApplyDisabledReason);
			return;
		}

		std::string error;
		std::wstring handoff;
		const bool staged = DownloadAndStageUpdate(update, BuildUserAgent(), &m_progressPercent,
			[this](StagePhase phase)
			{
				EnterCriticalSection(&m_lock);
				if (phase == StagePhase_Verifying)
				{
					m_snapshot.state = UpdateUiState_Verifying;
					m_snapshot.statusText = "Verifying SHA-256...";
				}
				else
				{
					m_snapshot.state = UpdateUiState_Staging;
					m_snapshot.statusText = "Extracting staged update...";
				}
				LeaveCriticalSection(&m_lock);
			},
			handoff, error);
		if (!staged)
		{
			SetErrorLocked(error);
			return;
		}

		EnterCriticalSection(&m_lock);
		m_snapshot.state = UpdateUiState_LaunchingUpdater;
		m_snapshot.statusText = "Launching updater and closing BBCF...";
		LeaveCriticalSection(&m_lock);

		if (!LaunchUpdaterAndExitGame(handoff, error))
		{
			SetErrorLocked(error);
			return;
		}
	}

	void UpdateCoordinator::StartInstallRelease(const GitHubRelease& release)
	{
		EnterCriticalSection(&m_lock);
		if (m_applyStarted)
		{
			LeaveCriticalSection(&m_lock);
			return;
		}
		m_applyStarted = true;
		m_pendingInstallRelease = release;
		m_progressPercent = 0;
		m_snapshot.progressPercent = 0;
		m_snapshot.state = UpdateUiState_Downloading;
		m_snapshot.statusText = "Fetching update manifest...";
		m_snapshot.errorText.clear();
		m_snapshot.hasUpdate = true;
		m_hasUpdate = true;
		m_snapshot.tag = release.tagName;
		m_snapshot.name = release.name;
		m_snapshot.body = release.body;
		m_snapshot.publishedAt = release.publishedAt;
		m_snapshot.releaseUrl = release.htmlUrl;
		m_snapshot.releaseNotes.clear();
		m_snapshot.autoApplySupported = true;
		m_snapshot.autoApplyDisabledReason.clear();
		m_snapshot.developmentChannel = false;
		LeaveCriticalSection(&m_lock);

		CloseHandle(CreateThread(nullptr, 0, InstallReleaseThreadProc, this, 0, nullptr));
	}

	DWORD WINAPI UpdateCoordinator::InstallReleaseThreadProc(LPVOID param)
	{
		static_cast<UpdateCoordinator*>(param)->InstallReleaseThread();
		return 0;
	}

	void UpdateCoordinator::InstallReleaseThread()
	{
		EnterCriticalSection(&m_lock);
		GitHubRelease release = m_pendingInstallRelease;
		LeaveCriticalSection(&m_lock);

		const GitHubReleaseAsset* manifestAsset = nullptr;
		for (size_t i = 0; i < release.assets.size(); ++i)
		{
			if (release.assets[i].name == "update-manifest.json")
			{
				manifestAsset = &release.assets[i];
				break;
			}
		}
		if (!manifestAsset || manifestAsset->browserDownloadUrl.compare(0, 8, "https://") != 0)
		{
			SetErrorLocked("Release is missing a valid update-manifest.json.");
			return;
		}

		GitHubReleaseClient client;
		std::string manifestJson, error;
		const std::wstring manifestUrl(manifestAsset->browserDownloadUrl.begin(),
			manifestAsset->browserDownloadUrl.end());
		if (!client.FetchText(manifestUrl, manifestJson, error))
		{
			SetErrorLocked(error);
			return;
		}

		UpdateManifest manifest;
		if (!ParseUpdateManifestJson(manifestJson, manifest, error))
		{
			SetErrorLocked(error);
			return;
		}
		if (!ValidateUpdateManifest(manifest, error))
		{
			SetErrorLocked(error);
			return;
		}

		if (!ManifestSupportsGameBuild(manifest, GameBuildGuard::CurrentBuildId()))
		{
			SetErrorLocked(release.tagName + " was made for a different version of BlazBlue Centralfiction "
				"than the one installed, so it would turn itself off. Not installing it.");
			return;
		}

		const GitHubReleaseAsset* packageAsset = nullptr;
		for (size_t i = 0; i < release.assets.size(); ++i)
		{
			if (release.assets[i].name == manifest.assetName)
			{
				packageAsset = &release.assets[i];
				break;
			}
		}
		if (!packageAsset || packageAsset->browserDownloadUrl.compare(0, 8, "https://") != 0)
		{
			SetErrorLocked("Release is missing the package asset referenced by its manifest.");
			return;
		}

		EnterCriticalSection(&m_lock);
		m_update.release = release;
		m_update.manifest = manifest;
		m_update.manifestAsset = *manifestAsset;
		m_update.packageAsset = *packageAsset;
		m_update.autoApplySupported = true;
		m_update.autoApplyDisabledReason.clear();
		m_snapshot.statusText = "Downloading update package...";
		m_snapshot.state = UpdateUiState_Downloading;
		LeaveCriticalSection(&m_lock);

		ApplyThread();
	}

	void UpdateCoordinator::SetErrorLocked(const std::string& error)
	{
		LOG(1, "[UPDATER] Update failed: %s\n", error.c_str());
		EnterCriticalSection(&m_lock);
		m_snapshot.state = UpdateUiState_Error;
		m_snapshot.errorText = error;
		m_snapshot.statusText = "Update failed.";
		m_applyStarted = false;
		LeaveCriticalSection(&m_lock);
	}

	void UpdateCoordinator::SetAvailableLocked(const AvailableUpdate& update, bool skipped)
	{
		m_update = update;
		m_hasUpdate = true;
		m_snapshot.hasUpdate = true;
		m_snapshot.skipped = skipped;
		m_snapshot.autoApplySupported = update.autoApplySupported;
		m_snapshot.autoApplyDisabledReason = update.autoApplyDisabledReason;
		m_snapshot.state = skipped ? UpdateUiState_Skipped : UpdateUiState_Available;
		m_snapshot.progressPercent = 0;
		m_snapshot.tag = update.release.tagName;
		m_snapshot.version = update.manifest.version;
		m_snapshot.name = update.release.name;
		m_snapshot.body = update.release.body;
		m_snapshot.publishedAt = update.release.publishedAt;
		m_snapshot.releaseUrl = update.release.htmlUrl;
		m_snapshot.releaseNotes = update.releaseNotes;
		m_snapshot.developmentChannel = ShouldUseDevelopmentUpdateChannel();
		m_snapshot.statusText.clear();
		m_snapshot.errorText.clear();
	}
}
