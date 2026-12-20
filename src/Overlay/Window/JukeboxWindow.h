#pragma once
#include "IWindow.h"
#include "Audio/JukeboxLibrary.h"
#include "Overlay/Widget/JukeboxNowPlaying.h"

#include <set>
#include <string>
#include <vector>

// The Jukebox (F10), one window for everything music since 2026-12-14
// (docs/JukeboxRedesign.md). The shelf of CDs (the game's soundtrack and the user's songs, in
// folders) on the left; on the right the playlists and the replacements (a game song -> the CD
// that plays in its place); the song playing and the options along the bottom. The two halves
// and the playlist names column are resizable, and the window remembers where it was
// (JukeboxLibrary::Ui). The data lives in Audio/JukeboxLibrary.
class JukeboxWindow : public IWindow
{
public:
	JukeboxWindow(const std::string& windowTitle, bool windowClosable, ImGuiWindowFlags windowFlags = 0);
	~JukeboxWindow() override = default;
	// Character select's pick mode: double-click picks the song character select will play.
	// Ends by itself when character select does.
	static void SetPickMode(bool pick);

protected:
	void BeforeDraw() override;
	void Draw() override;

private:
	void DrawShelf(float width, float height);
	void DrawShelfSection(const std::string& id, const std::string& title, const std::vector<int>& cds, int folder);
	void DrawShelfSectionBody(const std::string& id, const std::string& title, const std::vector<int>& cds, int folder);
	void DrawCdTile(int cdIndex, float width, float height);
	void DrawRightPane(float width, float height);
	void DrawPlaylists(float height);
	void DrawPlaylistDetail(int index);
	void DrawReplacements();
	void DrawNowPlaying();
	void DrawFooter();
	void DrawCdPopup();
	// Asks where to save a Jukebox file of `scope` (index: playlist/folder; cd: the CD).
	static bool CanExportCd(const JukeboxLibrary::Cd& cd);
	void AskExport(int scope, int index, const std::string& cd, const std::string& suggestedName);
	void DrawCdMenu(const JukeboxLibrary::Cd& cd);
	// Several CDs selected on the shelf: the right-click menu acts on all of them.
	void DrawMultiMenu();
	std::vector<std::string> SelectedInOrder() const;   // the selection, in the shelf's order
	void AskDelete(const std::vector<std::string>& keys);   // one "Delete?" for these (theirs only)
	void DrawConfirmModals();
	void PollDialogs();
	void OpenOptions(const std::string& cdKey);
	void ClickSelect(const std::string& key);
	void PickForCss(const std::string& key);
	void DrawPickBanner();
	void DrawSharingStrip();   // online: who picks the music, listening along, suggestions
	// Play, or, in someone else's listening party, ask first (just for me / request it).
	void PlayOrAsk(const std::string& key);
	void PlayPlaylistOrAsk(int index);
	void DrawAskModal();

	static bool s_pickMode;
	char m_search[128] = {};
	std::string m_popupCd;             // the CD whose options are open
	bool m_openPopup = false;
	std::vector<std::string> m_deleteCds;   // the songs waiting for "Delete?" to be confirmed
	bool m_openMulti = false;          // the selection's menu, opening
	std::vector<std::string> m_gamePicCds;  // CDs waiting for "Use the game's pictures?"
	bool m_openGamePic = false;
	float m_bottomH = 0.0f;            // Now playing + the footer, as tall as last frame drew them
	bool m_openDelete = false;
	bool m_openReset = false;
	char m_nameEdit[96] = {};
	int m_nameEditFor = -1;
	char m_folderEdit[64] = {};
	int m_folderEditFor = -1;
	std::string m_message;             // the last import/export outcome
	std::string m_volumeFor;           // the CD the volume draft belongs to
	float m_volumeDraft = 0.0f;
	std::string m_renameFor;           // the CD the Rename field is filled for
	char m_renameBuf[128] = {};
	int m_exportScope = 0;             // what the export dialog is saving (JukeboxLibrary::FileScope)
	int m_exportIndex = -1;            // its playlist or folder
	std::string m_exportCd;            // its CD
	char m_replSearch[96] = {};        // the replacements' search box
	char m_plSearch[96] = {};          // the open playlist's search box
	JukeboxUi::NowState m_now;         // what plays, read once a frame (marks the CD playing)
	bool m_paused = false;             // the song playing is paused (the Jukebox's pause)
	std::set<std::string> m_selected;  // CDs selected on the shelf
	std::string m_anchor;              // where a Shift-click run starts
	std::vector<std::string> m_orderNow, m_lastOrder;   // the shelf's CDs in the order shown
	std::string m_notPickable;         // pick mode: a CD character select cannot play
	bool m_openNotPickable = false;
	std::string m_askKey;              // the CD the "who picks the music" question is about
	int m_askPlaylist = -1;            // ...or the playlist
	bool m_openAsk = false;
	std::string m_pendingTarget;       // a game song dropped in the empty replacement row, waiting for its CD

	// A playlist's right-click menu and its modals (2026-12-18).
	void DrawPlaylistMenu(int index);
	void DrawPlaylistModals();
	int m_plRename = -1;               // the playlist the rename window is for
	bool m_openPlRename = false;
	char m_plRenameBuf[96] = {};
	int m_plDelete = -1;               // the playlist waiting for "Delete?" to be confirmed
	bool m_openPlDelete = false;
	// CDs selected in the open playlist (positions), Ctrl / Shift like the shelf's.
	std::set<int> m_itemSel;
	int m_itemAnchor = -1;
	int m_itemSelFor = -1;             // the playlist the selection belongs to
	// Rows of the open playlist being dragged (to move them in it, or copy them to another).
	int m_itemDragList = -1;
	std::vector<int> m_itemDragPos;
	void ClickSelectItem(int position, const std::vector<int>& shown);
};
