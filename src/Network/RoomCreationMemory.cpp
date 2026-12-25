#include "RoomCreationMemory.h"

#include "Core/Settings.h"
#include "Core/logger.h"
#include "Core/utils.h"

#include <Windows.h>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

namespace RoomCreationMemory
{
	namespace
	{
		// The create-settings screen handler (0x00713150, screen 2 of the network menu) does
		// two things this module cares about, each with a plain `call rel32`:
		//   0x007131A9 call 0x0053DC00  CNetworkUIPlayerMatchCreate_Open, fastcall(ui), ret.
		//               Runs every time the screen opens. Fills the 15 rows of the menu and,
		//               only on the first open of a session (ui+0x17E0 == 0), their defaults.
		//   0x007132AE call 0x00712CE0  PlayerMatchCreate_Commit, thiscall(menu, 1), ret 4.
		//               The player pressed Create: copies the rows into the network task's
		//               room settings (task+0x10C..+0x188), which PlayerMatch_CreateRoom sends.
		// Both calls are rerouted to the functions below, which call the original first.
		// Ranked has its own screens and never reaches either call.
		constexpr uintptr_t kOpenCallRva = 0x003131A9;
		constexpr uintptr_t kCommitCallRva = 0x003132AE;
		constexpr uintptr_t kOpenRva = 0x0013DC00;
		constexpr uintptr_t kCommitRva = 0x00312CE0;
		// fastcall(ui), ret: the room type rules (type 1 forces auto-pass on; types 2 and 3
		// force rounds, round time and rematch to their first option and lock them). The game
		// runs it at the end of Open and whenever the room type picker closes.
		constexpr uintptr_t kTypeRulesRva = 0x0013D990;
		// The flag test inside Open that decides between defaults and kept values; proves the
		// UI object layout below is the one this was mapped on.
		constexpr uintptr_t kOpenKeepTestRva = 0x0013DC2A;

		// mov ecx,eax ; call Open                       (then: mov [esi+6B9Ch],1)
		const uint8_t kOpenCallBefore[] = { 0x8B, 0xC8, 0xE8 };
		const uint8_t kOpenCallAfter[] = { 0xC7, 0x86, 0x9C, 0x6B, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00 };
		// push 1 ; mov ecx,esi ; call Commit             (then: jmp 007132F2)
		const uint8_t kCommitCallBefore[] = { 0x6A, 0x01, 0x8B, 0xCE, 0xE8 };
		const uint8_t kCommitCallAfter[] = { 0xEB, 0x3D };
		const uint8_t kOpenEntry[] = { 0x55, 0x8B, 0xEC, 0x81, 0xEC, 0xBC, 0x00, 0x00, 0x00 };
		const uint8_t kCommitEntry[] = { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x30 };
		const uint8_t kTypeRulesEntry[] = { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x08, 0x53, 0x56, 0x57, 0x6A, 0x02, 0x8B, 0xF1 };
		const uint8_t kOpenKeepTest[] = { 0x83, 0xBE, 0xE0, 0x17, 0x00, 0x00, 0x00 };   // cmp [esi+17E0h],0

		// CNetworkUIPlayerMatchCreate (singleton 0x011A7C40): 32 rows of 0xB8 bytes from +0x2C,
		// row count at +0x172C. Row: +0x00 in use, +0x08 row id, +0x30 chosen option index,
		// +0x34 option count. Found by id, like the game's own FUN_00542140.
		constexpr uintptr_t kVisibleOff = 0x04;   // Open does nothing while this is set
		constexpr uintptr_t kRowsOff = 0x2C;
		constexpr uintptr_t kRowStride = 0xB8;
		constexpr uintptr_t kRowCountOff = 0x172C;
		constexpr uintptr_t kRowInUse = 0x00;
		constexpr uintptr_t kRowId = 0x08;
		constexpr uintptr_t kRowValue = 0x30;
		constexpr uintptr_t kRowOptionCount = 0x34;
		constexpr int kMaxRows = 32;
		constexpr int kCreateMenuRows = 15;   // NM_CreateRoom, NM_RoomName, then the 13 below

