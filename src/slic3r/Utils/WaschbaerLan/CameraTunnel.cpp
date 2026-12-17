#include "CameraTunnel.hpp"
#include "LanAgent.hpp"
#include "PrinterStorage.hpp"

#define BAMBU_DYNAMIC
#include "../../GUI/Printer/BambuTunnel.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <sstream>

#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/log/trivial.hpp>

#include <openssl/evp.h>

namespace asio = boost::asio;
namespace ssl  = boost::asio::ssl;
using tcp      = boost::asio::ip::tcp;

namespace Slic3r { namespace Waschbaer {

namespace {

constexpr int    CONNECT_TIMEOUT_MS = 8000;
constexpr int    REPLY_TIMEOUT_MS   = 8000;
constexpr int    IDLE_TIMEOUT_MS    = 10000; // no video data for this long means the stream is dead
constexpr int    CANCEL_POLL_MS     = 50;
constexpr int    JPEG_TIMEOUT_MS    = 20000; // P1 and A1 send about one picture per second or less
constexpr size_t MAX_JPEG           = 8 * 1024 * 1024;
constexpr size_t MAX_HEADER         = 64 * 1024;
constexpr size_t MAX_BODY           = 1024 * 1024;
constexpr size_t MAX_QUEUED         = 90;    // pictures; beyond that skip ahead to the next key frame

std::string lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return s;
}

std::string trim(const std::string &s)
{
    const size_t b = s.find_first_not_of(" \t\r\n");
    return b == std::string::npos ? std::string() : s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1);
}

bool starts_with(const std::string &s, const std::string &prefix) { return s.compare(0, prefix.size(), prefix) == 0; }

std::string percent_decode(const std::string &s)
{
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() && std::isxdigit((unsigned char) s[i + 1]) && std::isxdigit((unsigned char) s[i + 2])) {
            out += char(std::strtol(s.substr(i + 1, 2).c_str(), nullptr, 16));
            i += 2;
        } else {
            out += s[i];
        }
    }
    return out;
}

std::string base64(const std::string &in)
{
    std::string out(4 * ((in.size() + 2) / 3) + 1, '\0');
    const int n = EVP_EncodeBlock(reinterpret_cast<unsigned char *>(&out[0]), reinterpret_cast<const unsigned char *>(in.data()), int(in.size()));
    out.resize(n > 0 ? size_t(n) : 0);
    return out;
}

std::string md5_hex(const std::string &in)
{
    unsigned char hash[EVP_MAX_MD_SIZE];
    unsigned int  len = 0;
    if (EVP_Digest(in.data(), in.size(), hash, &len, EVP_md5(), nullptr) != 1) return {};
    static const char hex[] = "0123456789abcdef";
    std::string out;
    for (unsigned int i = 0; i < len; ++i) {
        out += hex[hash[i] >> 4];
        out += hex[hash[i] & 15];
    }
    return out;
}

// key="value" or key=value out of a header such as WWW-Authenticate.
std::string header_param(const std::string &header, const std::string &key)
{
    const std::string l = lower(header);
    size_t pos = 0;
    while ((pos = l.find(key + "=", pos)) != std::string::npos) {
        if (pos == 0 || !std::isalnum((unsigned char) l[pos - 1])) {
            size_t b = pos + key.size() + 1;
            if (b < header.size() && header[b] == '"') {
                const size_t e = header.find('"', b + 1);
                return header.substr(b + 1, e == std::string::npos ? std::string::npos : e - b - 1);
            }
            return trim(header.substr(b, header.find_first_of(",;", b) - b));
        }
        pos += key.size();
    }
    return {};
}

struct Message {
    int                                              status = 0; // 0 if this isn't a response
    std::vector<std::pair<std::string, std::string>> headers;    // names in lower case
    std::string                                      body;

    std::string get(const std::string &name) const
    {
        for (auto &h : headers)
            if (h.first == name) return h.second;
        return {};
    }
};

// What we need from the video section of the SDP.
struct Video {
    int         payload_type = -1;
    int         frame_rate   = 30;
    std::string control;
    h264::Bytes sps, pps;
};

