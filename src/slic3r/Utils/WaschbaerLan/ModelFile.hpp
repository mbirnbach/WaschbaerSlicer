// Waschbaer Slicer: gets the pictures and slicing data out of a sliced .3mf file
// on the printer without downloading the G-code in it.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>

namespace Slic3r { namespace Waschbaer { namespace model_file {

using Parts = std::map<std::string, std::string>; // name in the archive -> content

// Extracts the named parts; names that don't exist are left out. `read` copies up to
// `size` bytes from `offset` and returns how many. False if this is no readable archive.
using ReadAt = std::function<size_t(uint64_t offset, void *buffer, size_t size)>;
bool extract(uint64_t file_size, const ReadAt &read, const std::function<bool(const std::string &)> &wanted, Parts &out);

// For printers that can only send a file from its start: our slicer and Bambu
// Studio write the pictures first and the G-code after them, whose first lines
// have the time and weight. From those this makes the parts which come later in
// the file, as far as the file list needs them.
class FrontScanner {
public:
    enum class State {
        NeedMore, // call scan() again with more data
        Done,     // parts() is complete
        Unusable  // unusual file, or several sliced plates: read all of it instead
    };
    // `data` is everything read so far, `at_end` says that the file has no more.
    State        scan(const std::string &data, bool at_end);
    const Parts &parts() const { return m_parts; }

private:
    State finish(const std::string &gcode_name, const std::string &gcode_head);

    size_t m_pos    = 0;
    int    m_plates = 0;
    Parts  m_parts;
};

// "1d 2h 3m 4s" -> seconds. Exposed for tests.
long parse_duration(const std::string &text);

// Packs parts into a .3mf again, uncompressed.
std::string pack(const Parts &parts);

}}} // namespace Slic3r::Waschbaer::model_file
