#include "LanAgent.hpp"
#include "MqttCodec.hpp"
#include "SsdpParser.hpp"

#include <boost/algorithm/string/case_conv.hpp>

#include <array>
#include <atomic>
#include <cctype>
#include <future>
#include <chrono>
#include <cstdio>
#include <deque>
#include <fstream>
#include <random>
#include <sstream>

#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/cstdio.hpp>
#include <boost/nowide/fstream.hpp>

#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/sha.h>
#include <openssl/x509.h>

namespace asio = boost::asio;
namespace ssl  = boost::asio::ssl;
using tcp      = boost::asio::ip::tcp;
using udp      = boost::asio::ip::udp;
using json     = nlohmann::json;

namespace Slic3r { namespace Waschbaer {

namespace {

constexpr unsigned short MQTT_PORT      = 8883;
constexpr unsigned short FTPS_PORT      = 990;
constexpr unsigned short SSDP_PORT      = 2021;
constexpr unsigned short SSDP_MCAST_PORT = 1990;
constexpr uint16_t       KEEPALIVE_S    = 60;
constexpr int            CONNECT_TIMEOUT_S = 10; // TLS handshake and login
constexpr int            TCP_TIMEOUT_S     = 5;  // per attempt; a printer on the local network answers within milliseconds
constexpr int            TCP_RETRIES       = 3;
constexpr int            TCP_RETRY_WAIT_S  = 2;
// Long enough for all attempts above.
constexpr int            CONNECT_TOTAL_S   = (TCP_RETRIES + 1) * TCP_TIMEOUT_S + TCP_RETRIES * TCP_RETRY_WAIT_S + CONNECT_TIMEOUT_S;
constexpr int            PING_INTERVAL_S   = 30;
constexpr int            IDLE_TIMEOUT_S    = 90;
// Printers accept "file:///sdcard/<name>" for files on the storage that we just uploaded via FTPS.
// TODO(waschbaer): verify on X1C, P1S, A1, H2D hardware; some firmware also accepts "ftp://<name>".
constexpr const char    *SDCARD_URL_PREFIX = "file:///sdcard/";

std::string b64(const unsigned char *data, size_t len)
{
    std::string out(4 * ((len + 2) / 3) + 1, '\0');
    int n = EVP_EncodeBlock(reinterpret_cast<unsigned char *>(&out[0]), data, int(len));
    out.resize(n > 0 ? size_t(n) : 0);
    return out;
}

// base64(sha256(SubjectPublicKeyInfo DER)), the same format curl uses for CURLOPT_PINNEDPUBLICKEY.
std::string spki_pin(X509 *cert)
{
    if (!cert) return {};
    X509_PUBKEY *pub = X509_get_X509_PUBKEY(cert);
    if (!pub) return {};
    unsigned char *der = nullptr;
    int len = i2d_X509_PUBKEY(pub, &der);
    if (len <= 0 || !der) return {};
    unsigned char hash[SHA256_DIGEST_LENGTH];
    SHA256(der, size_t(len), hash);
    OPENSSL_free(der);
    return b64(hash, sizeof(hash));
}

std::string random_client_id()
{
    std::random_device rd;
    std::mt19937_64 gen(rd());
    std::ostringstream ss;
    ss << "waschbaer-" << std::hex << gen();
    return ss.str();
}

std::string report_topic(const std::string &dev_id)  { return "device/" + dev_id + "/report"; }
std::string request_topic(const std::string &dev_id) { return "device/" + dev_id + "/request"; }

// A JSON array string from PrintJob, e.g. "[0,1,-1]". Invalid or empty -> null.
json parse_json_or_null(const std::string &s)
{
    if (s.empty()) return nullptr;
    try { return json::parse(s); } catch (...) { return nullptr; }
}

} // namespace

std::string peer_key_pin(ssl_st *connection)
{
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
    X509 *cert = SSL_get1_peer_certificate(connection);
#else
    X509 *cert = SSL_get_peer_certificate(connection);
#endif
    const std::string pin = spki_pin(cert);
    if (cert) X509_free(cert);
    return pin;
}

// ---------------------------------------------------------------------------
// PinStore
// ---------------------------------------------------------------------------

PinStore &PinStore::shared()
{
    static PinStore store;
    return store;
}

void PinStore::set_file(const std::string &path)
{
    std::lock_guard<std::mutex> l(m_mutex);
    m_path   = path;
    m_loaded = false;
}

void PinStore::load_locked()
{
    if (m_loaded) return;
    m_loaded = true;
    m_pins.clear();
    if (m_path.empty()) return;
    try {
        boost::nowide::ifstream f(m_path);
        if (!f.is_open()) return;
        json j = json::parse(f);
        for (auto &[dev, services] : j.items())
            for (auto &[svc, pin] : services.items())
                if (pin.is_string()) m_pins[dev][svc] = pin.get<std::string>();
    } catch (...) {
        BOOST_LOG_TRIVIAL(warning) << "Waschbaer LAN: could not read printer pin file";
    }
}

void PinStore::save_locked()
{
    if (m_path.empty()) return;
    json j = json::object();
    for (auto &[dev, services] : m_pins)
        for (auto &[svc, pin] : services)
            j[dev][svc] = pin;
    const std::string tmp = m_path + ".tmp";
    {
        boost::nowide::ofstream f(tmp, std::ios::trunc);
        if (!f.is_open()) return;
        f << j.dump(2);
    }
    boost::system::error_code ec;
    boost::filesystem::rename(tmp, m_path, ec);
}

PinStore::Result PinStore::check_and_remember(const std::string &dev_id, const std::string &service, const std::string &pin)
{
    std::lock_guard<std::mutex> l(m_mutex);
    load_locked();
    auto &known = m_pins[dev_id][service];
    if (known.empty()) {
        known = pin;
        save_locked();
        return Result::FirstUse;
    }
    return known == pin ? Result::Match : Result::Mismatch;
}

bool PinStore::trusts(const std::string &dev_id, const std::string &service, const std::string &pin)
{
    if (dev_id.empty() || pin.empty()) return false;
    std::lock_guard<std::mutex> l(m_mutex);
    load_locked();
    bool known = false;
    auto d = m_pins.find(dev_id);
    if (d != m_pins.end()) {
        for (auto &[svc, p] : d->second) {
            if (p == pin) return true;
            if (!p.empty()) known = true;
        }
    }
    if (known) return false;
    m_pins[dev_id][service] = pin;
    save_locked();
    return true;
}

std::string PinStore::get(const std::string &dev_id, const std::string &service)
{
    std::lock_guard<std::mutex> l(m_mutex);
    load_locked();
    auto d = m_pins.find(dev_id);
    if (d == m_pins.end()) return {};
    auto s = d->second.find(service);
    return s == d->second.end() ? std::string() : s->second;
}

void PinStore::forget(const std::string &dev_id)
{
    std::lock_guard<std::mutex> l(m_mutex);
    load_locked();
    if (m_pins.erase(dev_id)) save_locked();
}

// ---------------------------------------------------------------------------
// MqttSession: one TLS MQTT connection to one printer. Lives on the agent's
// io_context thread; all members are touched only from that thread.
// ---------------------------------------------------------------------------

class MqttSession : public std::enable_shared_from_this<MqttSession> {
public:
    // status: BBL::ConnectStatus, msg: CONNACK code or a short reason.
    using StateFn  = std::function<void(int status, const std::string &msg)>;
    using ReportFn = std::function<void(const std::string &payload)>;
    using PinFn    = std::function<bool(const std::string &pin)>;

