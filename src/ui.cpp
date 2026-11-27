#include "ui.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <optional>
#include <random>
#include <unordered_map>
#include <unordered_set>

#include "catalog.h"
#include "images.h"
#include "imgui.h"
#include "importer.h"
#include "playback.h"
#include "probe.h"

namespace fs = std::filesystem;

namespace {

// ------------------------------------------------------------------ helpers

std::string fmtTime(double secs) {
    if (secs < 0) secs = 0;
    int s = (int)secs;
    char buf[32];
    if (s >= 3600) std::snprintf(buf, sizeof buf, "%d:%02d:%02d", s / 3600, s / 60 % 60, s % 60);
    else           std::snprintf(buf, sizeof buf, "%d:%02d", s / 60, s % 60);
    return buf;
}

std::string fmtLongDuration(double secs) {
    char buf[64];
    if (secs >= 86400)     std::snprintf(buf, sizeof buf, "%.1f days", secs / 86400);
    else if (secs >= 3600) std::snprintf(buf, sizeof buf, "%.1f hours", secs / 3600);
    else                   std::snprintf(buf, sizeof buf, "%d minutes", (int)(secs / 60 + 0.5));
    return buf;
}

std::string fmtSize(int64_t bytes) {
    char buf[32];
    if (bytes >= (1ll << 30))      std::snprintf(buf, sizeof buf, "%.2f GB", bytes / 1073741824.0);
    else if (bytes >= (1ll << 20)) std::snprintf(buf, sizeof buf, "%.1f MB", bytes / 1048576.0);
    else                           std::snprintf(buf, sizeof buf, "%.0f KB", bytes / 1024.0);
    return buf;
}

std::string fmtDate(int64_t t) {
    if (!t) return "";
    time_t tt = (time_t)t;
    struct tm tmv;
    localtime_r(&tt, &tmv);
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M", &tmv);
    return buf;
}

std::string stars(int n) {
    std::string s;
    for (int i = 0; i < 5; ++i) s += i < n ? "\xE2\x98\x85" : "\xE2\x98\x86";
    return s;
}

std::string orUnknown(const std::string& s, const char* unk) {
    return s.empty() ? unk : s;
}

uint32_t hashStr(const std::string& s) {
    uint32_t h = 2166136261u;
    for (unsigned char c : s) { h ^= c; h *= 16777619u; }
    return h;
}

ImU32 hsv(float h, float s, float v, float a = 1) {
    float r, g, b;
    ImGui::ColorConvertHSVtoRGB(h, s, v, r, g, b);
    return ImGui::GetColorU32(ImVec4(r, g, b, a));
}

void copyTo(char* dst, size_t n, const std::string& s) {
    std::snprintf(dst, n, "%s", s.c_str());
}

enum class Icon { Prev, Play, Pause, Next, Shuffle, Repeat, RepeatOne, Speaker };

// ------------------------------------------------------------------ columns

struct ColDef {
    const char* name;
    SortKey     key;      // Default → not sortable
    int         applies;  // kFacetAudio | kFacetModule
    float       width;    // 0 = stretch
    int         hideFor;  // kinds (bit 0 all, 1 audio, 2 module) hidden by default
};

enum ColId {
    ColTrackNo, ColTitle, ColTime, ColArtist, ColAlbum, ColAlbumArtist,
    ColGenre, ColYear, ColComposer, ColFormat, ColTracker, ColChannels,
    ColPatterns, ColInstruments, ColBitrate, ColSampleRate, ColPlays,
    ColRating, ColAdded, ColLastPlayed, ColFolder, ColCount
};

const ColDef kCols[ColCount] = {
    {"#", SortKey::TrackNo, kFacetAudio, 34, 1},
    {"Title", SortKey::Title, kFacetBoth, 0, 0},
    {"Time", SortKey::Duration, kFacetBoth, 58, 0},
    {"Artist", SortKey::Artist, kFacetBoth, 0, 4},
    {"Album", SortKey::Album, kFacetBoth, 0, 0},
    {"Album Artist", SortKey::Default, kFacetAudio, 0, 1 | 2},
    {"Genre", SortKey::Genre, kFacetAudio, 110, 1},
    {"Year", SortKey::Year, kFacetBoth, 50, 4},
    {"Composer", SortKey::Default, kFacetAudio, 0, 1 | 2},
    {"Kind", SortKey::Format, kFacetBoth, 56, 2},
    {"Tracker", SortKey::Tracker, kFacetModule, 140, 1},
    {"Chn", SortKey::ModChannels, kFacetModule, 40, 1},
    {"Patterns", SortKey::Default, kFacetModule, 64, 1 | 4},
    {"Instr.", SortKey::Default, kFacetModule, 52, 1 | 4},
    {"Bit Rate", SortKey::Bitrate, kFacetAudio, 76, 1},
    {"Sample Rate", SortKey::SampleRate, kFacetAudio, 88, 1 | 2},
    {"Plays", SortKey::PlayCount, kFacetBoth, 46, 0},
    {"Rating", SortKey::Rating, kFacetBoth, 84, 0},
    {"Date Added", SortKey::Added, kFacetBoth, 124, 1 | 2 | 4},
    {"Last Played", SortKey::LastPlayed, kFacetBoth, 124, 1 | 2 | 4},
    {"Folder", SortKey::Folder, kFacetBoth, 0, 1 | 2 | 4},
};

}  // namespace

// ======================================================================= Impl

struct App::Impl {
    SDL_Window*   win;
    SDL_Renderer* ren;
    Catalog&      cat;
    Importer&     imp;
    Fonts         fonts;
    bool          quit = false;
    bool          dark = true;

    // ---- what is shown
    Source  source = Source::All;
    int64_t playlistId = 0;
    View    view = View::Songs;
    bool    browserOn = true;
    float   browserHeight = 170;
    float   gridSize = 170;
    char    search[256] = "";
    SortKey sort = SortKey::Default;
    bool    ascending = true;

    // per kind (0 mixed, 1 audio, 2 module): pane facets and selections
    Facet panes[3][3] = {{Facet::Kind, Facet::Artist, Facet::Album},
                         {Facet::Genre, Facet::Artist, Facet::Album},
                         {Facet::Format, Facet::Tracker, Facet::Album}};
    std::optional<std::string> paneSel[3];

    // ---- query results
    bool dirty = true;
    double lastQuery = 0;
    uint64_t seenGeneration = 0;
    std::vector<Track> rows;
    std::vector<FacetValue> paneVals[3];
    std::vector<AlbumEntry> albumList;
    std::vector<Playlist> playlists;
    int libraryCount = 0;

    bool albumOpen = false;
    AlbumEntry openAlbum;
    std::vector<Track> albumRows;

    // ---- selection
    std::unordered_set<int64_t> selected;
    int anchor = -1;
    int64_t scrollToId = 0;

    // ---- play queue
    std::vector<Track> queue;
    std::vector<int> order;   // play order (shuffled or identity)
    int  queuePos = -1;       // index into order
    bool shuffle = false;
    int  repeat = 0;          // 0 off, 1 all, 2 one
    Track nowPlaying;         // copy of the current track
    bool  havePlaying = false;
    int   consecutiveErrors = 0;
    bool  seeking = false;
    float seekFrac = 0;

    // ---- covers: id → texture (lazy, LRU)
    struct Tex { SDL_Texture* tex = nullptr; int w = 0, h = 0; uint64_t used = 0; };
    std::unordered_map<int64_t, Tex> covers;
    int coverLoadsLeft = 0;
    uint64_t frameNo = 0;

    // ---- dialogs
    bool infoOpen = false;
    Track info;
    char fTitle[256], fArtist[256], fAlbum[256], fAlbumArtist[256],
        fGenre[128], fComposer[256];
    int fYear = 0, fTrack = 0, fDisc = 0, fRating = 0;
    bool wantNewPlaylist = false;
    char newPlaylistName[128] = "";
    std::vector<int64_t> pendingAddToNew;   // tracks to drop into the new playlist
    int64_t renamingPlaylist = 0;
    char renameBuf[128] = "";
    bool wantRemove = false;
    std::vector<int64_t> removeIds;
    bool wantImportPath = false;
    char importPathBuf[1024] = "";
    bool showErrors = false;
    bool showAbout = false;

    // dialog results arrive on another thread
    std::mutex dialogMu;
    std::vector<std::string> dialogPaths;

    // ---- status line
    std::string message;
    double messageUntil = 0;
    bool wasImporting = false;

    // ---- visualizer
    float bands[48] = {};

    Impl(SDL_Window* w, SDL_Renderer* r, Catalog& c, Importer& i, Fonts f)
        : win(w), ren(r), cat(c), imp(i), fonts(f) {}

    // ------------------------------------------------------------ settings

    void loadSettings() {
        dark = cat.setting("dark", "1") == "1";
        playback::setVolume(std::stof(cat.setting("volume", "0.8")));
        browserOn = cat.setting("browser", "1") == "1";
        gridSize = std::stof(cat.setting("grid_size", "170"));
        shuffle = cat.setting("shuffle", "0") == "1";
        repeat = std::stoi(cat.setting("repeat", "0"));
        int v = std::stoi(cat.setting("view", "0"));
        view = v == 1 ? View::Albums : View::Songs;
        int s = std::stoi(cat.setting("source", "0"));
        if (s >= 0 && s <= (int)Source::Missing) source = (Source)s;
        for (int k = 0; k < 3; ++k)
            for (int p = 0; p < 3; ++p) {
                int f = std::stoi(cat.setting("pane" + std::to_string(k) + std::to_string(p),
                                              std::to_string((int)panes[k][p])));
                if (f >= 0 && f < (int)Facet::Count) panes[k][p] = (Facet)f;
            }
    }

    void saveSettings() {
        cat.setSetting("dark", dark ? "1" : "0");
        cat.setSetting("volume", std::to_string(playback::volume()));
        cat.setSetting("browser", browserOn ? "1" : "0");
        cat.setSetting("grid_size", std::to_string(gridSize));
        cat.setSetting("shuffle", shuffle ? "1" : "0");
        cat.setSetting("repeat", std::to_string(repeat));
        cat.setSetting("view", view == View::Albums ? "1" : "0");
        cat.setSetting("source", std::to_string(
                                     source == Source::Playlist ? 0 : (int)source));
        for (int k = 0; k < 3; ++k)
            for (int p = 0; p < 3; ++p)
                cat.setSetting("pane" + std::to_string(k) + std::to_string(p),
                               std::to_string((int)panes[k][p]));
    }

    // --------------------------------------------------------------- theme

    void applyTheme() {
        ImGuiStyle& s = ImGui::GetStyle();
        if (dark) ImGui::StyleColorsDark(); else ImGui::StyleColorsLight();
        s.WindowRounding = 0;
        s.FrameRounding = 5;
        s.ChildRounding = 0;
        s.PopupRounding = 6;
        s.GrabRounding = 5;
        s.ScrollbarRounding = 6;
        s.FramePadding = ImVec2(8, 4);
        s.ItemSpacing = ImVec2(8, 5);
        s.CellPadding = ImVec2(6, 3);
        s.WindowBorderSize = 0;
        s.ChildBorderSize = 1;
        ImVec4* c = s.Colors;
        if (dark) {
            c[ImGuiCol_WindowBg] = ImVec4(0.11f, 0.11f, 0.12f, 1);
            c[ImGuiCol_ChildBg] = ImVec4(0.11f, 0.11f, 0.12f, 1);
            c[ImGuiCol_PopupBg] = ImVec4(0.16f, 0.16f, 0.18f, 0.98f);
            c[ImGuiCol_FrameBg] = ImVec4(0.20f, 0.20f, 0.22f, 1);
            c[ImGuiCol_Header] = ImVec4(0.18f, 0.36f, 0.68f, 1);
            c[ImGuiCol_HeaderHovered] = ImVec4(0.22f, 0.24f, 0.28f, 1);
            c[ImGuiCol_HeaderActive] = ImVec4(0.20f, 0.42f, 0.78f, 1);
            c[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.025f);
            c[ImGuiCol_TableHeaderBg] = ImVec4(0.15f, 0.15f, 0.17f, 1);
            c[ImGuiCol_Border] = ImVec4(0.22f, 0.22f, 0.25f, 1);
            c[ImGuiCol_MenuBarBg] = ImVec4(0.14f, 0.14f, 0.15f, 1);
        } else {
            c[ImGuiCol_WindowBg] = ImVec4(0.97f, 0.97f, 0.97f, 1);
            c[ImGuiCol_ChildBg] = ImVec4(1, 1, 1, 1);
            c[ImGuiCol_PopupBg] = ImVec4(0.99f, 0.99f, 0.99f, 0.99f);
            c[ImGuiCol_FrameBg] = ImVec4(0.92f, 0.92f, 0.93f, 1);
            c[ImGuiCol_FrameBgHovered] = ImVec4(0.88f, 0.89f, 0.91f, 1);
            c[ImGuiCol_Header] = ImVec4(0.25f, 0.52f, 0.95f, 1);
            c[ImGuiCol_HeaderHovered] = ImVec4(0.90f, 0.92f, 0.96f, 1);
            c[ImGuiCol_HeaderActive] = ImVec4(0.22f, 0.48f, 0.90f, 1);
            c[ImGuiCol_TableRowBgAlt] = ImVec4(0.94f, 0.95f, 0.97f, 1);
            c[ImGuiCol_TableHeaderBg] = ImVec4(0.95f, 0.95f, 0.95f, 1);
            c[ImGuiCol_TableBorderLight] = ImVec4(0.90f, 0.90f, 0.90f, 1);
            c[ImGuiCol_Border] = ImVec4(0.82f, 0.82f, 0.84f, 1);
            c[ImGuiCol_MenuBarBg] = ImVec4(0.93f, 0.93f, 0.93f, 1);
            c[ImGuiCol_Button] = ImVec4(0.90f, 0.90f, 0.92f, 1);
            c[ImGuiCol_ButtonHovered] = ImVec4(0.84f, 0.86f, 0.90f, 1);
            c[ImGuiCol_ButtonActive] = ImVec4(0.76f, 0.80f, 0.88f, 1);
        }
    }

