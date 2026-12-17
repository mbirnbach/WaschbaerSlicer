// Waschbaer Slicer: open replacement for the file half of Bambu's closed
// BambuSource library. Answers the requests of PrinterFileSystem (list, preview,
// download, delete) from the printer's own FTPS server.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <ctime>
#include <deque>
#include <list>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>

#include "FtpsClient.hpp"
#include "ModelFile.hpp"

namespace Slic3r { namespace Waschbaer {

class PrinterStorage {
public:
    // "bambu:///ftps/<ip>?user=<user>&passwd=<code>&device=<serial>&..." as built by MediaFilePanel.
    static bool parse_url(const std::string &url, FtpsLogin &out);

    explicit PrinterStorage(const FtpsLogin &login) : m_login(login) {}
    ~PrinterStorage() { close(); }
    PrinterStorage(const PrinterStorage &) = delete;
    PrinterStorage &operator=(const PrinterStorage &) = delete;

    // Logs in. Returns 0, or an error code of CameraTunnel::Result, -1 if the printer can't be reached.
    int  open();
    // One request: JSON, as PrinterFileSystem::SendRequest builds it.
    int  send(const std::string &message);
    // Next answer: JSON, an empty line, then data. False if there is none yet.
    bool receive(std::string &out);
    // Can be called from another thread than the others.
    void close();

private:
    struct File { uint64_t size; time_t time; };
    struct Request { int type; uint32_t seq; std::string json; };
    struct Worker {
        std::thread          thread;
        std::deque<Request>  requests;
    };
    struct CachedModel {
        std::string       path;
        File              file;
        bool              complete; // else only what FrontScanner found
        model_file::Parts parts;
        std::set<std::string> absent; // asked for, but not in the file
    };
    using Result = FtpsClient::Result;

    void run(Worker &worker);
    void handle(FtpsClient &client, const Request &request);
    void list(FtpsClient &client, const Request &request);
    void previews(FtpsClient &client, const Request &request);
    void download(FtpsClient &client, const Request &request);
    void remove(FtpsClient &client, const Request &request);

    Result load_model(FtpsClient &client, uint32_t seq, const std::string &path, const std::set<std::string> &names, model_file::Parts &out);
    Result load_front(FtpsClient &client, uint32_t seq, const std::string &path, model_file::Parts &parts, bool &usable);
    Result load_whole(FtpsClient &client, uint32_t seq, const std::string &path, const File &file, model_file::Parts &parts);

    bool known_file(const std::string &path, File &out);
    bool cancelled(uint32_t seq);
    // Waits while too many answers are unread. False once the request or everything is cancelled.
    bool answer(uint32_t seq, int result, const std::string &reply_json, const char *data = nullptr, size_t size = 0);

    const FtpsLogin         m_login;
    std::atomic<bool>       m_cancel{false};
    std::mutex              m_mutex;
    std::condition_variable m_cond;
    Worker                  m_browse, m_download; // separate, so that browsing goes on during a long download
    std::deque<std::pair<uint32_t, std::string>> m_answers;
    size_t                  m_answer_bytes = 0;
    std::set<uint32_t>      m_cancelled;
    std::map<std::string, File> m_files; // everything listed so far; nothing else is ever read or deleted
    // Only used by the browsing thread.
    std::list<CachedModel>  m_models;
    bool                    m_whole_files_only = false;
};

}} // namespace Slic3r::Waschbaer