		// Every option row of the menu, with the option count Open gives it. Row 0 is the
		// Create button and row 1 the room name, which the game already defaults to the
		// player's name; neither is remembered. Keys are what settings.ini stores.
		struct OptionRow
		{
			int id;
			const char* key;
			int optionCount;
		};
		const OptionRow kRows[] = {
			{ 2, "type", 4 },          // NM_RoomType
			{ 3, "members", 7 },       // NM_RoomMemberCount: 2..8 players
			{ 4, "private", 8 },       // NM_InviteMemberCount: private slots, capped below members
			{ 5, "connection", 5 },    // NM_ConnectionSpeed
			{ 6, "netcolour", 2 },     // NM_NetworkColor
			{ 7, "continue", 11 },     // NM_ContinueCount
			{ 8, "rematch", 6 },       // NM_Rematch: none, unlimited, FT2, FT3, FT5, FT10
			{ 9, "autopass", 2 },      // NM_AutoPass
			{ 10, "skip", 8 },         // NM_SkipTime
			{ 11, "chat", 2 },         // NM_TextChat
			{ 12, "rotation", 4 },     // NM_RotationType
			{ 13, "rounds", 3 },       // NM_WinRound
			{ 14, "time", 5 },         // NM_RoundTime
		};
		constexpr int kRowTotal = sizeof(kRows) / sizeof(kRows[0]);
		constexpr int kMembersIndex = 1;
		constexpr int kPrivateIndex = 2;

		typedef void(__fastcall* Open_t)(void* ui);
		typedef void(__thiscall* Commit_t)(void* menu, int arg);
		typedef void(__fastcall* TypeRules_t)(void* ui);

		Open_t g_open = nullptr;
		Commit_t g_commit = nullptr;
		TypeRules_t g_typeRules = nullptr;
		void* g_ui = nullptr;   // the create menu object, seen by Open; the commit reads it

		bool BytesMatch(uintptr_t address, const uint8_t* bytes, size_t size)
		{
			return !IsBadReadPtr(reinterpret_cast<const void*>(address), size) &&
				std::memcmp(reinterpret_cast<const void*>(address), bytes, size) == 0;
		}

		uintptr_t CallTarget(uintptr_t callInstruction)
		{
			int32_t rel = 0;
			std::memcpy(&rel, reinterpret_cast<const void*>(callInstruction + 1), sizeof(rel));
			return callInstruction + 5 + rel;
		}

		void RedirectCall(uintptr_t callInstruction, const void* to)
		{
			int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(to) - (callInstruction + 5));
			WriteToProtectedMemory(callInstruction + 1, reinterpret_cast<char*>(&rel), sizeof(rel));
		}

		// ---- raw access to the menu object, no C++ objects so it can sit in __try ----

		enum RawResult
		{
			Raw_Ok = 0,
			Raw_Fault,        // an access violation reading or writing the menu
			Raw_Layout,       // the menu is not the 15-row create menu this was mapped on
			Raw_MissingRow,   // a row id is not in the menu
			Raw_CountDiffers, // a row offers a different number of options than mapped
			Raw_OutOfRange,   // a value is not one of the row's options
		};

		uintptr_t FindRow(uintptr_t ui, int rowCount, int id)
		{
			for (int i = 0; i < rowCount; ++i)
			{
				const uintptr_t row = ui + kRowsOff + i * kRowStride;
				if (*reinterpret_cast<const int*>(row + kRowInUse) != 0 && *reinterpret_cast<const int*>(row + kRowId) == id)
					return row;
			}
			return 0;
		}

		// Finds every row and checks its option count. `rows` receives the row addresses.
		// `failedRow` is the kRows index a failure is about (-1 when it is not one row).
		RawResult LocateRows(uintptr_t ui, uintptr_t* rows, int* failedRow)
		{
			*failedRow = -1;
			const int rowCount = *reinterpret_cast<const int*>(ui + kRowCountOff);
			if (rowCount != kCreateMenuRows)
				return Raw_Layout;
			for (int i = 0; i < kRowTotal; ++i)
			{
				rows[i] = FindRow(ui, rowCount, kRows[i].id);
				if (!rows[i])
				{
					*failedRow = i;
					return Raw_MissingRow;
				}
				// The private-slot count follows the member count (members + 2), so it is
				// checked against that instead of a fixed number.
				if (i == kPrivateIndex)
					continue;
				if (*reinterpret_cast<const int*>(rows[i] + kRowOptionCount) != kRows[i].optionCount)
				{
					*failedRow = i;
					return Raw_CountDiffers;
				}
			}
			return Raw_Ok;
		}

