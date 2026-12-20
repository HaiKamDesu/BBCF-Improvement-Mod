#include "ProfileRollbackPrompt.h"

#include "Core/Localization.h"
#include "Core/utils.h"
#include "Game/characters.h"
#include "Network/ProfileSync.h"
#include "Overlay/CharacterIcon.h"
#include "Overlay/Widget/LabUi.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

// Layout: what happened (title and one sentence), what went down (a card, a line per value,
// "before -> after" with the new number in red), then the answers as cards to pick from - each
// good backup by the date it was saved, newest first, and "keep what the server sent" last -
// and OK at the bottom middle, like the replay-uploads question.
//
// The newest good backup is selected when it opens. A drop in values that can only grow is
// almost never anything but lost progress, so restoring is what fixes it; and an OK pressed
// without reading then restores the real profile, while the other default would make the
// damaged one the new backup and never ask again.

namespace
{
	bool g_open = false;
	int g_serial = 0;
	int g_selection = 0;   // index into backups, or -1 = keep

	constexpr int kMaxDropLines = 8;

	std::string Thousands(uint64_t value)
	{
		std::string digits = std::to_string(value);
		std::string out;
		const int n = static_cast<int>(digits.size());
		for (int i = 0; i < n; ++i)
		{
			out += digits[i];
			if ((n - i - 1) % 3 == 0 && i != n - 1)
				out += ',';
		}
		return out;
	}

	// An icon the height of a text line, then the rest of the line follows on it.
	void LineIcon(LabUi::Icon icon, ImU32 colour, float size)
	{
		const ImVec2 at = ImGui::GetCursorScreenPos();
		const float h = ImGui::GetFrameHeight();
		LabUi::DrawIcon(ImGui::GetWindowDrawList(), icon, ImVec2(at.x + size * 0.5f, at.y + h * 0.5f), size, colour);
		ImGui::Dummy(ImVec2(size, h));
		ImGui::SameLine();
	}

	// One value that went down: who (character portrait, or the whole profile), what, and
	// "before -> after" at the right edge with the new number in red.
	void DropLine(const ProfileSync::RollbackDrop& drop)
	{
		const float em = LabUi::Em();
		const float h = ImGui::GetTextLineHeight() + 6.0f * em;
		const ImVec2 at = ImGui::GetCursorScreenPos();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const float iconW = h * 1.1f;
		if (drop.character >= 0)
		{
			CharacterIcon::Draw(draw, drop.character, at, ImVec2(at.x + iconW, at.y + h));
		}
		else
		{
			LabUi::DrawIcon(draw, LabUi::Icon_Person, ImVec2(at.x + iconW * 0.5f, at.y + h * 0.5f), h * 0.7f, LabUi::Soft());
		}
		const float textY = at.y + (h - ImGui::GetTextLineHeight()) * 0.5f;
		const std::string who = drop.character >= 0 ? getCharacterNameByIndexA(drop.character) : L("Whole profile");
		float x = at.x + iconW + 8.0f * em;
		draw->AddText(ImVec2(x, textY), LabUi::Text(), who.c_str());
		x += (std::max)(ImGui::CalcTextSize(who.c_str()).x + 8.0f * em, 96.0f * em);
		const std::string what = ProfileSync::RollbackCounterName(drop.counter);
		draw->AddText(ImVec2(x, textY), LabUi::Soft(), what.c_str());

		const std::string before = Thousands(drop.before);
		const std::string after = Thousands(drop.after);
		const char* arrow = "  \xE2\x86\x92  ";
		const float right = at.x + ImGui::GetContentRegionAvail().x;
		const float afterW = ImGui::CalcTextSize(after.c_str()).x;
		const float arrowW = ImGui::CalcTextSize(arrow).x;
		const float beforeW = ImGui::CalcTextSize(before.c_str()).x;
		draw->AddText(ImVec2(right - afterW, textY), LabUi::Bad(), after.c_str());
		draw->AddText(ImVec2(right - afterW - arrowW, textY), LabUi::Faint(), arrow);
		draw->AddText(ImVec2(right - afterW - arrowW - beforeW, textY), LabUi::Text(), before.c_str());
		ImGui::Dummy(ImVec2(ImGui::GetContentRegionAvail().x, h));
	}

