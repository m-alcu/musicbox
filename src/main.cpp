// MusicBox — iTunes-style library player for MP3/M4A/WAV and tracker modules.
//
//   musicbox [--db FILE] [PATH...]        GUI; PATHs are imported at start
//   musicbox --import PATH... [--force]   headless import into the library
//   musicbox --list                       print the library
//   musicbox --shot PREFIX                render the main views to PNGs (tests)

#include <SDL3/SDL.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "catalog.h"
#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"
#include "importer.h"
#include "playback.h"
#include "stb_image_write.h"  // implementation lives in images.cpp
#include "ui.h"

namespace fs = std::filesystem;

namespace {

std::string defaultDbPath() {
    char* pref = SDL_GetPrefPath(nullptr, "musicbox");
    std::string p = pref ? std::string(pref) + "library.db" : "library.db";
    SDL_free(pref);
    return p;
}

void usage() {
    std::printf(
        "usage: musicbox [--db FILE] [PATH...]\n"
        "       musicbox [--db FILE] --import PATH... [--force]\n"
        "       musicbox [--db FILE] --list\n"
        "       musicbox [--db FILE] --shot PREFIX\n");
}

int cliImport(const std::string& db, const std::vector<std::string>& paths, bool force) {
    Importer imp(db);
    imp.add(paths, force);
    int lastDone = -1;
    for (;;) {
        Importer::Status st = imp.status();
        if (st.done != lastDone && (st.done % 50 == 0 || !st.running)) {
            std::fprintf(stderr, "\r%d / %d", st.done, st.total);
            lastDone = st.done;
        }
        if (!st.running) break;
        SDL_Delay(50);
    }
    imp.wait();
    Importer::Status st = imp.status();
    std::fprintf(stderr, "\n");
    for (const auto& e : st.errors) std::fprintf(stderr, "  failed: %s\n", e.c_str());
    std::printf("%d added, %d updated, %d unchanged, %d failed\n", st.added, st.updated,
                st.unchanged, st.failed);
    return st.failed && !st.added && !st.updated ? 1 : 0;
}

int cliList(const std::string& db) {
    Catalog cat;
    if (!cat.open(db)) {
        std::fprintf(stderr, "musicbox: %s\n", cat.lastError().c_str());
        return 1;
    }
    Query q;
    for (const Track& t : cat.query(q)) {
        int s = (int)t.duration;
        if (t.isModule())
            std::printf("%-6s %3d:%02d  %-32.32s  %-20.20s  %2dch %-18.18s  %s\n", t.format.c_str(),
                        s / 60, s % 60, t.title.c_str(), t.album.c_str(), t.modChannels,
                        t.tracker.c_str(), t.path.c_str());
        else
            std::printf("%-6s %3d:%02d  %-32.32s  %-20.20s  %-20.20s %4d %-10.10s %s%s\n",
                        t.format.c_str(), s / 60, s % 60, t.title.c_str(), t.artist.c_str(),
                        t.album.c_str(), t.year, t.genre.c_str(), t.coverId ? "[art] " : "",
                        t.path.c_str());
    }
    std::printf("%d tracks\n", cat.trackCount());
    return 0;
}

ImFont* addFont(const char* const* paths, float size) {
    for (const char* const* p = paths; *p; ++p)
        if (fs::exists(*p)) return ImGui::GetIO().Fonts->AddFontFromFileTTF(*p, size);
    return nullptr;
}

bool savePng(SDL_Renderer* ren, const std::string& path) {
    SDL_Surface* s = SDL_RenderReadPixels(ren, nullptr);
    if (!s) return false;
    SDL_Surface* rgba = SDL_ConvertSurface(s, SDL_PIXELFORMAT_RGBA32);
    SDL_DestroySurface(s);
    if (!rgba) return false;
    FILE* f = std::fopen(path.c_str(), "wb");
    bool ok = f && stbi_write_png_to_func(
                       [](void* ctx, void* data, int n) { std::fwrite(data, 1, n, (FILE*)ctx); },
                       f, rgba->w, rgba->h, 4, rgba->pixels, rgba->pitch);
    if (f) std::fclose(f);
    SDL_DestroySurface(rgba);
    return ok;
}

}  // namespace

