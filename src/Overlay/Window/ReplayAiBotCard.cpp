// The Ghost Bot card: "Export Bot Card PNG..." in a bot's menu. One picture of the bot that a
// player posts next to its .bbcfbot (Discord's #ghost-bot-entries), the way palette entries post
// the mod's palette sheet: the character in the bot's colours, its name, who it plays like, who
// made it, how many replays from when, its scorecard, its description and its replays against
// every character (does it know the matchup you play?). Drawn with the
// overlay's own draw lists and textures into a picture of its own size (OffscreenImage), so it
// looks like the Ghost Bots page and needs no other library.
#include "ReplayAiWindow.h"
#include "ReplayAiScorecard.h"
#include "DbTheme.h"

#include "Core/Localization.h"
#include "Core/info.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/ReplayAi/BotData.h"
#include "Game/ReplayAi/BotPackage.h"
#include "Game/characters.h"
#include "Network/TestLink.h"
#include "Overlay/OffscreenImage.h"
#include "Palette/EffectSheets.h"
#include "Palette/PaletteThumbnails.h"
#include "Palette/impl_format.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <Windows.h>
#include <shellapi.h>
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern const char* implTemplates[];

struct ReplayAiWindow::BotCardData
{
	BotEntry bot;
	std::vector<std::string> players;   // whose replays it learned from, the bot's own player first
	int firstDate = 0, lastDate = 0;    // its replays' dates (yyyymmdd), 0 = unknown
	ReplayAiScorecard::Card score;
	int builtDate = 0;                  // yyyymmdd: the scorecard's date, else when it was recorded
	int perOpponent[40] = {};           // replays against each character (bot.ini Opponents)
	bool haveOpponents = false;
};

namespace
{
	constexpr int kCardW = 1200, kCardH = 630;   // the size Discord and most sites show as a large preview

	// ---- status, for the page (under the bot list)
	std::mutex g_cardMutex;
	bool g_cardBusy = false;
	bool g_cardFailed = false;
	std::string g_cardMessage, g_cardPath;

	void SetCardStatus(bool busy, bool failed, const std::string& message, const std::string& path = std::string())
	{
		std::lock_guard<std::mutex> lock(g_cardMutex);
		g_cardBusy = busy;
		g_cardFailed = failed;
		g_cardMessage = message;
		g_cardPath = path;
	}

	// The base look, not the seasonal one: the card is the bot's, not December's.
	ImU32 C(const ImVec4& c, float a = 1.0f) { return ImGui::ColorConvertFloat4ToU32(ImVec4(c.x, c.y, c.z, c.w * a)); }
	ImVec4 Rgb(float r, float g, float b) { return ImVec4(r, g, b, 1); }
	const ImVec4 kAccent = Rgb(0.27f, 0.56f, 0.96f), kAccentHover = Rgb(0.36f, 0.64f, 1.0f);
	const ImVec4 kText = Rgb(0.93f, 0.95f, 0.98f), kTextSoft = Rgb(0.66f, 0.71f, 0.79f), kTextFaint = Rgb(0.45f, 0.50f, 0.58f);
	const ImVec4 kWindowBg = Rgb(0.055f, 0.066f, 0.086f), kPanel = Rgb(0.090f, 0.106f, 0.137f), kRow = Rgb(0.105f, 0.124f, 0.160f);
	const ImVec4 kField = Rgb(0.145f, 0.170f, 0.215f), kLine = Rgb(0.20f, 0.24f, 0.30f), kBarTrack = Rgb(0.14f, 0.16f, 0.20f);

	std::string CharName(int c) { return c >= 0 && c < getCharactersCount() ? getCharacterNameByIndexA(c) : std::string(); }
	std::string Commas(long long v)
	{
		std::string digits = std::to_string(v), out;
		for (size_t i = 0; i < digits.size(); ++i)
		{
			if (i && (digits.size() - i) % 3 == 0)
				out += ',';
			out += digits[i];
		}
		return out;
	}
	// "Oct" / "Oct" (es: "oct" from "Octubre"): the localized month's first three letters.
	std::string Month3(int month)
	{
		static const char* const kMonths[12] = { "January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December" };
		if (month < 1 || month > 12)
			return std::string();
		const std::string& full = L(kMonths[month - 1]);
		size_t n = 0;
		for (int letters = 0; n < full.size() && letters < 3; ++letters)
			do { ++n; } while (n < full.size() && ((unsigned char)full[n] & 0xC0) == 0x80);
		return full.substr(0, n);
	}
	std::string MonthYear(int ymd) { return Month3(ymd / 100 % 100) + " " + std::to_string(ymd / 10000); }
	std::string DayMonthYear(int ymd) { return std::to_string(ymd % 100) + " " + MonthYear(ymd); }
	// "Oct 2026", "Oct - Dec 2026", "Nov 2025 - Jan 2026" (en dashes)
	std::string DateRange(int a, int b)
	{
		if (!a || !b)
			return std::string();
		if (a / 100 == b / 100)
			return MonthYear(a);
		if (a / 10000 == b / 10000)
			return Month3(a / 100 % 100) + " \xE2\x80\x93 " + MonthYear(b);
		return MonthYear(a) + " \xE2\x80\x93 " + MonthYear(b);
	}

