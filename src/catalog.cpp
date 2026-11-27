#include "catalog.h"

#include <sqlite3.h>

#include <cstdio>
#include <ctime>
#include <filesystem>

namespace fs = std::filesystem;

// ------------------------------------------------------------------ facets

namespace {

struct FacetSql {
    FacetInfo   info;
    const char* expr;    // text value, '' when unknown
    const char* order;   // ORDER BY for the value list (aggregate-safe)
};

const FacetSql kFacets[] = {
    {{"Kind", kFacetBoth}, "t.kind", "value"},
    {{"Format", kFacetBoth}, "t.format", "value"},
    {{"Genre", kFacetAudio}, "t.genre", "value COLLATE NOCASE"},
    {{"Artist", kFacetBoth}, "t.artist", "value COLLATE NOCASE"},
    {{"Album Artist", kFacetAudio},
     "CASE WHEN t.album_artist<>'' THEN t.album_artist ELSE t.artist END",
     "value COLLATE NOCASE"},
    {{"Album", kFacetBoth}, "t.album", "value COLLATE NOCASE"},
    {{"Year", kFacetBoth},
     "CASE WHEN t.year>0 THEN CAST(t.year AS TEXT) ELSE '' END", "MIN(t.year)"},
    {{"Decade", kFacetBoth},
     "CASE WHEN t.year>0 THEN CAST(t.year/10*10 AS TEXT)||'s' ELSE '' END",
     "MIN(t.year)"},
    {{"Composer", kFacetAudio}, "t.composer", "value COLLATE NOCASE"},
    {{"Tracker", kFacetModule}, "t.tracker", "value COLLATE NOCASE"},
    {{"Channels", kFacetModule},
     "CASE WHEN t.mod_channels>0 THEN CAST(t.mod_channels AS TEXT) ELSE '' END",
     "MIN(t.mod_channels)"},
    {{"Sample Rate", kFacetAudio},
     "CASE WHEN t.sample_rate>0 THEN CAST(t.sample_rate AS TEXT)||' Hz' ELSE '' END",
     "MIN(t.sample_rate)"},
    {{"Bit Rate", kFacetAudio},
     "CASE WHEN t.bitrate<=0 THEN '' WHEN t.bitrate<128 THEN 'under 128 kbps' "
     "WHEN t.bitrate<192 THEN '128-191 kbps' WHEN t.bitrate<256 THEN "
     "'192-255 kbps' WHEN t.bitrate<320 THEN '256-319 kbps' "
     "ELSE '320+ kbps' END",
     "MIN(t.bitrate)"},
    {{"Folder", kFacetBoth}, "t.folder", "value COLLATE NOCASE"},
    {{"Rating", kFacetBoth},
     "CASE WHEN t.rating>0 THEN substr('\xE2\x98\x85\xE2\x98\x85\xE2\x98\x85"
     "\xE2\x98\x85\xE2\x98\x85',1,t.rating) ELSE '' END",
     "MIN(t.rating) DESC"},
};
static_assert(sizeof kFacets / sizeof kFacets[0] == (size_t)Facet::Count);

const FacetSql& facetSql(Facet f) { return kFacets[(int)f]; }

const char* kSchema = R"SQL(
CREATE TABLE IF NOT EXISTS tracks(
    id              INTEGER PRIMARY KEY,
    path            TEXT NOT NULL UNIQUE,
    folder          TEXT NOT NULL DEFAULT '',
    kind            TEXT NOT NULL,
    format          TEXT NOT NULL DEFAULT '',
    title           TEXT NOT NULL DEFAULT '',
    artist          TEXT NOT NULL DEFAULT '',
    album           TEXT NOT NULL DEFAULT '',
    album_artist    TEXT NOT NULL DEFAULT '',
    genre           TEXT NOT NULL DEFAULT '',
    composer        TEXT NOT NULL DEFAULT '',
    year            INTEGER NOT NULL DEFAULT 0,
    track_no        INTEGER NOT NULL DEFAULT 0,
    disc_no         INTEGER NOT NULL DEFAULT 0,
    duration        REAL NOT NULL DEFAULT 0,
    sample_rate     INTEGER NOT NULL DEFAULT 0,
    channels        INTEGER NOT NULL DEFAULT 0,
    bitrate         INTEGER NOT NULL DEFAULT 0,
    tracker         TEXT NOT NULL DEFAULT '',
    format_long     TEXT NOT NULL DEFAULT '',
    mod_channels    INTEGER NOT NULL DEFAULT 0,
    mod_patterns    INTEGER NOT NULL DEFAULT 0,
    mod_orders      INTEGER NOT NULL DEFAULT 0,
    mod_instruments INTEGER NOT NULL DEFAULT 0,
    mod_samples     INTEGER NOT NULL DEFAULT 0,
    mod_subsongs    INTEGER NOT NULL DEFAULT 0,
    sample_names    TEXT NOT NULL DEFAULT '',
    message         TEXT NOT NULL DEFAULT '',
    cover_id        INTEGER NOT NULL DEFAULT 0,
    file_size       INTEGER NOT NULL DEFAULT 0,
    file_mtime      INTEGER NOT NULL DEFAULT 0,
    added_at        INTEGER NOT NULL DEFAULT 0,
    last_played     INTEGER NOT NULL DEFAULT 0,
    play_count      INTEGER NOT NULL DEFAULT 0,
    rating          INTEGER NOT NULL DEFAULT 0,
    missing         INTEGER NOT NULL DEFAULT 0,
    edited          INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX IF NOT EXISTS tracks_artist ON tracks(artist COLLATE NOCASE);
CREATE INDEX IF NOT EXISTS tracks_album  ON tracks(album COLLATE NOCASE);
CREATE INDEX IF NOT EXISTS tracks_kind   ON tracks(kind, format);
CREATE INDEX IF NOT EXISTS tracks_added  ON tracks(added_at);

CREATE TABLE IF NOT EXISTS covers(
    id     INTEGER PRIMARY KEY,
    hash   INTEGER NOT NULL UNIQUE,   -- FNV-1a of the source image bytes
    width  INTEGER NOT NULL,
    height INTEGER NOT NULL,
    jpeg   BLOB NOT NULL              -- thumbnail, longest side <= 320 px
);

CREATE TABLE IF NOT EXISTS playlists(
    id      INTEGER PRIMARY KEY,
    name    TEXT NOT NULL,
    created INTEGER NOT NULL DEFAULT 0
);
CREATE TABLE IF NOT EXISTS playlist_items(
    playlist_id INTEGER NOT NULL REFERENCES playlists(id) ON DELETE CASCADE,
    track_id    INTEGER NOT NULL REFERENCES tracks(id) ON DELETE CASCADE,
    position    INTEGER NOT NULL
);
CREATE INDEX IF NOT EXISTS playlist_items_pl ON playlist_items(playlist_id, position);

CREATE TABLE IF NOT EXISTS settings(
    key   TEXT PRIMARY KEY,
    value TEXT NOT NULL
);
)SQL";

// Columns of the light row used by query(); get() adds the long texts.
const char* kListColumns =
    "t.id, t.path, t.folder, t.kind, t.format, t.title, t.artist, t.album, "
    "t.album_artist, t.genre, t.composer, t.year, t.track_no, t.disc_no, "
    "t.duration, t.sample_rate, t.channels, t.bitrate, t.tracker, "
    "t.format_long, t.mod_channels, t.mod_patterns, t.mod_orders, "
    "t.mod_instruments, t.mod_samples, t.mod_subsongs, t.cover_id, "
    "t.file_size, t.file_mtime, t.added_at, t.last_played, t.play_count, "
    "t.rating, t.missing, t.edited";

std::string col(sqlite3_stmt* s, int i) {
    const unsigned char* p = sqlite3_column_text(s, i);
    return p ? (const char*)p : "";
}

void readRow(sqlite3_stmt* s, Track& t) {
    int i = 0;
    t.id = sqlite3_column_int64(s, i++);
    t.path = col(s, i++);
    t.folder = col(s, i++);
    t.kind = col(s, i++);
    t.format = col(s, i++);
    t.title = col(s, i++);
    t.artist = col(s, i++);
    t.album = col(s, i++);
    t.albumArtist = col(s, i++);
    t.genre = col(s, i++);
    t.composer = col(s, i++);
    t.year = sqlite3_column_int(s, i++);
    t.trackNo = sqlite3_column_int(s, i++);
    t.discNo = sqlite3_column_int(s, i++);
    t.duration = sqlite3_column_double(s, i++);
    t.sampleRate = sqlite3_column_int(s, i++);
    t.channels = sqlite3_column_int(s, i++);
    t.bitrate = sqlite3_column_int(s, i++);
    t.tracker = col(s, i++);
    t.formatLong = col(s, i++);
    t.modChannels = sqlite3_column_int(s, i++);
    t.modPatterns = sqlite3_column_int(s, i++);
    t.modOrders = sqlite3_column_int(s, i++);
    t.modInstruments = sqlite3_column_int(s, i++);
    t.modSamples = sqlite3_column_int(s, i++);
    t.modSubsongs = sqlite3_column_int(s, i++);
    t.coverId = sqlite3_column_int64(s, i++);
    t.fileSize = sqlite3_column_int64(s, i++);
    t.fileMtime = sqlite3_column_int64(s, i++);
    t.addedAt = sqlite3_column_int64(s, i++);
    t.lastPlayed = sqlite3_column_int64(s, i++);
    t.playCount = sqlite3_column_int(s, i++);
    t.rating = sqlite3_column_int(s, i++);
    t.missing = sqlite3_column_int(s, i++) != 0;
    t.edited = sqlite3_column_int(s, i++) != 0;
}

void bindAll(sqlite3_stmt* s, const std::vector<std::string>& binds,
             int first = 1) {
    for (size_t i = 0; i < binds.size(); ++i)
        sqlite3_bind_text(s, first + (int)i, binds[i].c_str(),
                          (int)binds[i].size(), SQLITE_TRANSIENT);
}

std::string likePattern(const std::string& tok) {
    std::string p = "%";
    for (char c : tok) {
        if (c == '%' || c == '_' || c == '\\') p += '\\';
        p += c;
    }
    return p + "%";
}

const char* kArtistKey =
    "(CASE WHEN t.album_artist<>'' THEN t.album_artist ELSE t.artist END)";

std::string orderBy(const Query& q) {
    const char* dir = q.ascending ? " ASC" : " DESC";
    const std::string natural =
        std::string("(") + kArtistKey + "='')," + kArtistKey +
        " COLLATE NOCASE, t.album COLLATE NOCASE, t.disc_no, t.track_no, "
        "t.title COLLATE NOCASE";
    auto then = [&](const std::string& key) {
        return key + dir + ", " + natural;
    };
    switch (q.sort) {
        case SortKey::Default:
            switch (q.source) {
                case Source::RecentlyAdded:  return "t.added_at DESC, " + natural;
                case Source::RecentlyPlayed: return "t.last_played DESC";
                case Source::TopPlayed:      return "t.play_count DESC, t.last_played DESC";
                case Source::Playlist:       return "pi.position";
                default:                     return natural;
            }
        case SortKey::Title:       return std::string("t.title COLLATE NOCASE") + dir;
        case SortKey::Artist:
            return std::string("(t.artist=''),t.artist COLLATE NOCASE") + dir +
                   ", t.album COLLATE NOCASE, t.disc_no, t.track_no";
        case SortKey::Album:
            return std::string("(t.album=''),t.album COLLATE NOCASE") + dir +
                   ", t.disc_no, t.track_no, t.title COLLATE NOCASE";
        case SortKey::Genre:       return then("(t.genre=''),t.genre COLLATE NOCASE");
        case SortKey::Year:        return then("t.year");
        case SortKey::Duration:    return std::string("t.duration") + dir;
        case SortKey::Format:      return then("t.format");
        case SortKey::Tracker:     return then("(t.tracker=''),t.tracker COLLATE NOCASE");
        case SortKey::ModChannels: return then("t.mod_channels");
        case SortKey::Bitrate:     return then("t.bitrate");
        case SortKey::SampleRate:  return then("t.sample_rate");
        case SortKey::PlayCount:   return then("t.play_count");
        case SortKey::LastPlayed:  return then("t.last_played");
        case SortKey::Added:       return then("t.added_at");
        case SortKey::Rating:      return then("t.rating");
        case SortKey::Folder:      return std::string("t.folder") + dir + ", t.path";
        case SortKey::TrackNo:     return then("t.disc_no" + std::string(dir) + ", t.track_no");
        case SortKey::PlaylistOrder:
            return q.source == Source::Playlist ? std::string("pi.position") + dir
                                                : natural;
    }
    return natural;
}

std::string fromClause(const Query& q) {
    if (q.source == Source::Playlist)
        return "tracks t JOIN playlist_items pi ON pi.track_id=t.id AND "
               "pi.playlist_id=" + std::to_string(q.playlistId);
    return "tracks t";
}

int64_t now() { return (int64_t)std::time(nullptr); }

}  // namespace

