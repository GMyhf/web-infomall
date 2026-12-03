/*
 * store.cpp — Write ArticleRecord to append-only data files.
 *
 * Organizes data files by year/month like Depot's DptGroupUp.
 * Each data file is a sequence of ArticleRecord binary blobs.
 */

#include "store.h"
#include <zlib.h>
#include <cstring>
#include <cstdio>
#include <dirent.h>
#include <sys/resource.h>

// ── DataFile Writer ───────────────────────────────────────────

DataStore::DataStore(const std::string& archive_dir, size_t max_open_files)
    : archive_dir_(archive_dir), max_open_(max_open_files > 0 ? max_open_files : 1) {
    // Each open month holds one descriptor.  Raise the soft limit toward the
    // hard limit if that is what it takes, and otherwise shrink the cap so an
    // open never fails with EMFILE; 64 descriptors stay free for the rest of
    // the loader (source file, index output, directory syncs).
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE, &limit) == 0 && limit.rlim_cur != RLIM_INFINITY) {
        const rlim_t wanted = static_cast<rlim_t>(max_open_) + 64;
        if (limit.rlim_cur < wanted) {
            struct rlimit raised = limit;
            raised.rlim_cur = (limit.rlim_max == RLIM_INFINITY || limit.rlim_max >= wanted)
                ? wanted : limit.rlim_max;
            if (setrlimit(RLIMIT_NOFILE, &raised) == 0) limit = raised;
        }
        if (limit.rlim_cur < wanted)
            max_open_ = limit.rlim_cur > 65 ? static_cast<size_t>(limit.rlim_cur - 64) : 1;
    }
    // Create top-level directories once at construction
    if ((mkdir(archive_dir_.c_str(), 0755) != 0 && errno != EEXIST) ||
        (mkdir((archive_dir_ + "/data").c_str(), 0755) != 0 && errno != EEXIST)) {
        fprintf(stderr, "ERROR: Cannot create archive directory %s: %s\n",
                archive_dir_.c_str(), strerror(errno));
        failed_ = true;
    }
}

// Compress and write an article. Returns the storage location.
DataStore::StoredRecord DataStore::write_article(
    const std::string& url,
    uint32_t crawl_date,
    const std::string& title,
    const std::string& body)
{
    StoredRecord loc;
    if (failed_ || !valid_archive_url(url) || !valid_crawl_date(crawl_date)) return loc;

    if (url.size() > UINT32_MAX || title.size() > UINT32_MAX ||
        body.size() > MAX_BODY_SIZE) {
        fprintf(stderr, "ERROR: Article fields exceed the supported size limit\n");
        return loc;
    }

    // Compress body with zlib
    std::vector<uint8_t> compressed;
    bool is_compressed = false;
    uint32_t body_orig_len = body.size();

    if (body.size() > 50) {  // Only compress if it's worth it
        uLongf bound = compressBound(body.size());
        compressed.resize(bound);
        int ret = ::compress(
            compressed.data(), &bound,
            reinterpret_cast<const Bytef*>(body.data()), body.size());
        if (ret == Z_OK && bound < body.size() * 0.95) {
            compressed.resize(bound);
            is_compressed = true;
        } else {
            compressed.clear();
        }
    }

    uint32_t body_compr_len = is_compressed ? static_cast<uint32_t>(compressed.size()) : body.size();
    uint64_t stored_size = static_cast<uint64_t>(ArticleRecord::HEADER_SIZE)
        + url.size() + title.size() + body_compr_len;
    if (stored_size > MAX_RECORD_SIZE) return loc;
    uint32_t record_size = static_cast<uint32_t>(stored_size);

    // Allocate and fill record
    std::vector<char> buf(record_size, 0);
    auto* rec = reinterpret_cast<ArticleRecord*>(buf.data());
    rec->magic = ARTICLE_MAGIC;
    rec->flags = (is_compressed ? 1 : 0);
    rec->crawl_date = crawl_date;
    rec->url_len = url.size();
    rec->title_len = title.size();
    rec->body_compr_len = body_compr_len;
    rec->body_orig_len = body_orig_len;
    rec->record_size = record_size;
    rec->mini_hash = mini_hash(url);
    rec->crc32 = 0;

    memcpy(const_cast<char*>(rec->url()), url.data(), url.size());
    memcpy(const_cast<char*>(rec->title()), title.data(), title.size());
    if (is_compressed) {
        memcpy(const_cast<char*>(rec->body()), compressed.data(), compressed.size());
    } else {
        memcpy(const_cast<char*>(rec->body()), body.data(), body.size());
    }

    // Compute CRC-32 over the full record
    rec->crc32 = compute_record_crc32(rec);

    const std::string month = date_to_month(crawl_date);
    OpenFile* out = file_for_month(month);
    if (!out) return loc;

    if (out->size + record_size > MAX_DAT_FILE) {
        const int next_seq = out->seq + 1;
        if (!close_file(open_.find(month))) return loc;
        if (!(out = open_file(month, next_seq))) return loc;
    }
    out->last_use = ++use_clock_;

    loc.file_path = out->rel_path;
    loc.offset = out->size;
    loc.size = record_size;
    loc.file_seq = out->seq;

    if (fwrite(buf.data(), 1, record_size, out->file) != record_size) {
        fprintf(stderr, "ERROR: write failed for %s\n", out->rel_path.c_str());
        failed_ = true;
        return loc;
    }
    out->size += record_size;
    loc.ok = true;
    return loc;
}

std::string DataStore::date_to_month(uint32_t d) {
    // YYYYMMDD → YYYYMM
    char buf[16];
    snprintf(buf, sizeof(buf), "%04u%02u", d / 10000, (d / 100) % 100);
    return buf;
}

