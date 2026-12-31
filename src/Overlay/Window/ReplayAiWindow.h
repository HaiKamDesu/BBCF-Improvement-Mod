#pragma once
#include "IWindow.h"
#include "ReplayAiScorecard.h"
#include "Game/ReplayAi/BotBuilder.h"

#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <mutex>
#include <memory>
#include <vector>

// The Replay AI window (feature/replay-ai): make a bot from a player's replays on the replay
// database, watch it build, and pick a bot to fight as the training dummy.
//
// "Create a bot" walks through four cards - player (name, Steam ID or profile link), character,
// opponent (optional, to learn one matchup only), how many replays - and swaps to a progress
// card while a build runs. "My bots" lists the bots with Fight / Add replays / Delete.
// Everything slow (database lookups, the build) runs elsewhere; this only draws and polls.
class ReplayAiWindow : public IWindow
{
public:
	ReplayAiWindow(const std::string& windowTitle, bool windowClosable, ImGuiWindowFlags windowFlags = 0)
		: IWindow(windowTitle, windowClosable, windowFlags) {}

	void OpenFocused();
	// The Replay AI section of the F1 menu draws this: the bot list with "Add a bot".
	void DrawPanel();
	// Dev (automation): opens the wizard on a step with a player already chosen, for screenshots.
	void DevOpenAt(uint64_t steamId, const std::string& name, int character, int step);
	// Dev: shows the menu's bot list in this window; askTrain also opens the "download the
	// training tools?" question for the first bot.
	void DevShowBots(bool askTrain);
	bool m_devPanel = false;
	// Test commands (TestLink copies only, "rs.*"): put this window's dialogs on screen.
	void RegisterDevCommands();
	bool m_devBuildWindow = false;   // the build window with no job running
	bool m_devNoGate = false;        // the Ghost Bots page without its 4 GB gate

	// Drawn as a modal popup (centred, dims and blocks everything behind it) instead of a
	// plain window.
	void Update() override;

	// The Ghost Bots page of the replay database window (ReplayBrowserWindow): the bots as a
	// grid of cards in folders, and making new ones, all inside that window
	// (ReplayAiGhostPage.cpp).
	void DrawGhostPage();
	// The page's "Make a bot of this player" (from a player's profile): the create steps with
	// the player (and character, -1 = not chosen) already picked.
	void BeginCreateFromPlayer(uint64_t steamId, const std::string& name, int character);
	// A build was just started from the page: the database window gets out of the way so the
	// build's progress window can be seen (true once per build).
	bool TakeBuildStarted();
	// The replay database closed itself for a job (TakeBuildStarted): it opens again where it
	// was when the job's window is closed.
	void NoteDatabaseClosedForJob() { m_databaseClosedForJob = true; }
	bool TakeReopenDatabase() { const bool r = m_reopenDatabase; m_reopenDatabase = false; return r; }
	// "From a replay search": the replay browser draws that screen (its filters and list), this
	// says when it is up and which folder a new bot goes into.
	bool CreatingFromSearch() const { return m_createMode == Create_FromSearch; }
	// A replay search chose its replays ("Use these replays"): the last step, "Configure your
	// bot", is drawn by the Ghost Bots page; Build there calls `build` with the bot's name.
	void BeginConfigureFromSearch(int character, int replays, const std::string& suggestedName, std::function<uint64_t(const std::string&, std::string&)> build);
	bool ConfiguringFromSearch() const { return m_createMode == Create_ConfigureSearch; }
	void EndCreate() { m_createMode = Create_None; }
	const std::string& CurrentFolder() const { return m_currentFolder; }
	// "Training replays" of a bot (its menu): the replay browser draws that screen.
	bool ViewingTrainingData() const { return m_createMode == Create_TrainingData; }
	// "Add replays > From a replay search": the training replays open on their search.
	bool TakeAddFromSearch() { const bool v = m_addFromSearch; m_addFromSearch = false; return v; }
	uint64_t DataSteam() const { return m_dataBot.steamId; }
	int DataCharacter() const { return m_dataBot.character; }
	std::string DataTitle() const;
	int DataReplays() const;
	bool DataTrained() const;
	void EndTrainingData() { m_createMode = Create_None; m_botsReadMs = 0; }
	// Train a bot now (asks about the training tools first if they are not installed).
	void TrainBot(uint64_t steamId, int character);
	// A bot was just made from a search: the build started from the browser.
	// A bot arrived from outside the window (a dropped or opened .bbcfbot, FileImport): the list is read again.
	void RefreshBots() { m_botsReadMs = 0; }
	void NoteBuildStarted() { m_buildResultSeen = false; m_createMode = Create_None; m_botsReadMs = 0; }

