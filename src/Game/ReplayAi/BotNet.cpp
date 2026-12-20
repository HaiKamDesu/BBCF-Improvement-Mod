#include "BotNet.h"

// The arithmetic in this file runs once per game frame (and thousands of times a second while
// replays are simulated), so it is compiled optimised even in a debug build, where it was 40
// times slower than it needs to be (3.5 ms a step: an evaluation that takes 10 minutes took an
// hour). The inner loop is written with SSE directly, which every PC that runs the game has.
#pragma runtime_checks("", off)
#pragma optimize("gt", on)

#include <xmmintrin.h>
#include <immintrin.h>
#include <intrin.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace BotNet
{
namespace
{
	constexpr uint32_t kMagic = 0x4E4E4242;   // "BBNN"
	constexpr int kSelfDim = 48, kOppDim = 48, kHelperDim = 16, kDirDim = 8, kPlanDim = 16;
	// Version 4: objects whose action goes through the helper embedding (own 0, own 1, opponent's
	// 0, opponent's 1) and numbers per object slot (replayai_train.py obj_features).
	constexpr int kObjEmbeds = 4, kObjPerSlot = 9;
	int ObjNumbers(const Model& m) { return m.hasObjects ? kObjPerSlot * m.objSlots * 2 : 0; }
	// Version 6: BotData::FrameVictim as 10 fixed-scale numbers a side (replayai_train.py victim_features),
	// then its values 8-18 of each side scaled by their range (Model::victimOffset / victimScale).
	constexpr int kVictimFixed = 20, kVictimNumbers = kVictimFixed + Model::kVictimRanged;
	int VictimNumbers(const Model& m) { return m.hasVictim ? kVictimNumbers : 0; }
	constexpr int kComboNumbers = 6;   // model version 5: replayai_train.py combo_features
	int InputSize(const Model& m) { return kSelfDim + kOppDim + kHelperDim * (1 + (m.hasObjects ? kObjEmbeds : 0)) + kDirDim + m.numeric; }

	bool ReadFloats(FILE* f, std::vector<float>& out, size_t count)
	{
		out.resize(count);
		return fread(out.data(), sizeof(float), count, f) == count;
	}

	inline float Sigmoid(float x) { return 1.0f / (1.0f + expf(-x)); }
	inline float Clip(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
	// numpy's // 100 (rounds toward minus infinity), as replayai_train.py divides positions
	inline int FloorDiv100(int v) { return v >= 0 ? v / 100 : -((-v + 99) / 100); }

	// The same with 8 floats at a time and fused multiply-add (AVX2 + FMA): about twice the SSE
	// path. Used when the CPU has both (HasAvx2Fma); the build itself stays SSE.
	void AffineAvx2(const float* w, const float* b, const float* x, int rows, int cols, float* y)
	{
		for (int r = 0; r < rows; ++r)
		{
			const float* row = w + (size_t)r * cols;
			__m256 acc0 = _mm256_setzero_ps(), acc1 = _mm256_setzero_ps();
			int c = 0;
			for (; c + 16 <= cols; c += 16)
			{
				acc0 = _mm256_fmadd_ps(_mm256_loadu_ps(row + c), _mm256_loadu_ps(x + c), acc0);
				acc1 = _mm256_fmadd_ps(_mm256_loadu_ps(row + c + 8), _mm256_loadu_ps(x + c + 8), acc1);
			}
			const __m256 acc = _mm256_add_ps(acc0, acc1);
			const __m128 half = _mm_add_ps(_mm256_castps256_ps128(acc), _mm256_extractf128_ps(acc, 1));
			float parts[4];
			_mm_storeu_ps(parts, half);
			float sum = b[r] + parts[0] + parts[1] + parts[2] + parts[3];
			for (; c < cols; ++c)
				sum += row[c] * x[c];
			y[r] = sum;
		}
	}

	bool HasAvx2Fma()
	{
		static const int has = []() {
			int info[4] = {};
			__cpuid(info, 0);
			if (info[0] < 7)
				return 0;
			__cpuid(info, 1);
			const bool fma = (info[2] & (1 << 12)) != 0, osxsave = (info[2] & (1 << 27)) != 0, avx = (info[2] & (1 << 28)) != 0;
			if (!fma || !osxsave || !avx || (_xgetbv(0) & 6) != 6)   // the OS saves the YMM registers
				return 0;
			__cpuidex(info, 7, 0);
			return (info[1] & (1 << 5)) != 0 ? 1 : 0;   // AVX2
		}();
		return has != 0;
	}

	// y = W x + b, W row-major [rows][cols]
	void Affine(const float* w, const float* b, const float* x, int rows, int cols, float* y)
	{
		if (HasAvx2Fma())
		{
			AffineAvx2(w, b, x, rows, cols, y);
			return;
		}
		for (int r = 0; r < rows; ++r)
		{
			const float* row = w + (size_t)r * cols;
			__m128 acc0 = _mm_setzero_ps(), acc1 = _mm_setzero_ps();
			int c = 0;
			for (; c + 8 <= cols; c += 8)
			{
				acc0 = _mm_add_ps(acc0, _mm_mul_ps(_mm_loadu_ps(row + c), _mm_loadu_ps(x + c)));
				acc1 = _mm_add_ps(acc1, _mm_mul_ps(_mm_loadu_ps(row + c + 4), _mm_loadu_ps(x + c + 4)));
			}
			float parts[4];
			_mm_storeu_ps(parts, _mm_add_ps(acc0, acc1));
			float sum = b[r] + parts[0] + parts[1] + parts[2] + parts[3];
			for (; c < cols; ++c)
				sum += row[c] * x[c];
			y[r] = sum;
		}
	}

	uint32_t Rand(uint32_t& rng)
	{
		rng ^= rng << 13;
		rng ^= rng >> 17;
		rng ^= rng << 5;
		return rng;
	}

	// An index drawn from softmax(logits / temperature).
	int Sample(const float* logits, int count, float temperature, uint32_t& rng)
	{
		float best = logits[0];
		for (int i = 1; i < count; ++i)
			best = (std::max)(best, logits[i]);
		float weights[32], total = 0;
		const float t = (std::max)(temperature, 0.01f);
		for (int i = 0; i < count; ++i)
		{
			weights[i] = expf((logits[i] - best) / t);
			total += weights[i];
		}
		float roll = (Rand(rng) % 1000000) / 1000000.0f * total;
		int pick = 0;
		while (pick + 1 < count && roll >= weights[pick])
			roll -= weights[pick++];
		return pick;
	}

	uint8_t MirrorDirection(uint8_t digit)
	{
		static const uint8_t mirror[10] = { 5, 3, 2, 1, 6, 5, 4, 9, 8, 7 };
		return digit <= 9 ? mirror[digit] : 5;
	}
}

int Model::ActionId(uint32_t hash) const
{
	// Few hundred entries, one lookup per side per frame.
	for (int i = 0; i < (int)actionHash.size(); ++i)
		if (actionHash[i] == hash)
			return i;
	return actions - 1;
}

bool Load(const std::wstring& botFolder, Model& m, std::string& error, const wchar_t* file)
{
	FILE* f = nullptr;
	if (_wfopen_s(&f, (botFolder + L"\\" + file).c_str(), L"rb") != 0 || !f)
	{
		error = "this bot has no trained model";
		return false;
	}
	uint32_t head[6] = {};
	bool ok = fread(head, sizeof(uint32_t), 6, f) == 6 && head[0] == kMagic && head[1] >= 1 && head[1] <= 6;
	m.hasPlan = ok && head[1] >= 2;
	m.hasMech = ok && head[1] >= 3;
	m.hasObjects = ok && head[1] >= 4;
	m.hasCombo = ok && head[1] == 5;
	m.hasVictim = ok && head[1] >= 6;
	m.objSlots = m.hasVictim ? BotData::kObjectsMax : BotData::kObjects;
	if (ok)
	{
		m.actions = (int)head[2];
		m.hidden = (int)head[3];
		m.numeric = (int)head[4];
		const uint32_t vocab = head[5];
		ok = m.actions > 1 && m.actions < 4096 && m.hidden > 0 && m.hidden <= 1024 && m.numeric > 0 && m.numeric < 512 && vocab < 4096;
		if (ok)
		{
			m.actionHash.resize(vocab);
			ok = fread(m.actionHash.data(), sizeof(uint32_t), vocab, f) == vocab;
		}
		if (ok && m.hasMech)
			ok = m.numeric > BotData::kMechColumns + ObjNumbers(m) + (m.hasCombo ? kComboNumbers : 0) + VictimNumbers(m) &&
				fread(m.mechOffset, sizeof(float), BotData::kMechColumns, f) == BotData::kMechColumns &&
				fread(m.mechScale, sizeof(float), BotData::kMechColumns, f) == BotData::kMechColumns;
		if (ok && m.hasVictim)
			ok = fread(m.victimOffset, sizeof(float), Model::kVictimRanged, f) == Model::kVictimRanged &&
				fread(m.victimScale, sizeof(float), Model::kVictimRanged, f) == Model::kVictimRanged;
	}
	const int H = m.hidden, in = InputSize(m);
	ok = ok && ReadFloats(f, m.selfEmb, (size_t)m.actions * kSelfDim) && ReadFloats(f, m.oppEmb, (size_t)m.actions * kOppDim) &&
		ReadFloats(f, m.helperEmb, (size_t)m.actions * kHelperDim) && ReadFloats(f, m.dirEmb, 9 * kDirDim) &&
		ReadFloats(f, m.inW, (size_t)H * in) && ReadFloats(f, m.inB, H);
	for (int l = 0; l < 2 && ok; ++l)
		ok = ReadFloats(f, m.wih[l], (size_t)3 * H * H) && ReadFloats(f, m.whh[l], (size_t)3 * H * H) &&
			ReadFloats(f, m.bih[l], 3 * H) && ReadFloats(f, m.bhh[l], 3 * H);
	const int P = m.hasPlan ? kPlanDim : 0;
	if (m.hasPlan)
		ok = ok && ReadFloats(f, m.planW, (size_t)m.actions * H) && ReadFloats(f, m.planB, m.actions) &&
			ReadFloats(f, m.planEmb, (size_t)m.actions * kPlanDim);
	ok = ok && ReadFloats(f, m.dirW, (size_t)9 * (H + P)) && ReadFloats(f, m.dirB, 9) &&
		ReadFloats(f, m.btnW, (size_t)16 * (H + P + 9)) && ReadFloats(f, m.btnB, 16);
	fclose(f);
	if (!ok)
		error = "the bot's model file is damaged or from another version";
	return ok;
}

void State::Reset(int hidden)
{
	for (int l = 0; l < 2; ++l)
		h[l].assign(hidden, 0.0f);
	planAction = 0xFFFFFFFF;
	plan = 0;
}

void Step(const Model& m, State& state, const Frame& fr, uint8_t* out, uint32_t& rng, float dirTemperature, float buttonTemperature,
	float planTemperature, float planComboTemperature, float inputComboScale)
{
	const int H = m.hidden;
	if ((int)state.h[0].size() != H)
		state.Reset(H);
	const BotData::SideState& s = fr.self;
	const BotData::SideState& o = fr.opp;
	const int sign = s.facingLeft ? -1 : 1;

	// The input of this frame, as the player meant it (forward = 6).
	uint8_t digit = fr.input & 0x0F;
	if (digit == 0 || digit > 9)
		digit = 5;
	if (s.facingLeft)
		digit = MirrorDirection(digit);
	const int buttons = (fr.input >> 4) & 0x0F;

	// Input vector: embeddings, then the numbers in the training script's order and scaling.
	static std::vector<float> x, a, b, gi, gh;
	const int in = InputSize(m);
	x.assign(in, 0.0f);
	float* p = x.data();
	const BotData::Helper& helper = fr.ext.opp[0];
	memcpy(p, &m.selfEmb[(size_t)m.ActionId(s.action) * kSelfDim], kSelfDim * sizeof(float)); p += kSelfDim;
	memcpy(p, &m.oppEmb[(size_t)m.ActionId(o.action) * kOppDim], kOppDim * sizeof(float)); p += kOppDim;
	memcpy(p, &m.helperEmb[(size_t)(helper.action ? m.ActionId(helper.action) : 0) * kHelperDim], kHelperDim * sizeof(float)); p += kHelperDim;
	if (m.hasObjects)
	{
		const BotData::Obj* embedded[kObjEmbeds] = { &fr.obj.self[0], &fr.obj.self[1], &fr.obj.opp[0], &fr.obj.opp[1] };
		for (const BotData::Obj* o : embedded)
		{
			memcpy(p, &m.helperEmb[(size_t)(o->action ? m.ActionId(o->action) : 0) * kHelperDim], kHelperDim * sizeof(float));
			p += kHelperDim;
		}
	}
	memcpy(p, &m.dirEmb[(size_t)(digit - 1) * kDirDim], kDirDim * sizeof(float)); p += kDirDim;
	const float num[] = {
		Clip((float)fr.selfTime, 0, 120) / 60.0f, Clip((float)fr.oppTime, 0, 120) / 60.0f,
		(float)((o.x - s.x) * sign) / 400000.0f, (float)(s.x * sign) / 800000.0f, (float)s.y / 300000.0f, (float)o.y / 300000.0f,
		s.hitstun > 0 ? 1.0f : 0.0f, (s.hitstun <= 0 && s.blockstun > 0) ? 1.0f : 0.0f,
		o.hitstun > 0 ? 1.0f : 0.0f, (o.hitstun <= 0 && o.blockstun > 0) ? 1.0f : 0.0f,
		s.y > 0 ? 1.0f : 0.0f, o.y > 0 ? 1.0f : 0.0f,
		(float)s.hp / 11000.0f, (float)o.hp / 11000.0f, (float)(s.heat / 100) / 100.0f, (float)(o.heat / 100) / 100.0f,
		(float)s.overdrive / 100000.0f, (float)o.overdrive / 100000.0f, (float)s.barrier / 10000.0f,
		Clip((float)s.blockstun, 0, 40) / 20.0f, Clip((float)o.blockstun, 0, 40) / 20.0f,
		Clip((float)s.hitstun, 0, 60) / 30.0f, Clip((float)o.hitstun, 0, 60) / 30.0f,
		helper.action ? 1.0f : 0.0f,
		helper.action ? Clip((float)((helper.x - s.x / 100) * sign), -4000, 4000) / 2000.0f : 0.0f,
		helper.action ? Clip((float)(helper.y - s.y / 100), -4000, 4000) / 2000.0f : 0.0f,
		helper.action ? (float)(helper.flags & 1) : 0.0f,
		(buttons & 1) ? 1.0f : 0.0f, (buttons & 2) ? 1.0f : 0.0f, (buttons & 4) ? 1.0f : 0.0f, (buttons & 8) ? 1.0f : 0.0f,
		// from here on only models trained with them read them (Model::numeric)
		BotData::MatchPoint(s.flags) ? 1.0f : 0.0f, BotData::MatchPoint(o.flags) ? 1.0f : 0.0f,
		BotData::AstralReady(s.flags) ? 1.0f : 0.0f,
	};
	// The model's numeric inputs: those above (as many as it was trained with), then, for a
	// version 3 model, the mechanics columns.
	const int objNumbers = ObjNumbers(m);
	const int comboNumbers = m.hasCombo ? kComboNumbers : 0;
	const int victimNumbers = VictimNumbers(m);
	const int plain = m.hasMech ? m.numeric - BotData::kMechColumns - objNumbers - comboNumbers - victimNumbers : m.numeric;
	const int count = (std::min)((int)(sizeof(num) / sizeof(num[0])), plain);
	memcpy(p, num, count * sizeof(float));
	if (m.hasMech)
		for (int c = 0; c < BotData::kMechColumns; ++c)
			p[plain + c] = ((float)fr.mech.value[c] - m.mechOffset[c]) * m.mechScale[c];
	if (m.hasObjects)
	{
		// Per object slot, own first then the opponent's (replayai_train.py obj_features).
		float* q = p + plain + BotData::kMechColumns;
		for (int side = 0; side < 2; ++side)
			for (int k = 0; k < m.objSlots; ++k)
			{
				const BotData::Obj& ob = k < BotData::kObjects ? (side == 0 ? fr.obj.self[k] : fr.obj.opp[k])
					: (side == 0 ? fr.objMore.self[k - BotData::kObjects] : fr.objMore.opp[k - BotData::kObjects]);
				if (ob.action)
				{
					q[0] = 1.0f;
					q[1] = Clip((float)((ob.x - s.x / 100) * sign), -4000, 4000) / 2000.0f;
					q[2] = Clip((float)(ob.y - s.y / 100), -4000, 4000) / 2000.0f;
					q[3] = Clip((float)((ob.x - o.x / 100) * sign), -4000, 4000) / 2000.0f;
					q[4] = Clip((float)(ob.y - o.y / 100), -4000, 4000) / 2000.0f;
					q[5] = (ob.flags & BotData::Obj_Hitbox) ? 1.0f : 0.0f;
					q[6] = (ob.flags & BotData::Obj_Hurtbox) ? 1.0f : 0.0f;
					q[7] = (float)(std::min)((int)ob.age, 300) / 300.0f;
					q[8] = ob.hp / 255.0f;
				}
				q += kObjPerSlot;
			}
	}
	if (m.hasCombo)
	{
		// replayai_train.py combo_features: the opponent's combo time, damage scaling, hits, then his own.
		float* c = p + plain + BotData::kMechColumns + objNumbers;
		const BotData::FrameComboPacked& cb = fr.combo;
		c[0] = Clip((float)cb.oppTime, 0, 600) / 300.0f;
		c[1] = Clip((float)cb.oppProration, 0, 100) / 100.0f;
		c[2] = Clip((float)cb.oppHits, 0, 40) / 20.0f;
		c[3] = Clip((float)cb.selfTime, 0, 600) / 300.0f;
		c[4] = Clip((float)cb.selfProration, 0, 100) / 100.0f;
		c[5] = Clip((float)cb.selfHits, 0, 40) / 20.0f;
	}
	if (m.hasVictim)
	{
		// replayai_train.py victim_features, then the ranged columns (VICT_MM_COLS).
		float* q = p + plain + BotData::kMechColumns + objNumbers + comboNumbers;
		const int16_t* v = fr.victim.value;
		for (int side = 0; side < 2; ++side)
		{
			const BotData::SideState& who = side == 0 ? s : o;
			const int16_t* w = v + side * BotData::kVictimPerSide;
			const float pull = w[1] > 0 ? 1.0f : 0.0f;
			q[0] = Clip((float)w[0], 0, 960) / 960.0f;
			q[1] = Clip((float)w[1], 0, 120) / 60.0f;
			q[2] = pull * Clip((float)((w[2] - FloorDiv100(who.x)) * sign), -4000, 4000) / 2000.0f;
			q[3] = pull * Clip((float)(w[3] - FloorDiv100(who.y)), -4000, 4000) / 2000.0f;
			q[4] = Clip((float)w[4], 0, 600) / 300.0f;
			q[5] = Clip((float)w[5], 0, 2000) / 1000.0f;
			q[6] = (w[6] & 1) ? 1.0f : 0.0f;
			q[7] = (w[6] & 2) ? 1.0f : 0.0f;
			q[8] = (w[6] & 4) ? 1.0f : 0.0f;
			q[9] = Clip((float)w[7], 0, 8) / 4.0f;
			q += 10;
		}
		int c = 0;
		for (int side = 0; side < 2; ++side)
			for (int k = 8; k <= 18; ++k, ++c)
				q[c] = ((float)v[side * BotData::kVictimPerSide + k] - m.victimOffset[c]) * m.victimScale[c];
	}

	// Input layer.
	a.resize(H);
	Affine(m.inW.data(), m.inB.data(), x.data(), H, in, a.data());
	for (int i = 0; i < H; ++i)
		a[i] = a[i] > 0 ? a[i] : 0;

	// Two GRU layers (PyTorch's gate order: reset, update, new).
	gi.resize(3 * H);
	gh.resize(3 * H);
	const float* layerIn = a.data();
	for (int l = 0; l < 2; ++l)
	{
		float* h = state.h[l].data();
		Affine(m.wih[l].data(), m.bih[l].data(), layerIn, 3 * H, H, gi.data());
		Affine(m.whh[l].data(), m.bhh[l].data(), h, 3 * H, H, gh.data());
		for (int i = 0; i < H; ++i)
		{
			const float r = Sigmoid(gi[i] + gh[i]);
			const float z = Sigmoid(gi[H + i] + gh[H + i]);
			const float n = tanhf(gi[2 * H + i] + r * gh[2 * H + i]);
			h[i] = (1.0f - z) * n + z * h[i];
		}
		layerIn = h;
	}
	if (!out)
		return;

	const float* top = state.h[1].data();
	const bool inCombo = o.hitstun > 0 && s.hitstun <= 0;
	if (inCombo)
	{
		dirTemperature *= inputComboScale;
		buttonTemperature *= inputComboScale;
	}
	const int P = m.hasPlan ? kPlanDim : 0;
	if (m.hasPlan)
	{
		// The plan: the move he means to start next (0 = none). Fresh noise each time the own
		// action changes; while it lasts the plan is the best of logits / temperature + noise.
		static std::vector<float> planLogits;
		planLogits.resize(m.actions);
		Affine(m.planW.data(), m.planB.data(), top, m.actions, H, planLogits.data());
		if (state.planAction != s.action || (int)state.planNoise.size() != m.actions)
		{
			state.planAction = s.action;
			state.planNoise.resize(m.actions);
			for (int i = 0; i < m.actions; ++i)
			{
				const float u = ((Rand(rng) % 1000000) + 0.5f) / 1000000.0f;
				state.planNoise[i] = -logf(-logf(u));
			}
		}
		const float t = (std::max)(inCombo ? planComboTemperature : planTemperature, 0.01f);
		float best = -1e30f;
		for (int i = 0; i < m.actions; ++i)
		{
			const float score = planLogits[i] / t + state.planNoise[i];
			if (score > best)
			{
				best = score;
				state.plan = i;
			}
		}
	}

	// The next input: a direction, then the buttons given that direction (and the plan).
	b.assign(H + P + 9, 0.0f);
	memcpy(b.data(), top, H * sizeof(float));
	if (m.hasPlan)
		memcpy(b.data() + H, &m.planEmb[(size_t)state.plan * kPlanDim], kPlanDim * sizeof(float));
	float dirLogits[9];
	Affine(m.dirW.data(), m.dirB.data(), b.data(), 9, H + P, dirLogits);
	const int dir = Sample(dirLogits, 9, dirTemperature, rng);
	b[H + P + dir] = 1.0f;
	float btnLogits[16];
	Affine(m.btnW.data(), m.btnB.data(), b.data(), 16, H + P + 9, btnLogits);
	const int btn = Sample(btnLogits, 16, buttonTemperature, rng);
	uint8_t outDigit = (uint8_t)(dir + 1);
	if (s.facingLeft)
		outDigit = MirrorDirection(outDigit);
	*out = (uint8_t)(outDigit | (btn << 4));
}
}