DataStore::OpenFile* DataStore::file_for_month(const std::string& month) {
    auto it = open_.find(month);
    if (it != open_.end()) return &it->second;
    if (failed_) return nullptr;
    if (open_.size() >= max_open_) {
        // Evict the least recently written month.  Its file is synced on the
        // way out, exactly as every file used to be on every switch.
        auto lru = open_.begin();
        for (auto cand = open_.begin(); cand != open_.end(); ++cand)
            if (cand->second.last_use < lru->second.last_use) lru = cand;
        if (!close_file(lru)) return nullptr;
    }
    return open_file(month, latest_file_sequence(month));
}

bool DataStore::close_file(std::map<std::string, OpenFile>::iterator it) {
    OpenFile& entry = it->second;
    const std::string month = it->first;
    int saved_errno = 0;
    if (fflush(entry.file) != 0) saved_errno = errno;
    if (saved_errno == 0) {
        sync_count_++;
        if (!fsync_file_descriptor(fileno(entry.file))) saved_errno = errno;
    }
    if (fclose(entry.file) != 0 && saved_errno == 0) saved_errno = errno;
    const std::string rel_path = entry.rel_path;
    open_.erase(it);
    if (saved_errno != 0) {
        fprintf(stderr, "ERROR: Cannot flush %s: %s\n", rel_path.c_str(), strerror(saved_errno));
        failed_ = true;
        return false;
    }
    const std::string month_dir = archive_dir_ + "/data/" + month;
    sync_count_++;
    if (!fsync_directory_path(month_dir)) {
        fprintf(stderr, "ERROR: Cannot sync %s: %s\n", month_dir.c_str(), strerror(errno));
        failed_ = true;
        return false;
    }
    return true;
}

bool DataStore::finish() {
    bool ok = true;
    while (!open_.empty()) {
        if (!close_file(open_.begin())) ok = false;
    }
    return ok && !failed_;
}

int DataStore::latest_file_sequence(const std::string& month) const {
    std::string dir = archive_dir_ + "/data/" + month;
    DIR* dp = opendir(dir.c_str());
    if (!dp) return 1;

    int latest = 1;
    while (dirent* ent = readdir(dp)) {
        int seq = 0;
        char trailing = 0;
        if (sscanf(ent->d_name, "data_%d.dat%c", &seq, &trailing) == 1 && seq > latest)
            latest = seq;
    }
    closedir(dp);
    return latest;
}

bool DataStore::validate_existing_file(FILE* file, int64_t file_size,
                                       const std::string& path) const {
    int64_t offset = 0;
    while (offset < file_size) {
        if (fseeko(file, offset, SEEK_SET) != 0) return false;
        ArticleRecord header = {};
        if (fread(&header, sizeof(header), 1, file) != 1 ||
            header.magic != ARTICLE_MAGIC ||
            header.record_size < ArticleRecord::HEADER_SIZE ||
            header.record_size > MAX_RECORD_SIZE ||
            !valid_crawl_date(header.crawl_date)) {
            fprintf(stderr, "ERROR: Invalid existing record at offset %lld in %s\n",
                    static_cast<long long>(offset), path.c_str());
            return false;
        }
        uint64_t payload_size = static_cast<uint64_t>(ArticleRecord::HEADER_SIZE)
            + header.url_len + header.title_len + header.body_compr_len;
        if (payload_size != header.record_size ||
            static_cast<uint64_t>(offset) + header.record_size >
                static_cast<uint64_t>(file_size)) {
            fprintf(stderr, "ERROR: Truncated existing record at offset %lld in %s\n",
                    static_cast<long long>(offset), path.c_str());
            return false;
        }
        offset += header.record_size;
    }
    return fseeko(file, 0, SEEK_END) == 0;
}

DataStore::OpenFile* DataStore::open_file(const std::string& month, int seq) {
    std::string dir = archive_dir_ + "/data/" + month;
    bool created_dir = mkdir(dir.c_str(), 0755) == 0;
    if (!created_dir && errno != EEXIST) {
        fprintf(stderr, "ERROR: Cannot create %s: %s\n", dir.c_str(), strerror(errno));
        failed_ = true;
        return nullptr;
    }
    if (created_dir) {
        sync_count_++;
        if (!fsync_directory_path(archive_dir_ + "/data")) {
            fprintf(stderr, "ERROR: Cannot sync data directory: %s\n", strerror(errno));
            failed_ = true;
            return nullptr;
        }
    }

    char fname[64];
    snprintf(fname, sizeof(fname), "/data_%04d.dat", seq);
    const std::string full = dir + fname;

    FILE* file = fopen(full.c_str(), "a+b");
    if (!file) {
        fprintf(stderr, "ERROR: Cannot open %s: %s\n", full.c_str(), strerror(errno));
        failed_ = true;
        return nullptr;
    }
    int64_t size = -1;
    if (fseeko(file, 0, SEEK_END) != 0 || (size = ftello(file)) < 0) {
        fprintf(stderr, "ERROR: Cannot seek %s: %s\n", full.c_str(), strerror(errno));
        fclose(file);
        failed_ = true;
        return nullptr;
    }
    if (size > 0 && validated_files_.insert(full).second &&
        !validate_existing_file(file, size, full)) {
        fclose(file);
        failed_ = true;
        return nullptr;
    }
    OpenFile& entry = open_[month];
    entry.file = file;
    entry.rel_path = month + fname;
    entry.size = size;
    entry.seq = seq;
    entry.last_use = ++use_clock_;
    return &entry;
}