	// The bot card (its menu: "Export Bot Card PNG..."): one picture of the bot to post next to
	// its .bbcfbot (Discord's #ghost-bot-entries), drawn like this window and saved as a PNG
	// (ReplayAiBotCard.cpp). Reads the bot's files on a worker thread, draws it offscreen
	// (OffscreenImage), shows how it went under the bot list. False when one is already being made.
	static bool ExportBotCard(const std::wstring& botFolder, const std::string& pngPath);
	// Every frame from WindowManager (registers the dev commands botcard.*).
	static void BotCardFrame();
	// The card's "Replays per matchup" tiles (ReplayAiBotCard.cpp). A tile's size on the card;
	// one tile drawn at p (the head, the count under it; false while its art loads); and the
	// part of the character's thumbnail its head shows, in thumbnail pixels: the crop's centre x,
	// top and height (its width follows the tile's shape).
	struct HeadCropPx { float cx = 0, top = 0, height = 0; };
	static void MatchupCellSize(float& cellW, float& cellH);
	static bool DrawMatchupCell(ImDrawList* draw, int c, ImVec2 p, float cellW, float cellH, int count);
	static bool CardHeadCrop(int c, int texW, int texH, HeadCropPx& out);

protected:
	void BeforeDraw() override;
	void Draw() override;

private:
	struct BotEntry
	{
		std::string name;
		uint64_t steamId = 0;
		int character = -1;
		int replays = 0;
		long long frames = 0;
		int replaysPerOpponent[40] = {};
		std::wstring folder;
		bool trained = false;   // has a trained network (model.bin): plays as the hybrid
		std::string title;      // the user's own name for the bot (custom.ini), empty = none
		int dateFrom = 0, dateTo = 0;   // the dates its replays were limited to (0 = open)
		bool winsOnly = false;  // built from matches the player won only
		int colour = -1;        // always this colour, -1 = as the player
		int playerColour = -1;  // the colour the player used most (bot.ini), -1 unknown
		int variety = 100;      // percent
		std::string palette;    // a custom palette of this PC to wear, empty = none
		double score = -1;      // overall score of its scorecard, -1 = not tested
		unsigned long long madeTime = 0;   // when its recordings were last written (FILETIME)
		std::string folderPath;            // the user's folder on the Ghost Bots page ("Event/Ruler bots"), "" = top level
		bool mixed = false;                // learned more than one player's replays (custom.ini Mixed): no player picture
		std::string creator;               // who made it (custom.ini Creator), travels in exports like a palette's
		std::string description;           // what it is (custom.ini Description)
		bool finished = false;             // recorded, trained, tested and scored (BotPipeline): only then can it fight
		std::string missing;               // what it still needs
		int recordingVersion = 0;          // the oldest recording version in it (BotData::kSegmentVersion = current)
		int modelVersion = 0;              // its network's version (BotData::kModelVersion = current), 0 = none
		bool outdated = false;             // made with an older version of either: Retrain brings it up to date
	};
	// A bot is named by its key, not its place in the list: the list is read again every few seconds.
	struct BotRef
	{
		uint64_t steamId = 0;
		int character = -1;
		bool Is(const BotEntry& b) const { return steamId == b.steamId && character == b.character; }
		bool Set() const { return character >= 0; }
	};
	const BotEntry* Find(const BotRef& ref) const;
	// What a bot was made with (BotEntry versions), for its card and tooltip.
	static std::string BotVersionText(const BotEntry& b);
	// The bot list, read on the background I/O thread (ReadBots posts, ApplyScannedBots takes it).
	static std::vector<BotEntry> ScanBots();
	void ApplyScannedBots();
	struct PendingBots
	{
		std::mutex mutex;
		bool ready = false;
		std::vector<BotEntry> bots;
	};
	std::shared_ptr<PendingBots> m_botsPending;
	bool m_botsEverRead = false;
	// The list as last read, kept in ReplayAI\bots_cache.bin: shown at once when the page first
	// opens in a session, until the live read (seconds on a hard drive) replaces it.
	static void SaveBotCache(const std::vector<BotEntry>& bots);
	static bool LoadBotCache(std::vector<BotEntry>& bots);
	std::shared_ptr<PendingBots> m_cachePending;
	bool m_cacheTried = false;

