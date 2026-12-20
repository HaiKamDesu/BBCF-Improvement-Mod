#include "JukeboxImportDialog.h"

#include "Audio/JukeboxLibrary.h"
#include "Audio/MusicPackage.h"
#include "Core/Localization.h"
#include "Core/utils.h"
#include "Overlay/Widget/JukeboxNowPlaying.h"
#include "Overlay/Widget/LabUi.h"

#include "imgui.h"

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

namespace JukeboxImportDialog
{
namespace
{
	using namespace JukeboxLibrary;

	struct SolidPopup
	{
		SolidPopup()
		{
			ImVec4 c = ImGui::GetStyleColorVec4(ImGuiCol_PopupBg);
			c.w = 1.0f;
			ImGui::PushStyleColor(ImGuiCol_PopupBg, c);
			ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);
		}
		~SolidPopup() { ImGui::PopStyleVar(); ImGui::PopStyleColor(); }
	};

	int g_tab = 0;                 // 0 the choices, 1 the preview
	bool g_hidden = false;         // the progress window put away into the Jukebox's small bar
	bool g_wasActive = false;      // the import was still copying or converting last frame
	int g_previewRevision = -1;
	ImportPreview g_preview;
	bool g_openBackups = false;
	std::string g_confirmRestore;  // the backup asked to restore ("" none)
	bool g_deleteAdded = true;
	std::string g_restoreMessage;

	std::string Mb(long long bytes)
	{
		char t[32];
		sprintf_s(t, "%.1f MB", bytes / (1024.0 * 1024.0));
		return t;
	}

	std::string TitleOfKey(const std::string& key)
	{
		const Cd* cd = FindCd(key);
		return cd ? cd->title : key.rfind("ost:", 0) == 0 ? key.substr(4) : key;
	}

	// A reference in the file, as the user would know it.
	std::string RefTitle(const ImportPlan& plan, const std::string& ref)
	{
		if (ref.rfind("ost:", 0) == 0) return TitleOfKey(ref);
		for (const ImportSong& s : plan.songs)
			if (s.ref == ref) return s.have.empty() ? MusicPackage::StemOf(s.name) : TitleOfKey(s.have);
		return ref;
	}

	const char* ChoiceLabel(ImportChoice c)
	{
		switch (c)
		{
		case ImportChoice::Add: return "Add";
		case ImportChoice::Skip: return "Skip";
		case ImportChoice::Replace: return "Replace mine";
		case ImportChoice::KeepBoth: return "Keep both";
		case ImportChoice::Merge: return "Merge";
		}
		return "";
	}

	// A song's choices say what happens to files, not to lists.
	const char* SongChoiceLabel(ImportChoice c)
	{
		return c == ImportChoice::Replace ? "Replace mine" : c == ImportChoice::Skip ? "Skip (use mine)" : "Keep both";
	}

	const char* SongChoiceTip(ImportChoice c)
	{
		switch (c)
		{
		case ImportChoice::Replace: return "Theirs takes the name of your song, everywhere yours is used. Your file is kept aside in the backups folder: restoring the backup made before this import brings it back.";
		case ImportChoice::Skip: return "Theirs is left out; your song with this name is used wherever theirs would be.";
		default: return "Bring theirs in next to yours, with a number after its name.";
		}
	}

	std::string Clock(double seconds)
	{
		const int t = (int)(seconds + 0.5);
		char text[32];
		if (t >= 3600) sprintf_s(text, "%d:%02d:%02d", t / 3600, (t / 60) % 60, t % 60);
		else sprintf_s(text, "%d:%02d", t / 60, t % 60);
		return text;
	}

	const char* ChoiceTip(ImportChoice c)
	{
		switch (c)
		{
		case ImportChoice::Add: return "Bring it in.";
		case ImportChoice::Skip: return "Leave it out; yours stays as it is.";
		case ImportChoice::Replace: return "Theirs takes the place of yours.";
		case ImportChoice::KeepBoth: return "Bring it in next to yours, with a number after its name.";
		case ImportChoice::Merge: return "Add what it has that yours does not to yours.";
		}
		return "";
	}

	ImU32 TagColour(const std::string& tag)
	{
		if (tag == "new") return LabUi::Good();
		if (tag == "replaced" || tag == "changed") return LabUi::Gold();
		if (tag == "kept both") return LabUi::Good();
		if (tag == "merged") return LabUi::Gold();
		if (tag == "failed") return LabUi::Bad();
		return LabUi::Faint();
	}

	// The words for the tags (the library's are English: "new" cannot be a localization key, it
	// becomes a C++ name).
	std::string TagLabel(const std::string& tag)
	{
		if (tag == "new") return L("New");
		if (tag == "replaced") return L("Replaced");
		if (tag == "merged") return L("Merged");
		if (tag == "kept both") return L("Kept both");
		if (tag == "changed") return L("Changed");
		if (tag == "skipped") return L("Skipped");
		if (tag == "unchanged") return L("Unchanged");
		if (tag == "failed") return L("Failed");
		return tag;
	}

	// A small outlined word after the last item, on its line.
	void Tag(const std::string& tag)
	{
		if (tag.empty()) return;
		const float em = LabUi::Em();
		const std::string text = TagLabel(tag);
		ImGui::SameLine(0.0f, 8.0f * em);
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const ImVec2 ts = ImGui::CalcTextSize(text.c_str());
		const ImU32 col = TagColour(tag);
		ImDrawList* draw = ImGui::GetWindowDrawList();
		draw->AddRect(ImVec2(p.x, p.y + 1.0f * em), ImVec2(p.x + ts.x + 10.0f * em, p.y + ts.y + 3.0f * em), col, 4.0f * em);
		draw->AddText(ImVec2(p.x + 5.0f * em, p.y + 2.0f * em), col, text.c_str());
		ImGui::Dummy(ImVec2(ts.x + 10.0f * em, ts.y + 4.0f * em));
	}