const FacetInfo& facetInfo(Facet f) { return facetSql(f).info; }

std::string facetDisplay(Facet f, const std::string& v) {
    if (f == Facet::Kind)
        return v == "audio" ? "Music" : v == "module" ? "Module" : v;
    if (!v.empty()) return v;
    switch (f) {
        case Facet::Artist:
        case Facet::AlbumArtist: return "Unknown Artist";
        case Facet::Album:       return "Unknown Album";
        case Facet::Genre:       return "Unknown Genre";
        case Facet::Rating:      return "Unrated";
        default:                 return "Unknown";
    }
}

// --------------------------------------------------------------- lifecycle

Catalog::~Catalog() { close(); }

bool Catalog::open(const std::string& dbPath) {
    close();
    path_ = dbPath;
    std::error_code ec;
    fs::path parent = fs::path(dbPath).parent_path();
    if (!parent.empty()) fs::create_directories(parent, ec);
    if (sqlite3_open_v2(dbPath.c_str(), &db_,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                            SQLITE_OPEN_FULLMUTEX,
                        nullptr) != SQLITE_OK) {
        err_ = db_ ? sqlite3_errmsg(db_) : "out of memory";
        close();
        return false;
    }
    sqlite3_busy_timeout(db_, 5000);
    exec("PRAGMA journal_mode=WAL");
    exec("PRAGMA foreign_keys=ON");
    exec("PRAGMA synchronous=NORMAL");
    if (!exec(kSchema)) {
        close();
        return false;
    }
    return true;
}