	void DrawCreateTab();
	void DrawPlayerCard();
	void DrawCharacterCard();
	void DrawOpponentCard();
	void DrawAmountCard();
	void DrawBuildCard();
	void DrawBuildWindow();
	void DrawBotsTab();
	void DrawBotCard(int index);
	void DrawBotMenu(int index);
	void DrawBotMenuItems(int index);
	void DrawListTools();
	void DrawBotSettingsModal();
	// "Configure your bot" (the last step of making one) and the bot's own settings: name,
	// description, creator, variety on the left, the bot big with its colours on the right.
	// existing: a bot's settings (written at once); nullptr: the bot being made (kept until Build).
	void DrawConfigureBody(const BotEntry* existing);
	void DrawConfigureCard();
	void FillConfigureDefaults();
	void ApplyPendingConfig(uint64_t steamId, int character);
	void DrawBuildButtons();
	static void NoteOtherPlayer(uint64_t steamId, int character, const std::string& name);
	void DrawBotPaletteModal();
	// The colours the bot wears (its custom palette, its fixed colour, or the player's usual
	// one), as a palette's file0 for PaletteThumbnails, with a cache key for it. nullptr when
	// none can be read (the art then uses the character's first colour).
	static const char* BotPaletteData(const BotEntry& b, std::string& key);
	// The part of a character's thumbnail that is the character (its sprite sits in a frame
	// with wide empty margins), as texture coordinates; false when the build has no sprite.
	static bool ArtBounds(int character, ImVec2& uv0, ImVec2& uv1);
	// The character's thumbnail, its sprite part fitted into the box, feet on the bottom.
	// hat: the seasonal hat on it (Seasonal.h); the bot card has none.
	static void DrawArt(ImDrawList* draw, int character, ImVec2 min, ImVec2 max, const char* colours, const std::string& key, bool hat = true);
	// The bot card (ReplayAiBotCard.cpp): what it shows, and drawing it (true once everything
	// on it has loaded).
	struct BotCardData;
	static bool DrawBotCard(ImDrawList* draw, ImVec2 size, const BotCardData& card);
	static bool LoadBotCard(const std::wstring& botFolder, BotCardData& out, std::string& error);   // (worker thread)
	// "Making the bot card...", where it was saved (with "Open folder") or why it failed.
	static void DrawBotCardStatus();
	void DrawScorecardModal();
	void DrawDeleteModal();
	void OpenScorecard(const BotEntry& b);
	void StartTraining(const BotEntry& b);
	void StartAddReplays(const BotEntry& b);
	void StartAddFromPlayer(const BotEntry& b);
	void StartAddFromSearch(const BotEntry& b);
	void DuplicateBot(const BotEntry& b);
	void DrawShareBar(bool addButton = true);

