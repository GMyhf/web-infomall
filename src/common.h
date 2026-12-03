/*
 * common.h — Core data structures for the Web InfoMall archive system.
 *
 * Follows the Depot TWebPageData pattern: fixed header + variable data buffer.
 * Simplified for news articles (no HTTP headers, just title + body).
 */

#ifndef COMMON_H
#define COMMON_H

#include <cstdint>
#include <cstring>
#include <cctype>
#include <string>
#include <string_view>
#include <vector>
#include <algorithm>
#include <cstddef>
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#include <zlib.h>

// ── Constants ─────────────────────────────────────────────────

constexpr uint32_t ARTICLE_MAGIC   = 0x494E464F;  // "INFO"
constexpr uint32_t SHARD_MAGIC_V1  = 0x49445820;  // "IDX " (original format)
constexpr uint32_t SHARD_MAGIC     = 0x49445821;  // "IDX!" (v2: URL pool embedded)
constexpr int      NUM_SHARDS      = 37;           // Prime, ~Depot's 39
constexpr int      HOST_HASH_LEN   = 32;
constexpr int64_t  MAX_DAT_FILE    = 2LL * 1024 * 1024 * 1024; // 2GB
constexpr uint32_t MAX_RECORD_SIZE = 64u * 1024 * 1024;         // 64MB safety cap
constexpr uint32_t MAX_BODY_SIZE   = 256u * 1024 * 1024;        // decompressed body cap
constexpr uint32_t MAX_URL_LEN     = 2048;         // Max URL length stored inline
constexpr uint32_t URL_PREFIX_LEN  = 64;           // For prefix search optimization

// ── Article Storage Format ────────────────────────────────────

#pragma pack(push, 1)
struct ArticleRecord {
    uint32_t magic;          // ARTICLE_MAGIC
    uint32_t flags;          // bit 0: compressed, bit 1: gb2312→utf8
    uint32_t crawl_date;     // YYYYMMDD
    uint32_t url_len;
    uint32_t title_len;
    uint32_t body_compr_len; // compressed body size (0 = uncompressed)
    uint32_t body_orig_len;  // original body size
    uint32_t record_size;    // total size including this header
    uint32_t mini_hash;      // FNV-1a folded to 32 bits (quick check, NOT MD5)
    uint32_t crc32;          // CRC-32 of entire record (0 = not computed, backward compat)

    // After header:
    //   char url[url_len]
    //   char title[title_len]
    //   char body[body_compr_len]

    const char* url()   const { return reinterpret_cast<const char*>(this + 1); }
    const char* title() const { return url() + url_len; }
    const char* body()  const { return title() + title_len; }
    uint32_t body_len() const { return body_compr_len; }

    static constexpr uint32_t HEADER_SIZE = 40;
};
#pragma pack(pop)

// ── URL Index Entry ───────────────────────────────────────────

#pragma pack(push, 1)
struct UrlIndexEntry {
    uint64_t url_hash;       // first 8 bytes of FNV-1a(URL) — sort key
    uint32_t crawl_date;     // YYYYMMDD — secondary sort (DESC)
    uint32_t file_offset;    // byte offset in the data file (fits ≤2GB)
    uint16_t record_size;    // record size in data file
    uint16_t url_len;        // URL length stored in string pool
    uint32_t url_offset;     // byte offset into URL string pool (at end of shard)
    uint32_t reserved;       // data_NNNN.dat sequence (0 means legacy sequence 1)
    // Total: 8 + 4 + 4 + 2 + 2 + 4 + 4 = 28 bytes (unchanged size)
    // In v2+ shard files, the URL is at: url_pool_base + url_offset
};
#pragma pack(pop)

// ── Host Block (embedded index) ───────────────────────────────

#pragma pack(push, 1)
struct HostBlock {
    char     host[HOST_HASH_LEN];  // hostname, \0-padded to 32 bytes
    uint32_t first_entry;          // index into UrlIndexEntry array
    uint32_t entry_count;          // number of entries for this host
    // Total: 32 + 4 + 4 = 40 bytes
};
#pragma pack(pop)

// ── Shard File Header ─────────────────────────────────────────

