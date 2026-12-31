#include "SettingsIniWindow.h"
#include "Core/BugReport.h"
#include "Overlay/Window/BugReportWindow.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Seasonal.h"

#include "ProfileRestorePanel.h"
#include "DisplayConfirm.h"
#include "InterfaceSettingsPage.h"

#include "Core/HotkeyManager.h"
#include "Core/Localization.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Network/TestLink.h"
#include "Overlay/imgui_utils.h"
#include "Overlay/Widget/HotkeyBindWidget.h"

#include <Windows.h>

#include <algorithm>
#include <cstring>
#include <sstream>

namespace {
	struct SettingMetadata
	{
		const char* iniKey;
		const char* displayName;
		const char* category;
		// The name, the category and the tooltip are keys in
		// resource/localization/Localization.csv: a new row needs its CSV rows too, or it shows
		// in English in every other language.
		const char* tooltip;
	};

	static const SettingMetadata kSettingMetadata[] = {
		{ "LobbyLinkHotkeysEnabled", "Room link hotkeys", "Hotkeys", "Master switch for the two room-link shortcuts below. Turn it off if those key combinations get in the way of something else." },
		{ "FixBurstDesync", "Fix the false desync after a burst", "Netcode", "After you burst into a combo, the game shows DESYNC DETECTED for a few seconds even though nothing went wrong: it hashes a stats flag that only the burster's game sets. This leaves that flag out of the check. Only when both players have the mod (9.0 or newer) with this on: against anyone else the game checks as it always did, so nobody gets an edge from the mod. Changes nothing about how the game plays." },
		{ "ConnectionBadgeShowsMs", "Connection badges show ms", "Lobby", "Shows the game's 0-4 connection badges (ranked list, player rooms, lobby, match found) as the measured ping in milliseconds instead, in the same colours. Only changes what you see; matchmaking and room requirements still use the 0-4 ratings." },
		{ "ShowHpNumbers", "Show HP numbers in training", "Overlays", "Draws the exact remaining HP over each health bar while you are in training, the way Abyss mode already does. Training only - it stays off everywhere else." },
		{ "DefaultStage", "Default stage", "Behaviour", "The stage character select starts on, so pressing confirm takes it. Set it from the stage picker (Game page, Change stage...). Empty = the game's own choice." },
		{ "DefaultMusic", "Default music", "Behaviour", "The song character select starts on, as a track id. Set it from the music picker (Game page, Change music...). -1 = the game's own choice." },
		{ "RememberLobbyAvatar", "Remember my lobby avatar", "Lobby", "Puts your lobby avatar, its colour and both accessory slots back on when you connect to network mode. The game only saves the accessories its own equip menu offers, so without this the hidden ones are gone every time you relaunch. Anything you change afterwards - on the Online page or in the game\'s equip menu - becomes what gets remembered." },
		{ "LobbyAvatarIcon", "Remembered avatar", "Lobby", "The avatar icon that will be put back on when you connect to network mode. Set by the mod when you change your avatar; -1 means nothing has been remembered yet. Use the sliders on the Online page rather than editing this." },
		{ "LobbyAvatarColor", "Remembered avatar colour", "Lobby", "The avatar colour that will be put back on when you connect to network mode. Set by the mod when you change your avatar; -1 means nothing has been remembered yet. Use the sliders on the Online page rather than editing this." },
		{ "LobbyAvatarAccessory1", "Remembered accessory 1", "Lobby", "The first accessory slot that will be put back on when you connect to network mode. Set by the mod when you change your avatar; -1 means nothing has been remembered yet. Use the sliders on the Online page rather than editing this." },
		{ "LobbyAvatarAccessory2", "Remembered accessory 2", "Lobby", "The second accessory slot that will be put back on when you connect to network mode. Set by the mod when you change your avatar; -1 means nothing has been remembered yet. Use the sliders on the Online page rather than editing this." },
		{ "DinputDllWrapper", "Extra input DLL to load", "System", "For people who already use another input tool (a stick remapper, a wrapper) that also installs itself as dinput8.dll. Put its filename here so both it and the mod load. Leave it on \"none\" unless someone told you otherwise - a wrong name here can stop the game starting." },
		{ "RenderingWidth", "Custom render width", "Graphics", "How wide the game renders internally when Viewport mode is set to use a custom size. Set it below 1280x768 to trade image quality for framerate on a weak PC. Ignored unless the viewport mode uses it." },
		{ "RenderingHeight", "Custom render height", "Graphics", "How tall the game renders internally when Viewport mode is set to use a custom size. Set it below 1280x768 to trade image quality for framerate on a weak PC. Ignored unless the viewport mode uses it." },
		{ "Viewport", "Viewport mode", "Graphics", "How the picture is sized inside the window. Leave it on the default unless the game looks stretched or you are deliberately rendering at a lower resolution for performance." },
		{ "GameScaleFilter", "Picture scaling", "Graphics", "How the picture is enlarged to your window: smooth (the game's own soft filter) or sharp (every game pixel a crisp block). Restart to apply." },
		{ "GameFit", "Fit", "Graphics", "How the game's picture fills the window when its resolution is not the window's size: stretched to fill (as the game always did), centered at its own size, or keeping its aspect ratio with bars around it. Set on the Interface page." },
		{ "ModGuiScale", "Mod GUI scale", "Mod menus", "How big the mod's own windows and text are, as a multiplier (like a GUI scale). Set on the Interface page." },
		{ "DisplayOptionsMigrated", "Display options moved into the game's", "System", "Set by the mod once the old V-sync and anti-aliasing overrides have been moved into the game's own Screen Option values. Leave it alone." },
		{ "AntiAliasing", "Anti-aliasing (old override)", "System", "Older versions forced this over the game's own Anti-alias option. It has been moved into that option (Interface page or the game's Screen Option) and is no longer used." },
		{ "V-sync", "V-sync (old override)", "System", "Older versions forced this over the game's own V-SYNC option. It has been moved into that option (Interface page or the game's Screen Option) and is no longer used." },
		{ "SeasonalThemes", "Seasonal look", "Seasonal look", "Decorates the mod's windows for the holidays: Easter (Good Friday to Easter Monday), BBCF's anniversary (April 24-28), Halloween (October 24 - November 2), Christmas (December 15-26) and New Year (December 27 - January 15). Automatic follows your PC's date; Off keeps the usual look all year. Never changes anything in the game itself." },
		{ "SeasonalGreeted", "Last holiday greeting shown", "Seasonal look", "Which one-time holiday greeting (Merry Christmas / Happy New Year) was already shown, so it only shows once. Clear it to see it again." },
		{ "SeasonalHats", "Hats on characters", "Seasonal look", "Kokonoe wears the seasonal look's head piece in matches and on the character select's picture of her: a Santa hat at Christmas and New Year, bunny ears at Easter, a party hat on BBCF's anniversary, a witch hat at Halloween. No hat when no holiday look is on. Only on your screen - the other player's game, replays and the match itself are untouched. Only Kokonoe for now." },
		{ "SeasonalSnow", "Seasonal snow", "Seasonal look", "The falling snow, petals, leaves or confetti inside the mod's windows, and the fireworks and bats behind the main menu, while a holiday look is on." },
		{ "MenuSize", "Menu size", "Mod menus", "How large the mod's own menus and text are. Automatic picks the size that suits your screen's resolution, so the menus stay readable when you change monitor. Takes effect the next time the game starts." },
		{ "Notifications", "Notifications", "Behaviour", "The small messages the mod pops up in the corner (palette loaded, update available, room link copied). Turn off if you find them distracting." },
		{ "OfflineAfterMatch", "After an offline versus match", "Behaviour", "What follows an offline versus match. Character select and Rematch skip the winner quote and the result menu; Rematch also skips the VS screen and starts the same matchup again. Never affects online matches, arcade, training or replays." },
		{ "OfflineSkipIntros", "Skip versus intros", "Behaviour", "Offline versus only: the character intros before round 1 are skipped as if Start were pressed. Online matches keep them." },
		{ "RecordBotMatches", "Save replays of matches against Ghost Bots", "Replay Database", "Offline versus against a Ghost Bot: the game saves the match as a normal versus replay (the game only records human-vs-human matches on its own), so notes taken in those matches can be replayed and checked later. Needs the game's Replay Save (VS Mode) option on. Matches between two bots are never saved." },
		{ "OfflineSkipRoundEnd", "Skip round-end poses", "Behaviour", "Offline versus only: after each round the winner's pose and the result announce are skipped as if Start were pressed, so the next round (or the rematch) comes sooner. Online matches are untouched." },
		{ "BootInto", "Start the game on", "Behaviour", "Where the game opens. Main menu skips the logos, the opening movie and the title screen. The character select options (dev builds only) are handy for offline setups: versus gives player 2 to the second controller when one is plugged in. Takes effect the next time the game starts." },
		{ "ImportDroppedFiles", "Import files dropped or opened", "Behaviour", "Drop palettes, Ghost Bots or Jukebox files (or a folder of them) on the game window, or double-click one in Windows, to import it. The mod lists what arrived and asks before anything is imported; during an online match it waits until the match is over. Off: the game window refuses drops and double-click no longer opens these files with the mod." },
		{ "CheckUpdates", "Check for updates", "Behaviour", "Checks once at startup whether a newer version of the mod has been released, and tells you if so. It never installs anything without asking." },
		{ "HideReplayInputHistory", "Hide replay input history", "Replay Playback", "Removes the scrolling input history down both sides of the screen while watching a replay. The live stick-and-button panels for each player stay. Only affects Replay Theater." },
		{ "ReplayRewindIntervalFrames", "Replay rewind interval", "Replay Playback", "How far apart the rewind points are while watching a replay, in game time. Each press of Rewind goes back to the nearest point. Also set by the 1s / 3s / 9s buttons in Replay Extras, which remember your choice." },
		{ "ShowHudWhenReplayPaused", "Keep input display on replay pause", "Replay Playback", "Pausing a replay normally makes the game hide its input display - the button columns down both sides and the two stick-and-button panels - which is exactly when you most want to read them. Turn this on to leave them on screen. Only affects Replay Theater, and pausing still pauses." },
		{ "GenerateDebugLogs", "Generate debug logs", "Debug", "Writes a detailed DEBUG.txt log in the BBCF_IM folder. Leave this on: when something goes wrong, that file (Report a bug sends it) is what lets the mod's developers work out why. It is written in the background and costs nothing you can notice. Updating to 9.1 turned it on once for everyone; if you turn it off, it stays off." },
		{ "DebugLogsTurnedOnOnce", "Debug logs turned on once (9.1)", "System", "Set by the mod after updating to 9.1 turned Generate debug logs on once. Leave it alone: it is what keeps the log off if you turn it off yourself." },
		{ "TriggerTimingProbe", "Trigger timing probe", "Debug", "For measuring, not for play. Every time the training dummy gets up, techs, rolls, recovers from a stagger, escapes a throw or blocks, the dummy presses A and B on alternate frames and DEBUG.txt records the first frame a move came out, next to the frame the mod predicted. Dummy-action triggers do not fire while this is on. Leave it off." },
		{ "CrashDumpDetail", "Crash dump detail", "Debug", "How much of the game's memory a crash dump captures. Medium is the right answer almost always - it keeps the registers, the stack and the objects the crash touched, and produces a file small enough to actually send. Full captures all of the game's memory, which is hundreds of megabytes of textures nobody will read; only pick it if a developer asks you to." },
		{ "OfferBugReportAfterCrash", "Offer a bug report after a crash", "Debug", "When the game crashed last time, the next start asks whether to send a bug report about it. Nothing is sent unless you press Send." },
		{ "CrashReportsToKeep", "Crash reports to keep", "Debug", "Deletes the oldest crash reports so BBCF_IM\\CrashReports cannot grow forever. Set to 0 to keep every report, which is how that folder has previously reached several gigabytes." },
		{ "DCodeAutoRecover", "Fix stuck player profiles", "Debug", "Sometimes the game gets permanently stuck fetching another player's profile, and their D-Code and stats never appear for the rest of the session. This notices that and nudges the game into trying again. Leave it on." },
		{ "SpectatorSyncHooksEnabled", "Spectator desync fix", "Debug", "While spectating, briefly repeats the players' last known inputs when new ones have not arrived yet, instead of letting the game guess with empty ones - guessing permanently desyncs the match you are watching. Only affects spectating. Requires a restart." },
		{ "EntityHitboxProbeEnabled", "Probe hitbox activity (testing)", "Debug", "TESTING ONLY. Asks the game itself, every frame, which on-screen objects currently have an active hitbox, and records the answer in DEBUG.txt. It exists to work out why a few moves' hitboxes never show up in the overlay. There is no reason to turn this on unless a developer asked you to." },
		{ "DCodeForceFailureOnce", "Break profile fetch (testing)", "Debug", "TESTING ONLY. Deliberately breaks the first profile fetch after launch so the fix above can be verified. There is no reason to turn this on unless a developer asked you to." },
		{ "DebugLogSessionHistory", "Keep old debug logs", "Debug", "How many previous sessions' debug logs to keep in the BBCF_IM folder. Useful when a problem happened a few sessions ago and you only noticed later. 0 keeps only the most recent one." },
		{ "DCodeTusGateAutoClear", "Keep saving ranked progress", "Ranked", "Now and then the game quietly decides it cannot save your online profile any more. When that happens your D-Code stops showing up and any ranked or net-colour progress you earn afterwards is lost when you close the game. This turns saving back on. Leave it on." },
		{ "DCodeAutoRelogin", "Recover lost ranked progress", "Ranked", "The game signs in to Arc System Works' profile server once at launch. If that sign-in stops being accepted mid-session, your D-Code disappears and every match you play afterwards is thrown away when you close the game, with no warning. This signs back in so your progress keeps saving. Leave it on." },
		{ "DCodeRetryOnRejection", "Keep loading the D-Code while signing back in", "Ranked", "When the profile server rejects the sign-in mid-download, the game gives up on that D-Code and the match screen goes on without it. This keeps the download marked as in progress, signs back in, and downloads again, so the D-Code shows up a few seconds later instead of never. Leave it on." },
		{ "DCodeForceSessionWedge", "Break profile sign-in (testing)", "Debug", "TESTING ONLY. Deliberately invalidates your profile server sign-in once per launch, to check that the recovery above works. Turning this on will cost you any progress earned before it recovers. There is no reason to enable it unless a developer asked you to." },
		{ "ProfileSyncRewrite", "Protect your network profile", "Ranked", "When the game cannot download your network profile it says you have none and offers to create a new one, which wipes your real profile. This retries instead, and never lets an empty profile be uploaded over yours. Leave it on." },
		{ "ProfileBackup", "Back up your network profile", "Ranked", "Keeps an encrypted copy of your network profile, refreshed every time the server confirms it. It is only used if the server ever says it has no profile for you at all. Leave it on." },
		{ "ProfileSyncTestFailures", "Fail profile downloads (testing)", "Debug", "TESTING ONLY. Makes the next N network profile downloads fail, to check the retries and the retry dialog. Leave at 0." },
		{ "AsyncResultUpload", "Don't wait for the profile server after a match", "Ranked", "After an online match the Rematch window opens after a short wait even if Arc System Works' profile server is slow. Your result is still uploaded, retried until the server confirms it, and kept on this PC meanwhile, so quitting or a dead server cannot lose it. Off: the window waits for the server like the normal game." },
		{ "ResultUploadGraceFrames", "Result upload grace (frames)", "Debug", "How long the Rematch window still waits for the profile server before it opens anyway. 150 frames = 2.5 s." },
		{ "ResultUploadTestFailJobs", "Fail result uploads (testing)", "Debug", "TESTING ONLY. The next N match result uploads fail without being sent, to check the retries, the quit prompt and the recovery at the next launch. Leave at 0." },
		{ "ResultUploadTestDelayMs", "Delay result uploads (testing)", "Debug", "TESTING ONLY. Holds every match result upload this many milliseconds first, like a slow profile server. Leave at 0." },
		{ "SignInTestFailures", "Fail profile sign-ins (testing)", "Debug", "TESTING ONLY. Treats the next N sign-ins to the profile server as failed, to check the Retry / Continue question. Leave at 0." },
		{ "ShowRankedProgress", "Show ranked progress", "Ranked", "Shows a small overlay with your ranked stats while you are in ranked." },
		{ "ConnectionIcons", "Show connection icons", "Connection icons", "During online matches, shows a small PC icon and a connection icon (Wi-Fi or wired) for each player, green when fine, orange when borderline, red when it is the cause of lag, grey when unknown. Hover one for the numbers. The other player's icons need them to run this mod too." },
		{ "ConnectionIconsSize", "Connection icon size", "Connection icons", "Height of each connection icon in pixels (12 to 256). Easier: drag the corner of any icon, all four follow." },
		{ "ConnectionIconsLocked", "Lock connection icon positions", "Connection icons", "Stops the icons from being moved or resized by accident. Also in the PC & connection stats window (Ctrl+F2)." },
		{ "ShowSquareColorProgress", "Show net colour progress", "Ranked", "Shows how close you are to the next net colour (the coloured square next to your name)." },
		{ "ShowRankedPrediction", "Show ranked prediction", "Ranked", "Before a ranked match, shows how much rank you stand to gain or lose." },
		{ "RankedProgressShowMatches", "Show match count", "Ranked", "Include your total number of matches in the ranked overlay." },
		{ "RankedProgressShowWins", "Show wins", "Ranked", "Include your win count in the ranked overlay." },
		{ "RankedProgressShowLosses", "Show losses", "Ranked", "Include your loss count in the ranked overlay." },
		{ "RankedProgressShowWinrate", "Show winrate", "Ranked", "Include your win percentage in the ranked overlay." },
		{ "RankedProgressShowCharacterLeaderboardPlacement", "Show character leaderboard place", "Ranked", "Include your position on your character's leaderboard in the ranked overlay." },
		{ "RankedProgressShowGlobalLeaderboardPlacement", "Show global leaderboard place", "Ranked", "Include your position on the overall leaderboard in the ranked overlay." },
		{ "RankedAutomationHarnessEnabled", "Ranked automation (developer tool)", "Ranked Debug", "A tool that drives the ranked menus by itself for testing. Not something you need; leave it off." },
		{ "RankedAutomationHarnessAutorun", "Start automation automatically", "Ranked Debug", "Starts the ranked automation tool by itself once it can. Developer tool; leave it off." },
		{ "RankedAutomationHarnessQuitOnFinish", "Close game after automation", "Ranked Debug", "Closes the game when the ranked automation tool finishes its run. Developer tool; leave it off." },
		{ "URT_RE_TraceEnabled", "Replay takeover logging", "Replay Takeover Debug", "Writes very detailed logs about replay takeover. Only useful if a developer is investigating a replay takeover problem for you; it makes large files." },
		{ "URT_RE_TraceLevel", "Replay takeover log detail", "Replay Takeover Debug", "How much detail the replay takeover log records. Higher means more. Only matters when the log above is on." },
		{ "URT_RE_MaxFileMB", "Replay takeover log size limit", "Replay Takeover Debug", "How large the replay takeover log may grow (in megabytes) before it is rotated. Only matters when the log above is on." },
		{ "URT_RE_MaxBackups", "Replay takeover logs kept", "Replay Takeover Debug", "How many old replay takeover logs to keep. Only matters when the log above is on." },
		{ "URT_RE_AllowSizeMismatchProbe", "Allow mismatched replay data (unsafe)", "Replay Takeover Debug", "Developer option that lets replay takeover use data that does not look right. Leave it off; turning it on can misbehave." },
		{ "URT_RE_AllowUnsafeProbeLoad", "Allow unsafe replay load (unsafe)", "Replay Takeover Debug", "Developer option that skips replay takeover's safety checks. Leave it off; turning it on can crash the game." },
		{ "FixAudioDeviceLossCrash", "Fix crash when audio device is lost", "System", "Stops the game crashing a few seconds after its sound output disappears (headphones or a headset unplugged, every output disabled). Sound comes back by itself once Windows has an output again. Leave it on. Requires a restart." },
		{ "EnableInDevelopmentFeatures", "Show unfinished features", "System", "Reveals features that are still being worked on. They may be incomplete, ugly, or broken. Fine to explore, just do not rely on them." },
		{ "RankedSlotWriteTrace", "Trace ranked LP writes (slow)", "Ranked Debug", "Developer tool that watches the memory holding your ranked points to find what writes it. It makes the game run extremely slowly and can hang it during screen transitions. Leave it off unless a developer asked you to turn it on." },
		{ "EnableRankedListConnectionFilter", "Filter ranked list by connection", "Ranked list", "Lets you hide players in the ranked list whose connection to you is poor." },
		{ "ShowRankedListFilterWindow", "Show ranked list filter window", "Ranked list", "Shows the small filter window next to the ranked player list." },
		{ "ShowRankedListHiddenPopup", "Show hidden players popup", "Ranked list", "Remembers whether the \"hidden players\" popup was left open, so it comes back next time." },
		{ "RankedListSortMode", "Ranked list sort mode", "Ranked list", "How the ranked player list is ordered." },
		{ "RankedStaleRoomDetect", "Catch stale ranked rooms", "Ranked list", "Sometimes clicking a ranked player shows a 'match found' with two other people already marked OK and nothing ever starts. That host's game is still holding an old match. This notices it as soon as you join, hides that host for a while and tells you, instead of leaving you waiting two minutes. Leave it on." },
		{ "RankedStaleRoomAutoLeave", "Auto-leave stale ranked rooms", "Ranked list", "When a stale room is caught (see above), also back out of it automatically, the same way as pressing cancel on the match found popup, instead of waiting for you to do it. Never happens once a match has started." },
		{ "ConfirmOnlineLobby", "Confirm before Online Lobby", "Lobby", "Choosing ONLINE LOBBY in the main menu first asks whether you really want to connect, with No selected, because a misclick there means a few minutes of connecting. Turn off to connect straight away like the unmodded game." },
		{ "LobbyFixes", "Lobby fixes", "Ranked list", "Fixes for the game's own online lobby code: searches no longer list rooms and ranked players that are already full, every player in the list gets a connection rating instead of some staying blank until you search again, a late 'room closed' or 'room info' message from a room you already left can no longer kick you out of or scramble the room you are in now, and a stuck profile upload before a ranked match times out instead of hanging. Works with players who do not have the mod. Leave it on." },
		{ "LobbyTrace", "Lobby trace log", "Ranked list", "Writes what the online lobby system does (searches, joins, connections, the game's lobby messages, errors) to DEBUG.txt, so a failed join or a stuck room can be traced to its cause. Only writes when Generate debug logs is on. It changes nothing in the game." },
		{ "RankedListNetworkFilter", "Minimum connection quality", "Ranked list", "Hides ranked players whose connection rating to you is below this level. 0 shows everyone. Players whose rating has not been measured yet stay visible until it is." },
		{ "RankedListMaxPingMs", "Maximum ping (ms)", "Ranked list", "Used instead of the minimum connection quality while connection badges show ms: hides ranked players whose measured ping to you is above this many milliseconds. 0 shows everyone. Players whose ping has not been measured yet stay visible until it is." },
		{ "HideUnmetRequirementRooms", "Hide rooms you cannot join", "Ranked list", "Hides rooms that demand a better connection than yours, so everything left in the list is actually joinable." },
		{ "RememberRoomSettings", "Remember room settings", "Player room list", "Player Match > Create room starts with the options of the last room you created (rematches, slots, private slots, rounds, timer and the rest) instead of the game's defaults, even after a restart. It only fills in the menu; you still confirm it, so other players see nothing you could not have picked yourself." },
		{ "RoomSettingsLast", "Last room settings", "Player room list", "What Remember room settings fills the Create room menu with, saved every time you create a room. Clear it to go back to the game's defaults until you create your next room." },
		{ "ShowPlayerRoomListFilterWindow", "Show player room list config window", "Player room list", "Shows the small sort and filter window next to the player room list. It keeps its own settings, separate from the ranked list's." },
		{ "ShowPlayerRoomListHiddenPopup", "Show hidden rooms popup", "Player room list", "Remembers whether the \"hidden rooms\" popup was left open, so it comes back next time." },
		{ "PlayerRoomListSortMode", "Player room list sort mode", "Player room list", "How the player room list is ordered." },
		{ "PlayerRoomListNetworkFilter", "Minimum connection quality", "Player room list", "Hides rooms whose connection rating to you is below this level. 0 shows everything. Rooms whose rating has not been measured yet stay visible until it is." },
		{ "PlayerRoomListMaxPingMs", "Maximum ping (ms)", "Player room list", "Used instead of the minimum connection quality while connection badges show ms: hides rooms whose measured ping to you is above this many milliseconds. 0 shows everything. Rooms whose ping has not been measured yet stay visible until it is." },
		{ "PlayerRoomListHideUnmetRequirement", "Hide rooms you cannot join", "Player room list", "Hides rooms that demand a better connection than yours, so everything left in the list is actually joinable." },
		{ "LoadForeignPalettesToggleDefault", "Show other players' palettes by default", "Palettes", "Whether custom colours made by other players are shown when you start the game. You can still flip this per session from the palette menu." },
		{ "OnlineInputDelay", "Online input delay (frames)", "Netcode", "How many frames your own inputs are held back in online matches. The game always uses 2. Raising it gives both you and your opponent less rollback and gives you more input lag, which is the trade worth making on a bad connection. It cannot be set below 2, because a lower number does not speed you up - it makes your inputs reach your opponent later and pushes the rollback onto them and onto anyone spectating. Takes effect on your next online match." },
		{ "LargeAddressSpace", "4 GB mode", "System", "Run the game with 4 GB of memory instead of 2, which stops the game closing when a match or replay loads late in a long session. The mod sets the large-address-aware flag in BBCF.exe (one bit of its header). Uninstalling the mod clears it, and Steam's \"Verify integrity of game files\" also puts the original back (the mod then sets it again at the next start). On by default: the first start with the mod turns it on and restarts the game once by itself. Turning it off (or on again) takes effect the next time the game starts, which then restarts itself once. If a start in 4 GB mode fails, the mod turns it off by itself. \"Not chosen\" means on, except under Wine or Proton, where it asks once in-game (Proton already gives the game 4 GB), and on 32-bit Windows, where the mod leaves it off." },
		{ "AllowPaletteDownloads", "Let others save your palette", "Palettes", "Whether other players can save the custom colours they see you using. \"Not chosen yet\" means the mod will ask you once in-game." },
		{ "CustomPalettesInCharSelect", "Show custom colours on character select", "Palettes", "Makes the colour preview on the character select screen use your custom palettes, so it matches what you will actually see in the match. The mod writes a modified copy of one of the game's data files into its own folder to do this - nothing the game shipped is changed. Turn it off if you would rather it did not write that file." },
		{ "PaletteLegacyIndexToggle", "Old palette refresh method", "Palettes", "Uses the old way of making a custom palette appear: switching the character's colour number back and forth. Only turn this on if a character keeps showing its normal colours with a custom palette selected, and report which character." },
		{ "FixOnlineMirrorColour", "Fix mirror match colours online", "Palettes", "In an online mirror match, the game moves one player to the next colour, and from colour 12 upward it moves them to colour 1 instead. With this on, they move to the next colour as intended. It only does anything when you are the room host, and everyone in the match sees the same result." },
		{ "PaletteSlotCount", "Colour slots per character", "Palettes", "How many colours character select offers per character. 24 is the game's own. With 48 or 100, the extra colours the game has no palette for look like colour 1 until you give them one of your palettes in the palette manager. Online a colour past 24 is sent as colour 1, so players without it and replays see colour 1 and nobody can desync; mod users still see your palette through palette sharing. Also at the bottom of Manage palettes. Needs a restart." },
		{ "NewControllerSystem", "New controller system", "Controller", "Every keyboard and controller is assigned to Player 1 or Player 2 on the Controllers page, with hot-plug, names and button mapping per device. Turn off to go back to the game's own controller handling and the older options below." },
		{ "SwapControllerPos", "Swap player 1 and 2 controllers", "Controller", "Swaps which physical controller counts as player 1 and which as player 2. Currently forced off at startup because it can crash the game; turn it on again during a session if you need it." },
		{ "EnableControllerHooks", "Controller tools", "Controller", "Powers the mod's controller features (assignment, keyboard separation). Turn it off only if you suspect them of causing trouble." },
		{ "ForceEnableControllerSettingHooks", "Force controller tools on Linux/Steam Deck", "Controller", "The mod switches the controller tools off automatically under Wine/Proton because they misbehave there. This forces them back on, and overrides the platform check on its own - you do not also need to turn Controller tools back on. Unsupported: expect problems, and turn it off again before reporting a bug." },
		{ "WineControllerPromptAnswered", "Wine/Proton controller prompt answered", "Controller", "Whether you have already answered the prompt that appears under Wine/Proton about the controller tools. Set it back to off to be asked again the next time you start the game." },
		{ "PrimaryKeyboardDeviceId", "Main keyboard", "Controller", "Which physical keyboard counts as the main one when you have more than one plugged in. Set this from the controller menu rather than by hand." },
		{ "IgnoredKeyboardIds", "Ignored keyboards", "Controller", "Keyboards the mod should pretend do not exist - handy for a wireless dongle or a laptop's built-in keyboard. Set this from the controller menu rather than by hand." },
		{ "KeyboardRenameMap", "Keyboard names", "Controller", "The friendly names you gave your keyboards. Set from the controller menu; not meant to be edited here." },
		{ "KeyboardMappings", "Keyboard assignments", "Controller", "Which keyboard is assigned to which player for local two-player-on-keyboards. Set from the controller menu; not meant to be edited here." },
		{ "AutomaticallyUpdateControllers", "Detect controllers automatically", "Controller detection", "Re-checks your controllers by itself when you plug one in, unplug one, or Steam changes something. Leave it on unless it is causing hitches." },
		{ "AutoRefreshSteamGraceMs", "Controller detection: Steam delay", "Controller detection", "How long to wait (in milliseconds) after Steam reports a controller change before reacting. Raise it if controllers get detected wrongly right after Steam does something. Only matters with automatic detection on." },
		{ "AutoRefreshFollowupDelayMs", "Controller detection: second check delay", "Controller detection", "How long to wait (in milliseconds) before double-checking controllers after the first check. Only matters with automatic detection on." },
		{ "AutoRefreshTimerIntervalMs", "Controller detection: check interval", "Controller detection", "How often (in milliseconds) to look for controller changes. Lower reacts faster but does slightly more work each second." },
		{ "UploadReplayData", "Share replays with the database", "Replay Database", "Whether your finished matches are uploaded to the community replay database. \"Ask\" means the mod asks you once in-game." },
		{ "UploadReplayDataAskedIn", "Replay uploads question shown in", "Replay Database", "The mod version the replay uploads question was last shown in. Clear it to see the question again the next time the game starts." },
		{ "UploadReplayDataHost", "Replay database address", "Replay Database", "Which server replays are sent to. Do not change this unless you are running your own replay server." },
		{ "UploadReplayDataEndpoint", "Replay database upload path", "Replay Database", "The upload path on the replay server. Do not change this unless you are running your own replay server." },
		{ "UploadReplayDataPort", "Replay database port", "Replay Database", "The port on the replay server. Do not change this unless you are running your own replay server." },
		{ "UploadReplayDataUseTls", "Use a secure connection for replays", "Replay Database", "Turn this on only if your replay server address is a domain name that requires HTTPS. The default server does not; turning it on for that one breaks uploads." },
		{ "autoArchive", "Auto-archive replays", "Replay Database", "Automatically files away your saved replays. Note that this can silently produce no files at all depending on how the game is set up." },
		{ "FrameHistoryWidth", "Frame history: box width", "Frame history", "How wide each box of the frame history bar is." },
		{ "FrameHistoryHeight", "Frame history: box height", "Frame history", "How tall each box of the frame history bar is." },
		{ "FrameHistorySpacing", "Frame history: spacing", "Frame history", "The gap between the boxes of the frame history bar." },
		{ "FrameHistoryAutoReset", "Frame history: stop when idle", "Frame history", "On: the bar stops once neither player has done anything for the number of frames below, and starts over at the next thing that happens, so each attempt gets a bar of its own. Off: one continuous bar that never clears, the oldest frames scrolling off the end." },
		{ "FrameHistoryIdleFramesToStop", "Frame history: idle frames before it stops", "Frame history", "With Stop when idle on, how many idle frames in a row stop the bar. Walking, jumping and falling count as idle, so 1 (how it has always been) starts a new bar at every jump; raise it to keep a whole sequence with short gaps in it, like a fall into a refloat, in one bar." },
		{ "FrameHistoryEnabled", "Frame data: show frame bar", "Frame history", "Shows the frame bar in training and replays: one column of boxes per frame, for each player, coloured by what they were doing." },
		{ "MusicShareOn", "Share my music", "Listening party", "Online, when you own the listening party (you pick the stage and song), the others hear the CDs you play: your songs are sent to them. Off: they hear their own." },
		{ "MusicListenAlong", "Listen along", "Listening party", "Online, when someone else owns the listening party, hear what they play. Their songs arrive in the background and stay in \"Shared with you\"." },
		{ "MusicShareAsked", "Music sharing question answered", "Listening party", "Whether you have answered the question about sharing music with other players. Set it back to off to be asked again the next time the game starts." },
		{ "SetupWizardDone", "Setup wizard finished", "System", "Whether you have finished the setup wizard that new players see on their first start. Set it back to off, together with the questions it asks (replay uploads, palette sharing, music sharing, 4 GB mode) left unanswered, to see it again the next time the game starts." },
		{ "MusicPartyDefaultRole", "Default role in your party", "Listening party", "What players can do in a listening party you own, unless you gave them a role of their own: Listen + Request can ask you to play songs; Listen only cannot ask. DJs are given one by one in the Party window." },
		{ "FrameDataShowAdvantage", "Frame data: show advantage", "Frame history", "Shows frame advantage after each exchange for each player, in training and replays: how many frames sooner (+) or later (-) they can act than the other. With the frame bar on it sits at the bar's right end; on its own it is the small Frame advantage window." },
		{ "FrameDataShowGaps", "Frame data: show gaps", "Frame history", "Shows the gap between two blocked or hit moves of a string for each player, in training and replays. Small gaps are frame traps. With the frame bar on it sits at the bar's right end; on its own it is the small Frame advantage window." },
		{ "FrameHistoryTimeDirection", "Frame history: time direction", "Frame history", "Which way time runs in the frame history bar. Newest on the left is how it has always looked; newest on the right reads like a timeline, oldest first." },
		{ "FrameHistoryCountEmptyFrames", "Frame history: show idle frames", "Frame history", "Gives frames where neither player does anything a blank box, so the gaps between moves are drawn at their real length. Off leaves them out for a more compact bar. The idle frames that stop the bar are never kept." },
		{ "Language", "Language", "Behaviour", "The language the mod's own menus are shown in. This does not change the game's language." },
		{ "TrainingInputDelay", "Input delay (frames)", "Training", "Holds your own inputs back by this many frames in training mode while the Training tools switch is on (or in every offline mode, see below), so you can practise at the delay online runs at. BBCF online always adds 2 frames of input delay whatever your ping, so 2 is the setting that matches a net match. 0 turns it off, 10 is the most it will take. The dummy is never delayed." },
		{ "InputDelayAllOfflineModes", "Input delay in every offline mode", "Training", "Applies the Training input delay above (also set on the Training page) in every offline mode - Versus (also against Ghost Bots), Arcade, Score Attack, Speed Star, Story, Abyss and Training - even with the Training tools switch off, so all your offline play runs at online timing. Only your own side is delayed, never the CPU, the dummy, a bot or a TAS playback. Never online, spectating or in replays. On by default; it does nothing while the delay is 0." },
		{ "TrainingToolsRememberSwitch", "Remember the Training tools switch", "Training", "Off: the Training tools switch starts off every time you enter training mode. On: it starts the way you last left it, also after restarting the game." },
		{ "TrainingToolsSwitchLastOn", "Training tools switch was on", "Training", "How you last left the Training tools switch. Only used when Remember the Training tools switch is on." },
		{ "TrainingInputDelayIgnoreWhenFrozen", "Ignore input delay while frozen", "Training", "While the match is frozen with the freeze-frame hotkey, your inputs skip the training input delay above, so holding a button and stepping forward a frame at a time does what you expect. Turn this off to have the delay apply frame by frame as well." },
		{ "TrainingDummyProximityBlock", "Dummy proximity block", "Training", "When the training dummy is set to block, it guards as soon as an attack is near, the way a player holding back does, instead of only at the moment it is hit. Training mode only, while the Training page's Training tools switch is on. Off by default: the plain game's dummy never does this." },
		{ "DummyActionMaxRows", "Dummy actions: rows before scrolling", "Training", "How many actions a trigger on the Training page shows before the rest scroll inside the trigger. Six keeps the page compact; raise it if you would rather see a long list whole." },
		{ "UnlimitedPlaybackLoopSetupSeconds", "Loop: setup time", "Playback loop", "How many seconds of breathing room you get at the start of each loop, before playback begins, so you can get into position." },
		{ "UnlimitedPlaybackLoopSetupFreeze", "Loop: freeze during setup time", "Playback loop", "The setup time pauses the game instead of letting it run, like loading a save state: nothing you press is buffered, so the playback starts the way a round start does. The countdown runs in real time." },
		{ "UnlimitedPlaybackLoopEndingSeconds", "Loop: wind-down time", "Playback loop", "How many seconds to wait at the end of each loop before it restarts." },
		{ "UnlimitedPlaybackLoopRestartLabState", "Loop: reload training state", "Playback loop", "Reloads your saved training state every time the loop restarts, so positions and health are identical each repetition." },
		{ "UnlimitedPlaybackLoopRestartMode", "Loop: restart position", "Playback loop", "Where the characters are put when the loop restarts - middle of the stage, a corner, or your own saved snapshot." },
		{ "D3D9IatFallbackHook", "Overlay rescue mode", "Graphics", "For the rare PC where the mod loads but no mod window ever appears, usually a dual-graphics laptop where NVIDIA's software gets in the way first. Automatic fixes it on affected PCs and does nothing on all the others - leave it there. Requires a restart." },
		{ "PlatinumVoiceChoice", "Platinum voice choice", "Audio", "Picks whether YOUR Platinum speaks as Sena or Luna instead of the game rolling for it. Offline only (training, versus CPU, replays, local versus) - it is switched off in online matches while a reported desync is investigated. Only affects the Platinum you control." },
		{ "ResetLabUpAction", "Reset positions + Up", "Training", "What happens when you hold Up while pressing the training Reset Positions button. Default is the mod's side swap. The game itself ignores Up." },
		{ "ResetLabDownAction", "Reset positions + Down", "Training", "What happens when you hold Down while pressing the training Reset Positions button. Default is the game's own reset to the middle. Pick Swap sides to make Down the side-swap instead." },
		{ "ResetLabLeftAction", "Reset positions + Left", "Training", "What happens when you hold Left while pressing the training Reset Positions button. Default is the game's own reset to the left corner (mirrored when you play on the P2 side, as the game does)." },
		{ "ResetLabRightAction", "Reset positions + Right", "Training", "What happens when you hold Right while pressing the training Reset Positions button. Default is the game's own reset to the right corner (mirrored when you play on the P2 side, as the game does)." },
		{ "LogBattleInputs", "Log every input the game takes", "Debug", "Writes each change of what the game receives from each player during a match (direction as a numpad number, the buttons, the frame and the time) into DEBUG.txt. Turn it on with Generate debug logs when reporting inputs coming out wrong, then send the DEBUG.txt with a clip of the moment." },
		{ "LogFrameStalls", "Log frame stalls", "Debug", "Records every frame that took longer than the threshold below, with a breakdown of how much of the delay was the mod's own code and how much was the game, your graphics driver or Windows. Writes to BBCF_IM\\FrameStallIncidents.log, one file per launch. Leave it off unless someone is looking into stuttering on your PC. Requires a restart." },
		{ "LogAudioTiming", "Log audio timing", "Debug", "For reports of the sound lagging behind the game. Every 2 seconds, DEBUG.txt gets a line about the game's sound engine (how far behind the sound plays, skips, how many sounds play at once, whether it keeps up with real time), how smoothly frames are drawn and how many game ticks ran, plus a line at once whenever something looks wrong. Turn it on, play until the sound lags, then send DEBUG.txt. Takes effect after restarting the game; needs Generate debug logs on. Leave it off otherwise." },
		{ "FrameStallThresholdMs", "Frame stall threshold", "Debug", "How slow a frame has to be, in milliseconds, before it is worth logging as a stall. 33 is about two missed frames at 60fps. Only used while frame stall logging is on." },
		{ "OverlayAbTestSeconds", "Overlay cost A/B test", "Debug", "Turns the mod's overlay drawing off and on again every this many seconds and logs the framerate for each, so a report can show whether the overlay itself is costing you frames. 0 is off, which is what you want unless you are measuring something. Needs frame stall logging on to be any use." },
		{ "ReplayLaunchParamPollMs", "Replay link check interval", "Replay Database", "How often, in milliseconds, the mod asks Steam whether it handed the game a replay to open. That only changes when you launch from a replay link, so the default is already far more often than needed. 0 checks every single frame and exists only for testing." },
		{ "ReplayTakeoverSetupSeconds", "Takeover setup time", "Replay Takeover", "How long the game freezes right after you take over a replay, so you can get your hands into position before the recorded side starts moving. 0 starts immediately. The takeover dialog sets this too." },
		{ "TakeoverInputSlot", "Replay takeover controller", "Replay Takeover", "Which side you control when you take over a replay. Pick the one you actually play on - Player 1 also covers keyboard." },
		{ "MusicWaveBankFormat", "Custom music file format", "Audio", "How converted custom music is stored. Auto is almost always right: it writes compact WMA on Windows and switches to PCM under Wine/Proton, where Windows supplies no audio encoder and WMA cannot be made at all. PCM files play identically but take about ten times the disk space. Changing this rebuilds every converted track." },
	};

