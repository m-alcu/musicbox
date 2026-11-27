# MusicBox — iTunes-style music library (SDL3 / C++)

A desktop library player for **MP3 / M4A / WAV** songs and **tracker modules**
(MOD, XM, S3M, IT and everything else libopenmpt reads). It merges the
playback engines of `~/proy/mp3player` and `~/proy/modplayer` behind an
iTunes-like window built with Dear ImGui, and keeps the whole catalog in a
**SQLite** database. Each row stores the path of the original file — that is
what gets played; nothing is copied.

```bash
./build.sh
./build/musicbox                         # GUI, default library
./build/musicbox ~/Music ~/mods          # GUI + import these at start
./build/musicbox --import ~/Music        # headless import, then exit
./build/musicbox --list                  # print the library
./build/musicbox --db other.db ...       # use another library file
```

The default library lives at `~/.local/share/musicbox/library.db`
(`SDL_GetPrefPath`), next to `musicbox-ui.ini` (column layout, widths).

## Build

Needs **SDL3** and a C++17 compiler. Everything else is vendored: Dear ImGui
1.92.4 (`third_party/imgui`), the SQLite 3.54.1 amalgamation
(`third_party/sqlite`), `dr_mp3`, `minimp4`, `pocketmod`, `stb_image`,
`stb_image_write` (`src/`). Two optional runtime libraries are loaded with
`dlopen`, so no dev packages are needed:

- **libopenmpt** — all module formats, module metadata and the pattern view.
  Without it only ProTracker MODs play (via pocketmod).
- **libfaad2** — AAC decoding for `.m4a`.

## The window

- **Toolbar**: previous / play-pause / next, volume, the "LCD" (cover,
  title, artist — album or format · channels · tracker for modules,
  draggable seek bar), shuffle, repeat (off / all / one), search.
- **Sidebar**: *Library* (All Items, Music, Modules), *Smart lists*
  (Recently Added = last 30 days, Recently Played, Most Played, Missing
  Files), *Playlists* (create, rename, delete, drag songs onto them),
  import buttons.