    MqttSession(asio::io_context &io, ssl::context &ctx, std::string dev_id, std::string ip, std::string user, std::string pass,
                PinFn pin_fn, StateFn state_fn, ReportFn report_fn)
        : m_io(io), m_stream(io, ctx), m_timer(io), m_ping_timer(io),
          m_dev_id(std::move(dev_id)), m_ip(std::move(ip)), m_user(std::move(user)), m_pass(std::move(pass)),
          m_pin_fn(std::move(pin_fn)), m_state_fn(std::move(state_fn)), m_report_fn(std::move(report_fn))
    {}

    const std::string &dev_id() const { return m_dev_id; }
    bool connected() const { return m_connected; }

    void start()
    {
        auto self = shared_from_this();
        boost::system::error_code ec;
        auto addr = asio::ip::make_address(m_ip, ec);
        if (ec) { fail("invalid_ip"); return; }
        // No answer at all: give up this attempt, the connect handler below decides about the next one.
        m_tcp_timed_out = false;
        m_timer.expires_after(std::chrono::seconds(TCP_TIMEOUT_S));
        m_timer.async_wait([this, self](const boost::system::error_code &wec) {
            if (wec || m_closed || m_tcp_done) return;
            m_tcp_timed_out = true;
            boost::system::error_code ignored;
            m_stream.lowest_layer().close(ignored);
        });
        m_stream.lowest_layer().async_connect(tcp::endpoint(addr, MQTT_PORT), [this, self](boost::system::error_code ec) {
            if (m_closed) return;
            if (m_tcp_timed_out) ec = asio::error::timed_out; // the timer closed the socket, whatever connect says
            if (ec) {
                m_timer.cancel();
                BOOST_LOG_TRIVIAL(warning) << "Waschbaer LAN: TCP connect to port " << MQTT_PORT << " failed: " << ec.value() << " " << ec.message();
                // Worth another try: a printer can miss the first packets, and on the first
                // start after an update macOS refreshes its record of the app and blocks the
                // first connection ("Local Network" privacy, host_unreachable).
                const bool retry = ec == asio::error::host_unreachable || ec == asio::error::timed_out || ec == asio::error::connection_refused;
                if (retry && m_tcp_retries < TCP_RETRIES) {
                    ++m_tcp_retries;
                    boost::system::error_code ignored;
                    m_stream.lowest_layer().close(ignored);
                    m_ping_timer.expires_after(std::chrono::seconds(TCP_RETRY_WAIT_S));
                    m_ping_timer.async_wait([this, self](const boost::system::error_code &wec) {
                        if (wec || m_closed) return;
                        BOOST_LOG_TRIVIAL(info) << "Waschbaer LAN: retrying connect (" << m_tcp_retries << "/" << TCP_RETRIES << ")";
                        start();
                    });
                    return;
                }
#ifdef __APPLE__
                if (ec == asio::error::host_unreachable) {
                    fail("tcp_connect: " + ec.message() + ". Check System Settings > Privacy & Security > Local Network");
                    return;
                }
#endif
                fail(ec == asio::error::timed_out ? std::string("timeout") : "tcp_connect: " + ec.message());
                return;
            }
            m_tcp_done = true;
            arm_timeout(CONNECT_TIMEOUT_S, "timeout");
            m_stream.async_handshake(ssl::stream_base::client, [this, self](const boost::system::error_code &ec) {
                if (m_closed) return;
                if (ec) {
                    BOOST_LOG_TRIVIAL(warning) << "Waschbaer LAN: TLS handshake failed: " << ec.message();
                    fail("tls_handshake: " + ec.message());
                    return;
                }
                if (!check_pin()) { fail("cert_changed"); return; }
                write(mqtt::encode_connect(random_client_id(), m_user, m_pass, KEEPALIVE_S));
                read_loop();
            });
        });
    }

    void publish(const std::string &topic, const std::string &payload) { write(mqtt::encode_publish(topic, payload)); }

