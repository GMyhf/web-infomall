/*
 * query.h — QueryEngine: mmap'd shard index, URL lookup, host search.
 */

#ifndef QUERY_H
#define QUERY_H

#include "common.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <map>
#include <mutex>
#include <algorithm>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <zlib.h>

// ── Mapped Shard File ─────────────────────────────────────────

struct MappedShard {
    int fd = -1;
    size_t file_size = 0;
    void* data = nullptr;
    const ShardFileHeader* header = nullptr;
    const HostBlock* hosts = nullptr;
    const UrlIndexEntry* entries = nullptr;
    const char* url_pool = nullptr;
    bool is_v2 = false;

    bool open(const char* path);
    ~MappedShard();

    MappedShard() = default;
    MappedShard(const MappedShard&) = delete;
    MappedShard& operator=(const MappedShard&) = delete;
    MappedShard(MappedShard&& o) noexcept
        : fd(o.fd), file_size(o.file_size), data(o.data), header(o.header),
          hosts(o.hosts), entries(o.entries), url_pool(o.url_pool), is_v2(o.is_v2) {
        o.fd = -1; o.data = nullptr; o.url_pool = nullptr;
    }
};

// ── Article Reader (data-file access for full article bodies) ──

class ArticleReader {
    std::string data_dir_;
    // fd cache + pread: multiple server workers read concurrently, so there is
    // no shared file position to race on; the mutex only guards the map itself.
    std::unordered_map<std::string, int> open_files_;
    std::mutex files_mtx_;

public:
    struct Article {
        std::string url;
        std::string title;
        std::string body;
        uint32_t date = 0;
        bool valid = true;   // false if CRC mismatch or decompression failed
    };

    explicit ArticleReader(const std::string& data_dir);
    ~ArticleReader();
    ArticleReader(const ArticleReader&) = delete;

    int open_file(const std::string& rel_path);
    Article read_article(const std::string& rel_path, int64_t offset, uint32_t size);
};

// ── Query Engine ──────────────────────────────────────────────

class QueryEngine {
    std::string data_dir_;
    std::string index_dir_;
    MappedShard shards_[NUM_SHARDS];
    ArticleReader reader_;
    int shards_loaded_ = 0;

    // Precomputed data (loaded from disk at init)
    struct YearCount {
        uint32_t year;
        uint32_t count;
    };
    struct TodayEntry {
        uint16_t mmdd;
        std::vector<std::string> urls;
    };
    mutable std::vector<YearCount> year_dist_cached_;
    // Guards the lazy fill of year_dist_cached_ on the slow (no precompute) path,
    // since the server calls get_year_distribution() from multiple worker threads.
    mutable std::mutex year_dist_mtx_;
    std::vector<TodayEntry> today_data_;
    bool stats_cached_ = false;
    uint32_t total_articles_cached_ = 0;
    uint32_t total_hosts_cached_ = 0;
    uint32_t date_min_cached_ = 0;
    uint32_t date_max_cached_ = 0;

    static std::string data_path(uint32_t crawl_date, uint32_t file_seq = 1);
    void load_year_dist();
    void load_today();

public:
    struct UrlWithDate {
        std::string url;
        uint32_t date;
    };
    struct Version {
        uint32_t date;
        int record_count;
    };
    struct HostSummary {
        uint64_t record_count = 0;
        uint64_t unique_url_count = 0;
        uint32_t date_min = 0;
        uint32_t date_max = 0;
        std::map<uint32_t, uint64_t> year_counts;
    };

    QueryEngine(const std::string& data_dir, const std::string& index_dir);

    bool init();

    // Single-page lookup
    ArticleReader::Article get_page(const std::string& url, uint32_t date = 0);

    // Version listing (sorted newest first)
    std::vector<Version> get_versions(const std::string& url);

    // Host substring search — scans all host blocks
    std::vector<std::pair<std::string, uint32_t>> search_host_substring(
            const std::string& substr, int limit = 200);

    // Host URL listing — reads URLs from mmap (v2)
    std::vector<UrlWithDate> get_host_urls(const std::string& host, int limit = 200);
    HostSummary get_host_summary(const std::string& host);

    // URL prefix search — from mmap (v2), linear scan
    std::vector<std::string> search_prefix(const std::string& prefix, int limit = 100);

    // Stats
    void get_stats(uint32_t& total_articles, uint32_t& total_urls,
                   uint32_t& date_min, uint32_t& date_max);

    // Top hosts by entry count
    std::vector<std::pair<std::string, uint32_t>> get_top_hosts(int limit = 15);

    // Random URL
    std::string get_random_url();

    // Year distribution (precomputed, fallback to scan)
    std::vector<YearCount> get_year_distribution();

    // Today in history (precomputed, fallback to scan)
    std::vector<std::string> get_today_in_history(uint32_t mmdd, int limit = 10);

    // Browse by date
    std::vector<UrlWithDate> get_by_date(uint32_t date, int limit = 200);

    // ── Newspaper page-label articles (T-018) ─────────────────
    struct PaperArticle {
        uint32_t page = 0;
        uint64_t id = 0;
        std::string url;
        std::string title;
    };
    struct PaperIssue {
        std::vector<PaperArticle> articles;  // sorted by page, then id
        uint32_t prev_date = 0;              // nearest earlier date with articles, 0 if none
        uint32_t next_date = 0;              // nearest later date with articles, 0 if none
        uint32_t first_date = 0;             // whole collection's range, 0 if empty
        uint32_t last_date = 0;
    };
    // One scan of the paper host's block: the issue for `date` (titles read
    // from the data files, at most `limit` articles) plus navigation dates.
    PaperIssue get_paper_issue(uint32_t date, int limit = 1000);

    // Get article by exact URL + date (for diff)
    ArticleReader::Article get_page_by_date(const std::string& url, uint32_t date);

    // ── Title-based search (hot topic timeline) ──────────────
    // Search by title keywords, returns (url, date, title) sorted by date DESC
    std::vector<TitlePosting> search_by_title(const std::string& query, int limit = 50);

private:
    // Slow fallback methods when no precomputed data is available
    std::vector<std::string> get_today_in_history_slow(uint32_t mmdd, int limit);
    std::vector<YearCount> get_year_distribution_slow();
    std::string get_entry_url(const UrlIndexEntry& ent, int sid);
    // Same URL as get_entry_url, without copying it for v2 shards: the view
    // points into the mmap'd URL pool.  v1 shards read the URL into `scratch`
    // and view that, so the view lives only until `scratch` changes.
    std::string_view entry_url_view(const UrlIndexEntry& ent, int sid, std::string& scratch);

    // Title index (loaded from disk)
    // term → [TitlePosting]  sorted by date DESC, capped at TITLE_INDEX_TOP_K
    struct TitleTerm {
        std::string term;
        std::vector<TitlePosting> postings;
    };
    std::vector<TitleTerm> title_index_;
    void load_title_index();
    const std::vector<TitlePosting>* find_term(const std::string& term) const;
};

#endif // QUERY_H
