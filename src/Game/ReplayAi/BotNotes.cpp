#include "ReplaySim.h"
#include "BotNotes.h"

// Dev and tester builds only (BBCF_DEV_TOOLS, BBCF_TESTER_BUILD): notes are how a tester reports
// what a bot got wrong.

#include "BotRuntime.h"
#include "Core/HotkeyManager.h"
#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Core/Localization.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/imgui_utils.h"
#include "Network/TestLink.h"

#include <imgui.h>

#include <Windows.h>
#include <algorithm>
#include <cstdio>
#include <string>

namespace BotNotes
{
namespace
{
	bool g_open = false;
	bool g_focus = false;
	bool g_wasFrozen = false;
	bool g_froze = false;          // this note froze the game
	BotRuntime::Moment g_moment;   // taken at Ctrl+C: the note belongs to that moment, not to Save
	char g_text[1024] = {};

	// Note replays (2026-11-28, Kam): a match with a note in it keeps its replay. The game writes its replays into
	// Save\Replay\replayNN.dat, a ring that new matches overwrite; once the newest one there is younger than the
	// first note of the match (the match ended and was saved), it is copied to ReplayAI\NoteReplays with a .txt of
	// the notes, so the moment can be played again later with a bot in the same seat (D:\Temp\tc\note_exam.py).
	std::string Utf8(const std::wstring& w);
	bool g_replayPending = false;
	FILETIME g_pendingSince = {};
	std::string g_pendingNotes;          // the .txt beside the copy: one line per note of the match
	unsigned long long g_lastScanMs = 0;

