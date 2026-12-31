#include "BugReportWindow.h"

#include "Core/BugReport.h"
#include "Core/BugReportPack.h"
#include "Core/Localization.h"
#include "Core/logger.h"
#include "Core/Settings.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Window/StartupQuestionUi.h"
#include "Overlay/WindowManager.h"

#include <imgui.h>
#include <algorithm>
#include <cstdlib>

#ifdef BBCF_DEV_TOOLS
#include "Network/TestLink.h"
#endif

#include <string>

namespace BugReportUi
{
namespace
{
	const char* const kPopupId = "##bug_report_dialog";

	struct DialogState
	{
		Host host = Host::None;
		bool afterCrash = false;      // the "the game crashed last time" offer (Not now / Never ask)
		bool fromCrash = false;       // this report is about the last crash
		bool fresh = true;            // work out the report's files again on the next frame
		BugReport::Draft draft;
		char note[4096] = {};
		char name[160] = {};          // "Player name (optional)": 32 characters of UTF-8
		bool submitted = false;
		bool copied = false;
	};
	DialogState g;

	void Close()
	{
		g.host = Host::None;
		g.submitted = false;
		BugReport::ResetStatus();
		if (IWindow* w = WindowManager::GetInstance().GetWindowContainer()->GetWindow(WindowType_BugReport))
			w->Close();
	}

	// The name box stops at BugReportPack::kPlayerNameMax characters (not bytes).
	int LimitName(ImGuiInputTextCallbackData* data)
	{
		size_t chars = 0;
		for (int i = 0; i < data->BufTextLen; ++i)
		{
			if (((unsigned char)data->Buf[i] & 0xC0) == 0x80)
				continue;
			if (++chars > BugReportPack::kPlayerNameMax)
			{
				data->DeleteChars(i, data->BufTextLen - i);
				break;
			}
		}
		return 0;
	}

	bool Submit()
	{
		if (!BugReport::BlockedReason().empty())
			return false;
		if (g.fresh)
		{
			// Not drawn yet (a test command, or the dialog waiting behind another popup).
			g.draft = BugReport::Prepare(g.fromCrash);
			g.fresh = false;
		}
		if (!BugReport::Start(g.draft, g.note, g.name))
			return false;
		if (g.afterCrash)
			BugReport::AnswerCrashOffer(false);
		g.submitted = true;
		g.afterCrash = false;
		return true;
	}

	bool DrawResult(const BugReport::Status& s)
	{
		const float em = LabUi::Em();
		using BugReport::State;
		if (s.state == State::Building || s.state == State::Sending)
		{
			StartupUi::Heading(LabUi::Icon_Upload, LabUi::Accent(), L("Sending the report...").c_str());
			StartupUi::Lead(s.state == State::Building ? L("Collecting and packing the files.").c_str()
				: (L("Uploading") + " " + BugReport::FormatSize(s.zipBytes) + "...").c_str());
			return false;
		}
		if (s.state == State::Sent)
		{
			StartupUi::Heading(LabUi::Icon_Upload, LabUi::Good(), L("Report sent. Thank you!").c_str());
			StartupUi::Lead(L("If you tell us about it on Discord, include the report id so we can find it:").c_str());
		}
		else if (s.state == State::Queued)
		{
			StartupUi::Heading(LabUi::Icon_Upload, LabUi::Gold(), L("Saved, not sent yet").c_str());
			StartupUi::Lead(L("The report server could not be reached. The report is kept and sent by itself the next time you start the game.").c_str());
			if (!s.detail.empty())
				LabUi::Hint(s.detail.c_str());
		}
		else
		{
			StartupUi::Heading(LabUi::Icon_Block, LabUi::Bad(), L("The report could not be sent").c_str());
			if (!s.detail.empty())
				StartupUi::Lead(s.detail.c_str());
		}
		if (!s.id.empty())
		{
			ImGui::Dummy(ImVec2(0, 2.0f * em));
			ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.4f);
			ImGui::AlignTextToFramePadding();
			ImGui::TextUnformatted(s.id.c_str());
			ImGui::PopFont();
			ImGui::SameLine();
			if (LabUi::Button(g.copied ? L("Copied").c_str() : L("Copy").c_str()))
			{
				ImGui::SetClipboardText(s.id.c_str());
				g.copied = true;
			}
		}
		if (s.dumpDropped)
			LabUi::Hint(L("The crash dump was too big to send and was left out. Everything else was sent.").c_str());
		ImGui::Dummy(ImVec2(0, 4.0f * em));
		return StartupUi::OkButton();
	}

