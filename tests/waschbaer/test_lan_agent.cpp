// Waschbaer Slicer: tests for the open LAN agent.
//
// Unit part (always): MQTT codec, SSDP parsing, print command JSON.
// Integration part (WASCHBAER_ITEST=1): expects a TLS MQTT broker on
// 127.0.0.1:8883 and an implicit-FTPS server on 127.0.0.1:990, both accepting
// bblp / 12345678, plus a fake printer that answers project_file for SN123.
// See tests/waschbaer/README.md.
#include "slic3r/Utils/WaschbaerLan/LanAgent.hpp"
#include "slic3r/Utils/WaschbaerLan/MqttCodec.hpp"
#include "slic3r/Utils/WaschbaerLan/SsdpParser.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <mutex>
#include <thread>

#include <boost/asio.hpp>
#include <boost/filesystem.hpp>
#include <nlohmann/json.hpp>

std::string g_log_folder;
std::string g_log_start_time;

using namespace Slic3r::Waschbaer;
using nlohmann::json;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #cond "\n"; ++g_failures; } else { std::cout << "ok   " #cond "\n"; } } while (0)

static void test_codec()
{
    using namespace mqtt;
    // CONNECT round trip through our own decoder.
    Bytes c = encode_connect("cid", "bblp", "pw", 60);
    Decoder d;
    d.feed(c.data(), c.size());
    auto pkt = d.next();
    CHECK(pkt && pkt->type == CONNECT);
    CHECK(c[0] == 0x10);

    // PUBLISH with a payload > 127 bytes needs a 2-byte remaining length.
    std::string payload(300, 'x');
    Bytes pub = encode_publish("device/SN/request", payload);
    CHECK(pub[1] & 0x80);
    // Feed in two chunks to exercise partial reads.
    Decoder d2;
    d2.feed(pub.data(), 5);
    CHECK(!d2.next());
    d2.feed(pub.data() + 5, pub.size() - 5);
    auto p2 = d2.next();
    CHECK(p2.has_value());
    auto parsed = parse_publish(*p2);
    CHECK(parsed && parsed->topic == "device/SN/request" && parsed->payload == payload && parsed->qos == 0);

    // QoS 1 publish from the broker carries a packet id.
    Bytes q1 = {0x32, 0x09, 0x00, 0x03, 'a', '/', 'b', 0x12, 0x34, 'h', 'i'};
    Decoder d3;
    d3.feed(q1.data(), q1.size());
    auto p3 = parse_publish(*d3.next());
    CHECK(p3 && p3->qos == 1 && p3->packet_id == 0x1234 && p3->payload == "hi" && p3->topic == "a/b");

    // CONNACK refused with 5.
    Bytes ack = {0x20, 0x02, 0x00, 0x05};
    Decoder d4;
    d4.feed(ack.data(), ack.size());
    CHECK(parse_connack(*d4.next()).value_or(-1) == 5);

    // Malformed length (5 continuation bytes) -> error, no crash.
    Bytes bad = {0x30, 0xff, 0xff, 0xff, 0xff, 0xff};
    Decoder d5;
    d5.feed(bad.data(), bad.size());
    CHECK(!d5.next() && d5.error());
}

static const char *SAMPLE_NOTIFY =
    "NOTIFY * HTTP/1.1\r\n"
    "HOST: 239.255.255.250:1990\r\n"
    "Server: UPnP/1.0\r\n"
    "Location: 192.168.1.42\r\n"
    "NT: urn:bambulab-com:device:3dprinter:1\r\n"
    "USN: 01P00A123456789\r\n"
    "Cache-Control: max-age=1800\r\n"
    "DevModel.bambu.com: C12\r\n"
    "DevName.bambu.com: Werkstatt P1S\r\n"
    "DevSignal.bambu.com: -48\r\n"
    "DevConnect.bambu.com: lan\r\n"
    "DevBind.bambu.com: free\r\n"
    "Devseclink.bambu.com: secure\r\n"
    "\r\n";

static void test_ssdp()
{
    auto j = ssdp_to_machine_json(SAMPLE_NOTIFY);
    CHECK(j.has_value());
    if (j) {
        json p = json::parse(*j);
        CHECK(p["dev_id"] == "01P00A123456789");
        CHECK(p["dev_ip"] == "192.168.1.42");
        CHECK(p["dev_type"] == "C12");
        CHECK(p["dev_name"] == "Werkstatt P1S");
        CHECK(p["connect_type"] == "lan");
        CHECK(p["bind_state"] == "free");
        CHECK(p["dev_signal"] == "-48");
        CHECK(p["sec_link"] == "secure");
    }
    CHECK(!ssdp_to_machine_json("NOTIFY * HTTP/1.1\r\nNT: urn:schemas-upnp-org:device:MediaRenderer:1\r\nUSN: x\r\nLocation: 1.2.3.4\r\n\r\n"));
    CHECK(!ssdp_to_machine_json("garbage"));
    CHECK(!ssdp_to_machine_json("NOTIFY * HTTP/1.1\r\nNT: urn:bambulab-com:device:3dprinter:1\r\n\r\n"));
}

