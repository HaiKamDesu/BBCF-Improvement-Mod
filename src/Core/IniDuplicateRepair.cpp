#include "IniDuplicateRepair.h"

#include <cstdlib>
#include <set>

namespace IniDuplicateRepair
{
namespace
{
std::string Trim(const std::string& s)
{
	size_t a = 0, b = s.size();
	while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r')) ++a;
	while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) --b;
	return s.substr(a, b - a);
}

std::string Lower(std::string s)
{
	for (char& c : s)
		if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
	return s;
}

bool IsHeader(const std::string& line, std::string* name)
{
	const std::string t = Trim(line);
	if (t.size() < 2 || t.front() != '[' || t.back() != ']')
		return false;
	if (name) *name = Trim(t.substr(1, t.size() - 2));
	return true;
}

bool IsComment(const std::string& t) { return !t.empty() && (t[0] == '#' || t[0] == ';'); }

// What the profile API hands back for a value: trimmed, one pair of surrounding quotes removed.
std::string ApiValue(const std::string& raw)
{
	std::string v = Trim(raw);
	if (v.size() >= 2 && v.front() == '"' && v.back() == '"')
		v = v.substr(1, v.size() - 2);
	return v;
}

// Would the reader end up with the same value from a and b? Settings parses ints with _ttoi,
// floats with _ttof and bools as int != 0, so "1.000000" and "1.0" are the same float.
bool SameEffect(char type, const std::string& a, const std::string& b)
{
	const std::string x = ApiValue(a), y = ApiValue(b);
	switch (type)
	{
	case 'b': return (std::atoi(x.c_str()) != 0) == (std::atoi(y.c_str()) != 0);
	case 'i': return std::atoi(x.c_str()) == std::atoi(y.c_str());
	case 'f': return std::atof(x.c_str()) == std::atof(y.c_str());
	default:  return x == y;
	}
}
}

Result MergeDuplicateSections(const std::string& text, const std::string& section, const KeyLookup& lookup)
{
	Result r;
	r.text = text;

	std::vector<std::string> lines;
	{
		size_t pos = 0;
		while (true)
		{
			const size_t end = text.find('\n', pos);
			if (end == std::string::npos) { lines.push_back(text.substr(pos)); break; }
			lines.push_back(text.substr(pos, end - pos));
			pos = end + 1;
		}
		// A file ending in a newline leaves one empty piece behind; it is not a line.
		if (!lines.empty() && lines.back().empty())
			lines.pop_back();
	}

	const std::string want = Lower(section);
	std::vector<size_t> headers;  // every header line
	std::vector<size_t> targets;  // the [section] ones
	for (size_t i = 0; i < lines.size(); ++i)
	{
		std::string name;
		if (!IsHeader(lines[i], &name)) continue;
		headers.push_back(i);
		if (Lower(name) == want) targets.push_back(i);
	}
	if (targets.size() < 2)
		return r;

	auto blockEnd = [&](size_t header) {
		for (size_t h : headers)
			if (h > header) return h;
		return lines.size();
	};

	const std::string eol = (!lines[targets[0]].empty() && lines[targets[0]].back() == '\r') ? "\r" : "";

	// Keys of the first section: the only ones the profile API ever returned.
	const size_t firstEnd = blockEnd(targets[0]);
	std::set<std::string> present;
	for (size_t i = targets[0] + 1; i < firstEnd; ++i)
	{
		const std::string t = Trim(lines[i]);
		const size_t eq = t.find('=');
		if (t.empty() || IsComment(t) || eq == std::string::npos) continue;
		present.insert(Lower(Trim(t.substr(0, eq))));
	}

	std::vector<std::string> promoted;   // go into the first section as they are
	std::vector<std::string> commented;  // go in behind a '#'
	std::set<size_t> removed;            // later headers and their bodies

	for (size_t n = 1; n < targets.size(); ++n)
	{
		const size_t h = targets[n], end = blockEnd(h);
		removed.insert(h);
		++r.duplicateHeaders;
		std::vector<std::string> pendingComments;
		for (size_t i = h + 1; i < end; ++i)
		{
			removed.insert(i);
			std::string raw = lines[i];
			if (!raw.empty() && raw.back() == '\r') raw.pop_back();
			const std::string t = Trim(raw);
			if (t.empty()) continue;
			if (IsComment(t))
			{
				// The old fstream writer tagged every key it appended this way; noise, not the user's.
				if (t.find("added automatically") == std::string::npos)
					pendingComments.push_back(raw);
				continue;
			}
			const size_t eq = t.find('=');
			if (eq == std::string::npos)
			{
				pendingComments.push_back("# " + t);
				continue;
			}
			const std::string key = Trim(t.substr(0, eq));
			const std::string value = t.substr(eq + 1);
			const std::string id = Lower(key);

			if (present.count(id))
			{
				// The first section (or an earlier fold) already has it, and that value is the one
				// the mod has been running with. This copy was never read.
				++r.droppedDuplicates;
				r.notes.push_back("dropped " + key + "=" + Trim(value) + " (line " + std::to_string(i + 1) +
					"; the value in use comes from the first section)");
				pendingComments.clear();
				continue;
			}
			present.insert(id);

			const KeyInfo info = lookup ? lookup(key) : KeyInfo();
			std::vector<std::string>& into =
				(info.known && !info.absenceMeaningful && SameEffect(info.type, value, info.defaultValue)) ? promoted : commented;
			for (const std::string& c : pendingComments)
				into.push_back(c);
			pendingComments.clear();
			if (&into == &promoted)
			{
				++r.promoted;
				into.push_back(raw);
				r.notes.push_back("moved " + key + "=" + Trim(value) + " into the first section (same as the default it was read as)");
			}
			else
			{
				++r.commentedOut;
				into.push_back("# " + t);
				r.notes.push_back("kept " + key + "=" + Trim(value) + " as a comment (" +
					(info.known ? (info.absenceMeaningful ? "a missing key means something different" : "never read; the default " + info.defaultValue + " was in use")
					            : "not a setting this version reads") + ")");
			}
		}
		for (const std::string& c : pendingComments)
			commented.push_back(c);
	}

	// Where the first section's content ends (its trailing blank lines stay after the new lines).
	size_t insertAt = firstEnd;
	while (insertAt > targets[0] + 1 && Trim(lines[insertAt - 1]).empty())
		--insertAt;

	std::vector<std::string> out;
	out.reserve(lines.size());
	for (size_t i = 0; i < lines.size(); ++i)
	{
		if (i == insertAt)
		{
			for (const std::string& l : promoted)
				out.push_back(l + eol);
			if (!commented.empty())
			{
				out.push_back(eol);
				out.push_back("# Not in use: these were under a repeated [Settings] header, which is never read," + eol);
				out.push_back("# so the game ran without them. Remove the # in front of a line to use it." + eol);
				for (const std::string& l : commented)
					out.push_back(l + eol);
			}
		}
		if (removed.count(i)) continue;
		out.push_back(lines[i]);
	}
	if (insertAt == lines.size())
	{
		// Unreachable (insertAt <= firstEnd < a later header), kept so a malformed case cannot lose keys.
		for (const std::string& l : promoted) out.push_back(l + eol);
		for (const std::string& l : commented) out.push_back(l + eol);
	}
	// The removed blocks took the file's tail of blank lines with them; drop any left dangling.
	while (!out.empty() && Trim(out.back()).empty())
		out.pop_back();

	std::string joined;
	for (const std::string& l : out)
	{
		joined += l;
		joined += '\n';
	}
	r.text = joined;
	r.changed = joined != text;
	return r;
}
}
