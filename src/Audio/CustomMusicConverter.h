#pragma once
#include "AudioDecode.h"
#include <string>
#include <vector>
#include <functional>

// Information about a discovered custom track (after conversion).
struct CustomTrackInfo {
    int id;                   // Assigned track ID (10000+)
    std::string displayName;  // Human-readable name (from the source filename)
    std::string pacFilename;  // e.g. "c10000_my_song" (no .pac extension). NOT the cue
                              // name: custom banks keep the native 000_btl_rg cue.
    std::string pacPath;      // Full relative path e.g. "data/Sound/BGM/c10000_my_song.pac"
    std::string sourceName;   // the file it came from, which is how its volume is keyed
    float tagGainDb = 0.0f;   // the file's own ReplayGain, already applied
    bool  hasTagGain = false; // whether it had one at all
};

// Scan data/Sound/BGM/custom/ for audio files in any supported format (see
// AudioDecode::SupportedExtensions), convert any new ones to
// XACT 2.x-compatible .pac files, and return metadata for all discovered
// custom tracks. Safe to call multiple times (idempotent): an up-to-date
// cached .pac is reused; only new/modified MP3s are transcoded.
//
// The conversion pipeline (all geometry reverse-engineered from the game's own
// 186 BGM .pac files and the behavior of xactengine2_10.dll):
//   1. Enumerate *.mp3 in data/Sound/BGM/custom/
//   2. Decode MP3 -> PCM (44100 Hz, stereo, 16-bit) via Media Foundation
//   3. Encode PCM -> WMA Standard (wmav2) CBR ~96 kbps via the WMA encoder MFT,
//      which emits fixed 4459-byte packets (the exact packet geometry of the
//      native 44.1 kHz BBCF tracks, blockAlign index 6)
//   4. Build the XACT wave bank ("WBND"): BankData + EntryMetaData + SeekTables
//      + wave data, byte-for-byte the native layout
//   5. Build the XACT sound bank ("SDBK") from the native template (the engine
//      validates magic/version/size only), reusing the native "000_btl_rg" cue
//   6. Package both into an FPAC container (.pac), matching native FPAC layout
//
// Returns the list of custom tracks (both freshly converted and cached). On any
// failure the affected track is skipped (logged) and the rest still convert, so
// a bad MP3 can never block the mod from loading.
// Convert a single MP3 into a game-native .pac whose wave bank, sound bank, cue name and
// FPAC sub-file names all carry `cueName`.
//
// The cue name is what makes a .pac usable as a REPLACEMENT for a shipped track: the game
// asks its sound bank for a cue by name, and a native .pac's cue is always its own base
// filename. So standing in for `008_btl_bn.pac` means passing cueName "008_btl_bn".
// Names up to 63 chars are supported (the bank's name fields are 64 bytes); the longest
// native name is 23.
//
// Returns false and fills `errorOut` (if given) on failure, leaving any existing file at
// `outPacPath` untouched.
bool ConvertAudioToPac(const std::string& srcPath,
                       float gainDb,
                       const std::string& outPacPath,
                       const std::string& cueName,
                       std::string* errorOut = nullptr);

// Convert a user audio file into a drop-in replacement for a shipped track.
//
// Unlike ConvertAudioToPac this does not generate a sound bank - it reuses the original
// track's own, byte for byte, and swaps only the wave data. That preserves the cue name
// AND the per-track authoring values baked into it, so the replacement behaves exactly
// like the track it stands in for. Prefer this whenever an original exists.
//
// `originalPacPath` is the shipped .pac (e.g. "data/Sound/BGM/008_btl_bn.pac");
// `outPacPath` should keep that same base filename in a mod-owned folder, since the
// game resolves a cue by the file's base name.
// `gainDb` is the user's OFFSET, not the final volume: if the file carries a ReplayGain
// tag, that is applied first and this is added on top. `headroomOut`, when given,
// receives the source's peak level in dBFS - how much gain it can take before the limiter
// has to do anything - and `tagGainOut` the tag's own value, or 0 when there is none.
bool ConvertAudioToReplacementPac(const std::string& srcPath,
                                  float gainDb,
                                  const std::string& originalPacPath,
                                  const std::string& outPacPath,
                                  std::string* errorOut = nullptr,
                                  float* headroomOut = nullptr,
                                  float* tagGainOut = nullptr);

