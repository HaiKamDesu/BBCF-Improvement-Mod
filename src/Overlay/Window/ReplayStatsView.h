#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

struct ImDrawList;
struct ImVec2;

// The statistics pages of the replay database window: Overview (the whole database at a glance,
// every number a link to the replays or players behind it), Players (every player, every
// leaderboard: sortable and filterable, who to make a bot of) and a player's profile. Drawn inside
// the replay browser (ReplayBrowserWindow), in its look (DbTheme). Data: ReplayStats (API v2).
//
// Written as a web page would be: cards on a page, plain words, numbers with what they are out
// of, charts instead of tables of numbers; the same pages are meant to be rebuilt as the
// database's website.
namespace ReplayStatsView
{
	enum Page { Page_Overview, Page_Players, Page_Profile };

	// Which replays to list (the browser's replay page, online database).
	struct ReplayQuery
	{
		uint64_t steam = 0;             // a player (left side)
		std::string name;               // their name, when known
		uint64_t opponentSteam = 0;     // the other player (right side), 0 = anyone
		std::string opponentName;       // their name, when known
		int character = -1;             // left side's character
		int opponent = -1;              // right side's character
		int minRank = 0;                // left side's rank, at least
		int dateFrom = 0, dateTo = 0;   // yyyymmdd, 0 = open
		bool newestUpload = false;      // newest uploads first instead of newest matches
	};

	struct Links
	{
		std::function<void(const ReplayQuery&)> showReplays;
		// "Make a bot of this player" (character -1: any).
		std::function<void(uint64_t steamId, int character)> makeBot;
		// A replay started from a page (Match history's Watch): get the windows out of the way.
		std::function<void()> watched;
	};

	// Draws the page into the rest of the window. Returns the page to show next.
	Page Draw(Page page, const Links& links);

	// The Players page as a picker (making a bot: "Who should the bot play like?"): the same list,
	// search and filters, with its own state; a click on a player calls `pick`.
	using PickPlayer = std::function<void(uint64_t steamId, const std::string& name, const std::vector<std::string>& otherNames)>;
	void DrawPlayerPicker(const PickPlayer& pick);

	// Opens a player's profile on the next Draw.
	void OpenProfile(uint64_t steamId, int character = -1);
	// Whether the database answers the statistics (version 2 with stats): -1 not known yet.
	int Available();
	// A flag of the database's /api/v2/capabilities ("match_settings", "replay_filters"...): its
	// value (0 when the server does not have it), -1 while still asking.
	int ServerCapability(const char* key);

	// A rank box you can type in ("lead" finds Leader, "20" LV20): 0 = any. True when changed.
	bool RankPicker(const char* id, int& rank, const char* anyText, float width);
	// What a rank is called: LV1..LV35, Leader, Hero, Kisshin, Hades, Ruler.
	const char* RankName(int rank);
	// The right-click menu of a player (profile, replays, bot, Steam): call between
	// BeginPopup / EndPopup.
	void PlayerMenuItems(uint64_t steamId, int character, const Links& links, bool withProfile);
	// A player's name: the database keeps at most 18 letters (cut with "..."); Steam is asked for
	// the whole one.
	std::string FullPlayerName(const std::string& recorded, uint64_t steamId);

	// What a database replay row shows besides the players (the website's replay rows and match
	// history, ReplayBrowserWindow's rows, the profile's Match history): the music's name ("" when
	// unknown), the stage's picture over [a, z] (false when there is none), and the rounds.
	std::string MusicName(int bgm);
	bool StagePicture(ImDrawList* draw, int stage, ImVec2 a, ImVec2 z, float alpha, float rounding);
	struct MatchFacts
	{
		std::string score;    // "2-1": the rounds of the side asked for first, "" unknown
		std::string length;   // "3:00" of fighting, "" unknown
		std::string tip;      // round by round, for a tooltip ("" unknown)
	};
	// rounds: "<winner 1|2, 0 draw>:<frames>,..." (the API's); first = 0 (P1 first) or 1 (P2 first).
	MatchFacts RoundsFacts(const std::string& rounds, int matchFrames, int first, const std::string& p1, const std::string& p2);
}