	// Ghost Bots page (ReplayAiGhostPage.cpp)
	enum CreateMode { Create_None, Create_FromPlayer, Create_FromSearch, Create_TrainingData, Create_ConfigureSearch };
	BotRef m_dataBot;                   // the bot whose training replays are shown
	BotRef m_trainAfter;                // (unused: BotPipeline carries every bot through its steps)
	BotRef m_pipelineAsked;             // the bot the "training tools?" question was last asked for by its steps
	bool m_trainAskToolsOnly = false;   // that question came from the page's "..." menu: the tools alone, no bot
	bool m_trainAskForPipeline = false; // that question is for a bot's steps (install only; the steps carry on)
	void DrawPipelineCard();
	void DrawJobCard(bool floating);
	unsigned long long m_jobHiddenFor = 0;    // the job (BotPipeline startedMs) the floating card was hidden for
	unsigned long long m_resultClosedFor = 0; // the job whose result card was closed
	int m_pageFrame = -10;                    // ImGui frame the Ghost Bots page last drew its job card in
	float m_jobCardHeight = 0;                // the job card's text column, last frame (the picture is as tall)
	bool JobCardFloats() const;
	int m_createMode = Create_None;
	bool m_embedded = false;            // the wizard is drawn on the page, not in its own window
	bool m_onPage = false;              // drawing the Ghost Bots page right now (its menus stay on the page)
	bool m_buildStarted = false;        // TakeBuildStarted
	unsigned long long m_buildStartedMs = 0;
	unsigned long long m_lastJobSeen = 0;
	bool m_databaseClosedForJob = false, m_reopenDatabase = false;   // BotPipeline startedMs of the last job that popped its window up
	std::string m_currentFolder;        // the folder shown ("" = top level)
	std::string m_dataNotice;           // a short message on the page ("Finish it" could not start...)
	std::string m_retryError;           // why "Try again" on the job card could not start (shown on the card)
	unsigned long long m_retryErrorFor = 0; // the job it is about
	std::vector<std::string> m_folders; // every folder, "A/B" paths (BBCF_IM\ReplayAI\Folders.txt)
	bool m_foldersRead = false;
	char m_folderName[64] = {};         // the name box of the new / rename folder window
	std::string m_renameFolder;         // folder being renamed ("" = making a new one)
	bool m_openFolderName = false, m_openDeleteFolder = false;
	std::string m_deleteFolder;
	void ReadFolders();
	void SaveFolders();
	void MoveBot(const BotEntry& b, const std::string& folder);
	// A folder and everything in it moved (or renamed) to `to`, a full path.
	void MoveFolder(const std::string& from, const std::string& to);
	// Selection on the grid, as in a file explorer: click, Ctrl+click adds or removes, Shift+click
	// takes the range from the last click. Items are "f:<path>" and "b:<bot key>_<character>".
	std::set<std::string> m_selected;
	std::string m_selAnchor;
	std::vector<std::string> m_gridOrder;   // the items in the order the grid drew them last frame
	std::string m_selFolder;                // the folder the selection was made in
	static std::string ItemKey(const BotEntry& b);
	void ClickItem(const std::string& key);
	// Moves the selection into `folder` (a folder is never moved into itself or below itself).
	void MoveSelectionTo(const std::string& folder);
	void DrawGhostHeader();
	// Ghost Bots need 4 GB mode: the page is this notice until the game runs in it.
	void DrawMemoryGate();
	std::string m_laaError;
	// A bot whose load the game's memory cut short: a banner over the page, or (too little to
	// play) a modal saying it could not load.
	void DrawMemoryNotice();
	void DrawMemoryErrorModal();
	struct MemoryCut { uint64_t steamId = 0; int character = -1; int bot = 0; int replays = 0, planned = 0; std::string name; };
	MemoryCut m_memoryError;           // the load the modal is about
	std::string m_memoryShownKey[2];   // per bot: the load already reported (banner closed / modal shown)
	bool m_openMemoryError = false;
	void DrawGhostGrid();
	// The whole collection as one table, no folders: find a bot by what it has (most replays against
	// a character, score, version...). m_view 0 = folders, 1 = list.
	void DrawGhostList();
	// Right-click on empty space of the grid or the list: new folder, create a bot.
	void DrawEmptySpaceMenu();
	bool BotMatchesSearch(const BotEntry& b, const std::string& query) const;
	bool DrawFolderTile(const std::string& path, float w, float h);
	void DrawBotTile(int index, float w, float h);
	void DrawBotMainButton(int index, ImVec2 size);
	void DrawBotInfoTooltip(const BotEntry& b, const std::string& title, const std::string& whose, const std::string& replays);
	void DrawFolderModals();
	void DrawCreateChooser();
	void DrawMoveMenu(const BotEntry& b);
	void DrawWizard();
	void DrawRuntimeCard();
	// The Ghost Bots page's card for a loaded bot (bot 0 or the second bot of bot against bot):
	// ready / playing, and its health in plain sentences (BotRuntime::GetHealth).
	void DrawBotHealthCard(int bot);
	void DrawHealthLines(int bot);
	bool m_healthDetails = false;          // the "Details" of an all-good bot, opened
	float m_healthCardHeight[2] = {};      // the card's text column, last frame (the picture is as tall)
	void DrawTrainerCard();
	void DrawTrainConsent();
	// Training: the bot the "download the training tools?" question is about (-1 = not asking)
	// and which build of the tools is ticked there.
	uint64_t m_trainAskSteam = 0;
	int m_trainAskCharacter = -1;
	bool m_trainAskOpen = false;
	bool m_trainGpu = true;
	bool m_confirmRemoveTools = false;
	void ReadBots();
	void SelectPlayer(uint64_t steamId, const std::string& name, const std::vector<std::string>& otherNames);
	void ResetSelection();

