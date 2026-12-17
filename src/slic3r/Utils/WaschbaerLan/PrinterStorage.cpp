#include "PrinterStorage.hpp"
#include "CameraTunnel.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <memory>
#include <vector>

#include <boost/log/trivial.hpp>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>

namespace Slic3r { namespace Waschbaer {

using nlohmann::json;

namespace {

// Same numbers as in PrinterFileSystem.h.
enum RequestType { LIST_INFO = 0x0001, SUB_FILE = 0x0002, FILE_DEL = 0x0003, FILE_DOWNLOAD = 0x0004, TASK_CANCEL = 0x1000 };
enum AnswerCode {
    SUCCESS = 0, CONTINUE = 1, ERROR_JSON = 2, ERROR_PIPE = 3, ERROR_CANCEL = 4, FILE_NO_EXIST = 10, FILE_SIZE_ERR = 12,
    FILE_READ_WRITE_ERR = 14, FILE_TYPE_ERR = 16, STORAGE_UNAVAILABLE = 17
};

constexpr size_t   CHUNK            = 256 * 1024;
constexpr size_t   MAX_UNREAD       = 4 * 1024 * 1024;
constexpr size_t   BLOCK            = 128 * 1024;
constexpr size_t   MAX_FRONT        = 8 * 1024 * 1024;
constexpr uint64_t MAX_WHOLE_FILE   = 256 * 1024 * 1024;
constexpr size_t   MAX_PICTURE      = 8 * 1024 * 1024;
constexpr size_t   MAX_CACHED_FILES = 16;

std::string lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return s;
}

bool ends_with(const std::string &s, const std::string &end) { return s.size() >= end.size() && s.compare(s.size() - end.size(), end.size(), end) == 0; }

int answer_code(FtpsClient::Result r)
{
    switch (r) {
    case FtpsClient::Result::Ok: return SUCCESS;
    case FtpsClient::Result::Cancelled: return ERROR_CANCEL;
    case FtpsClient::Result::NotFound: return FILE_NO_EXIST;
    case FtpsClient::Result::ConnectFailed: return ERROR_PIPE;
    default: return FILE_READ_WRITE_ERR;
    }
}

std::string dump(const json &j) { return j.dump(-1, ' ', false, json::error_handler_t::replace); }

// Videos are named after their start, such as "video_2026-08-16_17-05-42.avi". That
// is better than the time from LIST, which some printers give in another time zone.
time_t time_from_name(const std::string &name, time_t fallback)
{
    const size_t pos = name.find_first_of("0123456789");
    std::tm t{};
    if (pos == std::string::npos || std::sscanf(name.c_str() + pos, "%4d-%2d-%2d_%2d-%2d-%2d", &t.tm_year, &t.tm_mon, &t.tm_mday, &t.tm_hour, &t.tm_min, &t.tm_sec) != 6)
        return fallback;
    t.tm_year -= 1900;
    t.tm_mon  -= 1;
    t.tm_isdst = -1;
    const time_t time = std::mktime(&t);
    return time == time_t(-1) ? fallback : time;
}

// "/timelapse/video_1.mp4" -> "/timelapse/thumbnail/video_1.jpg", empty for other files.
std::string video_picture(const std::string &path)
{
    const size_t slash = path.rfind('/'), dot = path.rfind('.');
    const std::string dir = path.substr(0, slash);
    if ((dir != "/timelapse" && dir != "/ipcam") || dot == std::string::npos || dot < slash) return {};
    return dir + "/thumbnail" + path.substr(slash, dot - slash) + ".jpg";
}

struct Md5 {
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx{EVP_MD_CTX_new(), EVP_MD_CTX_free};
    Md5() { EVP_DigestInit_ex(ctx.get(), EVP_md5(), nullptr); }
    void add(const std::string &s) { EVP_DigestUpdate(ctx.get(), s.data(), s.size()); }
    std::string hex()
    {
        unsigned char hash[EVP_MAX_MD_SIZE];
        unsigned int  n = 0;
        EVP_DigestFinal_ex(ctx.get(), hash, &n);
        std::string out;
        for (unsigned int i = 0; i < n; ++i) {
            out += "0123456789abcdef"[hash[i] >> 4];
            out += "0123456789abcdef"[hash[i] & 15];
        }
        return out;
    }
};

} // namespace

bool PrinterStorage::parse_url(const std::string &url, FtpsLogin &out)
{
    static const std::string prefix = "bambu:///ftps/";
    if (url.compare(0, prefix.size(), prefix) != 0) return false;
    // Same form as the camera's address, so let that parser do the work.
    CameraUrl u;
    if (CameraTunnel::parse_url("bambu:///local/" + url.substr(prefix.size()), u) != CameraTunnel::Ok) return false;
    out          = FtpsLogin();
    out.host     = u.host;
    out.port     = u.port;
    out.user     = u.user.empty() ? "bblp" : u.user;
    out.password = u.password;
    out.dev_id   = u.dev_id;
    return !out.password.empty();
}

int PrinterStorage::open()
{
    if (m_cancel) return -1;
    FtpsClient            client(m_login, m_cancel);
    std::vector<FtpEntry> root;
    switch (client.list("/", root)) {
    case Result::Ok: break;
    case Result::AccessDenied: return CameraTunnel::AccessDenied;
    case Result::KeyChanged: return CameraTunnel::KeyChanged;
    default: return -1;
    }
    BOOST_LOG_TRIVIAL(info) << "Waschbaer storage: connected";
    return 0;
}

void PrinterStorage::close()
{
    {
        std::lock_guard<std::mutex> l(m_mutex);
        m_cancel = true;
    }
    m_cond.notify_all();
    for (Worker *w : {&m_browse, &m_download})
        if (w->thread.joinable()) w->thread.join();
}

int PrinterStorage::send(const std::string &message)
{
    Request r;
    json    tasks = json::array();
    try {
        const json j = json::parse(message.substr(0, message.find("\n\n")));
        r.type = j.at("cmdtype");
        r.seq  = j.at("sequence");
        r.json = j.at("req").dump();
        if (r.type == TASK_CANCEL) tasks = j.at("req").at("tasks");
    } catch (const std::exception &e) {
        BOOST_LOG_TRIVIAL(warning) << "Waschbaer storage: unreadable request: " << e.what();
        return -1;
    }
    std::lock_guard<std::mutex> l(m_mutex);
    if (m_cancel) return -1;
    if (r.type == TASK_CANCEL) {
        for (const json &t : tasks)
            if (t.is_number_unsigned()) m_cancelled.insert(t.get<uint32_t>());
        // Not through answer(): this thread is the one that reads the answers.
        m_answers.emplace_back(r.seq, dump({{"result", SUCCESS}, {"sequence", r.seq}, {"reply", {{"tasks", tasks}}}}) + "\n\n");
        m_answer_bytes += m_answers.back().second.size();
    } else {
        Worker &w = r.type == FILE_DOWNLOAD ? m_download : m_browse;
        w.requests.push_back(std::move(r));
        if (!w.thread.joinable()) w.thread = std::thread([this, &w] { run(w); });
    }
    m_cond.notify_all();
    return 0;
}

bool PrinterStorage::receive(std::string &out)
{
    std::lock_guard<std::mutex> l(m_mutex);
    if (m_answers.empty()) return false;
    out = std::move(m_answers.front().second);
    m_answers.pop_front();
    m_answer_bytes -= out.size();
    m_cond.notify_all();
    return true;
}

bool PrinterStorage::answer(uint32_t seq, int result, const std::string &reply, const char *data, size_t size)
{
    std::string text = "{\"result\":" + std::to_string(result) + ",\"sequence\":" + std::to_string(seq) + ",\"reply\":" + reply + "}\n\n";
    if (size > 0) text.append(data, size);
    std::unique_lock<std::mutex> l(m_mutex);
    m_cond.wait(l, [&] { return m_cancel || m_cancelled.count(seq) || m_answer_bytes < MAX_UNREAD; });
    if (m_cancel || m_cancelled.count(seq)) return false;
    m_answer_bytes += text.size();
    m_answers.emplace_back(seq, std::move(text));
    return true;
}

bool PrinterStorage::cancelled(uint32_t seq)
{
    std::lock_guard<std::mutex> l(m_mutex);
    return m_cancel || m_cancelled.count(seq);
}

bool PrinterStorage::known_file(const std::string &path, File &out)
{
    std::lock_guard<std::mutex> l(m_mutex);
    const auto it = m_files.find(path);
    if (it == m_files.end()) return false;
    out = it->second;
    return true;
}

void PrinterStorage::run(Worker &worker)
{
    FtpsClient client(m_login, m_cancel);
    while (true) {
        Request r;
        {
            std::unique_lock<std::mutex> l(m_mutex);
            m_cond.wait(l, [&] { return m_cancel || !worker.requests.empty(); });
            if (m_cancel) return;
            r = std::move(worker.requests.front());
            worker.requests.pop_front();
        }
        if (cancelled(r.seq)) continue;
        try {
            handle(client, r);
        } catch (const std::exception &e) {
            BOOST_LOG_TRIVIAL(warning) << "Waschbaer storage: request failed: " << e.what();
            answer(r.seq, ERROR_JSON, "{}");
        }
    }
}

void PrinterStorage::handle(FtpsClient &client, const Request &r)
{
    switch (r.type) {
    case LIST_INFO: return list(client, r);
    case SUB_FILE: return previews(client, r);
    case FILE_DOWNLOAD: return download(client, r);
    case FILE_DEL: return remove(client, r);
    default: answer(r.seq, FILE_TYPE_ERR, "{}");
    }
}

void PrinterStorage::list(FtpsClient &client, const Request &r)
{
    const json req = json::parse(r.json);
    const std::string type = req.value("type", "");
    if (!req.value("storage", "").empty()) { // FTPS only reaches the USB stick or SD card
        answer(r.seq, STORAGE_UNAVAILABLE, "{}");
        return;
    }
    const bool model = type == "model";
    // "sdcard" is where older versions of this slicer put files on X1, P1 and A1.
    const std::vector<std::string> folders = model ? std::vector<std::string>{"cache", "sdcard"} : type == "video" ? std::vector<std::string>{"ipcam"} : std::vector<std::string>{"timelapse"};

    std::map<std::string, File> found;
    json files = json::array();
    auto add = [&](const std::string &dir, const std::vector<FtpEntry> &entries) {
        for (const FtpEntry &e : entries) {
            const std::string name = lower(e.name);
            if (e.is_dir || e.name[0] == '.') continue;
            if (model ? !ends_with(name, ".3mf") : !ends_with(name, ".mp4") && !ends_with(name, ".avi")) continue;
            const std::string path = dir + "/" + e.name;
            const File        f{e.size, model ? e.time : time_from_name(e.name, e.time)};
            found[path] = f;
            files.push_back({{"name", e.name}, {"path", path}, {"size", f.size}, {"time", (long long) f.time}});
        }
    };
    std::vector<FtpEntry> root, entries;
    Result res = client.list("/", root);
    if (res == Result::Ok && model) add("", root);
    for (const std::string &folder : folders) {
        if (res != Result::Ok) break;
        if (std::none_of(root.begin(), root.end(), [&](const FtpEntry &e) { return e.is_dir && e.name == folder; })) continue;
        res = client.list("/" + folder, entries);
        if (res == Result::Ok) add("/" + folder, entries);
    }
    if (res != Result::Ok) {
        answer(r.seq, answer_code(res), "{}");
        return;
    }
    BOOST_LOG_TRIVIAL(info) << "Waschbaer storage: " << files.size() << " files of type " << type;
    {
        std::lock_guard<std::mutex> l(m_mutex);
        for (auto &f : found) m_files[f.first] = f.second;
    }
    answer(r.seq, SUCCESS, dump({{"file_lists", files}}));
}

// Pictures of videos, and parts of .3mf files: either one by one, or packed into one
// small .3mf per file ("zip"). Paths look like "/a.gcode.3mf#Metadata/plate_1.png".
void PrinterStorage::previews(FtpsClient &client, const Request &r)
{
    const json req = json::parse(r.json);
    std::vector<std::pair<std::string, std::vector<std::string>>> files;
    for (const json &p : req.value("paths", json::array())) {
        const std::string path = p.get<std::string>();
        const size_t      hash = path.rfind('#');
        if (hash == std::string::npos) continue;
        const std::string file = path.substr(0, hash);
        if (files.empty() || files.back().first != file) files.push_back({file, {}});
        files.back().second.push_back(path.substr(hash + 1));
    }
    const bool zip = req.value("zip", false);
    size_t     left = 0;
    for (const auto &f : files) left += zip ? 1 : f.second.size();
    if (left == 0) {
        answer(r.seq, FILE_NO_EXIST, "{}");
        return;
    }

    auto reply = [&](const std::string &path, const std::string &name, Result res, const std::string &data) {
        --left;
        if (res == Result::Cancelled) return false;
        // An error ends the whole request in the app, and it then also gives up on the files
        // that come after. So leave failed ones out; the app notices which are missing.
        if (data.empty()) return left > 0 || answer(r.seq, res == Result::Ok ? int(FILE_NO_EXIST) : answer_code(res), "{}");
        return answer(r.seq, left ? CONTINUE : SUCCESS, dump({{"path", path}, {"thumbnail", name}, {"size", data.size()}}), data.data(), data.size());
    };
    for (const auto &f : files) {
        const std::string name = f.first.substr(f.first.rfind('/') + 1);
        File              file;
        const bool        known   = known_file(f.first, file);
        const std::string picture = video_picture(f.first);
        if (known && !zip && !picture.empty()) {
            for (const std::string &sub : f.second) {
                std::string data;
                Result      res = client.read(picture, [&](const char *d, size_t n) { data.append(d, n); return data.size() < MAX_PICTURE && !cancelled(r.seq); });
                if (res != Result::Ok) data.clear();
                if (!reply(f.first + "#" + sub, name, res, data)) return;
            }
            continue;
        }
        model_file::Parts parts;
        const Result res = known ? load_model(client, r.seq, f.first, {f.second.begin(), f.second.end()}, parts) : Result::NotFound;
        if (zip) {
            if (!reply(f.first, name, res, res == Result::Ok && !parts.empty() ? model_file::pack(parts) : std::string())) return;
        } else {
            for (const std::string &sub : f.second)
                if (!reply(f.first + "#" + sub, name, res, parts[sub])) return;
        }
    }
}

PrinterStorage::Result PrinterStorage::load_model(FtpsClient &client, uint32_t seq, const std::string &path, const std::set<std::string> &names, model_file::Parts &out)
{
    File file;
    if (!known_file(path, file)) return Result::NotFound;
    if (file.size == 0) return Result::Failed;
    auto it = std::find_if(m_models.begin(), m_models.end(), [&](const CachedModel &m) { return m.path == path; });
    if (it != m_models.end() && (it->file.size != file.size || it->file.time != file.time)) {
        m_models.erase(it);
        it = m_models.end();
    }

    auto has_all = [&](const CachedModel &m) { return std::all_of(names.begin(), names.end(), [&](const std::string &n) { return m.parts.count(n) || m.absent.count(n); }); };
    if (it == m_models.end() || !has_all(*it)) {
        const bool  first = it == m_models.end();
        CachedModel m{path, file, true, {}, {}};
        Result      res = Result::NoPartialRead;
        if (!m_whole_files_only) {
            // Read only the blocks that the archive reader asks for.
            std::map<uint64_t, std::string> blocks;
            Result error = Result::Ok;
            auto read_at = [&](uint64_t offset, void *buffer, size_t size) -> size_t {
                size_t done = 0;
                while (done < size && offset + done < file.size) {
                    const uint64_t pos = offset + done, start = pos / BLOCK * BLOCK;
                    auto b = blocks.find(start);
                    if (b == blocks.end()) {
                        std::string data;
                        error = cancelled(seq) ? Result::Cancelled : client.read_part(path, start, size_t(std::min<uint64_t>(BLOCK, file.size - start)), data);
                        if (error != Result::Ok) return done;
                        b = blocks.emplace(start, std::move(data)).first;
                    }
                    const size_t n = std::min<size_t>(size - done, b->second.size() - size_t(pos - start));
                    std::memcpy(static_cast<char *>(buffer) + done, b->second.data() + (pos - start), n);
                    done += n;
                }
                return done;
            };
            // P1 and A1 can't read from the middle of a file; this finds out even for small files.
            std::string probe;
            error = file.size > 1 ? client.read_part(path, file.size - 1, 1, probe) : Result::Ok;
            if (error == Result::NoPartialRead) {
                m_whole_files_only = true;
                BOOST_LOG_TRIVIAL(info) << "Waschbaer storage: this printer only sends files from the start";
            } else if (error != Result::Ok) {
                return error;
            } else {
                auto wanted = [](const std::string &n) {
                    return !ends_with(n, ".gcode") && (n == "_rels/.rels" || n == "3D/3dmodel.model" || ends_with(n, ".config") ||
                                                       n == "Metadata/filament_sequence.json" || (ends_with(n, ".png") && n.find("plate_") != std::string::npos && n.find("small") == std::string::npos));
                };
                res = model_file::extract(file.size, read_at, [&](const std::string &n) { return names.count(n) || wanted(n); }, m.parts) ?
                          Result::Ok : error != Result::Ok ? error : Result::Failed;
            }
        }
        if (res == Result::NoPartialRead) {
            bool usable = false;
            if (first) {
                res = load_front(client, seq, path, m.parts, usable);
                if (res != Result::Ok) return res;
                m.complete = false;
                usable = usable && has_all(m);
            }
            if (!usable) {
                m.parts.clear();
                m.complete = true;
                res = load_whole(client, seq, path, file, m.parts);
            }
        }
        if (res != Result::Ok) return res;
        if (m.complete)
            for (const std::string &n : names)
                if (!m.parts.count(n)) m.absent.insert(n);
        if (it != m_models.end()) m_models.erase(it);
        m_models.push_front(std::move(m));
        if (m_models.size() > MAX_CACHED_FILES) m_models.pop_back();
        it = m_models.begin();
    }
    for (const std::string &n : names) {
        const auto p = it->parts.find(n);
        if (p != it->parts.end()) out[n] = p->second;
    }
    return Result::Ok;
}

PrinterStorage::Result PrinterStorage::load_front(FtpsClient &client, uint32_t seq, const std::string &path, model_file::Parts &parts, bool &usable)
{
    using State = model_file::FrontScanner::State;
    model_file::FrontScanner scanner;
    std::string data;
    State       state   = State::NeedMore;
    size_t      scanned = 0;
    bool        stop    = false;
    const Result res = client.read(path, [&](const char *d, size_t n) {
        data.append(d, n);
        if ((stop = cancelled(seq))) return false;
        if (data.size() - scanned < 32 * 1024) return true;
        scanned = data.size();
        state   = scanner.scan(data, false);
        if (state == State::NeedMore && data.size() > MAX_FRONT) state = State::Unusable;
        return state == State::NeedMore;
    });
    if (stop) return Result::Cancelled;
    if (state == State::NeedMore) {
        if (res != Result::Ok) return res;
        state = scanner.scan(data, true);
    }
    usable = state == State::Done;
    if (usable) parts = scanner.parts();
    return Result::Ok;
}

PrinterStorage::Result PrinterStorage::load_whole(FtpsClient &client, uint32_t seq, const std::string &path, const File &file, model_file::Parts &parts)
{
    if (file.size > MAX_WHOLE_FILE) return Result::Failed;
    BOOST_LOG_TRIVIAL(info) << "Waschbaer storage: reading all " << file.size << " bytes of a model file";
    std::string  data;
    const Result res = client.read(path, [&](const char *d, size_t n) {
        data.append(d, n);
        return data.size() <= MAX_WHOLE_FILE && !cancelled(seq);
    });
    if (res != Result::Ok) return res;
    auto read_at = [&](uint64_t offset, void *buffer, size_t size) -> size_t {
        if (offset >= data.size()) return 0;
        size = std::min<size_t>(size, data.size() - size_t(offset));
        std::memcpy(buffer, data.data() + offset, size);
        return size;
    };
    return model_file::extract(data.size(), read_at, [](const std::string &n) { return !ends_with(n, ".gcode"); }, parts) ? Result::Ok : Result::Failed;
}

void PrinterStorage::download(FtpsClient &client, const Request &r)
{
    const json        req  = json::parse(r.json);
    const std::string path = req.value("path", "");
    File              file;
    if (!known_file(path, file)) { // also "mem:/..." of the part skipping dialog
        answer(r.seq, FILE_NO_EXIST, "{}");
        return;
    }
    int64_t     total = -1;
    uint64_t    sent  = 0;
    std::string chunk;
    Md5         md5;
    bool        gone = false;
    auto flush = [&](bool last) {
        md5.add(chunk);
        json reply = {{"path", path}, {"offset", sent}, {"size", chunk.size()}, {"total", total}};
        if (last) reply["file_md5"] = md5.hex();
        sent += chunk.size();
        gone = !answer(r.seq, last ? SUCCESS : CONTINUE, dump(reply), chunk.data(), chunk.size());
        chunk.clear();
        return !gone;
    };
    const Result res = client.read(path, [&](const char *d, size_t n) {
        if (total < 0) total = int64_t(file.size);
        // Keep the last piece back until it is sure that the file is complete.
        if (chunk.size() >= CHUNK && !flush(false)) return false;
        chunk.append(d, n);
        return !cancelled(r.seq);
    }, &total);
    if (gone || cancelled(r.seq)) return;
    if (total < 0) total = int64_t(file.size);
    if (res != Result::Ok || sent + chunk.size() != uint64_t(total)) {
        BOOST_LOG_TRIVIAL(warning) << "Waschbaer storage: download incomplete, " << sent + chunk.size() << " of " << total << " bytes";
        answer(r.seq, res == Result::Ok ? int(FILE_SIZE_ERR) : answer_code(res), "{}");
        return;
    }
    if (flush(true)) BOOST_LOG_TRIVIAL(info) << "Waschbaer storage: downloaded " << total << " bytes";
}

void PrinterStorage::remove(FtpsClient &client, const Request &r)
{
    const json req = json::parse(r.json);
    int        result = SUCCESS;
    for (const json &p : req.value("paths", json::array())) {
        const std::string path = p.get<std::string>();
        File              file;
        if (!known_file(path, file)) {
            result = FILE_NO_EXIST;
            continue;
        }
        const Result res = client.remove(path);
        if (res != Result::Ok) {
            result = answer_code(res);
            continue;
        }
        BOOST_LOG_TRIVIAL(info) << "Waschbaer storage: deleted a file";
        const std::string picture = video_picture(path);
        if (!picture.empty()) client.remove(picture);
        std::lock_guard<std::mutex> l(m_mutex);
        m_files.erase(path);
    }
    answer(r.seq, result, "{}");
}

}} // namespace Slic3r::Waschbaer