bool parse_sdp(const std::string &sdp, Video &v)
{
    std::istringstream in(sdp);
    std::string        line;
    bool               in_video = false, is_h264 = false;
    while (std::getline(in, line)) {
        line = trim(line);
        if (starts_with(line, "m=")) {
            if (is_h264) break; // the first H.264 section is complete
            in_video = starts_with(line, "m=video ");
            if (in_video) {
                v = Video();
                std::istringstream m(line);
                std::string kind, port, proto;
                m >> kind >> port >> proto >> v.payload_type;
            }
        } else if (in_video && starts_with(line, "a=rtpmap:")) {
            if (std::atoi(line.c_str() + 9) == v.payload_type && lower(line).find("h264/") != std::string::npos) is_h264 = true;
        } else if (in_video && starts_with(line, "a=control:")) {
            v.control = line.substr(10);
        } else if (in_video && starts_with(line, "a=framerate:")) {
            const int fps = int(std::atof(line.c_str() + 12) + 0.5);
            if (fps > 0 && fps <= 120) v.frame_rate = fps;
        } else if (in_video && starts_with(line, "a=fmtp:")) {
            h264::decode_sprop(header_param(line, "sprop-parameter-sets"), v.sps, v.pps);
        }
    }
    return is_h264;
}

} // namespace

// The port 6000 protocol: the client sends one login message, the printer then
// sends pictures, each behind a 16 byte header. All numbers are little endian.
namespace jpeg {

h264::Bytes login_message(const std::string &user, const std::string &password)
{
    h264::Bytes m(80, 0);
    m[0] = 0x40;                                            // size of what follows the header
    m[5] = 0x30;                                            // 0x3000: login
    std::copy_n(user.begin(), std::min<size_t>(user.size(), 32), m.begin() + 16);
    std::copy_n(password.begin(), std::min<size_t>(password.size(), 32), m.begin() + 48);
    return m;
}

size_t payload_size(const uint8_t *h)
{
    const size_t n = size_t(h[0]) | size_t(h[1]) << 8 | size_t(h[2]) << 16 | size_t(h[3]) << 24;
    return n < 4 || n > MAX_JPEG ? 0 : n;
}

bool parse_size(const uint8_t *d, size_t size, int &width, int &height)
{
    if (size < 4 || d[0] != 0xff || d[1] != 0xd8) return false;
    size_t pos = 2;
    while (pos + 4 <= size) {
        if (d[pos] != 0xff) return false;
        const int marker = d[pos + 1];
        if (marker == 0xff) { ++pos; continue; } // fill byte
        if (marker == 0xd9 || marker == 0xda) return false;
        const size_t len = size_t(d[pos + 2]) << 8 | d[pos + 3];
        if (marker >= 0xc0 && marker <= 0xcf && marker != 0xc4 && marker != 0xc8 && marker != 0xcc) {
            if (pos + 9 > size) return false;
            height = d[pos + 5] << 8 | d[pos + 6];
            width  = d[pos + 7] << 8 | d[pos + 8];
            return width > 0 && height > 0;
        }
        if (len < 2) return false;
        pos += 2 + len;
    }
    return false;
}

} // namespace jpeg

// ---------------------------------------------------------------------------
// Session: one connection to the printer, used only from CameraTunnel's own thread.
// Every network step runs the io_context until it is done, timed out or
// cancelled, so the code below reads top to bottom.
// ---------------------------------------------------------------------------

class CameraTunnel::Session {
public:
    Session(CameraTunnel &owner, const CameraUrl &url)
        : m_owner(owner), m_url(url), m_stream(m_io, m_ctx), m_rtp([&owner](h264::AccessUnit &&au) { owner.push(std::move(au)); })
    {
        // The printer's certificate comes from Bambu's private authority, so it is
        // checked against the remembered key in check_key() instead.
        m_ctx.set_verify_mode(ssl::verify_none);
        SSL_CTX_set_min_proto_version(m_ctx.native_handle(), TLS1_2_VERSION);
        m_uri = "rtsps://" + m_url.host + ":" + std::to_string(m_url.port) + m_url.path;
    }

    Result run()
    {
        Result r = connect();
        if (r == Ok && m_url.jpeg) {
            r = jpeg_stream();
        } else {
            r = r == Ok ? start_stream() : r;
            if (r == Ok) {
                r = stream();
                teardown();
            }
        }
        boost::system::error_code ec;
        m_stream.lowest_layer().close(ec);
        return r;
    }

private:
    template<class Start> boost::system::error_code step(int timeout_ms, Start start)
    {
        bool                      done = false;
        boost::system::error_code result;
        start([&](const boost::system::error_code &ec) { result = ec; done = true; });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (!done && !should_stop() && std::chrono::steady_clock::now() < deadline) {
            m_io.restart();
            m_io.run_for(std::chrono::milliseconds(CANCEL_POLL_MS));
        }
        if (!done) {
            boost::system::error_code ignored;
            if (should_stop())
                m_stream.lowest_layer().cancel(ignored); // stays open for the TEARDOWN
            else
                m_stream.lowest_layer().close(ignored);
            while (!done) { // let the aborted operation finish, it refers to this frame
                m_io.restart();
                m_io.run();
            }
            result = asio::error::timed_out;
        }
        return result;
    }

