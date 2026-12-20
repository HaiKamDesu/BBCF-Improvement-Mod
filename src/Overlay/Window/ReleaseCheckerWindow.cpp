#include "ReleaseCheckerWindow.h"
#include "Overlay/Seasonal.h"

#include "Core/info.h"
#include "Core/RuntimePlatform.h"
#include "Overlay/imgui_utils.h"
#include "Overlay/Widget/UpdateProgressWidget.h"
#include "Overlay/Widget/MarkdownRenderer.h"
#include "Overlay/Widget/LabUi.h"
#include "Core/Localization.h"
#include "Core/utils.h"
#include "imgui_internal.h"
#include "Updater/GitHubReleaseClient.h"
#include "Updater/SemVersion.h"
#include "Updater/UpdateCoordinator.h"

#include <algorithm>
#include <cfloat>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <shellapi.h>
#include <sstream>
#include <string>
#include <vector>

namespace
{
	// Both the opening size and the floor below which the window cannot be resized.
	const ImVec2 kWindowSize(760, 620);


	std::string FormatGitHubDate(const std::string& value)
	{
		int year = 0, month = 0, day = 0, hour = 0, minute = 0;
		if (std::sscanf(value.c_str(), "%d-%d-%dT%d:%d", &year, &month, &day, &hour, &minute) != 5)
			return value;

		static const char* months[] = {
			"Jan", "Feb", "Mar", "Apr", "May", "Jun",
			"Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
		};
		if (month < 1 || month > 12)
			return value;

		char buffer[64] = {};
		std::snprintf(buffer, sizeof(buffer), "%s %d, %d at %02d:%02d UTC",
			months[month - 1], day, year, hour, minute);
		return buffer;
	}


	bool HasManifestAsset(const Updater::GitHubRelease& release)
	{
		for (size_t i = 0; i < release.assets.size(); ++i)
			if (release.assets[i].name == "update-manifest.json")
				return true;
		return false;
	}

	bool IsBusyState(Updater::UpdateUiState state)
	{
		return state == Updater::UpdateUiState_Downloading ||
			state == Updater::UpdateUiState_Verifying ||
			state == Updater::UpdateUiState_Staging ||
			state == Updater::UpdateUiState_LaunchingUpdater;
	}
} // namespace

ReleaseCheckerWindow::ReleaseCheckerWindow(const std::string& windowTitle, bool windowClosable,
	ImGuiWindowFlags windowFlags)
	: IWindow(windowTitle, windowClosable, windowFlags)
{
	InitializeCriticalSection(&m_lock);
}

ReleaseCheckerWindow::~ReleaseCheckerWindow()
{
	DeleteCriticalSection(&m_lock);
}

void ReleaseCheckerWindow::Update()
{
	if (!m_windowOpen)
		return;

	BeforeDraw();
	const char* popupTitle = "BBCF IM - All Releases##checkermodal";
	ImGui::OpenPopup(popupTitle);
	if (ImGui::BeginPopupModal(popupTitle, &m_windowOpen, m_windowFlags))
	{
		Seasonal::WindowBack();   // no-ops unless a seasonal look is on
		Draw();
		Seasonal::WindowFront();
		ImGui::EndPopup();
	}
}

void ReleaseCheckerWindow::BeforeDraw()
{
	const ImGuiIO& io = ImGui::GetIO();
	ImGui::SetNextWindowPos(
		ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f),
		ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
	ImGui::SetNextWindowSize(kWindowSize, ImGuiCond_FirstUseEver);

	// Same floor as the update prompt, for the same reason: the size lives in imgui.ini, so
	// one accidental resize follows the user forever. See UpdateNotifierWindow::BeforeDraw.
	const ImVec2 minSize(
		(std::min)(kWindowSize.x, io.DisplaySize.x * 0.9f),
		(std::min)(kWindowSize.y, io.DisplaySize.y * 0.9f));
	ImGui::SetNextWindowSizeConstraints(minSize, ImVec2(FLT_MAX, FLT_MAX));
	ImGui::SetNextWindowBgAlpha(0.98f);
}

DWORD WINAPI ReleaseCheckerWindow::FetchThreadProc(LPVOID param)
{
	static_cast<ReleaseCheckerWindow*>(param)->FetchThread();
	return 0;
}