int main(int argc, char** argv) {
    std::string db;
    std::vector<std::string> paths;
    bool importOnly = false, list = false, force = false;
    std::string shot;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--db" && i + 1 < argc) db = argv[++i];
        else if (a == "--import") importOnly = true;
        else if (a == "--force") force = true;
        else if (a == "--list") list = true;
        else if (a == "--shot" && i + 1 < argc) shot = argv[++i];
        else if (a == "-h" || a == "--help") { usage(); return 0; }
        else if (!a.empty() && a[0] == '-') { usage(); return 2; }
        else paths.push_back(a);
    }
    if (db.empty()) db = defaultDbPath();

    if (importOnly) {
        if (paths.empty()) { usage(); return 2; }
        return cliImport(db, paths, force);
    }
    if (list) return cliList(db);

    Catalog cat;
    if (!cat.open(db)) {
        std::fprintf(stderr, "musicbox: cannot open %s: %s\n", db.c_str(), cat.lastError().c_str());
        return 1;
    }
    Importer imp(db);

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::fprintf(stderr, "musicbox: SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    playback::init();  // failure → silent, UI still works

    float scale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
    if (scale < 1) scale = 1;
    SDL_Window* win = SDL_CreateWindow("MusicBox", (int)(1360 * scale), (int)(840 * scale),
                                       SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    SDL_Renderer* ren = win ? SDL_CreateRenderer(win, nullptr) : nullptr;
    if (!ren) {
        std::fprintf(stderr, "musicbox: %s\n", SDL_GetError());
        return 1;
    }
    SDL_SetRenderVSync(ren, 1);
    SDL_SetWindowMinimumSize(win, 820, 520);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    static std::string iniPath = fs::path(db).parent_path().empty()
                                     ? std::string("musicbox-ui.ini")
                                     : (fs::path(db).parent_path() / "musicbox-ui.ini").string();
    io.IniFilename = shot.empty() ? iniPath.c_str() : nullptr;  // column layouts etc.
    ImGui::GetStyle().FontScaleDpi = scale;

    static const char* uiFonts[] = {"/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                                    "/usr/share/fonts/TTF/DejaVuSans.ttf",
                                    "/usr/share/fonts/dejavu/DejaVuSans.ttf",
                                    "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
                                    "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
                                    "/System/Library/Fonts/Supplemental/Arial Unicode.ttf",
                                    "C:/Windows/Fonts/segoeui.ttf", nullptr};
    static const char* boldFonts[] = {"/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
                                      "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
                                      "/usr/share/fonts/dejavu/DejaVuSans-Bold.ttf",
                                      "/usr/share/fonts/truetype/noto/NotoSans-Bold.ttf",
                                      "C:/Windows/Fonts/segoeuib.ttf", nullptr};
    static const char* monoFonts[] = {"/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
                                      "/usr/share/fonts/TTF/DejaVuSansMono.ttf",
                                      "/usr/share/fonts/dejavu/DejaVuSansMono.ttf",
                                      "/usr/share/fonts/truetype/noto/NotoSansMono-Regular.ttf",
                                      "C:/Windows/Fonts/consola.ttf", nullptr};
    Fonts fonts;
    fonts.ui = addFont(uiFonts, 14.5f);
    if (!fonts.ui) fonts.ui = io.Fonts->AddFontDefault();
    fonts.bold = addFont(boldFonts, 14.5f);
    if (!fonts.bold) fonts.bold = fonts.ui;
    fonts.mono = addFont(monoFonts, 13.5f);
    if (!fonts.mono) fonts.mono = fonts.ui;
    io.FontDefault = fonts.ui;

    ImGui_ImplSDL3_InitForSDLRenderer(win, ren);
    ImGui_ImplSDLRenderer3_Init(ren);

    auto appPtr = std::make_unique<App>(win, ren, cat, imp, fonts);
    App& app = *appPtr;
    if (!paths.empty()) imp.add(paths);

    // --shot: a scripted tour of the views, one PNG each
    struct Step { int frames; const char* name; };
    int shotStep = 0, shotFrame = 0;
    const Step steps[] = {{12, "songs"}, {14, "albums"}, {12, "album"}, {12, "modules"},
                          {14, "modgrid"}, {90, "nowplaying-mod"}, {150, "nowplaying-mp3"},
                          {12, "music"}, {12, "info"}, {14, "dark"}};
    auto shotSetup = [&](int s) {
        switch (s) {
            case 0: app.setSourceByName("all"); app.setView(App::View::Songs); break;
            case 1: app.setView(App::View::Albums); break;
            case 2: app.openFirstAlbum(); break;
            case 3: app.closeAlbum(); app.setSourceByName("modules"); app.setView(App::View::Songs); break;
            case 4: app.setView(App::View::Albums); break;
            case 5: app.setView(App::View::Songs); app.playFirst(); app.setView(App::View::NowPlaying); break;
            case 6: app.setSourceByName("music"); app.setView(App::View::Songs); app.playFirst();
                    app.setView(App::View::NowPlaying); break;
            case 7: app.setView(App::View::Songs); break;
            case 8: app.setSourceByName("modules"); app.openInfoFirst(); break;
            case 9: app.setDark(true); app.setSourceByName("all"); app.setView(App::View::Albums); break;
        }
    };
    if (!shot.empty()) shotSetup(0);

    while (!app.wantsQuit()) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            ImGui_ImplSDL3_ProcessEvent(&e);
            app.handleEvent(e);
            if (e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED && e.window.windowID == SDL_GetWindowID(win))
                app.handleEvent(SDL_Event{SDL_EVENT_QUIT});
        }
        if (SDL_GetWindowFlags(win) & SDL_WINDOW_MINIMIZED) {
            playback::update();
            SDL_Delay(20);
            continue;
        }
        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();
        app.frame();
        ImGui::Render();
        SDL_SetRenderScale(ren, io.DisplayFramebufferScale.x, io.DisplayFramebufferScale.y);
        SDL_SetRenderDrawColor(ren, 30, 30, 30, 255);
        SDL_RenderClear(ren);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), ren);

        if (!shot.empty() && ++shotFrame >= steps[shotStep].frames) {
            std::string out = shot + "-" + steps[shotStep].name + ".png";
            std::printf("%s %s\n", savePng(ren, out) ? "wrote" : "FAILED", out.c_str());
            shotFrame = 0;
            if (++shotStep >= (int)(sizeof steps / sizeof steps[0])) break;
            shotSetup(shotStep);
        }
        SDL_RenderPresent(ren);
        if (!shot.empty()) SDL_Delay(16);  // let background decodes progress
    }

    if (shot.empty()) app.saveSettings();
    appPtr.reset();  // frees cover textures while the renderer is alive
    imp.cancel();
    playback::shutdown();
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
