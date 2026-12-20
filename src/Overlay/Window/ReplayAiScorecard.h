#pragma once

#include "imgui.h"

#include <string>
#include <vector>

// The scorecard of a Replay AI bot (feature/replay-ai): how close it plays to the player, metric
// by metric, from a test in replays it never learned from. replayai_scorecard.py writes
// scorecard.txt into the bot's folder (its header documents the format and how scores work);
// this reads and draws it.
namespace ReplayAiScorecard
{
	struct Row
	{
		std::string label, player, bot;
		int n = 0;
	};

	struct Metric
	{
		std::string category, id, title, kind, rowFormat, help;
		double player = 0, bot = 0, score = -1;   // score -1 = shown, not scored
		bool hasPlayer = false, hasBot = false;
		int n = 0;
		std::vector<Row> rows;
	};

	struct Category
	{
		std::string id, title, help;
		double score = -1;
	};

	struct Card
	{
		bool loaded = false;
		double overall = -1;
		std::string date;
		int windows = 0, replays = 0;
		std::vector<Category> categories;
		std::vector<Metric> metrics;
	};

	// What the person has picked in the scorecard window.
	struct View
	{
		int category = -1;               // -1 = every category
		std::vector<std::string> open;   // metrics whose breakdown is shown
	};

	bool Load(const std::wstring& botFolder, Card& out);
	// The overall score alone, for the bot list (-1 = the bot has no scorecard).
	double ReadOverall(const std::wstring& botFolder);
	ImVec4 ScoreColour(double score);
	// A round score pill ("87%"), returns true when clicked.
	bool Badge(const char* id, double score, float height);
	// The whole scorecard, filling the current window: the overall score, the categories as
	// tiles (click one to show only it) and the metrics table (click a metric for its breakdown,
	// right-click to copy).
	void Draw(const Card& card, const std::string& playerName, View& view, float bottomReserve);
}
