#include "probe.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>

#include <sys/stat.h>

#include "audiotags.h"
#include "images.h"
#include "openmpt.h"
#include "pocketmod.h"

namespace fs = std::filesystem;

namespace probe {
namespace {

std::string lower(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

std::string upper(std::string s) {
    for (char& c : s) c = (char)std::toupper((unsigned char)c);
    return s;
}

const char* const kModuleExts[] = {
    "mod", "xm", "s3m", "it", "mptm", "669", "mtm", "med", "okt", "stm",
    "ult", "far", "amf", "dsm", "dbm", "mt2", "psm", "ptm", "gdm", "imf",
    "j2b", "mdl", "ams", "dmf", "digi", "plm", "mo3", "umx",
};

// Module format from the file name: "song.xm" → "XM", Amiga-style
// "mod.song" → "MOD".
std::string moduleExt(const fs::path& p) {
    std::string ext = lower(p.extension().string());
    if (!ext.empty()) ext.erase(0, 1);
    for (const char* e : kModuleExts)
        if (ext == e) return ext;
    std::string name = lower(p.filename().string());
    size_t dot = name.find('.');
    if (dot != std::string::npos && dot > 0) {
        std::string prefix = name.substr(0, dot);
        for (const char* e : kModuleExts)
            if (prefix == e) return prefix;
    }
    return "";
}

// Latin-1-ish tracker text → UTF-8, padding trimmed, control bytes → space.
std::string modText(const uint8_t* p, size_t n) {
    while (n && (p[n - 1] == 0 || p[n - 1] == ' ')) --n;
    std::string out;
    for (size_t i = 0; i < n; ++i) {
        uint8_t c = p[i];
        if (c == 0) break;
        if (c < 0x20) c = ' ';
        if (c < 0x80) {
            out += (char)c;
        } else {
            out += (char)(0xC0 | (c >> 6));
            out += (char)(0x80 | (c & 0x3F));
        }
    }
    return out;
}

std::string trim(std::string s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    size_t b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

// Make sure the text is valid UTF-8 (libopenmpt returns UTF-8, but module
// strings decoded by hand might not be); invalid bytes become '?'.
std::string cleanUtf8(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        unsigned char c = (unsigned char)s[i];
        int len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3
                : (c >> 3) == 30 ? 4 : 0;
        bool ok = len > 0 && i + len <= s.size();
        for (int k = 1; ok && k < len; ++k)
            ok = ((unsigned char)s[i + k] >> 6) == 2;
        if (!ok) { out += '?'; ++i; continue; }
        if (len == 1 && c < 0x20 && c != '\n' && c != '\t') out += ' ';
        else out.append(s, i, len);
        i += len;
    }
    return out;
}

const char* defaultTracker(const std::string& fmt) {
    if (fmt == "MOD") return "ProTracker";
    if (fmt == "XM")  return "FastTracker 2";
    if (fmt == "S3M") return "Scream Tracker 3";
    if (fmt == "IT")  return "Impulse Tracker";
    if (fmt == "MPTM") return "OpenMPT";
    if (fmt == "MTM") return "MultiTracker";
    if (fmt == "669") return "Composer 669";
    if (fmt == "MED") return "OctaMED";
    if (fmt == "OKT") return "Oktalyzer";
    return "";
}

int modMagicChannels(const uint8_t m[4]) {
    if (!std::memcmp(m, "M.K.", 4) || !std::memcmp(m, "M!K!", 4) ||
        !std::memcmp(m, "FLT4", 4) || !std::memcmp(m, "4CHN", 4))
        return 4;
    if (!std::memcmp(m, "FLT8", 4)) return 8;
    if (m[0] >= '1' && m[0] <= '9' && !std::memcmp(m + 1, "CHN", 3))
        return m[0] - '0';
    if (m[0] >= '1' && m[0] <= '9' && m[1] >= '0' && m[1] <= '9' &&
        !std::memcmp(m + 2, "CH", 2))
        return (m[0] - '0') * 10 + (m[1] - '0');
    return 0;
}

// Without libopenmpt: song name + channel count from the raw header, sample
// names for ProTracker MODs, and the length by rendering with pocketmod.
void moduleFromHeader(const std::vector<uint8_t>& f, Track& t) {
    const uint8_t* h = f.data();
    size_t n = f.size();
    if (n >= 30 && !std::memcmp(h, "IMPM", 4)) {
        t.format = "IT";
        t.title = modText(h + 4, 26);
    } else if (n >= 80 && !std::memcmp(h, "Extended Module: ", 17)) {
        t.format = "XM";
        t.title = modText(h + 17, 20);
        t.modChannels = h[68] | (h[69] << 8);
        t.tracker = trim(modText(h + 38, 20));
    } else if (n >= 96 && !std::memcmp(h + 44, "SCRM", 4)) {
        t.format = "S3M";
        t.title = modText(h, 28);
        int ch = 0;
        for (int i = 0; i < 32; ++i) ch += h[64 + i] < 128;
        t.modChannels = ch;
    } else if (n >= 1084) {
        t.format = "MOD";
        t.title = modText(h, 20);
        t.modChannels = modMagicChannels(h + 1080);
        t.modSamples = 31;
        std::string names;
        for (int i = 0; i < 31; ++i) {
            if (i) names += '\n';
            names += modText(h + 20 + i * 30, 22);
        }
        t.sampleNames = names;
        t.formatLong = "ProTracker MOD (" + modText(h + 1080, 4) + ")";
    }
    if (t.format == "MOD") {
        pocketmod_context ctx;
        if (pocketmod_init(&ctx, f.data(), (int)f.size(), 11025)) {
            const int rate = 11025;
            size_t frames = 0;
            float buf[4096];
            while (pocketmod_loop_count(&ctx) == 0 &&
                   frames < (size_t)rate * 60 * 30) {
                int bytes = pocketmod_render(&ctx, buf, sizeof buf);
                if (bytes <= 0) break;
                frames += bytes / (2 * sizeof(float));
            }
            t.duration = (double)frames / rate;
        }
    }
}

bool probeModule(const std::string& path, const std::string& ext, Track& t,
                 std::string& err) {
    std::vector<uint8_t> file = images::readFile(path, 256u * 1024 * 1024);
    if (file.empty()) { err = "cannot read file"; return false; }
    t.kind = "module";
    t.format = upper(ext);

    const openmpt::Api& mpt = openmpt::api();
    if (mpt.ok) {
        void* mod = mpt.create(file.data(), file.size(), nullptr, nullptr,
                               nullptr, nullptr, nullptr, nullptr, nullptr);
        if (!mod) { err = "libopenmpt cannot open this module"; return false; }
        if (mpt.durationSeconds) t.duration = mpt.durationSeconds(mod);
        if (mpt.okInfo) {
            auto meta = [&](const char* k) {
                return cleanUtf8(trim(openmpt::take(mpt.metadata(mod, k))));
            };
            std::string type = upper(meta("type"));
            if (!type.empty()) t.format = type;
            t.formatLong = meta("type_long");
            t.tracker = meta("tracker");
            t.title = meta("title");
            t.artist = meta("artist");
            t.message = meta("message");
            std::string date = meta("date");
            if (date.size() >= 4 && std::isdigit((unsigned char)date[0]))
                t.year = std::atoi(date.substr(0, 4).c_str());
            t.modChannels = mpt.numChannels(mod);
            t.modPatterns = mpt.numPatterns(mod);
            t.modOrders = mpt.numOrders(mod);
            t.modInstruments = mpt.numInstruments(mod);
            t.modSamples = mpt.numSamples(mod);
            t.modSubsongs = mpt.numSubsongs ? mpt.numSubsongs(mod) : 1;
            // instrument names for XM/IT, otherwise sample names — where the
            // scene greetings and credits usually live
            std::string names;
            int ni = t.modInstruments;
            int count = ni > 0 ? ni : t.modSamples;
            for (int i = 0; i < count; ++i) {
                if (i) names += '\n';
                names += cleanUtf8(trim(openmpt::take(
                    ni > 0 ? mpt.instrumentName(mod, i)
                           : mpt.sampleName(mod, i))));
            }
            t.sampleNames = names;
        }
        mpt.destroy(mod);
    } else {
        moduleFromHeader(file, t);
        if (t.format.empty()) t.format = upper(ext);
        if (t.format != "MOD") t.tracker.clear();
    }
    if (t.tracker.empty()) t.tracker = defaultTracker(t.format);
    if (t.sampleNames.find_first_not_of("\n ") == std::string::npos)
        t.sampleNames.clear();
    return true;
}

bool probeAudio(const std::string& path, Track& t, std::vector<uint8_t>& art,
                std::string& err) {
    audiotags::Meta m;
    if (!audiotags::read(path, m)) { err = "cannot read file"; return false; }
    audiotags::StreamInfo si;
    if (!audiotags::streamInfo(path, si)) {
        err = "no audio stream found";
        return false;
    }
    t.kind = "audio";
    t.format = upper(fs::path(path).extension().string().substr(1));
    t.title = m.title;
    t.artist = m.artist;
    t.album = m.album;
    t.albumArtist = m.albumArtist;
    t.genre = m.genre;
    t.composer = m.composer;
    t.year = m.year;
    t.trackNo = m.track;
    t.discNo = m.disc;
    t.duration = si.duration;
    t.sampleRate = si.sampleRate;
    t.channels = si.channels;
    t.bitrate = si.bitrateKbps;
    if (m.hasArt) art = audiotags::embeddedArt(path);
    return true;
}

}  // namespace

Kind kindOf(const std::string& path) {
    fs::path p(path);
    std::string ext = lower(p.extension().string());
    if (ext == ".mp3" || ext == ".m4a" || ext == ".wav") return Kind::Audio;
    return moduleExt(p).empty() ? Kind::None : Kind::Module;
}

bool probe(const std::string& path, Result& out, std::string& err) {
    out = Result{};
    Track& t = out.track;
    fs::path p = fs::absolute(path).lexically_normal();
    t.path = p.string();
    t.folder = p.parent_path().string();

    struct stat st;
    if (stat(t.path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
        err = "cannot stat file";
        return false;
    }
    t.fileSize = (int64_t)st.st_size;
    t.fileMtime = (int64_t)st.st_mtime;

    Kind k = kindOf(t.path);
    bool ok = k == Kind::Audio  ? probeAudio(t.path, t, out.art, err)
            : k == Kind::Module ? probeModule(t.path, moduleExt(p), t, err)
                                : (err = "unsupported file type", false);
    if (!ok) return false;

    if (t.title.empty()) t.title = p.stem().string();
    // Modules carry no album: the folder (an artist dir, a music disk, a
    // compo pack...) is the natural grouping.
    if (t.isModule() && t.album.empty())
        t.album = p.parent_path().filename().string();

    if (out.art.empty()) {
        out.artSource = images::folderArtFor(t.path);
        if (!out.artSource.empty())
            out.art = images::readFile(out.artSource, 32u * 1024 * 1024);
    }
    return true;
}

}  // namespace probe