	// The report itself: what happened, a name, Send. Which files go is decided by
	// BugReport::Prepare and the packer, not by the player. After a crash it is the same with
	// the crash heading and Not now / Never ask.
	bool DrawCompose()
	{
		const float em = LabUi::Em();
		if (g.fresh)
		{
			g.draft = BugReport::Prepare(g.fromCrash);
			g.fresh = false;
			g.copied = false;
		}
		if (g.afterCrash)
		{
			StartupUi::Heading(LabUi::Icon_Bug, LabUi::Gold(), L("The game crashed last time").c_str());
			StartupUi::Lead(L("The mod saved the crash files. Sending them is the fastest way to get the crash fixed.").c_str());
		}
		else
			StartupUi::Heading(LabUi::Icon_Bug, LabUi::Gold(), L("Report a bug").c_str());

		ImGui::TextUnformatted(L("What happened?").c_str());
		ImGui::InputTextMultiline("##bug_note", g.note, sizeof(g.note), ImVec2(-1.0f, 5.5f * ImGui::GetTextLineHeightWithSpacing()));
		ImGui::Dummy(ImVec2(0, 2.0f * em));
		ImGui::TextUnformatted(L("Player name (optional)").c_str());
		ImGui::SetNextItemWidth(240.0f * em);
		ImGui::InputText("##bug_name", g.name, sizeof(g.name), ImGuiInputTextFlags_CallbackEdit, LimitName);
		LabUi::ItemTip(L("What you go by, so the developer knows who sent it. Remembered for next time.").c_str());

		ImGui::Dummy(ImVec2(0, 4.0f * em));
		// One line, and honest: the crash dump is a copy of the game's memory and cannot be
		// cleaned (Windows user name, PC name, chat can be in it).
		LabUi::Hint(L("Sends your mod logs and crash info to the developer.").c_str());

		ImGui::Dummy(ImVec2(0, 4.0f * em));
		const std::string blocked = BugReport::BlockedReason();
		if (!blocked.empty())
		{
			StartupUi::ColouredWrapped(LabUi::Gold(), blocked.c_str());
			ImGui::Dummy(ImVec2(0, 2.0f * em));
		}
		const ImGuiStyle& style = ImGui::GetStyle();
		const float sendW = ImGui::CalcTextSize(L("Send").c_str()).x + 32.0f * em;
		auto buttonW = [&](const std::string& label) { return ImGui::CalcTextSize(label.c_str()).x + style.FramePadding.x * 2.0f; };
		float rowW = sendW;
		if (g.afterCrash)
			rowW += buttonW(L("Not now")) + buttonW(L("Never ask")) + 2.0f * style.ItemSpacing.x;
		else
			rowW += buttonW(L("Cancel")) + style.ItemSpacing.x;
		LabUi::SameLineRight(rowW);
		bool close = false;
		if (g.afterCrash)
		{
			if (LabUi::Button(L("Never ask").c_str()))
			{
				BugReport::AnswerCrashOffer(true);
				close = true;
			}
			LabUi::ItemTip(L("Stops asking after crashes. You can turn it back on under Settings > Debug.").c_str());
			ImGui::SameLine();
			if (LabUi::Button(L("Not now").c_str()))
			{
				BugReport::AnswerCrashOffer(false);
				close = true;
			}
		}
		else if (LabUi::Button(L("Cancel").c_str()))
			close = true;
		ImGui::SameLine();
		ImGui::BeginDisabled(!blocked.empty());
		if (StartupUi::AccentButton(L("Send").c_str(), sendW))
			Submit();
		ImGui::EndDisabled();
		if (!blocked.empty())
			LabUi::ItemTip(blocked.c_str());
		return close;
	}

	void DrawDialog()
	{
		LabUi::Scope look;
		if (!StartupUi::BeginDialog(kPopupId, 560.0f))
			return;
		bool close = false;
		if (g.submitted)
			close = DrawResult(BugReport::Current());
		else
			close = DrawCompose();
		if (close)
		{
			g.note[0] = '\0';
			g.fresh = true;
		}
		StartupUi::EndDialog(close);
		if (close)
			Close();
	}
}

void RequestOpen(Host host, bool afterCrash)
{
	if (g.host != Host::None)
		return;
	g.host = host;
	g.afterCrash = afterCrash;
	g.fromCrash = afterCrash;
	g.fresh = true;
	g.submitted = false;
	strncpy_s(g.name, BugReport::RememberedPlayerName().c_str(), _TRUNCATE);
	BugReport::ResetStatus();
	LOG(1, "[BugReport] dialog opened (%s%s)\n", host == Host::Settings ? "settings" : "window", afterCrash ? ", crash offer" : "");
	if (host == Host::Window)
		if (IWindow* w = WindowManager::GetInstance().GetWindowContainer()->GetWindow(WindowType_BugReport))
			w->Open();
}

void DrawInSettings()
{
	if (g.host == Host::Settings)
		DrawDialog();
}

const char* ButtonTooltip()
{
	static std::string s;
	s = L("Report a bug") + "\n" + L("Sends the mod's logs and settings to the mod's developer, with a note from you.");
	return s.c_str();
}

