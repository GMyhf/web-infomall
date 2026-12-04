/*
 * Focused regression tests for core validation, conversion, storage, and
 * corrupted-index handling.
 */

#include "common.h"
#include "indexer.h"
#include "parser.h"
#include "query.h"
#include "store.h"

#include <sys/resource.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <set>
#include <string>
#include <vector>
#include <unordered_map>

#include <fcntl.h>
#include <unistd.h>

namespace {

class TestContext {
public:
    void check(bool condition, const char* expression, int line) {
        checks_++;
        if (condition) return;
        failures_++;
        fprintf(stderr, "FAIL line %d: %s\n", line, expression);
    }

    int finish() const {
        if (failures_ == 0) {
            printf("PASS: %d core checks\n", checks_);
            return 0;
        }
        fprintf(stderr, "FAIL: %d of %d core checks failed\n", failures_, checks_);
        return 1;
    }

private:
    int checks_ = 0;
    int failures_ = 0;
};

#define CHECK(ctx, expression) (ctx).check(static_cast<bool>(expression), #expression, __LINE__)

class TempDir {
public:
    TempDir() {
        char pattern[] = "/tmp/web-infomall-core-XXXXXX";
        char* created = mkdtemp(pattern);
        if (!created) throw std::runtime_error("mkdtemp failed");
        path_ = created;
    }

    ~TempDir() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    const std::string& path() const { return path_; }

private:
    std::string path_;
};

std::string make_incompressible_body(size_t size) {
    std::string body(size, '\0');
    uint32_t state = 0xC001D00Du;
    for (char& byte : body) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        byte = static_cast<char>(state & 0xFFu);
    }
    return body;
}

bool write_v2_shard(const std::string& path, const std::vector<HostBlock>& hosts,
                    const std::vector<UrlIndexEntry>& entries, const std::string& url_pool) {
    ShardFileHeader header = {};
    header.magic = SHARD_MAGIC;
    header.entry_count = static_cast<uint32_t>(entries.size());
    header.host_count = static_cast<uint32_t>(hosts.size());
    header.url_pool_size = static_cast<uint32_t>(url_pool.size());

    std::ofstream output(path, std::ios::binary);
    output.write(reinterpret_cast<const char*>(&header), sizeof(header));
    if (!hosts.empty())
        output.write(reinterpret_cast<const char*>(hosts.data()),
                     static_cast<std::streamsize>(hosts.size() * sizeof(HostBlock)));
    if (!entries.empty())
        output.write(reinterpret_cast<const char*>(entries.data()),
                     static_cast<std::streamsize>(entries.size() * sizeof(UrlIndexEntry)));
    output.write(url_pool.data(), static_cast<std::streamsize>(url_pool.size()));
    return output.good();
}

HostBlock make_host_block(const std::string& host, uint32_t first_entry, uint32_t entry_count) {
    HostBlock block = {};
    strncpy(block.host, host.c_str(), sizeof(block.host) - 1);
    block.first_entry = first_entry;
    block.entry_count = entry_count;
    return block;
}

UrlIndexEntry make_v2_entry(const std::string& url, uint32_t crawl_date,
                             uint32_t url_offset, uint16_t record_size = 0) {
    UrlIndexEntry entry = {};
    entry.url_hash = url_hash(url);
    entry.crawl_date = crawl_date;
    entry.record_size = record_size;
    entry.url_len = static_cast<uint16_t>(url.size());
    entry.url_offset = url_offset;
    return entry;
}

struct DeepShardFixtureEntry {
    std::string url;
    uint32_t crawl_date;
    uint32_t file_offset;
    uint32_t record_size;
    uint32_t file_seq;
};

bool write_deep_v2_shard(const std::string& path, const std::string& host,
                         std::vector<DeepShardFixtureEntry> fixture_entries) {
    std::sort(fixture_entries.begin(), fixture_entries.end(),
        [](const DeepShardFixtureEntry& a, const DeepShardFixtureEntry& b) {
            const uint64_t a_hash = url_hash(a.url);
            const uint64_t b_hash = url_hash(b.url);
            if (a_hash != b_hash) return a_hash < b_hash;
            if (a.crawl_date != b.crawl_date) return a.crawl_date > b.crawl_date;
            return a.url < b.url;
        });

    std::string pool;
    std::vector<UrlIndexEntry> entries;
    entries.reserve(fixture_entries.size());
    for (const auto& fixture : fixture_entries) {
        if (fixture.url.empty() || fixture.url.size() > MAX_URL_LEN ||
            fixture.record_size > UINT16_MAX ||
            pool.size() + fixture.url.size() > UINT32_MAX) {
            return false;
        }
        UrlIndexEntry entry = make_v2_entry(fixture.url, fixture.crawl_date,
                                             static_cast<uint32_t>(pool.size()),
                                             static_cast<uint16_t>(fixture.record_size));
        entry.file_offset = fixture.file_offset;
        entry.reserved = fixture.file_seq;
        pool += fixture.url;
        entries.push_back(entry);
    }
    return write_v2_shard(path, {make_host_block(host, 0,
                                                  static_cast<uint32_t>(entries.size()))},
                          entries, pool);
}

bool write_uncompressed_article(const std::string& path, const std::string& url,
                                uint32_t crawl_date, const std::string& title,
                                const std::string& body) {
    ArticleRecord record = {};
    record.magic = ARTICLE_MAGIC;
    record.crawl_date = crawl_date;
    record.url_len = static_cast<uint32_t>(url.size());
    record.title_len = static_cast<uint32_t>(title.size());
    record.body_compr_len = static_cast<uint32_t>(body.size());
    record.body_orig_len = static_cast<uint32_t>(body.size());
    record.record_size = ArticleRecord::HEADER_SIZE + record.url_len + record.title_len +
                         record.body_compr_len;
    record.mini_hash = mini_hash(url);

    std::ofstream output(path, std::ios::binary);
    output.write(reinterpret_cast<const char*>(&record), sizeof(record));
    output.write(url.data(), static_cast<std::streamsize>(url.size()));
    output.write(title.data(), static_cast<std::streamsize>(title.size()));
    output.write(body.data(), static_cast<std::streamsize>(body.size()));
    return output.good();
}

// True when a failed open() left nothing behind. Worth a helper because the
// interesting cases are the *late* failures: hosts/entries/url_pool are only
// assigned once the layout checks pass, so a shard rejected for bad ordering or
// an out-of-pool offset is the only kind that can leave them dangling into the
// mapping fail() has already munmap'd. Truncated prefixes fail earlier, before
// those fields are ever set, so they cannot exercise this on their own.
bool shard_state_cleared(const MappedShard& shard) {
    return shard.fd == -1 && shard.data == nullptr && shard.header == nullptr &&
           shard.hosts == nullptr && shard.entries == nullptr &&
           shard.url_pool == nullptr && shard.file_size == 0 && !shard.is_v2;
}

