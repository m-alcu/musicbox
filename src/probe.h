#pragma once

// Reads everything the catalog stores about one file without playing it:
// tags + stream info for audio files, libopenmpt metadata (or the raw module
// header when libopenmpt is missing) for tracker modules, and the cover
// image bytes (embedded picture, else folder art).

#include <string>
#include <vector>

#include "catalog.h"

namespace probe {

enum class Kind { None, Audio, Module };

Kind kindOf(const std::string& path);   // by extension ("mod.foo" too)

struct Result {
    Track                track;      // id/stats left 0
    std::vector<uint8_t> art;        // encoded image bytes, empty if none
    std::string          artSource;  // folder image path ("" = embedded/none)
};

bool probe(const std::string& path, Result& out, std::string& err);

}  // namespace probe