    bool should_stop() const { return !m_closing && m_owner.m_cancel; }

    Result connect()
    {
        boost::system::error_code ec;
        const auto addr = asio::ip::make_address(m_url.host, ec);
        if (ec) {
            BOOST_LOG_TRIVIAL(warning) << "Waschbaer camera: the printer address is not an IP address";
            return ConnectFailed;
        }
        ec = step(CONNECT_TIMEOUT_MS, [&](auto cb) { m_stream.lowest_layer().async_connect(tcp::endpoint(addr, m_url.port), cb); });
        if (ec) {
            BOOST_LOG_TRIVIAL(warning) << "Waschbaer camera: TCP connect to port " << m_url.port << " failed: " << ec.value() << " " << ec.message();
            return ConnectFailed;
        }
        ec = step(CONNECT_TIMEOUT_MS, [&](auto cb) { m_stream.async_handshake(ssl::stream_base::client, cb); });
        if (ec) {
            BOOST_LOG_TRIVIAL(warning) << "Waschbaer camera: TLS handshake failed: " << ec.message();
            return ConnectFailed;
        }
        if (!PinStore::shared().trusts(m_url.dev_id, "camera", peer_key_pin(m_stream.native_handle()))) {
            BOOST_LOG_TRIVIAL(error) << "Waschbaer camera: the printer's TLS key is not the remembered one, access code not sent";
            return KeyChanged;
        }
        return Ok;
    }