	void KeepNoteReplay()
	{
		// a recorded Ghost Bot match is still being fixed in place (ReplaySim): copy it only once that is done
		if (!g_replayPending || GetTickCount64() - g_lastScanMs < 2000 || ReplaySim::BotMatchFixPending())
			return;
		g_lastScanMs = GetTickCount64();
		WIN32_FIND_DATAW fd;
		const std::wstring dir = GamePathW(L"Save\\Replay\\");
		HANDLE h = FindFirstFileW((dir + L"replay*.dat").c_str(), &fd);
		if (h == INVALID_HANDLE_VALUE)
			return;
		std::wstring newest;
		FILETIME newestTime = g_pendingSince;
		do
		{
			if (CompareFileTime(&fd.ftLastWriteTime, &newestTime) > 0)
			{
				newestTime = fd.ftLastWriteTime;
				newest = fd.cFileName;
			}
		} while (FindNextFileW(h, &fd));
		FindClose(h);
		if (newest.empty())
			return;   // not saved yet (the match is still on)
		SYSTEMTIME t;
		FileTimeToSystemTime(&newestTime, &t);
		const std::wstring out = GamePathW(L"BBCF_IM\\ReplayAI\\NoteReplays");
		CreateDirectoryW(out.c_str(), nullptr);
		wchar_t name[64];
		swprintf_s(name, L"\\%04d%02d%02d-%02d%02d%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
		const std::wstring base = out + name;
		const BOOL ok = CopyFileW((dir + newest).c_str(), (base + L".dat").c_str(), TRUE);
		FILE* f = nullptr;
		if (ok && _wfopen_s(&f, (base + L".txt").c_str(), L"wb") == 0 && f)
		{
			fprintf(f, "replay %s\n%s", Utf8(newest).c_str(), g_pendingNotes.c_str());
			fclose(f);
		}
		LOG(1, "[BotNotes] kept the noted match's replay %s as NoteReplays%s.dat (%s)\n", Utf8(newest).c_str(), Utf8(name).c_str(), ok ? "ok" : "copy failed");
		g_replayPending = false;
		g_pendingNotes.clear();
	}

	bool AnyBotPlaying()
	{
		for (int b = 0; b < 2; ++b)
			if (BotRuntime::GetStatus(b).state == BotRuntime::State_Playing)
				return true;
		return false;
	}

	std::string Utf8(const std::wstring& w)
	{
		if (w.empty())
			return std::string();
		const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
		std::string s(n, '\0');
		WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
		return s;
	}

	// notes.txt: one line per note, tab separated: time, mark, bot, fight log (rows so far), note.
	void Save()
	{
		std::string note = g_text;
		for (char& c : note)
			if (c == '\n' || c == '\r' || c == '\t')
				c = ' ';
		if (note.find_first_not_of(' ') == std::string::npos)
			return;
		const int mark = g_moment.mark;
		BotRuntime::MarkFightLog(g_moment, note);
		const std::wstring folder = GamePathW(L"BBCF_IM\\ReplayAI\\Logs");
		CreateDirectoryW(GamePathW(L"BBCF_IM\\ReplayAI").c_str(), nullptr);
		CreateDirectoryW(folder.c_str(), nullptr);
		FILE* f = nullptr;
		if (_wfopen_s(&f, (folder + L"\\notes.txt").c_str(), L"ab") != 0 || !f)
			return;
		// The date and clock of the Ctrl+C, and each bot's fight log row then.
		SYSTEMTIME t;
		GetLocalTime(&t);
		for (int b = 0; b < 2; ++b)
		{
			const BotRuntime::Status st = BotRuntime::GetStatus(b);
			if (st.state != BotRuntime::State_Playing)
				continue;
			const std::wstring& log = g_moment.log[b];
			fprintf(f, "%04d-%02d-%02d %02d:%02d:%02d\tmark %d\t%s (bot %d)\t%s row %d\t%s\n", t.wYear, t.wMonth, t.wDay, g_moment.hour,
				g_moment.minute, g_moment.second, mark, st.botName.c_str(), b,
				log.empty() ? "(no fight log: create BBCF_IM\\ReplayAI\\Logs)" : Utf8(log).c_str(), g_moment.rows[b], note.c_str());
			char line[1400];
			snprintf(line, sizeof(line), "mark %d\tbot %d\t%s\t%s row %d\t%s\n", mark, b, st.botName.c_str(), Utf8(log).c_str(), g_moment.rows[b], note.c_str());
			g_pendingNotes += line;
		}
		fclose(f);
		LOG(1, "[BotNotes] note %d saved\n", mark);
		if (!g_replayPending)
		{
			// the replay written after this note is this match's
			SYSTEMTIME now;
			GetSystemTime(&now);
			SystemTimeToFileTime(&now, &g_pendingSince);
			g_replayPending = true;
		}
	}

	void Close()
	{
		g_open = false;
		if (g_froze)
			g_gameVals.isFrameFrozen = g_wasFrozen;
		g_froze = false;
	}
}

bool IsOpen() { return g_open; }

bool SaveNoteNow(const char* text)
{
	if (g_open || !AnyBotPlaying() || !text)
		return false;
	g_moment = BotRuntime::TakeMoment();
	strncpy_s(g_text, text, _TRUNCATE);
	Save();
	g_text[0] = '\0';
	return true;
}

void Draw()
{
#if !defined(BBCF_DEV_TOOLS) && !defined(BBCF_TESTER_BUILD)
	return;   // dev and tester builds only
#endif
	KeepNoteReplay();
#ifdef BBCF_DEV_TOOLS
	// "botnote.ui": the note box without a bot fight, for screenshots of it (TestLink copies).
	static bool s_registered = false;
	if (!s_registered && TestLink::TestCopy())
	{
		s_registered = true;
		TestLink::RegisterCommand("botnote.ui", [](const std::string&) {
			g_open = true;
			g_focus = true;
			g_froze = false;
			g_text[0] = '\0';
		});
	}
#endif
	const bool playing = AnyBotPlaying();
	if (!playing && !g_open)
		return;
	// In a bot fight Ctrl+C writes a note, not a lobby link (there is no lobby to link).
	HotkeyManager::Claim(HotkeyManager::Hotkey_CopyLobbyLink);
	if (!g_open && ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_C))
	{
		g_open = true;
		g_focus = true;
		g_text[0] = '\0';
		g_moment = BotRuntime::TakeMoment();
		// Hold the moment while it is written down - unless a side driver plays bot 0 (BotRuntime.h):
		// then the match goes on and the note keeps the moment of the press.
		BotRuntime::SideDriver* driver = BotRuntime::GetSideDriver();
		g_froze = !(driver && driver->Active());
		if (g_froze)
		{
			g_wasFrozen = g_gameVals.isFrameFrozen;
			g_gameVals.isFrameFrozen = true;
		}
	}
	if (!g_open)
		return;