#pragma pack(push, 1)
struct ShardFileHeader {
    uint32_t magic;          // SHARD_MAGIC (v2) or SHARD_MAGIC_V1 (legacy)
    uint32_t entry_count;    // number of UrlIndexEntry records
    uint32_t host_count;     // number of HostBlock records
    uint32_t url_pool_size;  // size of URL string pool in bytes (0 in v1)
    // Followed by:
    //   HostBlock hosts[host_count]      (sorted by host)
    //   UrlIndexEntry entries[entry_count] (sorted by host, url_hash, crawl_date DESC)
    //   char url_pool[url_pool_size]      (concatenated length-delimited URLs)
};
#pragma pack(pop)

// ── Archive Metadata ──────────────────────────────────────────

struct ArchiveMeta {
    uint32_t total_articles;
    uint32_t total_urls;
    uint32_t date_min;
    uint32_t date_max;
};

// Persist a directory entry after an atomic rename or file creation. Linux
// requires this in addition to fsyncing the file itself. Some platforms do not
// support fsync on directories; EINVAL is treated as a best-effort success on
// macOS while real I/O errors are still reported.
inline bool fsync_file_descriptor(int fd) {
    int result;
    do {
        result = ::fsync(fd);
    } while (result != 0 && errno == EINTR);
    return result == 0;
}

inline bool fsync_directory_path(const std::string& path) {
    int flags = O_RDONLY;
#ifdef O_DIRECTORY
    flags |= O_DIRECTORY;
#endif
    int fd = ::open(path.c_str(), flags);
    if (fd < 0) return false;
    int result = fsync_file_descriptor(fd) ? 0 : -1;
#ifdef __APPLE__
    if (result != 0 && errno == EINVAL) result = 0;
#endif
    int saved_errno = errno;
    if (::close(fd) != 0 && result == 0) {
        result = -1;
        saved_errno = errno;
    }
    if (result != 0) errno = saved_errno;
    return result == 0;
}

inline bool fsync_parent_directory(const std::string& path) {
    size_t slash = path.find_last_of('/');
    std::string parent = slash == std::string::npos ? "." :
                         slash == 0 ? "/" : path.substr(0, slash);
    return fsync_directory_path(parent);
}

// ── Hash Functions ────────────────────────────────────────────

// URL hash — 64-bit FNV-1a (NOT MD5, despite historical naming elsewhere).
// Used as the primary sort/lookup key for UrlIndexEntry.
inline uint64_t url_hash(const std::string& url) {
    // FNV-1a 64-bit hash
    uint64_t fnv = 14695981039346656037ULL;
    const uint8_t* data = reinterpret_cast<const uint8_t*>(url.data());
    size_t len = url.size();
    for (size_t i = 0; i < len; i++) {
        fnv ^= data[i];
        fnv *= 1099511628211ULL;
    }
    return fnv;
}

// Mini hash (FNV-1a ≫32 XOR lower 32 bits) — for quick record verification.
// NOTE: This is NOT MD5; it's the 64-bit FNV-1a hash folded to 32 bits.
inline uint32_t mini_hash(const std::string& url) {
    uint64_t h = url_hash(url);
    return static_cast<uint32_t>(h & 0xFFFFFFFF) ^ static_cast<uint32_t>(h >> 32);
}

// Host-based shard assignment (Depot's HashUrlFunciton pattern)
// XOR hostname characters, mod NUM_SHARDS
inline int shard_for_url(const std::string& url) {
    // Extract host
    const char* start = url.c_str();
    if (strncmp(start, "http://", 7) == 0) start += 7;
    else if (strncmp(start, "https://", 8) == 0) start += 8;
    const char* end = start;
    while (*end && *end != '/' && *end != ':' && *end != '?') end++;

    // XOR hostname bytes (Depot pattern)
    uint32_t h = 0;
    for (const char* p = start; p < end; p++) {
        h ^= static_cast<uint8_t>(*p);
        h = (h << 5) | (h >> 27);  // rotate
    }
    return static_cast<int>(h % NUM_SHARDS);
}

// Host-based shard assignment (direct host string)
inline int shard_for_host(const std::string& host) {
    uint32_t h = 0;
    for (size_t i = 0; i < host.size(); i++) {
        h ^= static_cast<uint8_t>(host[i]);
        h = (h << 5) | (h >> 27);
    }
    return static_cast<int>(h % NUM_SHARDS);
}

// ── URL Helpers ───────────────────────────────────────────────

