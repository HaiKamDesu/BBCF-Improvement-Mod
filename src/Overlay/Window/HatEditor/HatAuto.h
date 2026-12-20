#pragma once

// Santa hat editor (developer builds only, BBCF_DEV_TOOLS): hats placed automatically from a few
// hand-placed ones (keyframes). Most of a character's sprites reuse a handful of head drawings,
// moved, turned, scaled or mirrored; for every sprite this finds the keyframe head that matches
// best and the similarity transform that puts it there (palette colours compared pixel by pixel,
// coarse-to-fine over position, rotation, scale and mirror), and maps that keyframe's hat through
// it. Plain C++ with no game or Windows dependency: tools/hat/hatauto_harness.cpp builds it on its
// own to measure it against hand placements.
#ifdef BBCF_DEV_TOOLS

#include "HatModel.h"
#include "HatSprites.h"

#include <atomic>
#include <vector>

namespace HatAuto
{
	struct Key
	{
		int sprite = -1;   // index in Character::sprites
		Hat::Placement p;
	};

	struct Pose
	{
		float x = 0.0f, y = 0.0f;       // where the keyframe's brim centre lands (sprite space)
		float angle = 0.0f;             // radians, sprite space (y down: positive turns clockwise)
		float scale = 1.0f;
		bool mirror = false;
	};

	struct Guess
	{
		bool found = false;
		Hat::Placement p;
		Pose pose;
		int key = -1;              // index in the keys it came from
		int from = -1;             // the neighbouring sprite it was carried over from (-1: matched to the keyframe directly)
		float score = 0.0f;        // how well the keyframe's head matches here, 0..1
		float confidence = 0.0f;   // 0..1: the score, less when a second place is close or the pose is unusual
		int cluster = -1;          // RecommendKeyframes: the head drawing it shares
		// Propagate: the other places it considered (best first, the winner included), for
		// Learn to choose between.
		struct Alt { Hat::Placement p; float score = 0.0f; int key = -1; int from = -1; Pose pose; };
		std::vector<Alt> alts;
	};

	struct Progress
	{
		std::atomic<int> done{ 0 };
		std::atomic<int> total{ 0 };
		std::atomic<bool> cancel{ false };
		void (*onThread)() = nullptr;   // called first on every worker thread Propagate starts (priority)
	};

	// Every sprite's hat from the keyframes (out[i] for c.sprites[i]; a keyframe's own sprite gets
	// its own hat with score 1). threads <= 0: all cores but one. Blocks until done or cancelled.
	// pools (per sprite, optional, see BodyPools): a sprite only gets hats from keyframes of its own
	// pool, so a giant robot's or a close-up cut-in's head never sizes an ordinary one.
	void Propagate(const HatSprites::Character& c, const std::vector<Key>& keys, std::vector<Guess>& out, Progress* progress = nullptr, int threads = 0,
		const std::vector<unsigned char>* pools = nullptr);

	// The sprites to place by hand next so more of the others get a keyframe with the same head
	// drawing: the sprites not matched surely yet (score under `sure`) grouped by their head as
	// Propagate found it (in `guesses`), one per group (biggest groups first). Fills
	// guesses[i].cluster. `threshold`: how alike two heads must be to share a keyframe (0..1).
	// Sprites whose best match scored under `noHead` are left out (cluster -1): probably no head.
	std::vector<int> RecommendKeyframes(const HatSprites::Character& c, const std::vector<Key>& keys, std::vector<Guess>& guesses,
		float threshold = 0.55f, float noHead = 0.30f, float sure = 0.70f);

	// How alike two sprites' heads are under the given hats (0..1, the measure RecommendKeyframes
	// groups by).
	float HeadSimilarity(const HatSprites::Character& c, int a, const Hat::Placement& pa, int b, const Hat::Placement& pb);

	// A hat without keyframes, from the sprite's topmost hurtbox (usually the head), sized and
	// placed the way the hand placements sit on their heads. false when the sprite has no hurtbox.
	bool FromHurtbox(const HatSprites::Sprite& s, Hat::Placement* out);