void Catalog::close() {
    if (db_) sqlite3_close_v2(db_);
    db_ = nullptr;
}

bool Catalog::exec(const char* sql) {
    if (!db_) return false;
    char* msg = nullptr;
    if (sqlite3_exec(db_, sql, nullptr, nullptr, &msg) != SQLITE_OK) {
        err_ = msg ? msg : "sqlite error";
        std::fprintf(stderr, "catalog: %s\n", err_.c_str());
        sqlite3_free(msg);
        return false;
    }
    return true;
}

sqlite3_stmt* Catalog::prepare(const std::string& sql) {
    sqlite3_stmt* s = nullptr;
    if (!db_ || sqlite3_prepare_v2(db_, sql.c_str(), (int)sql.size(), &s,
                                   nullptr) != SQLITE_OK) {
        err_ = db_ ? sqlite3_errmsg(db_) : "no database";
        std::fprintf(stderr, "catalog: %s\n  in: %s\n", err_.c_str(),
                     sql.c_str());
        return nullptr;
    }
    return s;
}

void Catalog::begin()  { exec("BEGIN IMMEDIATE"); }
void Catalog::commit() { exec("COMMIT"); }

// ------------------------------------------------------------------ import

bool Catalog::lookup(const std::string& path, int64_t& id, int64_t& size,
                     int64_t& mtime) {
    sqlite3_stmt* s =
        prepare("SELECT id, file_size, file_mtime FROM tracks WHERE path=?");
    if (!s) return false;
    sqlite3_bind_text(s, 1, path.c_str(), (int)path.size(), SQLITE_TRANSIENT);
    bool found = sqlite3_step(s) == SQLITE_ROW;
    if (found) {
        id = sqlite3_column_int64(s, 0);
        size = sqlite3_column_int64(s, 1);
        mtime = sqlite3_column_int64(s, 2);
    }
    sqlite3_finalize(s);
    return found;
}