inline bool has_http_scheme(std::string_view url) {
    auto starts_with_ci = [&](const char* prefix, size_t len) {
        if (url.size() < len) return false;
        for (size_t i = 0; i < len; i++) {
            if (std::tolower(static_cast<unsigned char>(url[i])) != prefix[i]) return false;
        }
        return true;
    };
    return starts_with_ci("http://", 7) || starts_with_ci("https://", 8);
}

// The host part of a URL, as written (not lowercased).  Stops at the first
// '/', ':', '?' or NUL, exactly like the historical c_str() scan did.
inline std::string_view url_host_slice(std::string_view url) {
    size_t start = 0;
    if (url.size() >= 7 && has_http_scheme(url))
        start = (url.size() >= 8 &&
                 std::tolower(static_cast<unsigned char>(url[4])) == 's' ? 8 : 7);
    size_t end = start;
    while (end < url.size() && url[end] && url[end] != '/' && url[end] != ':' &&
           url[end] != '?') end++;
    return url.substr(start, end - start);
}

// extract_host(url) == lowercase_host, without allocating.  Hot paths scan
// every entry of a host block; on a large host that was two heap allocations
// per entry.
inline bool url_host_equals(std::string_view url, std::string_view lowercase_host) {
    std::string_view host = url_host_slice(url);
    if (host.size() != lowercase_host.size()) return false;
    for (size_t i = 0; i < host.size(); i++) {
        if (static_cast<char>(std::tolower(static_cast<unsigned char>(host[i]))) !=
            lowercase_host[i]) return false;
    }
    return true;
}