	// ---- text, all in the card's font at a given size
	ImFont* Font() { return OffscreenImage::Font(); }
	ImVec2 Measure(float size, const std::string& s) { return Font()->CalcTextSizeA(size, FLT_MAX, 0, s.c_str(), s.c_str() + s.size()); }
	void Text(ImDrawList* draw, float size, ImVec2 pos, ImU32 col, const std::string& s)
	{
		draw->AddText(Font(), size, pos, col, s.c_str(), s.c_str() + s.size());
	}
	// Cut to a width with an ellipsis (whole UTF-8 letters). force: the ellipsis even when it
	// fits (more text follows).
	std::string Fit(float size, const std::string& s, float width, bool force = false)
	{
		if (!force && Measure(size, s).x <= width)
			return s;
		const std::string dots = "\xE2\x80\xA6";
		const float dw = Measure(size, dots).x;
		size_t n = s.size();
		if (force && Measure(size, s).x + dw <= width)
			n = s.size();
		else while (n > 0)
		{
			do { --n; } while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80);
			if (Font()->CalcTextSizeA(size, FLT_MAX, 0, s.c_str(), s.c_str() + n).x + dw <= width)
				break;
		}
		while (n > 0 && s[n - 1] == ' ')
			--n;
		return s.substr(0, n) + dots;
	}
	// The biggest size from `size` down to `minSize` at which s fits the width (then cut).
	float FitSize(float size, float minSize, const std::string& s, float width)
	{
		const float w = Measure(size, s).x;
		return w <= width ? size : (std::max)(minSize, size * width / w);
	}
	// Wrapped to a width, at most maxLines lines; the last one cut with an ellipsis when more is left.
	std::vector<std::string> Wrap(float size, const std::string& text, float width, int maxLines)
	{
		std::vector<std::string> lines;
		const char* p = text.c_str();
		const char* end = p + text.size();
		while (p < end && (int)lines.size() < maxLines)
		{
			const char* nl = (const char*)memchr(p, '\n', end - p);
			const char* paraEnd = nl ? nl : end;
			const char* cut = Font()->CalcWordWrapPosition(size, p, paraEnd, width);
			if (cut <= p)
				cut = p + 1;
			std::string line(p, cut);
			while (!line.empty() && (line.back() == ' ' || line.back() == '\r'))
				line.pop_back();
			p = cut;
			while (p < paraEnd && *p == ' ')
				++p;
			if (p == paraEnd && nl)
				++p;
			if ((int)lines.size() == maxLines - 1 && p < end)
				line = Fit(size, line, width, true);   // the last line there is room for, and more is left
			lines.push_back(line);
		}
		return lines;
	}

	int YmdFromFileTime(unsigned long long ft)
	{
		if (!ft)
			return 0;
		FILETIME f, local;
		f.dwLowDateTime = (DWORD)ft;
		f.dwHighDateTime = (DWORD)(ft >> 32);
		SYSTEMTIME st;
		if (!FileTimeToLocalFileTime(&f, &local) || !FileTimeToSystemTime(&local, &st))
			return 0;
		return st.wYear * 10000 + st.wMonth * 100 + st.wDay;
	}

	std::wstring IniString(const std::wstring& ini, const wchar_t* key, DWORD size = 1024)
	{
		std::vector<wchar_t> buf(size);
		GetPrivateProfileStringW(L"Bot", key, L"", buf.data(), size, ini.c_str());
		return buf.data();
	}

	// ---- replays per matchup
	// A matchup with kMatchupOwn replays or more is played from its own replays only
	// (BotRuntime matchupOnlyMin); below that the bot also borrows from its other matchups,
	// which plays less like the player. Under kMatchupFew it has fewer games of the matchup
	// than the smallest bot ever measured on its own (25 replays, 77/100), so the bot has seen
	// little of what that character does.
	constexpr int kMatchupOwn = 100, kMatchupFew = 25;
	ImVec4 MatchupColour(int n)
	{
		return ReplayAiScorecard::ScoreColour(n >= kMatchupOwn ? 95.0 : n >= kMatchupFew ? 70.0 : 0.0);
	}

	// The image part of a matchup tile (the count goes under it), from its top-left corner.
	constexpr float kHeadInset = 3, kCountH = 27;
	ImVec2 HeadBoxSize(float cellW, float cellH) { return ImVec2(cellW - kHeadInset * 2, cellH - kHeadInset - kCountH); }

	bool Ready(int c, const char* colours, const std::string& key)
	{
		if (c < 0 || c >= getCharactersCount() || !PaletteThumbnails::IsAvailable(c))
			return true;   // nothing to wait for: the card draws without the art
		ImVec2 uv0(0, 0), uv1(1, 1);
		const char* palette = colours ? colours : implTemplates[c] + offsetof(IMPL_t, palData) + offsetof(IMPL_data_t, file0);
		// the full-size sprite, or the game files have none (the thumbnail is drawn then)
		return PaletteThumbnails::GetLarge(c, colours ? key : std::string("\x01template"), palette, uv0, uv1) != 0 || EffectSheets::IdleSettled(c);
	}
}

// The matchup tiles: two rows of every character across the card.
void ReplayAiWindow::MatchupCellSize(float& cellW, float& cellH)
{
	const int n = (std::min)(40, getCharactersCount());
	const int perRow = (n + 1) / 2;
	const float gx0 = 36, gx1 = kCardW - 36, gap = 6;
	cellW = (gx1 - gx0 - gap * (perRow - 1)) / perRow;
	cellH = 78;
}

