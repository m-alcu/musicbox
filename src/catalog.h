#pragma once

// ---------------------------------------------------------------------------
// The music catalog, kept in a SQLite database. One row per file (the path
// to the original file is what playback opens), cover thumbnails stored
// deduplicated as JPEG blobs, user playlists, and a key/value settings table.
//
// Two kinds of track share the table: kind "audio" (MP3/M4A/WAV, with ID3 /
// iTunes tags) and kind "module" (MOD/XM/S3M/IT, with tracker metadata).
// Columns that only make sense for one kind are left 0/'' for the other.
//
// Each Catalog owns its own connection; the importer thread opens a second
// one on the same file (WAL mode lets the UI keep reading meanwhile).
// ---------------------------------------------------------------------------

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

struct sqlite3;
struct sqlite3_stmt;

struct Track {
    int64_t     id = 0;
    std::string path;            // the original file
    std::string folder;          // its directory
    std::string kind;            // "audio" | "module"
    std::string format;          // MP3 M4A WAV | MOD XM S3M IT ...
    std::string title, artist, album, albumArtist, genre, composer;
    int         year = 0, trackNo = 0, discNo = 0;
    double      duration = 0;    // seconds
    int         sampleRate = 0, channels = 0, bitrate = 0;  // audio (kbps)
    // module-only
    std::string tracker;         // "ProTracker", "FastTracker 2", "Impulse Tracker 2.14"...
    std::string formatLong;      // "ProTracker MOD (M.K.)"...
    int         modChannels = 0, modPatterns = 0, modOrders = 0;
    int         modInstruments = 0, modSamples = 0, modSubsongs = 0;
    std::string sampleNames;     // newline-separated (only loaded by get())
    std::string message;         // song message (only loaded by get())
    // bookkeeping
    int64_t     coverId = 0;
    int64_t     fileSize = 0, fileMtime = 0;
    int64_t     addedAt = 0, lastPlayed = 0;  // unix seconds
    int         playCount = 0, rating = 0;    // rating 0..5
    bool        missing = false;
    bool        edited = false;  // user edited the tags: re-import keeps them

    bool isModule() const { return kind == "module"; }
};

// Metadata fields the column browser / filters can group by.
enum class Facet {
    Kind, Format, Genre, Artist, AlbumArtist, Album, Year, Decade, Composer,
    Tracker, ModChannels, SampleRate, Bitrate, Folder, Rating, Count
};
constexpr int kFacetAudio = 1, kFacetModule = 2, kFacetBoth = 3;
struct FacetInfo {
    const char* label;
    int         applies;   // kFacetAudio | kFacetModule
};
const FacetInfo& facetInfo(Facet f);

enum class Source { All, Audio, Modules, RecentlyAdded, RecentlyPlayed,
                    TopPlayed, Missing, Playlist };

enum class SortKey { Default, Title, Artist, Album, Genre, Year, Duration,
                     Format, Tracker, ModChannels, Bitrate, SampleRate,
                     PlayCount, LastPlayed, Added, Rating, Folder, TrackNo,
                     PlaylistOrder };

struct Query {
    Source  source = Source::All;
    int64_t playlistId = 0;
    std::string search;                                   // space-separated tokens
    std::vector<std::pair<Facet, std::string>> filters;   // exact facet values
    SortKey sort = SortKey::Default;
    bool    ascending = true;
    // restrict to one album (from AlbumEntry's key) when set
    bool    albumSet = false;
    std::string albumName, albumArtistKey, albumFolderKey;
};

struct FacetValue {
    std::string value;   // "" = unknown
    int         count = 0;
};

struct AlbumEntry {
    std::string album, artist;    // artist = album artist or track artist
    int         tracks = 0, year = 0;
    int64_t     coverId = 0;
    double      duration = 0;
    std::string kind;             // "audio" / "module" / "mixed"
    std::string format;
    // grouping key: tracks with an album artist group by (album, album
    // artist); the rest by (album, folder) so compilations stay together
    std::string keyAlbumArtist, keyFolder;
};

struct Playlist {
    int64_t     id = 0;
    std::string name;
    int         count = 0;
};

class Catalog {
public:
    Catalog() = default;
    ~Catalog();
    Catalog(const Catalog&) = delete;
    Catalog& operator=(const Catalog&) = delete;

    bool open(const std::string& dbPath);   // creates/migrates the schema
    void close();
    bool isOpen() const { return db_ != nullptr; }
    const std::string& path() const { return path_; }
    const std::string& lastError() const { return err_; }

    // ---- import side
    void begin();
    void commit();
    // Existing row for `path`: fills id/size/mtime/edited; false if none.
    bool lookup(const std::string& path, int64_t& id, int64_t& size,
                int64_t& mtime);
    // Insert or update by path. Keeps play stats, rating and (when the row
    // was edited by the user) the text tags. Returns the row id.
    int64_t upsert(const Track& t);
    int64_t coverByHash(uint64_t hash);
    int64_t addCover(uint64_t hash, int w, int h,
                     const std::vector<uint8_t>& jpeg);

    // ---- browse side
    std::vector<Track> query(const Query& q);
    std::vector<FacetValue> facetValues(const Query& q, Facet f);
    std::vector<AlbumEntry> albums(const Query& q);
    bool get(int64_t id, Track& out);          // full row incl. sample names
    std::vector<uint8_t> coverJpeg(int64_t coverId);
    int  trackCount();

    // ---- edits
    bool updateTags(const Track& t);           // title..year/track/disc, marks edited
    void setRating(int64_t id, int rating);
    void markPlayed(int64_t id);               // play_count++, last_played=now
    void setMissing(int64_t id, bool missing);
    void remove(const std::vector<int64_t>& ids);
    int  refreshMissing();                     // stat every path; returns #missing

    // ---- playlists
    std::vector<Playlist> playlists();
    int64_t createPlaylist(const std::string& name);
    void renamePlaylist(int64_t id, const std::string& name);
    void deletePlaylist(int64_t id);
    void addToPlaylist(int64_t pl, const std::vector<int64_t>& ids);
    void removeFromPlaylist(int64_t pl, const std::vector<int64_t>& ids);

    // ---- settings
    std::string setting(const std::string& key, const std::string& def = "");
    void setSetting(const std::string& key, const std::string& value);

private:
    bool exec(const char* sql);
    sqlite3_stmt* prepare(const std::string& sql);
    std::string whereClause(const Query& q, std::vector<std::string>& binds,
                            int skipFacet = -1);

    sqlite3*    db_ = nullptr;
    std::string path_, err_;
};

// "Unknown Artist"-style display text for an empty facet value.
std::string facetDisplay(Facet f, const std::string& value);
