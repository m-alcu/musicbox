#pragma once

// ---------------------------------------------------------------------------
// The system libopenmpt, loaded with dlopen — a runtime, not build,
// dependency. Mirrors the stable C ABI of libopenmpt.h / libopenmpt_ext.h so
// no dev headers are needed. Used both by the importer (metadata, duration)
// and by playback (rendering, pattern data). Taken from ~/proy/modplayer.
// ---------------------------------------------------------------------------

#include <cstddef>
#include <cstdint>
#include <string>

namespace openmpt {

struct Api {
    void*  (*create)(const void* data, size_t size, void* logfn, void* loguser,
                     void* errfn, void* erruser, int* error,
                     const char** errmsg, const void* ctls);
    void   (*destroy)(void* mod);
    int    (*setRepeat)(void* mod, int32_t count);
    size_t (*readF32)(void* mod, int32_t rate, size_t frames, float* out);
    double (*durationSeconds)(void* mod);

    // introspection (optional)
    int32_t (*numChannels)(void* mod);
    int32_t (*numOrders)(void* mod);
    int32_t (*orderPattern)(void* mod, int32_t order);
    int32_t (*patternRows)(void* mod, int32_t pattern);
    int32_t (*numPatterns)(void* mod);
    int32_t (*numInstruments)(void* mod);
    int32_t (*numSamples)(void* mod);
    int32_t (*numSubsongs)(void* mod);
    const char* (*instrumentName)(void* mod, int32_t i);
    const char* (*sampleName)(void* mod, int32_t i);
    const char* (*metadata)(void* mod, const char* key);
    const char* (*formatCell)(void* mod, int32_t pattern, int32_t row,
                              int32_t channel, size_t width, int pad);
    void    (*freeString)(const char* s);
    int32_t (*curOrder)(void* mod);
    int32_t (*curRow)(void* mod);
    int32_t (*curSpeed)(void* mod);
    int32_t (*curTempo)(void* mod);

    bool ok = false;      // core rendering symbols found
    bool okInfo = false;  // pattern introspection symbols found
};

const Api& api();  // loads on first use; check .ok

// Copy and free a string returned by libopenmpt (nullptr → "").
std::string take(const char* s);

}  // namespace openmpt