	// The draft being edited, so a hotkey's bind widget can warn about a collision with
	// another hotkey the user has changed but not saved yet. Set by BuildRows; only ever one
	// Settings modal exists.
	static settingsIni_t* g_draft = nullptr;

	// Hotkey rows take their display name and tooltip from hotkeys.def rather than the table
	// above, so the action list stays in one place.
	static std::string HotkeyOtherHotkeyWarning(HotkeyManager::Action action, const HotkeyBinding& binding)
	{
		if (g_draft)
		{
#define HOTKEY(_id, _var, _ini, _default, _display, _tooltip) \
			if (!HotkeyManager::CanShareBinding(action, HotkeyManager::Hotkey_##_id) && \
				HotkeyManager::BindingsEqual(binding, HotkeyManager::BindingFromString(g_draft->_var))) \
				return FormatText(L("Already used by \"%s\". Pressing it will do both.").c_str(), L(_display).c_str());
#include "Core/hotkeys.def"
#undef HOTKEY
		}

		if (HotkeyManager::IsControllerBinding(binding))
			return L("Controller button: this also works during a match, so pick one you never "
				"press while playing.");

		return "";
	}

	static std::string HotkeyConflictWarning(HotkeyManager::Action action, const HotkeyBinding& binding)
	{
		if (!binding.IsBound())
			return "";

		// The key is also one of the player's game buttons (a plain "C" freeze key on a
		// keyboard player's A, 2026-12-18): pressing it to play does this too.
		const std::string gameButton = ImGuiHotkey::GameButtonConflict(action, binding);
		const std::string other = HotkeyOtherHotkeyWarning(action, binding);
		if (gameButton.empty())
			return other;
		return other.empty() ? gameButton : gameButton + "\n" + other;
	}

	static bool DrawHotkeyValueWidget(HotkeyManager::Action action, std::string& bindingText)
	{
		HotkeyBinding binding = HotkeyManager::BindingFromString(bindingText);
		const std::string warning = HotkeyConflictWarning(action, binding);

		if (!ImGuiHotkey::BindWidget(HotkeyManager::IniKey(action), binding,
			HotkeyManager::DefaultBindingString(action), warning.c_str()))
			return false;

		bindingText = HotkeyManager::BindingToString(binding);
		return true;
	}

	static const SettingMetadata* GetSettingMetadata(const char* iniKey)
	{
		for (const SettingMetadata& metadata : kSettingMetadata)
			if (_stricmp(metadata.iniKey, iniKey) == 0)
				return &metadata;
		return nullptr;
	}

	// A metadata row's name or tooltip, a category or a page name as shown: in the chosen language.
	static const char* MetadataText(const char* text)
	{
		return L(text).c_str();
	}

	// The settings used to be one long scroll of collapsing headers, which meant finding
	// anything depended on remembering roughly how far down it was. They are paged now, the
	// same way the mod menu is: a page is a place, a category is a heading inside it.
	//
	// A page whose visible rows all belong to one category draws no heading at all - a group
	// label that just repeats the page title is noise (Hotkeys, Training).
	enum SettingsPageId
	{
		SPage_General,
		SPage_Interface,
		SPage_Hotkeys,
		SPage_LookAndSound,
		SPage_Controllers,
		SPage_Overlays,
		SPage_Training,
		SPage_Online,
		SPage_Replays,
		SPage_Advanced,
		SPage_Count
	};

	struct SettingsPageInfo
	{
		const char* label;
		const char* blurb;   // one line under the page title, so a page explains itself
		const char* keywords;
	};

	static const SettingsPageInfo kSettingsPages[SPage_Count] = {
		{ "General",      "Language, notifications, updates and what the game skips.",     "language notification update general boot skip intro rematch" },
		{ "Interface",    "How big the mod's menus are, and how the game's picture is sized and drawn.", "interface graphics video resolution display picture scaling sharp pixel crt 4:3 aspect viewport vsync anti-aliasing menu size" },
		{ "Hotkeys",      "Every key and controller button the mod listens for.",          "hotkey keybind bind shortcut key button rebind" },
		{ "Look & Sound", "What the game sounds like, palettes, and the holiday looks.",    "audio music sound palette colour color seasonal holiday christmas halloween easter snow theme" },
		{ "Controllers",  "Which device is which, and how the mod notices them.",          "controller gamepad pad keyboard device detect steam" },
		{ "Overlays",     "Information the mod draws on top of the game.",                 "overlay hud hp numbers input history frame display" },
		{ "Training",     "Lab tools: recordings, loops and the dummy.",                   "training lab playback loop recording dummy practice" },
		{ "Online",       "Lobby, ranked and the ranked player list.",                     "online netplay lobby avatar ranked lp list room" },
		{ "Replays",      "Watching replays, the replay database and replay takeover.",    "replay database upload takeover urt archive pause input display" },
		{ "Advanced",     "Logging, crash reports and developer switches. Mostly leave alone.", "advanced debug log crash dump developer system unsafe trace" },
	};

	struct SettingsCategoryInfo
	{
		const char* name;
		SettingsPageId page;
	};

	// Order inside a page is the order the groups are drawn in. Every category string used in
	// kSettingMetadata has to appear here or its settings become unreachable, so "Other" is
	// the catch-all that BuildRows assigns to anything without metadata.
	static const SettingsCategoryInfo kSettingsCategories[] = {
		{ "Behaviour",             SPage_General },
		{ "Mod menus",             SPage_Interface },
		{ "Graphics",              SPage_Interface },

		{ "Hotkeys",               SPage_Hotkeys },

		{ "Audio",                 SPage_LookAndSound },
		{ "Palettes",              SPage_LookAndSound },
		{ "Seasonal look",         SPage_LookAndSound },

		{ "Controller",            SPage_Controllers },
		{ "Controller detection",  SPage_Controllers },

		{ "Overlays",              SPage_Overlays },
		{ "Frame history",         SPage_Overlays },

		{ "Training",              SPage_Training },
		{ "Playback loop",         SPage_Training },

		{ "Netcode",               SPage_Online },
		{ "Connection icons",      SPage_Online },
		{ "Lobby",                 SPage_Online },
		{ "Ranked",                SPage_Online },
		{ "Listening party",       SPage_Online },
		{ "Ranked list",           SPage_Online },
		{ "Player room list",      SPage_Online },

		{ "Replay Playback",       SPage_Replays },
		{ "Replay Database",       SPage_Replays },
		{ "Replay Takeover",       SPage_Replays },

		{ "System",                SPage_Advanced },
		{ "Debug",                 SPage_Advanced },
		{ "Ranked Debug",          SPage_Advanced },
		{ "Replay Takeover Debug", SPage_Advanced },
		{ "Other",                 SPage_Advanced },
	};

	static SettingsPageId PageOfCategory(const char* category)
	{
		for (const SettingsCategoryInfo& info : kSettingsCategories)
			if (_stricmp(info.name, category) == 0)
				return info.page;
		return SPage_Advanced;
	}

	// Named-option metadata for int settings that should render as a dropdown instead of
	// a raw number box. Register a setting here (by ini key) to make it an enum in the
	// Settings window; the underlying storage is still a plain `int` (settings.def is
	// unchanged), only the UI widget and the reset/default label change.
	struct SettingEnumOption
	{
		int value;
		const char* label;
	};

	struct SettingEnumMetadata
	{
		const char* iniKey;
		const SettingEnumOption* options;
		int optionCount;
	};

	static const SettingEnumOption kD3D9IatFallbackHookOptions[] = {
		{ 0, "Off" },
		{ 1, "Automatic (recommended)" },
		{ 2, "Always" },
	};

	// Same order as the enum comment on BootInto in settings.def.
	static const SettingEnumOption kBootIntoOptions[] = {
		{ 0, "Title screen (normal)" },
		{ 1, "Main menu" },
		{ 2, "Training character select" },
		{ 3, "Versus character select" },
	};
#ifdef BBCF_DEV_TOOLS
	static const int kBootIntoOptionCount = (int)_countof(kBootIntoOptions);
#else
	// Player builds offer the title and the main menu; the character selects are dev-only.
	static const int kBootIntoOptionCount = 2;
#endif

	// Same order as OfflineMode::AfterMatch and the enum comment in settings.def.
	static const SettingEnumOption kOfflineAfterMatchOptions[] = {
		{ 0, "Results screen (normal)" },
		{ 1, "Character select" },
		{ 2, "Rematch" },
	};

	static const SettingEnumOption kReplayRewindIntervalOptions[] = {
		{ 60, "1 second" },
		{ 180, "3 seconds" },
		{ 540, "9 seconds" },
	};

	// Same order as the enum comment in settings.def (PaletteSlotCount).
	static const SettingEnumOption kPaletteSlotCountOptions[] = {
		{ 24, "24 (the game's own)" },
		{ 48, "48" },
		{ 100, "100" },
	};

	static const SettingEnumOption kPlatinumVoiceChoiceOptions[] = {
		{ 0, "Default (random)" },
		{ 1, "Luna" },
		{ 2, "Sena" },
	};

	// Same order as the enum comment in settings.def.
	static const SettingEnumOption kFrameHistoryDirectionOptions[] = {
		{ 0, "Newest on the left" },
		{ 1, "Newest on the right" },
	};
	// Order must match the enum comment in settings.def and ResolveResetLabAction() in
	// hooks_system_input.cpp.
	static const SettingEnumOption kResetLabActionOptions[] = {
		{ 0, "Default" },
		{ 1, "Nothing (plain reset)" },
		{ 2, "Reset to middle" },
		{ 3, "Left corner" },
		{ 4, "Right corner" },
		{ 5, "Swap sides" },
	};

	// Order must match the enum comment in settings.def and ChooseBankFormat().
	static const SettingEnumOption kMusicPartyDefaultRoleOptions[] = {
		{ 0, "Listen + Request" },
		{ 1, "Listen only" },
	};
	static const SettingEnumOption kMusicWaveBankFormatOptions[] = {
		{ 0, "Auto (WMA if available, else PCM)" },
		{ 1, "Always WMA (smaller; Windows only)" },
		{ 2, "Always PCM (larger; works everywhere)" },
	};

	// Both of these are consent settings whose -1 means "the mod has not asked you yet", which
	// is impossible to guess from a number box.
	static const SettingEnumOption kTakeoverSlotOptions[] = {
		{ 0, "Player 1 controller (or keyboard)" },
		{ 1, "Player 2 controller" },
	};

	// 4 GB mode: -1 is on by default (LaaExe::OnProcessAttach saves 1 at the next start) except
	// under Wine/Proton, where it still asks.
	static const SettingEnumOption kLargeAddressOptions[] = {
		{ -1, "Not chosen (default)" },
		{ 0, "Off" },
		{ 1, "On" },
	};

	static const SettingEnumOption kAskNoYesOptions[] = {
		{ -1, "Ask me in-game" },
		{ 0, "No" },
		{ 1, "Yes" },
	};

	// Order must match the enum comment in settings.def and DumpFlagsForDetail().
	static const SettingEnumOption kCrashDumpDetailOptions[] = {
		{ 0, "Small (stacks only)" },
		{ 1, "Medium (recommended)" },
		{ 2, "Full memory (very large)" },
	};

	// Same order as the enum comment on SeasonalThemes in settings.def.
	static const SettingEnumOption kSeasonalThemesOptions[] = {
		{ 0, "Automatic (by date)" },
		{ 1, "Off" },
		{ 2, "Always Christmas" },
		{ 3, "Always New Year" },
		{ 4, "Always Easter" },
		{ 5, "Always BBCF anniversary" },
		{ 6, "Always Halloween" },
	};

	static const SettingEnumOption kMenuSizeOptions[] = {
		{ 0, "Automatic (from your screen)" },
		{ 1, "Small" },
		{ 2, "Medium" },
		{ 3, "Large" },
		{ 4, "Very large" },
	};

	static const SettingEnumOption kGameScaleFilterOptions[] = {
		{ 0, "Smooth" },
		{ 1, "Sharp" },
	};
	static const SettingEnumOption kGameFitOptions[] = {
		{ 0, "Stretch to fill" },
		{ 1, "Centered" },
		{ 2, "Keep aspect ratio" },
	};

	// enum: 0 = wait like vanilla, 1 = open after the grace (src/Network/ResultUpload.cpp)
	static const SettingEnumOption kAsyncResultUploadOptions[] = {
		{ 0, "Wait for the server (like the normal game)" },
		{ 1, "Open the window after a short wait" },
	};

	static const SettingEnumMetadata kSettingEnumMetadata[] = {
		{ "AsyncResultUpload", kAsyncResultUploadOptions, _countof(kAsyncResultUploadOptions) },
		{ "GameScaleFilter", kGameScaleFilterOptions, _countof(kGameScaleFilterOptions) },
		{ "GameFit", kGameFitOptions, _countof(kGameFitOptions) },
		{ "MenuSize", kMenuSizeOptions, _countof(kMenuSizeOptions) },
		{ "SeasonalThemes", kSeasonalThemesOptions, _countof(kSeasonalThemesOptions) },
		{ "BootInto", kBootIntoOptions, kBootIntoOptionCount },
		{ "OfflineAfterMatch", kOfflineAfterMatchOptions, _countof(kOfflineAfterMatchOptions) },
		{ "FrameHistoryTimeDirection", kFrameHistoryDirectionOptions, _countof(kFrameHistoryDirectionOptions) },
		{ "CrashDumpDetail", kCrashDumpDetailOptions, _countof(kCrashDumpDetailOptions) },
		{ "AllowPaletteDownloads", kAskNoYesOptions, _countof(kAskNoYesOptions) },
		{ "PaletteSlotCount", kPaletteSlotCountOptions, _countof(kPaletteSlotCountOptions) },
		{ "LargeAddressSpace", kLargeAddressOptions, _countof(kLargeAddressOptions) },
		{ "TakeoverInputSlot", kTakeoverSlotOptions, _countof(kTakeoverSlotOptions) },
		{ "UploadReplayData", kAskNoYesOptions, _countof(kAskNoYesOptions) },
		{ "PlatinumVoiceChoice", kPlatinumVoiceChoiceOptions, _countof(kPlatinumVoiceChoiceOptions) },
		{ "ReplayRewindIntervalFrames", kReplayRewindIntervalOptions, _countof(kReplayRewindIntervalOptions) },
		{ "ResetLabUpAction", kResetLabActionOptions, _countof(kResetLabActionOptions) },
		{ "ResetLabDownAction", kResetLabActionOptions, _countof(kResetLabActionOptions) },
		{ "ResetLabLeftAction", kResetLabActionOptions, _countof(kResetLabActionOptions) },
		{ "ResetLabRightAction", kResetLabActionOptions, _countof(kResetLabActionOptions) },
		{ "MusicWaveBankFormat", kMusicWaveBankFormatOptions, _countof(kMusicWaveBankFormatOptions) },
		{ "MusicPartyDefaultRole", kMusicPartyDefaultRoleOptions, _countof(kMusicPartyDefaultRoleOptions) },
		{ "D3D9IatFallbackHook", kD3D9IatFallbackHookOptions, _countof(kD3D9IatFallbackHookOptions) },
	};

	static const SettingEnumMetadata* GetSettingEnumMetadata(const char* iniKey)
	{
		for (const SettingEnumMetadata& metadata : kSettingEnumMetadata)
			if (_stricmp(metadata.iniKey, iniKey) == 0)
				return &metadata;
		return nullptr;
	}

	// An option's label as shown. Labels that are only a number ("48") are not looked up.
	static const char* EnumOptionText(const char* label)
	{
		for (const char* c = label; *c; ++c)
			if ((*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z'))
				return L(label).c_str();
		return label;
	}

	static const char* SettingEnumLabelForValue(const SettingEnumMetadata& metadata, int value)
	{
		for (int i = 0; i < metadata.optionCount; ++i)
			if (metadata.options[i].value == value)
				return EnumOptionText(metadata.options[i].label);
		return L("Unknown").c_str();
	}

	static bool DrawValueWidget(const char* id, bool& val)
	{
		return LabUi::Switch(id, &val);
	}

	// Plain int widget. Settings with enum metadata are routed to DrawEnumValueWidget
	// instead (see DrawValueWidgetForSetting) - this overload stays the fallback for
	// ordinary numeric int settings.
	static bool DrawValueWidget(const char* id, int& val)
	{
		ImGui::PushItemWidth(-1);
		const bool changed = ImGui::InputInt(id, &val);
		ImGui::PopItemWidth();
		return changed;
	}

	static bool DrawEnumValueWidget(const char* id, int& val, const SettingEnumMetadata& metadata)
	{
		bool changed = false;
		ImGui::PushItemWidth(-1);
		if (ImGui::BeginCombo(id, SettingEnumLabelForValue(metadata, val)))
		{
			for (int i = 0; i < metadata.optionCount; ++i)
			{
				const bool selected = metadata.options[i].value == val;
				if (ImGui::Selectable(EnumOptionText(metadata.options[i].label), selected))
				{
					val = metadata.options[i].value;
					changed = true;
				}
				if (selected)
					ImGui::SetItemDefaultFocus();
			}
			ImGui::EndCombo();
		}
		ImGui::PopItemWidth();
		return changed;
	}

	// Dispatch used by the settings.def X-macro: int settings with registered enum
	// metadata render as a combo box; everything else falls back to DrawValueWidget.
	template <typename T>
	static bool DrawValueWidgetForSetting(const char*, const char* id, T& val)
	{
		return DrawValueWidget(id, val);
	}

	static bool DrawValueWidgetForSetting(const char* iniKey, const char* id, int& val)
	{
		if (const SettingEnumMetadata* enumMetadata = GetSettingEnumMetadata(iniKey))
			return DrawEnumValueWidget(id, val, *enumMetadata);
		return DrawValueWidget(id, val);
	}

	// Defined below with the other value widgets; needed here for the non-hotkey fallback.
	static bool DrawValueWidget(const char* id, std::string& val);

	// The language used to be a combo box of its own in the mod menu. It is a setting like any
	// other, so it lives here now - but stored as a language code, which is not something to
	// type into a text box, hence its own widget.
	static bool DrawLanguageValueWidget(const char* id, std::string& val)
	{
		const auto& options = Localization::GetAvailableLanguages();

		std::string preview = val;
		for (const auto& option : options)
			if (option.code == val)
				preview = option.displayName;

		bool changed = false;
		ImGui::PushItemWidth(-1);
		if (ImGui::BeginCombo(id, preview.c_str()))
		{
			for (const auto& option : options)
			{
				std::string label = option.displayName;
				if (!option.complete)
					label += Messages.Language_incomplete_label();

				if (!option.complete)
					ImGui::BeginDisabled();

				const bool selected = option.code == val;
				if (ImGui::Selectable(label.c_str(), selected))
				{
					val = option.code;
					changed = true;
				}
				if (selected)
					ImGui::SetItemDefaultFocus();

				if (!option.complete)
					ImGui::EndDisabled();
			}
			ImGui::EndCombo();
		}
		ImGui::PopItemWidth();
		return changed;
	}

	static bool DrawValueWidgetForSetting(const char* iniKey, const char* id, std::string& val)
	{
		const HotkeyManager::Action action = HotkeyManager::ActionFromIniKey(iniKey);
		if (action != HotkeyManager::Hotkey_Count)
			return DrawHotkeyValueWidget(action, val);
		if (_stricmp(iniKey, "Language") == 0)
			return DrawLanguageValueWidget(id, val);
		return DrawValueWidget(id, val);
	}

	static bool DrawValueWidget(const char* id, float& val)
	{
		ImGui::PushItemWidth(-1);
		const bool changed = ImGui::InputFloat(id, &val, 0.0f, 0.0f, "%.4f");
		ImGui::PopItemWidth();
		return changed;
	}

	static bool DrawValueWidget(const char* id, std::string& val)
	{
		char buf[1024];
		strncpy_s(buf, sizeof(buf), val.c_str(), _TRUNCATE);
		ImGui::PushItemWidth(-1);
		const bool changed = ImGui::InputText(id, buf, sizeof(buf));
		ImGui::PopItemWidth();
		if (changed)
			val = buf;
		return changed;
	}

	static bool IsRestartRequired(const char* iniKey)
	{
		static const char* const kRestartKeys[] = {
			"RenderingWidth", "RenderingHeight", "Viewport", "MenuSize",
			"DinputDllWrapper", "LargeAddressSpace", "BootInto",
			"SwapControllerPos", "EnableControllerHooks", "ForceEnableControllerSettingHooks", "NewControllerSystem",
			"PrimaryKeyboardDeviceId", "IgnoredKeyboardIds", "KeyboardRenameMap", "KeyboardMappings",
			"SpectatorSyncHooksEnabled",
			"D3D9IatFallbackHook", "FixAudioDeviceLossCrash",
			"LogFrameStalls", "PaletteSlotCount",
			nullptr
		};
		for (int i = 0; kRestartKeys[i]; ++i)
			if (_stricmp(iniKey, kRestartKeys[i]) == 0)
				return true;
		return false;
	}

	// Parse a settings.def default-value literal into each supported type.
	static void SettingAssignFromString(bool& val, const char* str) { val = atoi(str) != 0; }
	static void SettingAssignFromString(int& val, const char* str) { val = atoi(str); }
	static void SettingAssignFromString(float& val, const char* str) { val = (float)atof(str); }
	static void SettingAssignFromString(std::string& val, const char* str) { val = str; }

	static std::string SettingValueToString(bool val) { return val ? "1" : "0"; }
	static std::string SettingValueToString(int val) { return std::to_string(val); }
	static std::string SettingValueToString(float val)
	{
		std::ostringstream oss;
		oss << val;
		return oss.str();
	}
	static std::string SettingValueToString(const std::string& val) { return val; }

	static void RestartGame()
	{
		// Prefer relaunching through Steam. Spawning BBCF.exe directly starts it outside
		// the Steam wrapper, which loses the overlay and Cloud saves; under Proton it also
		// bypasses the launcher that set the prefix up in the first place.
		// A TestLink copy (developer builds) is not the copy Steam starts: relaunch its own exe.
		const HINSTANCE viaSteam = TestLink::TestCopy() ? nullptr : ShellExecuteW(
			nullptr, L"open", L"steam://rungameid/586140", nullptr, nullptr, SW_SHOWNORMAL);

		// ShellExecute reports failure as a value of 32 or less. That happens when the
		// steam:// handler is not registered, which is normal in a bare Wine prefix, so
		// fall back to launching the executable rather than leaving the game closed.
		if (reinterpret_cast<UINT_PTR>(viaSteam) <= 32)
		{
			wchar_t exePath[MAX_PATH] = {};
			GetModuleFileNameW(NULL, exePath, MAX_PATH);
			STARTUPINFOW si = { sizeof(si) };
			PROCESS_INFORMATION pi = {};
			if (CreateProcessW(exePath, NULL, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi))
			{
				CloseHandle(pi.hProcess);
				CloseHandle(pi.hThread);
			}
		}
		ExitProcess(0);
	}
}

void SettingsIniWindow::RestartGameNow()
{
	RestartGame();
}

void SettingsIniWindow::DrawOpenButton()
{
	if (!ImGui::Button(L("Settings").c_str()))
		return;

	Open();
}

void SettingsIniWindow::Open(const char* initialFilter)
{
	BuildRows();

	if (initialFilter && *initialFilter)
	{
		// After BuildRows, which clears the filter.
		strncpy_s(m_settingsFilter.InputBuf, sizeof(m_settingsFilter.InputBuf), initialFilter, _TRUNCATE);
		m_settingsFilter.Build();
	}

	ImGui::OpenPopup("Settings##modal");
}

void SettingsIniWindow::BuildRows()
{
	InterfaceSettingsPage::OnOpen();
	m_settingsDraft = Settings::settingsIni;
	m_settingsFilter.Clear();
	m_settingRows.clear();
	m_needsRestart = false;
	g_draft = &m_settingsDraft;

	// A setting with no kSettingMetadata row still works, it just renders with its raw ini
	// key, no tooltip, and lands under "Other" - which is easy to ship without noticing.
	// Five settings had drifted in exactly that way. Say so in the log instead.
#define SETTING(_type, _var, _inistring, _defaultval) \
	const SettingMetadata* metadata_##_var = GetSettingMetadata(_inistring); \
	const HotkeyManager::Action hotkey_##_var = HotkeyManager::ActionFromIniKey(_inistring); \
	const bool isHotkey_##_var = hotkey_##_var != HotkeyManager::Hotkey_Count; \
	if (!isHotkey_##_var && metadata_##_var == nullptr) \
		LOG(1, "[Settings] '%s' has no kSettingMetadata row; it will render as its raw ini key under Other\n", _inistring); \
	m_settingRows.push_back({ \
		_inistring, \
		isHotkey_##_var ? MetadataText(HotkeyManager::DisplayName(hotkey_##_var)) \
			: (metadata_##_var ? MetadataText(metadata_##_var->displayName) : _inistring), \
		isHotkey_##_var ? "Hotkeys" \
			: (metadata_##_var ? metadata_##_var->category : "Other"), \
		isHotkey_##_var ? MetadataText(HotkeyManager::Tooltip(hotkey_##_var)) \
			: (metadata_##_var ? MetadataText(metadata_##_var->tooltip) : MetadataText("No description available.")), \
		_defaultval, \
		[this]() -> bool { \
			char buf[128] = "##"; \
			strncat_s(buf, sizeof(buf), _inistring, _TRUNCATE); \
			return DrawValueWidgetForSetting(_inistring, buf, m_settingsDraft._var); \
		}, \
		[this]() -> bool { return m_settingsDraft._var != Settings::settingsIni._var; }, \
		[this]() { SettingAssignFromString(m_settingsDraft._var, _defaultval); }, \
		IsRestartRequired(_inistring), \
		_stricmp(_inistring, "Language") == 0 \
	});
#include "Core/settings.def"
#undef SETTING

	for (SettingRow& row : m_settingRows)
		row.categoryShown = MetadataText(row.category.c_str());
	++m_rowsBuild;
}

bool SettingsIniWindow::RowMatchesFilter(const SettingRow& row) const
{
	// Asked about 20,000 times a frame while searching (every category walks every row, more
	// than once), and each answer is five loose text matches, tooltips included: typing in the
	// search box took a Debug build from 60 fps to about 25. The answers only change with the
	// search text or the rows, so they are worked out once for each of those.
	if (m_rowMatchesBuild != m_rowsBuild || m_rowMatches.size() != m_settingRows.size()
		|| m_rowMatchesFilter != m_settingsFilter.InputBuf)
	{
		m_rowMatchesBuild = m_rowsBuild;
		m_rowMatchesFilter = m_settingsFilter.InputBuf;
		m_rowMatches.resize(m_settingRows.size());
		for (size_t i = 0; i < m_settingRows.size(); ++i)
		{
			const SettingRow& r = m_settingRows[i];
			m_rowMatches[i] = ImGui::PassFilterLoose(m_settingsFilter, r.name.c_str())
				|| ImGui::PassFilterLoose(m_settingsFilter, r.displayName.c_str())
				|| ImGui::PassFilterLoose(m_settingsFilter, r.category.c_str())
				|| ImGui::PassFilterLoose(m_settingsFilter, r.categoryShown.c_str())
				|| ImGui::PassFilterLoose(m_settingsFilter, r.tooltip.c_str());
		}
	}
	const size_t index = static_cast<size_t>(&row - m_settingRows.data());
	return index < m_rowMatches.size() && m_rowMatches[index] != 0;
}

int SettingsIniWindow::VisibleRowCount(const char* category) const
{
	int count = 0;
	for (const SettingRow& row : m_settingRows)
		if (_stricmp(row.category.c_str(), category) == 0 && RowMatchesFilter(row))
			++count;
	return count;
}

void SettingsIniWindow::DrawRow(SettingRow& row, bool& restartRowChanged)
{
	// One setting on one row, in the pages' look: its name and a faint first line of what it does
	// on the left, the value on the right; the whole explanation (and the settings.ini key) when
	// the mouse rests on it; right-click to put it back to its default.
	const float em = LabUi::Em();
	ImGui::PushID(row.name.c_str());
	const ImVec2 start = ImGui::GetCursorScreenPos();
	const float w = ImGui::GetContentRegionAvail().x;
	const float lh = ImGui::GetTextLineHeight();
	const float rowH = (std::max)(lh * 2.0f + 6.0f * em, ImGui::GetFrameHeight()) + 8.0f * em;
	const float valueX = start.x + (std::max)(w * 0.52f, 240.0f * em);
	ImDrawList* draw = ImGui::GetWindowDrawList();
	const bool hovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem)
		&& ImGui::IsMouseHoveringRect(start, ImVec2(start.x + w, start.y + rowH));
	if (hovered)
		draw->AddRectFilled(start, ImVec2(start.x + w, start.y + rowH), LabUi::RowHover(), 6.0f * em);

	// The name, then the first sentence of the explanation.
	const float textX = start.x + 8.0f * em;
	const float top = start.y + (rowH - (lh * 2.0f + 2.0f * em)) * 0.5f;
	std::string name = row.displayName;
	const bool needsRestart = row.isRestartRequired && row.differsFromOriginal();
	LabUi::TextEllipsis(draw, ImVec2(textX, top), valueX - 10.0f * em, name.c_str(), row.differsFromOriginal() ? LabUi::Text() : LabUi::Soft());
	std::string first = row.tooltip;
	const size_t stop = first.find(". ");
	if (stop != std::string::npos) first = first.substr(0, stop + 1);
	if (needsRestart) first = L("needs a restart  -  ") + first;
	LabUi::TextEllipsis(draw, ImVec2(textX, top + lh + 2.0f * em), valueX - 10.0f * em, first.c_str(), needsRestart ? LabUi::Gold() : LabUi::Faint());

	// The value.
	ImGui::SetCursorScreenPos(ImVec2(valueX, start.y + (rowH - ImGui::GetFrameHeight()) * 0.5f));
	ImGui::PushItemWidth(start.x + w - valueX - 8.0f * em);
	if (row.draw() && row.isRestartRequired)
		restartRowChanged = true;
	ImGui::PopItemWidth();
	const bool valueHovered = ImGui::IsItemHovered();
	// A value that drew more than one line (a hotkey's warning under its key) makes the row
	// taller instead of running into the next one.
	const float valueBottom = ImGui::GetItemRectMax().y + 6.0f * em;

	if (hovered && !valueHovered && !ImGui::IsAnyItemActive())
	{
		ImGui::BeginTooltip();
		ImGui::PushTextWrapPos(ImGui::GetFontSize() * 32.0f);
		ImGui::TextUnformatted(row.displayName.c_str());
		ImGui::Spacing();
		ImGui::TextUnformatted(row.tooltip.c_str());
		ImGui::Spacing();
		ImGui::TextDisabled(L("settings.ini: %s  -  right-click to reset").c_str(), row.name.c_str());
		ImGui::PopTextWrapPos();
		ImGui::EndTooltip();
	}
	if (hovered && !valueHovered && ImGui::IsMouseReleased(ImGuiMouseButton_Right))
		ImGui::OpenPopup("##reset_ctx");
	if (ImGui::BeginPopup("##reset_ctx"))
	{
		char resetLabel[192];
		const SettingEnumMetadata* enumMetadata = GetSettingEnumMetadata(row.name.c_str());
		const char* defaultLabel = row.defaultValue.empty() ? L("empty").c_str() : row.defaultValue.c_str();
		if (enumMetadata)
			defaultLabel = SettingEnumLabelForValue(*enumMetadata, atoi(row.defaultValue.c_str()));
		snprintf(resetLabel, sizeof(resetLabel), L("Reset to default (%s)").c_str(), defaultLabel);
		if (ImGui::MenuItem(resetLabel))
		{
			row.resetToDefault();
			if (row.isRestartRequired)
				restartRowChanged = true;
		}
		ImGui::EndPopup();
	}

	ImGui::SetCursorScreenPos(start);
	ImGui::Dummy(ImVec2(w, (std::max)(rowH, valueBottom - start.y)));
	ImGui::PopID();
}

void SettingsIniWindow::DrawCategoryTable(const char* category, bool& restartRowChanged)
{
	ImGui::PushID(category);
	const float em = LabUi::Em();

	if (_stricmp(category, "Debug") == 0)
	{
		// The dialog opens on top of this popup (nested), so nothing unsaved here is lost.
		if (LabUi::IconTextButton("##settings_bugreport", LabUi::Icon_Bug, L("Report a bug...").c_str()))
			BugReportUi::RequestOpen(BugReportUi::Host::Settings);
		ImGui::SameLine();
		ImGui::AlignTextToFramePadding();
		// Wrapped: the Spanish line is longer than the page.
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
		ImGui::TextWrapped("%s", L("Sends the mod's logs and settings to the mod's developer, with a note from you.").c_str());
		ImGui::PopStyleColor();
	}

	if (_stricmp(category, "Hotkeys") == 0)
	{
		if (LabUi::Button(L("Reset all hotkeys to defaults").c_str()))
		{
#define HOTKEY(_id, _var, _ini, _default, _display, _tooltip) m_settingsDraft._var = _default;
#include "Core/hotkeys.def"
#undef HOTKEY
		}
		ImGui::SameLine();
		ImGui::AlignTextToFramePadding();
		ImGui::TextDisabled("%s", L("Nothing is saved until you press Save at the bottom.").c_str());
	}

	LabUi::BeginCard("##settings_rows", 0.0f, 0.0f, 4.0f * em, false);
	// Two passes so pinned rows lead their category regardless of settings.def order,
	// which exists to keep settings.ini stable and is nobody's idea of a reading order.
	bool firstRow = true;
	for (int pass = 0; pass < 2; ++pass)
	for (SettingRow& row : m_settingRows)
	{
		if (row.pinnedFirst != (pass == 0))
			continue;
		if (_stricmp(row.category.c_str(), category) != 0 || !RowMatchesFilter(row))
			continue;
		if (!firstRow)
		{
			const ImVec2 p = ImGui::GetCursorScreenPos();
			ImGui::GetWindowDrawList()->AddLine(ImVec2(p.x + 8.0f * em, p.y), ImVec2(p.x + ImGui::GetContentRegionAvail().x - 8.0f * em, p.y), LabUi::Line(0.5f));
		}
		firstRow = false;
		DrawRow(row, restartRowChanged);
	}
	LabUi::EndCard();
	ImGui::Spacing();
	ImGui::PopID();
}

namespace
{
	// A heading inside the settings body: the name and a faint rule under it.
	void SettingsHeading(const char* text)
	{
		ImGui::Spacing();
		ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Soft()), "%s", text);
		const ImVec2 p = ImGui::GetCursorScreenPos();
		ImGui::GetWindowDrawList()->AddLine(p, ImVec2(p.x + ImGui::GetContentRegionAvail().x, p.y), LabUi::Line());
		ImGui::Dummy(ImVec2(1.0f, 4.0f * LabUi::Em()));
	}
}

void SettingsIniWindow::DrawNav(float width, float height)
{
	const float em = LabUi::Em();
	ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(LabUi::Panel()));
	ImGui::BeginChild("##settings_nav", ImVec2(width, height), false);
	ImGui::Dummy(ImVec2(1.0f, 4.0f * em));
	ImGui::TextDisabled("  %s", L("Pages").c_str());
	ImGui::Dummy(ImVec2(1.0f, 2.0f * em));
	for (int i = 0; i < SPage_Count; ++i)
	{
		// Pages are never dimmed or hidden by the search: a page is a place, and one that
		// disappears while you type is a place you can no longer get back to.
		const bool on = m_currentPage == i && !m_settingsFilter.IsActive();
		ImGui::PushID(i);
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const float rw = ImGui::GetContentRegionAvail().x, rh = ImGui::GetFrameHeight() + 2.0f * em;
		if (ImGui::InvisibleButton("##page", ImVec2(rw, rh)))
		{
			m_currentPage = i;
			m_settingsFilter.Clear();
		}
		const bool hovered = ImGui::IsItemHovered();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		if (on || hovered)
			draw->AddRectFilled(ImVec2(p.x + 4.0f * em, p.y), ImVec2(p.x + rw - 4.0f * em, p.y + rh), on ? LabUi::Accent(0.22f) : LabUi::RowHover(), 5.0f * em);
		if (on)
			draw->AddRectFilled(ImVec2(p.x + 4.0f * em, p.y + 4.0f * em), ImVec2(p.x + 7.0f * em, p.y + rh - 4.0f * em), LabUi::Accent(), 2.0f * em);
		draw->AddText(ImVec2(p.x + 14.0f * em, p.y + (rh - ImGui::GetTextLineHeight()) * 0.5f), on ? LabUi::Text() : LabUi::Soft(), MetadataText(kSettingsPages[i].label));
		ImGui::PopID();
	}
	ImGui::EndChild();
	ImGui::PopStyleColor();
}

void SettingsIniWindow::DrawPageBody(bool& restartRowChanged)
{
	const SettingsPageInfo& page = kSettingsPages[m_currentPage];

	ImGui::TextUnformatted(MetadataText(page.label));
	ImGui::TextDisabled("%s", MetadataText(page.blurb));
	ImGui::Spacing();

	// Counted first: a page whose rows all sit in one category gets no group heading, because
	// a heading that repeats the page title above it is pure decoration.
	int categoriesWithRows = 0;
	for (const SettingsCategoryInfo& info : kSettingsCategories)
		if (info.page == m_currentPage && VisibleRowCount(info.name) > 0)
			++categoriesWithRows;

	// Drawn by hand: menu size and the game picture with a preview, rather than a table of rows.
	if (m_currentPage == SPage_Interface)
	{
		if (InterfaceSettingsPage::Draw(m_settingsDraft))
			restartRowChanged = true;
		return;
	}

	if (categoriesWithRows == 0)
	{
		ImGui::TextDisabled("%s", L("Nothing on this page matches the search.").c_str());
		return;
	}

	for (const SettingsCategoryInfo& info : kSettingsCategories)
	{
		if (info.page != m_currentPage || VisibleRowCount(info.name) == 0)
			continue;

		if (categoriesWithRows > 1)
			SettingsHeading(MetadataText(info.name));

		DrawCategoryTable(info.name, restartRowChanged);
	}

	// Last thing on the last page, collapsed, and never in search results: the pre-update
	// restore is an escape hatch, not something to stumble on. See ProfileRestorePanel.h.
	if (m_currentPage == SPage_Advanced)
		ProfileRestorePanel::Draw();
}

void SettingsIniWindow::DrawSearchResults(bool& restartRowChanged)
{
	// The heading: what this is and how many settings matched (in a small pill), then how to
	// get back to the pages.
	{
		const float em = LabUi::Em();
		int matches = 0;
		for (const SettingsCategoryInfo& info : kSettingsCategories)
			matches += VisibleRowCount(info.name);
		ImGui::PushFont(NULL, ImGui::GetStyle().FontSizeBase * 1.15f);
		ImGui::TextUnformatted(L("Search results").c_str());
		ImGui::PopFont();
		ImGui::SameLine(0.0f, 8.0f * em);
		char countText[64];
		snprintf(countText, sizeof(countText), L(matches == 1 ? "%d setting" : "%d settings").c_str(), matches);
		const std::string count = countText;
		const ImVec2 ts = ImGui::CalcTextSize(count.c_str());
		const ImVec2 at = ImGui::GetCursorScreenPos();
		const float pillH = ts.y + 4.0f * em;
		const float y = at.y + (ImGui::GetTextLineHeight() * 1.15f - pillH) * 0.5f;
		ImDrawList* draw = ImGui::GetWindowDrawList();
		draw->AddRectFilled(ImVec2(at.x, y), ImVec2(at.x + ts.x + 14.0f * em, y + pillH), matches > 0 ? LabUi::Accent(0.22f) : LabUi::Field(), pillH * 0.5f);
		draw->AddText(ImVec2(at.x + 7.0f * em, y + 2.0f * em), matches > 0 ? LabUi::Text() : LabUi::Faint(), count.c_str());
		ImGui::Dummy(ImVec2(ts.x + 14.0f * em, ImGui::GetTextLineHeight()));
		ImGui::TextDisabled("%s", L("Every page at once. Clear the box, or pick a page on the left, to go back.").c_str());
		ImGui::Spacing();
	}

	int shown = 0;
	for (const SettingsCategoryInfo& info : kSettingsCategories)
	{
		if (VisibleRowCount(info.name) == 0)
			continue;

		++shown;
		// "Page > Category", so a hit also teaches where the setting lives; next time the
		// user goes straight there instead of searching for it again.
		char heading[160];
		snprintf(heading, sizeof(heading), "%s  >  %s", MetadataText(kSettingsPages[info.page].label), MetadataText(info.name));
		SettingsHeading(heading);

		DrawCategoryTable(info.name, restartRowChanged);
	}

	if (shown == 0)
		ImGui::TextDisabled("%s", L("No settings match the current search.").c_str());
}

void SettingsIniWindow::DrawModal()
{
	if (m_settingRows.empty())
		return;

	const float footerHeight = (m_needsRestart ? 70.0f : 46.0f) * LabUi::Em();

	// The pages' look (2026-12-15): cards of rows, switches, the nav like the mod menu's.
	LabUi::Scope look;
	const float em = LabUi::Em();
	const ImVec2 display = ImGui::GetIO().DisplaySize;
	ImGui::SetNextWindowSize(ImVec2((std::min)(940.0f * em, display.x * 0.92f), (std::min)(680.0f * em, display.y * 0.9f)), ImGuiCond_Always);
	ImGui::SetNextWindowBgAlpha(0.98f);
	if (!ImGui::BeginPopupModal("Settings##modal", nullptr, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoTitleBar))
		return;
	Seasonal::WindowBack();   // no-ops unless a seasonal look is on

	{
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const float side = ImGui::GetFrameHeight();
		LabUi::DrawIcon(ImGui::GetWindowDrawList(), LabUi::Icon_Gear, ImVec2(p.x + side * 0.5f, p.y + side * 0.5f), side * 0.8f, LabUi::Accent());
		ImGui::Dummy(ImVec2(side, side));
		ImGui::SameLine(0.0f, 8.0f * em);
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(L("Settings").c_str());
		ImGui::SameLine(0.0f, 12.0f * em);
		ImGui::TextDisabled("%s", L("Rest the mouse on a setting for what it does; right-click it to reset it.").c_str());
		const float closeSide = ImGui::GetFrameHeight();
		LabUi::SameLineRight(closeSide);
		if (LabUi::IconButton("##settings_close", LabUi::Icon_Close, closeSide, LabUi::Soft(), L("Close without saving").c_str(), false))
			ImGui::CloseCurrentPopup();
	}
	ImGui::SetNextItemWidth(-1.0f);
	if (ImGui::InputTextWithHint("##settings_filter", L("Search every setting by name, page or key...").c_str(), m_settingsFilter.InputBuf, IM_ARRAYSIZE(m_settingsFilter.InputBuf)))
		m_settingsFilter.Build();
	ImGui::Spacing();

	DrawNav(170.0f * em, -footerHeight);
	ImGui::SameLine(0.0f, 8.0f * em);

	bool anyRestartRowChangedThisFrame = false;

	ImGui::BeginChild("##settings_scroll", ImVec2(0, -footerHeight), false);
	{
		const ImGuiStyle& style = ImGui::GetStyle();
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(style.FramePadding.x, style.FramePadding.y + 1.0f));

		if (m_settingsFilter.IsActive())
			DrawSearchResults(anyRestartRowChangedThisFrame);
		else
			DrawPageBody(anyRestartRowChangedThisFrame);

		ImGui::PopStyleVar();
	}
	ImGui::EndChild();

	if (anyRestartRowChangedThisFrame)
	{
		m_needsRestart = false;
		for (SettingRow& row : m_settingRows)
			if (row.isRestartRequired && row.differsFromOriginal())
			{
				m_needsRestart = true;
				break;
			}
	}

	if (m_needsRestart)
		ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Gold()), "%s",
			L("Some changes require a restart to take effect.").c_str());

