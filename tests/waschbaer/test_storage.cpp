// Waschbaer Slicer: tests for the open file browser of the printer's storage.
//
// Always: LIST parsing, reading the start of .3mf files. No network.
// With "<config dir> -": reads a URL as MediaFilePanel builds it from stdin, so that
// the access code stays out of the process list, then commands, one per line:
//   list timelapse|model   preview <path>   video <path>   fetch <path>
//   pair <path>|<path>   get <path> <local file>   cancel <path>   delete <path>
// It goes through the same C interface as the app. See tests/waschbaer/README.md.
#include "slic3r/Utils/WaschbaerLan/CameraTunnel.hpp"
#include "slic3r/Utils/WaschbaerLan/FtpsClient.hpp"
#include "slic3r/Utils/WaschbaerLan/LanAgent.hpp"
#include "slic3r/Utils/WaschbaerLan/ModelFile.hpp"
#include "slic3r/Utils/WaschbaerLan/PrinterStorage.hpp"

#define BAMBU_DYNAMIC
#include "slic3r/GUI/Printer/BambuTunnel.h"

#include <chrono>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>

#include <boost/filesystem.hpp>
#include <nlohmann/json.hpp>
#include <openssl/md5.h>

std::string g_log_folder;
std::string g_log_start_time;

using namespace Slic3r::Waschbaer;
using nlohmann::json;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #cond "\n"; ++g_failures; } else { std::cout << "ok   " #cond "\n"; } } while (0)

static std::string day(time_t t)
{
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", std::localtime(&t));
    return buf;
}

static void test_list()
{
    std::tm n{};
    n.tm_year = 126; n.tm_mon = 11; n.tm_mday = 17; n.tm_hour = 15; n.tm_isdst = -1;
    const time_t now = std::mktime(&n);
    FtpEntry e;
    CHECK(parse_list_line("-rw-rw-rw-   1 root  root    277424 Aug 13 16:33 Lapin_multipart_no_AMS.gcode.3mf\r", now, e));
    CHECK(e.name == "Lapin_multipart_no_AMS.gcode.3mf" && e.size == 277424 && !e.is_dir && day(e.time) == "2026-08-13 16:33");
    CHECK(parse_list_line("-rwxr-xr-x    1 103      107        114632 Jun 21 08:45 Fantabulous Jaban (3).stl + Swanky  Snaget.3mf", now, e));
    CHECK(e.name == "Fantabulous Jaban (3).stl + Swanky  Snaget.3mf");
    CHECK(parse_list_line("drwxr-xr-x    2 103      107         65536 Mar 24  2025 timelapse", now, e));
    CHECK(e.is_dir && e.name == "timelapse" && day(e.time).substr(0, 10) == "2025-03-24");
    CHECK(parse_list_line("-rw-rw-rw-   1 root  root  5 Dec 30 10:00 old.3mf", now, e) && day(e.time) == "2025-12-30 10:00");
    CHECK(parse_list_line("-rw-rw-rw-   1 root  root  5000000000 Dec 17 14:46 new.avi", now, e) && day(e.time) == "2026-12-17 14:46" && e.size == 5000000000ull);
    CHECK(!parse_list_line("", now, e));
    CHECK(!parse_list_line("total 12", now, e));
    CHECK(!parse_list_line("drwxr-xr-x 2 0 0 1 Mar 24 2025 ..", now, e));
    CHECK(!parse_list_line("-rw-rw-rw- 1 a b 5 Dec 30 10:00 ../../x.3mf", now, e));
    CHECK(!parse_list_line("-rw-rw-rw- 1 a b 5 Foo 30 10:00 x.3mf", now, e));
    CHECK(!parse_list_line("-rw-rw-rw- 1 a b 5 Dec", now, e));
}