	// One answer to pick: a round mark, a name, a faint line under it, and an optional tag at the
	// right. The whole card is the button; the picked one is outlined in the accent colour.
	bool ChoiceCard(const char* id, bool selected, const char* name, const char* detail, const char* tag, ImU32 tagColour)
	{
		const float em = LabUi::Em();
		const float pad = 10.0f * em;
		const float height = pad * 2.0f + ImGui::GetTextLineHeight() * 2.0f + 4.0f * em;
		LabUi::BeginCard(id, 0.0f, height, pad);
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ImVec2 at = ImGui::GetCursorScreenPos();
		const float r = 7.0f * em;
		const ImVec2 c(at.x + r, at.y + ImGui::GetTextLineHeight() * 0.5f + 1.0f * em);
		draw->AddCircle(c, r, selected ? LabUi::Accent() : LabUi::Faint(), 24, 1.5f * em);
		if (selected)
			draw->AddCircleFilled(c, r * 0.5f, LabUi::Accent(), 24);
		const float textX = at.x + r * 2.0f + 10.0f * em;
		draw->AddText(ImVec2(textX, at.y), selected ? LabUi::Text() : LabUi::Soft(), name);
		draw->AddText(ImVec2(textX, at.y + ImGui::GetTextLineHeight() + 4.0f * em), LabUi::Faint(), detail);
		if (tag != nullptr)
		{
			const ImVec2 ts = ImGui::CalcTextSize(tag);
			const float right = at.x + ImGui::GetContentRegionAvail().x;
			const ImVec2 pMin(right - ts.x - 14.0f * em, at.y - 2.0f * em);
			const ImVec2 pMax(right, at.y + ts.y + 2.0f * em);
			const ImVec4 tc = ImGui::ColorConvertU32ToFloat4(tagColour);
			draw->AddRectFilled(pMin, pMax, ImGui::ColorConvertFloat4ToU32(ImVec4(tc.x, tc.y, tc.z, 0.18f)), (pMax.y - pMin.y) * 0.5f);
			draw->AddText(ImVec2(pMin.x + 7.0f * em, at.y), tagColour, tag);
		}
		ImGui::Dummy(ImVec2(1.0f, ImGui::GetTextLineHeight() * 2.0f + 4.0f * em));
		LabUi::EndCard();
		const bool clicked = LabUi::LastCardClicked();
		if (selected)
		{
			ImGui::GetWindowDrawList()->AddRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), LabUi::Accent(), 7.0f * em, 0, 1.5f * em);
		}
		return clicked;
	}
}