	// Bottom left: the folder maintenance buttons. Bottom right: Cancel / Save / Restart.
	m_maintenance.DrawButtons();
	ImGui::SameLine();

	const char* saveLabel = L(m_needsRestart ? "Save and Restart" : "Save").c_str();
	const char* cancelLabel = L("Cancel").c_str();
	const char* restartLabel = L("Restart Game").c_str();
	const float footerWidth = ImGui::CalcTextSize(cancelLabel).x + ImGui::CalcTextSize(saveLabel).x + ImGui::CalcTextSize(restartLabel).x
		+ 3.0f * 24.0f * em + 2.0f * 6.0f * em;
	LabUi::SameLineRight(footerWidth);

	if (LabUi::Button(cancelLabel))
		ImGui::CloseCurrentPopup();

	ImGui::SameLine(0.0f, 6.0f * em);

	if (LabUi::Button(saveLabel, true))
	{
		const bool debugLogsWereEnabled = Settings::settingsIni.generateDebugLogs;

		// Display settings that change on restart: remember what they replace, so the game can
		// ask after the restart whether to keep them and put them back if nobody answers.
		// The game's own Screen Option values first: applied (and saved by the game) the way its
		// menu does it, before the settings below are stored.
		std::vector<std::pair<std::string, std::string>> gamePrevious = InterfaceSettingsPage::CommitGame(m_settingsDraft);
		{
			std::vector<std::pair<std::string, std::string>> previous = gamePrevious;
			const auto isDisplayKey = [](const char* key) {
				for (int i = 0; InterfaceSettingsPage::kRestartKeys[i]; ++i)
					if (_stricmp(key, InterfaceSettingsPage::kRestartKeys[i]) == 0)
						return true;
				return false;
			};
#define SETTING(_type, _var, _inistring, _defaultval) \
			if (m_settingsDraft._var != Settings::settingsIni._var && isDisplayKey(_inistring)) \
				previous.emplace_back(_inistring, SettingValueToString(Settings::settingsIni._var));
#include "Core/settings.def"
#undef SETTING
			if (!previous.empty() && m_needsRestart)
				DisplayConfirm::SavePending(previous);
			else if (!gamePrevious.empty())
				DisplayConfirm::StartLive(gamePrevious);   // no restart: ask now
		}
		const std::string languageBeforeSave = Settings::settingsIni.language;

#define SETTING(_type, _var, _inistring, _defaultval) \
		if (m_settingsDraft._var != Settings::settingsIni._var) { \
			Settings::changeSetting(_inistring, SettingValueToString(m_settingsDraft._var)); \
			Settings::settingsIni._var = m_settingsDraft._var; \
		}
#include "Core/settings.def"
#undef SETTING

		if (Settings::settingsIni.generateDebugLogs != debugLogsWereEnabled)
			SetLoggingEnabled(Settings::settingsIni.generateDebugLogs);

		// Every string the menus draw is looked up per frame, so reloading here is enough to
		// change the whole UI language without a restart.
		if (Settings::settingsIni.language != languageBeforeSave)
		{
			Localization::Reload(Settings::settingsIni.language);
			Settings::settingsIni.language = Localization::GetCurrentLanguage();
			Settings::changeSetting("Language", Settings::settingsIni.language);
		}

		// Push the settings that subsystems read through g_modVals (keybinds, frame history
		// sizing, palette/upload toggles). Without this they'd only take effect on the next
		// D3D device reset.
		Settings::applyRuntimeSettings();

		ImGui::CloseCurrentPopup();

		// After the game has saved any display options it is applying (its background save).
		if (m_needsRestart)
			DisplayConfirm::RestartWhenSaved();
	}

	ImGui::SameLine(0.0f, 6.0f * em);

	if (LabUi::Button(restartLabel))
		RestartGame();
	LabUi::ItemTip(L("Closes the game and starts it again through Steam (nothing is saved first).").c_str());

	Seasonal::WindowFront();
	m_maintenance.DrawModals();

	BugReportUi::DrawInSettings();   // nested in this popup (Settings > Debug)
	ImGui::EndPopup();
}