static void test_print_command()
{
    BBL::PrintParams p{};
    p.task_name = "Benchy/v2";
    p.plate_index = 3;
    p.ams_mapping = "[0,2,-1]";
    p.task_bed_leveling = true;
    p.task_record_timelapse = false;
    p.task_use_ams = true;
    p.task_bed_type = "textured_plate";
    CHECK(LanAgent::remote_file_name(p) == "Benchy_v2.3mf");
    json cmd = json::parse(LanAgent::build_project_file_command(p, "file:///sdcard/Benchy_v2.3mf", "42"));
    CHECK(cmd["print"]["command"] == "project_file");
    CHECK(cmd["print"]["param"] == "Metadata/plate_3.gcode");
    CHECK(cmd["print"]["url"] == "file:///sdcard/Benchy_v2.3mf");
    CHECK(cmd["print"]["sequence_id"] == "42");
    CHECK(LanAgent::print_file_url("01P00A123456789", "a.3mf") == "file:///sdcard/a.3mf");   // P1S
    CHECK(LanAgent::print_file_url("00M09A123456789", "a.3mf") == "file:///sdcard/a.3mf");   // X1C
    CHECK(LanAgent::print_file_url("31B00A123456129", "a.3mf") == "ftp:///a.3mf");           // H2C
    CHECK(LanAgent::print_file_url("", "a.3mf") == "ftp:///a.3mf");
    {
        BBL::PrintParams f{}; f.task_name = "a";
        f.ftp_folder = "sdcard/"; CHECK(LanAgent::ftp_upload_path(f) == "a.3mf");
        f.ftp_folder = "";        CHECK(LanAgent::ftp_upload_path(f) == "a.3mf");
        f.ftp_folder = "cache";   CHECK(LanAgent::ftp_upload_path(f) == "cache/a.3mf");
    }
    CHECK(cmd["print"]["ams_mapping"] == json::array({0, 2, -1}));
    CHECK(cmd["print"]["bed_levelling"] == true);
    CHECK(cmd["print"]["use_ams"] == true);
    CHECK(cmd["print"]["bed_type"] == "textured_plate");
    p.ams_mapping = "not json";
    json cmd2 = json::parse(LanAgent::build_project_file_command(p, "u", "1"));
    CHECK(cmd2["print"]["ams_mapping"] == json::array());
}

struct Events {
    std::mutex m;
    std::condition_variable cv;
    int status = -1;
    std::string msg;
    std::vector<std::string> reports;
    std::vector<std::string> ssdp;
};