    ImU32 accent() const { return dark ? IM_COL32(80, 150, 255, 255) : IM_COL32(40, 110, 235, 255); }
    ImU32 textDim() const { return ImGui::GetColorU32(ImGuiCol_TextDisabled); }
    ImU32 sidebarBg() const { return dark ? IM_COL32(30, 30, 33, 255) : IM_COL32(236, 238, 241, 255); }

    // -------------------------------------------------------------- kinds

    int kind() const {
        return source == Source::Audio ? 1 : source == Source::Modules ? 2 : 0;
    }
    int kindMask() const {
        return kind() == 1 ? kFacetAudio : kind() == 2 ? kFacetModule : kFacetBoth;
    }

    // -------------------------------------------------------------- queries

    Query baseQuery(int panesUsed) const {
        Query q;
        q.source = source;
        q.playlistId = playlistId;
        q.search = search;
        q.sort = sort;
        q.ascending = ascending;
        if (browserOn)
            for (int p = 0; p < panesUsed; ++p)
                if (paneSel[p]) q.filters.push_back({panes[kind()][p], *paneSel[p]});
        return q;
    }

    void requery() {
        dirty = false;
        lastQuery = SDL_GetTicks() / 1000.0;
        libraryCount = cat.trackCount();
        playlists = cat.playlists();
        if (browserOn) {
            for (int p = 0; p < 3; ++p) {
                paneVals[p] = cat.facetValues(baseQuery(p), panes[kind()][p]);
                // drop a selection that no longer exists
                if (paneSel[p]) {
                    bool found = false;
                    for (auto& v : paneVals[p]) found |= v.value == *paneSel[p];
                    if (!found) paneSel[p].reset();
                }
            }
        }
        Query q = baseQuery(3);
        rows = cat.query(q);
        if (view == View::Albums) albumList = cat.albums(q);
        if (albumOpen) loadAlbumRows();
        // keep the now-playing copy in sync (play counts, edits)
        if (havePlaying) {
            Track t;
            if (cat.get(nowPlaying.id, t)) nowPlaying = t;
        }
    }

    void loadAlbumRows() {
        Query q;
        q.albumSet = true;
        q.albumName = openAlbum.album;
        q.albumArtistKey = openAlbum.keyAlbumArtist;
        q.albumFolderKey = openAlbum.keyFolder;
        q.sort = SortKey::TrackNo;
        albumRows = cat.query(q);
    }

    void setSource(Source s, int64_t pl = 0) {
        if (s == source && pl == playlistId) return;
        source = s;
        playlistId = pl;
        for (auto& p : paneSel) p.reset();
        albumOpen = false;
        selected.clear();
        anchor = -1;
        if (view == View::NowPlaying) view = View::Songs;
        dirty = true;
    }

    // -------------------------------------------------------------- covers