// The head and shoulders of a character's thumbnail for its matchup tile, in thumbnail pixels.
// Most characters have a crop set by hand (kCrops); the rest are found: from the top of the head
// down 30% of the figure, centred on the head (the crop's width follows the tile's shape).
bool ReplayAiWindow::CardHeadCrop(int c, int texW, int texH, HeadCropPx& out)
{
	if (texW <= 0 || texH <= 0)
		return false;
	// Set by hand, in pixels of the 160x200 thumbnail: the crop's centre x, top and height.
	struct Crop { int c; float cx, top, height; };
	static const Crop kCrops[] = {
		{ CharIndex_Ragna,      76.0f,  0.5f, 56.5f }, { CharIndex_Noel,       76.5f,  9.5f, 58.0f },
		{ CharIndex_Rachel,     81.5f, 36.5f, 56.5f }, { CharIndex_Taokaka,    92.0f,  5.5f, 56.5f },
		{ CharIndex_Tager,      87.0f, 12.0f, 52.0f }, { CharIndex_Litchi,     82.5f, 11.5f, 56.5f },
		{ CharIndex_Arakune,    22.0f, 22.5f, 43.0f }, { CharIndex_Bang,       78.5f, 18.5f, 53.5f },
		{ CharIndex_Carl,       74.0f, 16.0f, 56.5f }, { CharIndex_Hakumen,    66.5f,  8.0f, 55.5f },
		{ CharIndex_Nu,         54.0f,  9.5f, 56.5f }, { CharIndex_Hazama,     77.0f,  0.5f, 56.5f },
		{ CharIndex_Mu,         55.0f,  5.0f, 56.5f }, { CharIndex_Makoto,     80.5f,  8.5f, 56.5f },
		{ CharIndex_Valkenhayn, 80.5f,  0.5f, 56.5f }, { CharIndex_Platinum,   64.0f, 23.0f, 56.5f },
		{ CharIndex_Bullet,     61.0f,  7.5f, 56.5f }, { CharIndex_Nine,       60.5f, 20.0f, 56.5f },
		{ CharIndex_Naoto,      82.5f,  7.5f, 56.5f }, { CharIndex_Izanami,    72.0f,  6.0f, 56.5f },
		{ CharIndex_Susanoo,    39.5f, 51.5f, 56.5f }, { CharIndex_Es,         70.5f, 23.0f, 52.0f },
		{ CharIndex_Mai,        51.0f, 25.0f, 48.5f }, { CharIndex_Jubei,      78.0f, 19.0f, 56.5f } };
	for (const Crop& k : kCrops)
		if (k.c == c)
		{
			out.cx = k.cx;
			out.top = k.top;
			out.height = k.height;
			return true;
		}
	ImVec2 bounds0, bounds1;
	float hx = 0, hy = 0, hw = 0;
	if (!ArtBounds(c, bounds0, bounds1) || !PaletteThumbnails::HeadTop(c, &hx, &hy, &hw) || bounds1.y <= bounds0.y)
		return false;
	float cellW = 0, cellH = 0;
	MatchupCellSize(cellW, cellH);
	const ImVec2 box = HeadBoxSize(cellW, cellH);
	const float aspect = box.x / box.y;
	const float figure = bounds1.y - bounds0.y;
	const float h = figure * 0.30f;
	const float w = (std::min)(1.0f, h * aspect * texH / texW);
	const float top = (std::max)(0.0f, hy - figure * 0.03f);
	const float left = (std::min)((std::max)(0.0f, hx - w * 0.5f), 1.0f - w);
	out.cx = (left + w * 0.5f) * texW;
	out.top = top * texH;
	out.height = h * texH;
	return true;
}

bool ReplayAiWindow::DrawMatchupCell(ImDrawList* draw, int c, ImVec2 p, float cellW, float cellH, int count)
{
	bool ready = true;
	const ImVec4 tier = MatchupColour(count);
	draw->AddRectFilled(p, ImVec2(p.x + cellW, p.y + cellH), count > 0 ? C(tier, 0.14f) : C(kField, 0.30f), 8.0f);
	// the head, from the character's thumbnail in its first colour
	const ImVec2 box = HeadBoxSize(cellW, cellH);
	const ImVec2 i0(p.x + kHeadInset, p.y + kHeadInset), i1(i0.x + box.x, i0.y + box.y);
	int tw = 0, th = 0;
	ImTextureID tex = 0;
	if (c >= 0 && c < getCharactersCount() && PaletteThumbnails::IsAvailable(c))
	{
		tex = PaletteThumbnails::Get(c, "\x01template", implTemplates[c] + offsetof(IMPL_t, palData) + offsetof(IMPL_data_t, file0), &tw, &th);
		if (!tex)
			ready = false;
	}
	HeadCropPx crop;
	if (tex && CardHeadCrop(c, tw, th, crop) && crop.height > 0)
	{
		// the crop in uv; a crop past the thumbnail's edge shows only the part on it
		const float cropW = crop.height * box.x / box.y;
		ImVec2 uv0((crop.cx - cropW * 0.5f) / tw, crop.top / th), uv1(uv0.x + cropW / tw, uv0.y + crop.height / th);
		const ImVec2 v0((std::max)(0.0f, uv0.x), (std::max)(0.0f, uv0.y)), v1((std::min)(1.0f, uv1.x), (std::min)(1.0f, uv1.y));
		if (v1.x > v0.x && v1.y > v0.y)
		{
			const ImVec2 s0(i0.x + (v0.x - uv0.x) / (uv1.x - uv0.x) * box.x, i0.y + (v0.y - uv0.y) / (uv1.y - uv0.y) * box.y);
			const ImVec2 s1(i0.x + (v1.x - uv0.x) / (uv1.x - uv0.x) * box.x, i0.y + (v1.y - uv0.y) / (uv1.y - uv0.y) * box.y);
			draw->PushClipRect(i0, i1, true);
			draw->AddImage(tex, s0, s1, v0, v1, count > 0 ? IM_COL32(255, 255, 255, 255) : IM_COL32(150, 150, 150, 70));
			draw->PopClipRect();
		}
	}
	else
	{
		const std::string initials = CharName(c).substr(0, 3);
		const ImVec2 s = Measure(18, initials);
		Text(draw, 18, ImVec2((i0.x + i1.x - s.x) * 0.5f, (i0.y + i1.y - s.y) * 0.5f), C(count > 0 ? kTextSoft : kTextFaint, count > 0 ? 1.0f : 0.5f), initials);
	}
	const std::string num = count > 0 ? Commas(count) : std::string("0");
	const float ns = FitSize(24, 15, num, cellW - 6);
	const ImVec2 nsz = Measure(ns, num);
	Text(draw, ns, ImVec2(p.x + (cellW - nsz.x) * 0.5f, p.y + cellH - kCountH + (26 - nsz.y) * 0.5f), count > 0 ? C(tier) : C(kTextFaint, 0.6f), num);
	return ready;
}