void DrawInWindow()
{
	if (g.host == Host::Window)
		DrawDialog();
}
}

#ifdef BBCF_DEV_TOOLS
// Developer builds, TestLink copies (docs/TestLink.md): drive the dialog with no focus.
//   bugreport.open [settings|crash]   bugreport.note <text>   bugreport.name <text>
//   bugreport.send                    bugreport.close
//   bugreport.crash [game|heap]       (a real access violation, to test the crash bundle path:
//                                      mod code, game code, or mod code holding a heap chain)
namespace
{
	struct TestCrashNode
	{
		uint32_t magic;
		TestCrashNode* next;
		int* payload;
		char label[32];
	};

	__declspec(noinline) int TestCrashWalk(TestCrashNode* head, int depth)
	{
		TestCrashNode* n = head;
		for (int i = 0; i < depth; ++i)
			n = n->next;
		return *n->payload; // the last node's payload is a wild pointer
	}
	void RegisterTestCommands()
	{
		static bool s_done = false;
		if (s_done || !TestLink::TestCopy())
			return;
		s_done = true;
		TestLink::RegisterCommand("bugreport.open", [](const std::string& a) {
			BugReportUi::RequestOpen(a == "settings" ? BugReportUi::Host::Settings : BugReportUi::Host::Window, a == "crash");
		});
		TestLink::RegisterCommand("bugreport.note", [](const std::string& a) {
			strncpy_s(BugReportUi::g.note, a.c_str(), _TRUNCATE);
			for (char* c = BugReportUi::g.note; *c; ++c)
				if (*c == '|') *c = '\n';   // "|" = a new line
		});
		TestLink::RegisterCommand("bugreport.name", [](const std::string& a) {
			strncpy_s(BugReportUi::g.name, a.c_str(), _TRUNCATE);
		});
		TestLink::RegisterCommand("bugreport.send", [](const std::string&) {
			const std::string blocked = BugReport::BlockedReason();
			LOG(1, "[BugReport] test send%s%s\n", blocked.empty() ? "" : ", blocked: ", blocked.c_str());
			BugReportUi::Submit();
		});
		TestLink::RegisterCommand("bugreport.close", [](const std::string&) { BugReportUi::Close(); });
		// "log.flood <MB>": that many MB of filler LOG lines at once, to test DEBUG.txt's size cap
		// (it moves on to a new file at 32 MB) without playing for hours.
		TestLink::RegisterCommand("log.flood", [](const std::string& a) {
			const int mb = (std::max)(1, (std::min)(16, atoi(a.c_str())));
			const std::string filler(200, 'x');
			for (int i = 0; i < mb * 4500; ++i)
				LOG(1, "[LogFlood] %d %s\n", i, filler.c_str());
		});
		TestLink::RegisterCommand("bugreport.crash", [](const std::string& a) {
			LOG(1, "[BugReport] test crash requested (%s)\n", a.empty() ? "mod" : a.c_str());
			if (a == "game")
			{
				// BBCF 0x48F260 decrements CharData +0x994 (thiscall); a null this faults in game code.
				using Dec_t = void(__fastcall*)(void* self, void* edx);
				const uintptr_t at = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)) + (0x48F260 - 0x400000);
				reinterpret_cast<Dec_t>(at)(nullptr, nullptr);
				return;
			}
			if (a == "heap")
			{
				TestCrashNode* c = new TestCrashNode{ 0xC0DE0003u, nullptr, reinterpret_cast<int*>(0x10), "third" };
				TestCrashNode* b = new TestCrashNode{ 0xC0DE0002u, c, new int(222), "second" };
				TestCrashNode* h = new TestCrashNode{ 0xC0DE0001u, b, new int(111), "first" };
				LOG(1, "[BugReport] test chain %p -> %p -> %p\n", (void*)h, (void*)b, (void*)c);
				volatile int r = TestCrashWalk(h, 2);
				(void)r;
				return;
			}
			volatile int* p = nullptr;
			*p = 1;
		});
	}
}
#endif

void BugReportWindow::Update()
{
#ifdef BBCF_DEV_TOOLS
	RegisterTestCommands();
#endif
	// After a crash, the next start offers to send it, once things have settled (the other
	// start-up questions go first) and never in an online match.
	if (!m_crashChecked && ++m_framesSeen > 600)
	{
		m_crashChecked = true;
		std::string folder;
		if (Settings::settingsIni.offerBugReportAfterCrash && BugReport::PendingCrashOffer(&folder) &&
			BugReport::BlockedReason().empty())
		{
			LOG(1, "[BugReport] last session crashed (%s): offering a report\n", folder.c_str());
			BugReportUi::RequestOpen(BugReportUi::Host::Window, true);
		}
	}
	if (!m_windowOpen)
		return;
	if (m_pWindowContainer->ShouldDeferExclusivePopup(WindowType_BugReport))
		return;
	BugReportUi::DrawInWindow();
}