std::string read_file_bytes(const std::string& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

bool write_file_prefix(const std::string& path, const std::string& bytes, size_t size) {
    std::ofstream output(path, std::ios::binary);
    output.write(bytes.data(), static_cast<std::streamsize>(size));
    return output.good();
}

void test_dates_and_tokenizer(TestContext& test) {
    CHECK(test, is_leap_year(2000));
    CHECK(test, !is_leap_year(1900));
    CHECK(test, is_leap_year(2024));
    CHECK(test, !is_leap_year(2023));

    CHECK(test, valid_crawl_date(20000229));
    CHECK(test, valid_crawl_date(20240229));
    CHECK(test, !valid_crawl_date(19000229));
    CHECK(test, !valid_crawl_date(20230229));
    CHECK(test, !valid_crawl_date(20240431));
    CHECK(test, !valid_crawl_date(20240001));
    CHECK(test, !valid_crawl_date(20241301));
    CHECK(test, !valid_crawl_date(20240100));
    CHECK(test, !valid_crawl_date(100000101));

    std::string malformed = "Alpha ";
    malformed.append("\xE4\xFF\xFF", 3);
    malformed += ' ';
    malformed.append("\xE9\x80\xFF", 3);
    malformed += " Omega";
    const std::vector<std::string> expected = {"alpha", "omega"};
    CHECK(test, tokenize_title(malformed) == expected);

    const std::string truncated("\xE4\xB8", 2);
    CHECK(test, tokenize_title(truncated).empty());

    const std::string valid_cjk("\xE4\xB8\xAD", 3);
    CHECK(test, tokenize_title(valid_cjk) == std::vector<std::string>{valid_cjk});
}

void test_gbk_error_recovery(TestContext& test) {
    GbToUtf8 converter;
    std::string input = "before";
    input.push_back(static_cast<char>(0xFF));
    input += "after";

    std::string expected = "before";
    expected.append("\xEF\xBF\xBD", 3);
    expected += "after";
    CHECK(test, converter.convert(input) == expected);
}

void test_truncated_parser_record(TestContext& test, const std::string& root) {
    std::string record = "id=1";
    record += '\x1e';
    record += "time=20240101";
    record += '\x1e';
    record += "url=http://example.test/truncated";
    record += '\x1e';
    record += "title=title";
    record += '\x1e';
    record += "body=body";

    const std::string truncated_path = root + "/truncated.dat";
    {
        std::ofstream output(truncated_path, std::ios::binary);
        output.write(record.data(), record.size());
    }
    ArticleParser truncated_parser;
    int truncated_count = truncated_parser.parse_file(
        truncated_path.c_str(), 0, [](const auto&) {});
    CHECK(test, truncated_count == 0);
    CHECK(test, truncated_parser.errors().size() == 1);

    const std::string complete_path = root + "/complete.dat";
    record += '\x1f';
    {
        std::ofstream output(complete_path, std::ios::binary);
        output.write(record.data(), record.size());
    }
    ArticleParser complete_parser;
    int complete_count = complete_parser.parse_file(
        complete_path.c_str(), 0, [](const auto&) {});
    CHECK(test, complete_count == 1);
    CHECK(test, complete_parser.errors().empty());

    const std::string malformed_path = root + "/malformed.dat";
    {
        std::ofstream output(malformed_path, std::ios::binary);
        const std::string malformed = std::string("garbage") + '\x1f';
        output.write(malformed.data(), malformed.size());
    }
    ArticleParser malformed_parser;
    int malformed_count = malformed_parser.parse_file(
        malformed_path.c_str(), 0, [](const auto&) {});
    CHECK(test, malformed_count == 0);
    CHECK(test, malformed_parser.errors().size() == 1);
}

void test_store_and_reader(TestContext& test, const std::string& root) {
    const std::string archive = root + "/archive";
    const std::string normal_url = "http://example.test/normal";
    const std::string normal_title = "Normal";
    const std::string normal_body = "normal body payload";
    const std::string large_url = "http://example.test/large";
    const std::string large_title = "Large";
    constexpr uint32_t target_record_size = 2u * 65536u + 17u;
    const size_t large_body_size = target_record_size - ArticleRecord::HEADER_SIZE
                                 - large_url.size() - large_title.size();
    const std::string large_body = make_incompressible_body(large_body_size);

    DataStore store(archive);
    const auto normal = store.write_article(
        normal_url, 20240229, normal_title, normal_body);
    const auto large = store.write_article(
        large_url, 20240229, large_title, large_body);
    CHECK(test, normal.ok);
    CHECK(test, large.ok);
    CHECK(test, large.size == target_record_size);
    CHECK(test, large.size > 65536u);
    CHECK(test, large.size % 65536u < ArticleRecord::HEADER_SIZE);
    CHECK(test, store.finish());

    const std::string data_root = archive + "/data";
    const std::string data_file = data_root + "/" + large.file_path;
    int fd = ::open(data_file.c_str(), O_RDONLY);
    CHECK(test, fd >= 0);
    if (fd >= 0) {
        ArticleRecord header = {};
        CHECK(test, pread(fd, &header, sizeof(header), large.offset)
                        == static_cast<ssize_t>(sizeof(header)));
        CHECK(test, header.record_size == target_record_size);
        CHECK(test, (header.flags & 1u) == 0);
        CHECK(test, header.crc32 != 0);
        ::close(fd);
    }

    ArticleReader reader(data_root);
    const auto normal_read = reader.read_article(
        normal.file_path, normal.offset, normal.size);
    CHECK(test, normal_read.valid);
    CHECK(test, normal_read.url == normal_url);
    CHECK(test, normal_read.title == normal_title);
    CHECK(test, normal_read.body == normal_body);
    CHECK(test, normal_read.date == 20240229);

    const uint16_t truncated_hint = static_cast<uint16_t>(large.size);
    CHECK(test, truncated_hint < ArticleRecord::HEADER_SIZE);
    const auto large_read = reader.read_article(
        large.file_path, large.offset, truncated_hint);
    CHECK(test, large_read.valid);
    CHECK(test, large_read.url == large_url);
    CHECK(test, large_read.title == large_title);
    CHECK(test, large_read.body == large_body);

    fd = ::open((data_root + "/" + normal.file_path).c_str(), O_RDWR);
    CHECK(test, fd >= 0);
    if (fd >= 0) {
        const off_t body_offset = static_cast<off_t>(normal.offset)
            + ArticleRecord::HEADER_SIZE + normal_url.size() + normal_title.size();
        unsigned char byte = 0;
        CHECK(test, pread(fd, &byte, 1, body_offset) == 1);
        byte ^= 0x01u;
        CHECK(test, pwrite(fd, &byte, 1, body_offset) == 1);
        ::close(fd);

        const auto corrupted = reader.read_article(
            normal.file_path, normal.offset, normal.size);
        CHECK(test, !corrupted.valid);
    }
}

void test_uncreatable_store(TestContext& test, const std::string& root) {
    const std::string blocker = root + "/not-a-directory";
    {
        std::ofstream output(blocker, std::ios::binary);
        output << 'x';
        CHECK(test, output.good());
    }

    DataStore store(blocker + "/archive");
    const auto location = store.write_article(
        "http://example.test/failure", 20240101, "title", "body");
    CHECK(test, !location.ok);
    CHECK(test, !store.finish());
}

void test_truncated_store_append(TestContext& test, const std::string& root) {
    const std::string archive = root + "/truncated-archive";
    DataStore initial(archive);
    auto first = initial.write_article(
        "http://example.test/first", 20240301, "first", "first body");
    CHECK(test, first.ok);
    CHECK(test, initial.finish());

    const std::string path = archive + "/data/" + first.file_path;
    int fd = ::open(path.c_str(), O_WRONLY | O_APPEND);
    CHECK(test, fd >= 0);
    if (fd >= 0) {
        const char partial = 'x';
        CHECK(test, ::write(fd, &partial, 1) == 1);
        ::close(fd);
    }
    const auto size_before = std::filesystem::file_size(path);

    DataStore resumed(archive);
    auto second = resumed.write_article(
        "http://example.test/second", 20240302, "second", "second body");
    CHECK(test, !second.ok);
    CHECK(test, std::filesystem::file_size(path) == size_before);
}

// Real source files change month on ~98% of consecutive records.  The store
// used to fsync a file and its directory on every switch (2 per record on real
// data, ~12 days for a full load); it now keeps one file open per month and
// syncs at finish().  Pin both halves: every record still lands where the
// returned location says, and the fsync count tracks files, not switches.
// T-018: page labels ("YYYY年MM月DD日-N版", GB18030) become synthetic URLs.
// Exactly that shape is accepted; the URL must pass the unchanged
// valid_archive_url, and parse_paper_url must invert it exactly.
// T-019: a stray 0x1f inside a field used to split its record: the record
// was kept cut short and the rest dropped as "malformed".  33,395 such
// fragments sit across the real sources.  A fragment is now joined back onto
// the record before it, with the 0x1f it was split on, and errors that remain
// say where they are: byte offset and the last good id before them.
void test_parser_split_records(TestContext& test, const std::string& root) {
    auto rec = [](const std::string& id, const std::string& title, const std::string& body) {
        return "id=" + id + "\x1e\ntime=20240101\x1e\nurl=http://example.test/" + id +
               "\x1e\ntitle=" + title + "\x1e\nbody=" + body + "\x1e\n\x1f\n";
    };
    auto write = [](const std::string& path, const std::string& data) {
        std::ofstream output(path, std::ios::binary);
        output.write(data.data(), static_cast<std::streamsize>(data.size()));
    };
    struct Seen { int id; std::string title, body; };
    auto parse = [](const std::string& path, int max, ArticleParser& parser) {
        std::vector<Seen> seen;
        parser.parse_file(path.c_str(), max, [&](const auto& art) {
            seen.push_back({art.id, art.title, art.body});
        });
        return seen;
    };

    // Split body (0x1f then newline, as in the sources), split title, and one
    // record split twice.  All come back whole; nothing is an error.
    const std::string body8 = std::string("before\x1f") + "\nafter";
    const std::string title9 = std::string("head\x1f") + "tail";
    const std::string body10 = std::string("a\x1f") + "b\x1f" + "c";
    const std::string joined = rec("7", "t", "fine") + rec("8", "t", body8) +
                               rec("9", title9, "fine") + rec("10", "t", body10) +
                               rec("11", "t", "fine");
    const std::string path = root + "/split.dat";
    write(path, joined);
    ArticleParser parser;
    auto seen = parse(path, 0, parser);
    CHECK(test, seen.size() == 5);
    if (seen.size() == 5) {
        CHECK(test, seen[0].id == 7 && seen[4].id == 11);
        CHECK(test, seen[1].id == 8 && seen[1].body == body8);
        CHECK(test, seen[2].id == 9 && seen[2].title == title9 && seen[2].body == "fine");
        CHECK(test, seen[3].id == 10 && seen[3].body == body10);
    }
    CHECK(test, parser.errors().empty());
    CHECK(test, parser.rejoined() == 4);

    // --max with one record of lookahead: the second record still comes back
    // whole, and parsing stops there.
    ArticleParser limited;
    auto first_two = parse(path, 2, limited);
    CHECK(test, first_two.size() == 2 && first_two[1].body == body8);

    // A record that is malformed on its own is still reported, with where.
    const std::string good = rec("7", "t", "fine");
    const std::string no_url = "id=8\x1e\ntime=20240101\x1e\ntitle=t\x1e\nbody=b\x1e\n\x1f\n";
    write(path, good + no_url + rec("9", "t", "fine"));
    ArticleParser located;
    seen = parse(path, 0, located);
    CHECK(test, seen.size() == 2);
    CHECK(test, located.errors().size() == 1);
    if (located.errors().size() == 1) {
        const std::string& message = located.errors()[0];
        CHECK(test, message.find("Skipping malformed record") == 0);
        // The record starts after "\x1f\n": the offset skips the newline.
        CHECK(test, message.find(" at byte " + std::to_string(good.size()) + " of " + path) !=
                    std::string::npos);
        CHECK(test, message.find("(after id=7)") != std::string::npos);
    }

    // Offsets stay right across read-chunk boundaries.
    std::string big;
    int next_id = 100;
    while (big.size() < 9u * 1024 * 1024)   // parser reads 4 MiB chunks: crosses two boundaries
        big += rec(std::to_string(next_id++), "t", std::string(4000, 'x'));
    const size_t big_at = big.size();
    big += no_url + rec(std::to_string(next_id), "t", "fine");
    const std::string big_path = root + "/split-big.dat";
    write(big_path, big);
    ArticleParser big_parser;
    parse(big_path, 0, big_parser);
    CHECK(test, big_parser.errors().size() == 1);
    if (big_parser.errors().size() == 1)
        CHECK(test, big_parser.errors()[0].find(" at byte " + std::to_string(big_at) + " ") !=
                    std::string::npos);

    // A fragment with no record before it cannot be placed.
    write(path, std::string("junk") + "\x1f\n" + good);
    ArticleParser headless;
    seen = parse(path, 0, headless);
    CHECK(test, seen.size() == 1 && headless.errors().size() == 1);
    if (headless.errors().size() == 1)
        CHECK(test, headless.errors()[0].find("no record header at byte 0 ") != std::string::npos);

    // The last record split, and the file then ends without a separator: its
    // real end is missing, so it is dropped as truncated, not emitted cut.
    const std::string truncated_tail = "id=8\x1e\ntime=20240101\x1e\nurl=http://example.test/8"
                                       "\x1e\ntitle=t\x1e\nbody=cut\x1f" "more";
    write(path, good + truncated_tail);
    ArticleParser truncated;
    seen = parse(path, 0, truncated);
    CHECK(test, seen.size() == 1 && seen[0].id == 7);
    CHECK(test, truncated.errors().size() == 1);
    if (truncated.errors().size() == 1)
        CHECK(test, truncated.errors()[0].find("truncated final record") != std::string::npos &&
                    truncated.errors()[0].find(" at byte " + std::to_string(good.size()) + " ") !=
                        std::string::npos);

    // Adjacent separators can leave empty or whitespace-only fragments in a field.
    // An id= string at the end of the body is not a full record header.
    for (const char* tail : {"id=literal", "id=123"}) {
        const std::string split_body = std::string("one\x1f\x1f \x1f") + tail;
        write(path, rec("8", "t", split_body) + good);
        ArticleParser blank_fragment;
        seen = parse(path, 0, blank_fragment);
        CHECK(test, seen.size() == 2 && seen[0].body == split_body);
        CHECK(test, blank_fragment.errors().empty());
        CHECK(test, blank_fragment.rejoined() == 3);
    }

    // A field terminator before body= does not end the record. A bare 0x1e
    // immediately before a stray 0x1f can also be part of a split record.
    const std::string before_body = rec("8", "t", "intact");
    const size_t body_at = before_body.find("body=");
    for (const size_t cut : {body_at - 1, body_at}) {
        write(path, before_body.substr(0, cut) + '\x1f' + before_body.substr(cut) + good);
        ArticleParser field_boundary;
        seen = parse(path, 0, field_boundary);
        // With no newline after the stray byte, it prefixes body= in the
        // second case; the parser must still retain the record as one unit.
        CHECK(test, seen.size() == 2 && seen[0].id == 8 && seen[1].id == 7);
        CHECK(test, field_boundary.errors().empty() && field_boundary.rejoined() == 1);
    }

    // After a complete record, a headless segment is a separate parse error.
    const std::string orphan = "title=wrong\x1e\nbody=wrong\x1e\n\x1f\n";
    write(path, good + orphan + rec("9", "t", "next"));
    ArticleParser orphan_parser;
    seen = parse(path, 0, orphan_parser);
    CHECK(test, seen.size() == 2 && seen[0].title == "t" && seen[0].body == "fine");
    CHECK(test, orphan_parser.rejoined() == 0 && orphan_parser.errors().size() == 1);
    if (orphan_parser.errors().size() == 1)
        CHECK(test, orphan_parser.errors()[0].find(" at byte " + std::to_string(good.size()) +
                                                  " of " + path + " (after id=7)") != std::string::npos);

    // Rejoining must not bypass the parser's size limit.
    std::string oversized;
    for (int i = 0; i < 5; i++) {
        if (i > 0) oversized += '\x1f';
        oversized.append(4u * 1024 * 1024, 'x');
    }
    write(path, good + rec("8", "t", oversized) + rec("9", "t", "next"));
    ArticleParser bounded;
    seen = parse(path, 0, bounded);
    CHECK(test, seen.size() == 2 && seen[0].id == 7 && seen[1].id == 9);
    CHECK(test, bounded.errors().size() == 1);

    const std::string long_fragment = "cut\x1f" + std::string(20u * 1024 * 1024, 'x');
    write(path, good + rec("8", "t", long_fragment) + rec("9", "t", "next"));
    ArticleParser overflow;
    seen = parse(path, 0, overflow);
    CHECK(test, seen.size() == 2 && seen[0].id == 7 && seen[1].id == 9);
    CHECK(test, overflow.errors().size() == 1 && overflow.rejoined() == 0);

    // A rejoined record that is then rejected as malformed (no url=) is not
    // delivered, so its fragment is not counted as rejoined.
    const std::string split_no_url = std::string("id=8\x1e\ntime=20240101\x1e\ntitle=t\x1e\nbody=a\x1f") +
                                     "b\x1e\n\x1f\n";
    write(path, good + split_no_url + rec("9", "t", "next"));
    ArticleParser dropped;
    seen = parse(path, 0, dropped);
    CHECK(test, seen.size() == 2 && seen[0].id == 7 && seen[1].id == 9);
    CHECK(test, dropped.errors().size() == 1 && dropped.rejoined() == 0);

    // After a buffer overflow the rest of the oversized segment is discarded,
    // even when that rest happens to begin with a well-formed record header.
    // The overflow clears the buffer at a 4 MiB read boundary: put the fake
    // header exactly at 16 MiB, where the fourth read ends.
    const std::string fake = "id=99\x1e\ntime=20240101\x1e\nurl=http://example.test/99\x1e\n"
                             "title=fake\x1e\nbody=fake";
    const size_t body_start = good.size() + rec("8", "t", "").find("body=") + 5;
    const size_t boundary = 16u * 1024 * 1024;
    const std::string cut = "cut\x1f";
    const std::string aligned = cut + std::string(boundary - body_start - cut.size(), 'x') + fake;
    write(path, good + rec("8", "t", aligned) + rec("9", "t", "next"));
    ArticleParser tail;
    seen = parse(path, 0, tail);
    CHECK(test, seen.size() == 2 && seen[0].id == 7 && seen[1].id == 9);
    CHECK(test, tail.errors().size() == 1);
}

void test_paper_label_urls(TestContext& test) {
    const std::string nian = "\xc4\xea", yue = "\xd4\xc2", ri = "\xc8\xd5", ban = "\xb0\xe6";
    auto lbl = [&](const std::string& y, const std::string& m, const std::string& d,
                   const std::string& page) { return y + nian + m + yue + d + ri + "-" + page + ban; };

    const std::string one = paper_label_url(lbl("1996", "01", "04", "4"), 19960104, 1500000001);
    const std::string two = paper_label_url(lbl("2011", "12", "31", "16"), 20111231, 1500586754);
    CHECK(test, one == "http://paper.infomall.invalid/1996/01/04/4/1500000001");
    CHECK(test, two == "http://paper.infomall.invalid/2011/12/31/16/1500586754");
    CHECK(test, valid_archive_url(one) && valid_archive_url(two));
    CHECK(test, extract_host(one) == PAPER_HOST);
    CHECK(test, paper_label_url(lbl("2000", "02", "29", "1"), 20000229, 7) != "");
    // 2008 onward the source zero-pads the page; it maps to the same page.
    CHECK(test, paper_label_url(lbl("2008", "06", "11", "01"), 20080611, 1500544835) ==
                "http://paper.infomall.invalid/2008/06/11/1/1500544835");
    CHECK(test, paper_label_url(lbl("2008", "06", "11", "09"), 20080611, 9) ==
                "http://paper.infomall.invalid/2008/06/11/9/9");

    uint32_t date = 0, page = 0;
    uint64_t id = 0;
    CHECK(test, parse_paper_url(two, date, page, id) && date == 20111231 && page == 16 &&
                id == 1500586754u);
    CHECK(test, parse_paper_url(one, date, page, id) && date == 19960104 && page == 4 &&
                id == 1500000001u);

    // Rejected labels.
    CHECK(test, paper_label_url(lbl("1996", "01", "04", "4"), 19960105, 1).empty());   // date mismatch
    CHECK(test, paper_label_url(lbl("1996", "01", "04", "4"), 19960104, 0).empty());   // id
    CHECK(test, paper_label_url(lbl("1996", "01", "04", "4"), 19960104, -5).empty());
    CHECK(test, paper_label_url(lbl("1996", "01", "04", "0"), 19960104, 1).empty());   // no page 0
    CHECK(test, paper_label_url(lbl("1996", "01", "04", "00"), 19960104, 1).empty());
    CHECK(test, paper_label_url(lbl("1996", "01", "04", "123"), 19960104, 1).empty()); // 3-digit page
    CHECK(test, paper_label_url(lbl("1996", "1", "04", "4"), 19960104, 1).empty());    // 1-digit month
    CHECK(test, paper_label_url(lbl("1996", "02", "30", "4"), 19960230, 1).empty());   // no such day
    CHECK(test, paper_label_url(lbl("1996", "01", "04", "4") + "x", 19960104, 1).empty());
    CHECK(test, paper_label_url("1996\xe5\xb9\xb4" "01\xe6\x9c\x88" "04\xe6\x97\xa5-4\xe7\x89\x88",
                                19960104, 1).empty());                                // UTF-8, not GB
    CHECK(test, paper_label_url("http://www.example.test/", 19960104, 1).empty());
    CHECK(test, paper_label_url("", 19960104, 1).empty());

    // parse_paper_url accepts only the canonical shape.
    for (const char* bad : {
             "http://paper.infomall.invalid/1996/01/04/04/1",
             "http://paper.infomall.invalid/1996/01/04/4/01",
             "http://paper.infomall.invalid/1996/01/04/0/1",
             "http://paper.infomall.invalid/1996/01/04/4/0",
             "http://paper.infomall.invalid/1996/1/04/4/1",
             "http://paper.infomall.invalid/1996/02/30/4/1",
             "http://paper.infomall.invalid/1996/01/04/4/1/",
             "http://paper.infomall.invalid/1996/01/04/4",
             "http://paper.infomall.invalid/1996/01/04/123/1",
             "http://paper.infomall.invalid/",
             "http://example.test/1996/01/04/4/1",
             "https://paper.infomall.invalid/1996/01/04/4/1"}) {
        CHECK(test, !parse_paper_url(bad, date, page, id));
    }
}

void test_store_interleaved_months(TestContext& test, const std::string& root) {
    const std::vector<uint32_t> dates = {20050115, 20060215, 20070315};
    struct Written { DataStore::StoredRecord loc; std::string url, body; uint32_t date; };

    auto write_interleaved = [&](DataStore& store, int count) {
        std::vector<Written> out;
        for (int i = 0; i < count; i++) {
            const uint32_t date = dates[static_cast<size_t>(i) % dates.size()];
            const std::string url = "http://interleave.example.test/" + std::to_string(i);
            const std::string body = "body " + std::to_string(i * 7919);
            out.push_back({store.write_article(url, date, "t", body), url, body, date});
        }
        return out;
    };
    auto all_read_back = [&](const std::string& archive, const std::vector<Written>& rows) {
        ArticleReader reader(archive + "/data");
        bool ok = true;
        for (const auto& row : rows) {
            const auto art = reader.read_article(row.loc.file_path, row.loc.offset, row.loc.size);
            ok = ok && row.loc.ok && art.valid && art.url == row.url &&
                 art.body == row.body && art.date == row.date;
        }
        return ok;
    };
    auto month_bytes = [&](const std::vector<Written>& rows, const std::string& rel) {
        uint64_t total = 0;
        for (const auto& row : rows) if (row.loc.file_path == rel) total += row.loc.size;
        return total;
    };

    // Default cap: no eviction.  3 data-dir syncs for the new month dirs while
    // writing, then one file + one directory sync per month at finish.
    const std::string archive = root + "/interleaved";
    std::vector<Written> rows;
    {
        DataStore store(archive);
        rows = write_interleaved(store, 300);
        CHECK(test, store.sync_count() == 3);
        CHECK(test, store.finish());
        CHECK(test, store.sync_count() == 9);   // was ~600: 2 per month switch
        CHECK(test, store.finish());            // idempotent, nothing left to sync
        CHECK(test, store.sync_count() == 9);
    }
    CHECK(test, all_read_back(archive, rows));
    for (uint32_t date : dates) {
        const std::string rel = std::to_string(date / 100) + "/data_0001.dat";
        CHECK(test, std::filesystem::file_size(archive + "/data/" + rel) == month_bytes(rows, rel));
    }

    // Reopening after finish appends to the same file, after the old bytes.
    {
        const std::string rel = std::to_string(dates[0] / 100) + "/data_0001.dat";
        const auto before = std::filesystem::file_size(archive + "/data/" + rel);
        DataStore resumed(archive);
        const auto more = resumed.write_article("http://interleave.example.test/more",
                                                dates[0], "t", "more");
        CHECK(test, more.ok && more.file_path == rel &&
                    static_cast<uint64_t>(more.offset) == before);
        CHECK(test, resumed.finish());
    }

    // A cap below the month count forces LRU eviction on nearly every write.
    // Evicted files are synced on the way out, and reopening must append to
    // the same file rather than start a new one or overwrite.
    const std::string evicting = root + "/interleaved-evict";
    std::vector<Written> evicted_rows;
    {
        DataStore store(evicting, 2);
        CHECK(test, store.max_open_files() == 2);
        evicted_rows = write_interleaved(store, 60);
        CHECK(test, store.finish());
        CHECK(test, store.sync_count() > 9);
    }
    CHECK(test, all_read_back(evicting, evicted_rows));
    for (uint32_t date : dates) {
        const std::string month_dir = evicting + "/data/" + std::to_string(date / 100);
        size_t files = 0;
        for (const auto& item : std::filesystem::directory_iterator(month_dir)) {
            (void)item;
            files++;
        }
        const std::string rel = std::to_string(date / 100) + "/data_0001.dat";
        CHECK(test, files == 1);
        CHECK(test, std::filesystem::file_size(evicting + "/data/" + rel) ==
                    month_bytes(evicted_rows, rel));
    }

    // An absurd cap is clamped to what the descriptor limit allows.
    {
        DataStore huge(root + "/interleaved-cap", size_t{1} << 30);
        struct rlimit limit = {};
        CHECK(test, getrlimit(RLIMIT_NOFILE, &limit) == 0);
        CHECK(test, limit.rlim_cur == RLIM_INFINITY ||
                    huge.max_open_files() + 64 <= limit.rlim_cur);
        CHECK(test, huge.max_open_files() >= 1);
    }
}

void test_corrupt_shard(TestContext& test, const std::string& root) {
    const std::string path = root + "/corrupt.idx";
    ShardFileHeader header = {};
    header.magic = SHARD_MAGIC;
    header.entry_count = std::numeric_limits<uint32_t>::max();
    header.host_count = std::numeric_limits<uint32_t>::max();
    header.url_pool_size = std::numeric_limits<uint32_t>::max();

    {
        std::ofstream output(path, std::ios::binary);
        output.write(reinterpret_cast<const char*>(&header), sizeof(header));
        CHECK(test, output.good());
    }

    MappedShard shard;
    CHECK(test, !shard.open(path.c_str()));
    CHECK(test, shard.fd == -1);
    CHECK(test, shard.data == nullptr);
}

// T-007: a calendar-invalid date makes a page half-visible, and both halves are
// deliberate. It is counted as existing (record_count, unique_url_count,
// total_articles) because the page really is in the archive and really can be
// replayed; it is excluded from every date-derived aggregate (date_min/date_max,
// year_counts, the year histogram) because an impossible day has no bucket to go
// in. Neither half had a test, so either could have flipped unnoticed.
void test_invalid_date_aggregate_visibility(TestContext& test, const std::string& root) {
    const std::string archive = root + "/invalid-date-aggregates";
    const std::string index_dir = archive + "/index";
    const std::string host = "halfvisible.example.test";
    const std::string bad_url = "http://halfvisible.example.test/impossible";
    const std::string good_url = "http://halfvisible.example.test/ordinary";
    const std::string title = "t";
    const std::string body = "b";
    std::filesystem::create_directories(index_dir);
    std::filesystem::create_directories(archive + "/data/200302");
    std::filesystem::create_directories(archive + "/data/200401");

    auto size_of = [&](const std::string& url) {
        return static_cast<uint16_t>(ArticleRecord::HEADER_SIZE + url.size() +
                                     title.size() + body.size());
    };
    CHECK(test, write_uncompressed_article(archive + "/data/200302/data_0001.dat",
                                           bad_url, 20030229, title, body));
    CHECK(test, write_uncompressed_article(archive + "/data/200401/data_0001.dat",
                                           good_url, 20040115, title, body));

    // Entries must stay sorted by url_hash within the host block, so order the
    // pair by hash rather than by which one is interesting.
    UrlIndexEntry bad_entry = make_v2_entry(bad_url, 20030229, 0, size_of(bad_url));
    UrlIndexEntry good_entry = make_v2_entry(good_url, 20040115,
                                             static_cast<uint32_t>(bad_url.size()),
                                             size_of(good_url));
    std::string pool = bad_url + good_url;
    std::vector<UrlIndexEntry> entries = {bad_entry, good_entry};
    if (entries[1].url_hash < entries[0].url_hash) {
        std::swap(entries[0], entries[1]);
        pool = good_url + bad_url;
        entries[0].url_offset = 0;
        entries[1].url_offset = static_cast<uint32_t>(pool.size() - bad_url.size());
        if (entries[0].crawl_date == 20040115)
            entries[1].url_offset = static_cast<uint32_t>(good_url.size());
    }
    const std::vector<HostBlock> hosts = {make_host_block(host, 0, 2)};
    const int sid = shard_for_host(host);
    char shard_name[32];
    snprintf(shard_name, sizeof(shard_name), "/url_%02d.idx", sid);
    CHECK(test, write_v2_shard(index_dir + shard_name, hosts, entries, pool));

    QueryEngine query(archive + "/data", index_dir);
    CHECK(test, query.init());

    // Counted half: the impossible-dated page exists and is served.
    const auto summary = query.get_host_summary(host);
    CHECK(test, summary.record_count == 2);
    CHECK(test, summary.unique_url_count == 2);
    CHECK(test, query.get_page(bad_url).url == bad_url);

    // Date-derived half: it contributes to none of it.
    CHECK(test, summary.date_min == 20040115 && summary.date_max == 20040115);
    CHECK(test, summary.year_counts.size() == 1);
    CHECK(test, summary.year_counts.count(2004) == 1 && summary.year_counts.at(2004) == 1);
    CHECK(test, summary.year_counts.count(2003) == 0);

    uint32_t total_articles = 0, total_urls = 0, date_min = 0, date_max = 0;
    query.get_stats(total_articles, total_urls, date_min, date_max);
    CHECK(test, total_articles == 2);
    CHECK(test, date_min == 20040115 && date_max == 20040115);

    const auto years = query.get_year_distribution();
    CHECK(test, years.size() == 1 && years[0].year == 2004 && years[0].count == 1);
}

void test_v2_shard_validation_and_legacy_dates(TestContext& test, const std::string& root) {
    const std::string fixture = root + "/v2-shard-fixture";
    std::filesystem::create_directories(fixture);
    const std::string alpha_url = "http://alpha.example.test/a";
    const std::string zeta_url = "http://zeta.example.test/z";
    const std::string pool = alpha_url + zeta_url;
    std::vector<HostBlock> hosts = {
        make_host_block("alpha.example.test", 0, 1),
        make_host_block("zeta.example.test", 1, 1),
    };
    std::vector<UrlIndexEntry> entries = {
        make_v2_entry(alpha_url, 20240101, 0),
        make_v2_entry(zeta_url, 20240102, static_cast<uint32_t>(alpha_url.size())),
    };

    const std::string valid_path = fixture + "/valid.idx";
    CHECK(test, write_v2_shard(valid_path, hosts, entries, pool));
    { MappedShard shard; CHECK(test, shard.open(valid_path.c_str())); }

    // A calendar-invalid legacy date is intentionally serviceable when every
    // binary-layout invariant remains valid. The query must preserve it rather
    // than silently restoring the old MappedShard::open rejection.
    const std::string archive = root + "/legacy-date-archive";
    const std::string data_dir = archive + "/data/200302";
    const std::string index_dir = archive + "/index";
    std::filesystem::create_directories(data_dir);
    std::filesystem::create_directories(index_dir);
    const std::string legacy_url = "http://legacy.example.test/page";
    const std::string title = "legacy title";
    const std::string body = "legacy body";
    const uint16_t record_size = static_cast<uint16_t>(ArticleRecord::HEADER_SIZE +
        legacy_url.size() + title.size() + body.size());
    CHECK(test, write_uncompressed_article(data_dir + "/data_0001.dat", legacy_url,
                                           20030229, title, body));
    std::vector<HostBlock> legacy_hosts = {make_host_block("legacy.example.test", 0, 1)};
    std::vector<UrlIndexEntry> legacy_entries = {
        make_v2_entry(legacy_url, 20030229, 0, record_size),
    };
    const std::string legacy_path = index_dir + "/url_" +
        (shard_for_host("legacy.example.test") < 10 ? "0" : "") +
        std::to_string(shard_for_host("legacy.example.test")) + ".idx";
    CHECK(test, write_v2_shard(legacy_path, legacy_hosts, legacy_entries, legacy_url));
    {
        MappedShard shard;
        const bool opened = shard.open(legacy_path.c_str());
        CHECK(test, opened);
        if (opened) CHECK(test, shard.entries[0].crawl_date == 20030229);
    }
    QueryEngine legacy_query(archive + "/data", index_dir);
    CHECK(test, legacy_query.init());
    const auto legacy_page = legacy_query.get_page(legacy_url);
    // `valid` defaults to true and means "integrity intact", not "found": every
    // early return in get_page yields {} with valid == true. Asserting it alone
    // stays green even when init() fails and nothing is looked up at all — it was
    // the one assertion here that survived restoring the date rejection while its
    // four neighbours went red. Check the identity the way every production caller
    // does, guarding on the URL first.
    CHECK(test, legacy_page.url == legacy_url);
    CHECK(test, legacy_page.valid);
    CHECK(test, legacy_page.date == 20030229);
    CHECK(test, legacy_page.title == title);
    const auto legacy_versions = legacy_query.get_versions(legacy_url);
    CHECK(test, legacy_versions.size() == 1 && legacy_versions[0].date == 20030229);

    // Each mutation starts from the same known-good layout, so a rejection is
    // evidence for that exact invariant rather than an incidental malformed file.
    auto bad_entries = entries;
    bad_entries[0].url_offset = static_cast<uint32_t>(pool.size());
    const std::string bad_offset = fixture + "/bad-offset.idx";
    CHECK(test, write_v2_shard(bad_offset, hosts, bad_entries, pool));
    { MappedShard shard; CHECK(test, !shard.open(bad_offset.c_str()));
      CHECK(test, shard_state_cleared(shard)); }

    auto unsorted_hosts = hosts;
    std::swap(unsorted_hosts[0], unsorted_hosts[1]);
    const std::string bad_hosts = fixture + "/bad-host-order.idx";
    CHECK(test, write_v2_shard(bad_hosts, unsorted_hosts, entries, pool));
    { MappedShard shard; CHECK(test, !shard.open(bad_hosts.c_str()));
      CHECK(test, shard_state_cleared(shard)); }

    const std::string first_url = "http://ordered.example.test/a";
    const std::string second_url = "http://ordered.example.test/b";
    std::vector<UrlIndexEntry> ordered_entries = {
        make_v2_entry(first_url, 20240101, 0),
        make_v2_entry(second_url, 20240102, static_cast<uint32_t>(first_url.size())),
    };
    if (ordered_entries[1].url_hash < ordered_entries[0].url_hash)
        std::swap(ordered_entries[0], ordered_entries[1]);
    const std::string ordered_pool = first_url + second_url;
    std::vector<HostBlock> ordered_hosts = {make_host_block("ordered.example.test", 0, 2)};
    const std::string ordered_path = fixture + "/ordered.idx";
    CHECK(test, write_v2_shard(ordered_path, ordered_hosts, ordered_entries, ordered_pool));
    { MappedShard shard; CHECK(test, shard.open(ordered_path.c_str())); }
    std::swap(ordered_entries[0], ordered_entries[1]);
    const std::string bad_order = fixture + "/bad-entry-order.idx";
    CHECK(test, write_v2_shard(bad_order, ordered_hosts, ordered_entries, ordered_pool));
    { MappedShard shard; CHECK(test, !shard.open(bad_order.c_str()));
      CHECK(test, shard_state_cleared(shard)); }

    auto bad_ranges = hosts;
    bad_ranges[0].first_entry = 2;
    const std::string bad_range = fixture + "/bad-host-range.idx";
    CHECK(test, write_v2_shard(bad_range, bad_ranges, entries, pool));
    { MappedShard shard; CHECK(test, !shard.open(bad_range.c_str()));
      CHECK(test, shard_state_cleared(shard)); }

    const std::string padded = fixture + "/padded.idx";
    CHECK(test, write_v2_shard(padded, hosts, entries, pool));
    const char trailing = 'x';
    std::ofstream append(padded, std::ios::binary | std::ios::app);
    append.write(&trailing, 1);
    append.close();
    { MappedShard shard; CHECK(test, !shard.open(padded.c_str()));
      CHECK(test, shard_state_cleared(shard)); }
}

void test_corrupt_input_red_team(TestContext& test, const std::string& root) {
    const std::string fixture = root + "/red-team";
    std::filesystem::create_directories(fixture);
    const std::string url = "http://red-team.example.test/page";
    const std::vector<HostBlock> hosts = {make_host_block("red-team.example.test", 0, 1)};
    const std::vector<UrlIndexEntry> entries = {make_v2_entry(url, 20240101, 0)};
    const std::string valid_path = fixture + "/valid.idx";
    CHECK(test, write_v2_shard(valid_path, hosts, entries, url));
    const std::string valid_bytes = read_file_bytes(valid_path);
    CHECK(test, !valid_bytes.empty());

    // Every proper prefix is a plausible interrupted write. Each must be
    // rejected without leaving a half-mapped shard behind for a caller to use.
    const std::string truncated_path = fixture + "/truncated.idx";
    for (size_t size = 0; size < valid_bytes.size(); size++) {
        CHECK(test, write_file_prefix(truncated_path, valid_bytes, size));
        MappedShard shard;
        CHECK(test, !shard.open(truncated_path.c_str()));
        // All eight fields fail() clears, not just the three obvious ones.
        // hosts/entries/url_pool are the ones that matter most: they point into
        // the mapping fail() has already munmap'd, so if a failed open forgets
        // them, a caller that ignores the return value dereferences freed pages.
        // Kept as one CHECK so strengthening this does not inflate the count.
        CHECK(test, shard_state_cleared(shard));
    }

    // Bit-level damage to the fields the parser relies on must also fail cleanly.
    auto bad_magic = valid_bytes;
    // Do not flip bit 0: SHARD_MAGIC ("IDX!") would become the supported v1
    // magic ("IDX "), an intentionally indistinguishable compatibility case.
    bad_magic[0] ^= 0x02;
    const std::string magic_path = fixture + "/bad-magic.idx";
    CHECK(test, write_file_prefix(magic_path, bad_magic, bad_magic.size()));
    { MappedShard shard; CHECK(test, !shard.open(magic_path.c_str())); }

    auto zero_url_length = entries;
    zero_url_length[0].url_len = 0;
    const std::string zero_url_path = fixture + "/zero-url-length.idx";
    CHECK(test, write_v2_shard(zero_url_path, hosts, zero_url_length, url));
    { MappedShard shard; CHECK(test, !shard.open(zero_url_path.c_str())); }

    const std::string data_dir = fixture + "/data";
    std::filesystem::create_directories(data_dir);
    ArticleReader reader(data_dir);

    ArticleRecord bad_magic_record = {};
    bad_magic_record.magic = 0;
    bad_magic_record.record_size = ArticleRecord::HEADER_SIZE;
    CHECK(test, write_file_prefix(data_dir + "/bad-magic.dat",
                                  std::string(reinterpret_cast<char*>(&bad_magic_record),
                                              sizeof(bad_magic_record)),
                                  sizeof(bad_magic_record)));
    CHECK(test, !reader.read_article("bad-magic.dat", 0, ArticleRecord::HEADER_SIZE).valid);

    ArticleRecord truncated_record = {};
    truncated_record.magic = ARTICLE_MAGIC;
    truncated_record.record_size = ArticleRecord::HEADER_SIZE + 8;
    const std::string truncated_bytes(reinterpret_cast<char*>(&truncated_record),
                                      sizeof(truncated_record));
    CHECK(test, write_file_prefix(data_dir + "/truncated-record.dat", truncated_bytes,
                                  truncated_bytes.size()));
    CHECK(test, !reader.read_article("truncated-record.dat", 0,
                                     ArticleRecord::HEADER_SIZE).valid);

    ArticleRecord mismatched_record = {};
    mismatched_record.magic = ARTICLE_MAGIC;
    mismatched_record.url_len = 1;
    mismatched_record.record_size = ArticleRecord::HEADER_SIZE;
    const std::string mismatched_bytes(reinterpret_cast<char*>(&mismatched_record),
                                       sizeof(mismatched_record));
    CHECK(test, write_file_prefix(data_dir + "/mismatched-record.dat", mismatched_bytes,
                                  mismatched_bytes.size()));
    CHECK(test, !reader.read_article("mismatched-record.dat", 0,
                                     ArticleRecord::HEADER_SIZE).valid);
}

void test_empty_shard_compatibility(TestContext& test, const std::string& root) {
    const std::string archive = root + "/empty-shard-archive";
    const std::string index_dir = archive + "/index";
    std::filesystem::create_directories(index_dir);
    const std::string path = index_dir + "/url_00.idx";

    ShardFileHeader header = {};
    header.magic = SHARD_MAGIC;
    {
        std::ofstream output(path, std::ios::binary);
        output.write(reinterpret_cast<const char*>(&header), sizeof(header));
        CHECK(test, output.good());
    }

    {
        MappedShard shard;
        CHECK(test, shard.open(path.c_str()));
        CHECK(test, shard.header->entry_count == 0);
    }

    QueryEngine query(archive + "/data", index_dir);
    CHECK(test, !query.init());
}

void test_deep_block_binary_search(TestContext& test, const std::string& root) {
    constexpr int UNIQUE_URLS = 64;
    constexpr int VERSION_COUNT = 24;
    const std::string archive = root + "/deep-block-archive";
    const std::string index_dir = archive + "/index";
    const std::string host = "binary-search.example.test";
    const std::string version_url = "http://" + host + "/versions";
    std::filesystem::create_directories(index_dir);

    DataStore store(archive);
    std::vector<DeepShardFixtureEntry> entries;
    entries.reserve(UNIQUE_URLS + VERSION_COUNT);
    std::vector<std::string> urls;
    urls.reserve(UNIQUE_URLS);
    for (int i = 0; i < UNIQUE_URLS; i++) {
        const std::string url = "http://" + host + "/item/" + std::to_string(i);
        const auto stored = store.write_article(url, 20240201,
                                                "item " + std::to_string(i), "body");
        CHECK(test, stored.ok);
        entries.push_back({url, 20240201, static_cast<uint32_t>(stored.offset), stored.size,
                           static_cast<uint32_t>(stored.file_seq)});
        urls.push_back(url);
    }
    for (int i = 0; i < VERSION_COUNT; i++) {
        const uint32_t date = 20240101 + static_cast<uint32_t>(i);
        const auto stored = store.write_article(version_url, date,
                                                "version " + std::to_string(i), "body");
        CHECK(test, stored.ok);
        entries.push_back({version_url, date, static_cast<uint32_t>(stored.offset), stored.size,
                           static_cast<uint32_t>(stored.file_seq)});
    }
    CHECK(test, store.finish());

    char shard_path[128];
    snprintf(shard_path, sizeof(shard_path), "%s/url_%02d.idx", index_dir.c_str(),
             shard_for_host(host));
    CHECK(test, write_deep_v2_shard(shard_path, host, entries));

    QueryEngine query(archive + "/data", index_dir);
    CHECK(test, query.init());

    // Every hash position is queried. This is deterministic coverage of the
    // complete 88-entry block, unlike the benchmark's random sample.
    for (int i = 0; i < UNIQUE_URLS; i++) {
        const auto page = query.get_page(urls[i]);
        CHECK(test, page.url == urls[i] && page.title == "item " + std::to_string(i));
    }
    CHECK(test, query.get_page("http://" + host + "/not-present").url.empty());

    // find_first must return the beginning of an equal-hash run, otherwise
    // get_versions silently skips the older captures after that position.
    const auto versions = query.get_versions(version_url);
    CHECK(test, versions.size() == VERSION_COUNT);
    for (int i = 0; i < VERSION_COUNT; i++) {
        CHECK(test, versions[i].date == 20240124 - static_cast<uint32_t>(i) &&
                    versions[i].record_count == 1);
    }

    // The same run, through get_page instead — this is what /replay actually
    // calls, and it fails differently. Landing mid-run makes get_versions
    // under-count, which the loop above catches; but it also makes the *default*
    // lookup return whichever capture happens to be reachable from that
    // position, so "show me this page" quietly serves the wrong date while every
    // count still looks plausible. The existing date-targeted coverage
    // (test_query_index_roundtrip) only ever sees two versions, which is too
    // short for the run scan or the nearest-date tie-break to matter.
    CHECK(test, query.get_page(version_url).date == 20240124);          // newest wins
    CHECK(test, query.get_page(version_url, 20240110).date == 20240110); // exact hit
    CHECK(test, query.get_page(version_url, 20231201).date == 20240101); // before the run
    CHECK(test, query.get_page(version_url, 20250101).date == 20240124); // after the run
    CHECK(test, query.get_page(version_url).title == "version 23");      // right record, not just date
}

void test_query_index_roundtrip(TestContext& test, const std::string& root) {
    const std::string archive = root + "/query-archive";
    const std::string prefix(31, 'a');
    std::unordered_map<int, std::string> host_by_shard;
    std::string host_a, host_b;
    for (int i = 0; i < 1000 && host_b.empty(); i++) {
        std::string host = prefix + std::to_string(i) + ".example.test";
        int shard = shard_for_host(host);
        auto [it, inserted] = host_by_shard.emplace(shard, host);
        if (!inserted && it->second != host) {
            host_a = it->second;
            host_b = host;
        }
    }
    CHECK(test, !host_a.empty());
    CHECK(test, !host_b.empty());
    CHECK(test, host_a.substr(0, HOST_HASH_LEN - 1) == host_b.substr(0, HOST_HASH_LEN - 1));
    CHECK(test, shard_for_host(host_a) == shard_for_host(host_b));
    if (host_a.empty() || host_b.empty()) return;

    const std::string url_a = "http://" + host_a + "/nearest";
    const std::string url_b = "http://" + host_b + "/other";
    DataStore store(archive);
    Indexer indexer(archive + "/index");

    auto before = store.write_article(url_a, 20240131, "before", "before body");
    auto after = store.write_article(url_a, 20240210, "after", "after body");
    auto other = store.write_article(url_b, 20240205, "other", "other body");
    CHECK(test, before.ok && after.ok && other.ok);
    indexer.add_entry(url_a, 20240131, before.offset, before.size, before.file_seq);
    indexer.add_entry(url_a, 20240131, before.offset, before.size, before.file_seq);
    indexer.add_entry(url_a, 20240210, after.offset, after.size, after.file_seq);
    indexer.add_entry(url_b, 20240205, other.offset, other.size, other.file_seq);
    CHECK(test, store.finish());
    CHECK(test, indexer.build());
    CHECK(test, indexer.built_entries() == 3);

    QueryEngine query(archive + "/data", archive + "/index");
    CHECK(test, query.init());
    auto nearest = query.get_page(url_a, 20240201);
    CHECK(test, nearest.valid);
    CHECK(test, nearest.date == 20240131);
    CHECK(test, nearest.title == "before");
    auto second_host = query.get_page(url_b);
    CHECK(test, second_host.valid);
    CHECK(test, second_host.url == url_b);

    auto host_a_urls = query.get_host_urls(host_a, 10);
    auto host_b_urls = query.get_host_urls(host_b, 10);
    CHECK(test, host_a_urls.size() == 1 && host_a_urls[0].url == url_a);
    CHECK(test, host_b_urls.size() == 1 && host_b_urls[0].url == url_b);
    CHECK(test, query.get_versions(url_a).size() == 2);
    CHECK(test, query.get_host_summary(host_a).record_count == 2);

    auto matching_hosts = query.search_host_substring("example.test", 10);
    bool found_a = false, found_b = false;
    for (const auto& item : matching_hosts) {
        found_a = found_a || item.first == host_a;
        found_b = found_b || item.first == host_b;
    }
    CHECK(test, found_a);
    CHECK(test, found_b);

    uint32_t total = 0, hosts = 0, date_min = 0, date_max = 0;
    query.get_stats(total, hosts, date_min, date_max);
    CHECK(test, total == 3);
    CHECK(test, hosts == 2);
    CHECK(test, date_min == 20240131);
    CHECK(test, date_max == 20240210);
}

}  // namespace

