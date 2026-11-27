#pragma once

// Background import: files and folders (recursively) are probed and upserted
// into the catalog on a worker thread with its own SQLite connection. The UI
// polls status() and reloads when `generation` changes (one bump per
// committed batch).

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class Catalog;
struct CoverCache;

class Importer {
public:
    explicit Importer(std::string dbPath) : dbPath_(std::move(dbPath)) {}
    ~Importer();

    // Queue files and/or folders. Starts the worker if idle.
    void add(const std::vector<std::string>& paths, bool force = false);
    void cancel();
    void wait();     // block until the queue is drained (CLI import)

    struct Status {
        bool        running = false;
        int         total = 0, done = 0;
        int         added = 0, updated = 0, unchanged = 0, failed = 0;
        std::string current;                   // file being probed
        std::vector<std::string> errors;       // "path: reason" (last 200)
    };
    Status status();
    uint64_t generation() const { return generation_.load(); }

    // Synchronous import of one file into an open connection — used by the
    // worker and handy for tests. Returns +1 added, 0 updated, -1 unchanged,
    // -2 failed (err set).
    static int importOne(Catalog& cat, const std::string& path,
                         bool force, std::string& err,
                         CoverCache* cache);

private:
    void run();

    std::string dbPath_;
    std::thread thread_;
    std::mutex  mu_;
    std::deque<std::pair<std::string, bool>> queue_;  // (path, force)
    Status      status_;
    std::atomic<bool>     cancel_{false};
    std::atomic<uint64_t> generation_{0};
};
