#include "audiotags.h"

#include <cstdio>
#include <cstring>

#include "minimp4.h"  // declarations only; implementation lives in playback.cpp

namespace audiotags {
namespace {

// ---------------------------------------------------------------- utilities

uint32_t be32(const uint8_t* p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
           (uint32_t)p[2] << 8  | (uint32_t)p[3];
}
uint32_t be24(const uint8_t* p) {
    return (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | (uint32_t)p[2];
}
uint32_t le32(const uint8_t* p) {
    return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 |
           (uint32_t)p[1] << 8  | (uint32_t)p[0];
}
uint16_t le16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }
// ID3 "syncsafe" integers keep the top bit of every byte clear.
uint32_t syncsafe32(const uint8_t* p) {
    return (uint32_t)(p[0] & 0x7f) << 21 | (uint32_t)(p[1] & 0x7f) << 14 |
           (uint32_t)(p[2] & 0x7f) << 7  | (uint32_t)(p[3] & 0x7f);
}

void appendUtf8(std::string& s, uint32_t cp) {
    if (cp < 0x80) {
        s += (char)cp;
    } else if (cp < 0x800) {
        s += (char)(0xC0 | (cp >> 6));
        s += (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        s += (char)(0xE0 | (cp >> 12));
        s += (char)(0x80 | ((cp >> 6) & 0x3F));
        s += (char)(0x80 | (cp & 0x3F));
    } else {
        s += (char)(0xF0 | (cp >> 18));
        s += (char)(0x80 | ((cp >> 12) & 0x3F));
        s += (char)(0x80 | ((cp >> 6) & 0x3F));
        s += (char)(0x80 | (cp & 0x3F));
    }
}

std::string latin1ToUtf8(const uint8_t* p, size_t n) {
    std::string s;
    for (size_t i = 0; i < n && p[i]; ++i) appendUtf8(s, p[i]);
    return s;
}

std::string utf16ToUtf8(const uint8_t* p, size_t n, bool bigEndian) {
    std::string s;
    for (size_t i = 0; i + 1 < n; i += 2) {
        uint32_t u = bigEndian ? (uint32_t)(p[i] << 8 | p[i + 1])
                               : (uint32_t)(p[i + 1] << 8 | p[i]);
        if (!u) break;
        if (u >= 0xD800 && u <= 0xDBFF && i + 3 < n) {  // surrogate pair
            uint32_t lo = bigEndian ? (uint32_t)(p[i + 2] << 8 | p[i + 3])
                                    : (uint32_t)(p[i + 3] << 8 | p[i + 2]);
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                i += 2;
            }
        }
        appendUtf8(s, u);
    }
    return s;
}

// Decode an ID3 text payload: first byte selects the encoding.
// 0 = ISO-8859-1, 1 = UTF-16 with BOM, 2 = UTF-16BE, 3 = UTF-8.
std::string id3Text(const uint8_t* p, size_t n) {
    if (n < 2) return "";
    uint8_t enc = p[0];
    ++p; --n;
    switch (enc) {
        case 0: return latin1ToUtf8(p, n);
        case 1:
            if (n >= 2 && p[0] == 0xFF && p[1] == 0xFE)
                return utf16ToUtf8(p + 2, n - 2, false);
            if (n >= 2 && p[0] == 0xFE && p[1] == 0xFF)
                return utf16ToUtf8(p + 2, n - 2, true);
            return utf16ToUtf8(p, n, false);
        case 2: return utf16ToUtf8(p, n, true);
        default: {
            std::string s((const char*)p, n);
            if (size_t z = s.find('\0'); z != std::string::npos) s.resize(z);
            return s;
        }
    }
}

std::string trimmed(std::string s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    size_t b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

int leadingInt(const std::string& s) {
    int v = 0; bool any = false;
    for (char c : s) {
        if (c < '0' || c > '9') break;
        v = v * 10 + (c - '0');
        any = true;
        if (v > 100000) break;
    }
    return any ? v : 0;
}

std::vector<uint8_t> readFilePrefix(FILE* f, size_t n) {
    std::vector<uint8_t> buf(n);
    size_t got = std::fread(buf.data(), 1, n, f);
    buf.resize(got);
    return buf;
}

bool hasSuffix(const std::string& s, const char* suf) {
    size_t n = std::strlen(suf);
    if (s.size() < n) return false;
    for (size_t i = 0; i < n; ++i) {
        char a = s[s.size() - n + i], b = suf[i];
        if (a >= 'A' && a <= 'Z') a += 32;
        if (a != b) return false;
    }
    return true;
}

const char* const kGenres[] = {
    "Blues", "Classic Rock", "Country", "Dance", "Disco", "Funk", "Grunge",
    "Hip-Hop", "Jazz", "Metal", "New Age", "Oldies", "Other", "Pop", "R&B",
    "Rap", "Reggae", "Rock", "Techno", "Industrial", "Alternative", "Ska",
    "Death Metal", "Pranks", "Soundtrack", "Euro-Techno", "Ambient",
    "Trip-Hop", "Vocal", "Jazz+Funk", "Fusion", "Trance", "Classical",
    "Instrumental", "Acid", "House", "Game", "Sound Clip", "Gospel", "Noise",
    "Alternative Rock", "Bass", "Soul", "Punk", "Space", "Meditative",
    "Instrumental Pop", "Instrumental Rock", "Ethnic", "Gothic", "Darkwave",
    "Techno-Industrial", "Electronic", "Pop-Folk", "Eurodance", "Dream",
    "Southern Rock", "Comedy", "Cult", "Gangsta", "Top 40", "Christian Rap",
    "Pop/Funk", "Jungle", "Native American", "Cabaret", "New Wave",
    "Psychedelic", "Rave", "Showtunes", "Trailer", "Lo-Fi", "Tribal",
    "Acid Punk", "Acid Jazz", "Polka", "Retro", "Musical", "Rock & Roll",
    "Hard Rock", "Folk", "Folk-Rock", "National Folk", "Swing", "Fast Fusion",
    "Bebop", "Latin", "Revival", "Celtic", "Bluegrass", "Avantgarde",
    "Gothic Rock", "Progressive Rock", "Psychedelic Rock", "Symphonic Rock",
    "Slow Rock", "Big Band", "Chorus", "Easy Listening", "Acoustic", "Humour",
    "Speech", "Chanson", "Opera", "Chamber Music", "Sonata", "Symphony",
    "Booty Bass", "Primus", "Porn Groove", "Satire", "Slow Jam", "Club",
    "Tango", "Samba", "Folklore", "Ballad", "Power Ballad", "Rhythmic Soul",
    "Freestyle", "Duet", "Punk Rock", "Drum Solo", "A Cappella", "Euro-House",
    "Dance Hall", "Goa", "Drum & Bass", "Club-House", "Hardcore Techno",
    "Terror", "Indie", "BritPop", "Negerpunk", "Polsk Punk", "Beat",
    "Christian Gangsta Rap", "Heavy Metal", "Black Metal", "Crossover",
    "Contemporary Christian", "Christian Rock", "Merengue", "Salsa",
    "Thrash Metal", "Anime", "J-Pop", "Synthpop",
};
constexpr int kNumGenres = (int)(sizeof kGenres / sizeof kGenres[0]);

// ID3v2 TCON may hold "Rock", "(17)", "(17)Rock", "17" or v2.4 NUL lists.
std::string resolveGenre(const std::string& raw) {
    std::string s = trimmed(raw);
    if (s.size() >= 3 && s[0] == '(' && s[1] != '(') {
        size_t close = s.find(')');
        if (close != std::string::npos) {
            std::string rest = trimmed(s.substr(close + 1));
            if (!rest.empty()) return rest;
            std::string num = s.substr(1, close - 1);
            if (num == "RX") return "Remix";
            if (num == "CR") return "Cover";
            return genreName(leadingInt(num));
        }
    }
    if (!s.empty() && s.find_first_not_of("0123456789") == std::string::npos)
        return genreName(leadingInt(s));
    return s;
}

// ------------------------------------------------------------------- ID3v2

// Size of the ID3v2 tag at the start of the file (0 when none), header and
// footer included.
uint32_t id3v2Size(const uint8_t* hdr, size_t n) {
    if (n < 10 || std::memcmp(hdr, "ID3", 3) != 0) return 0;
    return syncsafe32(hdr + 6) + 10 + ((hdr[5] & 0x10) ? 10 : 0);
}

// Reads the whole ID3v2 tag block into memory and walks its frames, filling
// text fields (`meta`) or extracting the picture payload (`artOut`).
bool parseId3v2(FILE* f, Meta* meta, std::vector<uint8_t>* artOut) {
    uint8_t hdr[10];
    std::rewind(f);
    if (std::fread(hdr, 1, 10, f) != 10) return false;
    if (std::memcmp(hdr, "ID3", 3) != 0) return false;
    int ver = hdr[3];                       // 2 / 3 / 4
    uint8_t tagFlags = hdr[5];
    uint32_t tagSize = syncsafe32(hdr + 6); // excludes this 10-byte header
    if (ver < 2 || ver > 4 || tagSize == 0 || tagSize > 64u * 1024 * 1024)
        return false;

    std::vector<uint8_t> tag = readFilePrefix(f, tagSize);

    // Whole-tag unsynchronisation (v2.2/2.3): undo FF 00 -> FF.
    if (tagFlags & 0x80) {
        size_t w = 0;
        for (size_t i = 0; i < tag.size(); ++i) {
            tag[w++] = tag[i];
            if (tag[i] == 0xFF && i + 1 < tag.size() && tag[i + 1] == 0x00) ++i;
        }
        tag.resize(w);
    }

    size_t pos = 0;
    if (ver >= 3 && (tagFlags & 0x40) && tag.size() >= 4) {  // extended header
        uint32_t ext = ver == 4 ? syncsafe32(tag.data()) : be32(tag.data());
        pos = (ver == 4 ? ext : ext + 4);
        if (pos >= tag.size()) return false;
    }

    const size_t idLen = ver == 2 ? 3 : 4;
    const size_t hdrLen = ver == 2 ? 6 : 10;
    bool gotAny = false;

    while (pos + hdrLen <= tag.size()) {
        const uint8_t* fh = tag.data() + pos;
        if (fh[0] == 0) break;  // padding reached
        char id[5] = {0};
        std::memcpy(id, fh, idLen);
        uint32_t fsize = ver == 2 ? be24(fh + 3)
                       : ver == 3 ? be32(fh + 4)
                                  : syncsafe32(fh + 4);
        uint16_t fflags = ver == 2 ? 0 : (uint16_t)(fh[8] << 8 | fh[9]);
        pos += hdrLen;
        if (fsize == 0 || pos + fsize > tag.size()) break;
        const uint8_t* body = tag.data() + pos;
        size_t blen = fsize;
        pos += fsize;

        // Skip frames using compression/encryption; undo per-frame unsync.
        if (ver >= 3 && (fflags & (ver == 3 ? 0x00C0 : 0x000C))) continue;
        std::vector<uint8_t> unsynced;
        if (ver == 4 && (fflags & 0x0002)) {
            unsynced.reserve(blen);
            for (size_t i = 0; i < blen; ++i) {
                unsynced.push_back(body[i]);
                if (body[i] == 0xFF && i + 1 < blen && body[i + 1] == 0) ++i;
            }
            body = unsynced.data();
            blen = unsynced.size();
        }

        auto is = [&](const char* v2, const char* v34) {
            return std::strcmp(id, ver == 2 ? v2 : v34) == 0;
        };

        if (meta) {
            auto text = [&] { return trimmed(id3Text(body, blen)); };
            if (is("TT2", "TIT2"))      { meta->title = text(); gotAny = true; }
            else if (is("TP1", "TPE1")) { meta->artist = text(); gotAny = true; }
            else if (is("TP2", "TPE2")) { meta->albumArtist = text(); gotAny = true; }
            else if (is("TAL", "TALB")) { meta->album = text(); gotAny = true; }
            else if (is("TCM", "TCOM")) { meta->composer = text(); gotAny = true; }
            else if (is("TCO", "TCON")) { meta->genre = resolveGenre(text()); gotAny = true; }
            else if (is("TRK", "TRCK")) { meta->track = leadingInt(text()); gotAny = true; }
            else if (is("TPA", "TPOS")) { meta->disc = leadingInt(text()); gotAny = true; }
            else if (is("TYE", "TYER") || is("---", "TDRC") || is("---", "TDRL")) {
                int y = leadingInt(text());
                if (y && !meta->year) meta->year = y;
                gotAny = true;
            } else if (is("PIC", "APIC")) {
                meta->hasArt = true;
            }
        }

        if (artOut && is("PIC", "APIC") && blen > 4) {
            // [enc][mime\0 | 3-char format][pictype][description\0*][data]
            uint8_t enc = body[0];
            size_t p = 1;
            if (ver == 2) {
                p += 3;  // "PNG"/"JPG"
            } else {
                while (p < blen && body[p]) ++p;
                ++p;
            }
            if (p < blen) ++p;  // picture type byte
            if (enc == 1 || enc == 2) {  // UTF-16 description: 00 00 terminator
                while (p + 1 < blen && (body[p] || body[p + 1])) p += 2;
                p += 2;
            } else {
                while (p < blen && body[p]) ++p;
                ++p;
            }
            if (p < blen) {
                artOut->assign(body + p, body + blen);
                return true;
            }
        }
    }
    return artOut ? false : gotAny;
}

// ------------------------------------------------------------------- ID3v1

bool parseId3v1(FILE* f, Meta& meta) {
    if (std::fseek(f, -128, SEEK_END) != 0) return false;
    uint8_t t[128];
    if (std::fread(t, 1, 128, f) != 128 || std::memcmp(t, "TAG", 3) != 0)
        return false;
    auto field = [&](int off, int len) {
        size_t n = 0;
        while (n < (size_t)len && t[off + n]) ++n;
        return trimmed(latin1ToUtf8(t + off, n));
    };
    if (meta.title.empty())  meta.title  = field(3, 30);
    if (meta.artist.empty()) meta.artist = field(33, 30);
    if (meta.album.empty())  meta.album  = field(63, 30);
    if (!meta.year)          meta.year   = leadingInt(field(93, 4));
    if (!meta.track && t[125] == 0 && t[126]) meta.track = t[126];  // v1.1
    if (meta.genre.empty())  meta.genre  = genreName(t[127]);
    return true;
}

// ---------------------------------------------------------------- WAV INFO

bool parseWavInfo(FILE* f, Meta& meta) {
    uint8_t hdr[12];
    std::rewind(f);
    if (std::fread(hdr, 1, 12, f) != 12) return false;
    if (std::memcmp(hdr, "RIFF", 4) != 0 || std::memcmp(hdr + 8, "WAVE", 4) != 0)
        return false;

    bool got = false;
    for (;;) {
        uint8_t ch[8];
        if (std::fread(ch, 1, 8, f) != 8) break;
        uint32_t sz = le32(ch + 4);
        // A file can hold several LIST INFO chunks — scan them all.
        if (std::memcmp(ch, "LIST", 4) == 0 && sz >= 4) {
            uint8_t kind[4];
            if (std::fread(kind, 1, 4, f) != 4) break;
            if (std::memcmp(kind, "INFO", 4) == 0) {
                std::vector<uint8_t> info = readFilePrefix(f, sz - 4);
                size_t p = 0;
                while (p + 8 <= info.size()) {
                    uint32_t n = le32(info.data() + p + 4);
                    const uint8_t* d = info.data() + p + 8;
                    if (p + 8 + n > info.size()) break;
                    std::string v = trimmed(latin1ToUtf8(d, n));
                    const uint8_t* k = info.data() + p;
                    if (!std::memcmp(k, "INAM", 4)) { meta.title  = v; got = true; }
                    if (!std::memcmp(k, "IART", 4)) { meta.artist = v; got = true; }
                    if (!std::memcmp(k, "IPRD", 4)) { meta.album  = v; got = true; }
                    if (!std::memcmp(k, "IGNR", 4)) { meta.genre  = v; got = true; }
                    if (!std::memcmp(k, "ICRD", 4)) { meta.year = leadingInt(v); got = true; }
                    if (!std::memcmp(k, "ITRK", 4)) { meta.track = leadingInt(v); got = true; }
                    p += 8 + n + (n & 1);  // chunks are word-aligned
                }
                if ((sz & 1) && std::fseek(f, 1, SEEK_CUR) != 0) break;
                continue;
            }
            sz -= 4;
        }
        if (std::fseek(f, (long)(sz + (sz & 1)), SEEK_CUR) != 0) break;
    }
    return got;
}

bool wavStream(FILE* f, StreamInfo& si) {
    uint8_t hdr[12];
    std::rewind(f);
    if (std::fread(hdr, 1, 12, f) != 12) return false;
    if (std::memcmp(hdr, "RIFF", 4) != 0 || std::memcmp(hdr + 8, "WAVE", 4) != 0)
        return false;
    uint32_t byteRate = 0, dataBytes = 0;
    for (;;) {
        uint8_t ch[8];
        if (std::fread(ch, 1, 8, f) != 8) break;
        uint32_t sz = le32(ch + 4);
        if (!std::memcmp(ch, "fmt ", 4) && sz >= 16) {
            uint8_t fmt[16];
            if (std::fread(fmt, 1, 16, f) != 16) break;
            si.channels = le16(fmt + 2);
            si.sampleRate = (int)le32(fmt + 4);
            byteRate = le32(fmt + 8);
            sz -= 16;
        } else if (!std::memcmp(ch, "data", 4)) {
            dataBytes = sz;
        }
        if (std::fseek(f, (long)(sz + (sz & 1)), SEEK_CUR) != 0) break;
    }
    if (byteRate) {
        si.duration = (double)dataBytes / byteRate;
        si.bitrateKbps = (int)(byteRate * 8 / 1000);
    }
    return si.sampleRate > 0;
}

// --------------------------------------------------------------- MP4 / M4A
// iTunes-style metadata lives at moov.udta.meta.ilst. Each ilst entry wraps a
// 'data' box: [size:4]['data'][type:4][locale:4][payload] where type 1 =
// UTF-8 text, 13/14 = JPEG/PNG art, 0/21 = binary integers.

const uint8_t* mp4FindBox(const uint8_t* p, const uint8_t* end,
                          const char* type, size_t* len) {
    while (p + 8 <= end) {
        uint64_t sz = be32(p);
        if (sz == 1) {  // 64-bit size follows the type
            if (p + 16 > end) return nullptr;
            sz = (uint64_t)be32(p + 8) << 32 | be32(p + 12);
            if (sz < 16 || sz > (uint64_t)(end - p)) return nullptr;
            if (!std::memcmp(p + 4, type, 4)) {
                *len = (size_t)sz - 16;
                return p + 16;
            }
        } else {
            if (sz == 0) sz = end - p;  // box runs to the end
            if (sz < 8 || sz > (uint64_t)(end - p)) return nullptr;
            if (!std::memcmp(p + 4, type, 4)) {
                *len = (size_t)sz - 8;
                return p + 8;
            }
        }
        p += sz;
    }
    return nullptr;
}

bool parseMp4(FILE* f, Meta* meta, std::vector<uint8_t>* artOut) {
    std::vector<uint8_t> moov;
    std::rewind(f);
    for (;;) {
        uint8_t hdr[16];
        if (std::fread(hdr, 1, 8, f) != 8) return false;
        uint64_t sz = be32(hdr);
        size_t hdrLen = 8;
        if (sz == 1) {
            if (std::fread(hdr + 8, 1, 8, f) != 8) return false;
            sz = (uint64_t)be32(hdr + 8) << 32 | be32(hdr + 12);
            hdrLen = 16;
        }
        if (sz < hdrLen) return false;
        if (!std::memcmp(hdr + 4, "moov", 4)) {
            uint64_t body = sz - hdrLen;
            if (body > 64u * 1024 * 1024) return false;
            moov = readFilePrefix(f, (size_t)body);
            break;
        }
        if (std::fseek(f, (long)(sz - hdrLen), SEEK_CUR) != 0) return false;
    }

    // The ilst can hang off moov.udta (iTunes, ffmpeg) or a trak's udta.
    auto findIlst = [](const uint8_t* p, const uint8_t* end,
                       size_t* n) -> const uint8_t* {
        if (!(p = mp4FindBox(p, end, "udta", n))) return nullptr;
        end = p + *n;
        if (!(p = mp4FindBox(p, end, "meta", n))) return nullptr;
        end = p + *n;
        if (*n < 4) return nullptr;
        p += 4;  // 'meta' is a full box: version + flags precede its children
        p = mp4FindBox(p, end, "ilst", n);
        return (p && *n >= 8) ? p : nullptr;
    };

    const uint8_t* mv = moov.data();
    const uint8_t* mvEnd = mv + moov.size();
    size_t n = 0;
    const uint8_t* p = findIlst(mv, mvEnd, &n);
    if (!p) {
        const uint8_t* t = mv;
        size_t tn = 0;
        while (!p && (t = mp4FindBox(t, mvEnd, "trak", &tn))) {
            p = findIlst(t, t + tn, &n);
            t += tn;
        }
    }
    if (!p) return false;
    const uint8_t* end = p + n;

    bool got = false;
    while (p + 8 <= end) {
        uint32_t sz = be32(p);
        if (sz < 8 || sz > (uint32_t)(end - p)) break;
        char id[5] = {0};
        std::memcpy(id, p + 4, 4);
        size_t dn = 0;
        const uint8_t* d = mp4FindBox(p + 8, p + sz, "data", &dn);
        p += sz;
        if (!d || dn < 8) continue;
        uint32_t dtype = be32(d);
        const uint8_t* payload = d + 8;
        size_t plen = dn - 8;

        auto text = [&] {
            return dtype == 1 ? trimmed(std::string((const char*)payload, plen))
                              : std::string();
        };
        if (meta) {
            if (!std::strcmp(id, "\xA9" "nam"))      { meta->title = text(); got = true; }
            else if (!std::strcmp(id, "\xA9" "ART")) { meta->artist = text(); got = true; }
            else if (!std::strcmp(id, "aART"))       { meta->albumArtist = text(); got = true; }
            else if (!std::strcmp(id, "\xA9" "alb")) { meta->album = text(); got = true; }
            else if (!std::strcmp(id, "\xA9" "wrt")) { meta->composer = text(); got = true; }
            else if (!std::strcmp(id, "\xA9" "gen")) { meta->genre = text(); got = true; }
            else if (!std::strcmp(id, "gnre") && plen >= 2) {
                int g = payload[0] << 8 | payload[1];  // ID3v1 index + 1
                if (meta->genre.empty() && g > 0) meta->genre = genreName(g - 1);
                got = true;
            }
            else if (!std::strcmp(id, "\xA9" "day")) { meta->year = leadingInt(text()); got = true; }
            else if (!std::strcmp(id, "trkn") && plen >= 4) {
                meta->track = (int)(payload[2] << 8 | payload[3]);
                got = true;
            } else if (!std::strcmp(id, "disk") && plen >= 4) {
                meta->disc = (int)(payload[2] << 8 | payload[3]);
                got = true;
            } else if (!std::strcmp(id, "covr")) {
                meta->hasArt = true;
                got = true;
            }
        }
        if (artOut && !std::strcmp(id, "covr") && plen > 0) {
            artOut->assign(payload, payload + plen);
            return true;
        }
    }
    return artOut ? false : got;
}

int mp4FileRead(int64_t offset, void* buffer, size_t size, void* token) {
    FILE* f = (FILE*)token;
    if (std::fseek(f, (long)offset, SEEK_SET) != 0) return 1;
    return std::fread(buffer, 1, size, f) == size ? 0 : 1;
}

bool mp4Stream(FILE* f, StreamInfo& si) {
    std::fseek(f, 0, SEEK_END);
    long size = std::ftell(f);
    MP4D_demux_t mp4{};
    if (size <= 0 || !MP4D_open(&mp4, mp4FileRead, f, size)) return false;
    bool ok = false;
    for (unsigned t = 0; t < mp4.track_count; ++t) {
        const MP4D_track_t& tr = mp4.track[t];
        if (tr.handler_type != MP4D_HANDLER_TYPE_SOUN || !tr.timescale) continue;
        uint64_t dur = (uint64_t)tr.duration_hi << 32 | tr.duration_lo;
        si.duration = (double)dur / tr.timescale;
        si.sampleRate = (int)tr.SampleDescription.audio.samplerate_hz;
        si.channels = (int)tr.SampleDescription.audio.channelcount;
        si.bitrateKbps = (int)(tr.avg_bitrate_bps / 1000);
        if (!si.bitrateKbps && si.duration > 0)
            si.bitrateKbps = (int)(size * 8.0 / si.duration / 1000);
        ok = true;
        break;
    }
    MP4D_close(&mp4);
    return ok;
}

// --------------------------------------------------------------- MP3 frames

struct MpegHdr {
    int bitrate = 0;     // bps
    int sampleRate = 0;
    int channels = 0;
    int samples = 0;     // per frame
    int length = 0;      // bytes
    int sideInfo = 0;    // Layer III side info size (Xing header follows)
};

bool parseMpegHeader(const uint8_t* p, MpegHdr& h) {
    if (p[0] != 0xFF || (p[1] & 0xE0) != 0xE0) return false;
    int ver = (p[1] >> 3) & 3;      // 0 = 2.5, 2 = 2, 3 = 1
    int layer = (p[1] >> 1) & 3;    // 1 = III, 2 = II, 3 = I
    int brIdx = p[2] >> 4, srIdx = (p[2] >> 2) & 3, pad = (p[2] >> 1) & 1;
    if (ver == 1 || layer == 0 || brIdx == 0 || brIdx == 15 || srIdx == 3)
        return false;
    static const int kBr[5][15] = {
        {0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448},
        {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384},
        {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320},
        {0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256},
        {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160},
    };
    static const int kSr[3] = {44100, 48000, 32000};
    bool v1 = ver == 3;
    int table = v1 ? (layer == 3 ? 0 : layer == 2 ? 1 : 2)
                   : (layer == 3 ? 3 : 4);
    h.bitrate = kBr[table][brIdx] * 1000;
    h.sampleRate = kSr[srIdx] >> (ver == 3 ? 0 : ver == 2 ? 1 : 2);
    bool mono = (p[3] >> 6) == 3;
    h.channels = mono ? 1 : 2;
    if (layer == 3) {  // Layer I
        h.samples = 384;
        h.length = (12 * h.bitrate / h.sampleRate + pad) * 4;
    } else {
        h.samples = (layer == 1 && !v1) ? 576 : 1152;
        h.length = h.samples / 8 * h.bitrate / h.sampleRate + pad;
    }
    h.sideInfo = layer == 1 ? (v1 ? (mono ? 17 : 32) : (mono ? 9 : 17)) : 0;
    return h.length >= 4;
}

bool mp3Stream(FILE* f, StreamInfo& si) {
    std::fseek(f, 0, SEEK_END);
    long fileSize = std::ftell(f);
    std::rewind(f);
    if (fileSize <= 0 || fileSize > 1024L * 1024 * 1024) return false;

    uint8_t head[10];
    size_t got = std::fread(head, 1, 10, f);
    size_t start = id3v2Size(head, got);
    long audioEnd = fileSize;
    {  // drop a trailing ID3v1 tag from the byte count
        uint8_t t[3];
        if (std::fseek(f, -128, SEEK_END) == 0 && std::fread(t, 1, 3, f) == 3 &&
            !std::memcmp(t, "TAG", 3))
            audioEnd -= 128;
    }
    if ((long)start >= audioEnd) return false;

    std::fseek(f, (long)start, SEEK_SET);
    std::vector<uint8_t> buf = readFilePrefix(f, (size_t)(audioEnd - start));
    const uint8_t* d = buf.data();
    const size_t n = buf.size();

    // First frame: a header that is followed by another valid header.
    size_t pos = 0;
    MpegHdr h{};
    for (; pos + 4 <= n; ++pos) {
        if (!parseMpegHeader(d + pos, h)) continue;
        MpegHdr h2;
        size_t nxt = pos + h.length;
        if (nxt + 4 > n || (parseMpegHeader(d + nxt, h2) &&
                            h2.sampleRate == h.sampleRate))
            break;
    }
    if (pos + 4 > n) return false;
    si.sampleRate = h.sampleRate;
    si.channels = h.channels;
    const int spf = h.samples;

    // Xing / Info (LAME) or VBRI header in the first frame: frame count.
    uint64_t frames = 0;
    size_t x = pos + 4 + h.sideInfo;
    if (x + 12 <= n && (!std::memcmp(d + x, "Xing", 4) ||
                        !std::memcmp(d + x, "Info", 4))) {
        uint32_t flags = be32(d + x + 4);
        if (flags & 1) frames = be32(d + x + 8);
    } else if (pos + 36 + 18 <= n && !std::memcmp(d + pos + 36, "VBRI", 4)) {
        frames = be32(d + pos + 36 + 14);
    }

    if (!frames) {  // walk every frame header
        size_t p = pos;
        MpegHdr fh;
        while (p + 4 <= n) {
            if (parseMpegHeader(d + p, fh) && fh.sampleRate == h.sampleRate) {
                ++frames;
                p += fh.length;
            } else {
                ++p;  // junk between frames: resync
            }
        }
    }
    si.duration = (double)frames * spf / si.sampleRate;
    if (si.duration > 0)
        si.bitrateKbps = (int)((n - pos) * 8.0 / si.duration / 1000 + 0.5);
    return si.duration > 0;
}

}  // namespace

std::string genreName(int idx) {
    return idx >= 0 && idx < kNumGenres ? kGenres[idx] : "";
}

bool isAudioPath(const std::string& path) {
    return hasSuffix(path, ".mp3") || hasSuffix(path, ".m4a") ||
           hasSuffix(path, ".wav");
}

bool read(const std::string& path, Meta& out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    out = Meta{};
    if (hasSuffix(path, ".wav")) {
        parseWavInfo(f, out);
    } else if (hasSuffix(path, ".m4a")) {
        parseMp4(f, &out, nullptr);
    } else {
        parseId3v2(f, &out, nullptr);
        if (out.title.empty() || out.artist.empty() || out.album.empty() ||
            !out.year || out.genre.empty())
            parseId3v1(f, out);
    }
    std::fclose(f);
    return true;
}

bool streamInfo(const std::string& path, StreamInfo& out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    out = StreamInfo{};
    bool ok = hasSuffix(path, ".wav")   ? wavStream(f, out)
            : hasSuffix(path, ".m4a")   ? mp4Stream(f, out)
                                        : mp3Stream(f, out);
    std::fclose(f);
    return ok;
}

std::vector<uint8_t> embeddedArt(const std::string& path) {
    std::vector<uint8_t> raw;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return raw;
    if (hasSuffix(path, ".m4a"))      parseMp4(f, nullptr, &raw);
    else if (hasSuffix(path, ".mp3")) parseId3v2(f, nullptr, &raw);
    std::fclose(f);
    return raw;
}

}  // namespace audiotags
