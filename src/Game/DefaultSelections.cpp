#include "DefaultSelections.h"

#include "Audio/CssCdArt.h"
#include "Audio/MusicCatalog.h"
#include "Audio/RebellionIII.h"
#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Game/StageCatalog.h"
#include "Game/gamestates.h"

extern unsigned int g_cssStageMenuBuilds;
extern unsigned int g_cssMusicMenuBuilds;

namespace DefaultSelections
{
void Tick()
{
	RebellionIII::Tick();
	CssCdArt::Tick();
	StageCatalog::TickDecisions();   // the picker's "Frequently used"

	// The pickers' pictures: read once the game is past its boot (the main menu or later),
	// in the background, so they are ready before a picker is opened.
	static bool preloaded = false;
	if (!preloaded && g_gameVals.pGameState && (*g_gameVals.pGameState == GameState_MainMenu || isOnCharacterSelectionScreen()))
	{
		preloaded = true;
		StageCatalog::Preload();
		MusicCatalog::Preload();
	}
	static unsigned int stageSeen = 0, musicSeen = 0;

	if (g_cssStageMenuBuilds != stageSeen)
	{
		stageSeen = g_cssStageMenuBuilds;
		const int stage = StageCatalog::DefaultStage();
		if (stage >= 0 && g_gameVals.stageSelect_X && g_gameVals.stageSelect_Y)
		{
			StageCatalog::Pick(stage);
			LOG(1, "[DefaultSelections] stage cursor on the default: %s\n", StageCatalog::Get(stage).name);
		}
	}

	// The music menu's rows are filled a moment after the reset the hook sees; wait for them.
	if (g_cssMusicMenuBuilds != musicSeen && MusicCatalog::MenuReady())
	{
		musicSeen = g_cssMusicMenuBuilds;
		const int track = MusicCatalog::DefaultTrack();
		if (track >= 0)
		{
			const bool ok = MusicCatalog::Select(track, true);
			const int i = MusicCatalog::FindById(track);
			LOG(1, "[DefaultSelections] music cursor on the default: %s%s\n",
				i >= 0 ? MusicCatalog::Get(i).title : "?", ok ? "" : " (could not be placed)");
		}
	}
}
}