	void Bar(float fraction, float width)
	{
		const float em = LabUi::Em();
		const ImVec2 b = ImGui::GetCursorScreenPos();
		const float h = 8.0f * em;
		ImDrawList* draw = ImGui::GetWindowDrawList();
		draw->AddRectFilled(b, ImVec2(b.x + width, b.y + h), LabUi::Field(), h);
		draw->AddRectFilled(b, ImVec2(b.x + width * (std::max)(0.0f, (std::min)(1.0f, fraction)), b.y + h), LabUi::Accent(), h);
		ImGui::Dummy(ImVec2(width, h));
	}

	void SectionTitle(const std::string& title, int count)
	{
		ImGui::Spacing();
		ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Text()), "%s", title.c_str());
		ImGui::SameLine();
		ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Faint()), "%d", count);
		ImGui::Separator();
	}

	std::string ScopeText(const std::string& scope)
	{
		return scope == "playlist" ? L("a playlist") : scope == "replacements" ? L("replacements") : scope == "folder" ? L("a folder")
			: scope == "cd" ? L("a CD") : L("a whole Jukebox");
	}

	// One item's row: its name and what it meets on the left, its choice on the right.
	bool ChoiceRow(int kind, int index, ImportItem& it, const std::string& name, const std::string& detail, const std::string& status, ImU32 statusColour)
	{
		const float em = LabUi::Em();
		ImGui::PushID(kind * 100000 + index);
		ImGui::TableNextRow();
		ImGui::TableSetColumnIndex(0);
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(name.c_str());
		if (!detail.empty())
		{
			ImGui::SameLine();
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Faint()), "%s", detail.c_str());
		}
		ImGui::TableSetColumnIndex(1);
		ImGui::AlignTextToFramePadding();
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(statusColour));
		ImGui::TextWrapped("%s", status.c_str());
		ImGui::PopStyleColor();
		ImGui::TableSetColumnIndex(2);
		const std::vector<ImportChoice> choices = ChoicesFor(kind, it);
		std::vector<std::string> names;
		for (ImportChoice c : choices) names.push_back(L(ChoiceLabel(c)));
		std::vector<const char*> labels;
		for (const std::string& n : names) labels.push_back(n.c_str());
		int at = 0;
		for (size_t i = 0; i < choices.size(); ++i) if (choices[i] == it.choice) at = (int)i;
		bool changed = false;
		if (LabUi::Segment("##choice", labels.data(), (int)labels.size(), &at))
		{
			it.choice = choices[at];
			changed = true;
		}
		LabUi::ItemTip(L(ChoiceTip(it.choice)).c_str());
		(void)em;
		ImGui::PopID();
		return changed;
	}

	void DrawChoices(ImportPlan& plan)
	{
		const float em = LabUi::Em();
		bool changed = false;
		// The two options that are not per item.
		const ImportItem* every = nullptr;
		for (const ImportItem& it : plan.playlists) if (it.everyMatch) every = &it;
		if (every)
		{
			changed |= LabUi::Check("##every", &plan.everyMatch, nullptr);
			ImGui::SameLine();
			ImGui::AlignTextToFramePadding();
			ImGui::TextUnformatted(FormatText(L("Make \"%s\" play every match").c_str(), every->name.c_str()).c_str());
			LabUi::ItemTip(EveryMatchPlaylist() >= 0
				? FormatText(L("It plays every match in the file. Yours now: \"%s\" (it stops if this is on).").c_str(), Playlists()[EveryMatchPlaylist()].name.c_str()).c_str()
				: L("It plays every match in the file. You have none playing every match now.").c_str());
		}
		if (plan.titles || plan.pictures || plan.volumes)
		{
			changed |= LabUi::Check("##looks", &plan.theirLooks, nullptr);
			ImGui::SameLine();
			ImGui::AlignTextToFramePadding();
			ImGui::TextUnformatted(L("Use their names, pictures and volumes for CDs you already have").c_str());
			LabUi::ItemTip(L("Off: songs and game songs you already have keep the names, pictures and volumes you gave them (theirs are used only where you have none). Songs new to you always come with theirs.").c_str());
		}
		// One choice for everything that meets something of the user's.
		int conflicts = 0, sameNames = 0;
		for (const ImportItem& it : plan.playlists)
			if (it.own >= 0 && (!plan.replaceMine || it.autoKind) && !it.same) { ++conflicts; sameNames += it.sameName && !it.autoKind; }
		if (!plan.replaceMine)
		{
			for (const ImportItem& it : plan.replacements) conflicts += it.own >= 0 && !it.same;
			for (const ImportItem& it : plan.folders) if (it.own >= 0 && !it.same) { ++conflicts; ++sameNames; }
		}
		for (const ImportSong& s : plan.songs) if (s.sameName) { ++conflicts; ++sameNames; }
		const bool anyConflict = conflicts > 0;
		if (anyConflict)
		{
			LabUi::BeginBanner("##conflicts", LabUi::Gold(0.15f));
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Gold()));
			ImGui::TextWrapped("%s", FormatText(L("%d things in this file meet something of yours (%d with the same name as yours). Each is marked below with what happens to it; change any of them, or all at once:").c_str(), conflicts, sameNames).c_str());
			ImGui::PopStyleColor();
			LabUi::EndBanner();
			ImGui::AlignTextToFramePadding();
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Soft()), "%s", L("Everything that meets something of yours:").c_str());
			for (ImportChoice c : { ImportChoice::KeepBoth, ImportChoice::Replace, ImportChoice::Merge, ImportChoice::Skip })
			{
				ImGui::SameLine();
				ImGui::PushID((int)c);
				if (LabUi::Button(L(ChoiceLabel(c)).c_str()))
					SetAllConflicts(c);
				LabUi::ItemTip((L(ChoiceTip(c)) + "\n" + L("Where that choice does not fit an item (a replacement cannot be merged), the item keeps its own.")).c_str());
				ImGui::PopID();
			}
		}
		const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp;
		auto beginTable = [&](const char* id) {
			if (!ImGui::BeginTable(id, 3, flags)) return false;
			ImGui::TableSetupColumn("name", ImGuiTableColumnFlags_WidthStretch, 1.0f);
			ImGui::TableSetupColumn("status", ImGuiTableColumnFlags_WidthFixed, 250.0f * em);
			ImGui::TableSetupColumn("choice", ImGuiTableColumnFlags_WidthFixed, 300.0f * em);
			return true;
		};
		if (!plan.playlists.empty())
		{
			SectionTitle(L("Playlists"), (int)plan.playlists.size());
			if (beginTable("##pl"))
			{
				for (size_t i = 0; i < plan.playlists.size(); ++i)
				{
					ImportItem& it = plan.playlists[i];
					std::string detail = FormatText(L("%d CDs").c_str(), (int)it.items.size());
					if (!it.playsFor.empty()) detail += ", " + FormatText(L("for %s").c_str(), RefTitle(plan, it.playsFor[0]).c_str());
					if (it.everyMatch) detail += ", " + L("every match");
					std::string status;
					ImU32 col = LabUi::Good();
					const bool meets = it.own >= 0 && (!plan.replaceMine || it.autoKind);
					const std::string ownName = it.own >= 0 && it.own < (int)Playlists().size() ? Playlists()[it.own].name : std::string();
					if (it.autoKind && it.own < 0) { status = L("you have no such ready-made playlist"); col = LabUi::Faint(); }
					else if (!meets) status = L("new to you");
					else if (it.same) { status = L("you have it already"); col = LabUi::Faint(); }
					else if (it.autoKind) { status = FormatText(L("your ready-made \"%s\", in another order").c_str(), L(ownName.c_str()).c_str()); col = LabUi::Gold(); }
					else if (it.sameName) { status = L("you have one with this name"); col = LabUi::Gold(); }
					else { status = FormatText(L("same CDs as your \"%s\"").c_str(), ownName.c_str()); col = LabUi::Gold(); }
					changed |= ChoiceRow(0, (int)i, it, it.autoKind ? L(it.name.c_str()) : it.name, detail, status, col);
				}
				ImGui::EndTable();
			}
		}
		if (!plan.replacements.empty())
		{
			SectionTitle(L("Replacements"), (int)plan.replacements.size());
			if (beginTable("##rp"))
			{
				for (size_t i = 0; i < plan.replacements.size(); ++i)
				{
					ImportItem& it = plan.replacements[i];
					std::string status;
					ImU32 col = LabUi::Good();
					if (it.own < 0 || plan.replaceMine) status = L("new to you");
					else if (it.same) { status = L("you have it already"); col = LabUi::Faint(); }
					else
					{
						std::string mine;
						for (const Replacement& r : Replacements()) if (r.target == it.name) mine = TitleOfKey(r.cd);
						status = FormatText(L("yours: %s").c_str(), mine.c_str());
						col = LabUi::Gold();
					}
					changed |= ChoiceRow(1, (int)i, it, TitleOfKey(it.name), "> " + RefTitle(plan, it.cd), status, col);
				}
				ImGui::EndTable();
			}
		}
		if (!plan.folders.empty())
		{
			SectionTitle(L("Folders"), (int)plan.folders.size());
			if (beginTable("##fo"))
			{
				for (size_t i = 0; i < plan.folders.size(); ++i)
				{
					ImportItem& it = plan.folders[i];
					std::string status;
					ImU32 col = LabUi::Good();
					if (it.own < 0 || plan.replaceMine) status = L("new to you");
					else if (it.same) { status = L("you have its songs sorted already"); col = LabUi::Faint(); }
					else { status = L("you have a folder with this name"); col = LabUi::Gold(); }
					changed |= ChoiceRow(2, (int)i, it, it.name, FormatText(L("%d CDs").c_str(), (int)it.items.size()), status, col);
				}
				ImGui::EndTable();
			}
		}
		if (!plan.songs.empty())
		{
			int have = 0;
			for (const ImportSong& s : plan.songs) have += !s.have.empty();
			SectionTitle(L("Songs"), (int)plan.songs.size());
			LabUi::Hint(FormatText(L("%d of them you have already (the same file, whatever its name): yours is used, nothing is copied. Untick a new song to leave it out (and out of what uses it).").c_str(), have).c_str());
			if (ImGui::BeginTable("##so", 3, flags))
			{
				ImGui::TableSetupColumn("name", ImGuiTableColumnFlags_WidthStretch, 1.0f);
				ImGui::TableSetupColumn("status", ImGuiTableColumnFlags_WidthFixed, 230.0f * em);
				ImGui::TableSetupColumn("choice", ImGuiTableColumnFlags_WidthFixed, 330.0f * em);
				for (size_t i = 0; i < plan.songs.size(); ++i)
				{
					ImportSong& s = plan.songs[i];
					ImGui::PushID((int)i);
					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0);
					if (s.have.empty() && !s.bad)
					{
						changed |= LabUi::Check("##take", &s.take, L("Bring this song in").c_str());
						ImGui::SameLine();
					}
					ImGui::AlignTextToFramePadding();
					ImGui::TextUnformatted(MusicPackage::StemOf(s.name).c_str());
					ImGui::SameLine();
					ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Faint()), "%s", Mb(s.size).c_str());
					ImGui::TableSetColumnIndex(1);
					ImGui::AlignTextToFramePadding();
					if (s.bad)
						ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Bad()), "%s", L(s.why.c_str()).c_str());
					else if (s.sameName && s.take)
					{
						ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Gold()));
						ImGui::TextWrapped("%s", L("you have a different song with this name").c_str());
						ImGui::PopStyleColor();
						ImGui::TableSetColumnIndex(2);
						const std::vector<ImportChoice> choices = SongChoices();
						std::vector<std::string> names;
						for (ImportChoice c : choices) names.push_back(L(SongChoiceLabel(c)));
						std::vector<const char*> labels;
						for (const std::string& n : names) labels.push_back(n.c_str());
						int at = 0;
						for (size_t c = 0; c < choices.size(); ++c) if (choices[c] == s.choice) at = (int)c;
						if (LabUi::Segment("##songchoice", labels.data(), (int)labels.size(), &at))
						{
							s.choice = choices[at];
							changed = true;
						}
						LabUi::ItemTip(L(SongChoiceTip(s.choice)).c_str());
					}
					else if (!s.have.empty())
						ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Faint()), "%s", FormatText(L("you have it: %s").c_str(), TitleOfKey(s.have).c_str()).c_str());
					else
						ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(s.take ? LabUi::Good() : LabUi::Faint()), "%s", s.take ? L("new to you").c_str() : L("left out").c_str());
					ImGui::PopID();
				}
				ImGui::EndTable();
			}
		}
		if (changed)
			ImportChanged();
	}

	void PreviewList(const char* id, const std::string& title, const std::vector<ImportPreviewRow>& rows, float width, float height, bool replacements)
	{
		const float em = LabUi::Em();
		ImGui::BeginChild(id, ImVec2(width, height), ImGuiChildFlags_Borders);
		ImGui::TextUnformatted(title.c_str());
		ImGui::SameLine();
		ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Faint()), "%d", (int)rows.size());
		ImGui::Separator();
		if (rows.empty())
			LabUi::Hint(L("none").c_str());
		for (size_t i = 0; i < rows.size(); ++i)
		{
			const ImportPreviewRow& r = rows[i];
			ImGui::PushID((int)i);
			if (replacements)
			{
				const ImVec2 p = ImGui::GetCursorScreenPos();
				const float h = ImGui::GetTextLineHeight() * 2.0f + 4.0f * em;
				const Cd* cd = r.cd.empty() ? nullptr : FindCd(r.cd);
				JukeboxUi::DrawCdArt(ImGui::GetWindowDrawList(), cd, p, ImVec2(p.x + h * 2.0f, p.y + h));
				ImGui::SetCursorScreenPos(ImVec2(p.x + h * 2.0f + 6.0f * em, p.y));
				ImGui::BeginGroup();
				ImGui::TextUnformatted(r.text.c_str());
				Tag(r.tag);
				ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Soft()), "> %s", r.sub.c_str());
				ImGui::EndGroup();
				ImGui::SetCursorScreenPos(ImVec2(p.x, (std::max)(p.y + h + 4.0f * em, ImGui::GetCursorScreenPos().y)));
				ImGui::Dummy(ImVec2(0, 0));
			}
			else
			{
				const std::string name = r.autoKind ? L(r.text.c_str()) : r.text;
				ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(r.tag.empty() ? LabUi::Soft() : LabUi::Text()), "%s", name.c_str());
				if (r.everyMatch)
				{
					ImGui::SameLine(0.0f, 8.0f * em);
					ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Gold()), "%s", L("every match").c_str());
				}
				Tag(r.tag);
				std::string sub = r.kind == 3 ? std::string() : FormatText(L("%d CDs").c_str(), r.count);
				if (!r.sub.empty()) sub += ", " + FormatText(L("for %s").c_str(), r.sub.c_str());
				if (!sub.empty())
					ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Faint()), "  %s", sub.c_str());
			}
			ImGui::PopID();
		}
		ImGui::EndChild();
	}

	void DrawPreview(const ImportPlan& plan, float height)
	{
		const float em = LabUi::Em();
		if (g_previewRevision != ImportRevision())
		{
			g_preview = PreviewImport();
			g_previewRevision = ImportRevision();
		}
		const ImportPreview& pv = g_preview;
		if (pv.changes == 0)
		{
			LabUi::BeginBanner("##jb_imp_same", LabUi::Good(0.2f));
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Good()), "%s", L("Nothing would change: you have everything this file holds.").c_str());
			LabUi::EndBanner();
		}
		else
			LabUi::Hint(L("Your Jukebox after the import. Marked: what the import adds or changes; the rest is yours as it is now.").c_str());
		const float w = ImGui::GetContentRegionAvail().x;
		const float gap = 8.0f * em;
		const float colW = (w - gap * 2.0f) / 3.0f;
		const float h = (std::max)(120.0f * em, height - ImGui::GetFrameHeightWithSpacing() * 1.5f);
		// Songs: how many, and the new ones.
		ImGui::BeginChild("##pv_songs", ImVec2(colW, h), ImGuiChildFlags_Borders);
		ImGui::TextUnformatted(L("Your songs").c_str());
		ImGui::Separator();
		ImGui::TextUnformatted(FormatText(L("%d now, %d after").c_str(), pv.songsBefore, pv.songsAfter).c_str());
		ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Good()), "%s", FormatText(L("%d new").c_str(), (int)pv.newSongs.size()).c_str());
		ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Faint()), "%s", FormatText(L("%d you have already (reused, not copied)").c_str(), pv.reused).c_str());
		if (pv.cleared)
		{
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Bad()));
			ImGui::TextWrapped("%s", FormatText(L("%d playlists, replacements and folders of yours cleared").c_str(), pv.cleared).c_str());
			ImGui::PopStyleColor();
		}
		ImGui::Spacing();
		for (const ImportPreviewRow& r : pv.newSongs)
		{
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Good()), "+");
			ImGui::SameLine();
			ImGui::TextUnformatted(r.text.c_str());
		}
		ImGui::EndChild();
		ImGui::SameLine(0.0f, gap);
		std::vector<ImportPreviewRow> lists = pv.playlists;
		// The folders under the playlists, in the same column.
		ImGui::BeginGroup();
		const float foldersH = pv.folders.empty() ? 0.0f : (std::min)(h * 0.4f, (pv.folders.size() * 2 + 2) * ImGui::GetTextLineHeightWithSpacing() + 10.0f * em);
		PreviewList("##pv_lists", L("Playlists"), lists, colW, h - foldersH - (foldersH > 0.0f ? gap : 0.0f), false);
		if (foldersH > 0.0f)
			PreviewList("##pv_folders", L("Folders"), pv.folders, colW, foldersH, false);
		ImGui::EndGroup();
		ImGui::SameLine(0.0f, gap);
		PreviewList("##pv_repl", L("Replacements"), pv.replacements, colW, h, true);
		(void)plan;
	}

	// After "Import": copying the songs out of the file, then converting them, with how far,
	// which song, how long so far and how long still (from the songs timed so far), and problems.
	void DrawProgress(const ImportProgress& pr, const ImportStatus& st, float height)
	{
		const float em = LabUi::Em();
		ImGui::BeginChild("##imp_progress", ImVec2(0.0f, height), ImGuiChildFlags_None);
		ImGui::Dummy(ImVec2(1.0f, 18.0f * em));
		ImGui::TextUnformatted((pr.converting ? L("Step 2 of 2: converting the new songs for the game") : L("Step 1 of 2: copying the new songs out of the file")).c_str());
		ImGui::Spacing();
		Bar(pr.fraction, ImGui::GetContentRegionAvail().x);
		ImGui::Spacing();
		if (pr.total > 0)
			ImGui::TextUnformatted(FormatText(pr.converting ? L("Song %d of %d").c_str() : L("File %d of %d").c_str(), (std::min)(pr.done + 1, pr.total), pr.total).c_str());
		else if (pr.converting)
			ImGui::TextUnformatted(L("No new songs to convert; finishing.").c_str());
		if (!pr.current.empty())
		{
			ImGui::SameLine(0.0f, 12.0f * em);
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Soft()), "%s", pr.current.c_str());
		}
		std::string times = FormatText(L("%s so far").c_str(), Clock(pr.elapsed).c_str()) + "   ";
		times += pr.left < 0.0 ? L("working out the time left (after the first song)...") : FormatText(L("about %s left").c_str(), Clock(pr.left).c_str());
		ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Text()), "%s", times.c_str());
		if (!pr.converting && st.totalBytes > 0)
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Faint()), "%s", (Mb(st.doneBytes) + " / " + Mb(st.totalBytes)).c_str());
		if (pr.otherTotal > 0)
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Faint()), "%s", FormatText(L("Game songs' replacements: %d of %d").c_str(), pr.otherDone, pr.otherTotal).c_str());
		ImGui::Spacing();
		LabUi::Hint(pr.converting
			? L("Each new song can play as soon as it is converted. Hide this to keep using the Jukebox: the bar at its bottom shows the progress, and clicking it brings this back.").c_str()
			: L("Songs you have already are not copied again. Your Jukebox was saved first: if anything goes wrong, Import > Restore a backup.").c_str());
		ImGui::Spacing();
		ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(pr.failures.empty() ? LabUi::Faint() : LabUi::Bad()), "%s",
			FormatText(L("Problems: %d").c_str(), (int)pr.failures.size()).c_str());
		ImGui::BeginChild("##imp_fail", ImVec2(0.0f, (std::max)(60.0f * em, ImGui::GetContentRegionAvail().y)), ImGuiChildFlags_Borders);
		if (pr.failures.empty())
			LabUi::Hint(L("none so far").c_str());
		for (const std::string& f : pr.failures)
		{
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Bad()), "%s", TagLabel("failed").c_str());
			ImGui::SameLine();
			ImGui::TextWrapped("%s", f.c_str());
		}
		ImGui::EndChild();
		ImGui::EndChild();
	}

	void DrawReport(std::string& message, const ImportProgress& pr)
	{
		const float em = LabUi::Em();
		const ImportReport& rep = LastImportReport();
		const ImportStatus st = GetImportStatus();
		if (!st.error.empty())
		{
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Bad()), "%s", L("This file could not be read.").c_str());
			ImGui::TextWrapped("%s", st.error.c_str());
			return;
		}
		const int changes = rep.songsAdded + rep.added + rep.replaced + rep.merged + rep.keptBoth + rep.looks;
		ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(rep.failures.empty() ? LabUi::Good() : LabUi::Gold()), "%s",
			(changes == 0 && rep.failures.empty() ? L("Done: nothing changed, you had everything already.") : rep.failures.empty() ? L("Imported.") : L("Imported, with problems (below).")).c_str());
		if (pr.converting)
		{
			ImGui::SameLine(0.0f, 12.0f * em);
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Faint()), "%s", FormatText(L("Took %s.").c_str(), Clock(pr.elapsed).c_str()).c_str());
		}
		ImGui::TextUnformatted(FormatText(L("Songs: %d added, %d you had already (reused), %d left out").c_str(), rep.songsAdded, rep.songsReused, rep.songsSkipped).c_str());
		ImGui::TextUnformatted(FormatText(L("Playlists, replacements and folders: %d added, %d replaced, %d merged, %d kept both, %d skipped, %d unchanged").c_str(),
			rep.added, rep.replaced, rep.merged, rep.keptBoth, rep.skipped, rep.unchanged).c_str());
		if (rep.looks)
			ImGui::TextUnformatted(FormatText(L("Names, pictures and volumes: %d changed").c_str(), rep.looks).c_str());
		// Conversions carry on in the background.
		std::string status;
		float fraction = -1.0f;
		if (Busy(&status, &fraction))
		{
			ImGui::Spacing();
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Soft()), "%s", status.c_str());
			if (fraction >= 0.0f) Bar(fraction, 300.0f * em);
			LabUi::Hint(L("New songs are converted for the game now; each one can play once it is done. You can close this.").c_str());
		}
		ImGui::Spacing();
		const float listH = (std::max)(80.0f * em, ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing() * 2.5f);
		ImGui::BeginChild("##rep_lines", ImVec2(0.0f, listH), ImGuiChildFlags_Borders);
		for (const std::string& f : rep.failures)
		{
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Bad()), "%s", TagLabel("failed").c_str());
			ImGui::SameLine();
			ImGui::TextWrapped("%s", f.c_str());
		}
		static const char* const kKinds[] = { "Playlist", "Replacement", "Folder", "Song" };
		for (size_t i = 0; i < rep.lines.size(); ++i)
		{
			const ImportPreviewRow& r = rep.lines[i];
			ImGui::PushID((int)i);
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Faint()), "%s", L(kKinds[(std::max)(0, (std::min)(3, r.kind))]).c_str());
			ImGui::SameLine(90.0f * em);
			if (r.kind == 1)
				ImGui::TextUnformatted((TitleOfKey(r.text) + "  >  " + (r.sub.empty() ? std::string("?") : TitleOfKey(r.sub))).c_str());
			else
				ImGui::TextUnformatted(r.text.c_str());
			Tag(r.tag);
			ImGui::PopID();
		}
		ImGui::EndChild();
		if (!rep.backup.empty())
		{
			const std::string undo = L("Undo this import");
			if (LabUi::IconTextButton("##undo", LabUi::Icon_Reset, undo.c_str()))
			{
				std::string m;
				RestoreBackup(rep.backup, true, &m);
				message = m;
				CloseImport();
				ImGui::CloseCurrentPopup();
			}
			LabUi::ItemTip(L("Puts your Jukebox back as it was before this import (it was saved first) and deletes the songs this import brought in.").c_str());
			ImGui::SameLine();
		}
	}

	void DrawBackups(std::string& message)
	{
		const float em = LabUi::Em();
		if (g_openBackups)
		{
			ImGui::OpenPopup("##jb_backups");
			g_openBackups = false;
			g_confirmRestore.clear();
			g_restoreMessage.clear();
		}
		ImGui::SetNextWindowSize(ImVec2(620.0f * em, 0.0f), ImGuiCond_Always);
		ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
		SolidPopup solid;
		if (!ImGui::BeginPopupModal("##jb_backups", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize))
			return;
		{
			const ImVec2 p = ImGui::GetCursorScreenPos();
			const float lh = ImGui::GetTextLineHeight();
			LabUi::DrawIcon(ImGui::GetWindowDrawList(), LabUi::Icon_Reset, ImVec2(p.x + lh * 0.6f, p.y + lh * 0.5f), lh * 1.1f, LabUi::Accent());
			ImGui::Dummy(ImVec2(lh * 1.4f, lh));
			ImGui::SameLine();
			ImGui::TextUnformatted(L("Restore a backup of your Jukebox").c_str());
		}
		LabUi::Hint(L("Your Jukebox is saved before every import (the newest 10 of those are kept), and whenever you make a backup by hand (those stay until you delete them). Restoring one puts its playlists, replacements, folders, names and pictures back; what you have now is saved first, so a restore can be undone too.").c_str());
		if (LabUi::IconTextButton("##bk_now", LabUi::Icon_Download, L("Make a backup now").c_str()))
		{
			const std::string made = MakeBackupNow();
			g_restoreMessage = made.empty() ? L("The backup could not be made.") : L("Backup made: your Jukebox as it is now is at the top of the list.");
			message = g_restoreMessage;
		}
		LabUi::ItemTip(L("Saves your playlists, replacements, folders, names and pictures as they are now. Backups you make yourself are never pushed out by the automatic ones.").c_str());
		const std::vector<Backup> all = Backups();
		if (all.empty())
			LabUi::Hint(L("No backups yet: one is made before every import, or make one yourself with \"Make a backup now\".").c_str());
		ImGui::BeginChild("##bk_list", ImVec2(0.0f, (std::min)(320.0f * em, (all.size() + 1) * 46.0f * em)), ImGuiChildFlags_None);
		for (size_t i = 0; i < all.size(); ++i)
		{
			const Backup& b = all[i];
			ImGui::PushID((int)i);
			ImGui::BeginGroup();
			ImGui::TextUnformatted(b.when.c_str());
			if (b.manual)
			{
				ImGui::SameLine(0.0f, 8.0f * em);
				ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Gold()), "%s", L("made by you").c_str());
			}
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Faint()), "%s", b.manual ? L("Made by hand").c_str() : b.reason.c_str());
			ImGui::EndGroup();
			const std::string del = L("Delete");
			LabUi::SameLineRight(ImGui::CalcTextSize(L("Restore").c_str()).x + 30.0f * em + (b.manual ? ImGui::CalcTextSize(del.c_str()).x + 30.0f * em : 0.0f));
			if (LabUi::Button(L("Restore").c_str(), g_confirmRestore == b.file))
			{
				g_confirmRestore = b.file;
				g_deleteAdded = b.addedSongs > 0;
			}
			if (b.manual)
			{
				ImGui::SameLine(0.0f, 6.0f * em);
				if (LabUi::Button(del.c_str()))
				{
					DeleteBackup(b.file);
					if (g_confirmRestore == b.file) g_confirmRestore.clear();
				}
				LabUi::ItemTip(L("Delete this backup (one you made yourself; the automatic ones go on their own).").c_str());
			}
			ImGui::Separator();
			ImGui::PopID();
		}
		ImGui::EndChild();
		// The one asked for: what restoring it does, under the list (always in sight).
		for (const Backup& b : all)
		{
			if (g_confirmRestore != b.file) continue;
			{
				LabUi::BeginBanner("##confirm", LabUi::Gold(0.15f));
				ImGui::TextWrapped("%s", FormatText(L("Put your Jukebox back as it was on %s?").c_str(), b.when.c_str()).c_str());
				if (b.addedSongs > 0)
				{
					LabUi::Check("##del", &g_deleteAdded, nullptr);
					ImGui::SameLine();
					ImGui::AlignTextToFramePadding();
					ImGui::TextUnformatted(FormatText(L("Also delete the %d song(s) the import after it brought in").c_str(), b.addedSongs).c_str());
				}
				if (LabUi::Button(L("Restore it").c_str(), true))
				{
					std::string m;
					RestoreBackup(b.file, g_deleteAdded, &m);
					g_restoreMessage = m;
					message = m;
					g_confirmRestore.clear();
				}
				ImGui::SameLine();
				if (LabUi::Button(L("Cancel").c_str()))
					g_confirmRestore.clear();
				LabUi::EndBanner();
			}
		}
		if (!g_restoreMessage.empty())
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Good()), "%s", g_restoreMessage.c_str());
		if (LabUi::Button(L("Close").c_str()) || ImGui::IsKeyPressed(ImGuiKey_Escape))
			ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
	}
}

