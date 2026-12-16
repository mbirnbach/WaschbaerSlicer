// Waschbaer Slicer: open replacement for the camera half of Bambu's closed
// BambuSource library. Reads the printer's own camera stream directly on the
// local network, with the user "bblp" and the access code:
//   - X1, H2, ...: RTSP with H.264 video, over TLS on port 322
//   - P1, A1:      single JPEG pictures, over TLS on port 6000
// The printer reports which one it has; MediaPlayCtrl puts it into the URL.
//
// The printer's TLS key must match the one remembered for its control and
// upload connections; the access code is never sent to anything else.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

#include "H264Rtp.hpp"

namespace Slic3r { namespace Waschbaer {

struct CameraUrl {
    std::string    host, user, password, path, dev_id;
    unsigned short port = 322;
    bool           jpeg = false; // JPEG pictures on port 6000 instead of RTSP
};

class CameraTunnel {
public:
    // 0..3 match Bambu_Error. Codes from 100 stop MediaPlayCtrl's automatic retry.
    enum Result {
        Ok = 0, StreamEnd = 1, WouldBlock = 2,
        ConnectFailed = 3, ProtocolError = 4,
        AccessDenied = 110, KeyChanged = 111, Unsupported = 112
    };

    CameraTunnel() = default;
    ~CameraTunnel() { close(); }
    CameraTunnel(const CameraTunnel &) = delete;
    CameraTunnel &operator=(const CameraTunnel &) = delete;

    // "bambu:///rtsps___<user>:<code>@<ip>/streaming/live/1?proto=rtsps&device=<serial>&..."
    // "bambu:///local/<ip>.?port=6000&user=<user>&passwd=<code>&device=<serial>&..."
    // as built by MediaPlayCtrl. Returns Ok, or Unsupported for every other kind of URL.
    static Result parse_url(const std::string &url, CameraUrl &out);

    // Connects and starts the stream; blocks until it runs or failed.
    Result open(const CameraUrl &url);
    // Next picture, H.264 in Annex B form or a whole JPEG file (always a key
    // frame); waits up to wait_ms for one.
    Result read(h264::AccessUnit &out, int wait_ms);
    // Ends the stream. Can be called from another thread than read().
    void   close();

    void video_size(int &width, int &height) const;
    void parameter_sets(h264::Bytes &sps, h264::Bytes &pps) const;
    int  frame_rate() const { return m_frame_rate; }
    bool jpeg() const { return m_jpeg; }

private:
    class Session;

    void push(h264::AccessUnit &&au);
    void set_size(int width, int height);
    void update_parameter_sets(const h264::Bytes &sps, const h264::Bytes &pps);

    std::thread                    m_thread;
    std::atomic<bool>              m_cancel{false};
    std::atomic<int>               m_frame_rate{30};
    std::atomic<bool>              m_jpeg{false};
    mutable std::mutex             m_mutex;
    std::condition_variable        m_cond;
    bool                           m_streaming = false;
    Result                         m_result    = WouldBlock; // set once the session is over
    std::deque<h264::AccessUnit>   m_queue;
    bool                           m_skip_to_key = false;
    h264::Bytes                    m_sps, m_pps;
    int                            m_width = 0, m_height = 0;
};

// Login message and picture header of the port 6000 protocol, and the picture
// size from a JPEG file. Exposed for tests.
namespace jpeg {
h264::Bytes login_message(const std::string &user, const std::string &password);
constexpr size_t PICTURE_HEADER = 16;
// Size of the JPEG file that follows the header, 0 if the header makes no sense.
size_t payload_size(const uint8_t *header);
bool   parse_size(const uint8_t *data, size_t size, int &width, int &height);
}

// Looks up "Bambu_Create", "Bambu_ReadSample", ... in the open tunnel, the same
// way the app looks them up in BambuSource. nullptr if not provided.
void *camera_tunnel_function(const char *name);

}} // namespace Slic3r::Waschbaer