    // Graceful close; reports nothing further.
    void close()
    {
        if (m_closed) return;
        if (m_connected) {
            // Best effort DISCONNECT, then tear down.
            auto bytes = std::make_shared<mqtt::Bytes>(mqtt::encode_disconnect());
            auto self  = shared_from_this();
            asio::async_write(m_stream, asio::buffer(*bytes), [this, self, bytes](const boost::system::error_code &, size_t) { shutdown(); });
            m_closed = true;
            return;
        }
        m_closed = true;
        shutdown();
    }

private:
    bool check_pin()
    {
        const std::string pin = peer_key_pin(m_stream.native_handle());
        if (pin.empty()) return false;
        return m_pin_fn(pin);
    }

    void arm_timeout(int seconds, const char *reason)
    {
        auto self = shared_from_this();
        m_timer.expires_after(std::chrono::seconds(seconds));
        m_timer.async_wait([this, self, reason](const boost::system::error_code &ec) {
            if (ec || m_closed) return; // cancelled
            if (m_connected) lost(); else fail(reason);
        });
    }

    void schedule_ping()
    {
        auto self = shared_from_this();
        m_ping_timer.expires_after(std::chrono::seconds(PING_INTERVAL_S));
        m_ping_timer.async_wait([this, self](const boost::system::error_code &ec) {
            if (ec || m_closed) return;
            write(mqtt::encode_pingreq());
            schedule_ping();
        });
    }

    void read_loop()
    {
        auto self = shared_from_this();
        m_stream.async_read_some(asio::buffer(m_read_buf), [this, self](const boost::system::error_code &ec, size_t n) {
            if (m_closed) return;
            if (ec) { if (m_connected) lost(); else fail("read"); return; }
            m_decoder.feed(m_read_buf.data(), n);
            while (auto pkt = m_decoder.next())
                handle(*pkt);
            if (m_decoder.error()) { if (m_connected) lost(); else fail("protocol"); return; }
            if (m_closed) return;
            if (m_connected) arm_timeout(IDLE_TIMEOUT_S, "idle");
            read_loop();
        });
    }

    void handle(const mqtt::Packet &pkt)
    {
        switch (pkt.type) {
        case mqtt::CONNACK: {
            auto rc = mqtt::parse_connack(pkt);
            if (!rc) { fail("protocol"); return; }
            if (*rc != 0) { fail(std::to_string(*rc)); return; } // "5" = wrong access code, handled by the GUI
            m_connected = true;
            write(mqtt::encode_subscribe(1, report_topic(m_dev_id), 0));
            arm_timeout(IDLE_TIMEOUT_S, "idle");
            schedule_ping();
            m_state_fn(BBL::ConnectStatusOk, "0");
            break;
        }
        case mqtt::PUBLISH: {
            auto pub = mqtt::parse_publish(pkt);
            if (!pub) return;
            if (pub->qos == 1) write(mqtt::encode_puback(pub->packet_id));
            if (pub->topic == report_topic(m_dev_id)) m_report_fn(pub->payload);
            break;
        }
        default: break; // SUBACK, PINGRESP, PUBACK
        }
    }

    void write(mqtt::Bytes bytes)
    {
        if (m_closed) return;
        m_write_queue.push_back(std::move(bytes));
        if (m_write_queue.size() == 1) do_write();
    }

    void do_write()
    {
        auto self = shared_from_this();
        asio::async_write(m_stream, asio::buffer(m_write_queue.front()), [this, self](const boost::system::error_code &ec, size_t) {
            if (m_closed) return;
            if (ec) { if (m_connected) lost(); else fail("write"); return; }
            m_write_queue.pop_front();
            if (!m_write_queue.empty()) do_write();
        });
    }

    void fail(const std::string &reason)
    {
        if (m_closed) return;
        BOOST_LOG_TRIVIAL(warning) << "Waschbaer LAN: MQTT connect failed, reason=" << reason;
        m_closed = true;
        shutdown();
        m_state_fn(BBL::ConnectStatusFailed, reason);
    }

    void lost()
    {
        if (m_closed) return;
        BOOST_LOG_TRIVIAL(warning) << "Waschbaer LAN: MQTT connection lost";
        m_closed    = true;
        m_connected = false;
        shutdown();
        m_state_fn(BBL::ConnectStatusLost, "");
    }

    void shutdown()
    {
        m_connected = false;
        boost::system::error_code ec;
        m_timer.cancel();
        m_ping_timer.cancel();
        m_stream.lowest_layer().shutdown(tcp::socket::shutdown_both, ec);
        m_stream.lowest_layer().close(ec);
    }

    asio::io_context                &m_io;
    ssl::stream<tcp::socket>         m_stream;
    asio::steady_timer               m_timer;
    asio::steady_timer               m_ping_timer;
    int                              m_tcp_retries   = 0;
    bool                             m_tcp_timed_out = false;
    bool                             m_tcp_done      = false;
    std::string                      m_dev_id, m_ip, m_user, m_pass;
    PinFn                            m_pin_fn;
    StateFn                          m_state_fn;
    ReportFn                         m_report_fn;
    std::array<uint8_t, 16384>       m_read_buf{};
    mqtt::Decoder                    m_decoder;
    std::deque<mqtt::Bytes>          m_write_queue;
    bool                             m_connected = false;
    bool                             m_closed    = false;
};

// ---------------------------------------------------------------------------
// LanAgent
// ---------------------------------------------------------------------------

struct LanAgent::Impl {
    asio::io_context                                        io;
    asio::executor_work_guard<asio::io_context::executor_type> work{asio::make_work_guard(io)};
    ssl::context                                            ssl_ctx{ssl::context::tls_client};
    std::thread                                             thread;

    PinStore &pins = PinStore::shared();

    std::mutex                  cb_mutex;
    BBL::OnMsgArrivedFn         on_ssdp;
    BBL::OnLocalConnectedFn     on_local_connect;
    BBL::OnMessageFn            on_local_message;