int64_t Catalog::upsert(const Track& t) {
    static const char* sql = R"SQL(
INSERT INTO tracks(path, folder, kind, format, title, artist, album,
    album_artist, genre, composer, year, track_no, disc_no, duration,
    sample_rate, channels, bitrate, tracker, format_long, mod_channels,
    mod_patterns, mod_orders, mod_instruments, mod_samples, mod_subsongs,
    sample_names, message, cover_id, file_size, file_mtime, added_at)
VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)
ON CONFLICT(path) DO UPDATE SET
    folder=excluded.folder, kind=excluded.kind, format=excluded.format,
    title       =CASE WHEN edited THEN title        ELSE excluded.title END,
    artist      =CASE WHEN edited THEN artist       ELSE excluded.artist END,
    album       =CASE WHEN edited THEN album        ELSE excluded.album END,
    album_artist=CASE WHEN edited THEN album_artist ELSE excluded.album_artist END,
    genre       =CASE WHEN edited THEN genre        ELSE excluded.genre END,
    composer    =CASE WHEN edited THEN composer     ELSE excluded.composer END,
    year        =CASE WHEN edited THEN year         ELSE excluded.year END,
    track_no    =CASE WHEN edited THEN track_no     ELSE excluded.track_no END,
    disc_no     =CASE WHEN edited THEN disc_no      ELSE excluded.disc_no END,
    duration=excluded.duration, sample_rate=excluded.sample_rate,
    channels=excluded.channels, bitrate=excluded.bitrate,
    tracker=excluded.tracker, format_long=excluded.format_long,
    mod_channels=excluded.mod_channels, mod_patterns=excluded.mod_patterns,
    mod_orders=excluded.mod_orders, mod_instruments=excluded.mod_instruments,
    mod_samples=excluded.mod_samples, mod_subsongs=excluded.mod_subsongs,
    sample_names=excluded.sample_names, message=excluded.message,
    cover_id=excluded.cover_id, file_size=excluded.file_size,
    file_mtime=excluded.file_mtime, missing=0