    Result jpeg_stream()
    {
        const h264::Bytes login = jpeg::login_message(m_url.user, m_url.password);
        if (step(REPLY_TIMEOUT_MS, [&](auto cb) {
                asio::async_write(m_stream, asio::buffer(login), [cb](const boost::system::error_code &ec, size_t) { cb(ec); });
            }))
            return ConnectFailed;
        const auto start    = std::chrono::steady_clock::now();
        bool       received = false;
        while (true) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(JPEG_TIMEOUT_MS);
            size_t     size     = 0;
            if (fill(jpeg::PICTURE_HEADER, deadline)) {
                size = jpeg::payload_size(m_buf.data() + m_pos);
                if (size == 0) {
                    BOOST_LOG_TRIVIAL(warning) << "Waschbaer camera: unexpected data instead of a picture";
                    return ProtocolError;
                }
            }
            if (size == 0 || !fill(jpeg::PICTURE_HEADER + size, deadline)) {
                if (m_owner.m_cancel) return StreamEnd;
                BOOST_LOG_TRIVIAL(warning) << "Waschbaer camera: " << (received ? "stream ended" : "no picture received") << ": " << m_read_error.message();
                // The printer gives no reason, it just hangs up after a wrong access code.
                return received || m_read_error == asio::error::timed_out ? ConnectFailed : AccessDenied;
            }
            h264::AccessUnit picture;
            const auto       begin = m_buf.begin() + m_pos + jpeg::PICTURE_HEADER;
            picture.data.assign(begin, begin + size);
            picture.key      = true;
            picture.rtp_time = uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count() * 90);
            m_pos += jpeg::PICTURE_HEADER + size;
            int width = 0, height = 0;
            if (!jpeg::parse_size(picture.data.data(), size, width, height)) {
                BOOST_LOG_TRIVIAL(warning) << "Waschbaer camera: skipped a picture that is no JPEG";
                continue;
            }
            m_owner.set_size(width, height);
            if (!received) {
                received = true;
                BOOST_LOG_TRIVIAL(info) << "Waschbaer camera: JPEG stream started";
                std::lock_guard<std::mutex> l(m_owner.m_mutex);
                m_owner.m_streaming = true;
            }
            m_owner.push(std::move(picture));
        }
    }

    Result start_stream()
    {
        Message reply;
        Result  r = request("DESCRIBE", m_uri, "Accept: application/sdp\r\n", reply);
        if (r != Ok) return r;

        Video video;
        if (!parse_sdp(reply.body, video)) {
            BOOST_LOG_TRIVIAL(warning) << "Waschbaer camera: the printer offers no H.264 video";
            return ProtocolError;
        }
        m_payload_type = video.payload_type;
        if (!video.sps.empty()) m_rtp.set_parameter_sets(video.sps, video.pps);
        m_owner.m_frame_rate = video.frame_rate;
        m_owner.update_parameter_sets(video.sps, video.pps);

        std::string base = reply.get("content-base");
        if (!starts_with(base, "rtsp")) base = m_uri;
        std::string track = base;
        if (starts_with(lower(video.control), "rtsp"))
            track = video.control;
        else if (!video.control.empty() && video.control != "*")
            track = base + (base.back() == '/' ? "" : "/") + video.control;

        r = request("SETUP", track, "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n", reply);
        if (r != Ok) return r;
        const std::string channels = header_param(reply.get("transport"), "interleaved");
        if (!channels.empty()) m_channel = std::atoi(channels.c_str());
        const std::string session = reply.get("session");
        m_session = trim(session.substr(0, session.find(';')));
        const int timeout = std::atoi(header_param(session, "timeout").c_str());
        m_keepalive = std::chrono::seconds(std::max(5, (timeout > 0 ? timeout : 60) / 2));
        m_aggregate = base;

        r = request("PLAY", m_aggregate, "Range: npt=0.000-\r\n", reply);
        if (r != Ok) return r;
        BOOST_LOG_TRIVIAL(info) << "Waschbaer camera: stream started, " << video.frame_rate << " fps announced";
        std::lock_guard<std::mutex> l(m_owner.m_mutex);
        m_owner.m_streaming = true;
        m_owner.m_cond.notify_all();
        return Ok;
    }

    Result stream()
    {
        auto next_keepalive = std::chrono::steady_clock::now() + m_keepalive;
        while (!m_owner.m_cancel) {
            if (std::chrono::steady_clock::now() >= next_keepalive) {
                // The reply arrives between video packets and is skipped in next_message().
                if (!send_request("OPTIONS", m_aggregate, "")) return m_owner.m_cancel ? StreamEnd : ConnectFailed;
                next_keepalive = std::chrono::steady_clock::now() + m_keepalive;
            }
            Message ignored;
            const Result r = next_message(ignored, IDLE_TIMEOUT_MS, false);
            if (r != Ok) {
                if (m_owner.m_cancel) return StreamEnd;
                BOOST_LOG_TRIVIAL(warning) << "Waschbaer camera: stream ended, code " << int(r);
                return r;
            }
        }
        return StreamEnd;
    }

    void teardown()
    {
        if (!m_stream.lowest_layer().is_open()) return;
        m_closing = true; // allowed although the stream was cancelled, but only briefly
        send_request("TEARDOWN", m_aggregate, "", 300);
    }

    // Sends a request and waits for its reply; answers one login challenge.
    Result request(const char *method, const std::string &uri, const std::string &extra, Message &reply)
    {
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (!send_request(method, uri, extra)) return ConnectFailed;
            const std::string cseq = std::to_string(m_cseq);
            do {
                const Result r = next_message(reply, REPLY_TIMEOUT_MS, true);
                if (r != Ok) {
                    if (!m_owner.m_cancel) BOOST_LOG_TRIVIAL(warning) << "Waschbaer camera: no reply to " << method;
                    return r;
                }
            } while (reply.status == 0 || (!reply.get("cseq").empty() && reply.get("cseq") != cseq));
            if (reply.status == 200) return Ok;
            if (reply.status != 401 || attempt > 0 || !use_challenge(reply)) break;
        }
        BOOST_LOG_TRIVIAL(warning) << "Waschbaer camera: " << method << " refused, status " << reply.status;
        return reply.status == 401 || reply.status == 403 ? AccessDenied : ProtocolError;
    }

    bool use_challenge(const Message &reply)
    {
        bool basic = false;
        for (auto &h : reply.headers) {
            if (h.first != "www-authenticate") continue;
            const std::string kind = lower(h.second.substr(0, 6));
            if (kind == "digest") {
                const std::string algorithm = lower(header_param(h.second, "algorithm"));
                if (!algorithm.empty() && algorithm != "md5") continue;
                m_realm = header_param(h.second, "realm");
                m_nonce = header_param(h.second, "nonce");
                m_auth  = Auth::Digest;
                return true;
            }
            if (starts_with(kind, "basic")) basic = true;
        }
        if (basic) m_auth = Auth::Basic;
        return basic;
    }

    bool send_request(const std::string &method, const std::string &uri, const std::string &extra, int timeout_ms = REPLY_TIMEOUT_MS)
    {
        std::string text = method + " " + uri + " RTSP/1.0\r\nCSeq: " + std::to_string(++m_cseq) + "\r\nUser-Agent: WaschbaerSlicer\r\n";
        if (m_auth == Auth::Basic) {
            text += "Authorization: Basic " + base64(m_url.user + ":" + m_url.password) + "\r\n";
        } else if (m_auth == Auth::Digest) {
            const std::string ha1 = md5_hex(m_url.user + ":" + m_realm + ":" + m_url.password);
            const std::string ha2 = md5_hex(method + ":" + uri);
            text += "Authorization: Digest username=\"" + m_url.user + "\", realm=\"" + m_realm + "\", nonce=\"" + m_nonce + "\", uri=\"" + uri +
                    "\", response=\"" + md5_hex(ha1 + ":" + m_nonce + ":" + ha2) + "\"\r\n";
        }
        if (!m_session.empty()) text += "Session: " + m_session + "\r\n";
        text += extra + "\r\n";
        return !step(timeout_ms, [&](auto cb) {
            asio::async_write(m_stream, asio::buffer(text), [cb](const boost::system::error_code &ec, size_t) { cb(ec); });
        });
    }

    // Reads one RTSP message, or one video packet unless only_rtsp is set. Video
    // packets go to the depacketizer either way.
    Result next_message(Message &msg, int timeout_ms, bool only_rtsp)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (true) {
            if (!fill(4, deadline)) return ConnectFailed;
            if (m_buf[m_pos] != '$') break;
            const int    channel = m_buf[m_pos + 1];
            const size_t size    = (size_t(m_buf[m_pos + 2]) << 8) | m_buf[m_pos + 3];
            if (!fill(4 + size, deadline)) return ConnectFailed;
            const uint8_t *packet = m_buf.data() + m_pos + 4;
            if (channel == m_channel && size >= 2 && (packet[1] & 0x7f) == m_payload_type) m_rtp.feed(packet, size);
            m_pos += 4 + size;
            if (!only_rtsp) return Ok;
        }

        msg = Message();
        size_t header_end = 0;
        static const char blank_line[] = "\r\n\r\n";
        while (true) {
            const auto it = std::search(m_buf.begin() + m_pos, m_buf.end(), blank_line, blank_line + 4);
            if (it != m_buf.end()) { header_end = size_t(it - m_buf.begin()); break; }
            const size_t have = m_buf.size() - m_pos;
            if (have > MAX_HEADER) return ProtocolError;
            if (!fill(have + 1, deadline)) return ConnectFailed;
        }
        std::istringstream in(std::string(m_buf.begin() + m_pos, m_buf.begin() + header_end));
        std::string        line;
        std::getline(in, line);
        if (starts_with(line, "RTSP/") && line.find(' ') != std::string::npos) msg.status = std::atoi(line.c_str() + line.find(' '));
        while (std::getline(in, line)) {
            const size_t colon = line.find(':');
            if (colon != std::string::npos) msg.headers.emplace_back(lower(trim(line.substr(0, colon))), trim(line.substr(colon + 1)));
        }
        m_pos = header_end + 4;
        const size_t length = std::strtoul(msg.get("content-length").c_str(), nullptr, 10);
        if (length > MAX_BODY) return ProtocolError;
        if (length > 0) {
            if (!fill(length, deadline)) return ConnectFailed;
            msg.body.assign(m_buf.begin() + m_pos, m_buf.begin() + m_pos + length);
            m_pos += length;
        }
        return Ok;
    }

    // Makes sure that `need` unread bytes are buffered.
    bool fill(size_t need, std::chrono::steady_clock::time_point deadline)
    {
        while (m_buf.size() - m_pos < need) {
            if (m_pos > 0) {
                m_buf.erase(m_buf.begin(), m_buf.begin() + m_pos);
                m_pos = 0;
            }
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
            if (left <= 0) { m_read_error = asio::error::timed_out; return false; }
            size_t got = 0;
            m_read_error = step(int(left), [&](auto cb) {
                m_stream.async_read_some(asio::buffer(m_chunk), [cb, &got](const boost::system::error_code &ec, size_t n) { got = n; cb(ec); });
            });
            if (m_read_error) return false;
            m_buf.insert(m_buf.end(), m_chunk.begin(), m_chunk.begin() + got);
        }
        return true;
    }

    enum class Auth { None, Basic, Digest };

    CameraTunnel             &m_owner;
    const CameraUrl           m_url;
    asio::io_context          m_io;
    ssl::context              m_ctx{ssl::context::tls_client};
    ssl::stream<tcp::socket>  m_stream;
    h264::Depacketizer        m_rtp;
    std::string               m_uri, m_aggregate, m_session, m_realm, m_nonce;
    Auth                      m_auth         = Auth::None;
    boost::system::error_code m_read_error;
    int                       m_cseq         = 0;
    int                       m_channel      = 0;
    int                       m_payload_type = -1;
    bool                      m_closing      = false;
    std::chrono::seconds      m_keepalive{30};
    std::array<uint8_t, 65536> m_chunk{};
    std::vector<uint8_t>      m_buf;
    size_t                    m_pos = 0;
};