    // io thread only
    std::shared_ptr<MqttSession>  session;
    std::unique_ptr<udp::socket>  ssdp_socket;
    std::unique_ptr<udp::socket>  ssdp_mcast_socket;
    udp::endpoint                 ssdp_sender;
    std::array<char, 2048>        ssdp_buf{};
    std::array<char, 2048>        ssdp_mcast_buf{};

    // Connection state, readable from any thread.
    std::mutex              state_mutex;
    std::condition_variable state_cv;
    std::string             state_dev_id;
    int                     state = -1; // -1 = connecting/none, else BBL::ConnectStatus
    std::string             state_msg;

    // project_file acknowledgements from the printer's report stream.
    std::mutex              ack_mutex;
    std::condition_variable ack_cv;
    std::string             ack_sequence;
    std::string             ack_result;   // lower-cased; H2C answers "FAIL"
    std::string             ack_reason;
    std::string             ack_err_code;

    std::atomic<uint64_t>   sequence{20000};

    std::string next_sequence() { return std::to_string(sequence.fetch_add(1)); }

    void set_state(const std::string &dev_id, int s, const std::string &msg)
    {
        {
            std::lock_guard<std::mutex> l(state_mutex);
            state_dev_id = dev_id;
            state        = s;
            state_msg    = msg;
        }
        state_cv.notify_all();
    }

    void on_report(const std::string &dev_id, const std::string &payload)
    {
        // Watch for the printer's answer to our print command.
        if (payload.find("project_file") != std::string::npos) {
            try {
                json j = json::parse(payload);
                if (j.contains("print") && j["print"].value("command", "") == "project_file") {
                    std::lock_guard<std::mutex> l(ack_mutex);
                    ack_sequence = j["print"].value("sequence_id", "");
                    ack_result   = boost::algorithm::to_lower_copy(j["print"].value("result", std::string()));
                    ack_reason   = j["print"].value("reason", std::string());
                    ack_err_code = j["print"].contains("err_code") ? j["print"]["err_code"].dump() : std::string();
                    ack_cv.notify_all();
                }
            } catch (...) {}
        }
        BBL::OnMessageFn fn;
        { std::lock_guard<std::mutex> l(cb_mutex); fn = on_local_message; }
        if (fn) fn(dev_id, payload);
    }

    void ssdp_receive(udp::socket &sock, std::array<char, 2048> &buf)
    {
        sock.async_receive_from(asio::buffer(buf), ssdp_sender, [this, &sock, &buf](const boost::system::error_code &ec, size_t n) {
            if (ec == asio::error::operation_aborted) return;
            if (!ec) {
                if (auto j = ssdp_to_machine_json(std::string(buf.data(), n))) {
                    BBL::OnMsgArrivedFn fn;
                    { std::lock_guard<std::mutex> l(cb_mutex); fn = on_ssdp; }
                    if (fn) fn(*j);
                }
            }
            if (sock.is_open()) ssdp_receive(sock, buf);
        });
    }