	// The mod's dialog look (2026-12-16 restyle): no title bar; a header with the mark, the
	// title and the question; the text box; the keys; Cancel and Save at the bottom right.
	LabUi::Scope look;
	const float em = LabUi::Em();
	ImGuiViewport* vp = ImGui::GetMainViewport();
	ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.3f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	ImGui::SetNextWindowSize(ImVec2(440.0f * em, 0), ImGuiCond_Always);
	ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 9.0f * em);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * em, 12.0f * em));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
	ImGui::PushStyleColor(ImGuiCol_WindowBg, ImGui::ColorConvertU32ToFloat4(LabUi::Panel()));
	const bool visible = ImGui::Begin("Note for this moment##botnote", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse
		| ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize);
	ImGui::PopStyleColor();
	ImGui::PopStyleVar(4);
	if (visible)
	{
		ImDrawList* draw = ImGui::GetWindowDrawList();
		bool cancel = false;
		// Header.
		{
			const float side = 30.0f * em;
			const float closeSide = 22.0f * em;
			const ImVec2 p = ImGui::GetCursorScreenPos();
			const float right = p.x + ImGui::GetContentRegionAvail().x;
			const float lineH = ImGui::GetTextLineHeight();
			draw->AddCircleFilled(ImVec2(p.x + side * 0.5f, p.y + side * 0.5f), side * 0.5f, LabUi::Field(), 32);
			LabUi::DrawIcon(draw, LabUi::Icon_Edit, ImVec2(p.x + side * 0.5f, p.y + side * 0.5f), 14.0f * em, LabUi::Gold());
			const float tx = p.x + side + 10.0f * em;
			const float ty = p.y + (side - lineH * 2.0f - 2.0f * em) * 0.5f;
			LabUi::TextEllipsis(draw, ImVec2(tx, ty), right - closeSide - 8.0f * em, L("Note for this moment").c_str(), LabUi::Text());
			LabUi::TextEllipsis(draw, ImVec2(tx, ty + lineH + 2.0f * em), right - closeSide - 8.0f * em,
				g_froze ? L("The match is held while you write.").c_str() : L("The match goes on meanwhile.").c_str(), LabUi::Faint());
			ImGui::SetCursorScreenPos(ImVec2(right - closeSide, p.y + (side - closeSide) * 0.5f));
			if (LabUi::IconButton("##note_close", LabUi::Icon_Close, closeSide, LabUi::Soft(), L("Cancel").c_str(), false))
				cancel = true;
			ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + side));
			ImGui::Dummy(ImVec2(0.0f, 6.0f * em));
		}
		ImGui::TextUnformatted(L("What looked wrong here, and why?").c_str());
		if (g_focus)
		{
			ImGui::SetKeyboardFocusHere();
			g_focus = false;
		}
		const bool enter = ImGui::InputTextMultiline("##note", g_text, sizeof(g_text), ImVec2(-1, ImGui::GetTextLineHeight() * 5 + 10.0f * em),
			ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CtrlEnterForNewLine);
		// The keys, as keycaps.
		const auto key = [&](const char* cap, const char* what)
		{
			LabUi::KeyTag(cap);
			ImGui::SameLine(0.0f, 4.0f * em);
			ImGui::AlignTextToFramePadding();
			ImGui::TextDisabled("%s", what);
			ImGui::SameLine(0.0f, 12.0f * em);
		};
		key("Enter", L("saves").c_str());
		key("Esc", L("cancels").c_str());
		key("Ctrl+Enter", L("new line").c_str());
		ImGui::NewLine();
		ImGui::Dummy(ImVec2(0.0f, 2.0f * em));
		const std::string cancelText = L("Cancel");
		const std::string saveText = L("Save");
		const float buttonsW = ImGui::ButtonWidth(cancelText.c_str()) + 6.0f * em + ImGui::ButtonWidth(saveText.c_str());
		ImGui::SetCursorPosX((std::max)(ImGui::GetCursorPosX(), ImGui::GetContentRegionMax().x - buttonsW));
		if (LabUi::Button(cancelText.c_str()) || ImGui::IsKeyPressed(ImGuiKey_Escape))
			cancel = true;
		ImGui::SameLine(0.0f, 6.0f * em);
		const bool save = LabUi::Button(saveText.c_str(), true) || enter;
		if (save)
		{
			Save();
			Close();
		}
		else if (cancel)
			Close();
	}
	ImGui::End();
}
}

