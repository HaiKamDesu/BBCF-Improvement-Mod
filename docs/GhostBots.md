# Ghost Bots

Bots built from a player's replays in the replay database, fought in training (as the dummy) or
in versus, one bot or two against each other. In-game: F1 > Ghost Bots.

## How a bot is made
1. **Download**: the player's replays of that character from the replay database (API v2,
   bundles of up to 1000).
2. **Record**: each replay is played through the game itself, fast-forwarded, by hidden copies
   of the game (BotFarm). Every frame of the player's side becomes a *case*: both characters'
   actions and timers, spacing, stun, meters, objects on screen, and the input the player gave.
3. **Route models and step edges**: from the recordings, which combo routes the player goes on
   with from each situation, and how far each step of a combo still works. Bots under 100
   replays skip this.
4. **Test**: held-out replays are played again with the bot in the player's seat; the
   **scorecard** compares the bot with its player in the same situations (combos, defence,
   offence, and how much it plays like them).

## How a bot plays
Every frame it looks for the recorded moment closest to the live one and keeps following that
recording while the fight stays close to it; when the fight drifts away it searches again. Combo
decisions use the route models. It only knows what the player did on record: a matchup or a
situation the player never played has nothing to follow.

## Memory
A bot keeps its player's cases in memory, which needs 4 GB mode (2 GB holds about a third of a
bot).

## Where the code is
- `src/Game/ReplayAi/`: recording (`BotRecorder`, `ReplaySim`), building (`BotBuilder`,
  `BotPipeline`, `BotFarm`, `BotTrainer`), playing (`BotRuntime`), tests (`BotEval`).
- `src/Overlay/Window/ReplayAi*`: the Ghost Bots window, wizard and scorecard.
- `tools/replayai_eval.py`, `replayai_scorecard.py`, `replayai_routes.py`, `replayai_pickscore.py`,
  `replayai_stepedges.py`, `resource/replayai/replayai_train.py`: the scripts the mod runs while it
  builds a bot (embedded in the DLL).
