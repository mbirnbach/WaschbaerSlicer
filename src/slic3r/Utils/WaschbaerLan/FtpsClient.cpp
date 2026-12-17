#include "FtpsClient.hpp"
#include "LanAgent.hpp"

#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>

#include <boost/log/trivial.hpp>
#include <curl/curl.h>

namespace Slic3r { namespace Waschbaer {

bool parse_list_line(const std::string &line, time_t now, FtpEntry &out)
{
    // -rw-rw-rw-   1 root  root    277424 Aug 13 16:33 name with spaces.3mf
    // drwxr-xr-x    2 103      107         65536 Mar 24  2026 timelapse
    if (line.empty() || (line[0] != '-' && line[0] != 'd')) return false;
    std::array<std::string, 8> field;
    size_t pos = 0;
    for (auto &f : field) {
        pos = line.find_first_not_of(' ', pos);
        if (pos == std::string::npos) return false;
        const size_t end = line.find(' ', pos);
        if (end == std::string::npos) return false;
        f   = line.substr(pos, end - pos);
        pos = end;
    }
    out      = FtpEntry();
    out.name = line.substr(pos + 1);
    while (!out.name.empty() && (out.name.back() == '\r' || out.name.back() == '\n')) out.name.pop_back();
    if (out.name.empty() || out.name == "." || out.name == "..") return false;
    for (unsigned char c : out.name)
        if (c == '/' || c < 0x20 || c == 0x7f) return false;
    out.is_dir = line[0] == 'd';
    out.size   = std::strtoull(field[4].c_str(), nullptr, 10);

    static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    const char *month = field[5].size() == 3 ? std::strstr(months, field[5].c_str()) : nullptr;
    if (!month || (month - months) % 3 != 0) return false;
    std::tm today = *std::localtime(&now);
    std::tm t{};
    t.tm_mon   = int(month - months) / 3;
    t.tm_mday  = std::atoi(field[6].c_str());
    t.tm_isdst = -1;
    const size_t colon = field[7].find(':');
    if (colon == std::string::npos) {
        t.tm_year = std::atoi(field[7].c_str()) - 1900;
        out.time  = std::mktime(&t);
    } else {
        t.tm_hour = std::atoi(field[7].c_str());
        t.tm_min  = std::atoi(field[7].c_str() + colon + 1);
        t.tm_year = today.tm_year;
        std::tm this_year = t;
        out.time = std::mktime(&this_year);
        if (out.time > now + 24 * 3600) { // LIST leaves out the year for the past months only
            --t.tm_year;
            out.time = std::mktime(&t);
        }
    }
    return true;
}

namespace {

std::string escape_path(const std::string &path)
{
    std::string out;
    for (unsigned char c : path) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '/' || c == '~') {
            out += char(c);
        } else {
            char buf[4];
            std::snprintf(buf, sizeof(buf), "%%%02X", c);
            out += buf;
        }
    }
    return out;
}

// Every key remembered for the FTPS server, or else for the printer's other services.
std::string pinned_keys(const std::string &dev_id)
{
    for (const char *service : {"ftp", "mqtt", "camera"}) {
        const std::string pin = PinStore::shared().get(dev_id, service);
        if (!pin.empty()) return "sha256//" + pin;
    }
    return {};
}

} // namespace

struct FtpsClient::Transfer {
    CURL                    *curl   = nullptr;
    const std::atomic<bool> *cancel = nullptr;
    Sink                     sink;
    int64_t                 *total   = nullptr;
    bool                     started = false;
    bool                     stopped = false;
    std::string              range;
    std::string              remove; // path to delete instead of a transfer

    static size_t write(char *data, size_t size, size_t count, void *user)
    {
        auto *t = static_cast<Transfer *>(user);
        if (!t->started) {
            t->started = true;
            curl_off_t length = -1;
            curl_easy_getinfo(t->curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &length);
            if (t->total) *t->total = length;
        }
        if (t->sink && !t->sink(data, size * count)) {
            t->stopped = true;
            return 0;
        }
        return size * count;
    }

    static int progress(void *user, curl_off_t, curl_off_t, curl_off_t, curl_off_t) { return *static_cast<Transfer *>(user)->cancel ? 1 : 0; }
};

FtpsClient::FtpsClient(const FtpsLogin &login, const std::atomic<bool> &cancel) : m_login(login), m_cancel(cancel) { m_curl = curl_easy_init(); }

FtpsClient::~FtpsClient()
{
    if (m_curl) curl_easy_cleanup(static_cast<CURL *>(m_curl));
}