bool ReplayAiWindow::ExportBotCard(const std::wstring& botFolder, const std::string& pngPath)
{
	{
		std::lock_guard<std::mutex> lock(g_cardMutex);
		if (g_cardBusy || OffscreenImage::Busy())
			return false;
		g_cardBusy = true;
		g_cardFailed = false;
		g_cardMessage = L("Making the bot card...");
		g_cardPath.clear();
	}
	LOG(1, "[BotCard] %s -> %s\n", utf16_to_utf8(botFolder).c_str(), pngPath.c_str());
	try
	{
		std::thread([botFolder, pngPath]() {
			auto card = std::make_shared<BotCardData>();
			std::string error;
			if (!LoadBotCard(botFolder, *card, error))
			{
				LOG(1, "[BotCard] FAILED reading the bot: %s\n", error.c_str());
				SetCardStatus(false, true, FormatText(L("Could not make the bot card: %s").c_str(), error.c_str()));
				return;
			}
			const bool started = OffscreenImage::Request(kCardW, kCardH, pngPath,
				[card](ImDrawList* draw, ImVec2 size) { return DrawBotCard(draw, size, *card); },
				[pngPath](bool ok, const std::string& err) {
					if (ok)
						SetCardStatus(false, false, FormatText(L("Bot card saved to %s").c_str(), pngPath.c_str()), pngPath);
					else
						SetCardStatus(false, true, FormatText(L("Could not make the bot card: %s").c_str(), err.c_str()));
				});
			if (!started)
				SetCardStatus(false, true, FormatText(L("Could not make the bot card: %s").c_str(), "another picture is being saved"));
		}).detach();
	}
	catch (...)
	{
		SetCardStatus(false, true, FormatText(L("Could not make the bot card: %s").c_str(), "no thread"));
		return false;
	}
	return true;
}