void OpenBackups() { g_openBackups = true; }

bool MiniStatus(std::string& text, float& fraction)
{
	if (!g_hidden) return false;
	const ImportProgress pr = GetImportProgress();
	if (!pr.active) return false;
	text = pr.converting ? FormatText(L("Importing: converting song %d of %d").c_str(), (std::min)(pr.done + 1, (std::max)(1, pr.total)), pr.total)
		: FormatText(L("Importing: copying file %d of %d").c_str(), (std::min)(pr.done + 1, (std::max)(1, pr.total)), pr.total);
	if (pr.left >= 0.0) text += ", " + FormatText(L("about %s left").c_str(), Clock(pr.left).c_str());
	if (!pr.failures.empty()) text += ", " + FormatText(L("Problems: %d").c_str(), (int)pr.failures.size());
	fraction = pr.fraction;
	return true;
}

void Show() { g_hidden = false; }

void Draw(std::string& message)
{
	DrawBackups(message);
	const ImportStatus st = GetImportStatus();
	if (st.stage == ImportStage::None)
	{
		g_hidden = false;
		g_wasActive = false;
		return;
	}
	const ImportProgress pr = GetImportProgress();
	// Put away while it worked: the report comes back once it is done.
	if (g_hidden && g_wasActive && !pr.active)
		g_hidden = false;
	g_wasActive = pr.active;
	if (g_hidden)
		return;
	const float em = LabUi::Em();
	if (!ImGui::IsPopupOpen("##jb_import"))
	{
		ImGui::OpenPopup("##jb_import");
		g_tab = 0;
	}
	const ImVec2 display = ImGui::GetIO().DisplaySize;
	const ImVec2 size((std::min)(980.0f * em, display.x * 0.92f), (std::min)(680.0f * em, display.y * 0.88f));
	ImGui::SetNextWindowSize(size, ImGuiCond_Always);
	ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	SolidPopup solid;
	if (!ImGui::BeginPopupModal("##jb_import", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar))
		return;
	ImportPlan* plan = CurrentImport();
	const ImportReport& rep = LastImportReport();
	// Title: what is being imported.
	{
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const float lh = ImGui::GetTextLineHeight();
		LabUi::DrawIcon(ImGui::GetWindowDrawList(), LabUi::Icon_Import, ImVec2(p.x + lh * 0.6f, p.y + lh * 0.5f), lh * 1.1f, LabUi::Accent());
		ImGui::Dummy(ImVec2(lh * 1.4f, lh));
		ImGui::SameLine();
		const std::string name = plan ? plan->name : !rep.name.empty() ? rep.name : std::string();
		ImGui::TextUnformatted(name.empty() ? L("Import").c_str() : FormatText(L("Import \"%s\"").c_str(), name.c_str()).c_str());
		if (plan)
		{
			ImGui::SameLine();
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Faint()), "%s", (ScopeText(plan->scope) + "  -  " + MusicPackage::FileNameOf(plan->path)).c_str());
		}
	}
	ImGui::Separator();
	const float footerH = ImGui::GetFrameHeightWithSpacing() + 10.0f * em;

	if (pr.active)
	{
		DrawProgress(pr, st, ImGui::GetContentRegionAvail().y - footerH);
		ImGui::Separator();
		const std::string hide = L("Hide");
		LabUi::SameLineRight(ImGui::CalcTextSize(hide.c_str()).x + 30.0f * em);
		if (LabUi::Button(hide.c_str(), true) || ImGui::IsKeyPressed(ImGuiKey_Escape))
		{
			g_hidden = true;
			ImGui::CloseCurrentPopup();
		}
		LabUi::ItemTip(L("Keeps going in the background; the bar at the bottom of the Jukebox shows it, and clicking it brings this back.").c_str());
		ImGui::EndPopup();
		return;
	}

	if (st.stage == ImportStage::Reading)
	{
		const bool reading = true;
		ImGui::Dummy(ImVec2(1.0f, 30.0f * em));
		ImGui::TextUnformatted(reading ? L("Reading the file: what is in it, and which songs you have already...").c_str()
			: L("Bringing the new songs and pictures in...").c_str());
		const float fraction = st.totalBytes > 0 ? (float)((double)st.doneBytes / (double)st.totalBytes) : 0.0f;
		Bar(st.totalBytes > 0 ? fraction : 0.0f, ImGui::GetContentRegionAvail().x);
		if (st.total > 0)
			ImGui::TextUnformatted(FormatText(reading ? L("Song %d of %d").c_str() : L("File %d of %d").c_str(), (std::min)(st.done + 1, st.total), st.total).c_str());
		if (!st.current.empty())
		{
			ImGui::SameLine();
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Soft()), "%s", st.current.c_str());
		}
		if (st.totalBytes > 0)
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Faint()), "%s", (Mb(st.doneBytes) + " / " + Mb(st.totalBytes)).c_str());
		ImGui::EndPopup();
		return;
	}

	if (st.stage == ImportStage::Choosing && plan)
	{
		// What is in it.
		int have = 0, take = 0;
		for (const ImportSong& s : plan->songs) { have += !s.have.empty(); take += s.have.empty() && s.take && !s.bad && !(s.sameName && s.choice == ImportChoice::Skip); }
		std::string inside = FormatText(L("%d songs (%d you have already)").c_str(), (int)plan->songs.size(), have);
		if (!plan->playlists.empty()) inside += ", " + FormatText(L("%d playlists").c_str(), (int)plan->playlists.size());
		if (!plan->replacements.empty()) inside += ", " + FormatText(L("%d replacements").c_str(), (int)plan->replacements.size());
		if (!plan->folders.empty()) inside += ", " + FormatText(L("%d folders").c_str(), (int)plan->folders.size());
		if (plan->pictures) inside += ", " + FormatText(L("%d pictures").c_str(), plan->pictures);
		ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Soft()), "%s %s", L("In it:").c_str(), inside.c_str());
		if (plan->oldFormat)
			LabUi::Hint((plan->oldFormat == 2
				? L("An old (8.x) playlist file: its songs, its playlist (named after the file) and the replacements it carries, read the same way as a Jukebox file.")
				: L("An old (8.x) music replacement file: its replacements and their songs, read the same way as a Jukebox file.")).c_str());
		// Add or replace.
		static const char* const kModes[] = { "Add to mine", "Replace mine" };
		const char* modes[2] = { L(kModes[0]).c_str(), L(kModes[1]).c_str() };
		int mode = plan->replaceMine ? 1 : 0;
		if (LabUi::Segment("##mode", modes, 2, &mode))
			SetImportMode(mode == 1);
		ImGui::SameLine(0.0f, 14.0f * em);
		static const char* const kTabs[] = { "Choices", "Preview" };
		const char* tabs[2] = { L(kTabs[0]).c_str(), L(kTabs[1]).c_str() };
		LabUi::Segment("##tab", tabs, 2, &g_tab);
		if (plan->replaceMine)
		{
			LabUi::BeginBanner("##replace_warn", LabUi::Bad(0.18f));
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Bad()), "%s", L("Replace mine: your playlists, replacements and folders are cleared, then the file's are put in.").c_str());
			ImGui::TextWrapped("%s", L("Your songs stay on the shelf, and the ready-made playlists stay. Your Jukebox is saved first: \"Undo this import\" at the end, or Import > Restore a backup, puts it back.").c_str());
			LabUi::EndBanner();
		}
		else
			LabUi::Hint(L("Add to mine: what the file holds joins yours; for each thing that meets one of yours, pick what happens. Songs you have already are reused, never copied twice.").c_str());
		const float bodyH = ImGui::GetContentRegionAvail().y - footerH;
		ImGui::BeginChild("##imp_body", ImVec2(0.0f, bodyH), ImGuiChildFlags_None);
		if (g_tab == 0)
			DrawChoices(*plan);
		else
			DrawPreview(*plan, bodyH);
		ImGui::EndChild();
		// Footer: the backup, Cancel, Import.
		if (g_previewRevision != ImportRevision())
		{
			g_preview = PreviewImport();
			g_previewRevision = ImportRevision();
		}
		ImGui::Separator();
		ImGui::AlignTextToFramePadding();
		ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Faint()), "%s", g_preview.changes == 0 ? L("Nothing would change.").c_str()
			: FormatText(L("%d new song(s) to copy; your Jukebox is saved first.").c_str(), take).c_str());
		const std::string go = g_preview.changes == 0 ? L("Close") : plan->replaceMine ? L("Replace mine and import") : L("Import");
		const std::string cancel = L("Cancel");
		LabUi::SameLineRight(ImGui::CalcTextSize(go.c_str()).x + ImGui::CalcTextSize(cancel.c_str()).x + 60.0f * em);
		if (LabUi::Button(cancel.c_str()) || ImGui::IsKeyPressed(ImGuiKey_Escape))
		{
			CloseImport();
			ImGui::CloseCurrentPopup();
		}
		ImGui::SameLine(0.0f, 6.0f * em);
		if (LabUi::Button(go.c_str(), true))
		{
			if (g_preview.changes == 0) { CloseImport(); ImGui::CloseCurrentPopup(); }
			else ApplyImport();
		}
		ImGui::EndPopup();
		return;
	}

	// Done.
	DrawReport(message, pr);
	const std::string close = L("Close");
	LabUi::SameLineRight(ImGui::CalcTextSize(close.c_str()).x + 30.0f * em);
	if (LabUi::Button(close.c_str(), true) || ImGui::IsKeyPressed(ImGuiKey_Escape))
	{
		CloseImport();
		ImGui::CloseCurrentPopup();
	}
	ImGui::EndPopup();
}
}
