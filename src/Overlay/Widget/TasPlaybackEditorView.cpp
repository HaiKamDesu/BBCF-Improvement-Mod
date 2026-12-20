#include "TasPlaybackEditorView.h"

#include "Core/Localization.h"
#include "Core/utils.h"
#include "Overlay/imgui_utils.h"
#include "Overlay/Widget/LabUi.h"

#include <algorithm>

namespace {
const ImVec4 kColWarn(1.00f, 0.76f, 0.30f, 1.00f);
}

bool TasPlaybackEditorView::OpenCfSlot(int slot) {
	if (!m_document.OpenCfSlot(slot)) {
		return false;
	}
	m_list.ClearSelection();
	// Nothing moves the cursor here but the user clicking a row, so following it is a
	// control that could never do anything.
	m_list.SetFollowPlayhead(false);
	m_status.clear();
	return true;
}

bool TasPlaybackEditorView::OpenBuffer(const std::string& name, const std::vector<char>& frames, bool facingLeft) {
	if (!m_document.OpenBuffer(name, frames, facingLeft)) {
		return false;
	}
	m_list.ClearSelection();
	m_list.SetFollowPlayhead(false);
	m_status.clear();
	return true;
}

void TasPlaybackEditorView::Close() {
	m_closeAfterRevert = false;
	m_document.Close();
	m_list.ClearSelection();
	m_status.clear();
}

void TasPlaybackEditorView::DrawSourceBar() {
	const float em = LabUi::Em();
	LabUi::BeginCard("##pb_source", 0.0f, 0.0f, -1.0f, false);
	ImGui::AlignTextToFramePadding();
	if (m_document.GetSource() == TasPlaybackDocument::Source::CfSlot) {
		// Every slot one click away: what used to be a "which slot?" question before the editor.
		ImGui::TextDisabled("%s", L("Recording slot").c_str());
		ImGui::SameLine(0.0f, 10.0f * em);
		const std::string labels[4] = { "1", "2", "3", "4" };
		for (int i = 0; i < 4; ++i) {
			if (i > 0) ImGui::SameLine(0.0f, 4.0f * em);
			const bool on = m_document.GetCfSlot() == i + 1;
			ImGui::PushID(i);
			const float side = ImGui::GetFrameHeight();
			const ImVec2 p = ImGui::GetCursorScreenPos();
			const bool pressed = ImGui::InvisibleButton("##slot", ImVec2(side * 1.4f, side));
			const bool hovered = ImGui::IsItemHovered();
			ImDrawList* draw = ImGui::GetWindowDrawList();
			draw->AddRectFilled(p, ImVec2(p.x + side * 1.4f, p.y + side), on ? LabUi::Accent() : hovered ? LabUi::FieldHover() : LabUi::Field(), 5.0f * em);
			const ImVec2 ts = ImGui::CalcTextSize(labels[i].c_str());
			draw->AddText(ImVec2(p.x + (side * 1.4f - ts.x) * 0.5f, p.y + (side - ts.y) * 0.5f), on ? LabUi::Text() : LabUi::Soft(), labels[i].c_str());
			if (hovered) ImGui::SetTooltip("%s", FormatText(L("Edit slot %d").c_str(), i + 1).c_str());
			if (pressed && !on) {
				// Switching slot is a fresh read, so anything unsaved is gone; say so rather
				// than carrying half of one recording into another (copy and paste carries frames).
				m_status = m_document.IsDirty()
					? L("Unsaved changes to the previous slot were discarded.")
					: std::string();
				m_document.OpenCfSlot(i + 1);
				m_list.ClearSelection();
			}
			ImGui::PopID();
		}
	} else {
		ImGui::TextDisabled("%s", L("Editing").c_str());
		ImGui::SameLine();
		ImGui::TextUnformatted(m_document.GetSourceName().c_str());
	}
	const float side = ImGui::GetFrameHeight();
	LabUi::SameLineRight(side);
	if (LabUi::IconButton("##pb_reload", LabUi::Icon_Refresh, side, LabUi::Soft(),
			m_document.GetSource() == TasPlaybackDocument::Source::CfSlot
			? L("Throws away unsaved edits and reads the recording again.").c_str()
			: L("Throws away every edit made since this editor was opened.").c_str(), false)) {
		m_document.Reload();
		m_list.ClearSelection();
		m_status = L("Re-read from the game.");
	}

	// Which way the recorded side was facing. Playback mirrors left and right when the
	// character it is driving disagrees with this, so it is part of the recording, not a
	// display option.
	ImGui::AlignTextToFramePadding();
	ImGui::TextDisabled("%s", L("Recorded facing").c_str());
	ImGui::SameLine(0.0f, 10.0f * em);
	const std::string left = L("Left"), right = L("Right");
	const char* sides[] = { left.c_str(), right.c_str() };
	int facing = m_document.FacingLeft() ? 0 : 1;
	if (LabUi::Segment("##pb_facing", sides, 2, &facing)) {
		m_document.SetFacingLeft(facing == 0);
	}
	LabUi::ItemTip(L("Use this when a recording plays back mirrored: it was made on the other side of the screen.").c_str());
	ImGui::SameLine(0.0f, 14.0f * em);
	ImGui::AlignTextToFramePadding();   // on the same line as the Left/Right buttons, centred with them
	ImGui::TextDisabled("%s", FormatText(L("%u frames (%.1f s)").c_str(), static_cast<unsigned int>(m_document.FrameCount()),
		m_document.FrameCount() / 60.0).c_str());

	if (m_document.IsBorrowedSlot()) {
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Gold()));
		ImGui::TextWrapped("%s", FormatText(
			L("Slot %d is on loan to the playback library right now. It holds runtime data, not what you recorded - editing and saving still apply to the contents that get put back.").c_str(),
			m_document.GetCfSlot()).c_str());
		ImGui::PopStyleColor();
	}
	LabUi::EndCard();
}