// What the card shows, from the bot's folder (worker thread: a few small files).
bool ReplayAiWindow::LoadBotCard(const std::wstring& folder, BotCardData& out, std::string& error)
{
	const std::wstring ini = folder + L"\\bot.ini", custom = folder + L"\\custom.ini";
	if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES)
	{
		error = "no bot.ini in " + utf16_to_utf8(folder);
		return false;
	}
	auto& b = out.bot;
	b.folder = folder;
	b.name = BotData::BotIniName(folder, "?");
	b.steamId = _wcstoui64(IniString(ini, L"SteamId").c_str(), nullptr, 10);
	b.character = GetPrivateProfileIntW(L"Bot", L"Character", -1, ini.c_str());
	b.replays = GetPrivateProfileIntW(L"Bot", L"Replays", 0, ini.c_str());
	b.playerColour = (int)GetPrivateProfileIntW(L"Bot", L"Colour", -1, ini.c_str());
	{
		// which of the player's bots ("..._v2"), as the list reads it
		const size_t slash = folder.find_last_of(L"\\/");
		const std::wstring leaf = slash == std::wstring::npos ? folder : folder.substr(slash + 1);
		const size_t v = leaf.rfind(L"_v");
		const int variant = v != std::wstring::npos ? _wtoi(leaf.c_str() + v + 2) : 0;
		if (variant > 0 && variant < BotData::kMaxVariants)
			b.steamId = BotData::BotKey(b.steamId, variant);
	}
	b.title = utf16_to_utf8(IniString(custom, L"Title"));
	b.colour = (int)GetPrivateProfileIntW(L"Bot", L"Colour", -1, custom.c_str());
	b.palette = utf16_to_utf8(IniString(custom, L"Palette"));
	b.creator = utf16_to_utf8(IniString(custom, L"Creator"));
	b.description = utf16_to_utf8(IniString(custom, L"Description", 4096));
	b.mixed = GetPrivateProfileIntW(L"Bot", L"Mixed", 0, custom.c_str()) != 0;
	b.dateFrom = GetPrivateProfileIntW(L"Bot", L"DateFrom", 0, custom.c_str());
	b.dateTo = GetPrivateProfileIntW(L"Bot", L"DateTo", 0, custom.c_str());
	if (b.character < 0 || b.character >= getCharactersCount())
	{
		error = "bot.ini names no character";
		return false;
	}

	// whose replays: its player, then the others it learned from (custom.ini Players, tab-separated)
	if (!BotData::IsList(b.steamId))
		out.players.push_back(b.name);
	{
		const std::wstring others = IniString(custom, L"Players", 4096);
		for (size_t at = 0; at < others.size(); )
		{
			const size_t tab = others.find(L'\t', at);
			const size_t end = tab == std::wstring::npos ? others.size() : tab;
			const std::string who = utf16_to_utf8(others.substr(at, end - at));
			if (!who.empty() && std::find(out.players.begin(), out.players.end(), who) == out.players.end())
				out.players.push_back(who);
			at = end + 1;
		}
	}

	// the replays' dates (dates.tsv: "<replay file>\t<yyyymmdd>" each)
	{
		std::ifstream f(folder + L"\\dates.tsv");
		std::string line;
		while (std::getline(f, line))
		{
			const size_t tab = line.find('\t');
			if (tab == std::string::npos)
				continue;
			const int d = atoi(line.c_str() + tab + 1);
			if (d < 19900101 || d > 21000101)
				continue;
			out.firstDate = out.firstDate ? (std::min)(out.firstDate, d) : d;
			out.lastDate = (std::max)(out.lastDate, d);
		}
		if (!out.firstDate && b.dateFrom && b.dateTo)
		{
			out.firstDate = b.dateFrom;
			out.lastDate = b.dateTo;
		}
	}

	// replays per matchup: bot.ini Opponents ("<character>:<replays>,..."); a bot from before
	// bot.ini carried it ("" - the list writes it once worked out) is counted from its recordings
	{
		const std::wstring opponents = IniString(ini, L"Opponents", 1024);
		for (const wchar_t* p = opponents.c_str(); *p; )
		{
			wchar_t* end = nullptr;
			const long c = wcstol(p, &end, 10);
			if (end == p || *end != L':')
				break;
			const long n = wcstol(end + 1, &end, 10);
			if (c >= 0 && c < 40 && n > 0)
				out.perOpponent[c] = (int)n;
			out.haveOpponents = true;
			if (*end != L',')
				break;
			p = end + 1;
		}
		if (opponents == L"-")
			out.haveOpponents = true;   // worked out: no replays
		else if (opponents.empty())
		{
			FILE* f = nullptr;
			if (_wfopen_s(&f, (folder + L"\\frames.bin").c_str(), L"rb") == 0 && f)
			{
				BotData::SegmentHeader sh;
				while (fread(&sh, sizeof(sh), 1, f) == 1 && sh.magic == BotData::kSegmentMagic)
				{
					if (sh.oppChar < 40)
						++out.perOpponent[sh.oppChar];
					out.haveOpponents = true;
					if (fseek(f, sh.compressedSize, SEEK_CUR) != 0)
						break;
				}
				fclose(f);
			}
		}
	}

	ReplayAiScorecard::Load(folder, out.score);
	{
		int y = 0, m = 0, d = 0;
		if (out.score.loaded && sscanf_s(out.score.date.c_str(), "%d-%d-%d", &y, &m, &d) == 3)
			out.builtDate = y * 10000 + m * 100 + d;
		if (!out.builtDate)
		{
			WIN32_FILE_ATTRIBUTE_DATA fa;
			if (GetFileAttributesExW((folder + L"\\frames.bin").c_str(), GetFileExInfoStandard, &fa))
				out.builtDate = YmdFromFileTime(((unsigned long long)fa.ftLastWriteTime.dwHighDateTime << 32) | fa.ftLastWriteTime.dwLowDateTime);
		}
	}
	return true;
}