	// Create tab
	char m_query[128] = "";
	float m_stepBottom = 0;   // screen y the wizard step ends at this frame (0 outside the wizard)
	uint64_t m_steamId = 0;
	std::string m_playerName;
	std::vector<std::string> m_otherNames;
	int m_character = -1;
	int m_opponent = -1;          // -1 any
	int m_count = 0;              // 0 = not chosen yet (the recommendation is used)
	// Adding replays to a bot (its menu's "Add replays"): which bot, and how far back the steps go.
	BotRef m_addTarget;           // set: the replays go into this bot, whoever they are from
	bool m_addOnly = false;       // adding: no "which bot" choice, no configure step
	int m_minStep = 0;            // the first step Back reaches
	bool m_addFromSearch = false;
	// What step 4 chose, for the build buttons (drawn there when adding, on step 5 when making)
	BotBuilder::Request m_pendingRequest;
	bool m_pendingCanStart = false, m_pendingCannotList = false;
	std::string m_pendingWhyNot;
	// Step 5's own fields (m_renameText, m_creatorText, m_descText hold the texts)
	int m_cfgVariety = 100;
	std::string m_cfgFilledFor;   // which bot-to-be the suggestions were filled in for
	int m_searchCharacter = -1, m_searchReplays = 0;
	std::function<uint64_t(const std::string&, std::string&)> m_searchBuild;
	// Every matchup at once (m_opponent -1): each opponent brought up to m_perMatchup replays,
	// so the bot is an all-rounder instead of mostly the matchups the player plays most.
	bool m_everyMatchup = false;
	int m_perMatchup = 0;         // 0 = not chosen yet (the recommendation is used)
	// Several opponents (Ctrl / Shift+click in "Against whom?"): each brought up to m_perMatchup,
	// as an all-rounder of those matchups. One opponent is m_opponent (a specialist).
	std::vector<int> m_opponents;
	int m_oppAnchor = -1;         // the last opponent clicked (Shift+click takes the range from it)
	bool m_limitDates = false;    // only replays from a range of years
	bool m_winsOnly = false;      // only matches the player won
	int m_dateFrom = 0, m_dateTo = 0;   // year*10000 + month*100 + day, 0 = open end
	bool m_datesFromBot = false;  // the range was read from the bot being added to
	int m_variant = -2;           // which of the player's bots of this character gets the replays: -2 not chosen yet, -1 a new one
	char m_renameText[64] = {};   // the name field of the bot settings window
	char m_creatorText[64] = {};
	char m_descText[160] = {};
	int m_step = 0;               // wizard step, 0..3
	std::string m_startError;
	bool m_buildResultSeen = true;

	// Tabs
	int m_selectTab = -1;         // tab to switch to on the next frame
	bool m_focusNextFrame = false;

	// My bots
	std::vector<BotEntry> m_bots;
	unsigned long long m_botsReadMs = 0;
	char m_search[64] = "";
	int m_sort = 0;               // 0 name, 1 character, 2 replays, 3 score, 4 newest
	int m_view = 0;               // 0 folders, 1 the list of every bot
	int m_listChar = -1;          // the list: only bots of this character (-1 any)
	int m_listOpp = -1;           // the list: the "against" stat counts replays against this character (-1: its top matchup)
	int m_listSort = 0;           // the list's order: 0 name, 1 against, 2 replays, 3 score, 4 made
	bool m_listDesc = false;
	bool m_openCreateChoice = false;   // the empty-space menu asked for "Create a ghost bot"
	float m_cardHeight = 0;       // height of one bot card, measured: the list scrolls past four
	BotRef m_settingsBot, m_deleteBot, m_scorecardBot, m_paletteBot;
	bool m_openSettings = false, m_openDelete = false, m_openScorecard = false, m_openPalette = false;
	bool m_paletteCustomTab = false;   // the palette picker shows the custom palettes (else the game's colours)
	// Colours chosen in the wizard for a bot not made yet: written to it when its build starts.
	bool m_palettePending = false;     // the picker is open for that bot-to-be
	int m_pendingColour = -1;
	std::string m_pendingPalette;
	ReplayAiScorecard::Card m_card;
	ReplayAiScorecard::View m_cardView;
	std::string m_importPath;     // a picked file that would replace an installed bot: waiting for a yes
	std::string m_importName;
};
