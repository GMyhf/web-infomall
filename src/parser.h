/*
 * parser.h — GB18030-family→UTF-8 converter and TenMillionArticles parser.
 */

#ifndef PARSER_H
#define PARSER_H

#include "common.h"
#include <iconv.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <fstream>
#include <stdexcept>

// ── GB18030-family → UTF-8 Converter ──────────────────────────

class GbToUtf8 {
    iconv_t cd_;
public:
    GbToUtf8();
    ~GbToUtf8();
    std::string convert(const char* data, size_t len);
    std::string convert(const std::string& s);
};

// ── Article Parser ────────────────────────────────────────────

class ArticleParser {
    static constexpr char LINE_SEP  = '\x1e';
    static constexpr char REC_SEP   = '\x1f';
    static constexpr size_t CHUNK   = 4 * 1024 * 1024; // 4MB

    GbToUtf8 conv_;
    std::vector<std::string> errors_;
    uint64_t rejoined_ = 0;

public:
    ArticleParser() = default;

    struct ParsedArticle {
        int id;
        std::string time;    // YYYYMMDD
        std::string url;
        std::string title;
        std::string body;
    };

    // Parse a .dat file, calling callback for each article.
    // Returns number of articles parsed.
    template<typename Callback>
    int parse_file(const char* filepath, int max_articles, Callback cb) {
        std::ifstream f(filepath, std::ios::binary);
        if (!f) {
            fprintf(stderr, "ERROR: Cannot open %s\n", filepath);
            errors_.push_back(std::string("Cannot open ") + filepath);
            return 0;
        }

        std::string buffer;
        buffer.reserve(CHUNK * 2);
        std::vector<char> chunk_buf(CHUNK);
        char* chunk = chunk_buf.data();
        int count = 0;
        // File offset of buffer[0], and the id of the last good record, so a
        // malformed segment can be found in a multi-GB source (T-019).
        uint64_t buffer_origin = 0;
        int last_good_id = 0;
        auto where = [&](uint64_t offset) {
            std::string at = " at byte " + std::to_string(offset) + " of " + filepath;
            if (last_good_id > 0) at += " (after id=" + std::to_string(last_good_id) + ")";
            return at;
        };

        // The source ends each record with a field separator and a record
        // separator. Without the field terminator, hold the segment: a stray
        // 0x1f inside a field can leave additional fragments before the real end.
        // Older inputs may omit the final field terminator, so a fresh record
        // header or EOF after a separator can also close a pending record.
        constexpr size_t MAX_RECORD_BYTES = CHUNK * 4;
        std::string pending;
        uint64_t pending_offset = 0;
        uint64_t pending_fragments = 0;
        bool discard_segment = false;
        bool discard_record = false;
        auto leading_space = [](std::string_view segment) {
            size_t i = 0;
            while (i < segment.size() &&
                   (segment[i] == '\n' || segment[i] == '\r' || segment[i] == ' ')) i++;
            return i;
        };
        auto starts_record = [&](const std::string& segment) {
            return segment.compare(leading_space(segment), 3, "id=") == 0;
        };
        auto has_record_header = [&](std::string_view segment) {
            size_t start = leading_space(segment) + 3;
            size_t end = start;
            while (end < segment.size() && segment[end] >= '0' && segment[end] <= '9') end++;
            if (end == start || end == segment.size() || segment[end] != LINE_SEP) return false;
            const auto fields = segment.substr(end + 1);
            const auto first_field = fields.substr(leading_space(fields));
            return first_field.compare(0, 5, "time=") == 0 ||
                   first_field.compare(0, 4, "url=") == 0 ||
                   first_field.compare(0, 6, "title=") == 0 ||
                   first_field.compare(0, 5, "body=") == 0;
        };
        auto ends_record = [](const std::string& segment) {
            const std::string_view record = segment;
            const bool has_terminator =
                (record.size() >= 2 && record.substr(record.size() - 2) == "\x1e\n") ||
                (record.size() >= 3 && record.substr(record.size() - 3) == "\x1e\r\n");
            // A bare 0x1e or a field terminator before the body can also
            // precede a stray 0x1f. Neither proves the record is complete.
            return has_terminator && (record.find("\x1e\nbody=") != std::string_view::npos ||
                                      record.find("\x1e\r\nbody=") != std::string_view::npos);
        };
        auto is_blank = [](const std::string& segment) {
            return std::all_of(segment.begin(), segment.end(),
                               [](unsigned char c) { return std::isspace(c) != 0; });
        };

        auto emit_record = [&](std::string record, uint64_t offset) {
            // Strip leading whitespace
            size_t start = 0;
            while (start < record.size() &&
                   (record[start] == '\n' || record[start] == '\r' || record[start] == ' '))
                start++;
            if (start >= record.size()) return false;
            if (start > 0) record.erase(0, start);

            auto art = parse_record(record);
            if (art.id <= 0 || art.url.empty()) {
                errors_.push_back("Skipping malformed record (missing valid id or URL)" +
                                  where(offset + start));
                return false;
            }
            last_good_id = art.id;
            cb(art);
            count++;
            return max_articles > 0 && count >= max_articles;
        };

        auto emit_pending = [&]() {
            std::string record;
            record.swap(pending);
            // Count only fragments included in records actually delivered.
            const int before = count;
            bool at_limit = emit_record(std::move(record), pending_offset);
            if (count > before) rejoined_ += pending_fragments;
            pending_fragments = 0;
            return at_limit;
        };

        while (f.read(chunk, CHUNK) || f.gcount() > 0) {
            size_t n = f.gcount();
            buffer.append(chunk, n);

            // Advance through the chunk and erase the consumed prefix once. The
            // previous per-record erase memmoved the remaining multi-megabyte
            // buffer repeatedly, making large imports needlessly quadratic.
            size_t consumed = 0;
            size_t pos;
            while ((pos = buffer.find(REC_SEP, consumed)) != std::string::npos) {
                std::string segment = buffer.substr(consumed, pos - consumed);
                const uint64_t offset = buffer_origin + consumed;
                consumed = pos + 1;
                if (discard_segment) {
                    discard_segment = false;
                    continue;
                }
                const bool header = starts_record(segment);
                if (header && (pending.empty() || has_record_header(segment))) {
                    if (!pending.empty() && emit_pending()) return count;
                    pending = std::move(segment);
                    pending_offset = offset;
                    discard_record = false;
                } else if (!pending.empty()) {
                    if (segment.size() >= MAX_RECORD_BYTES - pending.size()) {
                        errors_.push_back("Record exceeds parser size limit" +
                                          where(pending_offset + leading_space(pending)));
                        pending.clear();
                        pending_fragments = 0;
                        discard_record = true;
                        continue;
                    }
                    pending += REC_SEP;
                    pending += segment;
                    pending_fragments++;
                } else {
                    if (!discard_record && !is_blank(segment))
                        errors_.push_back("Skipping segment with no record header" +
                                          where(offset + leading_space(segment)));
                    continue;
                }
                if (ends_record(pending) && emit_pending()) return count;
            }
            if (consumed > 0) {
                buffer.erase(0, consumed);
                buffer_origin += consumed;
            }

            // Safety: limit buffer growth
            if (buffer.size() > CHUNK * 3) {
                errors_.push_back("Buffer overflow, discarding partial data" +
                                  (pending.empty() ? where(buffer_origin) :
                                   where(pending_offset + leading_space(pending))));
                buffer_origin += buffer.size();
                buffer.clear();
                pending.clear();
                pending_fragments = 0;
                discard_segment = true;
                discard_record = true;
            }
        }

        if (f.bad()) {
            errors_.push_back("Read error" + where(buffer_origin + buffer.size()));
            return count;
        }
        if (!discard_segment && !is_blank(buffer)) {
            // No closing separator.  If the tail is headless it continues the
            // pending record, whose real end is therefore missing too.
            if (!pending.empty() && !(starts_record(buffer) && has_record_header(buffer))) {
                errors_.push_back("Discarding truncated final record (missing record separator)" +
                                  where(pending_offset + leading_space(pending)));
                return count;
            }
            if (!pending.empty() && emit_pending()) return count;
            errors_.push_back("Discarding truncated final record (missing record separator)" +
                              where(buffer_origin + leading_space(buffer)));
        }
        if (!pending.empty()) emit_pending();
        return count;
    }

    const auto& errors() const { return errors_; }
    // Segments joined back onto the record before them (T-019), cumulative.
    uint64_t rejoined() const { return rejoined_; }

private:
    ParsedArticle parse_record(const std::string& raw);
};

#endif // PARSER_H