    std::unique_ptr<udp::socket> open_udp(unsigned short port, bool multicast)
    {
        boost::system::error_code ec;
        auto sock = std::make_unique<udp::socket>(io);
        sock->open(udp::v4(), ec);
        if (ec) return nullptr;
        sock->set_option(asio::socket_base::reuse_address(true), ec);
        sock->set_option(asio::socket_base::broadcast(true), ec);
        sock->bind(udp::endpoint(asio::ip::address_v4::any(), port), ec);
        if (ec) {
            BOOST_LOG_TRIVIAL(warning) << "Waschbaer LAN: cannot bind SSDP port " << port << ": " << ec.message();
            return nullptr;
        }
        if (multicast)
            sock->set_option(asio::ip::multicast::join_group(asio::ip::make_address_v4("239.255.255.250")), ec);
        return sock;
    }
};

LanAgent::LanAgent(std::string /*log_dir*/) : p(std::make_unique<Impl>())
{
    // We verify printers by key pinning (PinStore), not by a CA: the printers use
    // vendor-issued certificates and we deliberately don't ship vendor material.
    p->ssl_ctx.set_verify_mode(ssl::verify_none);
    p->thread = std::thread([this] {
        try { p->io.run(); }
        catch (const std::exception &e) { BOOST_LOG_TRIVIAL(error) << "Waschbaer LAN: io thread stopped: " << e.what(); }
    });
}

LanAgent::~LanAgent()
{
    asio::post(p->io, [this] {
        if (p->session) { p->session->close(); p->session.reset(); }
        boost::system::error_code ec;
        if (p->ssdp_socket) p->ssdp_socket->close(ec);
        if (p->ssdp_mcast_socket) p->ssdp_mcast_socket->close(ec);
    });
    p->work.reset();
    // Give the DISCONNECT a moment, then stop hard.
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    while (!p->io.stopped() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    p->io.stop();
    if (p->thread.joinable()) p->thread.join();
}

void LanAgent::set_config_dir(const std::string &dir)
{
    p->pins.set_file((boost::filesystem::path(dir) / "waschbaer_printer_pins.json").string());
}

void LanAgent::set_on_ssdp_msg_fn(BBL::OnMsgArrivedFn fn)        { std::lock_guard<std::mutex> l(p->cb_mutex); p->on_ssdp = std::move(fn); }
void LanAgent::set_on_local_connect_fn(BBL::OnLocalConnectedFn fn){ std::lock_guard<std::mutex> l(p->cb_mutex); p->on_local_connect = std::move(fn); }
void LanAgent::set_on_local_message_fn(BBL::OnMessageFn fn)      { std::lock_guard<std::mutex> l(p->cb_mutex); p->on_local_message = std::move(fn); }

bool LanAgent::start_discovery(bool start, bool sending)
{
    std::promise<bool> done;
    auto result = done.get_future();
    asio::post(p->io, [this, start, sending, &done] {
        boost::system::error_code ec;
        if (!start) {
            if (p->ssdp_socket) { p->ssdp_socket->close(ec); p->ssdp_socket.reset(); }
            if (p->ssdp_mcast_socket) { p->ssdp_mcast_socket->close(ec); p->ssdp_mcast_socket.reset(); }
            done.set_value(true);
            return;
        }
        if (!p->ssdp_socket) {
            p->ssdp_socket = p->open_udp(SSDP_PORT, false);
            if (p->ssdp_socket) p->ssdp_receive(*p->ssdp_socket, p->ssdp_buf);
        }
        if (!p->ssdp_mcast_socket) {
            p->ssdp_mcast_socket = p->open_udp(SSDP_MCAST_PORT, true);
            if (p->ssdp_mcast_socket) p->ssdp_receive(*p->ssdp_mcast_socket, p->ssdp_mcast_buf);
        }
        if (sending && p->ssdp_socket) {
            auto req = std::make_shared<std::string>(ssdp_msearch_request());
            p->ssdp_socket->async_send_to(asio::buffer(*req), udp::endpoint(asio::ip::make_address_v4("239.255.255.250"), SSDP_MCAST_PORT),
                                          [req](const boost::system::error_code &, size_t) {});
            p->ssdp_socket->async_send_to(asio::buffer(*req), udp::endpoint(asio::ip::address_v4::broadcast(), SSDP_PORT),
                                          [req](const boost::system::error_code &, size_t) {});
        }
        done.set_value(p->ssdp_socket != nullptr || p->ssdp_mcast_socket != nullptr);
    });
    return result.get();
}

int LanAgent::connect_printer(const std::string &dev_id, const std::string &dev_ip, const std::string &username, const std::string &password, bool use_ssl)
{
    if (dev_id.empty() || dev_ip.empty())
        return BAMBU_NETWORK_ERR_INVALID_HANDLE;
    if (!use_ssl)
        BOOST_LOG_TRIVIAL(info) << "Waschbaer LAN: plain MQTT requested, using TLS anyway (all supported printers require it)";

    p->set_state(dev_id, -1, "");
    asio::post(p->io, [this, dev_id, dev_ip, username, password] {
        if (p->session) { p->session->close(); p->session.reset(); }
        auto pin_fn = [this, dev_id](const std::string &pin) {
            switch (p->pins.check_and_remember(dev_id, "mqtt", pin)) {
            case PinStore::Result::FirstUse:
                BOOST_LOG_TRIVIAL(info) << "Waschbaer LAN: remembered printer key on first connect";
                return true;
            case PinStore::Result::Match: return true;
            case PinStore::Result::Mismatch:
                BOOST_LOG_TRIVIAL(error) << "Waschbaer LAN: printer key changed since first connect, refusing";
                return false;
            }
            return false;
        };
        auto state_fn = [this, dev_id](int status, const std::string &msg) {
            p->set_state(dev_id, status, msg);
            BBL::OnLocalConnectedFn fn;
            { std::lock_guard<std::mutex> l(p->cb_mutex); fn = p->on_local_connect; }
            if (fn) fn(status, dev_id, msg);
        };
        auto report_fn = [this, dev_id](const std::string &payload) { p->on_report(dev_id, payload); };
        p->session = std::make_shared<MqttSession>(p->io, p->ssl_ctx, dev_id, dev_ip, username.empty() ? "bblp" : username, password,
                                                   pin_fn, state_fn, report_fn);
        p->session->start();
    });
    return BAMBU_NETWORK_SUCCESS;
}

int LanAgent::disconnect_printer()
{
    asio::post(p->io, [this] {
        if (p->session) { p->session->close(); p->session.reset(); }
    });
    p->set_state("", -1, "");
    return BAMBU_NETWORK_SUCCESS;
}

int LanAgent::send_message_to_printer(const std::string &dev_id, const std::string &json_str, int /*qos*/, int /*flag*/)
{
    {
        std::lock_guard<std::mutex> l(p->state_mutex);
        if (p->state_dev_id != dev_id || p->state != BBL::ConnectStatusOk)
            return BAMBU_NETWORK_ERR_SEND_MSG_FAILED;
    }
    asio::post(p->io, [this, dev_id, json_str] {
        if (p->session && p->session->dev_id() == dev_id && p->session->connected())
            p->session->publish(request_topic(dev_id), json_str);
    });
    return BAMBU_NETWORK_SUCCESS;
}

bool LanAgent::ensure_connected(const BBL::PrintParams &params, int timeout_s)
{
    {
        std::lock_guard<std::mutex> l(p->state_mutex);
        if (p->state_dev_id == params.dev_id && p->state == BBL::ConnectStatusOk)
            return true;
    }
    if (params.dev_ip.empty() || params.password.empty())
        return false;
    connect_printer(params.dev_id, params.dev_ip, params.username, params.password, true);
    std::unique_lock<std::mutex> l(p->state_mutex);
    p->state_cv.wait_for(l, std::chrono::seconds(timeout_s), [this, &params] {
        return p->state_dev_id == params.dev_id && p->state != -1;
    });
    return p->state_dev_id == params.dev_id && p->state == BBL::ConnectStatusOk;
}

std::string LanAgent::remote_file_name(const BBL::PrintParams &params)
{
    if (!params.ftp_file.empty())
        return params.ftp_file;
    std::string name = params.task_name.empty() ? params.project_name : params.task_name;
    if (name.empty())
        name = boost::filesystem::path(params.filename).stem().string();
    // Keep printer storage happy: no path separators or control characters.
    for (char &c : name)
        if (c == '/' || c == '\\' || c == ':' || c == ' ' || static_cast<unsigned char>(c) < 0x20) c = '_';
    if (name.empty()) name = "waschbaer_print";
    const std::string ext = ".3mf";
    if (name.size() < ext.size() || name.compare(name.size() - ext.size(), ext.size(), ext) != 0)
        name += ext;
    return name;
}

// X1/P1/A1 profiles set ftp_folder "sdcard/", but their FTPS root already is
// the SD card: uploading to "sdcard/<name>" created an extra folder and gave
// file:///sdcard/sdcard/<name>. Upload to the root and let the URL add sdcard/.
std::string LanAgent::ftp_upload_path(const BBL::PrintParams &params)
{
    std::string folder = params.ftp_folder;
    while (!folder.empty() && folder.front() == '/') folder.erase(folder.begin());
    if (folder == "sdcard" || folder == "sdcard/") folder.clear();
    else if (folder.rfind("sdcard/", 0) == 0) folder = folder.substr(7);
    if (!folder.empty() && folder.back() != '/') folder += '/';
    return folder + remote_file_name(params);
}

std::string LanAgent::print_file_url(const std::string &dev_id, const std::string &path)
{
    // Serial prefixes of the models that still use the SD-card URL scheme
    // (X1C, X1, X1E, P1P, P1S, A1 mini, A1). Everything else gets ftp:///.
    static const char *legacy[] = { "00M", "00W", "03W", "01S", "01P", "030", "039" };
    for (const char *pre : legacy)
        if (dev_id.rfind(pre, 0) == 0)
            return SDCARD_URL_PREFIX + path;
    return "ftp:///" + path;
}

std::string LanAgent::build_project_file_command(const BBL::PrintParams &params, const std::string &url, const std::string &sequence_id)
{
    const int plate = params.plate_index > 0 ? params.plate_index : 1;
    json cmd;
    cmd["sequence_id"]    = sequence_id;
    cmd["command"]        = "project_file";
    cmd["param"]          = "Metadata/plate_" + std::to_string(plate) + ".gcode";
    cmd["url"]            = url;
    cmd["md5"]            = params.ftp_file_md5;
    cmd["project_id"]     = "0";
    cmd["profile_id"]     = "0";
    cmd["task_id"]        = "0";
    cmd["subtask_id"]     = "0";
    cmd["subtask_name"]   = params.task_name;
    cmd["file"]           = "";
    cmd["timelapse"]      = params.task_record_timelapse;
    cmd["bed_type"]       = params.task_bed_type.empty() ? "auto" : params.task_bed_type;
    cmd["bed_levelling"]  = params.task_bed_leveling;
    cmd["bed_leveling"]   = params.task_bed_leveling;
    cmd["flow_cali"]      = params.task_flow_cali;
    cmd["vibration_cali"] = params.task_vibration_cali;
    cmd["layer_inspect"]  = params.task_layer_inspect;
    cmd["use_ams"]        = params.task_use_ams;
    cmd["auto_bed_leveling"] = params.auto_bed_leveling;
    cmd["auto_flow_cali"]    = params.auto_flow_cali;
    cmd["auto_offset_cali"]  = params.auto_offset_cali;
    // Newer firmware decides flow calibration from this integer, not flow_cali.
    cmd["extrude_cali_flag"] = params.auto_flow_cali;
    cmd["extrude_cali_manual_mode"] = params.extruder_cali_manual_mode;
    cmd["ams_mapping"]    = parse_json_or_null(params.ams_mapping);
    if (cmd["ams_mapping"].is_null()) cmd["ams_mapping"] = json::array();
    if (auto m2 = parse_json_or_null(params.ams_mapping2); !m2.is_null()) cmd["ams_mapping2"] = m2;
    if (auto nm = parse_json_or_null(params.nozzle_mapping); !nm.is_null()) cmd["nozzle_mapping"] = nm;
    cmd["cfg"]            = "0";
    cmd["ext_change_assist"] = params.task_ext_change_assist;
    json root;
    root["print"] = cmd;
    return root.dump();
}

namespace {

struct UploadCtx {
    FILE                 *file = nullptr;
    BBL::OnUpdateStatusFn update_fn;
    BBL::WasCancelledFn   cancel_fn;
    int                   last_percent = -1;
};

size_t read_cb(char *buffer, size_t size, size_t nitems, void *userp)
{
    auto *ctx = static_cast<UploadCtx *>(userp);
    return std::fread(buffer, size, nitems, ctx->file);
}

int progress_cb(void *userp, curl_off_t, curl_off_t, curl_off_t ultotal, curl_off_t ulnow)
{
    auto *ctx = static_cast<UploadCtx *>(userp);
    if (ctx->cancel_fn && ctx->cancel_fn())
        return 1; // abort
    if (ultotal > 0 && ctx->update_fn) {
        int percent = int(ulnow * 100 / ultotal);
        if (percent != ctx->last_percent) {
            ctx->last_percent = percent;
            ctx->update_fn(BBL::PrintingStageUpload, percent, std::to_string(percent) + "%");
        }
    }
    return 0;
}

} // namespace

std::string curl_peer_key_pin(void *handle)
{
    CURL *curl = static_cast<CURL *>(handle);
    struct curl_certinfo *ci = nullptr;
    if (curl_easy_getinfo(curl, CURLINFO_CERTINFO, &ci) != CURLE_OK || !ci || ci->num_of_certs < 1)
        return {};
    for (curl_slist *s = ci->certinfo[0]; s; s = s->next) {
        const std::string entry = s->data;
        if (entry.rfind("Cert:", 0) != 0) continue;
        const std::string pem = entry.substr(5);
        BIO *bio = BIO_new_mem_buf(pem.data(), int(pem.size()));
        X509 *cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
        BIO_free(bio);
        std::string pin = spki_pin(cert);
        if (cert) X509_free(cert);
        return pin;
    }
    return {};
}

// "verify_job" (InputIpAddressDialog / SendJob check mode) only checks IP and
// access code: log in over implicit FTPS and list the root, no file involved.
int LanAgent::verify_ftps(const BBL::PrintParams &params)
{
    if (params.dev_ip.empty() || params.password.empty())
        return BAMBU_NETWORK_ERR_FTP_UPLOAD_FAILED;
    CURL *curl = curl_easy_init();
    if (!curl) return BAMBU_NETWORK_ERR_FTP_UPLOAD_FAILED;

    const std::string url  = "ftps://" + params.dev_ip + ":" + std::to_string(FTPS_PORT) + "/";
    const std::string user = params.username.empty() ? "bblp" : params.username;
    const std::string known_pin = params.dev_id.empty() ? std::string() : p->pins.get(params.dev_id, "ftp");
    const std::string pinned    = known_pin.empty() ? std::string() : "sha256//" + known_pin;
    std::string listing;

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERNAME, user.c_str());
    curl_easy_setopt(curl, CURLOPT_PASSWORD, params.password.c_str());
    curl_easy_setopt(curl, CURLOPT_DIRLISTONLY, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, +[](char *ptr, size_t sz, size_t n, void *ud) -> size_t {
        auto *out = static_cast<std::string *>(ud);
        if (out->size() < 64 * 1024) out->append(ptr, sz * n);
        return sz * n;
    });
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &listing);
    curl_easy_setopt(curl, CURLOPT_USE_SSL, long(CURLUSESSL_ALL));
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    if (!pinned.empty())
        curl_easy_setopt(curl, CURLOPT_PINNEDPUBLICKEY, pinned.c_str());
    curl_easy_setopt(curl, CURLOPT_CERTINFO, 1L);
    curl_easy_setopt(curl, CURLOPT_FTP_SKIP_PASV_IP, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    const CURLcode res = curl_easy_perform(curl);
    if (res == CURLE_OK && known_pin.empty() && !params.dev_id.empty()) {
        const std::string pin = curl_peer_key_pin(curl);
        if (!pin.empty()) p->pins.check_and_remember(params.dev_id, "ftp", pin);
    }
    long ftp_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &ftp_code);
    curl_easy_cleanup(curl);