FtpsClient::Result FtpsClient::perform(Transfer &t, const std::string &path)
{
    if (!m_curl || m_login.host.empty() || m_login.password.empty()) return Result::ConnectFailed;
    if (m_cancel) return Result::Cancelled;
    for (unsigned char c : t.remove)
        if (c < 0x20) return Result::Failed; // would end the command early

    CURL *curl = static_cast<CURL *>(m_curl);
    curl_easy_reset(curl); // keeps the connection
    t.curl   = curl;
    t.cancel = &m_cancel;

    const std::string url    = "ftps://" + m_login.host + ":" + std::to_string(m_login.port) + escape_path(path);
    const std::string pinned = pinned_keys(m_login.dev_id);
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERNAME, m_login.user.c_str());
    curl_easy_setopt(curl, CURLOPT_PASSWORD, m_login.password.c_str());
    curl_easy_setopt(curl, CURLOPT_USE_SSL, long(CURLUSESSL_ALL));
    // Printer certificates are vendor-issued; we pin the key instead of trusting a CA.
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    if (!pinned.empty()) curl_easy_setopt(curl, CURLOPT_PINNEDPUBLICKEY, pinned.c_str());
    curl_easy_setopt(curl, CURLOPT_CERTINFO, 1L);
    curl_easy_setopt(curl, CURLOPT_FTP_SKIP_PASV_IP, 1L);
    curl_easy_setopt(curl, CURLOPT_FTP_FILEMETHOD, long(CURLFTPMETHOD_NOCWD));
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_FTP_RESPONSE_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, &Transfer::progress);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &t);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &Transfer::write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &t);
    if (!t.range.empty()) curl_easy_setopt(curl, CURLOPT_RANGE, t.range.c_str());
    curl_slist *commands = nullptr;
    if (!t.remove.empty()) {
        commands = curl_slist_append(nullptr, ("DELE " + t.remove).c_str());
        curl_easy_setopt(curl, CURLOPT_QUOTE, commands);
        curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
    }

    const CURLcode res = curl_easy_perform(curl);
    long ftp_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &ftp_code);
    if (commands) {
        curl_easy_setopt(curl, CURLOPT_QUOTE, nullptr);
        curl_slist_free_all(commands);
    }
    if (res == CURLE_OK && !m_login.dev_id.empty() && PinStore::shared().get(m_login.dev_id, "ftp").empty()) {
        const std::string pin = curl_peer_key_pin(curl);
        if (!pin.empty()) PinStore::shared().check_and_remember(m_login.dev_id, "ftp", pin);
    }
    if (m_cancel || t.stopped) return Result::Cancelled;

    Result result = Result::Failed;
    switch (res) {
    case CURLE_OK: return Result::Ok;
    case CURLE_FTP_COULDNT_USE_REST: return Result::NoPartialRead;
    case CURLE_COULDNT_CONNECT:
    case CURLE_OPERATION_TIMEDOUT:
    case CURLE_SSL_CONNECT_ERROR: result = Result::ConnectFailed; break;
    case CURLE_LOGIN_DENIED: result = Result::AccessDenied; break;
    case CURLE_SSL_PINNEDPUBKEYNOTMATCH: result = Result::KeyChanged; break;
    case CURLE_REMOTE_FILE_NOT_FOUND:
    case CURLE_FTP_COULDNT_RETR_FILE: result = Result::NotFound; break;
    default: break;
    }
    BOOST_LOG_TRIVIAL(warning) << "Waschbaer storage: " << (t.remove.empty() ? "reading" : "deleting") << " failed: " << curl_easy_strerror(res)
                               << " (ftp code " << ftp_code << ")";
    return result;
}

FtpsClient::Result FtpsClient::list(const std::string &dir, std::vector<FtpEntry> &out)
{
    out.clear();
    std::string text;
    Transfer    t;
    t.sink = [&text](const char *data, size_t size) {
        text.append(data, size);
        return text.size() < 16 * 1024 * 1024;
    };
    const Result r = perform(t, dir.back() == '/' ? dir : dir + "/");
    if (r != Result::Ok) return r;
    std::istringstream in(text);
    const time_t       now = std::time(nullptr);
    FtpEntry           entry;
    for (std::string line; std::getline(in, line);)
        if (parse_list_line(line, now, entry)) out.push_back(entry);
    return Result::Ok;
}

FtpsClient::Result FtpsClient::read(const std::string &path, const Sink &sink, int64_t *total)
{
    if (total) *total = -1;
    Transfer t;
    t.sink  = sink;
    t.total = total;
    return perform(t, path);
}

FtpsClient::Result FtpsClient::read_part(const std::string &path, uint64_t offset, size_t size, std::string &out)
{
    out.clear();
    if (size == 0) return Result::Ok;
    Transfer t;
    t.range = std::to_string(offset) + "-" + std::to_string(offset + size - 1);
    t.sink  = [&out, size](const char *data, size_t n) {
        out.append(data, std::min(n, size - out.size()));
        return true;
    };
    const Result r = perform(t, path);
    if (r == Result::Ok && out.size() != size) return Result::Failed;
    return r;
}

FtpsClient::Result FtpsClient::remove(const std::string &path)
{
    Transfer t;
    t.remove = path;
    return perform(t, "/");
}

}} // namespace Slic3r::Waschbaer