// ---------------------------------------------------------------------------
// CameraTunnel
// ---------------------------------------------------------------------------

CameraTunnel::Result CameraTunnel::parse_url(const std::string &url, CameraUrl &out)
{
    static const std::string prefix = "bambu:///rtsps___";
    static const std::string jpeg_prefix = "bambu:///local/";
    const size_t query = url.find('?');
    auto param = [&url, query](const std::string &key) {
        std::istringstream in(query == std::string::npos ? std::string() : url.substr(query + 1));
        for (std::string p; std::getline(in, p, '&');)
            if (starts_with(p, key + "=")) return percent_decode(p.substr(key.size() + 1));
        return std::string();
    };
    out        = CameraUrl();
    out.dev_id = param("device");
    if (starts_with(url, jpeg_prefix)) {
        out.jpeg = true;
        out.host = url.substr(jpeg_prefix.size(), query == std::string::npos ? std::string::npos : query - jpeg_prefix.size());
        if (!out.host.empty() && out.host.back() == '.') out.host.pop_back(); // MediaPlayCtrl adds a dot to the address
        out.user       = param("user");
        out.password   = param("passwd");
        const int port = std::atoi(param("port").c_str());
        if (port <= 0 || port > 65535) return Unsupported;
        out.port = (unsigned short) port;
        return out.host.empty() || out.dev_id.empty() ? Unsupported : Ok;
    }
    if (!starts_with(url, prefix)) return Unsupported;
    const std::string where = url.substr(prefix.size(), query == std::string::npos ? std::string::npos : query - prefix.size());
    const size_t slash = where.find('/');
    const std::string authority = where.substr(0, slash);
    const size_t at = authority.rfind('@'), colon = authority.find(':');
    if (slash == std::string::npos || at == std::string::npos || colon == std::string::npos || colon > at) return Unsupported;

    out.user     = percent_decode(authority.substr(0, colon));
    out.password = percent_decode(authority.substr(colon + 1, at - colon - 1));
    out.host     = authority.substr(at + 1);
    out.path     = where.substr(slash);
    const size_t port = out.host.rfind(':');
    if (port != std::string::npos) {
        const int n = std::atoi(out.host.c_str() + port + 1);
        if (n <= 0 || n > 65535) return Unsupported;
        out.port = (unsigned short) n;
        out.host.resize(port);
    }
    return out.host.empty() || out.dev_id.empty() ? Unsupported : Ok;
}

