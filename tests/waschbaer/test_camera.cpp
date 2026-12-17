// Waschbaer Slicer: tests for the open camera tunnel.
//
// Always: H.264 depacketizer, SPS and JPEG size, URL parsing, key check. No network.
// With "<config dir> <url>": plays a real or fake printer stream for a few
// seconds through the C interface. The url has the form that MediaPlayCtrl
// builds; pass it as "-" to read it from stdin, so that the access code doesn't
// end up in the process list. See tests/waschbaer/README.md.
#include "slic3r/Utils/WaschbaerLan/CameraTunnel.hpp"
#include "slic3r/Utils/WaschbaerLan/LanAgent.hpp"

#define BAMBU_DYNAMIC
#include "slic3r/GUI/Printer/BambuTunnel.h"

#include <chrono>
#include <iostream>
#include <string>
#include <thread>

#include <boost/filesystem.hpp>

std::string g_log_folder;
std::string g_log_start_time;

using namespace Slic3r::Waschbaer;
using h264::AccessUnit;
using h264::Bytes;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #cond "\n"; ++g_failures; } else { std::cout << "ok   " #cond "\n"; } } while (0)

static const Bytes SPS = {0x67, 1, 2, 3}, PPS = {0x68, 9};

static Bytes rtp(uint16_t seq, uint32_t time, bool marker, const Bytes &payload)
{
    Bytes p = {0x80, uint8_t(96 | (marker ? 0x80 : 0)), uint8_t(seq >> 8), uint8_t(seq), uint8_t(time >> 24), uint8_t(time >> 16), uint8_t(time >> 8),
               uint8_t(time), 0, 0, 0, 1};
    p.insert(p.end(), payload.begin(), payload.end());
    return p;
}

static Bytes annexb(std::initializer_list<Bytes> nals)
{
    Bytes out;
    for (auto &n : nals) {
        out.insert(out.end(), {0, 0, 0, 1});
        out.insert(out.end(), n.begin(), n.end());
    }
    return out;
}

struct Rig {
    std::vector<AccessUnit> out;
    h264::Depacketizer      d{[this](AccessUnit &&au) { out.push_back(std::move(au)); }};
    void feed(const Bytes &p) { d.feed(p.data(), p.size()); }
};

static void test_depacketizer()
{
    const Bytes idr = {0x65, 1, 2, 3, 4, 5}, slice = {0x41, 7, 8};
    {
        Rig r;
        r.d.set_parameter_sets(SPS, PPS);
        r.feed(rtp(1, 100, true, slice)); // nothing to decode it with yet
        CHECK(r.out.empty());
        r.feed(rtp(2, 200, true, idr));
        CHECK(r.out.size() == 1 && r.out[0].key && r.out[0].data == annexb({SPS, PPS, idr}));
        r.feed(rtp(3, 300, true, slice));
        CHECK(r.out.size() == 2 && !r.out[1].key && r.out[1].data == annexb({slice}) && r.out[1].rtp_time == 300);
        Bytes s, p;
        CHECK(h264::leading_parameter_sets(r.out[0], s, p) && s == SPS && p == PPS);
        CHECK(!h264::leading_parameter_sets(r.out[1], s, p));
    }
    { // parameter sets in a STAP-A, then the key frame in three FU-A packets; sequence number wraps
        Rig r;
        r.feed(rtp(65534, 5, false, {0x78, 0, 4, 0x67, 1, 2, 3, 0, 2, 0x68, 9}));
        r.feed(rtp(65535, 5, false, {0x7c, 0x85, 1, 2}));
        r.feed(rtp(0, 5, false, {0x7c, 0x05, 3, 4}));
        r.feed(rtp(1, 5, true, {0x7c, 0x45, 5}));
        CHECK(r.out.size() == 1 && r.out[0].data == annexb({SPS, PPS, idr}) && r.d.lost_packets() == 0);
    }
    { // a lost packet: nothing is shown until the next key frame
        Rig r;
        r.d.set_parameter_sets(SPS, PPS);
        r.feed(rtp(1, 1, true, idr));
        r.feed(rtp(3, 3, true, slice));
        r.feed(rtp(4, 4, true, slice));
        CHECK(r.out.size() == 1 && r.d.lost_packets() == 1);
        r.feed(rtp(5, 5, true, idr));
        CHECK(r.out.size() == 2 && r.out[1].key);
    }
    { // no marker bit: the next time stamp ends the picture
        Rig r;
        r.d.set_parameter_sets(SPS, PPS);
        r.feed(rtp(1, 1, false, idr));
        r.feed(rtp(2, 2, false, slice));
        CHECK(r.out.size() == 1 && r.out[0].key);
    }
    { // header extension, CSRC and padding are skipped
        Rig r;
        r.d.set_parameter_sets(SPS, PPS);
        Bytes p = {0xb1, 0xe0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 9, 9, 9, 9, 0, 0, 0, 1, 8, 8, 8, 8};
        p.insert(p.end(), idr.begin(), idr.end());
        p.insert(p.end(), {0, 0, 3});
        r.feed(p);
        CHECK(r.out.size() == 1 && r.out[0].data == annexb({SPS, PPS, idr}));
    }
    { // garbage must not crash or produce pictures
        Rig r;
        r.d.set_parameter_sets(SPS, PPS);
        uint32_t x = 1;
        for (int i = 0; i < 200000; ++i) {
            Bytes p;
            x = x * 1103515245 + 12345;
            for (int n = (x >> 16) % 40; n > 0; --n) { x = x * 1103515245 + 12345; p.push_back(uint8_t(x >> 16)); }
            if (!p.empty() && i % 2) p[0] = 0x80 | (p[0] & 0x3f);
            r.feed(p);
            Bytes copy = p;
            int   w, h;
            if (!copy.empty()) { copy[0] = 0x67; h264::parse_sps_size(copy, w, h); }
        }
        CHECK(true);
        r.feed(rtp(1, 1, false, {0x78, 0xff, 0xff, 0x65}));
        r.feed(rtp(2, 1, true, {0x65, 1}));
        CHECK(r.out.empty() || !r.out.back().data.empty());
    }
}

