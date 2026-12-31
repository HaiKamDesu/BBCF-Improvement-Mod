#pragma once
#include "IWindow.h"

#include "Game/ReplayFiles/ReplayLibrary.h"
#include "ReplayStatsView.h"
#include "Game/ReplayAi/BotList.h"
#include "Game/ReplayAi/BotRecorder.h"

class ReplayAiWindow;

#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

// The replay browser (F1 > Replays > Replay Database Browser): every replay the user can watch
// in one full-screen list - the game's own replays, the archive, the favourites and (in builds
// that have it, see ReplayLibrary::kDatabaseEnabled) the community replay database - with who
// played whom on which characters, levels, the winner and the date, filters and sorting, and a
// Watch button that takes the game to the replay and plays it.
class ReplayBrowserWindow : public IWindow
{
public:
	ReplayBrowserWindow(const std::string& windowTitle, bool windowClosable, ImGuiWindowFlags windowFlags = 0)
		: IWindow(windowTitle, windowClosable, windowFlags) {}

	// Full-screen modal instead of a plain window.
	void Update() override;
	// Opens on the Ghost Bots page.
	void OpenGhostBots();
	// Opened from anywhere (the Steam user menu, SteamUserMenu): a player's profile, these
	// replays, or making a Ghost Bot of a player (character -1: any).
	void OpenProfileOf(uint64_t steamId, int character);
	void OpenReplaysOf(const ReplayStatsView::ReplayQuery& query);
	void OpenMakeBot(uint64_t steamId, const std::string& name, int character);

protected:
	void Draw() override;

private:
	struct Row
	{
		int item;       // index into the listing
		bool flipped;   // shown with P2 on the left (it is the side the first filter asked for)
	};

	void DrawHeader();
	void DrawPages();
	// "Test connection" (next to Open the website): the result dialog of ConnectionTest.
	void DrawConnectionTest();
	bool m_connTestOpen = false;
	std::string m_connTestNotice;   // "Copied", for a moment
	double m_connTestNoticeUntil = 0;
	void ShowReplays(const ReplayStatsView::ReplayQuery& query);
	// Ghost Bots > Create > From a replay search: this window's own filters and list, Watch off,
	// and a panel to make the bot from everything the search finds.
	void DrawGhostFromSearch(ReplayAiWindow& ai);
	void DrawMakePanel(const ReplayLibrary::Listing& listing);
	void StartGhostBuild(const std::vector<BotList::Pick>& picks);
	std::string SuggestedBotName(int character) const;
	BotList::Criteria SearchCriteria() const;
	// Ghost Bots > a bot's "Training replays": a summary and every replay, Remove / Keep on each,
	// more added from a search; saved (and retrained) after a confirmation.
	void DrawTrainingData(ReplayAiWindow& ai);
	void DrawTrainingSummary(const ReplayLibrary::Listing& listing);
	void DrawTrainingConfirm(ReplayAiWindow& ai);
	void ApplyTrainingChanges(ReplayAiWindow& ai, bool retrain);
	void DrawTabs();
	void DrawFilters();
	// The More filters panel (its draft); true when Apply was pressed.
	bool DrawMoreFilters(bool database, bool serverFilters, bool matchSettings, bool moreSettings);
	void ApplyDraft();
	void DrawList();
	void DrawFooter(const ReplayLibrary::Listing& listing);
	void DrawRow(const ReplayLibrary::Item& item, bool flipped, int index, float width);
	void Refilter(const ReplayLibrary::Listing& listing);
	ReplayLibrary::DbQuery BuildDbQuery() const;