    if (res == CURLE_OK) {
        BOOST_LOG_TRIVIAL(info) << "Waschbaer LAN: FTPS login to " << params.dev_ip << " OK";
        return BAMBU_NETWORK_SUCCESS;
    }
    BOOST_LOG_TRIVIAL(error) << "Waschbaer LAN: FTPS check of " << params.dev_ip << " failed: " << curl_easy_strerror(res) << " (ftp code " << ftp_code << ")";
    if (res == CURLE_LOGIN_DENIED || ftp_code == 530)
        BOOST_LOG_TRIVIAL(error) << "Waschbaer LAN: printer refused the access code";
    // The IP dialog shows "please double check IP and Access Code" for this code.
    return BAMBU_NETWORK_ERR_CONNECT_FAILED;
}

int LanAgent::upload_ftps(const BBL::PrintParams &params, const std::string &remote_path, BBL::OnUpdateStatusFn update_fn, BBL::WasCancelledFn cancel_fn)
{
    if (params.dev_ip.empty() || params.password.empty())
        return BAMBU_NETWORK_ERR_FTP_UPLOAD_FAILED;

    UploadCtx ctx;
    ctx.update_fn = update_fn;
    ctx.cancel_fn = cancel_fn;
    ctx.file      = boost::nowide::fopen(params.filename.c_str(), "rb");
    if (!ctx.file)
        return BAMBU_NETWORK_ERR_FILE_NOT_EXIST;
    std::fseek(ctx.file, 0, SEEK_END);
    const long size = std::ftell(ctx.file);
    std::fseek(ctx.file, 0, SEEK_SET);

    CURL *curl = curl_easy_init();
    if (!curl) { std::fclose(ctx.file); return BAMBU_NETWORK_ERR_FTP_UPLOAD_FAILED; }

    std::string escaped;
    for (unsigned char c : remote_path) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '/' || c == '~') escaped += char(c);
        else { char buf[4]; std::snprintf(buf, sizeof(buf), "%%%02X", c); escaped += buf; }
    }
    const std::string url = "ftps://" + params.dev_ip + ":" + std::to_string(FTPS_PORT) + "/" + escaped;
    const std::string user = params.username.empty() ? "bblp" : params.username;
    const std::string known_pin = p->pins.get(params.dev_id, "ftp");
    const std::string pinned = known_pin.empty() ? std::string() : "sha256//" + known_pin;

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERNAME, user.c_str());
    curl_easy_setopt(curl, CURLOPT_PASSWORD, params.password.c_str());
    curl_easy_setopt(curl, CURLOPT_UPLOAD, 1L);
    curl_easy_setopt(curl, CURLOPT_READFUNCTION, read_cb);
    curl_easy_setopt(curl, CURLOPT_READDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_INFILESIZE_LARGE, curl_off_t(size));
    curl_easy_setopt(curl, CURLOPT_USE_SSL, long(CURLUSESSL_ALL));
    // Printer certificates are vendor-issued; we pin the key instead of trusting a CA.
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    if (!pinned.empty())
        curl_easy_setopt(curl, CURLOPT_PINNEDPUBLICKEY, pinned.c_str());
    curl_easy_setopt(curl, CURLOPT_CERTINFO, 1L);
    curl_easy_setopt(curl, CURLOPT_FTP_SKIP_PASV_IP, 1L);
    curl_easy_setopt(curl, CURLOPT_FTP_CREATE_MISSING_DIRS, long(CURLFTP_CREATE_DIR));
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    const CURLcode res = curl_easy_perform(curl);
    if (res == CURLE_OK && known_pin.empty()) {
        const std::string pin = curl_peer_key_pin(curl);
        if (!pin.empty()) p->pins.check_and_remember(params.dev_id, "ftp", pin);
    }
    long ftp_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &ftp_code);
    curl_easy_cleanup(curl);
    std::fclose(ctx.file);

    if (res == CURLE_OK)
        return BAMBU_NETWORK_SUCCESS;
    BOOST_LOG_TRIVIAL(error) << "Waschbaer LAN: FTPS upload failed: " << curl_easy_strerror(res) << " (ftp code " << ftp_code << ")";
    if (res == CURLE_ABORTED_BY_CALLBACK) return BAMBU_NETWORK_ERR_CANCELED;
    if (res == CURLE_SSL_PINNEDPUBKEYNOTMATCH) BOOST_LOG_TRIVIAL(error) << "Waschbaer LAN: printer FTPS key changed since first upload, refusing";
    return BAMBU_NETWORK_ERR_FTP_UPLOAD_FAILED;
}

