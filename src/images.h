#pragma once

// Image helpers: decode (stb_image), cover thumbnails (stb_image_write JPEG),
// folder-art lookup next to a track.

#include <cstdint>
#include <string>
#include <vector>

namespace images {

struct Rgba {
    int w = 0, h = 0;
    std::vector<uint8_t> px;  // w*h*4, straight RGBA
    bool empty() const { return px.empty(); }
};

Rgba decode(const uint8_t* data, size_t size);  // JPEG/PNG/BMP/GIF
std::vector<uint8_t> readFile(const std::string& path, size_t maxBytes);

// Downscale (area average) so the longer side is at most `maxSide`, then
// encode as a JPEG. Empty on failure.
std::vector<uint8_t> makeThumbnailJpeg(const Rgba& img, int maxSide,
                                       int quality = 88);

// cover/folder/front/albumart/album/art.(png|jpg|jpeg|bmp) in the track's
// folder, any case — or the folder's only image file. "" when none.
// Results are cached per directory (thread-local).
std::string folderArtFor(const std::string& trackPath);

// 64-bit FNV-1a, used to deduplicate cover images.
uint64_t hash64(const uint8_t* data, size_t size);

}  // namespace images
