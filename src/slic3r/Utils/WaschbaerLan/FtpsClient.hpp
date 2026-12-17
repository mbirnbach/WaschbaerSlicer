// Waschbaer Slicer: reads, lists and deletes files on the printer's storage over
// its own implicit FTPS server (port 990, user "bblp", access code).
//
// The printer's TLS key must match the remembered one; with a different key the
// access code is not sent.
#pragma once

#include <atomic>
#include <cstdint>
#include <ctime>
#include <functional>
#include <string>
#include <vector>

namespace Slic3r { namespace Waschbaer {

struct FtpsLogin {
    std::string    host, user, password, dev_id;
    unsigned short port = 990;
};

struct FtpEntry {
    std::string name;
    uint64_t    size   = 0;
    time_t      time   = 0;
    bool        is_dir = false;
};

// One line of a Unix style LIST reply. False for links, "." and "..", and for
// names that can't be used safely. `now` decides the year where LIST leaves it out.
bool parse_list_line(const std::string &line, time_t now, FtpEntry &out);

// Not thread safe; keeps its connection open between calls.
class FtpsClient {
public:
    enum class Result { Ok, ConnectFailed, AccessDenied, KeyChanged, NotFound, NoPartialRead, Cancelled, Failed };
    // Returns false to stop the transfer; read() then returns Cancelled.
    using Sink = std::function<bool(const char *data, size_t size)>;

    // All calls end soon after `cancel` becomes true.
    FtpsClient(const FtpsLogin &login, const std::atomic<bool> &cancel);
    ~FtpsClient();
    FtpsClient(const FtpsClient &) = delete;
    FtpsClient &operator=(const FtpsClient &) = delete;

    // Paths are absolute, such as "/timelapse".
    Result list(const std::string &dir, std::vector<FtpEntry> &out);
    // `total`, if given, is set to the file size before the first call of `sink`, -1 if unknown.
    Result read(const std::string &path, const Sink &sink, int64_t *total = nullptr);
    // P1 and A1 printers answer NoPartialRead.
    Result read_part(const std::string &path, uint64_t offset, size_t size, std::string &out);
    Result remove(const std::string &path);

private:
    struct Transfer;
    Result perform(Transfer &transfer, const std::string &path);

    const FtpsLogin          m_login;
    const std::atomic<bool> &m_cancel;
    void                    *m_curl = nullptr;
};

}} // namespace Slic3r::Waschbaer