static void test_url()
{
    FtpsLogin l;
    CHECK(PrinterStorage::parse_url("bambu:///ftps/10.0.0.5?port=990&user=bblp&passwd=secret&device=SN9", l));
    CHECK(l.host == "10.0.0.5" && l.port == 990 && l.user == "bblp" && l.password == "secret" && l.dev_id == "SN9");
    CHECK(!PrinterStorage::parse_url("bambu:///ftps/10.0.0.5?port=990&user=bblp&passwd=&device=SN9", l));
    CHECK(!PrinterStorage::parse_url("bambu:///local/10.0.0.5?port=6000&user=bblp&passwd=secret&device=SN9", l));
}

static void test_model()
{
    using namespace model_file;
    using State = FrontScanner::State;
    CHECK(parse_duration("2h 18m 53s") == 8333);
    CHECK(parse_duration("1d 0h 1m 4s") == 86464);
    CHECK(parse_duration("x") == 0);

    // In the order in which the slicer writes a file. pack() keeps parts sorted, so
    // join two archives' worth of entries by name order: "3D" < "Metadata/plate_2.*" < "z".
    Parts p;
    p["3D/3dmodel.model"]             = "<model/>";
    p["Metadata/a_settings.config"]   = std::string(50000, 'x');
    p["Metadata/plate_2.bin"]         = "a PK\x07\x08 inside the content is not its end";
    p["Metadata/plate_2.A.png"]       = "other picture";
    p["Metadata/plate_2.json"]        = "{}";
    p["Metadata/plate_2.png"]         = "picture two";
    Parts g = p;
    const std::string gcode = "; HEADER\n; model printing time: 2h 12m 2s; total estimated time: 2h 18m 53s\n; total filament weight [g] : 15.88,5.33\n" + std::string(90000, 'G');
    // '.gcode' would sort before '.json'; write it last by building the file by hand below.
    std::string front = pack(p);
    front.resize(front.find("PK\x01\x02"));
    Parts only{{"Metadata/plate_2.gcode", gcode}};
    const std::string tail = pack(only);
    const std::string file = front + tail;

    FrontScanner s;
    State        state = State::NeedMore;
    size_t       used  = 0;
    while (state == State::NeedMore && used < file.size()) {
        used  = std::min(file.size(), used + 777); // data arrives in pieces
        state = s.scan(file.substr(0, used), false);
    }
    CHECK(state == State::Done);
    CHECK(used < front.size() + 6000);
    CHECK(s.parts().at("Metadata/plate_2.png") == "picture two");
    CHECK(s.parts().at("Metadata/plate_2.bin") == p["Metadata/plate_2.bin"]);
    CHECK(s.parts().at("Metadata/a_settings.config").size() == 50000);
    CHECK(s.parts().at("Metadata/slice_info.config").find("\"prediction\" value=\"8333\"") != std::string::npos);
    CHECK(s.parts().at("Metadata/slice_info.config").find("\"weight\" value=\"21.21\"") != std::string::npos);
    CHECK(s.parts().at("Metadata/model_settings.config").find("Metadata/plate_2.gcode") != std::string::npos);

    CHECK(FrontScanner().scan(front, true) == State::Unusable);                  // cut off
    CHECK(FrontScanner().scan(pack(p), true) == State::Unusable);                // no G-code
    CHECK(FrontScanner().scan("this is no archive, but long enough", false) == State::Unusable);
    Parts two{{"Metadata/plate_1.json", "{}"}};
    std::string several = pack(two);
    several.resize(several.find("PK\x01\x02"));
    CHECK(FrontScanner().scan(several + file, false) == State::Unusable);        // several sliced plates

    const std::string whole = pack(g);
    auto read = [&](uint64_t ofs, void *b, size_t n) { n = ofs < whole.size() ? std::min(n, whole.size() - size_t(ofs)) : 0; if (n) std::memcpy(b, whole.data() + ofs, n); return n; };
    Parts out;
    CHECK(extract(whole.size(), read, [](const std::string &n) { return n == "3D/3dmodel.model"; }, out) && out.size() == 1 && out["3D/3dmodel.model"] == "<model/>");
    CHECK(!extract(whole.size() - 30, read, [](const std::string &) { return true; }, out));
}