RETURNING id
)SQL";
    sqlite3_stmt* s = prepare(sql);
    if (!s) return 0;
    int i = 1;
    auto txt = [&](const std::string& v) {
        sqlite3_bind_text(s, i++, v.c_str(), (int)v.size(), SQLITE_TRANSIENT);
    };
    auto num = [&](int64_t v) { sqlite3_bind_int64(s, i++, v); };
    txt(t.path); txt(t.folder); txt(t.kind); txt(t.format); txt(t.title);
    txt(t.artist); txt(t.album); txt(t.albumArtist); txt(t.genre);
    txt(t.composer); num(t.year); num(t.trackNo); num(t.discNo);
    sqlite3_bind_double(s, i++, t.duration);
    num(t.sampleRate); num(t.channels); num(t.bitrate); txt(t.tracker);
    txt(t.formatLong); num(t.modChannels); num(t.modPatterns);
    num(t.modOrders); num(t.modInstruments); num(t.modSamples);
    num(t.modSubsongs); txt(t.sampleNames); txt(t.message); num(t.coverId);
    num(t.fileSize); num(t.fileMtime); num(t.addedAt ? t.addedAt : now());
    int64_t id = 0;
    if (sqlite3_step(s) == SQLITE_ROW) id = sqlite3_column_int64(s, 0);
    else err_ = sqlite3_errmsg(db_);
    sqlite3_finalize(s);
    return id;
}

int64_t Catalog::coverByHash(uint64_t hash) {
    sqlite3_stmt* s = prepare("SELECT id FROM covers WHERE hash=?");
    if (!s) return 0;
    sqlite3_bind_int64(s, 1, (int64_t)hash);
    int64_t id = sqlite3_step(s) == SQLITE_ROW ? sqlite3_column_int64(s, 0) : 0;
    sqlite3_finalize(s);
    return id;
}

int64_t Catalog::addCover(uint64_t hash, int w, int h,
                          const std::vector<uint8_t>& jpeg) {
    sqlite3_stmt* s = prepare(
        "INSERT INTO covers(hash, width, height, jpeg) VALUES(?,?,?,?) "
        "ON CONFLICT(hash) DO UPDATE SET hash=hash RETURNING id");
    if (!s) return 0;
    sqlite3_bind_int64(s, 1, (int64_t)hash);
    sqlite3_bind_int(s, 2, w);
    sqlite3_bind_int(s, 3, h);
    sqlite3_bind_blob(s, 4, jpeg.data(), (int)jpeg.size(), SQLITE_TRANSIENT);
    int64_t id = sqlite3_step(s) == SQLITE_ROW ? sqlite3_column_int64(s, 0) : 0;
    sqlite3_finalize(s);
    return id;
}

// ------------------------------------------------------------------ browse

std::string Catalog::whereClause(const Query& q, std::vector<std::string>& b,
                                 int skipFacet) {
    std::string w = "1";
    switch (q.source) {
        case Source::Audio:          w += " AND t.kind='audio'"; break;
        case Source::Modules:        w += " AND t.kind='module'"; break;
        case Source::RecentlyAdded:
            w += " AND t.added_at >= " + std::to_string(now() - 30 * 86400);
            break;
        case Source::RecentlyPlayed: w += " AND t.last_played>0"; break;
        case Source::TopPlayed:      w += " AND t.play_count>0"; break;
        case Source::Missing:        w += " AND t.missing=1"; break;
        default: break;
    }
    for (size_t i = 0; i < q.filters.size(); ++i) {
        if ((int)i == skipFacet) continue;
        w += std::string(" AND (") + facetSql(q.filters[i].first).expr + ")=?";
        b.push_back(q.filters[i].second);
    }
    if (q.albumSet) {
        w += " AND t.album=? AND ((t.album_artist<>'' AND t.album_artist=?) OR "
             "(t.album_artist='' AND ?='' AND t.folder=?))";
        b.push_back(q.albumName);
        b.push_back(q.albumArtistKey);
        b.push_back(q.albumArtistKey);
        b.push_back(q.albumFolderKey);
    }
    // every search token must appear somewhere in the searchable text
    size_t p = 0;
    const std::string& s = q.search;
    while (p < s.size()) {
        while (p < s.size() && s[p] == ' ') ++p;
        size_t e = s.find(' ', p);
        if (e == std::string::npos) e = s.size();
        if (e > p) {
            w += " AND (t.title||' '||t.artist||' '||t.album||' '||"
                 "t.album_artist||' '||t.genre||' '||t.composer||' '||"
                 "t.tracker||' '||t.format||' '||t.sample_names||' '||"
                 "t.message||' '||t.path) LIKE ? ESCAPE '\\'";
            b.push_back(likePattern(s.substr(p, e - p)));
        }
        p = e;
    }
    return w;
}