bool ReplayAiWindow::DrawBotCard(ImDrawList* draw, ImVec2 size, const BotCardData& card)
{
	const BotEntry& b = card.bot;
	const float W = size.x, H = size.y;
	std::string key;
	const char* colours = BotPaletteData(b, key);
	bool ready = Ready(b.character, colours, key);

	// the card: the window's colour, a soft glow of the accent behind the character
	draw->AddRectFilled(ImVec2(0, 0), size, C(kWindowBg));
	draw->AddRectFilled(ImVec2(16, 16), ImVec2(W - 16, H - 16), C(kPanel), 22.0f);
	draw->AddRect(ImVec2(16, 16), ImVec2(W - 16, H - 16), C(kLine, 0.9f), 22.0f, 0, 1.5f);

	// Two parts: the bot on top (the character, who it is, its scorecard), and across the
	// bottom its replays against every character (whether it knows the matchup you play).
	const float topBottom = 390;

	// ---- the character, in the bot's colours
	const ImVec2 artMin(36, 36), artMax(416, topBottom);
	draw->AddRectFilledMultiColor(artMin, artMax, C(kField, 0.55f), C(kField, 0.55f), C(kAccent, 0.30f), C(kAccent, 0.30f));
	// (rounded corners for the gradient: the panel's colour over its square ones)
	{
		const float r = 16.0f;
		const ImDrawListFlags flags = draw->Flags;
		draw->Flags &= ~ImDrawListFlags_AntiAliasedFill;   // (a fan from the corner: not convex, so no AA fringe; the border covers the edge)
		for (int corner = 0; corner < 4; ++corner)
		{
			const ImVec2 centre(corner & 1 ? artMax.x - r : artMin.x + r, corner & 2 ? artMax.y - r : artMin.y + r);
			const float a0 = corner == 0 ? IM_PI : corner == 1 ? IM_PI * 1.5f : corner == 2 ? IM_PI * 0.5f : 0.0f;
			draw->PathLineTo(ImVec2(corner & 1 ? artMax.x : artMin.x, corner & 2 ? artMax.y : artMin.y));
			draw->PathArcTo(centre, r, a0, a0 + IM_PI * 0.5f, 12);
			draw->PathFillConvex(C(kPanel));
		}
		draw->Flags = flags;
	}
	draw->PushClipRect(artMin, artMax, true);
	DrawArt(draw, b.character, ImVec2(artMin.x + 14, artMin.y + 18), ImVec2(artMax.x - 14, artMax.y - 8), colours, key, false);
	draw->PopClipRect();
	draw->AddRect(artMin, artMax, C(kLine, 0.8f), 16.0f, 0, 1.0f);

	// ---- who it is
	const float x0 = artMax.x + 36, x1 = W - 44, tw = x1 - x0;
	float y = 36;
	{
		const std::string label = L("GHOST BOT");
		const float ls = 17;
		const ImVec2 ts = Measure(ls, label);
		const float pillH = ts.y + 8;
		draw->AddRectFilled(ImVec2(x0, y), ImVec2(x0 + ts.x + 20, y + pillH), C(kAccent, 0.18f), 6.0f);
		Text(draw, ls, ImVec2(x0 + 10, y + 4), C(kAccentHover), label);
		// the mod and when the bot was built, on the same line at the right
		std::string made = std::string("BBCF Improvement Mod ") + MOD_VERSION;
		if (card.builtDate)
			made += "  \xC2\xB7  " + FormatText(L("Built %s").c_str(), DayMonthYear(card.builtDate).c_str());
		const float ms = 16;
		const float room = tw - ts.x - 40;
		const std::string shown = Fit(ms, made, room);
		const ImVec2 msz = Measure(ms, shown);
		Text(draw, ms, ImVec2(x1 - msz.x, y + (pillH - msz.y) * 0.5f), C(kTextFaint), shown);
		y += pillH + 8;
	}
	const std::string fromSearch = BotData::IsList(b.steamId) ? L("From a replay search") : std::string();
	const std::string title = !b.title.empty() ? b.title : fromSearch.empty() ? b.name + "'s " + CharName(b.character) : CharName(b.character);
	{
		const float ts = FitSize(52, 36, title, tw);
		Text(draw, ts, ImVec2(x0 - 2, y), C(kText), Fit(ts, title, tw));
		y += ts * 1.12f + 2;
	}
	Text(draw, 25, ImVec2(x0, y), C(kAccentHover), Fit(25, CharName(b.character), tw));
	y += 25 * 1.25f + 4;

	// plays like (up to three names, then +N); made by, replays, dates
	{
		std::string who;
		if (!fromSearch.empty())
			who = fromSearch;
		else
		{
			std::string names;
			const int shown = (std::min)(3, (int)card.players.size());
			for (int i = 0; i < shown; ++i)
				names += (i ? ", " : "") + card.players[i];
			if ((int)card.players.size() > shown)
				names += " +" + std::to_string((int)card.players.size() - shown);
			who = b.mixed && card.players.size() <= 1 ? FormatText(L("Plays like %s and others").c_str(), names.c_str())
				: FormatText(L("Plays like %s").c_str(), names.c_str());
		}
		Text(draw, 23, ImVec2(x0, y), C(kText), Fit(23, who, tw));
		y += 23 * 1.28f;
		const float fs = 20;
		std::string facts = Commas(b.replays) + " " + L("replays");
		const std::string range = DateRange(card.firstDate, card.lastDate);
		if (!range.empty())
			facts += "  \xC2\xB7  " + range;
		const std::string made = b.creator.empty() ? std::string() : FormatText(L("Made by %s").c_str(), b.creator.c_str());
		const std::string dot = "  \xC2\xB7  ";
		if (!made.empty() && Measure(fs, made + dot + facts).x <= tw)
		{
			// one line: "Made by Kam  ·  317 replays  ·  Feb 2025 – Nov 2026"
			Text(draw, fs, ImVec2(x0, y), C(kTextSoft), made);
			Text(draw, fs, ImVec2(x0 + Measure(fs, made).x, y), C(kTextFaint), dot + facts);
			y += fs * 1.3f;
		}
		else
		{
			if (!made.empty())
			{
				Text(draw, fs, ImVec2(x0, y), C(kTextSoft), Fit(fs, made, tw));
				y += fs * 1.3f;
			}
			Text(draw, fs, ImVec2(x0, y), C(kTextFaint), Fit(fs, facts, tw));
			y += fs * 1.3f;
		}
	}

	// ---- the scorecard (at the bottom of the top part): the overall score as a ring, the
	// categories as tiles (as its window); the description in what is left above it
	const float boxH = 132;
	const ImVec2 boxMin(x0, topBottom - boxH), boxMax(x1, topBottom);
	if (!b.description.empty())
	{
		const float ds = 19, lh = ds * 1.28f;
		const int maxLines = (int)((boxMin.y - 4 - (y + 2)) / lh);
		if (maxLines > 0)
		{
			const std::vector<std::string> lines = Wrap(ds, b.description, tw, maxLines);
			for (size_t i = 0; i < lines.size(); ++i)
				Text(draw, ds, ImVec2(x0, y + 2 + i * lh), C(kTextSoft), lines[i]);
		}
	}
	draw->AddRectFilled(boxMin, boxMax, C(kRow), 14.0f);
	{
		const float radius = 48;
		const ImVec2 c(boxMin.x + 22 + radius, boxMin.y + boxH * 0.5f - 7);
		const float thick = radius * 0.17f;
		const bool scored = card.score.loaded && card.score.overall >= 0;
		draw->AddCircle(c, radius - thick * 0.5f, C(kBarTrack), 96, thick);
		if (scored)
		{
			const float a0 = -IM_PI * 0.5f;
			const float a1 = a0 + 2 * IM_PI * (float)(std::min)(100.0, card.score.overall) / 100.0f;
			draw->PathArcTo(c, radius - thick * 0.5f, a0, a1, 96);
			draw->PathStroke(C(ReplayAiScorecard::ScoreColour(card.score.overall)), 0, thick);
		}
		char num[16];
		_snprintf_s(num, _TRUNCATE, scored ? "%.0f%%" : "\xE2\x80\x93", card.score.overall);
		const float ns = scored ? 31.0f : 38.0f;
		const ImVec2 nsz = Measure(ns, num);
		Text(draw, ns, ImVec2(c.x - nsz.x * 0.5f, c.y - nsz.y * 0.5f), C(scored ? kText : kTextFaint), num);
		const std::string cap = L("Scorecard");
		const float cs = FitSize(15, 12, cap, radius * 2 + 20);
		const ImVec2 csz = Measure(cs, cap);
		Text(draw, cs, ImVec2(c.x - csz.x * 0.5f, c.y + radius + 2), C(kTextFaint), cap);

		const float tx0 = boxMin.x + 22 + radius * 2 + 26, tx1 = boxMax.x - 14;
		if (!scored)
		{
			const std::string none = L("Not scored yet");
			const ImVec2 s = Measure(26, none);
			Text(draw, 26, ImVec2(tx0 + (tx1 - tx0 - s.x) * 0.5f, boxMin.y + (boxH - s.y) * 0.5f - 10), C(kTextSoft), none);
			const std::string why = L("Its test against the player's replays has not run yet.");
			const float ws = FitSize(18, 13, why, tx1 - tx0);
			const ImVec2 w2 = Measure(ws, why);
			Text(draw, ws, ImVec2(tx0 + (tx1 - tx0 - w2.x) * 0.5f, boxMin.y + (boxH + s.y) * 0.5f - 4), C(kTextFaint), Fit(ws, why, tx1 - tx0));
		}
		else
		{
			// Two rows at most: a tile needs ~47 px for its label, score and bar not to overlap,
			// and the box holds two of 49. More categories than two rows of three get more columns
			// (narrower tiles) instead of a third row.
			const int n = (int)card.score.categories.size();
			const int rows = n > 3 ? 2 : 1;
			const int perRow = (std::max)(3, (n + rows - 1) / rows);
			const float gap = 10;
			const float tileW = (tx1 - tx0 - gap * (perRow - 1)) / perRow;
			const float tileH = (std::min)(66.0f, (boxH - 24 - gap * (rows - 1)) / rows);
			const float top = boxMin.y + (boxH - (tileH * rows + gap * (rows - 1))) * 0.5f;
			const float ss = 23, nameMin = 14;
			std::vector<std::string> scores(n), names(n);
			// The label and the score side by side over the bar when every label fits beside its
			// score (the three-column card); otherwise stacked: the label across the top, the score
			// at the end of the bar under it, so a narrow tile shows the label whole.
			bool sideBySide = true;
			for (int i = 0; i < n; ++i)
			{
				const ReplayAiScorecard::Category& cat = card.score.categories[i];
				char sc[16];
				_snprintf_s(sc, _TRUNCATE, cat.score >= 0 ? "%.0f" : "\xE2\x80\x93", cat.score);
				scores[i] = sc;
				names[i] = L(cat.title);
				if (Measure(nameMin, names[i]).x > tileW - 12 - Measure(ss, sc).x - 8 - 12)
					sideBySide = false;
			}
			// stacked: every label at one size (the one the longest needs) and every bar the same
			// length, ending where the widest score ("100") starts
			const float ss2 = 20;
			float stackedName = 16, scoreRoom = Measure(ss2, "100").x;
			for (int i = 0; i < n; ++i)
			{
				stackedName = (std::min)(stackedName, FitSize(16, 12, names[i], tileW - 24));
				scoreRoom = (std::max)(scoreRoom, Measure(ss2, scores[i]).x);
			}
			for (int i = 0; i < n; ++i)
			{
				const ReplayAiScorecard::Category& cat = card.score.categories[i];
				const ImVec2 p(tx0 + (i % perRow) * (tileW + gap), top + (i / perRow) * (tileH + gap));
				draw->AddRectFilled(p, ImVec2(p.x + tileW, p.y + tileH), C(kField, 0.75f), 9.0f);
				const ImU32 scoreCol = C(cat.score >= 0 ? ReplayAiScorecard::ScoreColour(cat.score) : kTextFaint);
				float barX1 = p.x + tileW - 12, by = p.y + tileH - 13;
				if (sideBySide)
				{
					const ImVec2 ssz = Measure(ss, scores[i]);
					Text(draw, ss, ImVec2(p.x + tileW - 12 - ssz.x, p.y + 5), scoreCol, scores[i]);
					const float room = tileW - 12 - ssz.x - 8 - 12;
					const float ts2 = FitSize(17, nameMin, names[i], room);
					Text(draw, ts2, ImVec2(p.x + 12, p.y + 5 + (ss - ts2) * 0.6f), C(kTextSoft), Fit(ts2, names[i], room));
				}
				else
				{
					Text(draw, stackedName, ImVec2(p.x + 12, p.y + 5), C(kTextSoft), Fit(stackedName, names[i], tileW - 24));
					const ImVec2 ssz = Measure(ss2, scores[i]);
					const float sy = p.y + tileH - 4 - ssz.y;
					Text(draw, ss2, ImVec2(p.x + tileW - 12 - ssz.x, sy), scoreCol, scores[i]);
					barX1 = p.x + tileW - 12 - scoreRoom - 8;
					by = sy + ssz.y * 0.5f - 2;
				}
				draw->AddRectFilled(ImVec2(p.x + 12, by), ImVec2(barX1, by + 6), C(kBarTrack), 3.0f);
				if (cat.score > 0)
					draw->AddRectFilled(ImVec2(p.x + 12, by), ImVec2(p.x + 12 + (barX1 - p.x - 12) * (float)(std::min)(100.0, cat.score) / 100.0f, by + 6),
						C(ReplayAiScorecard::ScoreColour(cat.score)), 3.0f);
			}
		}
	}

	// ---- replays per matchup: every character in the game's order (yours is always in the
	// same place), its head and the bot's replays against it, coloured by how well the bot
	// knows that matchup; none greyed out
	{
		const float gx0 = 36, gx1 = W - 36;
		const float headY = topBottom + 12;
		const std::string head = L("Replays per matchup");
		Text(draw, 19, ImVec2(gx0 + 2, headY), C(kTextSoft), head);
		// the legend, at the right
		if (card.haveOpponents)
		{
			const float ls = 16, sw = 12;
			const std::string items[3] = {
				FormatText(L("%d+: enough games").c_str(), kMatchupOwn),
				FormatText(L("%d-%d: some, borrows from other matchups").c_str(), kMatchupFew, kMatchupOwn - 1),
				FormatText(L("%d-%d: very few").c_str(), 1, kMatchupFew - 1) };
			const int counts[3] = { kMatchupOwn, kMatchupFew, 1 };
			float lx = gx1 - 2;
			for (int i = 2; i >= 0; --i)
			{
				const ImVec2 isz = Measure(ls, items[i]);
				lx -= isz.x;
				Text(draw, ls, ImVec2(lx, headY + 2), C(kTextFaint), items[i]);
				lx -= sw + 7;
				const float sy = headY + 2 + (isz.y - sw) * 0.5f;
				draw->AddRectFilled(ImVec2(lx, sy), ImVec2(lx + sw, sy + sw), C(MatchupColour(counts[i])), 3.0f);
				lx -= 22;
			}
		}

		const int n = (std::min)(40, getCharactersCount());
		const int perRow = (n + 1) / 2;
		const float gap = 6;
		float cellW = 0, cellH = 0;
		MatchupCellSize(cellW, cellH);
		const float gy = headY + 30;
		if (!card.haveOpponents)
		{
			const std::string none = L("Its replays' matchups are not known yet.");
			const ImVec2 s = Measure(20, none);
			Text(draw, 20, ImVec2(gx0 + (gx1 - gx0 - s.x) * 0.5f, gy + cellH - s.y * 0.5f), C(kTextFaint), none);
		}
		else for (int c = 0; c < n; ++c)
		{
			const ImVec2 p(gx0 + (c % perRow) * (cellW + gap), gy + (c / perRow) * (cellH + gap));
			if (!DrawMatchupCell(draw, c, p, cellW, cellH, card.perOpponent[c]))
				ready = false;
		}
	}
	return ready;
}