	// ---- learning from the reviews ----------------------------------------------------------------
	//
	// Everything reviewed so far teaches the next pass: hats placed by hand and automatic hats
	// accepted are keyframes and positives, hats marked wrong are negatives (never offered again).
	// A small model (logistic regression on a few measures of a hat on its sprite: how well the
	// nearest keyframe's head matches under it, its size against the usual size of its body (capped
	// at half / double, so it can never favour a giant hat; see BodyPools),
	// how far it is from the reviewed hats on neighbouring frames, how much the pixels under and
	// over its brim look like the face and hair of the reviewed hats) is fitted to those labels.
	// It picks between Propagate's candidates and says how likely the reviewer is to accept each
	// hat (the confidence).
	struct Label
	{
		int sprite = -1;
		Hat::Placement p;
		bool good = false;   // accepted / placed by hand (true) or marked wrong (false)
		bool hand = false;   // placed or adjusted by hand
		// An adjustment: good, the hat the reviewer dragged into place over an automatic one; bad,
		// the automatic hat it replaced (close to right: a near miss, not a hat on the wrong thing).
		bool adjusted = false;
	};

	// "Different body": sprites whose heads are drawn at another size than the character's own
	// (Kokonoe's Golden Tager, close-up cut-ins). Their hats are learned and propagated only among
	// themselves (pool 1), never from or to the ordinary sprites (pool 0), and never count towards
	// the character's usual hat size. A sprite is in pool 1 when `marks` says so (the reviewer's
	// "different body" mark), when its good hat is under half or over twice the usual size, or
	// when most good hats of its animation are. usual: the median good hat width of pool 0.
	void BodyPools(const HatSprites::Character& c, const std::vector<Label>& labels, const std::vector<unsigned char>* marks,
		std::vector<unsigned char>& pools, float* usual = nullptr);

	enum { kFeatures = 12 };
	struct Model
	{
		bool trained = false;
		int positives = 0, negatives = 0;
		float sizeRef = 0.0f;               // the median brim width of the good hats (ordinary body: pool 0)
		float tiltRef = 0.0f;               // their median brim angle (radians)
		float mean[kFeatures] = {}, scale[kFeatures] = {};   // standardisation
		float w[kFeatures] = {}, bias = 0.0f;
		float faceLL[256] = {}, topLL[256] = {};   // palette index log-odds: under the brim / under the hat
		float Predict(const float* f) const;       // 0..1
	};

	// What LearnAndPlace does with adjustments (the harness's adjsim compares them).
	struct LearnOptions
	{
		bool adjustedNegatives = true;   // fit the model to the automatic hats adjusted by hand as negatives too
	};
	extern LearnOptions g_learnOptions;

	struct LearnReport
	{
		int keys = 0, positives = 0, negatives = 0, placed = 0, avoided = 0;
		int ownBody = 0;                // sprites in the different-body pool (marked or found by size)
		float cvAuc = 0.0f;             // cross-validated (by animation) on the labels
		float meanConfidence = 0.0f;    // over the placed hats
		unsigned int ms = 0;
	};

	// The measures the model reads for hat `p` on sprite `sprite` (see Model). `labels` are the
	// reviewed hats (the neighbours' and the face/hair statistics come from the good ones).
	struct Learner;
	Learner* NewLearner(const HatSprites::Character& c, const std::vector<Label>& labels, int threads = 0, void (*onThread)() = nullptr,
		const std::vector<unsigned char>* marks = nullptr);
	void DeleteLearner(Learner* l);
	void Features(Learner& l, int sprite, const Hat::Placement& p, float* out, const std::vector<int>* exclude = nullptr);
	const Model& Fit(Learner& l, const std::vector<int>& rows, float lambda = 0.01f);   // rows: indices into the labels
	Model& LearnerModel(Learner& l);

	// "Learn & re-place": fits the model to `labels`, propagates from every good label as a
	// keyframe, and gives every sprite without a good label (or a hidden one, listed in `skip`)
	// the candidate the model likes best (never one close to a hat marked wrong on it), with the
	// model's probability as its confidence. out[i] for c.sprites[i]. marks: the sprites marked
	// "different body" (see BodyPools); the model is fitted to the ordinary body's reviews only.
	void LearnAndPlace(const HatSprites::Character& c, const std::vector<Label>& labels, const std::vector<int>& skip,
		std::vector<Guess>& out, Progress* progress = nullptr, int threads = 0, LearnReport* report = nullptr,
		const std::vector<unsigned char>* marks = nullptr);
}

#endif
