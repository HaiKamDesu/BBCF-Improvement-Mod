#include "AdpcmCodec.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace Adpcm
{
namespace
{
	const int kCoef[7][2] = { { 256, 0 }, { 512, -256 }, { 0, 0 }, { 192, 64 }, { 240, 0 }, { 460, -208 }, { 392, -232 } };
	const int kAdapt[16] = { 230, 230, 230, 230, 307, 409, 512, 614, 768, 614, 512, 409, 307, 230, 230, 230 };
	constexpr int kMinDelta = 16;

	int Clamp16(int v) { return v < -32768 ? -32768 : v > 32767 ? 32767 : v; }

	struct Channel
	{
		int pred = 0, delta = kMinDelta, s1 = 0, s2 = 0;
	};

	// One nibble: the error against the prediction in steps of `delta`, and the state after it.
	int EncodeSample(Channel& c, int sample)
	{
		const int predicted = (c.s1 * kCoef[c.pred][0] + c.s2 * kCoef[c.pred][1]) >> 8;
		const int err = sample - predicted;
		int nib = err >= 0 ? (err + c.delta / 2) / c.delta : -((-err + c.delta / 2) / c.delta);
		nib = (std::max)(-8, (std::min)(7, nib));
		const int recon = Clamp16(predicted + nib * c.delta);
		c.s2 = c.s1;
		c.s1 = recon;
		c.delta = (kAdapt[nib & 15] * c.delta) >> 8;
		if (c.delta < kMinDelta) c.delta = kMinDelta;
		return nib & 15;
	}

	// The squared error of coding `n` samples (from index 2) of one channel with predictor `p`;
	// it stops once the error passes `limit` (>= 0), as that predictor has already lost.
	long long TrialError(const int16_t* pcm, int channels, int ch, int n, int p, int delta0, long long limit)
	{
		Channel c;
		c.pred = p;
		c.delta = delta0;
		c.s2 = pcm[0 * channels + ch];
		c.s1 = n > 1 ? pcm[1 * channels + ch] : c.s2;
		long long e = 0;
		for (int i = 2; i < n; ++i)
		{
			const int s = pcm[(size_t)i * channels + ch];
			EncodeSample(c, s);
			const long long d = s - c.s1;
			e += d * d;
			if (limit >= 0 && e > limit) return e;
		}
		return e;
	}
}

size_t EncodedBytes(size_t frames, int channels)
{
	const int spb = SamplesPerBlock(kBlockPerChannel);
	return (frames + spb - 1) / spb * (size_t)kBlockPerChannel * channels;
}

bool Encode(const int16_t* pcm, size_t frames, int channels, std::vector<uint8_t>& out)
{
	if (!pcm || channels < 1 || channels > 2)
		return false;
	out.assign(EncodedBytes(frames, channels), 0);
	int lastBest[2] = { 0, 0 };
	const size_t blocks = out.size() / ((size_t)kBlockPerChannel * channels);
	return EncodeBlocks(pcm, frames, channels, 0, blocks, out.data(), lastBest);
}

bool EncodeBlocks(const int16_t* pcm, size_t frames, int channels, size_t firstBlock, size_t count, uint8_t* out, int lastBest[2])
{
	if (!pcm || !out || channels < 1 || channels > 2)
		return false;
	const int spb = SamplesPerBlock(kBlockPerChannel);
	const size_t blocks = (frames + spb - 1) / spb;
	const size_t blockBytes = (size_t)kBlockPerChannel * channels;
	if (firstBlock > blocks || count > blocks - firstBlock)
		return false;
	std::vector<int16_t> padded((size_t)spb * channels);
	for (size_t b = firstBlock; b < firstBlock + count; ++b)
	{
		// This block's samples (the last one padded with silence).
		const size_t first = b * spb;
		const size_t have = (std::min)((size_t)spb, frames - first);
		std::fill(padded.begin(), padded.end(), 0);
		memcpy(padded.data(), pcm + first * channels, have * channels * sizeof(int16_t));
		const int16_t* s = padded.data();

		uint8_t* blk = out + (b - firstBlock) * blockBytes;
		Channel ch[2];
		for (int c = 0; c < channels; ++c)
		{
			// The starting step from the first differences; the predictor that codes this
			// block best.
			int acc = 0;
			for (int i = 2; i < 18 && i < spb; ++i)
				acc += std::abs(s[i * channels + c] - s[(i - 1) * channels + c]);
			const int delta0 = (std::max)(kMinDelta, (std::min)(0x7FFF, acc / 16));
			// The last block's predictor goes first: it usually wins again, and every other trial
			// then stops as soon as it is worse (2026-12-28: 13 s to make a 212 s song ready in
			// a Debug build cost Kam's opponent the match's first song). Same choice as trying
			// all seven in full, ties included: the lowest index wins a tie.
			int best = lastBest[c];
			long long bestErr = TrialError(s, channels, c, spb, best, delta0, -1);
			for (int p = 0; p < 7; ++p)
			{
				if (p == lastBest[c]) continue;
				const long long e = TrialError(s, channels, c, spb, p, delta0, bestErr);
				if (e < bestErr || (e == bestErr && p < best)) { bestErr = e; best = p; }
			}
			lastBest[c] = best;
			ch[c].pred = best;
			ch[c].delta = delta0;
			ch[c].s2 = s[0 * channels + c];
			ch[c].s1 = s[1 * channels + c];
		}
		// Header: predictor indices, then the steps, then the second and first samples, each
		// as one value per channel.
		size_t o = 0;
		for (int c = 0; c < channels; ++c) blk[o++] = (uint8_t)ch[c].pred;
		auto put16 = [&](int v) { const int16_t x = (int16_t)v; memcpy(blk + o, &x, 2); o += 2; };
		for (int c = 0; c < channels; ++c) put16(ch[c].delta);
		for (int c = 0; c < channels; ++c) put16(ch[c].s1);
		for (int c = 0; c < channels; ++c) put16(ch[c].s2);
		// Nibbles, interleaved by channel, the high nibble first.
		bool high = true;
		for (int i = 2; i < spb; ++i)
			for (int c = 0; c < channels; ++c)
			{
				const int nib = EncodeSample(ch[c], s[(size_t)i * channels + c]);
				if (high) blk[o] = (uint8_t)(nib << 4);
				else blk[o++] |= (uint8_t)nib;
				high = !high;
			}
	}
	return true;
}

void Sanitize(uint8_t* data, size_t bytes, int channels)
{
	if (!data || channels < 1 || channels > 2)
		return;
	const size_t blockBytes = (size_t)kBlockPerChannel * channels;
	for (size_t b = 0; b + blockBytes <= bytes; b += blockBytes)
	{
		uint8_t* blk = data + b;
		for (int c = 0; c < channels; ++c)
		{
			if (blk[c] >= 7)
				blk[c] = 0;
			int16_t delta;
			memcpy(&delta, blk + channels + c * 2, 2);
			if (delta < kMinDelta)
			{
				delta = kMinDelta;
				memcpy(blk + channels + c * 2, &delta, 2);
			}
		}
	}
}
}