int LanAgent::send_project_file(const BBL::PrintParams &params, const std::string &url, BBL::OnUpdateStatusFn update_fn, BBL::WasCancelledFn cancel_fn)
{
    if (update_fn) update_fn(BBL::PrintingStageSending, 0, "");
    if (!ensure_connected(params, CONNECT_TOTAL_S)) {
        BOOST_LOG_TRIVIAL(error) << "Waschbaer LAN: not connected to printer, can't send print command";
        return BAMBU_NETWORK_ERR_PRINT_LP_PUBLISH_MSG_FAILED;
    }
    const std::string seq = p->next_sequence();
    {
        std::lock_guard<std::mutex> l(p->ack_mutex);
        p->ack_sequence.clear();
        p->ack_result.clear();
        p->ack_reason.clear();
        p->ack_err_code.clear();
    }
    if (send_message_to_printer(params.dev_id, build_project_file_command(params, url, seq), 0, 0) != 0)
        return BAMBU_NETWORK_ERR_PRINT_LP_PUBLISH_MSG_FAILED;

    if (update_fn) update_fn(BBL::PrintingStageWaitPrinter, 0, "");
    // The printer echoes the command with a result. Older firmware may not, so a
    // missing answer is not treated as failure.
    std::unique_lock<std::mutex> l(p->ack_mutex);
    for (int i = 0; i < 100; ++i) {
        if (p->ack_cv.wait_for(l, std::chrono::milliseconds(100), [this, &seq] { return p->ack_sequence == seq; }))
            break;
        if (cancel_fn && cancel_fn()) return BAMBU_NETWORK_ERR_CANCELED;
    }
    if (p->ack_sequence == seq)
        BOOST_LOG_TRIVIAL(info) << "Waschbaer LAN: printer answered project_file: result=" << p->ack_result
                                << " reason=" << p->ack_reason << " err_code=" << p->ack_err_code;
    else
        BOOST_LOG_TRIVIAL(warning) << "Waschbaer LAN: no answer to project_file within 10 s, assuming it was accepted";
    if (p->ack_sequence == seq && (p->ack_result == "fail" || p->ack_result == "failed")) {
        BOOST_LOG_TRIVIAL(error) << "Waschbaer LAN: printer rejected the print command (reason " << p->ack_reason
                                 << "; watch for an HMS code; without Developer Mode the printer refuses LAN prints)";
        return BAMBU_NETWORK_ERR_PRINT_LP_PUBLISH_MSG_FAILED;
    }
    if (update_fn) update_fn(BBL::PrintingStageFinished, 0, "");
    return BAMBU_NETWORK_SUCCESS;
}