// get_host_summary / get_host_urls compare URLs in place (url_host_equals,
// string views into the URL pool) instead of allocating two strings per entry.
// Pin that the allocation-free comparison means exactly what extract_host
// meant, and that de-duplication within a url_hash run still sees URLs that
// are not adjacent -- the collision case the old hash set handled for free.
void test_host_scan_without_allocation(TestContext& test, const std::string& root) {
    const std::vector<std::string> samples = {
        "http://Mixed.Example.TEST/a", "https://mixed.example.test:8080/p",
        "HTTP://mixed.example.test?q=1", "http://mixed.example.test",
        "mixed.example.test/no-scheme", "http://mixed.example.test.evil/x",
        "http://", "https://", "",
        std::string("http://mixed.exa\0mple.test/nul", 30),
    };
    for (const auto& url : samples) {
        const std::string expected = extract_host(url);
        CHECK(test, url_host_equals(url, expected));
        CHECK(test, url_host_equals(url, "mixed.example.test") ==
                    (expected == "mixed.example.test"));
    }
    CHECK(test, url_host_equals(samples[0], "mixed.example.test"));
    CHECK(test, !url_host_equals(samples[5], "mixed.example.test"));
    CHECK(test, !url_host_equals(samples[9], "mixed.example.test"));
    CHECK(test, extract_host(samples[9]) == "mixed.exa");   // stops at NUL, as c_str() did

    const std::string archive = root + "/host-scan";
    const std::string index_dir = archive + "/index";
    std::filesystem::create_directories(index_dir);
    const std::string host = "mixed.example.test";
    const std::string upper = "http://Mixed.Example.TEST/a";   // host differs only in case
    const std::string port = "https://mixed.example.test:8080/p";
    const std::string col_b = "http://mixed.example.test/collide-b";
    const std::string col_c = "http://mixed.example.test/collide-c";
    const std::string foreign = "http://mixed.example.test.evil/x";

    // Pool order is irrelevant to the query; entries carry their own offsets.
    std::string pool;
    auto add = [&](const std::string& url, uint32_t date) {
        UrlIndexEntry entry = make_v2_entry(url, date, static_cast<uint32_t>(pool.size()));
        pool += url;
        return entry;
    };
    std::vector<UrlIndexEntry> entries = {
        add(upper, 20050301), add(upper, 20040301),
        add(port, 20050201),
        add(foreign, 20050101),
    };
    // A forced url_hash collision.  Within one hash, entries sort by date
    // descending, so B appears on both sides of C: B, C, B.
    const uint64_t shared_hash = 0x5EED5EED5EED5EEDull;
    for (auto entry : {add(col_b, 20050103), add(col_c, 20050102), add(col_b, 20040101)}) {
        entry.url_hash = shared_hash;
        entries.push_back(entry);
    }
    std::sort(entries.begin(), entries.end(), [](const UrlIndexEntry& a, const UrlIndexEntry& b) {
        return a.url_hash != b.url_hash ? a.url_hash < b.url_hash : a.crawl_date > b.crawl_date;
    });
    const std::vector<HostBlock> hosts = {
        make_host_block(host, 0, static_cast<uint32_t>(entries.size()))};
    char shard_name[32];
    snprintf(shard_name, sizeof(shard_name), "/url_%02d.idx", shard_for_host(host));
    CHECK(test, write_v2_shard(index_dir + shard_name, hosts, entries, pool));

    QueryEngine query(archive + "/data", index_dir);
    CHECK(test, query.init());

    const auto summary = query.get_host_summary("Mixed.Example.Test");
    CHECK(test, summary.record_count == 6);        // everything but the foreign host
    CHECK(test, summary.unique_url_count == 4);    // upper, port, B, C
    CHECK(test, summary.date_min == 20040101 && summary.date_max == 20050301);
    CHECK(test, summary.year_counts.size() == 2);
    CHECK(test, summary.year_counts.count(2004) && summary.year_counts.at(2004) == 2);
    CHECK(test, summary.year_counts.count(2005) && summary.year_counts.at(2005) == 4);

    const auto urls = query.get_host_urls(host, 100);
    std::set<std::string> listed;
    for (const auto& item : urls) listed.insert(item.url);
    CHECK(test, urls.size() == 4);
    CHECK(test, (listed == std::set<std::string>{upper, port, col_b, col_c}));
    CHECK(test, query.get_host_urls(host, 1).size() == 1);

    // The same collision on a v1 shard, where URLs come from the data files
    // through one reused scratch string rather than from a stable pool.  A view
    // kept into that scratch would be overwritten by the next entry; no other
    // test opens a v1 shard at all.
    const std::string v1_archive = root + "/host-scan-v1";
    const std::string v1_index = v1_archive + "/index";
    std::filesystem::create_directories(v1_index);
    struct V1Record { std::string url; uint32_t date; };
    const std::vector<V1Record> v1_records = {   // hash-run order: date descending
        {col_b, 20050301}, {col_c, 20050201}, {col_b, 20040101}};
    std::vector<UrlIndexEntry> v1_entries;
    for (const auto& record : v1_records) {
        const std::string month_dir = v1_archive + "/data/" + std::to_string(record.date / 100);
        std::filesystem::create_directories(month_dir);
        CHECK(test, write_uncompressed_article(month_dir + "/data_0001.dat", record.url,
                                               record.date, "t", "b"));
        UrlIndexEntry entry = make_v2_entry(record.url, record.date, 0,
            static_cast<uint16_t>(ArticleRecord::HEADER_SIZE + record.url.size() + 2));
        entry.url_hash = shared_hash;
        v1_entries.push_back(entry);
    }
    const std::string v1_path = v1_index + shard_name;
    CHECK(test, write_v2_shard(v1_path, {make_host_block(host, 0, 3)}, v1_entries, ""));
    {
        std::fstream patch(v1_path, std::ios::binary | std::ios::in | std::ios::out);
        const uint32_t v1_magic = SHARD_MAGIC_V1;
        patch.write(reinterpret_cast<const char*>(&v1_magic), sizeof(v1_magic));
        CHECK(test, patch.good());
    }
    QueryEngine v1_query(v1_archive + "/data", v1_index);
    CHECK(test, v1_query.init());
    const auto v1_summary = v1_query.get_host_summary(host);
    CHECK(test, v1_summary.record_count == 3);
    CHECK(test, v1_summary.unique_url_count == 2);
    // Exact lookups re-hash the URL and so cannot reach a forced collision;
    // the listing scans the block the same way the summary does.
    const auto v1_urls = v1_query.get_host_urls(host, 100);
    std::set<std::string> v1_listed;
    for (const auto& item : v1_urls) v1_listed.insert(item.url);
    CHECK(test, v1_urls.size() == 2);
    CHECK(test, (v1_listed == std::set<std::string>{col_b, col_c}));
}

int main() {
    TestContext test;
    try {
        TempDir temp;
        test_dates_and_tokenizer(test);
        test_paper_label_urls(test);
        test_gbk_error_recovery(test);
        test_truncated_parser_record(test, temp.path());
        test_parser_split_records(test, temp.path());
        test_store_and_reader(test, temp.path());
        test_uncreatable_store(test, temp.path());
        test_truncated_store_append(test, temp.path());
        test_store_interleaved_months(test, temp.path());
        test_corrupt_shard(test, temp.path());
        test_v2_shard_validation_and_legacy_dates(test, temp.path());
        test_invalid_date_aggregate_visibility(test, temp.path());
        test_corrupt_input_red_team(test, temp.path());
        test_empty_shard_compatibility(test, temp.path());
        test_deep_block_binary_search(test, temp.path());
        test_host_scan_without_allocation(test, temp.path());
        test_query_index_roundtrip(test, temp.path());
    } catch (const std::exception& error) {
        fprintf(stderr, "FAIL: unexpected exception: %s\n", error.what());
        return 1;
    }
    return test.finish();
}
