#pragma once

// ---------------------------------------------------------------------------
// Playback engine for both kinds of track. A file is decoded whole to 16-bit
// PCM on a worker thread — dr_mp3 for .mp3, minimp4 + the system libfaad2 for
// .m4a, SDL_LoadWAV for .wav, libopenmpt (else pocketmod, MOD only) for
// tracker modules — then drip-fed into an SDL_AudioStream. Holding the whole
// PCM keeps position tracking and seeking trivial. (Merges the engines of
// ~/proy/mp3player and ~/proy/modplayer.)
//
// Without an audio device every call is a safe no-op.
// ---------------------------------------------------------------------------

#include <cstdint>
#include <string>
#include <vector>

namespace playback {

bool init();
void shutdown();
bool ready();               // an output device is open

// Start decoding `path` in the background; it starts playing as soon as it
// is ready (see update()). `token` identifies the request (the track id).
void load(const std::string& path, int64_t token);
int64_t loadingToken();     // request being decoded, 0 when none
int64_t currentToken();     // track currently loaded, 0 when none
// A failed load: returns true once per failure with its token and reason.
bool takeError(int64_t& token, std::string& err);

void   stop();
void   setPaused(bool p);
bool   paused();
bool   active();            // a track is loaded (playing or paused)
bool   finished();          // loaded track drained to the end

double position();          // seconds
double duration();
void   seekTo(double secs);

void  setVolume(float v);   // 0..1
float volume();

int channels();
int sampleRate();

// Up to `n` mono samples starting at the playhead (visualizers).
int visSamples(float* out, int n);

// ---------------------------------------------------------- tracker data
// Present for modules decoded via libopenmpt (zero/empty otherwise).
struct TrackerState {
    int order, pattern, row, numRows, speed, tempo;
};
int  trackerChannels();
bool trackerState(TrackerState& out);
int  trackerPatternRows(int pattern);
// "C-5 01 v64 A0F"-style cell, `width` chars. "" when out of range.
std::string trackerCell(int pattern, int row, int channel, int width = 14);
const std::vector<std::string>& trackerInstruments();

// Per-frame housekeeping: finishes background loads and keeps the audio
// stream fed. Call every frame.
void update();

}  // namespace playback