inline std::string extract_host(const std::string& url) {
    std::string host(url_host_slice(url));
    // Lowercase (safe for signed char by casting to unsigned char)
    std::transform(host.begin(), host.end(), host.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return host;
}

inline bool valid_archive_url(const std::string& url) {
    if (url.empty() || url.size() > MAX_URL_LEN || !has_http_scheme(url) ||
        extract_host(url).empty()) return false;
    for (unsigned char c : url) {
        if (c <= 0x20 || c == 0x7F) return false;
    }
    return true;
}

inline bool is_leap_year(uint32_t year) {
    return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
}

inline bool valid_crawl_date(uint32_t date) {
    uint32_t year = date / 10000;
    uint32_t month = (date / 100) % 100;
    uint32_t day = date % 100;
    if (year == 0 || year > 9999 || month == 0 || month > 12 || day == 0) return false;
    static constexpr uint8_t DAYS_IN_MONTH[] =
        {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    uint32_t max_day = DAYS_IN_MONTH[month - 1];
    if (month == 2 && is_leap_year(year)) max_day++;
    return day <= max_day;
}

// ── Newspaper page-label articles (T-018) ──────────────────────
//
// 586,746 source records (ids 1500000000-1500586754) carry a newspaper page
// label in their url= field instead of a URL: "YYYY年MM月DD日-N版", GB18030
// encoded.  Several articles share one label, so the label cannot address an
// article on its own.  The loader maps each one to a synthetic URL built from
// the label and the record's dataset-wide unique id:
//
//     http://paper.infomall.invalid/YYYY/MM/DD/N/<id>
//
// .invalid is reserved (RFC 2606) and never resolves, so the address cannot
// be mistaken for a real site.  The URL passes valid_archive_url unchanged,
// which is the point: URL validation is not relaxed to admit these records.
constexpr const char* PAPER_HOST = "paper.infomall.invalid";
constexpr const char* PAPER_URL_PREFIX = "http://paper.infomall.invalid/";

// The synthetic URL for a page-label record, or "" when `label` is not
// exactly a page label (page given as 1 or 2 digits, zero-padded or not), its date disagrees with the record's crawl date, or
// the id is not positive.  Anything else that is not a URL stays rejected.
inline std::string paper_label_url(const std::string& label, uint32_t crawl_date, long long id) {
    auto digits = [&](size_t pos, size_t count) {
        for (size_t i = pos; i < pos + count; i++)
            if (label[i] < '0' || label[i] > '9') return false;
        return true;
    };
    auto bytes = [&](size_t pos, const char* expected) {
        return label.compare(pos, 2, expected, 2) == 0;
    };
    // YYYY 年 MM 月 DD 日 - N{1,2} 版  →  15 bytes + page digits + 2
    if (id <= 0 || (label.size() != 18 && label.size() != 19)) return "";
    const size_t page_len = label.size() - 17;
    if (!digits(0, 4) || !bytes(4, "\xc4\xea") || !digits(6, 2) || !bytes(8, "\xd4\xc2") ||
        !digits(10, 2) || !bytes(12, "\xc8\xd5") || label[14] != '-' ||
        !digits(15, page_len) || !bytes(15 + page_len, "\xb0\xe6"))
        return "";
    // From 2008 the source zero-pads the page ("-01版"); earlier years do
    // not ("-1版").  Both name the same page, so the URL carries the plain
    // number.  Page 0 does not exist.
    const unsigned page = static_cast<unsigned>(std::stoul(label.substr(15, page_len)));
    if (page == 0) return "";
    const uint32_t label_date = static_cast<uint32_t>(
        std::stoul(label.substr(0, 4) + label.substr(6, 2) + label.substr(10, 2)));
    if (label_date != crawl_date || !valid_crawl_date(label_date)) return "";
    return std::string(PAPER_URL_PREFIX) + label.substr(0, 4) + "/" + label.substr(6, 2) + "/" +
           label.substr(10, 2) + "/" + std::to_string(page) + "/" + std::to_string(id);
}

// Parse a synthetic page-label URL back into its parts.  Strict: exactly the
// shape paper_label_url produces.
inline bool parse_paper_url(std::string_view url, uint32_t& date, uint32_t& page, uint64_t& id) {
    const std::string_view prefix = PAPER_URL_PREFIX;
    if (url.size() <= prefix.size() || url.substr(0, prefix.size()) != prefix) return false;
    std::string_view rest = url.substr(prefix.size());   // YYYY/MM/DD/N/ID
    uint64_t parts[5] = {};
    size_t lens[5] = {};
    for (int k = 0; k < 5; k++) {
        size_t n = 0;
        while (n < rest.size() && rest[n] >= '0' && rest[n] <= '9') {
            if (n >= 19) return false;
            parts[k] = parts[k] * 10 + static_cast<uint64_t>(rest[n] - '0');
            n++;
        }
        if (n == 0) return false;
        lens[k] = n;
        rest.remove_prefix(n);
        if (k < 4) {
            if (rest.empty() || rest[0] != '/') return false;
            rest.remove_prefix(1);
        }
    }
    if (!rest.empty() || lens[0] != 4 || lens[1] != 2 || lens[2] != 2 || lens[3] > 2 ||
        parts[3] == 0 || parts[4] == 0 ||
        (lens[3] == 2 && parts[3] < 10) ||                     // page "04"
        std::to_string(parts[4]).size() != lens[4]) return false;  // id "0123"
    date = static_cast<uint32_t>(parts[0] * 10000 + parts[1] * 100 + parts[2]);
    if (!valid_crawl_date(date)) return false;
    page = static_cast<uint32_t>(parts[3]);
    id = parts[4];
    return true;
}

inline int64_t crawl_date_ordinal(uint32_t date) {
    if (!valid_crawl_date(date)) return -1;
    uint32_t year = date / 10000;
    uint32_t month = (date / 100) % 100;
    uint32_t day = date % 100;
    static constexpr uint16_t DAYS_BEFORE_MONTH[] =
        {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
    uint64_t y = year - 1;
    uint64_t days = y * 365 + y / 4 - y / 100 + y / 400;
    days += DAYS_BEFORE_MONTH[month - 1] + day - 1;
    if (month > 2 && is_leap_year(year)) days++;
    return static_cast<int64_t>(days);
}

// ── Comparators ───────────────────────────────────────────────

// Comparator for entries sorted by url_hash (used in binary search)
inline bool entry_by_url_hash(const UrlIndexEntry& a, const UrlIndexEntry& b) {
    return a.url_hash < b.url_hash;
}

inline bool host_cmp(const HostBlock& a, const HostBlock& b) {
    return strncmp(a.host, b.host, HOST_HASH_LEN) < 0;
}

// ── Binary Search Helpers ─────────────────────────────────────

// Find first entry with given url_hash (lower_bound on sorted array)
inline const UrlIndexEntry* find_first(const UrlIndexEntry* entries, uint32_t count, uint64_t hash) {
    int lo = 0, hi = static_cast<int>(count);
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (entries[mid].url_hash < hash) lo = mid + 1;
        else hi = mid;
    }
    return (lo < static_cast<int>(count) && entries[lo].url_hash == hash) ? &entries[lo] : nullptr;
}

// Bounds-check an entry's slice against the URL pool.
inline bool entry_in_pool(const UrlIndexEntry& e, uint32_t pool_size) {
    // Use 64-bit math so url_offset + url_len cannot wrap.
    return static_cast<uint64_t>(e.url_offset) + e.url_len <= pool_size;
}

// Get URL string from v2 shard's URL pool
inline std::string entry_url(const UrlIndexEntry& e, const char* url_pool,
                             uint32_t pool_size) {
    if (!url_pool || e.url_len == 0 || !entry_in_pool(e, pool_size)) return "";
    return std::string(url_pool + e.url_offset, e.url_len);
}

// Check if entry's URL starts with prefix (from v2 URL pool)
inline bool entry_url_has_prefix(const UrlIndexEntry& e, const char* url_pool,
                                  const std::string& prefix, uint32_t pool_size) {
    if (!url_pool || e.url_len < prefix.size() || !entry_in_pool(e, pool_size)) return false;
    return memcmp(url_pool + e.url_offset, prefix.data(), prefix.size()) == 0;
}

// Check if entry's host (extracted from URL in pool) contains substr
// For search_host_substring: does URL's host part match?
inline bool entry_host_contains(const UrlIndexEntry& e, const char* url_pool,
                                 const std::string& substr, uint32_t pool_size) {
    if (!url_pool || e.url_len == 0 || !entry_in_pool(e, pool_size)) return false;
    std::string_view url(url_pool + e.url_offset, e.url_len);
    // Extract host from URL
    auto pos = url.find("://");
    if (pos != std::string_view::npos) url.remove_prefix(pos + 3);
    auto end = url.find_first_of("/:?");
    std::string_view host = (end != std::string_view::npos) ? url.substr(0, end) : url;
    // Case-insensitive substring search
    auto it = std::search(host.begin(), host.end(), substr.begin(), substr.end(),
        [](char a, char b) { return std::tolower(static_cast<unsigned char>(a))
                                  == std::tolower(static_cast<unsigned char>(b)); });
    return it != host.end();
}

// Find HostBlock by hostname
inline const HostBlock* find_host(const HostBlock* hosts, uint32_t count, const std::string& host) {
    char key[HOST_HASH_LEN] = {};
    strncpy(key, host.c_str(), HOST_HASH_LEN - 1);
    int lo = 0, hi = static_cast<int>(count);
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        int cmp = strncmp(hosts[mid].host, key, HOST_HASH_LEN);
        if (cmp < 0) lo = mid + 1;
        else hi = mid;
    }
    if (lo < static_cast<int>(count) && strncmp(hosts[lo].host, key, HOST_HASH_LEN) == 0)
        return &hosts[lo];
    return nullptr;
}

// ── CRC-32 Helpers ───────────────────────────────────────────

// Compute CRC-32 over the record (excluding the crc32 field itself — set to 0)
inline uint32_t compute_record_crc32(const ArticleRecord* rec) {
    // CRC covers the header (with crc32 treated as zero) and payload. Feed the
    // three spans incrementally to avoid copying every record solely to clear a
    // four-byte field.
    constexpr size_t CRC_OFFSET = offsetof(ArticleRecord, crc32);
    const auto* bytes = reinterpret_cast<const unsigned char*>(rec);
    uint32_t checksum = crc32(0, Z_NULL, 0);
    checksum = crc32(checksum, bytes, static_cast<uInt>(CRC_OFFSET));
    const uint32_t zero = 0;
    checksum = crc32(checksum, reinterpret_cast<const unsigned char*>(&zero), sizeof(zero));
    size_t tail_offset = CRC_OFFSET + sizeof(uint32_t);
    if (rec->record_size > tail_offset) {
        checksum = crc32(checksum, bytes + tail_offset,
                         static_cast<uInt>(rec->record_size - tail_offset));
    }
    return checksum;
}

// ── Content-Type Inference ───────────────────────────────────

// Infer Content-Type from URL extension. Returns "text/html; charset=utf-8" as default.
inline std::string url_content_type(const std::string& url) {
    size_t dot = url.rfind('.');
    if (dot == std::string::npos) return "text/html; charset=utf-8";
    size_t q = url.find_first_of("?#", dot);
    std::string ext = url.substr(dot, q != std::string::npos ? q - dot : std::string::npos);
    for (auto& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

    if (ext == ".html" || ext == ".htm" || ext == ".shtml" || ext == ".jsp" || ext == ".asp")
        return "text/html; charset=utf-8";
    if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
    if (ext == ".png")  return "image/png";
    if (ext == ".gif")  return "image/gif";
    if (ext == ".css")  return "text/css";
    if (ext == ".js")   return "application/javascript";
    if (ext == ".xml")  return "application/xml";
    if (ext == ".json") return "application/json";
    if (ext == ".pdf")  return "application/pdf";
    if (ext == ".ico")  return "image/x-icon";
    if (ext == ".svg")  return "image/svg+xml";
    if (ext == ".woff" || ext == ".woff2") return "font/woff2";
    if (ext == ".ttf")  return "font/ttf";
    if (ext == ".txt" || ext == ".text") return "text/plain; charset=utf-8";
    if (ext == ".mp3")  return "audio/mpeg";
    if (ext == ".mp4")  return "video/mp4";

    return "text/html; charset=utf-8";
}

// ── HTML Rewriting for Replay ─────────────────────────────────

// Rewrite absolute URLs through the archive proxy/replay endpoint.
//   <a href="http://..."> → <a href="/replay?url=http://...">
//   <img src="http://..."> → <img src="/proxy?url=http://...">
// Leaves relative URLs, anchors, javascript:, mailto: untouched.
enum class RewriteMode { REPLAY, PROXY };

inline std::string rewrite_url(const std::string& url, RewriteMode mode = RewriteMode::REPLAY) {
    if (url.empty() || url[0] == '#' || url.find("javascript:") == 0 ||
        url.find("mailto:") == 0 || url.find("data:") == 0) {
        return url;
    }
    if (url.find("://") == std::string::npos) return url; // relative — leave for now

    const char* prefix = (mode == RewriteMode::PROXY) ? "/proxy?url=" : "/replay?url=";
    return prefix + url;
}

// Rewrite HTML content: fix <a href>, <img src>, <link href>, <script src>, CSS url()
inline std::string rewrite_html_links(const std::string& html) {
    std::string result;
    result.reserve(html.size() * 11 / 10); // modest over-allocation
    size_t pos = 0;

    while (pos < html.size()) {
        // Find next tag or CSS url()
        size_t tag_open = html.find('<', pos);
        size_t css_url = html.find("url(", pos);

        if (tag_open == std::string::npos && css_url == std::string::npos) {
            result.append(html, pos, html.size() - pos);
            break;
        }

        // Process whichever comes first
        if (css_url != std::string::npos && (tag_open == std::string::npos || css_url < tag_open)) {
            // CSS url() pattern: url(http://...) or url('http://...') or url("http://...")
            result.append(html, pos, css_url - pos);
            size_t start = css_url + 4; // past "url("
            // Skip quotes
            char quote = 0;
            if (start < html.size() && (html[start] == '\'' || html[start] == '"')) {
                quote = html[start];
                start++;
            }
            size_t end = html.find(quote ? quote : ')', start);
            if (end == std::string::npos) {
                end = html.find(')', start);
            }
            if (end != std::string::npos) {
                std::string inner = html.substr(start, end - start);
                std::string rewritten = rewrite_url(inner, RewriteMode::PROXY);
                result += "url(";
                if (quote) result += quote;
                result += rewritten;
                if (quote) result += quote;
                result += ")";
                pos = end + 1;
            } else {
                result += "url(";
                pos = start;
            }
            continue;
        }

        // HTML tag
        result.append(html, pos, tag_open - pos);
        size_t tag_close = html.find('>', tag_open);
        if (tag_close == std::string::npos) {
            result.append(html, tag_open);
            break;
        }

        std::string_view tag(html.data() + tag_open, tag_close - tag_open + 1);
        bool is_anchor = (tag.size() > 1 && tag[1] == 'a');

        // Find href= or src= in the tag
        std::string rewritten_tag;
        rewritten_tag.reserve(tag.size() + 64);
        rewritten_tag += html[tag_open]; // '<'

        for (size_t i = tag_open + 1; i < tag_close; i++) {
            // Check for href="..."
            if (i + 5 < tag_close && strncasecmp(html.data() + i, "href=", 5) == 0) {
                rewritten_tag += "href=";
                i += 5;
                char q = html[i];
                if (q != '"' && q != '\'') { rewritten_tag += q; continue; }
                i++;
                size_t val_end = html.find(q, i);
                if (val_end == std::string::npos || val_end >= tag_close) {
                    rewritten_tag.append(html, i, tag_close - i);
                    break;
                }
                std::string val(html.data() + i, val_end - i);
                // Use REPLAY mode for <a> links, PROXY for everything else
                RewriteMode mode = is_anchor ? RewriteMode::REPLAY : RewriteMode::PROXY;
                rewritten_tag += rewrite_url(val, mode);
                i = val_end;
                continue;
            }
            // Check for src="..."
            if (i + 4 < tag_close && strncasecmp(html.data() + i, "src=", 4) == 0) {
                rewritten_tag += "src=";
                i += 4;
                char q = html[i];
                if (q != '"' && q != '\'') { rewritten_tag += q; continue; }
                i++;
                size_t val_end = html.find(q, i);
                if (val_end == std::string::npos || val_end >= tag_close) {
                    rewritten_tag.append(html, i, tag_close - i);
                    break;
                }
                std::string val(html.data() + i, val_end - i);
                rewritten_tag += rewrite_url(val, RewriteMode::PROXY);
                i = val_end;
                continue;
            }
            rewritten_tag += html[i];
        }
        rewritten_tag += '>';
        result += rewritten_tag;
        pos = tag_close + 1;
    }
    return result;
}

// ── Chinese Text Tokenizer (for title indexing) ───────────────

// Maximum title index entries per term (limit file size)
constexpr int TITLE_INDEX_TOP_K = 200;

struct TitlePosting {
    std::string url;
    uint32_t date;
    std::string title;
};

// Tokenize a title into search terms:
//   - Each CJK character (U+4E00–U+9FFF) is a unigram term
//   - Consecutive Latin/ASCII runs are split into words
//   - All terms are lowercased
//   - Terms shorter than 2 characters (after CJK extraction) are included
//     since a single CJK character is a valid Chinese word
//   - Pure punctuation terms are skipped
inline std::vector<std::string> tokenize_title(const std::string& title) {
    std::vector<std::string> terms;
    std::string latin_buf;

    for (size_t i = 0; i < title.size(); ) {
        unsigned char c = static_cast<unsigned char>(title[i]);
        // Detect CJK: U+4E00–U+9FFF in UTF-8 is 3 bytes: 0xE4 0xB8/0x80–0xE9 0xBF/0xBF
        if (c >= 0xE4 && c <= 0xE9 && i + 2 < title.size()) {
            unsigned char c2 = static_cast<unsigned char>(title[i+1]);
            unsigned char c3 = static_cast<unsigned char>(title[i+2]);
            bool continuation = c2 >= 0x80 && c2 <= 0xBF &&
                                c3 >= 0x80 && c3 <= 0xBF;
            bool in_cjk_range = (c == 0xE4 && c2 >= 0xB8) ||
                                (c >= 0xE5 && c <= 0xE9);
            if (continuation && in_cjk_range) {
                // Flush Latin buffer
                if (!latin_buf.empty()) {
                    if (latin_buf.size() >= 2) terms.push_back(latin_buf);
                    latin_buf.clear();
                }
                // Each CJK character is a term
                std::string cjk;
                cjk += title[i];
                cjk += title[i+1];
                cjk += title[i+2];
                // Skip pure punctuation CJK (CJK_Symbols range)
                terms.push_back(cjk);
                i += 3;
                continue;
            }
        }
        // Latin/ASCII or other
        if (isalnum(c) || c == '-' || c == '_') {
            latin_buf += static_cast<char>(std::tolower(c));
        } else {
            if (!latin_buf.empty()) {
                if (latin_buf.size() >= 2) terms.push_back(latin_buf);
                latin_buf.clear();
            }
        }
        i++;
    }
    // Flush remaining Latin buffer
    if (!latin_buf.empty() && latin_buf.size() >= 2) {
        terms.push_back(latin_buf);
    }

    // Remove duplicates (common with repeated chars in titles)
    std::sort(terms.begin(), terms.end());
    terms.erase(std::unique(terms.begin(), terms.end()), terms.end());
    return terms;
}

// ── Title Index File Format ──────────────────────────────────
// title_idx.dat binary layout:
//   uint32_t  num_terms
//   [for each term]:
//     uint16_t  term_len
//     char      term[term_len]     (not null-terminated)
//     uint32_t  num_results        (capped at TITLE_INDEX_TOP_K)
//     [for each result]:
//       uint32_t  date
//       uint16_t  url_len
//       char      url[url_len]
//       uint16_t  title_len
//       char      title[title_len]

#endif // COMMON_H