static void test_sps()
{
    int w = 0, h = 0;
    // x264 baseline 352x288, and 1920x1080 high profile with cropping.
    CHECK(h264::parse_sps_size({0x67, 0x42, 0xc0, 0x0d, 0xda, 0x05, 0x82, 0x59}, w, h) && w == 352 && h == 288);
    Bytes sps, pps;
    CHECK(h264::decode_sprop("Z2QAKKzZQHgCJ+XARAAAAwAEAAADAPA8YMZY,aOvjyyLA", sps, pps));
    CHECK(h264::parse_sps_size(sps, w, h) && w == 1920 && h == 1080);
    CHECK(!h264::parse_sps_size({0x67, 0x64}, w, h));
    CHECK(!h264::decode_sprop("", sps, pps) && !h264::decode_sprop("!!,??", sps, pps));
}

static void test_url()
{
    CameraUrl u;
    CHECK(CameraTunnel::parse_url("bambu:///rtsps___bblp:12%2034@10.0.0.2/streaming/live/1?proto=rtsps&device=SN123&net_ver=1", u) == CameraTunnel::Ok);
    CHECK(u.user == "bblp" && u.password == "12 34" && u.host == "10.0.0.2" && u.port == 322 && u.path == "/streaming/live/1" && u.dev_id == "SN123");
    CHECK(CameraTunnel::parse_url("bambu:///rtsps___bblp:x@127.0.0.1:8322/a?device=S", u) == CameraTunnel::Ok && u.port == 8322);
    CHECK(CameraTunnel::parse_url("bambu:///local/10.0.0.2.?port=6000&user=bblp&passwd=1%202&device=SN9&cli_id=x", u) == CameraTunnel::Ok);
    CHECK(u.jpeg && u.host == "10.0.0.2" && u.port == 6000 && u.user == "bblp" && u.password == "1 2" && u.dev_id == "SN9");
    CHECK(CameraTunnel::parse_url("bambu:///local/10.0.0.2.?port=6000&user=bblp&passwd=x", u) == CameraTunnel::Unsupported);
    CHECK(CameraTunnel::parse_url("bambu:///rtsps___bblp:x@10.0.0.2/a?device=S", u) == CameraTunnel::Ok && !u.jpeg && u.port == 322);
    CHECK(CameraTunnel::parse_url("bambu:///rtsps___bblp:x@10.0.0.2/streaming/live/1", u) == CameraTunnel::Unsupported); // no serial, no key check
    CHECK(CameraTunnel::parse_url("", u) == CameraTunnel::Unsupported);

    auto create = reinterpret_cast<decltype(BambuLib::Bambu_Create)>(camera_tunnel_function("Bambu_Create"));
    Bambu_Tunnel t = nullptr;
    // Files on the printer: same URL as its camera, but without play_start_ms.
    CHECK(create && create(&t, "bambu:///local/10.0.0.2.?port=6000&user=bblp&passwd=x&device=S") == -2 && !t);
    CHECK(!camera_tunnel_function("Bambu_Unknown"));
}