std::vector<Track> Catalog::query(const Query& q) {
    std::vector<Track> out;
    std::vector<std::string> binds;
    std::string sql = std::string("SELECT ") + kListColumns + " FROM " +
                      fromClause(q) + " WHERE " + whereClause(q, binds) +
                      " ORDER BY " + orderBy(q);
    sqlite3_stmt* s = prepare(sql);
    if (!s) return out;
    bindAll(s, binds);
    while (sqlite3_step(s) == SQLITE_ROW) {
        out.emplace_back();
        readRow(s, out.back());
    }
    sqlite3_finalize(s);
    return out;
}

std::vector<FacetValue> Catalog::facetValues(const Query& q, Facet f) {
    std::vector<FacetValue> out;
    std::vector<std::string> binds;
    const FacetSql& fs = facetSql(f);
    std::string sql = std::string("SELECT ") + fs.expr +
                      " AS value, COUNT(*) FROM " + fromClause(q) + " WHERE " +
                      whereClause(q, binds) + " GROUP BY value ORDER BY (value=''), " +
                      fs.order;
    sqlite3_stmt* s = prepare(sql);
    if (!s) return out;
    bindAll(s, binds);
    while (sqlite3_step(s) == SQLITE_ROW)
        out.push_back({col(s, 0), sqlite3_column_int(s, 1)});
    sqlite3_finalize(s);
    return out;
}

std::vector<AlbumEntry> Catalog::albums(const Query& q) {
    std::vector<AlbumEntry> out;
    std::vector<std::string> binds;
    std::string sql =
        "SELECT t.album, t.album_artist, "
        "CASE WHEN t.album_artist<>'' THEN '' ELSE t.folder END AS fk, "
        "CASE WHEN t.album_artist<>'' THEN t.album_artist "
        "     WHEN COUNT(DISTINCT t.artist)=1 THEN MAX(t.artist) "
        "     ELSE 'Various Artists' END AS dartist, "
        "COUNT(*), MAX(t.year), MAX(t.cover_id), SUM(t.duration), "
        "CASE WHEN MIN(t.kind)=MAX(t.kind) THEN MIN(t.kind) ELSE 'mixed' END, "
        "CASE WHEN MIN(t.format)=MAX(t.format) THEN MIN(t.format) ELSE '' END "
        "FROM " + fromClause(q) + " WHERE " + whereClause(q, binds) +
        " GROUP BY t.album, t.album_artist, fk "
        "ORDER BY (t.album=''), t.album COLLATE NOCASE, dartist COLLATE NOCASE";
    sqlite3_stmt* s = prepare(sql);
    if (!s) return out;
    bindAll(s, binds);
    while (sqlite3_step(s) == SQLITE_ROW) {
        AlbumEntry a;
        a.album = col(s, 0);
        a.keyAlbumArtist = col(s, 1);
        a.keyFolder = col(s, 2);
        a.artist = col(s, 3);
        a.tracks = sqlite3_column_int(s, 4);
        a.year = sqlite3_column_int(s, 5);
        a.coverId = sqlite3_column_int64(s, 6);
        a.duration = sqlite3_column_double(s, 7);
        a.kind = col(s, 8);
        a.format = col(s, 9);
        out.push_back(std::move(a));
    }
    sqlite3_finalize(s);
    return out;
}

bool Catalog::get(int64_t id, Track& out) {
    sqlite3_stmt* s = prepare(std::string("SELECT ") + kListColumns +
                              ", t.sample_names, t.message FROM tracks t "
                              "WHERE t.id=?");
    if (!s) return false;
    sqlite3_bind_int64(s, 1, id);
    bool ok = sqlite3_step(s) == SQLITE_ROW;
    if (ok) {
        readRow(s, out);
        out.sampleNames = col(s, 35);
        out.message = col(s, 36);
    }
    sqlite3_finalize(s);
    return ok;
}

