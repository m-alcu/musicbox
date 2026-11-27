#include "images.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <unordered_map>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_ONLY_BMP
#define STBI_ONLY_GIF
#include "stb_image.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBI_WRITE_NO_STDIO
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif
#include "stb_image_write.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace fs = std::filesystem;

namespace images {

Rgba decode(const uint8_t* data, size_t size) {
    Rgba out;
    if (!data || !size || size > 0x7fffffff) return out;
    int comp = 0;
    stbi_uc* px = stbi_load_from_memory(data, (int)size, &out.w, &out.h,
                                        &comp, 4);
    if (!px) { out.w = out.h = 0; return out; }
    out.px.assign(px, px + (size_t)out.w * out.h * 4);
    stbi_image_free(px);
    return out;
}

std::vector<uint8_t> readFile(const std::string& path, size_t maxBytes) {
    std::vector<uint8_t> raw;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return raw;
    std::fseek(f, 0, SEEK_END);
    long n = std::ftell(f);
    std::rewind(f);
    if (n > 0 && (size_t)n <= maxBytes) {
        raw.resize((size_t)n);
        if (std::fread(raw.data(), 1, raw.size(), f) != raw.size()) raw.clear();
    }
    std::fclose(f);
    return raw;
}

std::vector<uint8_t> makeThumbnailJpeg(const Rgba& img, int maxSide,
                                       int quality) {
    std::vector<uint8_t> out;
    if (img.empty()) return out;
    double s = std::min(1.0, (double)maxSide / std::max(img.w, img.h));
    int tw = std::max(1, (int)(img.w * s + 0.5));
    int th = std::max(1, (int)(img.h * s + 0.5));

    // Area-average downscale onto an RGB buffer (alpha composited on black).
    std::vector<uint8_t> rgb((size_t)tw * th * 3);
    for (int y = 0; y < th; ++y) {
        int y0 = y * img.h / th, y1 = std::max(y0 + 1, (y + 1) * img.h / th);
        for (int x = 0; x < tw; ++x) {
            int x0 = x * img.w / tw, x1 = std::max(x0 + 1, (x + 1) * img.w / tw);
            uint64_t acc[3] = {0, 0, 0}, cnt = 0;
            for (int yy = y0; yy < y1; ++yy) {
                const uint8_t* p = img.px.data() + ((size_t)yy * img.w + x0) * 4;
                for (int xx = x0; xx < x1; ++xx, p += 4) {
                    acc[0] += p[0] * p[3] / 255;
                    acc[1] += p[1] * p[3] / 255;
                    acc[2] += p[2] * p[3] / 255;
                    ++cnt;
                }
            }
            uint8_t* d = rgb.data() + ((size_t)y * tw + x) * 3;
            for (int c = 0; c < 3; ++c) d[c] = (uint8_t)(acc[c] / cnt);
        }
    }
    stbi_write_jpg_to_func(
        [](void* ctx, void* data, int size) {
            auto* v = (std::vector<uint8_t>*)ctx;
            v->insert(v->end(), (uint8_t*)data, (uint8_t*)data + size);
        },
        &out, tw, th, 3, rgb.data(), quality);
    return out;
}

std::string folderArtFor(const std::string& trackPath) {
    fs::path dir = fs::path(trackPath).parent_path();
    thread_local std::unordered_map<std::string, std::string> cache;
    auto it = cache.find(dir.string());
    if (it != cache.end()) return it->second;

    static const char* kNames[] = {"cover", "folder", "front",
                                   "albumart", "album", "art"};
    std::string best, lone;
    int bestScore = 0, images = 0;
    std::error_code ec;
    for (fs::directory_iterator d(dir, ec), end; !ec && d != end; d.increment(ec)) {
        if (!d->is_regular_file(ec)) continue;
        std::string ext = d->path().extension().string();
        std::string stem = d->path().stem().string();
        for (char& c : ext) c = (char)std::tolower((unsigned char)c);
        for (char& c : stem) c = (char)std::tolower((unsigned char)c);
        if (ext != ".png" && ext != ".jpg" && ext != ".jpeg" && ext != ".bmp")
            continue;
        ++images;
        lone = d->path().string();
        for (int i = 0; i < 6; ++i)
            if (stem == kNames[i] && 6 - i > bestScore) {
                bestScore = 6 - i;
                best = d->path().string();
            }
    }
    std::string art = !best.empty() ? best : images == 1 ? lone : "";
    cache[dir.string()] = art;
    return art;
}

uint64_t hash64(const uint8_t* data, size_t size) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < size; ++i) {
        h ^= data[i];
        h *= 1099511628211ull;
    }
    return h;
}

}  // namespace images
