#include "importer.h"

#include <algorithm>
#include <filesystem>
#include <unordered_map>
#include <unordered_set>

#include "catalog.h"
#include "images.h"
#include "probe.h"

namespace fs = std::filesystem;

// Cover ids already resolved during this import, so an album's dozen tracks
// with the same embedded picture (or folder image) decode it only once.
struct CoverCache {
    std::unordered_map<uint64_t, int64_t> byHash;   // written covers
    std::unordered_set<uint64_t>          pending;  // thumbnailed, not yet written
};

namespace {

constexpr int kThumbSide = 320;
constexpr int kBatch = 40;

// A probed file waiting to be written. Probing and thumbnailing happen
// outside any transaction; only the quick inserts hold the write lock, so
// the UI's own writes (play counts, settings) never wait on a slow probe.
struct Pending {
    probe::Result r;
    bool          exists = false;
    uint64_t      artHash = 0;
    std::vector<uint8_t> jpeg;   // new thumbnail (empty → cover known/none)
    int           w = 0, h = 0;
};

// -1 unchanged, -2 failed, 0 update, 1 new
int prepareOne(Catalog& cat, const std::string& path, bool force,
               std::string& err, CoverCache& cache, Pending& p) {
    std::string abs = fs::absolute(path).lexically_normal().string();
    int64_t id = 0, size = 0, mtime = 0;
    p.exists = cat.lookup(abs, id, size, mtime);
    if (!probe::probe(abs, p.r, err)) return -2;
    if (p.exists && !force && size == p.r.track.fileSize &&
        mtime == p.r.track.fileMtime) {
        cat.setMissing(id, false);  // a file that came back
        return -1;
    }
    const std::vector<uint8_t>& raw = p.r.art;
    if (!raw.empty()) {
        p.artHash = images::hash64(raw.data(), raw.size());
        if (!cache.byHash.count(p.artHash) && !cache.pending.count(p.artHash)) {
            int64_t known = cat.coverByHash(p.artHash);
            if (known) {
                cache.byHash[p.artHash] = known;
            } else {
                images::Rgba img = images::decode(raw.data(), raw.size());
                p.jpeg = images::makeThumbnailJpeg(img, kThumbSide);
                if (!p.jpeg.empty()) {
                    double s = std::min(1.0, (double)kThumbSide /
                                                 std::max(img.w, img.h));
                    p.w = std::max(1, (int)(img.w * s + 0.5));
                    p.h = std::max(1, (int)(img.h * s + 0.5));
                    cache.pending.insert(p.artHash);
                } else {
                    cache.byHash[p.artHash] = 0;  // undecodable picture
                }
            }
        }
    }
    p.r.art.clear();
    p.r.art.shrink_to_fit();
    return p.exists ? 0 : 1;
}

bool writeOne(Catalog& cat, Pending& p, CoverCache& cache, std::string& err) {
    if (p.artHash) {
        auto it = cache.byHash.find(p.artHash);
        if (it != cache.byHash.end()) {
            p.r.track.coverId = it->second;
        } else if (!p.jpeg.empty()) {
            p.r.track.coverId = cat.addCover(p.artHash, p.w, p.h, p.jpeg);
            cache.byHash[p.artHash] = p.r.track.coverId;
            cache.pending.erase(p.artHash);
        }
    }
    if (!cat.upsert(p.r.track)) {
        err = "database: " + cat.lastError();
        return false;
    }
    return true;
}

}  // namespace

int Importer::importOne(Catalog& cat, const std::string& path, bool force,
                        std::string& err, CoverCache* cachePtr) {
    CoverCache local;
    CoverCache& cache = cachePtr ? *cachePtr : local;
    Pending p;
    int r = prepareOne(cat, path, force, err, cache, p);
    if (r < 0) return r;
    return writeOne(cat, p, cache, err) ? r : -2;
}

Importer::~Importer() {
    cancel();
    if (thread_.joinable()) thread_.join();
}

void Importer::add(const std::vector<std::string>& paths, bool force) {
    std::lock_guard<std::mutex> lk(mu_);
    for (const auto& p : paths) queue_.push_back({p, force});
    if (!status_.running) {
        if (thread_.joinable()) thread_.join();
        cancel_ = false;
        status_ = Status{};
        status_.running = true;
        thread_ = std::thread(&Importer::run, this);
    }
}

void Importer::cancel() {
    cancel_ = true;
    std::lock_guard<std::mutex> lk(mu_);
    queue_.clear();
}

void Importer::wait() {
    if (thread_.joinable()) thread_.join();
}

Importer::Status Importer::status() {
    std::lock_guard<std::mutex> lk(mu_);
    return status_;
}

void Importer::run() {
    Catalog cat;
    if (!cat.open(dbPath_)) {
        std::lock_guard<std::mutex> lk(mu_);
        status_.errors.push_back("cannot open database: " + cat.lastError());
        status_.running = false;
        return;
    }
    CoverCache cache;
    for (;;) {
        std::pair<std::string, bool> job;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (queue_.empty() || cancel_) {
                status_.running = false;
                status_.current.clear();
                break;
            }
            job = queue_.front();
            queue_.pop_front();
        }

        // Expand a folder into its supported files (recursive, sorted).
        std::vector<std::string> files;
        std::error_code ec;
        if (fs::is_directory(job.first, ec)) {
            for (fs::recursive_directory_iterator
                     it(job.first, fs::directory_options::skip_permission_denied |
                                       fs::directory_options::follow_directory_symlink,
                        ec), end;
                 !ec && it != end && !cancel_; it.increment(ec)) {
                if (it->is_regular_file(ec) &&
                    probe::kindOf(it->path().string()) != probe::Kind::None)
                    files.push_back(it->path().string());
            }
            std::sort(files.begin(), files.end());
        } else {
            files.push_back(job.first);
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            status_.total += (int)files.size();
        }

        std::vector<Pending> batch;
        auto flush = [&] {
            if (batch.empty()) return;
            cat.begin();
            for (Pending& p : batch) {
                std::string err;
                bool ok = writeOne(cat, p, cache, err);
                std::lock_guard<std::mutex> lk(mu_);
                if (!ok) {
                    ++status_.failed;
                    status_.errors.push_back(p.r.track.path + ": " + err);
                } else if (p.exists) {
                    ++status_.updated;
                } else {
                    ++status_.added;
                }
            }
            cat.commit();
            batch.clear();
            ++generation_;
        };
        for (const std::string& f : files) {
            if (cancel_) break;
            {
                std::lock_guard<std::mutex> lk(mu_);
                status_.current = f;
            }
            std::string err;
            Pending p;
            int r = prepareOne(cat, f, job.second, err, cache, p);
            {
                std::lock_guard<std::mutex> lk(mu_);
                ++status_.done;
                if (r == -1) {
                    ++status_.unchanged;
                } else if (r == -2) {
                    ++status_.failed;
                    status_.errors.push_back(f + ": " + err);
                    if (status_.errors.size() > 200)
                        status_.errors.erase(status_.errors.begin());
                }
            }
            if (r >= 0) batch.push_back(std::move(p));
            if ((int)batch.size() >= kBatch) flush();
        }
        flush();
    }
}