	// Opens on the online database (when the build has it), showing its newest replays as
	// the website does.
	ReplayLibrary::Source m_source = ReplayLibrary::kDatabaseEnabled ? ReplayLibrary::Source_Database : ReplayLibrary::Source_Local;
	bool m_newestAsked = false;  // the newest replays were asked for (once per opening of the browser)
	int m_dbKnownState = -1;     // ReplayDb::V2State last seen as up (1) or down (0)
	bool m_dbSearchAgain = false; // it changed: the database tab's search is made again from the server in use now
	int m_charA = -1, m_charB = -1;
	char m_player[64] = "";      // the left side's player
	char m_playerB[64] = "";     // the opponent
	int m_playerList = 0;        // the list of people is open for: 1 the player box, 2 the opponent box, 0 neither
	bool m_searchPending = false; // a pick changed the filters: search the database as soon as it takes a search
	bool m_databaseStale = false; // the filters changed on another tab: search the database when its tab is shown
	uint64_t m_steamA = 0, m_steamB = 0;   // a player chosen from the list (their Steam ID), 0 = filter by the typed name
	char m_charAText[40] = "", m_charBText[40] = "";   // what is typed in the character boxes
	int m_winner = 0;             // 0 anyone, 1 the left side, 2 the right side
	int m_minLevelA = 0, m_minLevelB = 0;
	// 0 newest played, 1 oldest played, 2 highest level, 3 player name, 4 newest upload (database only; the
	// default there). Read it through SortShown: another source falls back to 0 without losing the choice.
	int m_sort = 4;
	int SortShown() const;
	// The name a player box filters by and names its side with: what is typed, or the chosen
	// person's name. The database takes names of 2 letters or more, so one letter there is none.
	std::string SideName(const char* text, uint64_t steam) const;
	char m_dateFrom[16] = "", m_dateTo[16] = "";   // "YYYY-MM-DD", empty = open
	// The database's own filters (version 2 servers with match_settings / replay_filters 2), -1 = any
	int m_stage = -1;             // stage id (the replay header's)
	int m_netplay = -1;           // 1 online, 0 on one PC
	int m_rounds = -1;            // rounds to win
	int m_roundTime = -1;         // the round timer in seconds, 0 none
	int m_stylish = -1;           // the left side's controls: 1 Stylish, 0 Technical
	char m_upFrom[16] = "", m_upTo[16] = "";   // uploaded between, "YYYY-MM-DD"
	char m_recorder[64] = "";     // uploaded by (a name part)
	// More filters is edited as a draft, applied together
	struct Draft { int winner = 0, minLevelA = 0, minLevelB = 0, stage = -1, netplay = -1, rounds = -1, roundTime = -1, stylish = -1; };
	Draft m_draft;
	char m_draftDates[64] = {};   // played from, to, uploaded from, to: 16 each
	char m_draftRecorder[64] = "";
	std::vector<Row> m_rows;
	unsigned m_rowsSerial = ~0u;  // listing the rows were made from
	ReplayLibrary::Source m_rowsSource = ReplayLibrary::Source_Count;   // and its source
	static constexpr int kLocalPageSize = 100;
	int m_localPage[ReplayLibrary::Source_Count] = {};   // the page shown of a list of this PC (or a bot's)
	bool m_filtersChanged = true;
	std::string m_message;        // why a Watch or a search could not start
	bool m_canWatch = false;      // a replay can be started from where the game is (this frame)
	std::string m_watchWhy;       // why not
	int m_pageShown = -1;         // the database page the list was last drawn for (scrolled to its top when it changes)
	unsigned m_pageSerial = 0;
	char m_pageText[8] = "1";     // the page box of the footer
	int m_pageTextFor = -1;       // the page m_pageText was set for
	// The window's pages: the statistics (ReplayStatsView) and the replay list. Opens on the
	// overview when the database has statistics, else on the replays.
	static constexpr int kPageReplays = 100;
	static constexpr int kPageGhost = 101;
	int m_page = -1;              // ReplayStatsView::Page, kPageReplays, kPageGhost, -1 = not chosen yet
	bool m_pageForced = false;
	// Making a bot from a search
	bool m_pickMode = false;       // drawing the replays for that (Watch off, the make panel under the list)
	ReplayAiWindow* m_ghost = nullptr;
	float m_makePanelH = 120;
	int m_makeCharacter = -1;
	bool m_makeCharFromSearch = true;   // the character came from the search (follows it)
	char m_makeCharText[40] = "";
	char m_makeName[64] = "";
	bool m_makeNameEdited = false;
	int m_makeCount = 1000;
	bool m_makeWaiting = false;   // listing the search; the build starts when it ends
	std::string m_makeError;
	// A bot's training replays
	uint64_t m_dataSteam = 0;
	int m_dataCharacter = -1;
	bool m_dataReload = false;
	// The bot's recordings being read on the background I/O thread (DrawTrainingData).
	struct PendingRecorded
	{
		std::mutex mutex;
		bool ready = false;
		std::vector<ReplayLibrary::BotReplay> recorded;
	};
	std::shared_ptr<PendingRecorded> m_dataPending;
	bool m_dataSameBot = false;
	long long m_dataFrames = 0;
	int m_dataTab = 0;             // 0 summary, 1 replays
	float m_dataBarH = 0;          // the bottom bar under its list
	std::set<std::string> m_removeIds;          // marked "remove" (not saved yet)
	std::vector<BotList::Pick> m_addPicks;      // added from a search (not saved yet)
	bool m_addMode = false;        // choosing replays to add (the search screen)
	std::vector<BotList::Pick> m_searchPicks;   // a search's replays, until "Configure your bot" builds
	bool m_dataConfirmRetrain = false;
	bool m_dataAskLeave = false;
	bool m_devDataConfirm = false; // test command: the save question of a bot's training replays
	std::string m_dataNotice;    // a link switched the page while a statistics page was drawing
};