CameraTunnel::Result CameraTunnel::open(const CameraUrl &url)
{
    close();
    m_cancel    = false;
    m_streaming = false;
    m_jpeg      = url.jpeg;
    m_result    = WouldBlock;
    m_thread    = std::thread([this, url] {
        Result r = ConnectFailed;
        try {
            r = Session(*this, url).run();
        } catch (const std::exception &e) {
            BOOST_LOG_TRIVIAL(error) << "Waschbaer camera: " << e.what();
        }
        std::lock_guard<std::mutex> l(m_mutex);
        m_result = r;
        m_cond.notify_all();
    });
    std::unique_lock<std::mutex> l(m_mutex);
    // The size is known from the session description, or else from the first key frame.
    const bool settled = m_cond.wait_for(l, std::chrono::milliseconds(CONNECT_TIMEOUT_MS + (url.jpeg ? JPEG_TIMEOUT_MS : REPLY_TIMEOUT_MS)),
                                         [this] { return (m_streaming && m_width > 0) || m_result != WouldBlock; });
    if (settled) return m_result == WouldBlock ? Ok : m_result;
    l.unlock();
    BOOST_LOG_TRIVIAL(warning) << "Waschbaer camera: gave up waiting for the first picture";
    close();
    return ConnectFailed;
}

void CameraTunnel::close()
{
    m_cancel = true;
    m_cond.notify_all();
    if (m_thread.joinable()) m_thread.join();
    std::lock_guard<std::mutex> l(m_mutex);
    m_queue.clear();
    m_skip_to_key = false;
    m_sps.clear();
    m_pps.clear();
    m_width = m_height = 0;
}

CameraTunnel::Result CameraTunnel::read(h264::AccessUnit &out, int wait_ms)
{
    std::unique_lock<std::mutex> l(m_mutex);
    m_cond.wait_for(l, std::chrono::milliseconds(wait_ms), [this] { return !m_queue.empty() || m_result != WouldBlock || m_cancel; });
    if (m_cancel) return StreamEnd;
    if (m_queue.empty()) return m_result;
    out = std::move(m_queue.front());
    m_queue.pop_front();
    return Ok;
}