- **Column browser** (Ctrl+B): three panes, each grouping by a metadata
  field picked from its header. The fields offered depend on what is shown:

  | Shown   | Fields                                                                           | Default panes            |
  | ------- | -------------------------------------------------------------------------------- | ------------------------ |
  | Music   | Genre, Artist, Album Artist, Album, Year, Decade, Composer, Sample Rate, Bit Rate, Format, Folder, Rating | Genre · Artist · Album   |
  | Modules | Format, Tracker, Channels, Artist, Album, Year, Decade, Folder, Rating            | Format · Tracker · Album |
  | All     | all of the above + Kind                                                          | Kind · Artist · Album    |

  Panes cascade (pane 2 lists only values within pane 1's selection, etc.),
  and every value shows its track count.
- **Views** (status-bar switch or Ctrl+1/2/3):
  - **Songs** — sortable, resizable, reorderable columns; right-click a
    header to show/hide columns. Music and Modules have their own column
    sets (Genre / Bit Rate vs. Tracker / Chn / Patterns / Instr.).
  - **Albums** — cover grid (size in *View*). Click opens the album page,
    the round button plays it. Modules have no album tag, so they group by
    folder (a music disk, an artist dir, a compo pack); albums without an
    album artist group by folder too, so compilations stay together.
    Missing art gets a generated cover (♪, or "XM"/"IT"/"MOD" for modules).
  - **Now Playing** — big cover, details, spectrum; for modules also the
    live **pattern view** (FT2-style colors) and instrument/sample names.
- **Get Info** (Ctrl+I or right-click): edit title, artist, album, genre,
  year, track, rating… (stored in the database only, files are never
  written; a re-import keeps the edits). File tab with technical data;
  Module tab with tracker, channels, patterns, orders, sample names and the
  song message.
- **Search** matches every word against title, artist, album, genre,
  composer, tracker, format, path **and module sample names / messages**
  (where scene credits live).

## Importing

*File → Import Folder… / Import File…* (native dialogs via SDL; if none is
available a "type a path" box appears), *Import Path…*, dropping files or
folders on the window, or paths on the command line. Folders are scanned
recursively. The import runs on a background thread with its own SQLite
connection (WAL), with progress and a Cancel button in the status bar.

Re-importing is incremental: unchanged files (same size and mtime) are
skipped; changed ones are re-read. *Re-read Tags from File* forces it.
*Check for Missing Files* flags rows whose file is gone; playing a missing
file flags it too.

What is read at import (nothing is decoded except module length):

- MP3: ID3v2.2/2.3/2.4 + ID3v1 (title, artist, album artist, album, genre
  incl. `(17)`-style refs, composer, year, track, disc, APIC art); duration
  from the Xing/Info/VBRI header or by walking the frame headers.
- M4A: iTunes `ilst` atoms (incl. `gnre`, `aART`, `disk`, `covr`), duration
  and rate from the track header.
- WAV: RIFF `LIST/INFO`, `fmt`/`data` chunks.
- Modules (libopenmpt): title, artist, date, type, tracker, channels,
  patterns, orders, instruments, samples, subsongs, instrument/sample names,
  message, exact duration. Without libopenmpt: the raw header + pocketmod
  for the length of MODs.
- Cover: embedded picture, else `cover/folder/front/albumart/album/art.*`
  or the folder's only image. Stored as a deduplicated 320 px JPEG
  thumbnail.

## Database

`tracks` (one row per file: `path` UNIQUE, `kind` = `audio`|`module`,
common tags, audio-only columns, module-only columns, `cover_id`,
`file_size`/`file_mtime`, `added_at`, `last_played`, `play_count`,
`rating`, `missing`, `edited`), `covers` (hash, size, JPEG), `playlists` +
`playlist_items`, `settings` (volume, theme, view, panes…). See
`src/catalog.cpp` for the schema; it is plain SQLite, so it can be inspected
or scripted with any SQLite tool.

## Playback

A track is decoded whole to 16-bit PCM on a worker thread (the UI never
blocks) and fed to an `SDL_AudioStream`; modules are rendered once through
(one pass of the song, 30 min cap) at the device rate. Play counts go up
when a track finishes.

## Keys

| Key                   | Action                             |
| --------------------- | ---------------------------------- |
| Space                 | Play / pause                       |
| Enter / double click  | Play selection                     |
| Ctrl+← / Ctrl+→       | Previous / next                    |
| ↑ / ↓, Shift/Ctrl+click | Move / extend selection          |
| Ctrl+A                | Select all                         |
| Ctrl+I                | Get Info                           |
| Del                   | Remove from library (files kept)   |
| Ctrl+F                | Search                             |
| Ctrl+L                | Go to current song                 |
| Ctrl+1 / 2 / 3        | Songs / Albums / Now Playing       |
| Ctrl+B                | Column browser                     |
| Ctrl+O / Ctrl+Shift+O | Import file / folder               |
| Ctrl+N                | New playlist                       |
| Backspace             | Back from an album page            |
| Ctrl+Q                | Quit                               |

## Headless tests

```bash
./build/musicbox --db /tmp/t.db --import ~/proy/mp3player/assets/sounds ~/proy/modplayer/assets/sounds
SDL_VIDEODRIVER=dummy SDL_RENDER_DRIVER=software SDL_AUDIODRIVER=dummy \
  ./build/musicbox --db /tmp/t.db --shot /tmp/shot   # → /tmp/shot-<view>.png
```

## Layout

- `src/main.cpp` — CLI, SDL/ImGui setup, `--shot` tour
- `src/ui.*` — the window (all views and dialogs)
- `src/catalog.*` — SQLite schema and every query (facets, albums, search…)
- `src/importer.*` — background import thread, cover dedup/thumbnails
- `src/probe.*` — per-file metadata (audio tags or module info) + art lookup
- `src/audiotags.*` — ID3 / MP4 / RIFF parsing and stream info (from mp3player)
- `src/openmpt.*` — dlopen'd libopenmpt API (from modplayer)
- `src/playback.*` — unified decode + SDL audio engine
- `src/images.*` — stb_image decode, JPEG thumbnails, folder art
