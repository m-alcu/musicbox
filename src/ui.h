#pragma once

// The iTunes-style window: menu bar, transport toolbar with the "LCD", the
// source sidebar (library / smart lists / playlists), the column browser
// (three facet panes whose fields depend on the kind of music shown), and
// the Songs table / Albums grid / Now Playing views, plus Get Info, import
// dialogs and a status bar. Everything it shows comes from the Catalog.

#include <memory>
#include <string>
#include <vector>

struct SDL_Window;
struct SDL_Renderer;
union SDL_Event;
struct ImFont;
class Catalog;
class Importer;

struct Fonts {
    ImFont* ui = nullptr;
    ImFont* bold = nullptr;
    ImFont* mono = nullptr;
};

class App {
public:
    App(SDL_Window* win, SDL_Renderer* ren, Catalog& cat, Importer& imp,
        Fonts fonts);
    ~App();

    void handleEvent(const SDL_Event& e);   // drag & drop import
    void frame();                           // build this frame's UI
    bool wantsQuit() const;
    void saveSettings();

    // headless screenshot helpers (--shot)
    enum class View { Songs, Albums, NowPlaying };
    void setView(View v);
    void setSourceByName(const std::string& name);  // all|music|modules
    void playFirst();
    void openFirstAlbum();
    void closeAlbum();
    void openInfoFirst();
    void setDark(bool dark);

private:
    struct Impl;
    std::unique_ptr<Impl> d;
};