		// Writes `values` (-1 = leave that row as the game set it) into the menu, the same way
		// the game's own pickers do, then re-runs the game's room type rules.
		RawResult ApplyRaw(uintptr_t ui, const int* values, int* failedRow)
		{
			__try
			{
				uintptr_t rows[kRowTotal] = {};
				const RawResult located = LocateRows(ui, rows, failedRow);
				if (located != Raw_Ok)
					return located;

				// Everything is validated before the first write, so a refusal leaves the menu
				// exactly as the game made it.
				const int members = values[kMembersIndex] >= 0
					? values[kMembersIndex]
					: *reinterpret_cast<const int*>(rows[kMembersIndex] + kRowValue);
				for (int i = 0; i < kRowTotal; ++i)
				{
					if (values[i] < 0)
						continue;
					const int count = i == kPrivateIndex ? members + 2 : kRows[i].optionCount;
					if (values[i] >= count)
					{
						*failedRow = i;
						return Raw_OutOfRange;
					}
				}
				if (members < 0 || members >= kRows[kMembersIndex].optionCount)
				{
					*failedRow = kMembersIndex;
					return Raw_OutOfRange;
				}

				for (int i = 0; i < kRowTotal; ++i)
				{
					if (values[i] >= 0)
						*reinterpret_cast<int*>(rows[i] + kRowValue) = values[i];
				}
				// What the member-count picker does on close (FUN_0053F3D0): private slots get
				// members + 2 options and are pulled down to fit.
				int* privateValue = reinterpret_cast<int*>(rows[kPrivateIndex] + kRowValue);
				if (*privateValue > members + 1)
					*privateValue = members + 1;
				*reinterpret_cast<int*>(rows[kPrivateIndex] + kRowOptionCount) = members + 2;

				g_typeRules(reinterpret_cast<void*>(ui));
				return Raw_Ok;
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				return Raw_Fault;
			}
		}

		// -1 when the menu object cannot be read.
		int ReadVisible(uintptr_t ui)
		{
			__try
			{
				return *reinterpret_cast<const int*>(ui + kVisibleOff) != 0 ? 1 : 0;
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				return -1;
			}
		}

		RawResult ReadRaw(uintptr_t ui, int* values, int* failedRow)
		{
			__try
			{
				uintptr_t rows[kRowTotal] = {};
				const RawResult located = LocateRows(ui, rows, failedRow);
				if (located != Raw_Ok)
					return located;
				const int members = *reinterpret_cast<const int*>(rows[kMembersIndex] + kRowValue);
				for (int i = 0; i < kRowTotal; ++i)
				{
					values[i] = *reinterpret_cast<const int*>(rows[i] + kRowValue);
					const int count = i == kPrivateIndex ? members + 2 : kRows[i].optionCount;
					if (values[i] < 0 || values[i] >= count)
					{
						*failedRow = i;
						return Raw_OutOfRange;
					}
				}
				return Raw_Ok;
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				return Raw_Fault;
			}
		}

		const char* Describe(RawResult result)
		{
			switch (result)
			{
			case Raw_Fault: return "the menu could not be read";
			case Raw_Layout: return "the menu does not have the 15 rows this was mapped on";
			case Raw_MissingRow: return "a row is missing from the menu";
			case Raw_CountDiffers: return "a row offers a different number of options than mapped";
			case Raw_OutOfRange: return "a value is not one of the row's options";
			default: return "ok";
			}
		}

		const char* RowName(int index)
		{
			return index >= 0 && index < kRowTotal ? kRows[index].key : "-";
		}

		// ---- the stored form: "type=0,members=6,private=0,..." ----

		std::string Format(const int* values)
		{
			std::string text;
			for (int i = 0; i < kRowTotal; ++i)
			{
				if (i)
					text += ',';
				text += kRows[i].key;
				text += '=';
				text += std::to_string(values[i]);
			}
			return text;
		}

		// Unknown keys are ignored; a missing key leaves that row at the game's value. A value
		// that is not a plain small number refuses the whole entry, since a hand-edited line
		// that is half wrong is better not trusted at all.
		bool Parse(const std::string& text, int* values, std::string* problem)
		{
			for (int i = 0; i < kRowTotal; ++i)
				values[i] = -1;
			size_t pos = 0;
			int found = 0;
			while (pos < text.size())
			{
				size_t end = text.find(',', pos);
				if (end == std::string::npos)
					end = text.size();
				const std::string pair = text.substr(pos, end - pos);
				pos = end + 1;
				const size_t eq = pair.find('=');
				if (eq == std::string::npos)
					continue;
				const std::string key = pair.substr(0, eq);
				const std::string number = pair.substr(eq + 1);
				for (int i = 0; i < kRowTotal; ++i)
				{
					if (key != kRows[i].key)
						continue;
					char* stop = nullptr;
					const long value = std::strtol(number.c_str(), &stop, 10);
					if (number.empty() || *stop != '\0' || value < 0 || value > 63)
					{
						*problem = pair;
						return false;
					}
					values[i] = static_cast<int>(value);
					++found;
				}
			}
			if (!found)
			{
				*problem = "no known option";
				return false;
			}
			return true;
		}

