#pragma once
#include "impl_format.h"
#include "PaletteFolderLoader.h"

#include "CharPaletteHandle.h"

#include "Game/characters.h"
#include "Game/Player.h"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#include <string>

class PaletteManager
{
public:
	PaletteManager();
	~PaletteManager();
	std::vector<std::vector<IMPL_data_t>> &GetCustomPalettesVector();

	bool PushImplFileIntoVector(IMPL_t &filledPal);
	bool PushImplFileIntoVector(CharIndex charIndex, IMPL_data_t &filledPalData);
	bool WritePaletteToFile(CharIndex charIndex, IMPL_data_t *filledPalData);
	bool WriteDownloadedPaletteToFile(CharIndex charIndex, IMPL_data_t* filledPalData, std::string* savedPalName = nullptr);

	// Re-reads every palette file from disk and refreshes palettes.ini, on a worker thread.
	//
	// Never blocks the caller, and never makes a later frame block either: the palettes
	// already loaded stay live and readable for as long as the worker takes, and the new set
	// replaces them in one swap when it is ready. So this is safe to press mid-match - the
	// render thread does no file I/O and takes no wait, which is the whole point of it being
	// a reload rather than the first load.
	//
	// 'onComplete' runs on the game thread once the new set is live, for callers that need to
	// look something up in it (the editor re-selecting the palette you just saved). It is
	// dropped if the reload is superseded or cancelled.
	//
	// 'quiet' keeps the reload out of the overlay log. Callers that reload only to register a
	// file they just wrote used to wrap the synchronous call in EnableLog(false) for this;
	// that cannot work once the logging happens on a later frame, so it is a parameter.
	void ReloadAllPalettes(std::function<void()> onComplete = std::function<void()>(),
		bool quiet = false);

	// Puts the palette vectors into a usable empty state (every character holding only its
	// "Default" entry) without touching the disk, then kicks the real load onto a worker
	// thread. Reading a large palette collection off a cold disk took 14.5s in one report,
	// and doing that inline at the title screen froze the game for exactly that long.
	void StartAsyncPaletteLoad();

	// Swaps in a finished background load. Cheap and non-blocking when the load is still
	// running or already collected; call it once per frame from the game thread.
	void PumpAsyncPaletteLoad();

	// Blocks until the palette data is actually there. For callers that cached the vector
	// reference from GetCustomPalettesVector() and so never go back through a guarded getter.
	void EnsurePalettesReady();

	// Cancels a background load and waits a bounded time for the worker to notice. Called
	// from the destructor, which can run from DllMain - so it must never block forever.
	void ShutdownAsyncPaletteLoad();

	int GetOnlinePalsStartIndex(CharIndex charIndex);
	void OverwriteIMPLDataPalName(std::string fileName, IMPL_data_t& palData);

	// Builds a palette from the character's built-in template with only the character
	// color file replaced. Used by the PNG importer: a PNG carries a single 256-color
	// palette, so the seven effect files are taken from the template instead of being
	// left as zeroes (which would render every effect black).
	bool CreatePaletteFromCharacterFile(CharIndex charIndex, const std::string& palName,
		const char* characterFileData, IMPL_data_t& outPalData);

	// Return values:
	// ret > 0, index found
	// ret == -1, index not found
	// ret == -2, charindex out of bound
	// ret == -3, default palette or no name given
	int FindCustomPalIndex(CharIndex charIndex, const char* palNameToFind);
	bool PaletteArchiveDownloaded();
	bool SwitchPalette(CharIndex charIndex, CharPaletteHandle& palHandle, int newCustomPalIndex);
	// Shows another of the game's own colours (0..23) on a player in the match: that colour's
	// palette, which every match has loaded, written over the picked one. A ghost bot wears its
	// chosen colour this way whatever was picked for it. False when the storage is not ready.
	bool ApplyNativeColour(CharPaletteHandle& palHandle, int colour);
	void ReplacePaletteFile(const char* newPalData, PaletteFile palFile, CharPaletteHandle& palHandle);
	void RestoreOrigPal(CharPaletteHandle& palHandle);
	const char* GetCurPalFileAddr(PaletteFile palFile, CharPaletteHandle& palHandle);
	// The palette the character had when the match started - i.e. whichever in-game colour
	// the player picked. This is what "Default" means, and the only place its actual
	// colours exist: the Default entry in the custom list is an empty placeholder.
	const char* GetOrigPalFileAddr(PaletteFile palFile, CharPaletteHandle& palHandle);
	const char* GetCustomPalFile(CharIndex charIndex, int palIndex, PaletteFile palFile, CharPaletteHandle& palHandle);
	int GetCurrentCustomPalIndex(CharPaletteHandle& palHandle) const;
	const IMPL_info_t& GetCurrentPalInfo(CharPaletteHandle& palHandle) const;
	void SetCurrentPalInfo(CharPaletteHandle& palHandle, IMPL_info_t& palInfo);
	const IMPL_data_t& GetCurrentPalData(CharPaletteHandle& palHandle);
	void LoadPaletteSettingsFile();
	const std::vector<std::vector<std::string>>& GetPaletteSlots() const { return m_paletteSlots; }
	// A custom palette's data by index, without needing a live CharPaletteHandle - the
	// character select preview has no handle to go through. Null if out of range.
	const IMPL_data_t* GetCustomPalData(CharIndex charIndex, int palIndex) const;
	bool SavePaletteSettingsFile(const std::vector<std::vector<std::string>>& slots);