// Build a replacement out of another .pac instead of a user audio file: the source's audio
// is transplanted whole, rather than decoded and re-encoded.
//
// This is how one shipped track stands in for another (Rebellion II playing Rebellion I),
// and how a .pac from a music mod is accepted directly. The wave bank is taken from
// `sourcePacPath` byte for byte and only its szBankName is rewritten, while the sound bank
// still comes from `originalPacPath` verbatim - so the cue name and the target's authoring
// values are preserved exactly as in ConvertAudioToReplacementPac, and the audio is
// bit-identical to the source rather than surviving a WMA -> PCM -> WMA round trip.
//
// It follows that gain cannot be applied here: there is no PCM stage to scale. Callers that
// need a volume offset have to go through the decode path instead.
bool BuildReplacementPacFromPac(const std::string& sourcePacPath,
                                const std::string& originalPacPath,
                                const std::string& outPacPath,
                                std::string* errorOut = nullptr);

// The error every conversion reports when it ran out of memory. Conversions never throw:
// they run one at a time, and a failure of any kind comes back as false plus a message.
// This one is worth trying again later, once memory has been freed.
extern const char* const kConvertOutOfMemory;

using CustomMusicProgressCallback = std::function<void(int, int, const std::string&)>;
// The user's volume OFFSET for one custom track, in dB, by file name. Any ReplayGain tag
// in the file is applied first and this is added to it. Returns 0 for an untouched track.
using CustomMusicGainLookup = std::function<float(const std::string&)>;

// `extraPaths`: songs that live elsewhere (full UTF-8 paths; the Jukebox's songs kept where
// the user has them, 2026-12-14). They convert like the folder's, keyed by their full path
// (CustomTrackInfo::sourceName), and are never deleted by the mod.
std::vector<CustomTrackInfo> ConvertCustomMusicOnStartup(
    const CustomMusicProgressCallback& progress = CustomMusicProgressCallback(),
    const CustomMusicGainLookup& gainLookup = CustomMusicGainLookup(),
    const std::vector<std::string>& extraPaths = std::vector<std::string>());

// The wave-bank format conversions write now is WMA (the setting, or Auto with an encoder).
bool ConverterWritesWma();
// The format tag of a converted .pac's song (its wave bank's first entry): 0 PCM, 1 XMA, 2 ADPCM,
// 3 WMA; -1 when it cannot be read.
int PacWaveFormatTag(const std::string& pacPath);

// Writes a playable .pac of MS-ADPCM audio (Audio/AdpcmCodec.h; whole blocks of
// Adpcm::kBlockPerChannel * channels bytes) for music sharing. Built like a custom song (the
// 000_btl_rg sound bank and cue, so MusicManager plays it in a match) with its wave bank
// named `waveBankName`. Everything in the file but the audio bytes is the mod's own.
bool WriteAdpcmPac(const std::string& outPacPath, const std::string& waveBankName,
    const std::vector<unsigned char>& adpcm, unsigned int rate, unsigned int channels,
    unsigned long long durationSamples, std::string* errorOut);
// The same, under the sound bank of the shipped track at `originalPacPath` (its cue name and
// authoring values kept byte for byte): plays wherever the game plays that track. The audio is
// the file's tail (its last adpcm.size() bytes).
bool WriteAdpcmReplacementPac(const std::string& originalPacPath, const std::string& outPacPath,
    const std::vector<unsigned char>& adpcm, unsigned int rate, unsigned int channels,
    unsigned long long durationSamples, std::string* errorOut);

// ---- How much of a volume goes into the file (2026-12-20) ----------------------------------
// A boost baked into a song already mastered near full scale is mostly held down by the
// limiter (AudioDecode::ApplyGainDb) instead of getting louder, so it sounds quieter than the
// live preview, which turns the game's music up. A conversion now bakes only what fits under
// the limiter's ceiling untouched, and the rest is played: the Jukebox turns the game's music
// up by it while that song plays (JukeboxLibrary, JukeboxPlayer::SetMusicOffsetDb).
//
// `roomDb` is how much of the user's gain a source takes before the limiter would touch it:
// -(its peak) - 0.2 dB (the ceiling) - its ReplayGain tag. A cut is always baked whole.
float BakeRoomDb(float peakDb, float tagGainDb);
float BakedGainDb(float requestedDb, float roomDb);
// The room each source file was measured at, kept beside the mod's settings
// (BBCF_IM/music_headroom.ini) so a song converted in an earlier session is known too; an
// entry is dropped when its file changed size or time. Thread-safe (converters run on workers).
void RememberBakeRoom(const std::string& sourcePath, float roomDb);
bool FindBakeRoom(const std::string& sourcePath, float& roomDb);
// Without waiting (for a scan on the game thread): `known` false when the answer is not at hand
// (the file not read yet, the entry not checked against its source this session, or another
// thread holding the table); SettleBakeRoom (on a worker) makes it so.
bool FindBakeRoomNoWait(const std::string& sourcePath, float& roomDb, bool& known);
void SettleBakeRoom(const std::string& sourcePath);