TasPlaybackEditorView::Outcome TasPlaybackEditorView::Draw(float listHeight) {
	if (m_closeAfterRevert) {
		// Cancel: the original went back (and, live, was applied) on the previous frame.
		m_closeAfterRevert = false;
		return Outcome::Closed;
	}
	if (!m_document.IsOpen()) {
		ImGui::TextDisabled("%s", L("Nothing is open for editing.").c_str());
		return LabUi::Button(L("Close").c_str()) ? Outcome::Closed : Outcome::None;
	}

	const float em = LabUi::Em();
	Outcome outcome = Outcome::None;

	DrawSourceBar();

	// Measured rather than given as a negative height: a host can be auto-fitting its
	// content, where "everything but the footer" resolves to nothing at all.
	// The footer's height as drawn last frame (it wraps with the window's width); a guess the
	// first time. A guess kept too big left dead space under the footer.
	const float footerHeight = m_footerHeight > 0.0f ? m_footerHeight
		: ImGui::GetFrameHeightWithSpacing() * 2.0f + ImGui::GetTextLineHeightWithSpacing() * 2.0f + 12.0f * em;
	const float height = listHeight > 0.0f
		? listHeight
		: (std::max)(200.0f, ImGui::GetContentRegionAvail().y - footerHeight);

	ImGui::BeginChild("##playback_frames", ImVec2(0.0f, height), false);
	m_list.Draw(m_document, false);
	ImGui::EndChild();
	const float footerTop = ImGui::GetCursorPosY();

	// Copy and paste, between slots too.
	if (TasFrameListView::ClipboardFrames() > 0) {
		const std::string& from = TasFrameListView::ClipboardSource();
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
		ImGui::TextWrapped("%s", (from.empty()
			? FormatText(L("Copied: %u frame(s). Ctrl+V pastes them after the selection (or at the end).").c_str(),
				static_cast<unsigned int>(TasFrameListView::ClipboardFrames()))
			: FormatText(L("Copied: %u frame(s) from %s. Ctrl+V pastes them after the selection (or at the end).").c_str(),
				static_cast<unsigned int>(TasFrameListView::ClipboardFrames()), from.c_str())).c_str());
		ImGui::PopStyleColor();
	} else {
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
		ImGui::TextWrapped("%s", L("Ctrl+C copies the selected frames (all of them when none are selected); Ctrl+V pastes them, in this slot or another.").c_str());
		ImGui::PopStyleColor();
	}

	// Live: whatever changed this frame (a retyped frame, an insert, a trim, an undo, a paste)
	// is saved now, before the footer reads the dirty state.
	if (m_live && m_document.IsDirty() && m_document.Save()) {
		m_status = L("Applied.");
		outcome = Outcome::Saved;
	}

	const bool dirty = m_document.IsDirty();
	const bool writesThrough = m_document.GetSource() == TasPlaybackDocument::Source::CfSlot;
	const bool changed = m_document.DiffersFromOriginal();

	LabUi::BeginCard("##pb_footer", 0.0f, 0.0f, -1.0f, false);
	if (LabUi::Button(L("Trim").c_str())) {
		m_document.Trim();
		m_list.ClearSelection();
		m_status = L("Trailing idle frames removed.");
	}
	LabUi::ItemTip(L("Drops the idle frames off the end of the recording. Undoable like any other edit.").c_str());
	ImGui::SameLine(0.0f, 6.0f * em);
	if (LabUi::Button(L("Revert changes").c_str(), false, !changed)) {
		m_document.RestoreOriginal();
		m_list.ClearSelection();
		m_status = m_live ? L("Back to how it was when you opened it.") : L("Back to how it was when you opened it. Save to keep that.");
	}
	LabUi::ItemTip(L("Puts the recording back the way it was when this editor opened, even after saving or applying. Ctrl+Z undoes the revert.").c_str());
	if (m_liveAllowed) {
		ImGui::SameLine(0.0f, 14.0f * em);
		LabUi::Switch("##pb_live", &m_live);
		ImGui::SameLine(0.0f, 6.0f * em);
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(L("Apply as I edit").c_str());
		LabUi::ItemTip(L("Each change is used right away, so you can keep this open and try the recording in game between edits. Ctrl+Z still undoes, and the undo is applied too. Off: changes wait for Save.").c_str());
	}

	// The right end: how to leave.
	std::vector<std::string> right;
	if (m_live) { right = { L("Cancel"), L("Done") }; }
	else { right = { L("Save"), dirty ? L("Discard and close") : L("Close") }; }
	float w = 0.0f;
	for (const std::string& r : right) w += ImGui::CalcTextSize(r.c_str()).x + 24.0f * em + 6.0f * em;
	LabUi::SameLineRight(w - 6.0f * em);
	if (m_live) {
		if (LabUi::Button(right[0].c_str())) {
			if (changed) {
				m_document.RestoreOriginal();
				if (m_document.Save()) {
					outcome = Outcome::Saved;   // the host applies the original this frame
				}
				m_closeAfterRevert = true;
			} else {
				outcome = Outcome::Closed;
			}
		}
		LabUi::ItemTip(L("Puts the recording back the way it was when this editor opened, then closes.").c_str());
		ImGui::SameLine(0.0f, 6.0f * em);
		if (LabUi::Button(right[1].c_str(), true)) {
			outcome = Outcome::Closed;
		}
		LabUi::ItemTip(L("Keeps the changes (they are already applied) and closes.").c_str());
	} else {
		if (LabUi::Button(right[0].c_str(), true, !dirty && writesThrough)) {
			if (m_document.Save()) {
				m_status = L("Saved.");
				outcome = Outcome::Saved;
			}
		}
		LabUi::ItemTip(writesThrough
			? L("Writes these frames back into the recording slot.").c_str()
			: (m_liveAllowed ? L("Writes these frames into the action.").c_str()
				: L("Keeps these frames for the dialog that opened this editor. Nothing is written until you save there too.").c_str()));
		ImGui::SameLine(0.0f, 6.0f * em);
		if (LabUi::Button(right[1].c_str())) {
			outcome = Outcome::Closed;
		}
	}
	if (dirty) {
		ImGui::TextColored(kColWarn, "%s", L("Unsaved changes.").c_str());
	} else if (!m_status.empty()) {
		ImGui::TextDisabled("%s", m_status.c_str());
	}
	LabUi::EndCard();
	m_footerHeight = ImGui::GetCursorPosY() - footerTop;

	return outcome;
}
