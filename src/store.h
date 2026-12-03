/*
 * store.h — Append-only ArticleRecord data file writer.
 */

#ifndef STORE_H
#define STORE_H

#include "common.h"
#include <cstdio>
#include <string>
#include <vector>
#include <map>
#include <unordered_set>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <cerrno>

// ── DataFile Writer ───────────────────────────────────────────

class DataStore {
public:
    // Keep up to this many monthly data files open at once.  Source .dat files
    // interleave months on almost every record (110 of the 112 real datN files
    // change month ~98% of the time), and the archive spans a few hundred
    // months, so the cap must sit above the month count or eviction degrades
    // back into an fsync per record.  Lowered at construction to fit the
    // process's descriptor limit.
    static constexpr size_t DEFAULT_MAX_OPEN_FILES = 512;

    struct StoredRecord {
        std::string file_path;  // relative path within archive
        int64_t offset;         // byte offset within file
        uint32_t size;          // record size in bytes
        int file_seq = 1;       // data_NNNN.dat sequence within the month
        bool ok = false;        // true only after a complete write
    };

    explicit DataStore(const std::string& archive_dir,
                       size_t max_open_files = DEFAULT_MAX_OPEN_FILES);

    ~DataStore() { finish(); }

    DataStore(const DataStore&) = delete;
    DataStore& operator=(const DataStore&) = delete;

    // Compress and write an article. Returns the storage location.
    StoredRecord write_article(
        const std::string& url,
        uint32_t crawl_date,
        const std::string& title,
        const std::string& body);

    // Flush, fsync and close every open data file and fsync its directory.
    // Call before publishing an index so a delayed filesystem error cannot
    // leave index entries pointing at lost data.  This is the durability
    // point: a load that dies earlier leaves its sources tainted, which
    // already requires a rebuild, so syncing on every month switch bought
    // nothing but time.
    bool finish();

    // fsync calls issued so far (files and directories).  Lets tests pin that
    // the count tracks files, not month switches.
    uint64_t sync_count() const { return sync_count_; }
    size_t max_open_files() const { return max_open_; }

private:
    struct OpenFile {
        FILE* file = nullptr;
        std::string rel_path;   // YYYYMM/data_NNNN.dat
        int64_t size = 0;
        int seq = 1;
        uint64_t last_use = 0;
    };

    std::string archive_dir_;
    std::map<std::string, OpenFile> open_;  // YYYYMM -> its current data file
    size_t max_open_;
    uint64_t use_clock_ = 0;
    uint64_t sync_count_ = 0;
    bool failed_ = false;
    std::unordered_set<std::string> validated_files_;

    static std::string date_to_month(uint32_t d);
    OpenFile* file_for_month(const std::string& month);
    OpenFile* open_file(const std::string& month, int seq);
    bool close_file(std::map<std::string, OpenFile>::iterator it);
    bool validate_existing_file(FILE* file, int64_t file_size,
                                const std::string& path) const;
    int latest_file_sequence(const std::string& month) const;
};

#endif // STORE_H