		bool Enabled()
		{
			return Settings::settingsIni.rememberRoomSettings;
		}

		void __fastcall OnOpen(void* ui)
		{
			// Open returns early, touching nothing, when the menu is already up; so do we.
			const int visibleBefore = ReadVisible(reinterpret_cast<uintptr_t>(ui));
			g_open(ui);
			g_ui = ui;
			if (!Enabled() || Settings::settingsIni.roomSettingsLast.empty() || visibleBefore != 0)
				return;

			int values[kRowTotal];
			std::string problem;
			if (!Parse(Settings::settingsIni.roomSettingsLast, values, &problem))
			{
				LOG(1, "[RoomMemory] not restoring: RoomSettingsLast is unreadable (%s)\n", problem.c_str());
				return;
			}
			int failedRow = -1;
			const RawResult result = ApplyRaw(reinterpret_cast<uintptr_t>(ui), values, &failedRow);
			if (result != Raw_Ok)
			{
				LOG(1, "[RoomMemory] not restoring: %s (row %s)\n", Describe(result), RowName(failedRow));
				return;
			}
			LOG(1, "[RoomMemory] create-room menu restored: %s\n", Settings::settingsIni.roomSettingsLast.c_str());
		}

		void __fastcall OnCommit(void* menu, void* /*edx*/, int arg)
		{
			g_commit(menu, arg);
			if (!Enabled() || !g_ui)
				return;

			int values[kRowTotal];
			int failedRow = -1;
			const RawResult result = ReadRaw(reinterpret_cast<uintptr_t>(g_ui), values, &failedRow);
			if (result != Raw_Ok)
			{
				LOG(1, "[RoomMemory] not saving: %s (row %s)\n", Describe(result), RowName(failedRow));
				return;
			}
			const std::string text = Format(values);
			if (text == Settings::settingsIni.roomSettingsLast)
			{
				LOG(1, "[RoomMemory] room created with the remembered settings (unchanged)\n");
				return;
			}
			Settings::settingsIni.roomSettingsLast = text;
			Settings::changeSetting("RoomSettingsLast", text);
			LOG(1, "[RoomMemory] room settings saved: %s\n", text.c_str());
		}
	}

	void InstallGamePatches()
	{
		const uintptr_t base = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
		const uintptr_t openCall = base + kOpenCallRva;
		const uintptr_t commitCall = base + kCommitCallRva;

		const bool sitesMatch =
			BytesMatch(openCall - 2, kOpenCallBefore, sizeof(kOpenCallBefore)) &&
			BytesMatch(openCall + 5, kOpenCallAfter, sizeof(kOpenCallAfter)) &&
			BytesMatch(commitCall - 4, kCommitCallBefore, sizeof(kCommitCallBefore)) &&
			BytesMatch(commitCall + 5, kCommitCallAfter, sizeof(kCommitCallAfter));
		// Each call must still go where it went when this was mapped: anything else (another
		// tool patching the same call, a different build) leaves the menu alone.
		const bool targetsMatch = sitesMatch &&
			CallTarget(openCall) == base + kOpenRva &&
			CallTarget(commitCall) == base + kCommitRva;
		const bool functionsMatch =
			BytesMatch(base + kOpenRva, kOpenEntry, sizeof(kOpenEntry)) &&
			BytesMatch(base + kOpenKeepTestRva, kOpenKeepTest, sizeof(kOpenKeepTest)) &&
			BytesMatch(base + kCommitRva, kCommitEntry, sizeof(kCommitEntry)) &&
			BytesMatch(base + kTypeRulesRva, kTypeRulesEntry, sizeof(kTypeRulesEntry));
		if (!targetsMatch || !functionsMatch)
		{
			LOG(1, "[RoomMemory] create-room menu code did not match (sites %d, targets %d, functions %d); room settings are not remembered\n",
				sitesMatch ? 1 : 0, targetsMatch ? 1 : 0, functionsMatch ? 1 : 0);
			return;
		}

		g_open = reinterpret_cast<Open_t>(base + kOpenRva);
		g_commit = reinterpret_cast<Commit_t>(base + kCommitRva);
		g_typeRules = reinterpret_cast<TypeRules_t>(base + kTypeRulesRva);
		RedirectCall(openCall, reinterpret_cast<const void*>(&OnOpen));
		RedirectCall(commitCall, reinterpret_cast<const void*>(&OnCommit));
		LOG(1, "[RoomMemory] create-room menu hooked (RememberRoomSettings=%d)\n", Settings::settingsIni.rememberRoomSettings ? 1 : 0);
	}
}