struct Live {
    BambuLib     lib{};
    Bambu_Tunnel tunnel = nullptr;
    uint32_t     seq    = 0;

    int send(int type, const json &req)
    {
        const std::string m = json{{"cmdtype", type}, {"sequence", ++seq}, {"req", req}}.dump();
        return lib.Bambu_SendMessage(tunnel, 0x3001, m.data(), int(m.size()));
    }
    // Calls f for every answer to the last request until its end; returns the last result code.
    template<class F> int receive(F f, int seconds = 120)
    {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
        while (std::chrono::steady_clock::now() < end) {
            Bambu_Sample s;
            if (lib.Bambu_ReadSample(tunnel, &s) != Bambu_success) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); continue; }
            const std::string text(reinterpret_cast<const char *>(s.buffer), size_t(s.size));
            const size_t      split = text.find("\n\n");
            const json        j = json::parse(text.substr(0, split));
            if (j["sequence"] != seq) continue;
            f(j["reply"], text.substr(split + 2));
            if (j["result"] != 1) return j["result"];
        }
        return -99;
    }
};

static int live(const std::string &config_dir)
{
    PinStore::shared().set_file(config_dir + "/waschbaer_printer_pins.json");
    Live l;
#define GET(x) l.lib.x = reinterpret_cast<decltype(l.lib.x)>(camera_tunnel_function(#x))
    GET(Bambu_Create); GET(Bambu_Open); GET(Bambu_StartStreamEx); GET(Bambu_SendMessage); GET(Bambu_ReadSample); GET(Bambu_Close); GET(Bambu_Destroy);
    std::string url;
    std::getline(std::cin, url);
    if (l.lib.Bambu_Create(&l.tunnel, url.c_str()) != 0) { std::cout << "create failed\n"; return 1; }
    int r = l.lib.Bambu_Open(l.tunnel);
    std::cout << "open " << r << "\n";
    if (r == 0) r = l.lib.Bambu_StartStreamEx(l.tunnel, 0x3001);
    const std::vector<std::string> meta = {"_rels/.rels", "3D/3dmodel.model", "Metadata/model_settings.config", "Metadata/slice_info.config", "Metadata/project_settings.config"};
    for (std::string line; r == 0 && std::getline(std::cin, line);) {
        const size_t      sp  = line.find(' ');
        const std::string cmd = line.substr(0, sp), arg = sp == std::string::npos ? "" : line.substr(sp + 1);
        const auto        t0  = std::chrono::steady_clock::now();
        int               res = 0;
        std::cout << "> " << line << "\n";
        if (cmd == "list") {
            l.send(1, {{"type", arg}, {"api_version", 2}, {"notify", "DETAIL"}});
            res = l.receive([](const json &j, const std::string &) {
                if (!j.contains("file_lists")) return;
                std::cout << j["file_lists"].size() << " files\n";
                for (auto &f : j["file_lists"]) std::cout << "  " << day(f["time"].get<time_t>()) << " " << f["size"] << " " << f["path"].get<std::string>() << "\n";
            });
        } else if (cmd == "preview" || cmd == "fetch") {
            json paths;
            for (auto &m : meta) paths.push_back(arg + "#" + m);
            if (cmd == "fetch") paths.push_back(arg + "#Metadata/filament_sequence.json");
            std::string zip;
            l.send(2, {{"paths", paths}, {"zip", true}});
            res = l.receive([&](const json &, const std::string &d) { zip += d; });
            model_file::Parts parts;
            auto read = [&](uint64_t ofs, void *b, size_t n) { n = ofs < zip.size() ? std::min(n, zip.size() - size_t(ofs)) : 0; if (n) std::memcpy(b, zip.data() + ofs, n); return n; };
            std::cout << "zip " << zip.size() << " readable " << model_file::extract(zip.size(), read, [](const std::string &) { return true; }, parts) << "\n";
            for (auto &p : parts) std::cout << "  " << p.first << " " << p.second.size() << "\n";
            const std::string info = parts["Metadata/slice_info.config"];
            for (const char *k : {"key=\"prediction\"", "key=\"weight\""}) std::cout << "  " << info.substr(std::min(info.find(k), info.size()), 34) << "\n";
            const std::string set = parts["Metadata/model_settings.config"];
            const size_t pos = set.find("thumbnail_file\" value=\"");
            if (pos != std::string::npos) {
                const std::string pic = set.substr(pos + 23, set.find('"', pos + 23) - pos - 23);
                l.send(2, {{"paths", {arg + "#" + pic}}});
                const int r2 = l.receive([&](const json &, const std::string &d) { std::cout << "picture " << pic << " " << d.size() << " png " << (d.substr(1, 3) == "PNG") << "\n"; });
                if (r2) res = r2;
            }
        } else if (cmd == "pair") { // a broken file must not affect the other one
            json paths;
            for (const std::string &f : {arg.substr(0, arg.find('|')), arg.substr(arg.find('|') + 1)})
                for (auto &m : meta) paths.push_back(f + "#" + m);
            l.send(2, {{"paths", paths}, {"zip", true}});
            res = l.receive([](const json &j, const std::string &d) { if (!d.empty()) std::cout << "got " << j["path"].get<std::string>() << " " << d.size() << "\n"; });
        } else if (cmd == "video") {
            l.send(2, {{"paths", {arg + "#thumbnail"}}});
            res = l.receive([](const json &, const std::string &d) { std::cout << "picture " << d.size() << " jpeg " << (d.substr(0, 2) == "\xff\xd8") << "\n"; });
        } else if (cmd == "get" || cmd == "cancel") {
            const size_t      to = cmd == "get" ? arg.rfind(' ') : std::string::npos;
            std::ofstream     out;
            if (cmd == "get") out.open(arg.substr(to + 1), std::ios::binary);
            size_t n = 0; std::string md5; MD5_CTX ctx; MD5_Init(&ctx); bool order = true;
            l.send(4, {{"path", arg.substr(0, to)}});
            auto take = [&](const json &j, const std::string &d) {
                if (!j.contains("offset")) return;
                order = order && j["offset"] == n && j["size"] == d.size();
                n += d.size(); MD5_Update(&ctx, d.data(), d.size()); out.write(d.data(), std::streamsize(d.size()));
                md5 = j.value("file_md5", "");
            };
            if (cmd == "get") {
                res = l.receive(take);
                unsigned char h[16]; char hex[33]; MD5_Final(h, &ctx);
                for (int i = 0; i < 16; ++i) std::snprintf(hex + 2 * i, 3, "%02x", h[i]);
                std::cout << "received " << n << " in order " << order << " md5 " << (md5 == hex) << "\n";
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(700));
                const uint32_t download = l.seq;
                l.send(0x1000, {{"tasks", {download}}});
                res = l.receive([&](const json &j, const std::string &) { std::cout << "cancelled " << (j["tasks"][0] == download) << "\n"; });
            }
        } else if (cmd == "delete") {
            l.send(3, {{"paths", {arg}}});
            res = l.receive([](const json &, const std::string &) {});
        }
        std::cout << "result " << res << ", " << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count() << " ms\n";
    }
    const auto t0 = std::chrono::steady_clock::now();
    l.lib.Bambu_Close(l.tunnel);
    l.lib.Bambu_Destroy(l.tunnel);
    std::cout << "closed in " << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count() << " ms\n";
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 1) return live(argv[1]);
    test_list();
    test_url();
    test_model();
    std::cout << (g_failures ? "FAILED" : "PASSED") << "\n";
    return g_failures ? 1 : 0;
}