void CameraTunnel::push(h264::AccessUnit &&au)
{
    if (au.key && !m_jpeg) {
        // A key frame starts with its SPS and PPS; the size can change when the camera is switched.
        h264::Bytes sps, pps;
        if (h264::leading_parameter_sets(au, sps, pps)) update_parameter_sets(sps, pps);
    }
    std::lock_guard<std::mutex> l(m_mutex);
    if (m_skip_to_key && !au.key) return;
    m_skip_to_key = false;
    if (m_queue.size() >= MAX_QUEUED) { // the reader is too slow: live video must not lag behind
        m_queue.clear();
        if (!au.key) { m_skip_to_key = true; return; }
    }
    m_queue.push_back(std::move(au));
    m_cond.notify_all();
}

void CameraTunnel::update_parameter_sets(const h264::Bytes &sps, const h264::Bytes &pps)
{
    if (sps.empty() || pps.empty()) return;
    {
        std::lock_guard<std::mutex> l(m_mutex);
        if (sps == m_sps && pps == m_pps) return;
    }
    int w = 0, h = 0;
    if (!h264::parse_sps_size(sps, w, h)) {
        BOOST_LOG_TRIVIAL(warning) << "Waschbaer camera: can't read the picture size";
        return;
    }
    {
        std::lock_guard<std::mutex> l(m_mutex);
        m_sps = sps;
        m_pps = pps;
    }
    set_size(w, h);
}

void CameraTunnel::set_size(int width, int height)
{
    std::lock_guard<std::mutex> l(m_mutex);
    if (width == m_width && height == m_height) return;
    BOOST_LOG_TRIVIAL(info) << "Waschbaer camera: picture size " << width << "x" << height;
    m_width  = width;
    m_height = height;
    m_cond.notify_all();
}

void CameraTunnel::video_size(int &width, int &height) const
{
    std::lock_guard<std::mutex> l(m_mutex);
    width  = m_width;
    height = m_height;
}

void CameraTunnel::parameter_sets(h264::Bytes &sps, h264::Bytes &pps) const
{
    std::lock_guard<std::mutex> l(m_mutex);
    sps = m_sps;
    pps = m_pps;
}

// ---------------------------------------------------------------------------
// The part of the BambuSource C interface that video playback and the file
// browser need.
// ---------------------------------------------------------------------------