static void test_jpeg()
{
    const Bytes m = jpeg::login_message("bblp", "12345678");
    CHECK(m.size() == 80 && m[0] == 0x40 && m[1] == 0 && m[4] == 0 && m[5] == 0x30);
    CHECK(std::string(m.begin() + 16, m.begin() + 21) == std::string("bblp\0", 5) && std::string(m.begin() + 48, m.begin() + 57) == std::string("12345678\0", 9));
    CHECK(jpeg::login_message(std::string(99, 'a'), std::string(99, 'b')).size() == 80);

    const uint8_t good[16] = {0x10, 0x20, 1}, huge[16] = {0, 0, 0, 0xff}, zero[16] = {};
    CHECK(jpeg::payload_size(good) == 0x12010 && jpeg::payload_size(huge) == 0 && jpeg::payload_size(zero) == 0);

    int w = 0, h = 0;
    const Bytes file = {0xff, 0xd8, 0xff, 0xe0, 0, 4, 1, 2, 0xff, 0xc0, 0, 11, 8, 2, 0xd0, 5, 0, 1, 1, 0x11, 0};
    CHECK(jpeg::parse_size(file.data(), file.size(), w, h) && w == 1280 && h == 720);
    for (size_t n = 0; n < 17; ++n)
        if (jpeg::parse_size(Bytes(file.begin(), file.begin() + n).data(), n, w, h)) ++g_failures;
    const Bytes loop = {0xff, 0xd8, 0xff, 0xe0, 0, 0, 0, 0};
    CHECK(!jpeg::parse_size(loop.data(), loop.size(), w, h));
}

static void test_key_check()
{
    const auto file = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("wb-pins-%%%%%%.json");
    PinStore s;
    s.set_file(file.string());
    CHECK(!s.trusts("", "camera", "k") && !s.trusts("A", "camera", ""));
    CHECK(s.check_and_remember("A", "mqtt", "key1") == PinStore::Result::FirstUse);
    CHECK(s.trusts("A", "camera", "key1"));
    CHECK(!s.trusts("A", "camera", "key2"));
    CHECK(s.trusts("B", "camera", "key2") && s.get("B", "camera") == "key2"); // first use
    CHECK(!s.trusts("B", "camera", "key3"));
    boost::filesystem::remove(file);
}

static void play(const std::string &config_dir, const std::string &url)
{
    PinStore::shared().set_file((boost::filesystem::path(config_dir) / "waschbaer_printer_pins.json").string());
#define GET(x) auto x = reinterpret_cast<decltype(BambuLib::x)>(camera_tunnel_function(#x))
    GET(Bambu_Create); GET(Bambu_Open); GET(Bambu_StartStream); GET(Bambu_GetStreamInfo); GET(Bambu_ReadSample); GET(Bambu_Close); GET(Bambu_Destroy);
    Bambu_Tunnel t = nullptr;
    CHECK(Bambu_Create(&t, url.c_str()) == 0);
    if (!t) return;
    const auto t0 = std::chrono::steady_clock::now();
    auto ms = [&] { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count(); };
    const int opened = Bambu_Open(t);
    std::cout << "open returned " << opened << " after " << ms() << " ms\n";
    if (opened == 0) {
        Bambu_StreamInfo info;
        CHECK(Bambu_StartStream(t, true) == 0 && Bambu_GetStreamInfo(t, 0, &info) == 0);
        std::cout << info.format.video.width << "x" << info.format.video.height << " @ " << info.format.video.frame_rate << "\n";
        int pictures = 0, keys = 0, r = 0;
        long long bytes = 0, first = -1;
        while (ms() < 6000) {
            Bambu_Sample s;
            r = Bambu_ReadSample(t, &s);
            if (r == Bambu_would_block) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); continue; }
            if (r != 0) break;
            if (first < 0) first = ms();
            ++pictures;
            keys += s.flags & f_sync;
            bytes += s.size;
        }
        std::cout << pictures << " pictures, " << keys << " key frames, " << bytes / 1024 << " KiB, first after " << first << " ms, last result " << r << "\n";
        CHECK(keys > 0 && pictures > (info.sub_type == MJPG ? 1 : 30));
    } else {
        ++g_failures;
    }
    const auto before_close = ms();
    Bambu_Close(t);
    CHECK(ms() - before_close < 1000);
    Bambu_Destroy(t);
}

int main(int argc, char **argv)
{
    test_depacketizer();
    test_sps();
    test_url();
    test_jpeg();
    test_key_check();
    if (argc > 2) {
        std::string url = argv[2];
        if (url == "-") std::getline(std::cin, url);
        play(argv[1], url);
    }
    std::cout << (g_failures ? "FAILED\n" : "all passed\n");
    return g_failures ? 1 : 0;
}