    SDL_Texture* cover(int64_t id, int* w = nullptr, int* h = nullptr) {
        if (!id) return nullptr;
        auto it = covers.find(id);
        if (it == covers.end()) {
            if (coverLoadsLeft <= 0) return nullptr;  // next frame
            --coverLoadsLeft;
            Tex t;
            std::vector<uint8_t> jpeg = cat.coverJpeg(id);
            images::Rgba img = images::decode(jpeg.data(), jpeg.size());
            if (!img.empty()) {
                t.tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGBA32,
                                          SDL_TEXTUREACCESS_STATIC, img.w, img.h);
                if (t.tex) {
                    SDL_UpdateTexture(t.tex, nullptr, img.px.data(), img.w * 4);
                    SDL_SetTextureScaleMode(t.tex, SDL_SCALEMODE_LINEAR);
                    SDL_SetTextureBlendMode(t.tex, SDL_BLENDMODE_BLEND);
                }
                t.w = img.w;
                t.h = img.h;
            }
            if (covers.size() > 900) evictCovers();
            it = covers.emplace(id, t).first;
        }
        it->second.used = frameNo;
        if (w) *w = it->second.w;
        if (h) *h = it->second.h;
        return it->second.tex;
    }

    void evictCovers() {
        std::vector<std::pair<uint64_t, int64_t>> byAge;
        for (auto& [id, t] : covers) byAge.push_back({t.used, id});
        std::sort(byAge.begin(), byAge.end());
        for (size_t i = 0; i < byAge.size() / 3; ++i) {
            auto it = covers.find(byAge[i].second);
            if (it->second.tex) SDL_DestroyTexture(it->second.tex);
            covers.erase(it);
        }
    }

    void clearCovers() {
        for (auto& [id, t] : covers) if (t.tex) SDL_DestroyTexture(t.tex);
        covers.clear();
    }

    // Cover art, or a generated placeholder: a hue from the album name, a
    // big ♪ for songs or the format ("XM", "IT"...) for tracker modules.
    void drawArt(ImDrawList* dl, ImVec2 p0, ImVec2 p1, int64_t coverId,
                 const std::string& seed, bool module, const std::string& fmt,
                 float rounding = 4) {
        int w = 0, h = 0;
        if (SDL_Texture* t = cover(coverId, &w, &h)) {
            // fit inside the square, letterboxed
            float bw = p1.x - p0.x, bh = p1.y - p0.y;
            float s = std::min(bw / w, bh / h);
            ImVec2 sz(w * s, h * s);
            ImVec2 a(p0.x + (bw - sz.x) / 2, p0.y + (bh - sz.y) / 2);
            if (sz.x < bw - 1 || sz.y < bh - 1)
                dl->AddRectFilled(p0, p1, IM_COL32(0, 0, 0, 255), rounding);
            dl->AddImageRounded(ImTextureRef((ImTextureID)(intptr_t)t), a,
                                ImVec2(a.x + sz.x, a.y + sz.y), ImVec2(0, 0),
                                ImVec2(1, 1), IM_COL32_WHITE, rounding);
            return;
        }
        uint32_t hs = hashStr(seed);
        float hue = (hs % 360) / 360.0f;
        float side = p1.x - p0.x;
        if (module) {
            dl->AddRectFilledMultiColor(p0, p1, hsv(hue, 0.55f, 0.28f),
                                        hsv(hue, 0.55f, 0.28f),
                                        hsv(hue + 0.08f, 0.7f, 0.12f),
                                        hsv(hue + 0.08f, 0.7f, 0.12f));
            // a faint pattern-editor grid
            float step = std::max(4.0f, side / 16);
            for (float y = p0.y + step; y < p1.y - 2; y += step) {
                int row = (int)((y - p0.y) / step);
                ImU32 c = (row % 4 == 0) ? hsv(hue, 0.4f, 0.55f, 0.25f)
                                         : hsv(hue, 0.4f, 0.55f, 0.10f);
                dl->AddLine(ImVec2(p0.x + 3, y), ImVec2(p1.x - 3, y), c);
            }
            std::string label = fmt.empty() ? "MOD" : fmt;
            float fs = side * (label.size() <= 2 ? 0.42f : label.size() == 3 ? 0.34f : 0.26f);
            ImVec2 ts = fonts.bold->CalcTextSizeA(fs, FLT_MAX, 0, label.c_str());
            dl->AddText(fonts.bold, fs,
                        ImVec2(p0.x + (side - ts.x) / 2, p0.y + (p1.y - p0.y - ts.y) / 2),
                        hsv(hue, 0.25f, 0.95f), label.c_str());
        } else {
            dl->AddRectFilledMultiColor(p0, p1, hsv(hue, 0.35f, 0.85f),
                                        hsv(hue + 0.1f, 0.45f, 0.75f),
                                        hsv(hue + 0.15f, 0.55f, 0.55f),
                                        hsv(hue + 0.05f, 0.45f, 0.65f));
            const char* note = "\xE2\x99\xAA";  // ♪
            float fs = side * 0.5f;
            ImVec2 ts = fonts.ui->CalcTextSizeA(fs, FLT_MAX, 0, note);
            dl->AddText(fonts.ui, fs,
                        ImVec2(p0.x + (side - ts.x) / 2, p0.y + (p1.y - p0.y - ts.y) / 2),
                        IM_COL32(255, 255, 255, 200), note);
        }
    }

    // ------------------------------------------------------------ playback

    void playList(const std::vector<Track>& list, int index) {
        if (list.empty()) return;
        queue = list;
        order.resize(queue.size());
        for (size_t i = 0; i < order.size(); ++i) order[i] = (int)i;
        index = std::clamp(index, 0, (int)queue.size() - 1);
        if (shuffle) {
            std::mt19937 rng((uint32_t)SDL_GetTicksNS());
            std::shuffle(order.begin(), order.end(), rng);
            auto it = std::find(order.begin(), order.end(), index);
            std::iter_swap(order.begin(), it);  // chosen track plays first
            queuePos = 0;
        } else {
            queuePos = index;
        }
        consecutiveErrors = 0;
        startCurrent();
    }

    void startCurrent() {
        if (queuePos < 0 || queuePos >= (int)order.size()) return;
        const Track& t = queue[order[queuePos]];
        nowPlaying = t;
        havePlaying = true;
        playback::load(t.path, t.id);
    }

    void setShuffle(bool on) {
        shuffle = on;
        if (queue.empty() || queuePos < 0) return;
        int cur = order[queuePos];
        for (size_t i = 0; i < order.size(); ++i) order[i] = (int)i;
        if (on) {
            std::mt19937 rng((uint32_t)SDL_GetTicksNS());
            std::shuffle(order.begin(), order.end(), rng);
            std::iter_swap(order.begin(), std::find(order.begin(), order.end(), cur));
            queuePos = 0;
        } else {
            queuePos = cur;
        }
    }

    bool advance(int dir) {
        if (order.empty()) return false;
        int n = (int)order.size();
        int p = queuePos + dir;
        if (p < 0 || p >= n) {
            if (repeat != 1) return false;
            p = (p + n) % n;
        }
        queuePos = p;
        startCurrent();
        return true;
    }

    void next() {
        if (!advance(+1)) stopPlayback();
    }

    void prev() {
        if (playback::position() > 3.0 || !advance(-1)) playback::seekTo(0);
    }

    void stopPlayback() {
        playback::stop();
        havePlaying = false;
        queuePos = -1;
    }

    void togglePlay() {
        if (playback::active()) {
            playback::setPaused(!playback::paused());
        } else if (playback::loadingToken()) {
            // still decoding: nothing to toggle
        } else if (!selected.empty()) {
            playSelected();
        } else if (!rows.empty()) {
            playList(rows, 0);
        }
    }

    void playSelected() {
        const std::vector<Track>& list = albumOpen ? albumRows : rows;
        for (int i = 0; i < (int)list.size(); ++i)
            if (selected.count(list[i].id)) { playList(list, i); return; }
    }

    void updatePlayback() {
        playback::update();
        int64_t tok;
        std::string err;
        if (playback::takeError(tok, err)) {
            std::error_code ec;
            bool gone = !fs::exists(nowPlaying.path, ec);
            if (gone) { cat.setMissing(tok, true); dirty = true; }
            flash(std::string("Cannot play \"") + nowPlaying.title + "\": " +
                  (gone ? "file not found" : err));
            if (++consecutiveErrors < (int)queue.size() && consecutiveErrors < 20) next();
            else stopPlayback();
        }
        if (playback::active() && playback::currentToken() == nowPlaying.id)
            consecutiveErrors = 0;
        if (playback::finished() && !playback::loadingToken()) {
            cat.markPlayed(playback::currentToken());
            dirty = true;
            if (repeat == 2) playback::seekTo(0);
            else next();
        }
    }

    void flash(const std::string& m) {
        message = m;
        messageUntil = SDL_GetTicks() / 1000.0 + 6;
    }

    // -------------------------------------------------------------- import

    static void SDLCALL onDialog(void* ud, const char* const* files, int) {
        Impl* self = (Impl*)ud;
        if (!files) {
            std::lock_guard<std::mutex> lk(self->dialogMu);
            self->dialogPaths.push_back(std::string("\x01") + SDL_GetError());
            return;
        }
        std::lock_guard<std::mutex> lk(self->dialogMu);
        for (; *files; ++files) self->dialogPaths.push_back(*files);
    }

    void importFileDialog() {
        static const SDL_DialogFileFilter filters[] = {
            {"Music and modules",
             "mp3;m4a;wav;mod;xm;s3m;it;mptm;669;mtm;med;okt;stm;ult;far;amf;"
             "dsm;dbm;mt2;psm;ptm;gdm;imf;j2b;mdl;ams;dmf;digi;plm;mo3;umx"},
            {"MP3 / M4A / WAV", "mp3;m4a;wav"},
            {"Tracker modules", "mod;xm;s3m;it;mptm;669;mtm;med;okt;stm;ult;far"},
            {"All files", "*"},
        };
        SDL_ShowOpenFileDialog(onDialog, this, win, filters, 4, nullptr, true);
    }

    void importFolderDialog() {
        SDL_ShowOpenFolderDialog(onDialog, this, win, nullptr, true);
    }

    void importPaths(const std::vector<std::string>& paths) {
        if (paths.empty()) return;
        imp.add(paths);
        flash("Importing " + (paths.size() == 1 ? paths[0]
                                                 : std::to_string(paths.size()) + " items") + "...");
    }

    void pollImport() {
        std::vector<std::string> got;
        {
            std::lock_guard<std::mutex> lk(dialogMu);
            got.swap(dialogPaths);
        }
        std::vector<std::string> paths;
        for (auto& p : got) {
            if (!p.empty() && p[0] == '\x01') {
                // no native dialog available: offer the typed-path box
                wantImportPath = true;
                if (p.size() > 1) flash("File dialog unavailable (" + p.substr(1) + ") - type a path instead");
            } else {
                paths.push_back(p);
            }
        }
        importPaths(paths);

        Importer::Status st = imp.status();
        uint64_t gen = imp.generation();
        double now = SDL_GetTicks() / 1000.0;
        if (gen != seenGeneration && (now - lastQuery > 0.5 || !st.running)) {
            seenGeneration = gen;
            dirty = true;
        }
        if (wasImporting && !st.running) {
            char buf[256];
            std::snprintf(buf, sizeof buf,
                          "Import finished: %d added, %d updated, %d unchanged, %d failed",
                          st.added, st.updated, st.unchanged, st.failed);
            flash(buf);
            dirty = true;
        }
        wasImporting = st.running;
    }

    // ------------------------------------------------------------ toolbar

    bool iconButton(const char* id, Icon icon, float size, bool on = false,
                    bool enabled = true) {
        ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::InvisibleButton(id, ImVec2(size, size));
        bool hovered = ImGui::IsItemHovered() && enabled;
        bool clicked = ImGui::IsItemClicked() && enabled;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 c(p.x + size / 2, p.y + size / 2);
        if (hovered)
            dl->AddCircleFilled(c, size / 2, dark ? IM_COL32(255, 255, 255, 25)
                                                  : IM_COL32(0, 0, 0, 18));
        ImU32 col = !enabled ? textDim()
                  : on ? accent()
                       : ImGui::GetColorU32(ImGuiCol_Text);
        float r = size * 0.28f;
        switch (icon) {
            case Icon::Play:
                dl->AddTriangleFilled(ImVec2(c.x - r * 0.75f, c.y - r),
                                      ImVec2(c.x - r * 0.75f, c.y + r),
                                      ImVec2(c.x + r, c.y), col);
                break;
            case Icon::Pause:
                dl->AddRectFilled(ImVec2(c.x - r * 0.8f, c.y - r),
                                  ImVec2(c.x - r * 0.25f, c.y + r), col, 1);
                dl->AddRectFilled(ImVec2(c.x + r * 0.25f, c.y - r),
                                  ImVec2(c.x + r * 0.8f, c.y + r), col, 1);
                break;
            case Icon::Prev:
            case Icon::Next: {
                float s = icon == Icon::Next ? 1.f : -1.f;
                float q = r * 0.75f;
                for (int k = 0; k < 2; ++k) {
                    float x0 = c.x - s * q + s * k * q;
                    dl->AddTriangleFilled(ImVec2(x0, c.y - q), ImVec2(x0, c.y + q),
                                          ImVec2(x0 + s * q, c.y), col);
                }
                dl->AddRectFilled(ImVec2(c.x + s * q - (s > 0 ? 0 : 2.5f), c.y - q),
                                  ImVec2(c.x + s * q + (s > 0 ? 2.5f : 0), c.y + q), col);
                break;
            }
            case Icon::Shuffle: {
                float a = r * 0.9f;
                dl->AddBezierCubic(ImVec2(c.x - a, c.y - a * 0.6f), ImVec2(c.x, c.y - a * 0.6f),
                                   ImVec2(c.x, c.y + a * 0.6f), ImVec2(c.x + a, c.y + a * 0.6f), col, 1.8f);
                dl->AddBezierCubic(ImVec2(c.x - a, c.y + a * 0.6f), ImVec2(c.x, c.y + a * 0.6f),
                                   ImVec2(c.x, c.y - a * 0.6f), ImVec2(c.x + a, c.y - a * 0.6f), col, 1.8f);
                dl->AddTriangleFilled(ImVec2(c.x + a + 3, c.y - a * 0.6f), ImVec2(c.x + a - 2, c.y - a * 0.6f - 4),
                                      ImVec2(c.x + a - 2, c.y - a * 0.6f + 4), col);
                dl->AddTriangleFilled(ImVec2(c.x + a + 3, c.y + a * 0.6f), ImVec2(c.x + a - 2, c.y + a * 0.6f - 4),
                                      ImVec2(c.x + a - 2, c.y + a * 0.6f + 4), col);
                break;
            }
            case Icon::Repeat:
            case Icon::RepeatOne: {
                float a = r * 0.95f, b = r * 0.55f;
                dl->AddRect(ImVec2(c.x - a, c.y - b), ImVec2(c.x + a, c.y + b), col, 4, 0, 1.8f);
                dl->AddTriangleFilled(ImVec2(c.x + 3, c.y - b), ImVec2(c.x - 2, c.y - b - 4),
                                      ImVec2(c.x - 2, c.y - b + 4), col);
                if (icon == Icon::RepeatOne) {
                    ImVec2 ts = ImGui::CalcTextSize("1");
                    dl->AddText(ImVec2(c.x - ts.x / 2, c.y - ts.y / 2), col, "1");
                }
                break;
            }
            case Icon::Speaker: {
                float a = r * 0.6f;
                dl->AddRectFilled(ImVec2(c.x - a * 1.4f, c.y - a * 0.5f), ImVec2(c.x - a * 0.6f, c.y + a * 0.5f), col);
                dl->AddTriangleFilled(ImVec2(c.x - a * 0.6f, c.y - a * 0.5f), ImVec2(c.x + a * 0.3f, c.y - a * 1.2f),
                                      ImVec2(c.x + a * 0.3f, c.y + a * 1.2f), col);
                dl->AddTriangleFilled(ImVec2(c.x - a * 0.6f, c.y + a * 0.5f), ImVec2(c.x - a * 0.6f, c.y - a * 0.5f),
                                      ImVec2(c.x + a * 0.3f, c.y + a * 1.2f), col);
                if (playback::volume() > 0.01f)
                    dl->PathArcTo(ImVec2(c.x + a * 0.3f, c.y), a * 0.9f, -0.9f, 0.9f), dl->PathStroke(col, 0, 1.5f);
                if (playback::volume() > 0.5f)
                    dl->PathArcTo(ImVec2(c.x + a * 0.3f, c.y), a * 1.5f, -0.9f, 0.9f), dl->PathStroke(col, 0, 1.5f);
                break;
            }
        }
        return clicked;
    }

    void drawToolbar(float height) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 p0 = ImGui::GetCursorScreenPos();
        float W = ImGui::GetContentRegionAvail().x;
        ImU32 top = dark ? IM_COL32(44, 44, 48, 255) : IM_COL32(246, 246, 247, 255);
        ImU32 bot = dark ? IM_COL32(34, 34, 37, 255) : IM_COL32(228, 229, 231, 255);
        dl->AddRectFilledMultiColor(p0, ImVec2(p0.x + W, p0.y + height), top, top, bot, bot);
        dl->AddLine(ImVec2(p0.x, p0.y + height - 1), ImVec2(p0.x + W, p0.y + height - 1),
                    ImGui::GetColorU32(ImGuiCol_Border));

        // transport
        float bs = 40;
        float y = p0.y + (height - bs) / 2;
        ImGui::SetCursorScreenPos(ImVec2(p0.x + 14, y));
        bool canPlay = !rows.empty() || playback::active();
        if (iconButton("##prev", Icon::Prev, bs, false, havePlaying)) prev();
        ImGui::SameLine(0, 2);
        bool playing = playback::active() && !playback::paused();
        if (iconButton("##play", playing ? Icon::Pause : Icon::Play, bs + 8, false, canPlay)) togglePlay();
        ImGui::SameLine(0, 2);
        if (iconButton("##next", Icon::Next, bs, false, havePlaying)) next();

        // volume
        ImGui::SameLine(0, 14);
        ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x, p0.y + (height - 28) / 2));
        if (iconButton("##mute", Icon::Speaker, 28)) {
            static float saved = 0.8f;
            if (playback::volume() > 0) { saved = playback::volume(); playback::setVolume(0); }
            else playback::setVolume(saved);
        }
        ImGui::SameLine(0, 4);
        ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x, p0.y + (height - ImGui::GetFrameHeight()) / 2));
        float vol = playback::volume();
        ImGui::SetNextItemWidth(100);
        if (ImGui::SliderFloat("##vol", &vol, 0, 1, "")) playback::setVolume(vol);
        float leftEnd = ImGui::GetItemRectMax().x + 16;

        // right side: shuffle / repeat / search
        float searchW = std::clamp(W * 0.18f, 150.0f, 260.0f);
        float rightStart = p0.x + W - searchW - 14 - 2 * 32 - 10;
        ImGui::SetCursorScreenPos(ImVec2(rightStart, p0.y + (height - 32) / 2));
        if (iconButton("##shuffle", Icon::Shuffle, 32, shuffle)) setShuffle(!shuffle);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip(shuffle ? "Shuffle: on" : "Shuffle: off");
        ImGui::SameLine(0, 2);
        if (iconButton("##repeat", repeat == 2 ? Icon::RepeatOne : Icon::Repeat, 32, repeat != 0))
            repeat = (repeat + 1) % 3;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip(repeat == 0 ? "Repeat: off" : repeat == 1 ? "Repeat: all" : "Repeat: one");
        ImGui::SameLine(0, 10);
        ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x,
                                         p0.y + (height - ImGui::GetFrameHeight()) / 2));
        ImGui::SetNextItemWidth(searchW);
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_F)) ImGui::SetKeyboardFocusHere();
        if (ImGui::InputTextWithHint("##search", "Search", search, sizeof search))
            dirty = true;

        // LCD
        float lcdX0 = leftEnd, lcdX1 = rightStart - 16;
        if (lcdX1 - lcdX0 > 200) {
            float maxW = 720;
            if (lcdX1 - lcdX0 > maxW) {
                float mid = (lcdX0 + lcdX1) / 2;
                lcdX0 = mid - maxW / 2;
                lcdX1 = mid + maxW / 2;
            }
            drawLcd(ImVec2(lcdX0, p0.y + 7), ImVec2(lcdX1, p0.y + height - 8));
        }
        ImGui::SetCursorScreenPos(ImVec2(p0.x, p0.y + height));
        ImGui::Dummy(ImVec2(0, 0));
    }

    void drawLcd(ImVec2 a, ImVec2 b) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImU32 bg0 = dark ? IM_COL32(52, 54, 58, 255) : IM_COL32(250, 251, 246, 255);
        ImU32 bg1 = dark ? IM_COL32(40, 42, 45, 255) : IM_COL32(236, 238, 228, 255);
        dl->AddRectFilledMultiColor(a, b, bg0, bg0, bg1, bg1);
        dl->AddRect(a, b, ImGui::GetColorU32(ImGuiCol_Border), 5);
        float h = b.y - a.y;
        ImVec2 artA(a.x + 1, a.y + 1), artB(a.x + h - 1, b.y - 1);
        bool loading = playback::loadingToken() != 0;
        if (!havePlaying) {
            const char* t = "MusicBox";
            ImVec2 ts = fonts.bold->CalcTextSizeA(20, FLT_MAX, 0, t);
            dl->AddText(fonts.bold, 20, ImVec2((a.x + b.x - ts.x) / 2, (a.y + b.y - ts.y) / 2),
                        textDim(), t);
            return;
        }
        const Track& t = nowPlaying;
        drawArt(dl, artA, artB, t.coverId, t.album + t.artist, t.isModule(), t.format, 4);

        float x0 = artB.x + 12, x1 = b.x - 12;
        ImGui::PushClipRect(ImVec2(x0, a.y), ImVec2(x1, b.y), true);
        float cx = (x0 + x1) / 2;
        std::string line1 = t.title;
        std::string line2 = t.isModule()
            ? (t.artist.empty() ? "" : t.artist + "  \xE2\x80\x94  ") + t.format +
                  (t.modChannels ? " \xC2\xB7 " + std::to_string(t.modChannels) + " ch" : "") +
                  (t.tracker.empty() ? "" : " \xC2\xB7 " + t.tracker)
            : orUnknown(t.artist, "Unknown Artist") + "  \xE2\x80\x94  " + orUnknown(t.album, "Unknown Album");
        ImVec2 s1 = fonts.bold->CalcTextSizeA(15, FLT_MAX, 0, line1.c_str());
        ImVec2 s2 = ImGui::CalcTextSize(line2.c_str());
        dl->AddText(fonts.bold, 15, ImVec2(std::max(x0, cx - s1.x / 2), a.y + 5),
                    ImGui::GetColorU32(ImGuiCol_Text), line1.c_str());
        dl->AddText(ImVec2(std::max(x0, cx - s2.x / 2), a.y + 25), textDim(), line2.c_str());
        ImGui::PopClipRect();

        // progress
        double dur = playback::active() ? playback::duration() : t.duration;
        double pos = playback::active() ? playback::position() : 0;
        if (seeking) pos = seekFrac * dur;
        std::string el = loading ? "Loading..." : fmtTime(pos);
        std::string rem = "-" + fmtTime(dur - pos);
        float by = b.y - 13;
        ImVec2 els = ImGui::CalcTextSize(el.c_str()), rems = ImGui::CalcTextSize(rem.c_str());
        dl->AddText(ImVec2(x0, by - els.y / 2), textDim(), el.c_str());
        dl->AddText(ImVec2(x1 - rems.x, by - rems.y / 2), textDim(), rem.c_str());
        float bx0 = x0 + std::max(els.x, 64.0f) + 8, bx1 = x1 - rems.x - 8;
        if (bx1 > bx0 + 20) {
            ImGui::SetCursorScreenPos(ImVec2(bx0, by - 7));
            ImGui::InvisibleButton("##seek", ImVec2(bx1 - bx0, 14));
            bool hov = ImGui::IsItemHovered();
            if (ImGui::IsItemActive() && playback::active()) {
                seeking = true;
                seekFrac = std::clamp((ImGui::GetIO().MousePos.x - bx0) / (bx1 - bx0), 0.0f, 1.0f);
            } else if (seeking) {
                playback::seekTo(seekFrac * playback::duration());
                seeking = false;
            }
            float frac = dur > 0 ? (float)(pos / dur) : 0;
            dl->AddRectFilled(ImVec2(bx0, by - 2), ImVec2(bx1, by + 2),
                              dark ? IM_COL32(90, 92, 96, 255) : IM_COL32(205, 207, 200, 255), 2);
            dl->AddRectFilled(ImVec2(bx0, by - 2), ImVec2(bx0 + (bx1 - bx0) * frac, by + 2),
                              dark ? IM_COL32(200, 200, 205, 255) : IM_COL32(90, 90, 92, 255), 2);
            if (hov || seeking)
                dl->AddCircleFilled(ImVec2(bx0 + (bx1 - bx0) * frac, by), 5, accent());
        }
    }

    // ------------------------------------------------------------ sidebar

    bool sideItem(const char* label, bool selectedItem, const char* badge = nullptr) {
        ImGui::PushID(label);
        bool clicked = ImGui::Selectable("##item", selectedItem, 0, ImVec2(0, 22));
        ImVec2 mn = ImGui::GetItemRectMin(), mx = ImGui::GetItemRectMax();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImU32 col = selectedItem ? IM_COL32_WHITE : ImGui::GetColorU32(ImGuiCol_Text);
        dl->AddText(ImVec2(mn.x + 10, mn.y + 3), col, label);
        if (badge) {
            ImVec2 ts = ImGui::CalcTextSize(badge);
            dl->AddText(ImVec2(mx.x - ts.x - 6, mn.y + 3),
                        selectedItem ? IM_COL32(255, 255, 255, 200) : textDim(), badge);
        }
        ImGui::PopID();
        return clicked;
    }

    void sideHeader(const char* t) {
        ImGui::Dummy(ImVec2(0, 4));
        ImGui::PushFont(fonts.bold, 11.5f);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetColorU32(ImGuiCol_TextDisabled));
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 6);
        ImGui::TextUnformatted(t);
        ImGui::PopStyleColor();
        ImGui::PopFont();
    }

    void drawSidebar() {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, sidebarBg());
        ImGui::BeginChild("sidebar", ImVec2(210, 0), ImGuiChildFlags_ResizeX | ImGuiChildFlags_Borders);
        ImGui::PopStyleColor();
        sideHeader("LIBRARY");
        if (sideItem("All Items", source == Source::All)) setSource(Source::All);
        if (sideItem("Music", source == Source::Audio)) setSource(Source::Audio);
        if (sideItem("Modules", source == Source::Modules)) setSource(Source::Modules);
        sideHeader("SMART LISTS");
        if (sideItem("Recently Added", source == Source::RecentlyAdded)) setSource(Source::RecentlyAdded);
        if (sideItem("Recently Played", source == Source::RecentlyPlayed)) setSource(Source::RecentlyPlayed);
        if (sideItem("Most Played", source == Source::TopPlayed)) setSource(Source::TopPlayed);
        if (sideItem("Missing Files", source == Source::Missing)) setSource(Source::Missing);

        sideHeader("PLAYLISTS");
        for (const Playlist& pl : playlists) {
            ImGui::PushID((int)pl.id);
            std::string badge = std::to_string(pl.count);
            bool sel = source == Source::Playlist && playlistId == pl.id;
            if (renamingPlaylist == pl.id) {
                ImGui::SetNextItemWidth(-1);
                if (ImGui::IsWindowAppearing() || !ImGui::IsAnyItemActive()) ImGui::SetKeyboardFocusHere();
                if (ImGui::InputText("##rename", renameBuf, sizeof renameBuf,
                                     ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll)) {
                    if (renameBuf[0]) cat.renamePlaylist(pl.id, renameBuf);
                    renamingPlaylist = 0;
                    dirty = true;
                } else if (ImGui::IsItemDeactivated()) {
                    renamingPlaylist = 0;
                }
            } else {
                if (sideItem(pl.name.c_str(), sel, badge.c_str())) setSource(Source::Playlist, pl.id);
                if (ImGui::BeginDragDropTarget()) {
                    if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload("TRACK_IDS")) {
                        std::vector<int64_t> ids((const int64_t*)p->Data,
                                                 (const int64_t*)p->Data + p->DataSize / sizeof(int64_t));
                        cat.addToPlaylist(pl.id, ids);
                        flash("Added " + std::to_string(ids.size()) + " to \"" + pl.name + "\"");
                        dirty = true;
                    }
                    ImGui::EndDragDropTarget();
                }
                if (ImGui::BeginPopupContextItem("plctx")) {
                    if (ImGui::MenuItem("Play")) {
                        Query q; q.source = Source::Playlist; q.playlistId = pl.id;
                        playList(cat.query(q), 0);
                    }
                    if (ImGui::MenuItem("Rename")) {
                        renamingPlaylist = pl.id;
                        copyTo(renameBuf, sizeof renameBuf, pl.name);
                    }
                    if (ImGui::MenuItem("Delete Playlist")) {
                        cat.deletePlaylist(pl.id);
                        if (sel) setSource(Source::All);
                        dirty = true;
                    }
                    ImGui::EndPopup();
                }
            }
            ImGui::PopID();
        }
        ImGui::PushStyleColor(ImGuiCol_Text, textDim());
        if (sideItem("+ New Playlist", false)) wantNewPlaylist = true;
        ImGui::PopStyleColor();
        if (ImGui::BeginDragDropTarget()) {  // drop onto "New Playlist"
            if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload("TRACK_IDS")) {
                pendingAddToNew.assign((const int64_t*)p->Data,
                                       (const int64_t*)p->Data + p->DataSize / sizeof(int64_t));
                wantNewPlaylist = true;
            }
            ImGui::EndDragDropTarget();
        }

        // import buttons at the bottom
        float bh = ImGui::GetFrameHeight() * 2 + ImGui::GetStyle().ItemSpacing.y + 10;
        float avail = ImGui::GetContentRegionAvail().y;
        if (avail > bh) ImGui::Dummy(ImVec2(0, avail - bh));
        ImGui::Separator();
        if (ImGui::Button("Import Folder...", ImVec2(-1, 0))) importFolderDialog();
        if (ImGui::Button("Import File...", ImVec2(-1, 0))) importFileDialog();
        ImGui::EndChild();
    }

    // ------------------------------------------------------ column browser

    void drawBrowser() {
        int k = kind();
        ImGui::BeginChild("browser", ImVec2(0, browserHeight),
                          ImGuiChildFlags_ResizeY | ImGuiChildFlags_Borders,
                          ImGuiWindowFlags_NoScrollbar);
        browserHeight = ImGui::GetWindowHeight();
        if (ImGui::BeginTable("panes", 3, ImGuiTableFlags_BordersInnerV |
                                              ImGuiTableFlags_SizingStretchSame,
                              ImGui::GetContentRegionAvail())) {
            for (int p = 0; p < 3; ++p) {
                ImGui::TableNextColumn();
                ImGui::PushID(p);
                Facet f = panes[k][p];
                ImGui::SetNextItemWidth(-1);
                if (ImGui::BeginCombo("##facet", facetInfo(f).label)) {
                    for (int i = 0; i < (int)Facet::Count; ++i) {
                        Facet fi = (Facet)i;
                        if (!(facetInfo(fi).applies & kindMask())) continue;
                        if (k != 0 && fi == Facet::Kind) continue;
                        if (ImGui::Selectable(facetInfo(fi).label, fi == f)) {
                            panes[k][p] = fi;
                            for (int q = p; q < 3; ++q) paneSel[q].reset();
                            dirty = true;
                        }
                    }
                    ImGui::EndCombo();
                }
                ImGui::BeginChild("vals", ImVec2(0, 0));
                char allLabel[48];
                std::snprintf(allLabel, sizeof allLabel, "All (%zu)", paneVals[p].size());
                if (ImGui::Selectable(allLabel, !paneSel[p])) {
                    paneSel[p].reset();
                    for (int q = p + 1; q < 3; ++q) paneSel[q].reset();
                    dirty = true;
                }
                ImGuiListClipper clip;
                clip.Begin((int)paneVals[p].size());
                while (clip.Step())
                    for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i) {
                        const FacetValue& v = paneVals[p][i];
                        ImGui::PushID(i);
                        bool sel = paneSel[p] && *paneSel[p] == v.value;
                        std::string label = facetDisplay(f, v.value);
                        if (ImGui::Selectable(label.c_str(), sel)) {
                            paneSel[p] = v.value;
                            for (int q = p + 1; q < 3; ++q) paneSel[q].reset();
                            dirty = true;
                        }
                        // count, right-aligned
                        std::string cnt = std::to_string(v.count);
                        ImVec2 mx = ImGui::GetItemRectMax();
                        ImVec2 ts = ImGui::CalcTextSize(cnt.c_str());
                        ImGui::GetWindowDrawList()->AddText(
                            ImVec2(mx.x - ts.x - 4, ImGui::GetItemRectMin().y),
                            sel ? IM_COL32(255, 255, 255, 190) : textDim(), cnt.c_str());
                        ImGui::PopID();
                    }
                ImGui::EndChild();
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        ImGui::EndChild();
    }

    // -------------------------------------------------------- track table

    void rowClicked(const std::vector<Track>& list, int i) {
        const ImGuiIO& io = ImGui::GetIO();
        int64_t id = list[i].id;
        if (io.KeyCtrl) {
            if (!selected.erase(id)) selected.insert(id);
            anchor = i;
        } else if (io.KeyShift && anchor >= 0 && anchor < (int)list.size()) {
            selected.clear();
            for (int j = std::min(anchor, i); j <= std::max(anchor, i); ++j)
                selected.insert(list[j].id);
        } else {
            selected.clear();
            selected.insert(id);
            anchor = i;
        }
    }

    std::vector<int64_t> selectedIds(const std::vector<Track>& list) {
        std::vector<int64_t> ids;
        for (const Track& t : list) if (selected.count(t.id)) ids.push_back(t.id);
        return ids;
    }

    void trackContextMenu(const std::vector<Track>& list, int i) {
        const Track& t = list[i];
        std::vector<int64_t> ids = selectedIds(list);
        if (ImGui::MenuItem("Play")) playList(list, i);
        if (ImGui::MenuItem("Get Info", "Ctrl+I")) openInfo(t.id);
        if (ImGui::BeginMenu("Rating")) {
            for (int r = 0; r <= 5; ++r) {
                std::string lab = r ? stars(r) : "None";
                if (ImGui::MenuItem(lab.c_str(), nullptr, t.rating == r)) {
                    for (int64_t id : ids) cat.setRating(id, r);
                    dirty = true;
                }
            }
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Add to Playlist")) {
            if (ImGui::MenuItem("New Playlist...")) {
                pendingAddToNew = ids;
                wantNewPlaylist = true;
            }
            if (!playlists.empty()) ImGui::Separator();
            for (const Playlist& pl : playlists)
                if (ImGui::MenuItem(pl.name.c_str())) {
                    cat.addToPlaylist(pl.id, ids);
                    flash("Added " + std::to_string(ids.size()) + " to \"" + pl.name + "\"");
                    dirty = true;
                }
            ImGui::EndMenu();
        }
        if (source == Source::Playlist && ImGui::MenuItem("Remove from Playlist")) {
            cat.removeFromPlaylist(playlistId, ids);
            selected.clear();
            dirty = true;
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Show in File Manager"))
            SDL_OpenURL(("file://" + t.folder).c_str());
        if (ImGui::MenuItem("Re-read Tags from File")) {
            std::vector<std::string> paths;
            for (const Track& x : list) if (selected.count(x.id)) paths.push_back(x.path);
            imp.add(paths, true);
        }
        if (ImGui::MenuItem("Remove from Library...", "Del")) {
            removeIds = ids;
            wantRemove = true;
        }
    }

    // `sortable`: header clicks re-sort the query; otherwise rows keep order
    void drawTrackTable(const char* tableId, std::vector<Track>& list, bool sortable) {
        int k = kind();
        int mask = kindMask();
        std::vector<int> cols;
        for (int c = 0; c < ColCount; ++c)
            if (kCols[c].applies & mask) cols.push_back(c);

        ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
                                ImGuiTableFlags_ScrollX | ImGuiTableFlags_Resizable |
                                ImGuiTableFlags_Reorderable | ImGuiTableFlags_Hideable |
                                ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingFixedFit;
        if (sortable) flags |= ImGuiTableFlags_Sortable | ImGuiTableFlags_SortTristate;
        char id[64];
        std::snprintf(id, sizeof id, "%s_k%d", tableId, k);
        if (!ImGui::BeginTable(id, (int)cols.size(), flags)) return;
        ImGui::TableSetupScrollFreeze(0, 1);
        for (int c : cols) {
            const ColDef& cd = kCols[c];
            ImGuiTableColumnFlags cf = cd.width > 0 ? ImGuiTableColumnFlags_WidthFixed
                                                    : ImGuiTableColumnFlags_WidthStretch;
            if (cd.hideFor & (1 << k)) cf |= ImGuiTableColumnFlags_DefaultHide;
            if (cd.key == SortKey::Default || !sortable) cf |= ImGuiTableColumnFlags_NoSort;
            if (c == ColTitle) cf |= ImGuiTableColumnFlags_NoHide;
            float w = cd.width > 0 ? cd.width : (c == ColTitle ? 2.0f : 1.0f);
            ImGui::TableSetupColumn(cd.name, cf, w, (ImGuiID)c);
        }
        ImGui::TableHeadersRow();

        if (sortable) {
            // each table (one per kind) keeps its own sort spec: follow
            // whatever the visible header says
            if (ImGuiTableSortSpecs* ss = ImGui::TableGetSortSpecs()) {
                SortKey ns = SortKey::Default;
                bool na = true;
                if (ss->SpecsCount > 0) {
                    ns = kCols[ss->Specs[0].ColumnUserID].key;
                    na = ss->Specs[0].SortDirection == ImGuiSortDirection_Ascending;
                }
                if (ns != sort || na != ascending) {
                    sort = ns;
                    ascending = na;
                    dirty = true;
                }
                ss->SpecsDirty = false;
            }
        }

        const bool focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows);
        ImGuiListClipper clip;
        clip.Begin((int)list.size());
        int scrollIndex = -1;
        if (scrollToId) {
            for (int i = 0; i < (int)list.size(); ++i)
                if (list[i].id == scrollToId) { scrollIndex = i; break; }
            if (scrollIndex >= 0) clip.IncludeItemByIndex(scrollIndex);
        }
        while (clip.Step()) {
            for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i) {
                Track& t = list[i];
                ImGui::TableNextRow(0, 0);
                ImGui::PushID(i);
                bool sel = selected.count(t.id) != 0;
                bool isNow = havePlaying && t.id == nowPlaying.id;
                ImU32 textCol = sel ? IM_COL32_WHITE
                              : t.missing ? textDim()
                              : isNow ? accent()
                                      : ImGui::GetColorU32(ImGuiCol_Text);
                ImGui::PushStyleColor(ImGuiCol_Text, textCol);
                bool first = true;
                for (int c : cols) {
                    if (!ImGui::TableNextColumn()) continue;
                    if (first) {
                        first = false;
                        if (ImGui::Selectable("##row", sel,
                                              ImGuiSelectableFlags_SpanAllColumns |
                                                  ImGuiSelectableFlags_AllowDoubleClick |
                                                  ImGuiSelectableFlags_AllowOverlap,
                                              ImVec2(0, 0))) {
                            rowClicked(list, i);
                            if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) playList(list, i);
                        }
                        if (ImGui::IsItemClicked(ImGuiMouseButton_Right) && !sel) {
                            selected.clear();
                            selected.insert(t.id);
                            anchor = i;
                        }
                        if (ImGui::BeginPopupContextItem("ctx")) {
                            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_Text]);
                            trackContextMenu(list, i);
                            ImGui::PopStyleColor();
                            ImGui::EndPopup();
                        }
                        if (ImGui::BeginDragDropSource()) {
                            if (!sel) { selected.clear(); selected.insert(t.id); }
                            std::vector<int64_t> ids = selectedIds(list);
                            ImGui::SetDragDropPayload("TRACK_IDS", ids.data(), ids.size() * sizeof(int64_t));
                            ImGui::Text("%zu item%s", ids.size(), ids.size() == 1 ? "" : "s");
                            ImGui::EndDragDropSource();
                        }
                        ImGui::SameLine(0, 0);
                    }
                    drawCell(c, t, isNow);
                }
                ImGui::PopStyleColor();
                ImGui::PopID();
            }
        }
        if (scrollIndex >= 0) {
            ImGui::SetScrollY(std::max(0.0f, scrollIndex * ImGui::GetTextLineHeightWithSpacing() -
                                                 ImGui::GetWindowHeight() * 0.4f));
            scrollToId = 0;
        }
        ImGui::EndTable();

        // keyboard: Enter plays, Del removes, arrows move the selection
        if (focused && !ImGui::GetIO().WantTextInput && !list.empty()) {
            if (ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter))
                playSelected();
            if (ImGui::IsKeyPressed(ImGuiKey_Delete) && !selected.empty()) {
                removeIds = selectedIds(list);
                wantRemove = true;
            }
            int dir = ImGui::IsKeyPressed(ImGuiKey_DownArrow) ? 1
                    : ImGui::IsKeyPressed(ImGuiKey_UpArrow) ? -1 : 0;
            if (dir) {
                int i = std::clamp(anchor + dir, 0, (int)list.size() - 1);
                selected.clear();
                selected.insert(list[i].id);
                anchor = i;
                scrollToId = list[i].id;
            }
            if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_A))
                for (auto& t : list) selected.insert(t.id);
            if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_I) && anchor >= 0 &&
                anchor < (int)list.size())
                openInfo(list[anchor].id);
        }
    }

    void drawCell(int c, const Track& t, bool isNow) {
        char buf[64];
        switch (c) {
            case ColTrackNo:
                if (t.trackNo) ImGui::Text("%d", t.trackNo);
                break;
            case ColTitle:
                if (isNow) {
                    ImGui::TextUnformatted(playback::paused() ? "\xE2\x9D\x9A\xE2\x9D\x9A " : "\xE2\x96\xB6 ");
                    ImGui::SameLine(0, 0);
                }
                if (t.missing) { ImGui::TextUnformatted("! "); ImGui::SameLine(0, 0); }
                ImGui::TextUnformatted(t.title.c_str());
                break;
            case ColTime:       ImGui::TextUnformatted(fmtTime(t.duration).c_str()); break;
            case ColArtist:     ImGui::TextUnformatted(t.artist.c_str()); break;
            case ColAlbum:      ImGui::TextUnformatted(t.album.c_str()); break;
            case ColAlbumArtist:ImGui::TextUnformatted(t.albumArtist.c_str()); break;
            case ColGenre:      ImGui::TextUnformatted(t.genre.c_str()); break;
            case ColYear:       if (t.year) ImGui::Text("%d", t.year); break;
            case ColComposer:   ImGui::TextUnformatted(t.composer.c_str()); break;
            case ColFormat:     ImGui::TextUnformatted(t.format.c_str()); break;
            case ColTracker:    ImGui::TextUnformatted(t.tracker.c_str()); break;
            case ColChannels:   if (t.modChannels) ImGui::Text("%d", t.modChannels); break;
            case ColPatterns:   if (t.modPatterns) ImGui::Text("%d", t.modPatterns); break;
            case ColInstruments:
                if (t.modInstruments || t.modSamples)
                    ImGui::Text("%d", t.modInstruments ? t.modInstruments : t.modSamples);
                break;
            case ColBitrate:
                if (t.bitrate) { std::snprintf(buf, sizeof buf, "%d kbps", t.bitrate); ImGui::TextUnformatted(buf); }
                break;
            case ColSampleRate:
                if (t.sampleRate) { std::snprintf(buf, sizeof buf, "%.1f kHz", t.sampleRate / 1000.0); ImGui::TextUnformatted(buf); }
                break;
            case ColPlays:      if (t.playCount) ImGui::Text("%d", t.playCount); break;
            case ColRating:
                if (t.rating) ImGui::TextUnformatted(stars(t.rating).c_str());
                break;
            case ColAdded:      ImGui::TextUnformatted(fmtDate(t.addedAt).c_str()); break;
            case ColLastPlayed: ImGui::TextUnformatted(fmtDate(t.lastPlayed).c_str()); break;
            case ColFolder:     ImGui::TextUnformatted(t.folder.c_str()); break;
        }
    }

    // -------------------------------------------------------- albums grid

    void openAlbumPage(const AlbumEntry& a) {
        openAlbum = a;
        albumOpen = true;
        selected.clear();
        anchor = -1;
        loadAlbumRows();
    }

    void drawAlbumGrid() {
        ImGui::BeginChild("grid", ImVec2(0, 0), 0, 0);
        float avail = ImGui::GetContentRegionAvail().x;
        float pad = 18;
        float tile = gridSize;
        int perRow = std::max(1, (int)((avail - pad) / (tile + pad)));
        // spread leftover space evenly
        float gap = (avail - perRow * tile) / (perRow + 1);
        float textH = ImGui::GetTextLineHeight() * 2 + 10;
        float rowH = tile + textH + 12;
        int nRows = ((int)albumList.size() + perRow - 1) / perRow;

        ImGuiListClipper clip;
        clip.Begin(nRows, rowH);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        while (clip.Step()) {
            for (int r = clip.DisplayStart; r < clip.DisplayEnd; ++r) {
                ImVec2 rowPos = ImGui::GetCursorScreenPos();
                for (int c = 0; c < perRow; ++c) {
                    int i = r * perRow + c;
                    if (i >= (int)albumList.size()) break;
                    const AlbumEntry& a = albumList[i];
                    ImVec2 p0(rowPos.x + gap + c * (tile + gap), rowPos.y + 12);
                    ImVec2 p1(p0.x + tile, p0.y + tile);
                    ImGui::SetCursorScreenPos(p0);
                    ImGui::PushID(i);
                    ImGui::InvisibleButton("tile", ImVec2(tile, tile + textH));
                    bool hov = ImGui::IsItemHovered();
                    bool isModule = a.kind == "module";
                    // shadow + art
                    dl->AddRectFilled(ImVec2(p0.x + 2, p0.y + 3), ImVec2(p1.x + 2, p1.y + 3),
                                      IM_COL32(0, 0, 0, dark ? 90 : 40), 5);
                    drawArt(dl, p0, p1, a.coverId, a.album + a.artist, isModule, a.format, 5);
                    // play button on hover
                    bool playHit = false;
                    if (hov) {
                        dl->AddRectFilled(p0, p1, IM_COL32(0, 0, 0, 40), 5);
                        ImVec2 pc(p0.x + 24, p1.y - 24);
                        ImVec2 m = ImGui::GetIO().MousePos;
                        float dx = m.x - pc.x, dy = m.y - pc.y;
                        playHit = dx * dx + dy * dy < 17 * 17;
                        dl->AddCircleFilled(pc, 17, playHit ? accent() : IM_COL32(20, 20, 20, 190));
                        dl->AddTriangleFilled(ImVec2(pc.x - 5, pc.y - 7), ImVec2(pc.x - 5, pc.y + 7),
                                              ImVec2(pc.x + 8, pc.y), IM_COL32_WHITE);
                    }
                    if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
                        if (playHit) {
                            openAlbumPage(a);
                            playList(albumRows, 0);
                            albumOpen = false;
                        } else {
                            openAlbumPage(a);
                        }
                    }
                    if (ImGui::BeginPopupContextItem("albumctx")) {
                        if (ImGui::MenuItem("Play Album")) {
                            openAlbumPage(a);
                            playList(albumRows, 0);
                            albumOpen = false;
                        }
                        if (ImGui::MenuItem("Open")) openAlbumPage(a);
                        ImGui::EndPopup();
                    }
                    // captions
                    ImGui::PushClipRect(ImVec2(p0.x, p1.y), ImVec2(p1.x, p1.y + textH), true);
                    std::string al = orUnknown(a.album, "Unknown Album");
                    dl->AddText(fonts.bold, ImGui::GetFontSize(), ImVec2(p0.x, p1.y + 6),
                                ImGui::GetColorU32(ImGuiCol_Text), al.c_str());
                    std::string sub = isModule
                        ? std::to_string(a.tracks) + (a.tracks == 1 ? " module" : " modules")
                        : orUnknown(a.artist, "Unknown Artist");
                    dl->AddText(ImVec2(p0.x, p1.y + 8 + ImGui::GetTextLineHeight()), textDim(), sub.c_str());
                    ImGui::PopClipRect();
                    if (hov) {
                        ImGui::BeginTooltip();
                        ImGui::PushFont(fonts.bold, 0);
                        ImGui::TextUnformatted(al.c_str());
                        ImGui::PopFont();
                        ImGui::TextUnformatted(orUnknown(a.artist, "Unknown Artist").c_str());
                        ImGui::TextDisabled("%d track%s, %s%s%s", a.tracks, a.tracks == 1 ? "" : "s",
                                            fmtLongDuration(a.duration).c_str(),
                                            a.year ? ", " : "", a.year ? std::to_string(a.year).c_str() : "");
                        ImGui::EndTooltip();
                    }
                    ImGui::PopID();
                }
                ImGui::SetCursorScreenPos(rowPos);
                ImGui::Dummy(ImVec2(avail, rowH));
            }
        }
        if (albumList.empty()) ImGui::TextDisabled("  No albums match.");
        ImGui::EndChild();
    }

    void drawAlbumPage() {
        const AlbumEntry& a = openAlbum;
        if (ImGui::Button("< Albums")) { albumOpen = false; return; }
        ImGui::Dummy(ImVec2(0, 4));
        float art = 210;
        ImVec2 p0 = ImGui::GetCursorScreenPos();
        p0.x += 10;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        drawArt(dl, p0, ImVec2(p0.x + art, p0.y + art), a.coverId, a.album + a.artist,
                a.kind == "module", a.format, 6);
        ImGui::SetCursorScreenPos(ImVec2(p0.x + art + 24, p0.y + 6));
        ImGui::BeginGroup();
        ImGui::PushFont(fonts.bold, 26);
        ImGui::TextUnformatted(orUnknown(a.album, "Unknown Album").c_str());
        ImGui::PopFont();
        ImGui::PushFont(nullptr, 18);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(accent()));
        ImGui::TextUnformatted(orUnknown(a.artist, "Unknown Artist").c_str());
        ImGui::PopStyleColor();
        ImGui::PopFont();
        std::string genre;
        for (auto& t : albumRows) if (!t.genre.empty()) { genre = t.genre; break; }
        ImGui::TextDisabled("%s%s%s%d %s, %s", genre.c_str(), genre.empty() ? "" : " \xC2\xB7 ",
                            a.year ? (std::to_string(a.year) + " \xC2\xB7 ").c_str() : "",
                            (int)albumRows.size(), a.kind == "module" ? "modules" : "songs",
                            fmtLongDuration(a.duration).c_str());
        ImGui::Dummy(ImVec2(0, 8));
        if (ImGui::Button("  \xE2\x96\xB6 Play  ")) playList(albumRows, 0);
        ImGui::SameLine();
        if (ImGui::Button("Shuffle")) {
            bool s = shuffle;
            shuffle = true;
            playList(albumRows, (int)(SDL_GetTicks() % std::max<size_t>(1, albumRows.size())));
            shuffle = s;
        }
        ImGui::EndGroup();
        ImGui::SetCursorScreenPos(ImVec2(p0.x - 10, p0.y + art + 14));
        drawTrackTable("album", albumRows, false);
    }

    // --------------------------------------------------------- now playing

    void drawSpectrum(ImVec2 a, ImVec2 b) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const int N = 2048;
        static float buf[N];
        int n = playback::active() && !playback::paused() ? playback::visSamples(buf, N) : 0;
        int rate = std::max(8000, playback::sampleRate());
        const int nb = 48;
        for (int k = 0; k < nb; ++k) {
            float target = 0;
            if (n == N) {
                // Goertzel at a log-spaced band centre, Hann windowed
                double f = 40.0 * std::pow(16000.0 / 40.0, (double)k / (nb - 1));
                double w = 2 * M_PI * f / rate, cw = 2 * std::cos(w);
                double s1 = 0, s2 = 0;
                for (int i = 0; i < N; ++i) {
                    double win = 0.5 - 0.5 * std::cos(2 * M_PI * i / (N - 1));
                    double s0 = buf[i] * win + cw * s1 - s2;
                    s2 = s1;
                    s1 = s0;
                }
                double mag = std::sqrt(std::max(0.0, s1 * s1 + s2 * s2 - cw * s1 * s2)) / (N / 4);
                target = (float)std::clamp((20 * std::log10(mag + 1e-9) + 60) / 60, 0.0, 1.0);
            }
            bands[k] = std::max(target, bands[k] - 0.025f);
        }
        float bw = (b.x - a.x) / nb;
        for (int k = 0; k < nb; ++k) {
            float h = bands[k] * (b.y - a.y);
            ImVec2 q0(a.x + k * bw + 1, b.y - h), q1(a.x + (k + 1) * bw - 1, b.y);
            dl->AddRectFilledMultiColor(q0, q1, accent(), accent(),
                                        IM_COL32(110, 80, 230, 255), IM_COL32(110, 80, 230, 255));
        }
    }

    void drawPatternView(ImVec2 size) {
        int nch = playback::trackerChannels();
        playback::TrackerState st;
        if (!nch || !playback::trackerState(st)) {
            ImGui::TextDisabled("Pattern data needs libopenmpt.");
            return;
        }
        ImGui::PushFont(fonts.mono, 0);
        float lh = ImGui::GetTextLineHeight();
        float cw = ImGui::CalcTextSize("C").x;
        float cellW = cw * 14 + 10, rowNumW = cw * 4;
        ImGui::BeginChild("pattern", size, ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 o = ImGui::GetCursorScreenPos();
        float h = ImGui::GetContentRegionAvail().y;
        int visible = std::max(3, (int)(h / lh));
        int half = visible / 2;
        ImGui::Dummy(ImVec2(rowNumW + nch * cellW, h - 4));
        float cy = o.y + half * lh;
        ImU32 hl = dark ? IM_COL32(70, 90, 140, 160) : IM_COL32(190, 210, 250, 200);
        dl->AddRectFilled(ImVec2(o.x - 4, cy), ImVec2(o.x + rowNumW + nch * cellW, cy + lh), hl);
        ImU32 cNote = ImGui::GetColorU32(ImGuiCol_Text);
        ImU32 cIns = dark ? IM_COL32(110, 200, 230, 255) : IM_COL32(20, 120, 160, 255);
        ImU32 cVol = dark ? IM_COL32(130, 210, 120, 255) : IM_COL32(40, 140, 40, 255);
        ImU32 cFx = dark ? IM_COL32(240, 170, 90, 255) : IM_COL32(190, 100, 20, 255);
        for (int i = -half; i <= half; ++i) {
            int row = st.row + i;
            if (row < 0 || row >= st.numRows) continue;
            float y = cy + i * lh;
            char rn[16];
            std::snprintf(rn, sizeof rn, "%02X", row);
            dl->AddText(ImVec2(o.x, y), (row % 4 == 0) ? accent() : textDim(), rn);
            for (int ch = 0; ch < nch; ++ch) {
                float x = o.x + rowNumW + ch * cellW;
                if (x > o.x + ImGui::GetWindowWidth() + ImGui::GetScrollX()) break;
                std::string cell = playback::trackerCell(st.pattern, row, ch, 14);
                if (cell.size() < 14) cell.resize(14, ' ');
                // "C-5 01 v64 A0F" → note / instrument / volume / effect
                dl->AddText(ImVec2(x, y), cNote, cell.c_str(), cell.c_str() + 3);
                dl->AddText(ImVec2(x + cw * 4, y), cIns, cell.c_str() + 4, cell.c_str() + 6);
                dl->AddText(ImVec2(x + cw * 7, y), cVol, cell.c_str() + 7, cell.c_str() + 10);
                dl->AddText(ImVec2(x + cw * 11, y), cFx, cell.c_str() + 11, cell.c_str() + 14);
            }
        }
        for (int ch = 1; ch < nch; ++ch) {
            float x = o.x + rowNumW + ch * cellW - 6;
            dl->AddLine(ImVec2(x, o.y), ImVec2(x, o.y + h), ImGui::GetColorU32(ImGuiCol_Border));
        }
        ImGui::EndChild();
        ImGui::PopFont();
    }

    void drawNowPlaying() {
        if (!havePlaying) {
            ImGui::Dummy(ImVec2(0, 40));
            ImGui::TextDisabled("   Nothing is playing. Double-click a song to start.");
            return;
        }
        const Track& t = nowPlaying;
        ImGui::BeginChild("np", ImVec2(0, 0), 0, 0);
        ImVec2 avail = ImGui::GetContentRegionAvail();
        float art = std::clamp(std::min(avail.x * 0.32f, avail.y * 0.55f), 160.0f, 420.0f);
        ImVec2 p0 = ImGui::GetCursorScreenPos();
        p0.x += 24;
        p0.y += 20;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(ImVec2(p0.x + 4, p0.y + 6), ImVec2(p0.x + art + 4, p0.y + art + 6),
                          IM_COL32(0, 0, 0, dark ? 110 : 50), 8);
        drawArt(dl, p0, ImVec2(p0.x + art, p0.y + art), t.coverId, t.album + t.artist,
                t.isModule(), t.format, 8);

        ImGui::SetCursorScreenPos(ImVec2(p0.x + art + 32, p0.y));
        ImGui::BeginGroup();
        ImGui::PushFont(fonts.bold, 30);
        ImGui::TextUnformatted(t.title.c_str());
        ImGui::PopFont();
        ImGui::PushFont(nullptr, 19);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(accent()));
        if (!t.artist.empty() || !t.isModule())
            ImGui::TextUnformatted(orUnknown(t.artist, "Unknown Artist").c_str());
        ImGui::PopStyleColor();
        ImGui::TextUnformatted(orUnknown(t.album, "Unknown Album").c_str());
        ImGui::PopFont();
        ImGui::Dummy(ImVec2(0, 6));
        if (t.isModule()) {
            ImGui::TextDisabled("%s", t.formatLong.empty() ? t.format.c_str() : t.formatLong.c_str());
            ImGui::TextDisabled("%s%s%d channels \xC2\xB7 %d patterns \xC2\xB7 %d orders \xC2\xB7 %d %s",
                                t.tracker.c_str(), t.tracker.empty() ? "" : " \xC2\xB7 ",
                                t.modChannels, t.modPatterns, t.modOrders,
                                t.modInstruments ? t.modInstruments : t.modSamples,
                                t.modInstruments ? "instruments" : "samples");
            playback::TrackerState st;
            if (playback::trackerState(st))
                ImGui::TextDisabled("Order %02X/%02X  Pattern %02X  Row %02X  Speed %d  BPM %d",
                                    st.order, std::max(0, t.modOrders - 1), st.pattern, st.row,
                                    st.speed, st.tempo);
        } else {
            std::string line;
            if (!t.genre.empty()) line += t.genre + " \xC2\xB7 ";
            if (t.year) line += std::to_string(t.year) + " \xC2\xB7 ";
            line += t.format;
            if (t.bitrate) line += " \xC2\xB7 " + std::to_string(t.bitrate) + " kbps";
            if (t.sampleRate) line += " \xC2\xB7 " + std::to_string(t.sampleRate) + " Hz";
            ImGui::TextDisabled("%s", line.c_str());
            if (!t.composer.empty()) ImGui::TextDisabled("Composer: %s", t.composer.c_str());
        }
        ImGui::TextDisabled("Played %d time%s%s", t.playCount, t.playCount == 1 ? "" : "s",
                            t.rating ? ("  " + stars(t.rating)).c_str() : "");
        ImGui::EndGroup();

        float specTop = p0.y + art - 110;
        float specX0 = p0.x + art + 32;
        float specX1 = p0.x + avail.x - 48;
        if (specX1 - specX0 > 100 && specTop > ImGui::GetItemRectMax().y + 8)
            drawSpectrum(ImVec2(specX0, specTop), ImVec2(specX1, p0.y + art));

        ImGui::SetCursorScreenPos(ImVec2(p0.x, p0.y + art + 24));
        ImGui::Dummy(ImVec2(0, 0));
        ImGui::SetCursorScreenPos(ImVec2(p0.x, p0.y + art + 24));
        float restH = ImGui::GetContentRegionAvail().y - 10;
        if (t.isModule() && restH > 80) {
            const auto& ins = playback::trackerInstruments();
            float listW = std::min(300.0f, avail.x * 0.3f);
            drawPatternView(ImVec2(avail.x - listW - 60, restH));
            ImGui::SameLine();
            ImGui::BeginChild("instr", ImVec2(listW, restH), ImGuiChildFlags_Borders);
            ImGui::PushFont(fonts.mono, 0);
            for (size_t i = 0; i < ins.size(); ++i)
                ImGui::Text("%02zX %s", i + 1, ins[i].c_str());
            ImGui::PopFont();
            ImGui::EndChild();
        }
        ImGui::EndChild();
    }

    // ------------------------------------------------------------ dialogs

    void openInfo(int64_t id) {
        if (!cat.get(id, info)) return;
        copyTo(fTitle, sizeof fTitle, info.title);
        copyTo(fArtist, sizeof fArtist, info.artist);
        copyTo(fAlbum, sizeof fAlbum, info.album);
        copyTo(fAlbumArtist, sizeof fAlbumArtist, info.albumArtist);
        copyTo(fGenre, sizeof fGenre, info.genre);
        copyTo(fComposer, sizeof fComposer, info.composer);
        fYear = info.year;
        fTrack = info.trackNo;
        fDisc = info.discNo;
        fRating = info.rating;
        infoOpen = true;
        ImGui::SetWindowFocus("Get Info");
    }

    void field(const char* label, char* buf, size_t n) {
        ImGui::TextDisabled("%s", label);
        ImGui::SameLine(110);
        ImGui::SetNextItemWidth(-1);
        ImGui::PushID(label);
        ImGui::InputText("##f", buf, n);
        ImGui::PopID();
    }

    void kv(const char* k, const std::string& v) {
        if (v.empty()) return;
        ImGui::TextDisabled("%s", k);
        ImGui::SameLine(130);
        ImGui::TextWrapped("%s", v.c_str());
    }

    void drawInfo() {
        if (!infoOpen) return;
        ImGui::SetNextWindowSize(ImVec2(560, 520), ImGuiCond_FirstUseEver);
        ImVec2 c = ImGui::GetMainViewport()->GetCenter();
        ImGui::SetNextWindowPos(c, ImGuiCond_FirstUseEver, ImVec2(0.5f, 0.5f));
        if (!ImGui::Begin("Get Info", &infoOpen, ImGuiWindowFlags_NoCollapse)) {
            ImGui::End();
            return;
        }
        Track& t = info;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 p = ImGui::GetCursorScreenPos();
        drawArt(dl, p, ImVec2(p.x + 84, p.y + 84), t.coverId, t.album + t.artist, t.isModule(), t.format);
        ImGui::SetCursorScreenPos(ImVec2(p.x + 96, p.y + 6));
        ImGui::BeginGroup();
        ImGui::PushFont(fonts.bold, 18);
        ImGui::TextUnformatted(t.title.c_str());
        ImGui::PopFont();
        ImGui::TextUnformatted(orUnknown(t.artist, t.isModule() ? "" : "Unknown Artist").c_str());
        ImGui::TextDisabled("%s", t.album.c_str());
        ImGui::EndGroup();
        ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + 94));

        if (ImGui::BeginTabBar("infotabs")) {
            if (ImGui::BeginTabItem("Details")) {
                field("Title", fTitle, sizeof fTitle);
                field("Artist", fArtist, sizeof fArtist);
                field("Album", fAlbum, sizeof fAlbum);
                if (!t.isModule()) field("Album Artist", fAlbumArtist, sizeof fAlbumArtist);
                field("Genre", fGenre, sizeof fGenre);
                if (!t.isModule()) field("Composer", fComposer, sizeof fComposer);
                ImGui::TextDisabled("Year");
                ImGui::SameLine(110);
                ImGui::SetNextItemWidth(90);
                ImGui::InputInt("##year", &fYear, 0);
                if (!t.isModule()) {
                    ImGui::SameLine();
                    ImGui::TextDisabled("Track");
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(60);
                    ImGui::InputInt("##track", &fTrack, 0);
                    ImGui::SameLine();
                    ImGui::TextDisabled("Disc");
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(60);
                    ImGui::InputInt("##disc", &fDisc, 0);
                }
                ImGui::TextDisabled("Rating");
                ImGui::SameLine(110);
                for (int r = 1; r <= 5; ++r) {
                    ImGui::PushID(r);
                    ImGui::PushStyleColor(ImGuiCol_Text, r <= fRating
                                                             ? ImGui::ColorConvertU32ToFloat4(accent())
                                                             : ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
                    if (ImGui::SmallButton(r <= fRating ? "\xE2\x98\x85" : "\xE2\x98\x86"))
                        fRating = (fRating == r) ? 0 : r;
                    ImGui::PopStyleColor();
                    ImGui::PopID();
                    ImGui::SameLine(0, 2);
                }
                ImGui::NewLine();
                ImGui::Dummy(ImVec2(0, 4));
                ImGui::TextDisabled("Edits are stored in the library only; the file is not modified.");
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("File")) {
                kv("Path", t.path);
                kv("Kind", t.isModule() ? "Tracker module" : "Audio file");
                kv("Format", t.formatLong.empty() ? t.format : t.formatLong);
                kv("Size", fmtSize(t.fileSize));
                kv("Duration", fmtTime(t.duration));
                if (!t.isModule()) {
                    if (t.bitrate) kv("Bit rate", std::to_string(t.bitrate) + " kbps");
                    if (t.sampleRate) kv("Sample rate", std::to_string(t.sampleRate) + " Hz");
                    if (t.channels) kv("Channels", t.channels == 1 ? "Mono" : t.channels == 2 ? "Stereo" : std::to_string(t.channels));
                }
                kv("Date added", fmtDate(t.addedAt));
                kv("Last played", fmtDate(t.lastPlayed));
                kv("Play count", std::to_string(t.playCount));
                if (t.missing) kv("Status", "File not found");
                ImGui::EndTabItem();
            }
            if (t.isModule() && ImGui::BeginTabItem("Module")) {
                kv("Tracker", t.tracker);
                kv("Channels", std::to_string(t.modChannels));
                kv("Patterns", std::to_string(t.modPatterns));
                kv("Orders", std::to_string(t.modOrders));
                if (t.modInstruments) kv("Instruments", std::to_string(t.modInstruments));
                kv("Samples", std::to_string(t.modSamples));
                if (t.modSubsongs > 1) kv("Subsongs", std::to_string(t.modSubsongs));
                ImGui::SeparatorText(t.modInstruments ? "Instrument names" : "Sample names");
                ImGui::PushFont(fonts.mono, 0);
                ImGui::BeginChild("names", ImVec2(0, t.message.empty() ? 0 : 160), ImGuiChildFlags_Borders);
                int i = 1;
                size_t s = 0;
                while (s <= t.sampleNames.size()) {
                    size_t e = t.sampleNames.find('\n', s);
                    if (e == std::string::npos) e = t.sampleNames.size();
                    ImGui::Text("%02X %s", i++, t.sampleNames.substr(s, e - s).c_str());
                    s = e + 1;
                }
                ImGui::EndChild();
                if (!t.message.empty()) {
                    ImGui::SeparatorText("Song message");
                    ImGui::BeginChild("msg", ImVec2(0, 0), ImGuiChildFlags_Borders);
                    ImGui::TextUnformatted(t.message.c_str());
                    ImGui::EndChild();
                }
                ImGui::PopFont();
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
        float bw = 90;
        ImGui::SetCursorPosY(std::max(ImGui::GetCursorPosY(),
                                      ImGui::GetWindowHeight() - ImGui::GetFrameHeightWithSpacing() - 8));
        ImGui::SetCursorPosX(ImGui::GetWindowWidth() - 2 * bw - 24);
        if (ImGui::Button("Cancel", ImVec2(bw, 0))) infoOpen = false;
        ImGui::SameLine();
        if (ImGui::Button("OK", ImVec2(bw, 0))) {
            t.title = fTitle; t.artist = fArtist; t.album = fAlbum;
            t.albumArtist = fAlbumArtist; t.genre = fGenre; t.composer = fComposer;
            t.year = fYear; t.trackNo = fTrack; t.discNo = fDisc; t.rating = fRating;
            cat.updateTags(t);
            infoOpen = false;
            dirty = true;
        }
        ImGui::End();
    }

    void drawModals() {
        if (wantNewPlaylist) { ImGui::OpenPopup("New Playlist"); wantNewPlaylist = false; newPlaylistName[0] = 0; }
        if (ImGui::BeginPopupModal("New Playlist", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("Name:");
            if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
            ImGui::SetNextItemWidth(280);
            bool enter = ImGui::InputText("##name", newPlaylistName, sizeof newPlaylistName,
                                          ImGuiInputTextFlags_EnterReturnsTrue);
            if ((ImGui::Button("Create", ImVec2(120, 0)) || enter) && newPlaylistName[0]) {
                int64_t id = cat.createPlaylist(newPlaylistName);
                if (!pendingAddToNew.empty()) cat.addToPlaylist(id, pendingAddToNew);
                pendingAddToNew.clear();
                setSource(Source::Playlist, id);
                dirty = true;
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(120, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
                pendingAddToNew.clear();
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }

        if (wantRemove) { ImGui::OpenPopup("Remove from Library"); wantRemove = false; }
        if (ImGui::BeginPopupModal("Remove from Library", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("Remove %zu item%s from the library?", removeIds.size(), removeIds.size() == 1 ? "" : "s");
            ImGui::TextDisabled("The files on disk are not touched.");
            if (ImGui::Button("Remove", ImVec2(120, 0))) {
                cat.remove(removeIds);
                for (int64_t id : removeIds) selected.erase(id);
                removeIds.clear();
                dirty = true;
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(120, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
                removeIds.clear();
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }

        if (wantImportPath) { ImGui::OpenPopup("Import Path"); wantImportPath = false; }
        if (ImGui::BeginPopupModal("Import Path", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("File or folder to import (folders are scanned recursively):");
            if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
            ImGui::SetNextItemWidth(520);
            bool enter = ImGui::InputText("##path", importPathBuf, sizeof importPathBuf,
                                          ImGuiInputTextFlags_EnterReturnsTrue);
            std::string p = importPathBuf;
            if (!p.empty() && p[0] == '~')
                if (const char* home = SDL_getenv("HOME")) p = home + p.substr(1);
            std::error_code ec;
            bool ok = !p.empty() && fs::exists(p, ec);
            if (!p.empty() && !ok) ImGui::TextColored(ImVec4(0.9f, 0.3f, 0.3f, 1), "Not found");
            ImGui::BeginDisabled(!ok);
            if (ImGui::Button("Import", ImVec2(120, 0)) || (enter && ok)) {
                importPaths({p});
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(120, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape))
                ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }

        if (showErrors) {
            ImGui::SetNextWindowSize(ImVec2(700, 360), ImGuiCond_FirstUseEver);
            if (ImGui::Begin("Import Errors", &showErrors)) {
                Importer::Status st = imp.status();
                for (auto& e : st.errors) ImGui::TextWrapped("%s", e.c_str());
                if (st.errors.empty()) ImGui::TextDisabled("No errors.");
            }
            ImGui::End();
        }

        if (showAbout) { ImGui::OpenPopup("About MusicBox"); showAbout = false; }
        if (ImGui::BeginPopupModal("About MusicBox", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::PushFont(fonts.bold, 20);
            ImGui::TextUnformatted("MusicBox");
            ImGui::PopFont();
            ImGui::TextUnformatted("MP3 / M4A / WAV and tracker modules (MOD, XM, S3M, IT...)");
            ImGui::TextDisabled("Library: %s", cat.path().c_str());
            ImGui::TextDisabled("%d tracks", libraryCount);
            if (ImGui::Button("Close", ImVec2(120, 0))) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
    }

    // ------------------------------------------------------------ menu bar

    void drawMenu() {
        if (!ImGui::BeginMainMenuBar()) return;
        if (ImGui::BeginMenu("File")) {
            if (ImGui::MenuItem("Import Folder...", "Ctrl+Shift+O")) importFolderDialog();
            if (ImGui::MenuItem("Import File...", "Ctrl+O")) importFileDialog();
            if (ImGui::MenuItem("Import Path...")) wantImportPath = true;
            ImGui::Separator();
            if (ImGui::MenuItem("New Playlist", "Ctrl+N")) wantNewPlaylist = true;
            ImGui::Separator();
            if (ImGui::MenuItem("Check for Missing Files")) {
                int n = cat.refreshMissing();
                flash(std::to_string(n) + " missing file" + (n == 1 ? "" : "s"));
                dirty = true;
            }
            if (ImGui::MenuItem("Show Import Errors")) showErrors = true;
            ImGui::Separator();
            if (ImGui::MenuItem("Quit", "Ctrl+Q")) quit = true;
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("View")) {
            if (ImGui::MenuItem("Songs", "Ctrl+1", view == View::Songs)) setViewImpl(View::Songs);
            if (ImGui::MenuItem("Albums", "Ctrl+2", view == View::Albums)) setViewImpl(View::Albums);
            if (ImGui::MenuItem("Now Playing", "Ctrl+3", view == View::NowPlaying)) setViewImpl(View::NowPlaying);
            ImGui::Separator();
            if (ImGui::MenuItem("Column Browser", "Ctrl+B", browserOn)) { browserOn = !browserOn; dirty = true; }
            if (ImGui::MenuItem("Dark Appearance", nullptr, dark)) { dark = !dark; applyTheme(); }
            ImGui::SetNextItemWidth(140);
            ImGui::SliderFloat("Album size", &gridSize, 110, 280, "%.0f px");
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Controls")) {
            if (ImGui::MenuItem(playback::active() && !playback::paused() ? "Pause" : "Play", "Space")) togglePlay();
            if (ImGui::MenuItem("Next", "Ctrl+Right", false, havePlaying)) next();
            if (ImGui::MenuItem("Previous", "Ctrl+Left", false, havePlaying)) prev();
            if (ImGui::MenuItem("Stop", nullptr, false, havePlaying)) stopPlayback();
            if (ImGui::MenuItem("Go to Current Song", "Ctrl+L", false, havePlaying)) revealPlaying();
            ImGui::Separator();
            if (ImGui::MenuItem("Shuffle", nullptr, shuffle)) setShuffle(!shuffle);
            if (ImGui::BeginMenu("Repeat")) {
                if (ImGui::MenuItem("Off", nullptr, repeat == 0)) repeat = 0;
                if (ImGui::MenuItem("All", nullptr, repeat == 1)) repeat = 1;
                if (ImGui::MenuItem("One", nullptr, repeat == 2)) repeat = 2;
                ImGui::EndMenu();
            }
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Help")) {
            if (ImGui::MenuItem("About MusicBox")) showAbout = true;
            ImGui::EndMenu();
        }
        ImGui::EndMainMenuBar();
    }

    void setViewImpl(View v) {
        view = v;
        albumOpen = false;
        dirty = true;
    }

    void revealPlaying() {
        if (!havePlaying) return;
        if (view == View::NowPlaying) view = View::Songs;
        albumOpen = false;
        bool inList = false;
        for (auto& t : rows) inList |= t.id == nowPlaying.id;
        if (!inList) {  // widen the view until it shows up
            setSource(nowPlaying.isModule() ? Source::Modules : Source::Audio);
            search[0] = 0;
            for (auto& p : paneSel) p.reset();
            requery();
        }
        view = View::Songs;
        selected.clear();
        selected.insert(nowPlaying.id);
        scrollToId = nowPlaying.id;
    }

    void shortcuts() {
        ImGuiIO& io = ImGui::GetIO();
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Q)) quit = true;
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_O)) importFileDialog();
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_O)) importFolderDialog();
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_N)) wantNewPlaylist = true;
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_1)) setViewImpl(View::Songs);
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_2)) setViewImpl(View::Albums);
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_3)) setViewImpl(View::NowPlaying);
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_B)) { browserOn = !browserOn; dirty = true; }
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_L)) revealPlaying();
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_RightArrow) && havePlaying) next();
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_LeftArrow) && havePlaying) prev();
        if (!io.WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Space, false)) togglePlay();
        if (!io.WantTextInput && albumOpen && ImGui::IsKeyPressed(ImGuiKey_Backspace)) albumOpen = false;
    }

    // ---------------------------------------------------------- status bar

    void drawStatus(float h) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 p0 = ImGui::GetCursorScreenPos();
        float W = ImGui::GetContentRegionAvail().x;
        dl->AddRectFilled(p0, ImVec2(p0.x + W, p0.y + h), ImGui::GetColorU32(ImGuiCol_MenuBarBg));
        dl->AddLine(p0, ImVec2(p0.x + W, p0.y), ImGui::GetColorU32(ImGuiCol_Border));
        float ty = p0.y + (h - ImGui::GetTextLineHeight()) / 2;

        Importer::Status st = imp.status();
        double now = SDL_GetTicks() / 1000.0;
        std::string left;
        if (st.running) {
            ImGui::SetCursorScreenPos(ImVec2(p0.x + 10, p0.y + (h - 14) / 2));
            float frac = st.total ? (float)st.done / st.total : 0;
            ImGui::ProgressBar(frac, ImVec2(140, 14), "");
            ImGui::SameLine();
            ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x, ty));
            ImGui::Text("Importing %d / %d", st.done, st.total);
            ImGui::SameLine();
            ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x, p0.y + (h - ImGui::GetFrameHeight()) / 2 + 1));
            if (ImGui::SmallButton("Cancel")) imp.cancel();
            ImGui::SameLine();
            ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x, ty));
            ImGui::TextDisabled("%s", fs::path(st.current).filename().string().c_str());
        } else if (now < messageUntil) {
            dl->AddText(ImVec2(p0.x + 12, ty), ImGui::GetColorU32(ImGuiCol_Text), message.c_str());
            if (st.failed && message.rfind("Import finished", 0) == 0) {
                ImGui::SetCursorScreenPos(ImVec2(p0.x + 24 + ImGui::CalcTextSize(message.c_str()).x,
                                                 p0.y + (h - ImGui::GetFrameHeight()) / 2 + 1));
                if (ImGui::SmallButton("Details")) showErrors = true;
            }
        }

        // centre: summary of the visible list
        const std::vector<Track>& list = albumOpen ? albumRows : rows;
        double dur = 0;
        int64_t bytes = 0;
        for (const Track& t : list) { dur += t.duration; bytes += t.fileSize; }
        char sum[160];
        if (view == View::Albums && !albumOpen)
            std::snprintf(sum, sizeof sum, "%zu album%s, %zu item%s, %s, %s", albumList.size(),
                          albumList.size() == 1 ? "" : "s", list.size(), list.size() == 1 ? "" : "s",
                          fmtLongDuration(dur).c_str(), fmtSize(bytes).c_str());
        else
            std::snprintf(sum, sizeof sum, "%zu item%s, %s, %s", list.size(), list.size() == 1 ? "" : "s",
                          fmtLongDuration(dur).c_str(), fmtSize(bytes).c_str());
        ImVec2 ss = ImGui::CalcTextSize(sum);
        float sx = p0.x + (W - ss.x) / 2;
        if (!st.running && now >= messageUntil) sx = std::max(sx, p0.x + 12);
        if (st.running || now < messageUntil) sx = std::max(sx, p0.x + W * 0.55f);
        dl->AddText(ImVec2(sx, ty), textDim(), sum);

        // right: view switch
        const char* labels[] = {"Songs", "Albums", "Now Playing"};
        float bw = 0;
        for (auto* l : labels) bw += ImGui::CalcTextSize(l).x + 18;
        ImGui::SetCursorScreenPos(ImVec2(p0.x + W - bw - 12, p0.y + (h - ImGui::GetFrameHeight() + 6) / 2));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8, 1));
        for (int i = 0; i < 3; ++i) {
            if (i) ImGui::SameLine(0, 2);
            bool on = (int)view == i;
            if (on) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(accent()));
            if (on) ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
            if (ImGui::Button(labels[i])) setViewImpl((View)i);
            if (on) ImGui::PopStyleColor(2);
        }
        ImGui::PopStyleVar();
    }

    // ---------------------------------------------------------------- body

    void drawContent() {
        ImGui::BeginChild("content", ImVec2(0, 0), 0, ImGuiWindowFlags_NoScrollbar);
        if (libraryCount == 0 && !imp.status().running) {
            drawWelcome();
        } else if (view == View::NowPlaying) {
            drawNowPlaying();
        } else if (albumOpen) {
            drawAlbumPage();
        } else {
            if (browserOn) drawBrowser();
            if (view == View::Albums) drawAlbumGrid();
            else drawTrackTable("songs", rows, true);
        }
        ImGui::EndChild();
    }

    void drawWelcome() {
        ImVec2 avail = ImGui::GetContentRegionAvail();
        ImGui::SetCursorPos(ImVec2(avail.x / 2 - 220, avail.y / 2 - 90));
        ImGui::BeginGroup();
        ImGui::PushFont(fonts.bold, 26);
        ImGui::TextUnformatted("Your library is empty");
        ImGui::PopFont();
        ImGui::TextDisabled("Import MP3 / M4A / WAV files and tracker modules (MOD, XM, S3M, IT...).");
        ImGui::TextDisabled("You can also drop files or folders onto this window.");
        ImGui::Dummy(ImVec2(0, 10));
        if (ImGui::Button("Import Folder...", ImVec2(160, 32))) importFolderDialog();
        ImGui::SameLine();
        if (ImGui::Button("Import File...", ImVec2(160, 32))) importFileDialog();
        ImGui::SameLine();
        if (ImGui::Button("Type a Path...", ImVec2(130, 32))) wantImportPath = true;
        ImGui::EndGroup();
    }

    void frame() {
        ++frameNo;
        coverLoadsLeft = 6;
        pollImport();
        updatePlayback();
        if (dirty) requery();

        drawMenu();
        shortcuts();
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
        ImGui::Begin("main", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        ImGui::PopStyleVar(2);
        const float tbH = 74, stH = 28;
        drawToolbar(tbH);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
        ImGui::BeginChild("body", ImVec2(0, ImGui::GetContentRegionAvail().y - stH), 0,
                          ImGuiWindowFlags_NoScrollbar);
        ImGui::PopStyleVar();
        drawSidebar();
        ImGui::SameLine(0, 0);
        drawContent();
        ImGui::EndChild();
        drawStatus(stH);
        ImGui::End();

        drawInfo();
        drawModals();
    }
};

