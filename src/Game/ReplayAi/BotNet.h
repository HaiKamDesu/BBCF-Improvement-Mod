#pragma once

#include "BotData.h"

#include <cstdint>
#include <string>
#include <vector>

// The learned bot (feature/replay-ai): a small recurrent network trained on a player's
// recordings (replayai_neural_pilot.py), run one step per game frame.
//
// It reads the fight frame by frame from the start of the round - both actions, how far into
// them, distance, positions, stun, life and meters, the opponent's nearest projectile, and
// the input the player's side had on that frame - and gives a probability for every direction
// and button combination of the next frame's input; the bot presses one drawn from them.
// About a million multiply-adds per frame: a fraction of a millisecond on any PC.
//
// The weights are one file in the bot's folder (model.bin), part of an exported bot, so a bot
// trained on one PC plays on another without training. Features and their scaling mirror the
// training script; change both together.
namespace BotNet
{
	struct Model
	{
		int actions = 0;        // action vocabulary (last id = an action never seen in training)
		int hidden = 0;
		int numeric = 0;
		std::vector<uint32_t> actionHash;   // id -> action hash
		// Version 3 models: the mechanics columns (BotData::FrameMech) as extra numeric inputs,
		// each as (value - offset) * scale; a scale of 0 is a column the player's recordings never used.
		bool hasMech = false;
		float mechOffset[BotData::kMechColumns] = {}, mechScale[BotData::kMechColumns] = {};
		// Version 4 models: the tracked objects of both sides (BotData::FrameObj) - the first two of
		// each side by their action (through helperEmb) and all of them as numbers (kObjNumbers).
		bool hasObjects = false;
		bool hasCombo = false;   // version 5: the combo state (BotData::FrameComboPacked) as 6 more numbers
		// Version 6: every object slot of both sides (objSlots 8: FrameObj then FrameObjMore) and
		// BotData::FrameVictim (what other characters' moves leave on each player).
		bool hasVictim = false;
		int objSlots = BotData::kObjects;
		static constexpr int kVictimRanged = 22;   // FrameVictim values 8-18 of each side
		float victimOffset[kVictimRanged] = {}, victimScale[kVictimRanged] = {};
		std::vector<float> selfEmb, oppEmb, helperEmb, dirEmb;
		std::vector<float> inW, inB;
		std::vector<float> wih[2], whh[2], bih[2], bhh[2];
		// Version 2 models only ("plan first"): the network names the move it means to start
		// next, and the input heads are given it.
		bool hasPlan = false;
		std::vector<float> planW, planB, planEmb;
		std::vector<float> dirW, dirB, btnW, btnB;

		int ActionId(uint32_t hash) const;
	};

	// False (with a reason) when the bot has no model or the file is not one.
	// file: model.bin (the bot), or model_test.bin (the network its scorecard test plays with).
	bool Load(const std::wstring& botFolder, Model& model, std::string& error, const wchar_t* file = L"model.bin");

	struct State
	{
		std::vector<float> h[2];
		// The plan is drawn with noise that is kept while the own action lasts (the Gumbel-max
		// way of drawing from a distribution): the choice then moves only as the network's
		// opinion moves, instead of being drawn again every frame.
		uint32_t planAction = 0xFFFFFFFF;
		std::vector<float> planNoise;
		int plan = 0;
		void Reset(int hidden);
	};

	// What the network is told about one frame.
	struct Frame
	{
		BotData::SideState self, opp;
		BotData::FrameExt ext;
		BotData::FrameMech mech;         // both characters' own mechanics
		BotData::FrameObj obj = {};      // both sides' objects (version 4 models)
		BotData::FrameComboPacked combo = {};   // both sides' combo state (version 5 models)
		BotData::FrameObjMore objMore = {};      // object slots 5-8 (version 6 models)
		BotData::FrameVictim victim = {};        // version 6 models
		int selfTime = 0, oppTime = 0;   // frames into the current action, each side
		uint8_t input = 5;               // the player's side's input on this frame (screen directions)
	};

	// Advances the state by one frame. With out != nullptr also draws the next frame's input
	// (screen directions, as the game takes it): rng is a xorshift state, temperature flattens
	// (> 1) or sharpens (< 1) the choice.
	// planTemperature (version 2 models): < 1 = the plan is more often his most likely move;
	// planComboTemperature is used while the opponent is in hitstun, and there the direction
	// and button temperatures are multiplied by inputComboScale (a combo is executed, not
	// improvised: one stray input drops it for good).
	void Step(const Model& model, State& state, const Frame& frame, uint8_t* out, uint32_t& rng, float dirTemperature, float buttonTemperature,
		float planTemperature = 1.0f, float planComboTemperature = 1.0f, float inputComboScale = 1.0f);
}
