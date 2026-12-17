#include "ModelFile.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>

#include <miniz/miniz.h>

namespace Slic3r { namespace Waschbaer { namespace model_file {

namespace {

constexpr size_t MAX_PART   = 64 * 1024 * 1024; // unpacked; a damaged file could claim anything
constexpr size_t GCODE_HEAD = 4096;             // enough for the time and weight lines

size_t read_callback(void *user, mz_uint64 offset, void *buffer, size_t size) { return (*static_cast<const ReadAt *>(user))(offset, buffer, size); }

bool ends_with(const std::string &s, const std::string &end) { return s.size() >= end.size() && s.compare(s.size() - end.size(), end.size(), end) == 0; }
bool starts_with(const std::string &s, const std::string &begin) { return s.compare(0, begin.size(), begin) == 0; }

uint32_t number(const std::string &s, size_t pos, int bytes)
{
    uint32_t n = 0;
    for (int i = bytes - 1; i >= 0; --i) n = n << 8 | uint8_t(s[pos + i]);
    return n;
}

// Unpacks up to `max_out` bytes. `used` is the packed size if the end was reached, else 0.
bool inflate_part(const char *data, size_t size, size_t max_out, std::string &out, size_t &used)
{
    out.clear();
    used = 0;
    mz_stream z{};
    if (mz_inflateInit2(&z, -MZ_DEFAULT_WINDOW_BITS) != MZ_OK) return false;
    z.next_in  = reinterpret_cast<const unsigned char *>(data);
    z.avail_in = (unsigned int) std::min<size_t>(size, 0x7fffffff);
    unsigned char chunk[16384];
    int           r = MZ_OK;
    while (r == MZ_OK && out.size() < max_out) {
        z.next_out  = chunk;
        z.avail_out = sizeof(chunk);
        r = mz_inflate(&z, MZ_SYNC_FLUSH);
        const size_t got = sizeof(chunk) - z.avail_out;
        out.append(reinterpret_cast<char *>(chunk), got);
        if (r == MZ_OK && got == 0) break; // wants more input
    }
    if (r == MZ_STREAM_END) used = size_t(z.total_in);
    mz_inflateEnd(&z);
    return r == MZ_OK || r == MZ_STREAM_END || r == MZ_BUF_ERROR;
}

// The number N in "<prefix>N<suffix>", or 0.
int plate_number(const std::string &name, const std::string &prefix, const std::string &suffix)
{
    if (!starts_with(name, prefix) || !ends_with(name, suffix) || name.size() <= prefix.size() + suffix.size()) return 0;
    const std::string n = name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
    return n.size() < 5 && std::all_of(n.begin(), n.end(), [](unsigned char c) { return std::isdigit(c); }) ? std::atoi(n.c_str()) : 0;
}

} // namespace

bool extract(uint64_t file_size, const ReadAt &read, const std::function<bool(const std::string &)> &wanted, Parts &out)
{
    mz_zip_archive zip;
    mz_zip_zero_struct(&zip);
    zip.m_pRead      = read_callback;
    zip.m_pIO_opaque = const_cast<ReadAt *>(&read);
    if (!mz_zip_reader_init(&zip, file_size, 0)) return false;
    bool ok = true;
    for (mz_uint i = 0, n = mz_zip_reader_get_num_files(&zip); i < n && ok; ++i) {
        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&zip, i, &stat) || stat.m_is_directory) continue;
        std::string name = stat.m_filename;
        std::replace(name.begin(), name.end(), '\\', '/');
        if (!wanted(name) || stat.m_uncomp_size > MAX_PART) continue;
        std::string content(size_t(stat.m_uncomp_size), '\0');
        ok = content.empty() || mz_zip_reader_extract_to_mem(&zip, i, &content[0], content.size(), 0);
        if (ok) out[name] = std::move(content);
    }
    mz_zip_reader_end(&zip);
    return ok;
}

long parse_duration(const std::string &text)
{
    long total = 0;
    for (const char *p = text.c_str(); *p;) {
        char      *end = nullptr;
        const long n   = std::strtol(p, &end, 10);
        if (end == p) break;
        switch (*end) {
        case 'd': total += n * 86400; break;
        case 'h': total += n * 3600; break;
        case 'm': total += n * 60; break;
        case 's': total += n; break;
        default: return total;
        }
        p = end + 1;
        while (*p == ' ') ++p;
    }
    return total;
}

FrontScanner::State FrontScanner::scan(const std::string &data, bool at_end)
{
    const State more = at_end ? State::Unusable : State::NeedMore;
    while (true) {
        if (data.size() < m_pos + 30) return more;
        if (number(data, m_pos, 4) != 0x04034b50) return State::Unusable; // the directory at the end, so there is no G-code
        const uint32_t flags = number(data, m_pos + 6, 2), method = number(data, m_pos + 8, 2);
        const size_t   begin = m_pos + 30 + number(data, m_pos + 26, 2) + number(data, m_pos + 28, 2);
        if (data.size() < begin) return more;
        const std::string name = data.substr(m_pos + 30, number(data, m_pos + 26, 2));
        if ((flags & 1) || (method != 0 && method != 8)) return State::Unusable;

        std::string content;
        size_t      packed = 0;
        if (ends_with(name, ".gcode")) {
            if (method == 0) {
                content = data.substr(begin, GCODE_HEAD);
            } else if (!inflate_part(data.data() + begin, data.size() - begin, GCODE_HEAD, content, packed)) {
                return State::Unusable;
            }
            if (content.size() < GCODE_HEAD && packed == 0 && !at_end) return State::NeedMore;
            return finish(name, content);
        }

        // The sizes usually only follow after the content (flag 8).
        if (method == 8) {
            if (!inflate_part(data.data() + begin, data.size() - begin, MAX_PART, content, packed)) return State::Unusable;
            if (packed == 0) return content.size() >= MAX_PART ? State::Unusable : more;
        } else if (!(flags & 8)) {
            packed = number(data, m_pos + 18, 4);
            if (packed > MAX_PART) return State::Unusable;
            if (data.size() - begin < packed) return more;
            content = data.substr(begin, packed);
        } else {
            size_t end = begin;
            while ((end = data.find("PK\x07\x08", end, 4)) != std::string::npos) {
                if (data.size() < end + 12) return more;
                if (number(data, end + 8, 4) == end - begin) break;
                ++end;
            }
            if (end == std::string::npos) return data.size() - begin > MAX_PART ? State::Unusable : more;
            packed  = end - begin;
            content = data.substr(begin, packed);
        }
        size_t next = begin + packed;
        if (flags & 8) {
            if (data.size() < next + 28) return more;
            next += number(data, next, 4) == 0x08074b50 ? 4 : 0;
            next += data.compare(next + 12, 2, "PK") == 0 ? 12 : 20; // 20 with 64 bit sizes
        }
        m_pos = next;
        if (plate_number(name, "Metadata/plate_", ".json") > 0) ++m_plates;
        m_parts[name] = std::move(content);
    }
}

FrontScanner::State FrontScanner::finish(const std::string &gcode_name, const std::string &head)
{
    const int plate = plate_number(gcode_name, "Metadata/plate_", ".gcode");
    const std::string picture = "Metadata/plate_" + std::to_string(plate) + ".png";
    if (plate == 0 || m_plates > 1 || !m_parts.count(picture) || !m_parts.count("3D/3dmodel.model")) return State::Unusable;

    long   seconds = -1;
    double weight  = -1;
    std::istringstream in(head);
    for (std::string line; std::getline(in, line) && (seconds < 0 || weight < 0);) {
        static const std::string time_key = "total estimated time: ", weight_key = "total filament weight [g] : ";
        size_t pos = line.find(time_key);
        if (pos != std::string::npos) seconds = parse_duration(line.substr(pos + time_key.size()));
        pos = line.find(weight_key);
        if (pos != std::string::npos) {
            weight = 0;
            std::istringstream values(line.substr(pos + weight_key.size()));
            for (std::string v; std::getline(values, v, ',');) weight += std::atof(v.c_str());
        }
    }
    if (seconds < 0 || weight < 0) return State::Unusable;

    const std::string n = std::to_string(plate), head_xml = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    auto meta = [](const std::string &key, const std::string &value) { return "    <metadata key=\"" + key + "\" value=\"" + value + "\"/>\n"; };
    m_parts["_rels/.rels"] = head_xml +
        "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">\n"
        " <Relationship Target=\"/3D/3dmodel.model\" Id=\"rel-1\" Type=\"http://schemas.microsoft.com/3dmanufacturing/2013/01/3dmodel\"/>\n"
        "</Relationships>";
    m_parts["Metadata/model_settings.config"] = head_xml + "<config>\n  <plate>\n" + meta("plater_id", n) + meta("gcode_file", gcode_name) +
        meta("thumbnail_file", picture) + "  </plate>\n</config>\n";
    char grams[32];
    std::snprintf(grams, sizeof(grams), "%.2f", weight);
    m_parts["Metadata/slice_info.config"] = head_xml + "<config>\n  <plate>\n" + meta("index", n) + meta("prediction", std::to_string(seconds)) +
        meta("weight", grams) + "  </plate>\n</config>\n";
    return State::Done;
}

std::string pack(const Parts &parts)
{
    std::string    out;
    mz_zip_archive zip;
    mz_zip_zero_struct(&zip);
    if (!mz_zip_writer_init_heap(&zip, 0, 64 * 1024)) return out;
    bool   ok = true;
    for (const auto &p : parts) ok = ok && mz_zip_writer_add_mem(&zip, p.first.c_str(), p.second.data(), p.second.size(), MZ_NO_COMPRESSION);
    void  *data = nullptr;
    size_t size = 0;
    if (ok && mz_zip_writer_finalize_heap_archive(&zip, &data, &size)) out.assign(static_cast<char *>(data), size);
    if (data) mz_free(data);
    mz_zip_writer_end(&zip);
    return out;
}

}}} // namespace Slic3r::Waschbaer::model_file
