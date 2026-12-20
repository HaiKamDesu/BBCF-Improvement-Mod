#pragma once

#include "ReplayDb.h"

#include <memory>
#include <string>

// Statistics of the replay database (API version 2, backend/stats.py on the server): the
// database-wide overview, the player directory, leaderboards, profiles. The UI asks every frame;
// each distinct question goes to the server once (two at a time, on a worker thread) and its
// answer is kept for a while, so drawing never waits on the network and the server sees one
// request per question, not one per frame.
namespace ReplayStats
{
	enum State { Idle, Loading, Ready, Failed };

	struct Result
	{
		State state = Idle;
		std::shared_ptr<const ReplayDb::JsonValue> json;   // the last good answer (kept while a newer one loads)
		std::string error;
		bool notFound = false;   // the server says this player has nothing on the database (ReplayDb::IsPlayerNotFound)
		unsigned serial = 0;   // changes whenever json does (for views that convert it once)
	};

	// The answer to GET <path> (e.g. "/api/v2/stats/overview"), asked when it is not known or
	// older than maxAgeSeconds. Never blocks.
	Result Fetch(const std::string& path, int maxAgeSeconds = 300);

	// Forget every answer (a "refresh" button).
	void Clear();

	// "?a=1&b=x" helpers.
	std::string Escape(const std::string& text);
}
