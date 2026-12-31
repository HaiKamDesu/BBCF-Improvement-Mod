#pragma once
// SharedMusic\index.txt, one kept song a line (2026-12-26):
//   hash|rate|channels|duration|audioBytes|art|fromId|fromName|title
// '|' is the separator, and Steam names may hold one ("PK | Guaripolo"). Builds up to 9.0.1
// wrote the name as it is and read the name as everything up to the 8th '|', so such a name
// came back cut at its own '|' and the rest of it glued in front of the title (CleanTitle drops
// '|'): "PK " from "PK  GuaripoloCF Field 1 (Main Menu)" - and the next save wrote it so.
// Now the name is written with '%' and '|' as %25 / %7C, and read as everything between the
// 7th '|' and the LAST one (a title never holds '|'), so a name with a raw '|' (an older file
// that was never saved again) still reads whole. A line already merged by an older build is
// put right once the real name is known (RepairMerged). Pure string code, no Windows.
#include <cstdlib>
#include <string>
#include <vector>

namespace MusicShareIndex
{
	inline std::string EncodeField(const std::string& s)
	{
		std::string out;
		out.reserve(s.size());
		for (char c : s)
		{
			if (c == '%') out += "%25";
			else if (c == '|') out += "%7C";
			else out += c;
		}
		return out;
	}

	// Only the two escapes EncodeField makes are undone; any other '%' stays as it is.
	inline std::string DecodeField(const std::string& s)
	{
		std::string out;
		out.reserve(s.size());
		for (size_t i = 0; i < s.size(); ++i)
		{
			if (s[i] == '%' && i + 2 < s.size())
			{
				const std::string hex = s.substr(i + 1, 2);
				if (hex == "25" || hex == "7C" || hex == "7c")
				{
					out += hex == "25" ? '%' : '|';
					i += 2;
					continue;
				}
			}
			out += s[i];
		}
		return out;
	}

	struct Line
	{
		std::vector<std::string> fixed;   // the first 7 fields, as written
		std::string fromName;             // decoded
		std::string title;                // raw (the caller cleans it)
		bool maybeMerged = false;         // could be an older build's merged name (see RepairMerged)
	};

	inline bool Split(const std::string& line, Line& out)
	{
		out = Line();
		size_t at = 0;
		for (int k = 0; k < 7; ++k)
		{
			const size_t bar = line.find('|', at);
			if (bar == std::string::npos) return false;
			out.fixed.push_back(line.substr(at, bar - at));
			at = bar + 1;
		}
		const size_t last = line.rfind('|');
		if (last == std::string::npos || last < at) return false;   // no name|title left
		out.fromName = DecodeField(line.substr(at, last - at));
		out.title = line.substr(last + 1);
		// "PK " + " GuaripoloCF Field 1": the name's own '|' was where the cut fell.
		out.maybeMerged = !out.fromName.empty() && !out.title.empty() && out.fromName.back() == ' ' && out.title.front() == ' ';
		return true;
	}

	inline std::string Join(const std::vector<std::string>& fixed, const std::string& fromName, const std::string& title)
	{
		std::string s;
		for (const std::string& f : fixed) { s += f; s += '|'; }
		s += EncodeField(fromName);
		s += '|';
		s += title;
		return s;
	}

	// A line an older build merged, put right with the sender's real name: the stored name is
	// the real one up to its first '|', and the stored title starts with the rest of it (its
	// other '|' dropped). True when it matched and was repaired.
	inline bool RepairMerged(std::string& fromName, std::string& title, const std::string& realName)
	{
		const size_t bar = realName.find('|');
		if (bar == std::string::npos) return false;
		if (fromName != realName.substr(0, bar)) return false;
		std::string rest;
		for (size_t i = bar + 1; i < realName.size(); ++i)
			if (realName[i] != '|') rest += realName[i];
		if (rest.empty() || title.size() <= rest.size() || title.compare(0, rest.size(), rest) != 0) return false;
		std::string fixedTitle = title.substr(rest.size());
		while (!fixedTitle.empty() && fixedTitle.front() == ' ') fixedTitle.erase(fixedTitle.begin());
		if (fixedTitle.empty()) return false;
		fromName = realName;
		title = fixedTitle;
		return true;
	}
}