void ReplayAiWindow::DrawBotCardStatus()
{
	std::string message, path;
	bool failed = false, busy = false;
	{
		std::lock_guard<std::mutex> lock(g_cardMutex);
		message = g_cardMessage;
		path = g_cardPath;
		failed = g_cardFailed;
		busy = g_cardBusy;
	}
	if (message.empty())
		return;
	const DbTheme::Palette& pal = DbTheme::P();
	ImGui::PushTextWrapPos(0);
	ImGui::TextColored(failed ? pal.bad : busy ? pal.textSoft : pal.good, "%s", message.c_str());
	ImGui::PopTextWrapPos();
	if (!path.empty())
	{
		if (ImGui::SmallButton((L("Open folder") + "##botcard").c_str()))
		{
			const std::wstring args = L"/select,\"" + utf8_to_utf16(path) + L"\"";
			ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
		}
		ImGui::SameLine();
	}
	if (!busy && ImGui::SmallButton((L("OK") + "##botcardok").c_str()))
		SetCardStatus(false, false, std::string());
}

void ReplayAiWindow::BotCardFrame()
{
#ifdef BBCF_DEV_TOOLS
	// Test commands (TestLink copies): the card without the menu and the save window.
	//   botcard.export <bot folder name> <png path>   e.g. 76561198063493818_21 D:\Temp\card.png
	//   botcard.import <.bbcfbot path>                installs a bot file (replaces one already there)
	//   botcard.lang <en|es>                          the language, this session only
	static bool s_registered = false;
	if (!s_registered && TestLink::TestCopy())
	{
		s_registered = true;
		TestLink::RegisterCommand("botcard.export", [](const std::string& args) {
			const size_t space = args.find(' ');
			if (space == std::string::npos)
				return;
			const std::wstring folder = GamePathW(L"BBCF_IM\\ReplayAI\\Bots\\" + utf8_to_utf16(args.substr(0, space)));
			if (!ExportBotCard(folder, args.substr(space + 1)))
				LOG(1, "[BotCard] busy, not started\n");
		});
		// "botcard.lang <en|es>": the mod's language for this session only (settings.ini untouched)
		TestLink::RegisterCommand("botcard.lang", [](const std::string& code) {
			Localization::Reload(code);
			LOG(1, "[BotCard] language %s\n", Localization::GetCurrentLanguage().c_str());
		});
		TestLink::RegisterCommand("botcard.import", [](const std::string& path) {
			std::thread([path]() {
				BotPackage::Info info;
				std::string error;
				const bool ok = BotPackage::Import(path, info, error);
				LOG(1, "[BotCard] import %s: %s %s\n", path.c_str(), ok ? "ok" : "FAILED", ok ? utf16_to_utf8(BotData::BotFolder(info.steamId, info.character)).c_str() : error.c_str());
			}).detach();
		});
	}
#endif
}
