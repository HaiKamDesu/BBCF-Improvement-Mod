#pragma once

// Online match start on a PC whose frames run long ("Synchronizing..." until the room error).
//
// GGPO reads and sends its packets only while the game calls RollbackMgr_Idle (0x783430,
// docs/Decompilation/Lobby_E_ConnectionNetcode.md). Once the battle runs, OnlineBattle_Tick calls
// it every frame. Before that, while the new session synchronizes (5 sync round trips each way),
// the only caller is the 60 FPS frame limiter FUN_0044F790, and only on its way into the wait at
// the end of a frame: a frame that already took 16.7 ms or more has no wait, so no Idle. A PC that
// renders that screen slower than 60 FPS (here a Proton game at ~40 FPS while music sharing runs)
// never pumps GGPO: it sends its first sync request when the session is made and nothing after,
// reads none of the peer's, and both sides give up after 20 s with the room's common error.
//
// Each frame while the session is still synchronizing, this calls RollbackMgr_Idle once more (from
// EndScene, on the game thread, before the limiter). Calling it again on a PC that did wait only
// reads and sends a little sooner. Stops the moment the session runs; never during a battle, and
// nothing about inputs or the game's state changes (tournament-legal: it only lets the connection
// come up). The game's bytes are checked first; a different build leaves it off.
namespace NetSyncPump
{
	void OnFrame();
}