namespace {

struct TunnelHandle {
    CameraUrl        url;
    CameraTunnel     tunnel;
    h264::AccessUnit sample;
    h264::Bytes      format;
    uint32_t         first_time = 0;
    bool             have_time  = false;
    std::unique_ptr<PrinterStorage> storage; // set for the file browser, then nothing above is used
    std::string      answer;
};

TunnelHandle *handle(Bambu_Tunnel t) { return static_cast<TunnelHandle *>(t); }

int tunnel_create(Bambu_Tunnel *tunnel, char const *path)
{
    if (!tunnel || !path) return -1;
    auto h = std::make_unique<TunnelHandle>();
    FtpsLogin login;
    if (PrinterStorage::parse_url(path, login)) {
        h->storage = std::make_unique<PrinterStorage>(login);
        *tunnel    = h.release();
        return Bambu_success;
    }
    // The part skipping dialog also uses port 6000, with the same URL as the camera.
    // Only MediaPlayCtrl adds play_start_ms, so this is how to tell the camera apart.
    if (CameraTunnel::parse_url(path, h->url) != CameraTunnel::Ok || (h->url.jpeg && !std::strstr(path, "play_start_ms="))) {
        // Part skipping and cloud streams. Same code as without BambuSource.
        BOOST_LOG_TRIVIAL(warning) << "Waschbaer camera: this kind of connection is not supported, only the camera and the file browser";
        return -2;
    }
    *tunnel = h.release();
    return Bambu_success;
}

int tunnel_open(Bambu_Tunnel t) { return handle(t)->storage ? handle(t)->storage->open() : handle(t)->tunnel.open(handle(t)->url); }

int tunnel_start_stream(Bambu_Tunnel, bool video) { return video ? Bambu_success : Bambu_stream_end; } // open() has started it

int tunnel_start_stream_ex(Bambu_Tunnel t, int) { return handle(t)->storage ? Bambu_success : -1; } // file browser only

int tunnel_stream_count(Bambu_Tunnel) { return 1; }

int tunnel_stream_info(Bambu_Tunnel t, int index, Bambu_StreamInfo *info)
{
    if (index != 0 || !info) return -1;
    TunnelHandle *h = handle(t);
    h264::Bytes sps, pps;
    h->tunnel.parameter_sets(sps, pps);
    h->format.clear();
    const bool jpeg = h->tunnel.jpeg();
    if (!jpeg) {
        for (const h264::Bytes *nal : {&sps, &pps}) {
            h->format.insert(h->format.end(), {0, 0, 0, 1});
            h->format.insert(h->format.end(), nal->begin(), nal->end());
        }
    }
    *info                         = Bambu_StreamInfo();
    info->type                    = VIDE;
    info->sub_type                = jpeg ? MJPG : AVC1;
    info->format.video.frame_rate = h->tunnel.frame_rate();
    h->tunnel.video_size(info->format.video.width, info->format.video.height);
    info->format_type             = jpeg ? video_jpeg : video_avc_byte_stream;
    info->format_size             = int(h->format.size());
    info->format_buffer           = h->format.data();
    return Bambu_success;
}

int tunnel_read_sample(Bambu_Tunnel t, Bambu_Sample *sample)
{
    TunnelHandle *h = handle(t);
    if (h->storage) {
        if (!h->storage->receive(h->answer)) return Bambu_would_block;
        *sample        = Bambu_Sample();
        sample->size   = int(h->answer.size());
        sample->buffer = reinterpret_cast<unsigned char const *>(h->answer.data());
        return Bambu_success;
    }
    const int r = h->tunnel.read(h->sample, 0);
    if (r != CameraTunnel::Ok) return r;
    if (!h->have_time) {
        h->first_time = h->sample.rtp_time;
        h->have_time  = true;
    }
    sample->itrack      = 0;
    sample->size        = int(h->sample.data.size());
    sample->flags       = h->sample.key ? f_sync : 0;
    sample->buffer      = h->sample.data.data();
    sample->decode_time = (unsigned long long) uint32_t(h->sample.rtp_time - h->first_time) * 1000 / 9; // 90 kHz -> 100 ns
    return Bambu_success;
}

int tunnel_send_message(Bambu_Tunnel t, int, char const *data, int size)
{
    return handle(t)->storage && data && size > 0 ? handle(t)->storage->send(std::string(data, size)) : -1;
}

void tunnel_close(Bambu_Tunnel t)
{
    if (!t) return;
    if (handle(t)->storage) handle(t)->storage->close();
    handle(t)->tunnel.close();
}

void tunnel_destroy(Bambu_Tunnel t) { delete handle(t); }

void tunnel_set_logger(Bambu_Tunnel, Logger, void *) {} // logs through boost::log instead

void tunnel_free_log_msg(tchar const *) {}

void tunnel_deinit() {}

} // namespace

void *camera_tunnel_function(const char *name)
{
    // Assigning through BambuLib makes the compiler check every signature.
    static const std::map<std::string, void *> functions = [] {
        std::map<std::string, void *> m;
        BambuLib lib{};
#define TUNNEL_FUNCTION(api, impl) lib.api = impl; m[#api] = reinterpret_cast<void *>(lib.api)
        TUNNEL_FUNCTION(Bambu_Create, tunnel_create);
        TUNNEL_FUNCTION(Bambu_Open, tunnel_open);
        TUNNEL_FUNCTION(Bambu_StartStream, tunnel_start_stream);
        TUNNEL_FUNCTION(Bambu_StartStreamEx, tunnel_start_stream_ex);
        TUNNEL_FUNCTION(Bambu_GetStreamCount, tunnel_stream_count);
        TUNNEL_FUNCTION(Bambu_GetStreamInfo, tunnel_stream_info);
        TUNNEL_FUNCTION(Bambu_ReadSample, tunnel_read_sample);
        TUNNEL_FUNCTION(Bambu_SendMessage, tunnel_send_message);
        TUNNEL_FUNCTION(Bambu_Close, tunnel_close);
        TUNNEL_FUNCTION(Bambu_Destroy, tunnel_destroy);
        TUNNEL_FUNCTION(Bambu_SetLogger, tunnel_set_logger);
        TUNNEL_FUNCTION(Bambu_FreeLogMsg, tunnel_free_log_msg);
        TUNNEL_FUNCTION(Bambu_Deinit, tunnel_deinit);
#undef TUNNEL_FUNCTION
        return m;
    }();
    const auto it = functions.find(name);
    return it == functions.end() ? nullptr : it->second;
}

}} // namespace Slic3r::Waschbaer