namespace ProfileRollbackPrompt
{
bool PromptOpen()
{
	return g_open;
}

void Draw()
{
	ProfileSync::RollbackQuestion question;
	const char* id = "##profilerollback";
	g_open = ProfileSync::PendingRollbackQuestion(&question);
	if (!g_open)
	{
		// Answered elsewhere (a test command): close the popup instead of leaving it on the stack.
		if (ImGui::IsPopupOpen(ImGui::GetID(id), ImGuiPopupFlags_AnyPopupLevel) && ImGui::BeginPopupModal(id))
		{
			ImGui::CloseCurrentPopup();
			ImGui::EndPopup();
		}
		return;
	}
	if (question.serial != g_serial)
	{
		g_serial = question.serial;
		g_selection = question.backups.empty() ? -1 : 0;
	}

	// Another modal first (a start-up question, Settings). Two modals that both OpenPopup every
	// frame evict each other at level 0, so neither ever draws (WindowContainer.h,
	// ShouldDeferExclusivePopup); the sync simply waits until that one is answered.
	{
		const ImGuiContext& g = *ImGui::GetCurrentContext();
		const ImGuiID mine = ImGui::GetID(id);
		for (const ImGuiPopupData& popup : g.OpenPopupStack)
		{
			if (popup.PopupId != mine && popup.Window != nullptr && (popup.Window->Flags & ImGuiWindowFlags_Modal) != 0)
				return;
		}
	}

	ImGuiIO& io = ImGui::GetIO();
	io.MouseDrawCursor = true;   // the network screen has no pointer of its own
	LabUi::Scope look;
	const float em = LabUi::Em();
	if (!ImGui::IsPopupOpen(ImGui::GetID(id), ImGuiPopupFlags_AnyPopupLevel))
		ImGui::OpenPopup(id);

	// Fixed width, height fitted to the content, centred every frame (docs/ImGuiModalCentering.md).
	const float width = (std::min)(560.0f * em, io.DisplaySize.x * 0.9f);
	ImGui::SetNextWindowSize(ImVec2(width, 0.0f), ImGuiCond_Always);
	ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f * em, 16.0f * em));
	{ ImVec4 bg = ImGui::ColorConvertU32ToFloat4(LabUi::Panel()); bg.w = 0.98f; ImGui::PushStyleColor(ImGuiCol_PopupBg, bg); }
	ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, ImVec4(0, 0, 0, 0.45f));
	const bool open = ImGui::BeginPopupModal(id, nullptr,
		ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
		ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings);
	ImGui::PopStyleColor(2);
	ImGui::PopStyleVar(2);
	if (!open)
		return;

	// ---- What happened ----
	LineIcon(LabUi::Icon_Reset, LabUi::Bad(), 22.0f * em);
	ImGui::PushFont(nullptr, ImGui::GetFontSize() * 1.35f);
	ImGui::AlignTextToFramePadding();
	ImGui::TextUnformatted(L("Your network profile looks wiped or rolled back").c_str());
	ImGui::PopFont();
	ImGui::Dummy(ImVec2(0.0f, 2.0f * em));
	ImGui::PushTextWrapPos(0.0f);
	ImGui::TextUnformatted(FormatText(L("The profile the server just sent has lower numbers than your backup from %s. These numbers only ever go up, so progress was lost on the server or changed outside the game.").c_str(),
		question.referenceWhen.c_str()).c_str());
	ImGui::PopTextWrapPos();
	ImGui::Dummy(ImVec2(0.0f, 4.0f * em));

	// ---- What went down ----
	LabUi::BeginCard("##drops", 0.0f, 0.0f, 10.0f * em, false);
	LabUi::CardTitle(L("What went down").c_str());
	// Match counts first (whole profile, then each character, most played first): they say
	// what was lost in the fewest lines. Wins, streaks and the score follow if there is room.
	std::vector<const ProfileSync::RollbackDrop*> lines;
	for (int pass = 0; pass < 3; ++pass)
	{
		for (const ProfileSync::RollbackDrop& drop : question.drops)
		{
			const bool matches = drop.counter == ProfileSync::Counter_RankedMatches ||
				drop.counter == ProfileSync::Counter_PlayerMatches || drop.counter == ProfileSync::Counter_OtherMatches;
			const int want = !matches ? 2 : drop.character < 0 ? 0 : 1;
			if (want == pass)
				lines.push_back(&drop);
		}
	}
	const int shown = (std::min)(static_cast<int>(lines.size()), kMaxDropLines);
	for (int i = 0; i < shown; ++i)
		DropLine(*lines[i]);
	if (static_cast<int>(question.drops.size()) > shown)
	{
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Faint()));
		ImGui::TextUnformatted(FormatText(L("and %d more (all of them are in BBCF_IM\\DCodeIncidents.log)").c_str(),
			static_cast<int>(question.drops.size()) - shown).c_str());
		ImGui::PopStyleColor();
	}
	LabUi::EndCard();
	ImGui::Dummy(ImVec2(0.0f, 4.0f * em));

	// ---- The answers ----
	ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Faint()));
	ImGui::TextUnformatted(L("What do you want to do?").c_str());
	ImGui::PopStyleColor();
	for (int i = 0; i < static_cast<int>(question.backups.size()); ++i)
	{
		const ProfileSync::RollbackBackup& backup = question.backups[i];
		const std::string name = FormatText(L("Restore the backup from %s").c_str(), backup.when.c_str());
		const std::string detail = FormatText(L("%s ranked matches, %s player matches").c_str(),
			Thousands(backup.rankedMatches).c_str(), Thousands(backup.playerMatches).c_str());
		char cardId[32];
		snprintf(cardId, sizeof(cardId), "##backup%d", i);
		if (ChoiceCard(cardId, g_selection == i, name.c_str(), detail.c_str(),
				backup.newest ? L("newest").c_str() : nullptr, LabUi::Good()))
			g_selection = i;
	}
	if (ChoiceCard("##keep", g_selection < 0, L("Keep what the server sent").c_str(),
			L("Nothing is uploaded. Your backups stay on this PC.").c_str(), nullptr, 0))
		g_selection = -1;

	ImGui::Dummy(ImVec2(0.0f, 2.0f * em));
	LabUi::Hint(g_selection >= 0
		? L("Restoring uploads that backup to the profile server, the same way the game saves after a match. Matches played after it was saved are not in it. What the server sent is kept in the 'replaced' folder of BBCF_IM\\ProfileBackup.").c_str()
		: L("The game goes on with the profile the server sent, and it becomes your backup. You will not be asked about this again.").c_str());
	if (question.test)
	{
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Gold()));
		ImGui::TextUnformatted("Test preview: answering only logs what would happen.");
		ImGui::PopStyleColor();
	}

	// ---- OK, bottom middle ----
	ImGui::Dummy(ImVec2(0.0f, 4.0f * em));
	const float okW = 140.0f * em;
	ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (ImGui::GetContentRegionAvail().x - okW) * 0.5f);
	const ImVec4 a = ImGui::ColorConvertU32ToFloat4(LabUi::Accent());
	ImGui::PushStyleColor(ImGuiCol_Button, a);
	ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4((std::min)(a.x * 1.15f, 1.0f), (std::min)(a.y * 1.15f, 1.0f), (std::min)(a.z * 1.15f, 1.0f), a.w));
	ImGui::PushStyleColor(ImGuiCol_ButtonActive, a);
	ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
	const bool ok = ImGui::Button(L("OK").c_str(), ImVec2(okW, ImGui::GetFrameHeight() + 4.0f * em));
	ImGui::PopStyleColor(4);
	if (ok)
	{
		ProfileSync::AnswerRollback(g_selection);
		g_open = false;
		ImGui::CloseCurrentPopup();
	}
	ImGui::EndPopup();
}
}