	// Call it ONCE per frame
	void OnUpdate(CharPaletteHandle& P1, CharPaletteHandle& P2);

	// Call it ONCE per frame, after OnUpdate. Keeps Platinum's item palettes (the eight engine
	// palettes her drive items draw her from) equal to whatever the mod last wrote into her own
	// palette storage. See docs/Research/PlatinumPaletteSlots.md.
	void UpdatePlatinumItemPalettes(Player& playerOne, Player& playerTwo);

	// Copies the player's current palette storage into every engine custom palette slot reserved
	// by that player's entities (for Platinum: PaletteControlObj1..8). Returns false when a slot
	// could not be resolved, in which case the caller falls back to clearing the link.
	bool SyncOwnedCustomPaletteSlots(Player& player);

	// Call it ONCE upon match start (GetMatchVariables: once per battle load). applyIni says which
	// sides get their palettes.ini palette: both offline, only our own side online (the opponent's
	// palette comes from them), none for a spectator. A side whose storage is not usable yet is
	// retried every frame from OnUpdate for the rest of the battle.
	void OnMatchInit(Player& playerOne, Player& playerTwo, bool applyIniP1, bool applyIniP2);

	void OnMatchRematch(Player& playerOne, Player& playerTwo);
	// Call it when the game enters character select. Only undoes the PaletteLegacyIndexToggle
	// colour flip; a no-op otherwise.
	void OnCharacterSelect(CharPaletteHandle& playerOne, CharPaletteHandle& playerTwo);
	void OnMatchEnd(CharPaletteHandle& playerOne, CharPaletteHandle& playerTwo);

private:
	// The worker builds into its own PaletteSet and the game thread swaps the result in, so
	// no reader ever observes a half-populated m_customPalettes and no read path needs a lock.
	struct AsyncPaletteLoad
	{
		std::thread worker;
		std::atomic<bool> done { false };
		std::atomic<bool> cancel { false };
		bool forceFullReread = false;
		bool quiet = false;
		std::function<void()> onComplete;
		PaletteLoadOutcome outcome;
	};

	std::unique_ptr<AsyncPaletteLoad> m_asyncLoad;

	// Every palette consumer runs on the game thread today, so this only guards against a
	// future caller that does not. Reads take the mutex solely while a load is in flight -
	// m_loadPending is the fast path, and it is false for the whole rest of the session.
	mutable std::mutex m_asyncLoadMutex;
	std::atomic<bool> m_loadPending { false };

	// False only until the first load lands. While it is true a pending load is a refresh,
	// and a refresh never has to be waited for - the set in hand is still valid.
	std::atomic<bool> m_haveUsableSet { false };

	// Blocks until any in-flight background load has been swapped in. Every accessor that
	// reads palette data calls it, so callers can never see the pre-load placeholder set by
	// accident; it costs one atomic load once the data is in.
	void EnsurePalettesLoaded() const;
	void CollectAsyncPaletteLoad();
	// Returns the completion callback to run once the lock is released - running it under the
	// lock would let a callback that touches palette data deadlock on it.
	std::function<void()> CollectAsyncPaletteLoadLocked();
	void BeginAsyncLoad(bool forceFullReread, bool quiet, std::function<void()> onComplete);
	void AdoptLoadOutcome(PaletteLoadOutcome& outcome, bool quiet);

	std::vector<std::vector<IMPL_data_t>> m_customPalettes;
	std::vector<std::vector<std::string>> m_paletteSlots;
	std::vector<int> m_onlinePalsStartIndex;
	bool m_loadOnlinePalettes = false;
	bool m_PaletteArchiveDownloaded = false;
	// CharPaletteHandle::GetWriteGeneration() value last propagated to each player's item palettes.
	unsigned m_platinumSyncedGeneration[2] = { 0, 0 };

	// Undoes UpdatePalette()'s index toggle on the in-match -> not-in-match edge, so paths that
	// re-enter a match without passing through character select (training's matchup change) do
	// not read our toggle as the player's colour pick. See the definition.
	void RestoreNativePalIndexOnMatchExit(CharPaletteHandle& P1, CharPaletteHandle& P2);
	bool m_wasInMatch = false;

	// Per side: OnMatchInit could not initialise the handle yet, retry from OnUpdate.
	struct PendingMatchInit
	{
		bool pending = false;
		bool applyIni = false;
		Player* player = nullptr;
	};
	PendingMatchInit m_pendingInit[2];
	bool TryInitPlayer(Player& player, bool applyIni, int side);
	void RetryPendingMatchInit();

	// FixOnlineMirrorColour: the byte value currently patched into the game's mirror wrap (-1 = not
	// patched yet this session).
	int m_mirrorWrapApplied = -1;
	void ApplyMirrorColourFix();

	void CreatePaletteFolders();
	void InitCustomPaletteVector();
	void InitPaletteSlotsVector();
	void InitOnlinePalsIndexVector();
	void ApplyDefaultCustomPalette(CharIndex charIndex, CharPaletteHandle& charPalHandle, int side);
};