void ReleaseCheckerWindow::FetchThread()
{
	Updater::GitHubReleaseClient client;
	std::vector<Updater::GitHubRelease> releases;
	std::string error;
	EnterCriticalSection(&m_lock);
	const bool forceRefresh = m_forceRefresh;
	LeaveCriticalSection(&m_lock);

	const bool ok = client.FetchAllReleases(releases, error, forceRefresh);

	EnterCriticalSection(&m_lock);
	if (ok)
	{
		m_releases = releases;
		m_fetchState = FetchState::Loaded;
	}
	else
	{
		m_fetchError = error;
		m_fetchState = FetchState::Error;
	}
	LeaveCriticalSection(&m_lock);
}

void ReleaseCheckerWindow::StartFetch(bool forceRefresh)
{
	EnterCriticalSection(&m_lock);
	m_forceRefresh = forceRefresh;
	m_fetchState = FetchState::Fetching;
	m_releases.clear();
	m_fetchError.clear();
	m_fetchStarted = true;
	LeaveCriticalSection(&m_lock);
	CloseHandle(CreateThread(nullptr, 0, FetchThreadProc, this, 0, nullptr));
}

namespace
{
	// What a release is to this install, for its badge and its colours.
	enum class Standing { Draft, Installed, Newer, Older, Unknown };

	Standing StandingOf(const Updater::GitHubRelease& release, int versionCmp)
	{
		if (release.draft) return Standing::Draft;
		if (versionCmp == 0) return Standing::Installed;
		if (versionCmp > 0) return Standing::Newer;
		if (versionCmp != -2) return Standing::Older;
		return Standing::Unknown;
	}

