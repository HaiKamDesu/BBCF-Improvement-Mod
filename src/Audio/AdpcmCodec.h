#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

// MS-ADPCM (WAVE_FORMAT_ADPCM, the 7 standard coefficients), the one compressed format the
// game's XACT plays from a wave bank without a codec of anyone else's in between. Music
// sharing sends songs in it (Audio/MusicShare.h): 4 bits a sample, so a song is a quarter of
// its PCM size, and a received song is never "decoded" by the mod at all - the receiver
// checks every block header (Sanitize) and hands the bytes to XACT, whose ADPCM decoder is
// plain arithmetic over them. There is no container, no length field and no table index
// left for a crafted file to lie about.
namespace Adpcm
{
	// Bytes of one block per channel (the wave bank's mini format can describe at most 277).
	constexpr int kBlockPerChannel = 256;
	// Samples one block holds per channel.
	constexpr int SamplesPerBlock(int blockPerChannel) { return 2 * blockPerChannel - 12; }

	// Encodes interleaved s16 PCM (`frames` frames of `channels` channels, 1 or 2) into
	// whole blocks of kBlockPerChannel * channels bytes; the last block is padded with silence.
	bool Encode(const int16_t* pcm, size_t frames, int channels, std::vector<uint8_t>& out);
	// The bytes Encode makes of `frames` frames.
	size_t EncodedBytes(size_t frames, int channels);
	// Blocks [firstBlock, firstBlock + count) of what Encode makes, into `out` (count blocks).
	// Blocks are independent: encoding in pieces, in order, with the same `lastBest` (two ints,
	// zero before the first block) gives Encode's bytes exactly (a song made ready while it is
	// being sent, 2026-12-28).
	bool EncodeBlocks(const int16_t* pcm, size_t frames, int channels, size_t firstBlock, size_t count, uint8_t* out, int lastBest[2]);

	// Makes every block header valid: a predictor index outside the 7 coefficients becomes 0
	// and a step (delta) under the minimum becomes the minimum. After this any byte string of
	// whole blocks is a well-formed ADPCM stream (the nibbles themselves are all valid).
	void Sanitize(uint8_t* data, size_t bytes, int channels);
}