static void integration(const std::string &cfg_dir)
{
    Events ev;
    LanAgent agent("");
    agent.set_config_dir(cfg_dir);
    agent.set_on_local_connect_fn([&](int status, std::string dev, std::string msg) {
        std::lock_guard<std::mutex> l(ev.m); ev.status = status; ev.msg = msg; ev.cv.notify_all();
    });
    agent.set_on_local_message_fn([&](std::string dev, std::string msg) {
        std::lock_guard<std::mutex> l(ev.m); ev.reports.push_back(msg); ev.cv.notify_all();
    });
    agent.set_on_ssdp_msg_fn([&](std::string j) {
        std::lock_guard<std::mutex> l(ev.m); ev.ssdp.push_back(j); ev.cv.notify_all();
    });

    auto wait_status = [&](int secs) {
        std::unique_lock<std::mutex> l(ev.m);
        ev.cv.wait_for(l, std::chrono::seconds(secs), [&] { return ev.status != -1; });
        int s = ev.status; ev.status = -1; return std::make_pair(s, ev.msg);
    };

    // Wrong access code -> failed with CONNACK code 5 (GUI shows "Incorrect password").
    agent.connect_printer("SN123", "127.0.0.1", "bblp", "wrong", true);
    auto r = wait_status(10);
    CHECK(r.first == BBL::ConnectStatusFailed);
    CHECK(r.second == "5" || r.second == "4");

    // Correct access code -> OK, key pinned.
    agent.connect_printer("SN123", "127.0.0.1", "bblp", "12345678", true);
    r = wait_status(10);
    CHECK(r.first == BBL::ConnectStatusOk);
    CHECK(boost::filesystem::exists(boost::filesystem::path(cfg_dir) / "waschbaer_printer_pins.json"));

    // Request a status push, fake printer answers on the report topic.
    CHECK(agent.send_message_to_printer("SN123", R"({"pushing":{"command":"pushall","sequence_id":"1"}})", 0, 0) == 0);
    {
        std::unique_lock<std::mutex> l(ev.m);
        ev.cv.wait_for(l, std::chrono::seconds(5), [&] { return !ev.reports.empty(); });
        CHECK(!ev.reports.empty() && ev.reports.front().find("push_status") != std::string::npos);
    }

    // Full LAN print: FTPS upload + project_file + printer ack.
    const std::string local = cfg_dir + "/job.3mf";
    { std::ofstream f(local, std::ios::binary); for (int i = 0; i < 200000; ++i) f << char(i & 0xff); }
    BBL::PrintParams p{};
    p.dev_id = "SN123"; p.dev_ip = "127.0.0.1"; p.username = "bblp"; p.password = "12345678";
    p.filename = local; p.task_name = "itest job"; p.plate_index = 1; p.ams_mapping = "[0]";
    int last_stage = -1, max_upload = -1;
    int ret = agent.start_local_print(p, [&](int stage, int code, std::string) {
        last_stage = stage; if (stage == BBL::PrintingStageUpload) max_upload = std::max(max_upload, code);
    }, [] { return false; });
    CHECK(ret == 0);
    CHECK(last_stage == BBL::PrintingStageFinished);
    CHECK(max_upload == 100);
    const char *ftproot_env = std::getenv("WASCHBAER_ITEST_FTPROOT");
    const boost::filesystem::path uploaded = boost::filesystem::path(ftproot_env ? ftproot_env : "/tmp/waschbaer_itest/ftproot") / "itest_job.3mf";
    CHECK(boost::filesystem::exists(uploaded));
    CHECK(boost::filesystem::exists(uploaded) && boost::filesystem::file_size(uploaded) == 200000);
    {
        std::ifstream pins(cfg_dir + "/waschbaer_printer_pins.json");
        json j = json::parse(pins);
        CHECK(j["SN123"].contains("mqtt") && j["SN123"].contains("ftp"));
        CHECK(j["SN123"]["mqtt"] == j["SN123"]["ftp"]); // same cert on both services in this setup
    }

    // Printer rejects the command with upper-case "FAIL" (H2C): must be an error.
    {
        BBL::PrintParams r2 = p;
        r2.task_name = "reject_me";
        CHECK(agent.start_local_print(r2, nullptr, [] { return false; }) == BAMBU_NETWORK_ERR_PRINT_LP_PUBLISH_MSG_FAILED);
    }

    // Second upload uses the pinned key and still works.
    ret = agent.start_send_gcode_to_sdcard(p, nullptr, nullptr, nullptr);
    CHECK(ret == 0);

    // "verify_job" (IP + access code dialog): FTPS login only, no file needed.
    {
        BBL::PrintParams v{};
        v.dev_ip = "127.0.0.1"; v.username = "bblp"; v.password = "12345678";
        v.project_name = "verify_job"; v.filename = "/nonexistent/verify.3mf";
        CHECK(agent.start_send_gcode_to_sdcard(v, nullptr, nullptr, nullptr) == 0);
        v.password = "wrong123";
        CHECK(agent.start_send_gcode_to_sdcard(v, nullptr, nullptr, nullptr) == BAMBU_NETWORK_ERR_CONNECT_FAILED);
    }

    // Cancel during upload.
    ret = agent.start_send_gcode_to_sdcard(p, nullptr, [] { return true; }, nullptr);
    CHECK(ret == BAMBU_NETWORK_ERR_CANCELED);

    // SSDP: a datagram to UDP 2021 reaches the callback as on_machine_alive JSON.
    CHECK(agent.start_discovery(true, false));
    {
        boost::asio::io_context io;
        boost::asio::ip::udp::socket s(io, boost::asio::ip::udp::v4());
        s.send_to(boost::asio::buffer(std::string(SAMPLE_NOTIFY)),
                  boost::asio::ip::udp::endpoint(boost::asio::ip::make_address("127.0.0.1"), 2021));
        std::unique_lock<std::mutex> l(ev.m);
        ev.cv.wait_for(l, std::chrono::seconds(3), [&] { return !ev.ssdp.empty(); });
        CHECK(!ev.ssdp.empty() && json::parse(ev.ssdp.front())["dev_id"] == "01P00A123456789");
    }
    agent.start_discovery(false, false);
    agent.disconnect_printer();
}

static void integration_pin_mismatch(const std::string &cfg_dir)
{
    // Run after the broker was restarted with a different key: must refuse.
    Events ev;
    LanAgent agent("");
    agent.set_config_dir(cfg_dir);
    agent.set_on_local_connect_fn([&](int status, std::string, std::string msg) {
        std::lock_guard<std::mutex> l(ev.m); ev.status = status; ev.msg = msg; ev.cv.notify_all();
    });
    agent.connect_printer("SN123", "127.0.0.1", "bblp", "12345678", true);
    std::unique_lock<std::mutex> l(ev.m);
    ev.cv.wait_for(l, std::chrono::seconds(10), [&] { return ev.status != -1; });
    CHECK(ev.status == BBL::ConnectStatusFailed);
    CHECK(ev.msg == "cert_changed");
}

int main(int argc, char **argv)
{
    test_codec();
    test_ssdp();
    test_print_command();
    const char *itest = std::getenv("WASCHBAER_ITEST");
    if (itest && std::string(itest) == "1") {
        const std::string dir = argc > 1 ? argv[1] : "/tmp/waschbaer_itest";
        boost::filesystem::create_directories(dir);
        integration(dir);
    } else if (itest && std::string(itest) == "mismatch") {
        integration_pin_mismatch(argc > 1 ? argv[1] : "/tmp/waschbaer_itest");
    }
    std::cout << (g_failures ? "FAILED: " : "PASSED") << (g_failures ? std::to_string(g_failures) : "") << "\n";
    return g_failures ? 1 : 0;
}