	// "Dec 12, 2026" for the list; the full date and time is in the release's own header.
	std::string ShortGitHubDate(const std::string& value)
	{
		int year = 0, month = 0, day = 0;
		if (std::sscanf(value.c_str(), "%d-%d-%d", &year, &month, &day) != 3 || month < 1 || month > 12)
			return value;
		static const char* months[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
		char buffer[32] = {};
		std::snprintf(buffer, sizeof(buffer), "%s %d, %d", months[month - 1], day, year);
		return buffer;
	}

	// A small rounded tag ("New", "Installed"...). Returns its width.
	float Badge(ImDrawList* draw, const ImVec2& at, const char* text, ImU32 colour)
	{
		const float em = LabUi::Em();
		const ImVec2 ts = ImGui::CalcTextSize(text);
		const ImVec2 b(at.x + ts.x + 12.0f * em, at.y + ts.y + 4.0f * em);
		const ImVec4 c = ImGui::ColorConvertU32ToFloat4(colour);
		draw->AddRectFilled(at, b, ImGui::ColorConvertFloat4ToU32(ImVec4(c.x, c.y, c.z, 0.16f)), 9.0f * em);
		draw->AddRect(at, b, colour, 9.0f * em, 0, 1.2f);
		draw->AddText(ImVec2(at.x + 6.0f * em, at.y + 2.0f * em), colour, text);
		return b.x - at.x;
	}

	float BadgeWidth(const char* text)
	{
		return ImGui::CalcTextSize(text).x + 12.0f * LabUi::Em();
	}

	// The badges of a release, in order: what it is to this install, then "Pre-release".
	struct BadgeSpec { std::string text; ImU32 colour; };
	std::vector<BadgeSpec> BadgesOf(const Updater::GitHubRelease& release, Standing standing)
	{
		std::vector<BadgeSpec> out;
		switch (standing)
		{
		case Standing::Draft:     out.push_back({ L("Draft"), LabUi::Bad() }); break;
		case Standing::Installed: out.push_back({ L("Installed"), LabUi::Good() }); break;
		case Standing::Newer:     out.push_back({ L("New"), LabUi::Accent() }); break;
		default: break;
		}
		if (!release.draft && release.prerelease)
			out.push_back({ L("Pre-release"), LabUi::Gold() });
		return out;
	}

	// The release's name without the tag it usually starts with ("v8.9.3 - Real time
	// blaming." -> "Real time blaming."), since the tag is shown next to it anyway.
	std::string TitleOf(const Updater::GitHubRelease& release)
	{
		std::string title = release.name;
		if (!release.tagName.empty() && title.compare(0, release.tagName.size(), release.tagName) == 0)
		{
			size_t at = release.tagName.size();
			// Spaces and a separator: '-', ':', '|' or a UTF-8 dash (en/em: E2 80 93 / E2 80 94).
			while (at < title.size())
			{
				const unsigned char c = (unsigned char)title[at];
				if (c == ' ' || c == '-' || c == ':' || c == '|')
					++at;
				else if (c == 0xE2 && at + 2 < title.size() && (unsigned char)title[at + 1] == 0x80 &&
					((unsigned char)title[at + 2] == 0x93 || (unsigned char)title[at + 2] == 0x94))
					at += 3;
				else
					break;
			}
			title = title.substr(at);
		}
		return title.empty() ? release.tagName : title;
	}

	void OpenUrl(const std::string& url)
	{
		if (url.empty())
			return;
		const std::wstring wide(url.begin(), url.end());
		ShellExecuteW(nullptr, L"open", wide.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
	}

	// A message in the middle of an empty area (loading, failed, nothing found).
	void CenteredMessage(LabUi::Icon icon, ImU32 iconColour, const std::string& title, const std::string& hint)
	{
		const float em = LabUi::Em();
		const ImVec2 avail = ImGui::GetContentRegionAvail();
		const float wrap = (std::min)(avail.x - 40.0f * em, 420.0f * em);
		const ImVec2 titleSize = ImGui::CalcTextSize(title.c_str(), nullptr, false, wrap);
		const ImVec2 hintSize = hint.empty() ? ImVec2(0, 0) : ImGui::CalcTextSize(hint.c_str(), nullptr, false, wrap);
		const float s = 40.0f * em;
		const float total = s + 10.0f * em + titleSize.y + (hint.empty() ? 0.0f : 6.0f * em + hintSize.y);
		const ImVec2 origin = ImGui::GetCursorScreenPos();
		float y = origin.y + (std::max)(0.0f, (avail.y - total) * 0.45f);
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ImVec2 c(origin.x + avail.x * 0.5f, y + s * 0.5f);
		draw->AddCircleFilled(c, s * 0.5f, LabUi::Field(), 32);
		LabUi::DrawIcon(draw, icon, c, 18.0f * em, iconColour);
		y += s + 10.0f * em;
		draw->AddText(nullptr, 0.0f, ImVec2(origin.x + (avail.x - titleSize.x) * 0.5f, y), LabUi::Text(), title.c_str(), nullptr, wrap);
		y += titleSize.y + 6.0f * em;
		if (!hint.empty())
			draw->AddText(nullptr, 0.0f, ImVec2(origin.x + (avail.x - hintSize.x) * 0.5f, y), LabUi::Faint(), hint.c_str(), nullptr, wrap);
		ImGui::Dummy(ImVec2(avail.x, (std::max)(1.0f, avail.y - 1.0f)));
	}
}

void ReleaseCheckerWindow::Draw()
{
	// Auto-start fetch on first open
	{
		EnterCriticalSection(&m_lock);
		const bool needsFetch = !m_fetchStarted;
		LeaveCriticalSection(&m_lock);
		if (needsFetch)
			StartFetch();
	}

	// Snapshot fetch state under lock
	FetchState fetchState;
	std::vector<Updater::GitHubRelease> releases;
	std::string fetchError;
	{
		EnterCriticalSection(&m_lock);
		fetchState = m_fetchState;
		releases = m_releases;
		fetchError = m_fetchError;
		LeaveCriticalSection(&m_lock);
	}

	// Coordinator snapshot for install progress / busy state
	Updater::UpdateUiSnapshot coordSnap = Updater::UpdateCoordinator::GetInstance().GetSnapshot();
	const bool coordinatorBusy = IsBusyState(coordSnap.state);

	LabUi::Scope look;
	const float em = LabUi::Em();
	const bool isFetching = (fetchState == FetchState::Fetching);

	// How each release compares with this install.
	Updater::SemVersion currentVersion;
	Updater::TryParseSemVersion(MOD_VERSION, currentVersion);
	std::vector<int> versionCmp(releases.size(), -2);
	int newerCount = 0;
	for (size_t i = 0; i < releases.size(); ++i)
	{
		Updater::SemVersion releaseVersion;
		if (Updater::TryParseSemVersion(releases[i].tagName, releaseVersion))
			versionCmp[i] = Updater::CompareSemVersion(releaseVersion, currentVersion);
		if (versionCmp[i] > 0 && !releases[i].draft)
			++newerCount;
	}

	// ---- the header: what this is, what you have, and Refresh
	{
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const float s = 36.0f * em;
		ImDrawList* draw = ImGui::GetWindowDrawList();
		draw->AddCircleFilled(ImVec2(p.x + s * 0.5f, p.y + s * 0.5f), s * 0.5f, LabUi::Accent(0.18f), 32);
		LabUi::DrawIcon(draw, LabUi::Icon_Download, ImVec2(p.x + s * 0.5f, p.y + s * 0.5f), 17.0f * em, LabUi::Accent());
		ImGui::Dummy(ImVec2(s, s));
		ImGui::SameLine(0.0f, 10.0f * em);
		ImGui::BeginGroup();
		ImGui::PushFont(NULL, ImGui::GetStyle().FontSizeBase * 1.2f);
		ImGui::TextUnformatted(L("BBCF Improvement Mod releases").c_str());
		ImGui::PopFont();
		std::string status;
		ImU32 statusColour = LabUi::Faint();
		if (isFetching)
			status = L("checking GitHub...");
		else if (fetchState == FetchState::Error)
		{
			status = L("could not reach GitHub");
			statusColour = LabUi::Bad();
		}
		else if (fetchState == FetchState::Loaded && !releases.empty())
		{
			if (newerCount > 0)
			{
				status = newerCount == 1 ? L("1 newer release") : FormatText(L("%d newer releases").c_str(), newerCount);
				statusColour = LabUi::Accent();
			}
			else
			{
				status = L("you are up to date");
				statusColour = LabUi::Good();
			}
		}
		ImGui::TextDisabled("%s", FormatText(L("You have %s").c_str(), MOD_VERSION).c_str());
		if (!status.empty())
		{
			ImGui::SameLine(0.0f, 6.0f * em);
			ImGui::TextDisabled("-");
			ImGui::SameLine(0.0f, 6.0f * em);
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(statusColour), "%s", status.c_str());
		}
		ImGui::EndGroup();

		const std::string refresh = L("Refresh");
		const float refreshW = 10.0f * em + 16.0f * em + 6.0f * em + ImGui::CalcTextSize(refresh.c_str()).x + 10.0f * em;
		ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - refreshW);
		ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x, p.y + (s - ImGui::GetFrameHeight()) * 0.5f));
		if (LabUi::IconTextButton("##rel_refresh", LabUi::Icon_Refresh, refresh.c_str(), false, isFetching))
			StartFetch(true);
		LabUi::ItemTip(L("Asks GitHub again for the list, skipping the copy saved at startup.").c_str());
		ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + s));
		ImGui::Dummy(ImVec2(1.0f, 4.0f * em));
	}

	// Room at the bottom for the install progress and the Close button.
	float bottomReserve = ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.y * 3.0f;
	bottomReserve += UpdateProgressWidget::EstimateHeight(coordSnap, ImGui::GetContentRegionAvail().x, false);
	const float bodyH = (std::max)(120.0f * em, ImGui::GetContentRegionAvail().y - bottomReserve);

	if (fetchState != FetchState::Loaded || releases.empty())
	{
		LabUi::BeginCard("##rel_empty", 0.0f, bodyH, -1.0f, false);
		if (isFetching || fetchState == FetchState::Idle)
			CenteredMessage(LabUi::Icon_Refresh, LabUi::Soft(), L("Fetching releases from GitHub..."), std::string());
		else if (fetchState == FetchState::Error)
			CenteredMessage(LabUi::Icon_Close, LabUi::Bad(), FormatText(L("Failed to fetch releases: %s").c_str(), fetchError.c_str()),
				L("Check your internet connection and click Refresh."));
		else
			CenteredMessage(LabUi::Icon_Question, LabUi::Soft(), L("No releases found."), std::string());
		LabUi::EndCard();
	}
	else
	{
		// Which one is open: the one picked, or the newest release if it is newer, or the
		// installed one (the releases the old list opened by itself).
		int selected = -1;
		for (size_t i = 0; i < releases.size(); ++i)
			if (!m_selectedTag.empty() && releases[i].tagName == m_selectedTag)
				selected = (int)i;
		if (selected < 0)
		{
			if (versionCmp[0] > 0)
				selected = 0;
			for (size_t i = 0; i < releases.size() && selected < 0; ++i)
				if (versionCmp[i] == 0)
					selected = (int)i;
			if (selected < 0)
				selected = 0;
			m_selectedTag = releases[selected].tagName;
		}

		// ---- the list, newest first
		const float listW = (std::min)(250.0f * em, ImGui::GetContentRegionAvail().x * 0.38f);
		ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(LabUi::Panel(LabUi::kCardAlpha)));
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6.0f * em, 6.0f * em));
		ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(6.0f * em, 3.0f * em));
		ImGui::BeginChild("##rel_list", ImVec2(listW, bodyH), ImGuiChildFlags_AlwaysUseWindowPadding);
		for (size_t i = 0; i < releases.size(); ++i)
		{
			if (DrawReleaseRow(releases[i], i, (int)i == selected, (int)StandingOf(releases[i], versionCmp[i])))
				m_selectedTag = releases[i].tagName;
		}
		ImGui::EndChild();
		ImGui::PopStyleVar(2);
		ImGui::PopStyleColor();

		// ---- the picked release: what it is, install, and its notes
		ImGui::SameLine(0.0f, 8.0f * em);
		ImGui::BeginChild("##rel_detail", ImVec2(0.0f, bodyH), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
		DrawRelease(releases[selected], (size_t)selected, versionCmp[selected] == 0, versionCmp[selected], coordinatorBusy);
		ImGui::EndChild();
	}

	// Install progress and errors, shared with the update prompt so both report identically.
	UpdateProgressWidget::Draw(coordSnap, false);

	// Manual install nested popup
	if (m_openManualPopup)
	{
		ImGui::OpenPopup("Not Compatible##manualinstall");
		m_openManualPopup = false;
	}
	ImGui::SetNextWindowBgAlpha(0.98f);
	if (ImGui::BeginPopupModal("Not Compatible##manualinstall", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
	{
		ImGui::PushTextWrapPos(ImGui::GetFontSize() * 26.0f);
		ImGui::TextUnformatted(FormatText(L("Release %s does not include an auto-updater manifest and must be installed manually.").c_str(),
			m_manualPopupTag.c_str()).c_str());
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Faint()));
		ImGui::TextUnformatted(L("Its GitHub page has the files and how to install them.").c_str());
		ImGui::PopStyleColor();
		ImGui::PopTextWrapPos();
		ImGui::Spacing();
		if (LabUi::Button(L("Go to GitHub Release").c_str(), true))
		{
			OpenUrl(m_manualPopupUrl);
			ImGui::CloseCurrentPopup();
		}
		ImGui::SameLine();
		if (LabUi::Button(L("Cancel").c_str()))
			ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
	}

	// Footer: Close on the right.
	ImGui::Spacing();
	const std::string close = L("Close");
	// The pages' button with an x, like every other dialog's way out.
	const float closeW = 10.0f * em + 16.0f * em + 6.0f * em + ImGui::CalcTextSize(close.c_str()).x + 10.0f * em;
	ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - closeW);
	if (LabUi::IconTextButton("##releases_close", LabUi::Icon_Close, close.c_str()))
	{
		ImGui::CloseCurrentPopup();
		Close();
	}
}