int LanAgent::start_local_print(const BBL::PrintParams &params, BBL::OnUpdateStatusFn update_fn, BBL::WasCancelledFn cancel_fn)
{
    if (update_fn) update_fn(BBL::PrintingStageCreate, 0, "");
    const std::string remote = ftp_upload_path(params);
    if (update_fn) update_fn(BBL::PrintingStageUpload, 0, "0%");
    int ret = upload_ftps(params, remote, update_fn, cancel_fn);
    if (ret == BAMBU_NETWORK_ERR_CANCELED) return ret;
    if (ret != 0) return BAMBU_NETWORK_ERR_PRINT_LP_UPLOAD_FTP_FAILED;
    if (cancel_fn && cancel_fn()) return BAMBU_NETWORK_ERR_CANCELED;
    const std::string url = print_file_url(params.dev_id, remote);
    BOOST_LOG_TRIVIAL(info) << "Waschbaer LAN: uploaded " << remote << ", starting print from " << url;
    return send_project_file(params, url, update_fn, cancel_fn);
}

int LanAgent::start_send_gcode_to_sdcard(const BBL::PrintParams &params, BBL::OnUpdateStatusFn update_fn, BBL::WasCancelledFn cancel_fn, BBL::OnWaitFn)
{
    if (params.project_name == "verify_job")
        return verify_ftps(params);
    const std::string remote = ftp_upload_path(params);
    int ret = upload_ftps(params, remote, update_fn, cancel_fn);
    if (ret == BAMBU_NETWORK_ERR_CANCELED) return ret;
    if (ret != 0) return BAMBU_NETWORK_ERR_PRINT_SG_UPLOAD_FTP_FAILED;
    if (update_fn) update_fn(BBL::PrintingStageFinished, 0, "");
    return BAMBU_NETWORK_SUCCESS;
}

int LanAgent::start_sdcard_print(const BBL::PrintParams &params, BBL::OnUpdateStatusFn update_fn, BBL::WasCancelledFn cancel_fn)
{
    std::string path = params.dst_file.empty() ? remote_file_name(params) : params.dst_file;
    while (!path.empty() && path.front() == '/') path.erase(path.begin());
    // The path comes from the file browser and is relative to the FTPS root, so a
    // leading "sdcard/" is a real folder there.
    return send_project_file(params, print_file_url(params.dev_id, path), update_fn, cancel_fn);
}

}} // namespace Slic3r::Waschbaer