std::vector<uint8_t> Catalog::coverJpeg(int64_t coverId) {
    std::vector<uint8_t> out;
    sqlite3_stmt* s = prepare("SELECT jpeg FROM covers WHERE id=?");
    if (!s) return out;
    sqlite3_bind_int64(s, 1, coverId);
    if (sqlite3_step(s) == SQLITE_ROW) {
        const uint8_t* p = (const uint8_t*)sqlite3_column_blob(s, 0);
        int n = sqlite3_column_bytes(s, 0);
        if (p && n > 0) out.assign(p, p + n);
    }
    sqlite3_finalize(s);
    return out;
}

int Catalog::trackCount() {
    sqlite3_stmt* s = prepare("SELECT COUNT(*) FROM tracks");
    if (!s) return 0;
    int n = sqlite3_step(s) == SQLITE_ROW ? sqlite3_column_int(s, 0) : 0;
    sqlite3_finalize(s);
    return n;
}

// ------------------------------------------------------------------- edits

bool Catalog::updateTags(const Track& t) {
    sqlite3_stmt* s = prepare(
        "UPDATE tracks SET title=?, artist=?, album=?, album_artist=?, "
        "genre=?, composer=?, year=?, track_no=?, disc_no=?, rating=?, "
        "edited=1 WHERE id=?");
    if (!s) return false;
    int i = 1;
    for (const std::string* v : {&t.title, &t.artist, &t.album,
                                 &t.albumArtist, &t.genre, &t.composer})
        sqlite3_bind_text(s, i++, v->c_str(), (int)v->size(), SQLITE_TRANSIENT);
    sqlite3_bind_int(s, i++, t.year);
    sqlite3_bind_int(s, i++, t.trackNo);
    sqlite3_bind_int(s, i++, t.discNo);
    sqlite3_bind_int(s, i++, t.rating);
    sqlite3_bind_int64(s, i++, t.id);
    bool ok = sqlite3_step(s) == SQLITE_DONE;
    sqlite3_finalize(s);
    return ok;
}

void Catalog::setRating(int64_t id, int rating) {
    if (sqlite3_stmt* s = prepare("UPDATE tracks SET rating=? WHERE id=?")) {
        sqlite3_bind_int(s, 1, rating);
        sqlite3_bind_int64(s, 2, id);
        sqlite3_step(s);
        sqlite3_finalize(s);
    }
}

void Catalog::markPlayed(int64_t id) {
    if (sqlite3_stmt* s = prepare("UPDATE tracks SET play_count=play_count+1, "
                                  "last_played=? WHERE id=?")) {
        sqlite3_bind_int64(s, 1, now());
        sqlite3_bind_int64(s, 2, id);
        sqlite3_step(s);
        sqlite3_finalize(s);
    }
}

void Catalog::setMissing(int64_t id, bool missing) {
    if (sqlite3_stmt* s = prepare("UPDATE tracks SET missing=? WHERE id=?")) {
        sqlite3_bind_int(s, 1, missing ? 1 : 0);
        sqlite3_bind_int64(s, 2, id);
        sqlite3_step(s);
        sqlite3_finalize(s);
    }
}

void Catalog::remove(const std::vector<int64_t>& ids) {
    sqlite3_stmt* s = prepare("DELETE FROM tracks WHERE id=?");
    if (!s) return;
    begin();
    for (int64_t id : ids) {
        sqlite3_bind_int64(s, 1, id);
        sqlite3_step(s);
        sqlite3_reset(s);
    }
    sqlite3_finalize(s);
    exec("DELETE FROM covers WHERE id NOT IN (SELECT cover_id FROM tracks)");
    commit();
}

int Catalog::refreshMissing() {
    std::vector<std::pair<int64_t, std::string>> rows;
    if (sqlite3_stmt* s = prepare("SELECT id, path FROM tracks")) {
        while (sqlite3_step(s) == SQLITE_ROW)
            rows.push_back({sqlite3_column_int64(s, 0), col(s, 1)});
        sqlite3_finalize(s);
    }
    int missing = 0;
    begin();
    for (auto& [id, p] : rows) {
        std::error_code ec;
        bool gone = !fs::is_regular_file(p, ec);
        missing += gone;
        setMissing(id, gone);
    }
    commit();
    return missing;
}

// --------------------------------------------------------------- playlists

