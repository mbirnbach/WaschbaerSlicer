// Waschbaer Slicer: open replacement for the LAN half of Bambu's closed
// networking plugin. Talks to printers directly on the local network:
//   - discovery: SSDP broadcasts on UDP 2021
//   - control/status: MQTT 3.1.1 over TLS on port 8883 (user "bblp", access code)
//   - file upload: implicit FTPS on port 990
// Nothing here talks to any server other than the printer.
//
// Printers on firmware with Bambu's authorization control must be in LAN-only
// mode with Developer Mode enabled, otherwise they reject print commands.
#pragma once

#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "../bambu_networking.hpp"

struct ssl_st; // OpenSSL's SSL

namespace Slic3r { namespace Waschbaer {

// Trust-on-first-use store for printer TLS keys, so a device on the network
// can't silently impersonate a printer after the first successful connect.
class PinStore {
public:
    enum class Result { Match, FirstUse, Mismatch };

    // The one store that the agent and the camera use, so that they can't
    // overwrite each other's entries in the file.
    static PinStore &shared();

    void        set_file(const std::string &path);
    // `service` is "mqtt", "ftp" or "camera"; `pin` is base64(sha256(SubjectPublicKeyInfo)).
    Result      check_and_remember(const std::string &dev_id, const std::string &service, const std::string &pin);
    // True if any service of this printer already uses this key. A printer without
    // any remembered key gets this one remembered for `service`.
    bool        trusts(const std::string &dev_id, const std::string &service, const std::string &pin);
    std::string get(const std::string &dev_id, const std::string &service);
    void        forget(const std::string &dev_id);

private:
    void load_locked();
    void save_locked();

    std::mutex  m_mutex;
    std::string m_path;
    bool        m_loaded = false;
    std::map<std::string, std::map<std::string, std::string>> m_pins;
};

// base64(sha256(SubjectPublicKeyInfo)) of the other side's certificate, empty if there is none.
std::string peer_key_pin(ssl_st *connection);
// The same for a finished curl transfer with CURLOPT_CERTINFO; `handle` is a CURL *.
std::string curl_peer_key_pin(void *handle);

class MqttSession;

class LanAgent {
public:
    explicit LanAgent(std::string log_dir);
    ~LanAgent();

    LanAgent(const LanAgent &) = delete;
    LanAgent &operator=(const LanAgent &) = delete;

    void set_config_dir(const std::string &dir);
    void set_on_ssdp_msg_fn(BBL::OnMsgArrivedFn fn);
    void set_on_local_connect_fn(BBL::OnLocalConnectedFn fn);
    void set_on_local_message_fn(BBL::OnMessageFn fn);

    bool start_discovery(bool start, bool sending);

    int connect_printer(const std::string &dev_id, const std::string &dev_ip, const std::string &username, const std::string &password, bool use_ssl);
    int disconnect_printer();
    int send_message_to_printer(const std::string &dev_id, const std::string &json_str, int qos, int flag);

    int start_local_print(const BBL::PrintParams &params, BBL::OnUpdateStatusFn update_fn, BBL::WasCancelledFn cancel_fn);
    int start_send_gcode_to_sdcard(const BBL::PrintParams &params, BBL::OnUpdateStatusFn update_fn, BBL::WasCancelledFn cancel_fn, BBL::OnWaitFn wait_fn);
    int start_sdcard_print(const BBL::PrintParams &params, BBL::OnUpdateStatusFn update_fn, BBL::WasCancelledFn cancel_fn);

    // Exposed for tests.
    static std::string build_project_file_command(const BBL::PrintParams &params, const std::string &url, const std::string &sequence_id);
    static std::string remote_file_name(const BBL::PrintParams &params);
    static std::string ftp_upload_path(const BBL::PrintParams &params);
    // URL for project_file: X1/P1/A1 want file:///sdcard/<path>, newer models
    // (H2C/H2S/H2D, P2S, ...) reject that with HMS 0500-4002 and want ftp:///<path>.
    static std::string print_file_url(const std::string &dev_id, const std::string &path);

private:
    struct Impl;
    std::unique_ptr<Impl> p;

    int  verify_ftps(const BBL::PrintParams &params);
    int  upload_ftps(const BBL::PrintParams &params, const std::string &remote_path, BBL::OnUpdateStatusFn update_fn, BBL::WasCancelledFn cancel_fn);
    bool ensure_connected(const BBL::PrintParams &params, int timeout_s);
    int  send_project_file(const BBL::PrintParams &params, const std::string &url, BBL::OnUpdateStatusFn update_fn, BBL::WasCancelledFn cancel_fn);
};

}} // namespace Slic3r::Waschbaer