// ======================================================================= App

App::App(SDL_Window* win, SDL_Renderer* ren, Catalog& cat, Importer& imp, Fonts fonts)
    : d(std::make_unique<Impl>(win, ren, cat, imp, fonts)) {
    d->loadSettings();
    d->applyTheme();
    d->seenGeneration = imp.generation();
}

App::~App() { d->clearCovers(); }

void App::handleEvent(const SDL_Event& e) {
    if (e.type == SDL_EVENT_DROP_FILE && e.drop.data) d->importPaths({e.drop.data});
    if (e.type == SDL_EVENT_QUIT) d->quit = true;
}

void App::frame() { d->frame(); }
bool App::wantsQuit() const { return d->quit; }
void App::saveSettings() { d->saveSettings(); }

void App::setView(View v) { d->setViewImpl(v); d->requery(); }

void App::setSourceByName(const std::string& n) {
    d->setSource(n == "music" ? Source::Audio : n == "modules" ? Source::Modules : Source::All);
    d->requery();
}

void App::playFirst() {
    d->requery();
    if (!d->rows.empty()) d->playList(d->rows, 0);
}

void App::openFirstAlbum() {
    d->requery();
    if (!d->albumList.empty()) d->openAlbumPage(d->albumList[0]);
}

void App::closeAlbum() { d->albumOpen = false; }

void App::openInfoFirst() {
    d->requery();
    if (!d->rows.empty()) d->openInfo(d->rows[0].id);
}

void App::setDark(bool dark) {
    d->dark = dark;
    d->applyTheme();
}
