#pragma once

// ---------------------------------------------------------------------------
// Metadata + stream info for "audio" files: .mp3 / .m4a / .wav.
//
// MP3: ID3v2.2/2.3/2.4 text frames with an ID3v1 fallback, APIC/PIC art.
// M4A: iTunes-style moov.udta.meta.ilst atoms, covr art.
// WAV: RIFF LIST/INFO sub-chunks.
// All text comes back as UTF-8. Derived from ~/proy/mp3player/src/tags.cpp.
// ---------------------------------------------------------------------------

#include <cstdint>
#include <string>
#include <vector>

namespace audiotags {

struct Meta {
    std::string title, artist, album, albumArtist, genre, composer;
    int  year = 0, track = 0, disc = 0;  // 0 = unknown
    bool hasArt = false;
};

struct StreamInfo {
    double duration = 0;     // seconds
    int    sampleRate = 0;   // Hz
    int    channels = 0;
    int    bitrateKbps = 0;  // average
};

bool isAudioPath(const std::string& path);   // by extension

// Text tags (cheap: never decodes audio). False only when unreadable.
bool read(const std::string& path, Meta& out);

// Duration / rate / channels / bitrate without decoding audio (MP3 walks the
// frame headers or uses the Xing/VBRI header; M4A reads the track header;
// WAV reads fmt/data chunks).
bool streamInfo(const std::string& path, StreamInfo& out);

// Raw encoded (JPEG/PNG) bytes of the embedded picture, empty if none.
std::vector<uint8_t> embeddedArt(const std::string& path);

// ID3v1 genre index → name ("" when out of range).
std::string genreName(int idx);

}  // namespace audiotags