std::vector<Playlist> Catalog::playlists() {
    std::vector<Playlist> out;
    sqlite3_stmt* s = prepare(
        "SELECT p.id, p.name, (SELECT COUNT(*) FROM playlist_items i "
        "WHERE i.playlist_id=p.id) FROM playlists p ORDER BY p.name COLLATE NOCASE");
    if (!s) return out;
    while (sqlite3_step(s) == SQLITE_ROW)
        out.push_back({sqlite3_column_int64(s, 0), col(s, 1),
                       sqlite3_column_int(s, 2)});
    sqlite3_finalize(s);
    return out;
}

int64_t Catalog::createPlaylist(const std::string& name) {
    sqlite3_stmt* s = prepare(
        "INSERT INTO playlists(name, created) VALUES(?,?) RETURNING id");
    if (!s) return 0;
    sqlite3_bind_text(s, 1, name.c_str(), (int)name.size(), SQLITE_TRANSIENT);
    sqlite3_bind_int64(s, 2, now());
    int64_t id = sqlite3_step(s) == SQLITE_ROW ? sqlite3_column_int64(s, 0) : 0;
    sqlite3_finalize(s);
    return id;
}

void Catalog::renamePlaylist(int64_t id, const std::string& name) {
    if (sqlite3_stmt* s = prepare("UPDATE playlists SET name=? WHERE id=?")) {
        sqlite3_bind_text(s, 1, name.c_str(), (int)name.size(), SQLITE_TRANSIENT);
        sqlite3_bind_int64(s, 2, id);
        sqlite3_step(s);
        sqlite3_finalize(s);
    }
}

void Catalog::deletePlaylist(int64_t id) {
    if (sqlite3_stmt* s = prepare("DELETE FROM playlists WHERE id=?")) {
        sqlite3_bind_int64(s, 1, id);
        sqlite3_step(s);
        sqlite3_finalize(s);
    }
}

void Catalog::addToPlaylist(int64_t pl, const std::vector<int64_t>& ids) {
    int64_t pos = 0;
    if (sqlite3_stmt* s = prepare("SELECT IFNULL(MAX(position),0) FROM "
                                  "playlist_items WHERE playlist_id=?")) {
        sqlite3_bind_int64(s, 1, pl);
        if (sqlite3_step(s) == SQLITE_ROW) pos = sqlite3_column_int64(s, 0);
        sqlite3_finalize(s);
    }
    sqlite3_stmt* s = prepare("INSERT INTO playlist_items(playlist_id, "
                              "track_id, position) VALUES(?,?,?)");
    if (!s) return;
    begin();
    for (int64_t id : ids) {
        sqlite3_bind_int64(s, 1, pl);
        sqlite3_bind_int64(s, 2, id);
        sqlite3_bind_int64(s, 3, ++pos);
        sqlite3_step(s);
        sqlite3_reset(s);
    }
    commit();
    sqlite3_finalize(s);
}

void Catalog::removeFromPlaylist(int64_t pl, const std::vector<int64_t>& ids) {
    sqlite3_stmt* s = prepare(
        "DELETE FROM playlist_items WHERE playlist_id=? AND track_id=?");
    if (!s) return;
    begin();
    for (int64_t id : ids) {
        sqlite3_bind_int64(s, 1, pl);
        sqlite3_bind_int64(s, 2, id);
        sqlite3_step(s);
        sqlite3_reset(s);
    }
    commit();
    sqlite3_finalize(s);
}

// ---------------------------------------------------------------- settings

std::string Catalog::setting(const std::string& key, const std::string& def) {
    sqlite3_stmt* s = prepare("SELECT value FROM settings WHERE key=?");
    if (!s) return def;
    sqlite3_bind_text(s, 1, key.c_str(), (int)key.size(), SQLITE_TRANSIENT);
    std::string v = sqlite3_step(s) == SQLITE_ROW ? col(s, 0) : def;
    sqlite3_finalize(s);
    return v;
}

void Catalog::setSetting(const std::string& key, const std::string& value) {
    if (sqlite3_stmt* s = prepare("INSERT INTO settings(key, value) VALUES(?,?) "
                                  "ON CONFLICT(key) DO UPDATE SET value=excluded.value")) {
        sqlite3_bind_text(s, 1, key.c_str(), (int)key.size(), SQLITE_TRANSIENT);
        sqlite3_bind_text(s, 2, value.c_str(), (int)value.size(), SQLITE_TRANSIENT);
        sqlite3_step(s);
        sqlite3_finalize(s);
    }
}