bool ReleaseCheckerWindow::DrawReleaseRow(const Updater::GitHubRelease& release, size_t idx, bool selected, int standingValue)
{
	const Standing standing = (Standing)standingValue;
	const float em = LabUi::Em();
	const float line = ImGui::GetTextLineHeight();
	const float w = ImGui::GetContentRegionAvail().x;
	const float h = line * 3.0f + 16.0f * em;
	ImGui::PushID((int)idx);
	const ImVec2 p = ImGui::GetCursorScreenPos();
	const bool pressed = ImGui::InvisibleButton("##rel_row", ImVec2(w, h));
	const bool hovered = ImGui::IsItemHovered();
	ImDrawList* draw = ImGui::GetWindowDrawList();
	if (selected || hovered)
		draw->AddRectFilled(p, ImVec2(p.x + w, p.y + h), selected ? LabUi::Field() : LabUi::RowHover(), 6.0f * em);
	if (selected)
		draw->AddRectFilled(ImVec2(p.x, p.y + 7.0f * em), ImVec2(p.x + 3.0f * em, p.y + h - 7.0f * em), LabUi::Accent(), 2.0f * em);

	const float x = p.x + 11.0f * em;
	const float right = p.x + w - 8.0f * em;
	float y = p.y + 7.0f * em;

	// Line 1: the tag (bold), the badges on the right.
	const std::vector<BadgeSpec> badges = BadgesOf(release, standing);
	float bx = right;
	for (int k = (int)badges.size() - 1; k >= 0; --k)
	{
		bx -= BadgeWidth(badges[k].text.c_str());
		Badge(draw, ImVec2(bx, y - 2.0f * em), badges[k].text.c_str(), badges[k].colour);
		bx -= 4.0f * em;
	}
	const ImU32 tagColour = standing == Standing::Older || standing == Standing::Unknown ? LabUi::Soft() : LabUi::Text();
	ImGui::AddTextBold(draw, ImVec2(x, y), tagColour, release.tagName.c_str());
	y += line + 3.0f * em;

	// Line 2: the title. Line 3: the date.
	const std::string title = TitleOf(release);
	LabUi::TextEllipsis(draw, ImVec2(x, y), right, title.c_str(), selected ? LabUi::Text() : LabUi::Soft());
	y += line + 2.0f * em;
	if (!release.publishedAt.empty())
		draw->AddText(ImVec2(x, y), LabUi::Faint(), ShortGitHubDate(release.publishedAt).c_str());

	if (hovered)
		ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
	ImGui::PopID();
	return pressed;
}

void ReleaseCheckerWindow::DrawRelease(const Updater::GitHubRelease& release, size_t idx,
	bool isCurrent, int versionCmp, bool coordinatorBusy)
{
	const float em = LabUi::Em();
	const bool wine = IsWineOrProton();
	const bool hasManifest = HasManifestAsset(release);
	const bool autoUpdaterOk = hasManifest && !wine;
	const Standing standing = StandingOf(release, versionCmp);
	(void)isCurrent;

	ImGui::PushID(static_cast<int>(idx));
	LabUi::BeginCard("##rel_head", 0.0f, 0.0f, 12.0f * em, false);
	{
		const std::string displayTitle = TitleOf(release);

		// The title, a link to its GitHub page.
		ImGui::PushFont(NULL, ImGui::GetStyle().FontSizeBase * 1.3f);
		const ImVec2 titleSize = ImGui::CalcTextSizeBold(displayTitle.c_str());
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		ImGui::InvisibleButton("##titlelink", ImVec2((std::max)(1.0f, (std::min)(titleSize.x, ImGui::GetContentRegionAvail().x)), titleSize.y));
		const bool hovered = ImGui::IsItemHovered();
		const bool clicked = ImGui::IsItemClicked();
		ImGui::AddTextBold(ImGui::GetWindowDrawList(), pos, hovered ? LabUi::Accent() : LabUi::Text(), displayTitle.c_str());
		if (hovered)
		{
			ImGui::GetWindowDrawList()->AddLine(ImVec2(pos.x, pos.y + titleSize.y), ImVec2(pos.x + titleSize.x, pos.y + titleSize.y), LabUi::Accent());
			ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
		}
		ImGui::PopFont();
		LabUi::ItemTip(L("Open this release on GitHub").c_str());
		if (clicked)
			OpenUrl(release.htmlUrl);

		// The tag, the full date and the badges.
		{
			std::string meta = release.tagName;
			if (!release.publishedAt.empty())
				meta += "   " + FormatGitHubDate(release.publishedAt);
			ImGui::TextDisabled("%s", meta.c_str());
			ImDrawList* draw = ImGui::GetWindowDrawList();
			for (const BadgeSpec& b : BadgesOf(release, standing))
			{
				ImGui::SameLine(0.0f, 8.0f * em);
				const ImVec2 at = ImGui::GetCursorScreenPos();
				const float bw = Badge(draw, ImVec2(at.x, at.y - 2.0f * em), b.text.c_str(), b.colour);
				ImGui::Dummy(ImVec2(bw, ImGui::GetTextLineHeight()));
			}
		}
		ImGui::Dummy(ImVec2(1.0f, 2.0f * em));

		// Whether the updater can install it here.
		{
			ImU32 colour;
			std::string text, tip;
			if (wine)
			{
				colour = LabUi::Gold();
				text = L("Auto-updates disabled under Wine/Proton.");
				tip = L("Install it by hand from its GitHub page.");
			}
			else if (autoUpdaterOk)
			{
				colour = LabUi::Good();
				text = L("Auto-updater compatible");
				tip = L("Install downloads it, checks it and restarts the game into it.");
			}
			else
			{
				colour = LabUi::Gold();
				text = L("No auto-updater manifest - manual install required");
				tip = L("This release has no file for the auto-updater; its GitHub page has the files to install by hand.");
			}
			const ImVec2 at = ImGui::GetCursorScreenPos();
			const float line = ImGui::GetTextLineHeight();
			ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(at.x + line * 0.5f, at.y + line * 0.5f), line * 0.3f, colour, 16);
			ImGui::Dummy(ImVec2(line, line));
			ImGui::SameLine(0.0f, 6.0f * em);
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(colour), "%s", text.c_str());
			LabUi::ItemTip(tip.c_str());
		}
		ImGui::Dummy(ImVec2(1.0f, 2.0f * em));

		// The actions: install (in the accent when it is an update) and the GitHub page.
		std::string installLabel;
		if (standing == Standing::Newer)
			installLabel = FormatText(L("Update to %s").c_str(), release.tagName.c_str());
		else if (standing == Standing::Installed)
			installLabel = L("Reinstall");
		else
			installLabel = FormatText(L("Install %s").c_str(), release.tagName.c_str());
		if (autoUpdaterOk)
		{
			if (LabUi::IconTextButton("##rel_install", LabUi::Icon_Download, installLabel.c_str(), standing == Standing::Newer, coordinatorBusy))
			{
				// Install here, in this window. This used to hand the job to the update prompt
				// and close itself, which threw away the list the user was browsing and moved
				// them to a window that talks about "the update" rather than the release they
				// picked. The progress block at the bottom reports it instead.
				Updater::UpdateCoordinator::GetInstance().StartInstallRelease(release);
			}
			if (coordinatorBusy)
				LabUi::ItemTip(L("An install is already running; its progress is at the bottom.").c_str());
			else if (standing == Standing::Older)
				LabUi::ItemTip(L("Goes back to this older version.").c_str());
		}
		else
		{
			// Manual install: open info popup
			if (LabUi::IconTextButton("##rel_install", LabUi::Icon_Download, installLabel.c_str(), standing == Standing::Newer))
			{
				m_manualPopupTag = release.tagName;
				m_manualPopupUrl = release.htmlUrl;
				m_openManualPopup = true;
			}
		}
		ImGui::SameLine(0.0f, 8.0f * em);
		if (LabUi::IconTextButton("##rel_github", LabUi::Icon_OpenOut, L("View on GitHub").c_str()))
			OpenUrl(release.htmlUrl);
	}
	LabUi::EndCard();

	// ---- the release notes, scrolling on their own
	ImGui::Dummy(ImVec2(1.0f, 2.0f * em));
	ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(LabUi::Row(LabUi::kCardAlpha)));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * em, 12.0f * em));
	ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 7.0f * em);
	ImGui::BeginChild("##rel_notes", ImVec2(0.0f, 0.0f), ImGuiChildFlags_AlwaysUseWindowPadding);
	if (release.body.empty())
		LabUi::Hint(L("This release has no notes.").c_str());
	else
		ImGuiMarkdown::Render(release.body);
	ImGui::EndChild();
	ImGui::PopStyleVar(2);
	ImGui::PopStyleColor();

	ImGui::PopID();
}
