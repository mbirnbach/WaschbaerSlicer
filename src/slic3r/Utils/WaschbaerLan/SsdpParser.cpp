#include "SsdpParser.hpp"

#include <algorithm>
#include <cctype>
#include <map>
#include <sstream>

#include <nlohmann/json.hpp>

namespace Slic3r { namespace Waschbaer {

static std::string trim(const std::string &s)
{
    size_t b = 0, e = s.size();
    while (b < e && std::isspace((unsigned char)s[b])) ++b;
    while (e > b && std::isspace((unsigned char)s[e - 1])) --e;
    return s.substr(b, e - b);
}

static std::string lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    return s;
}

std::optional<std::string> ssdp_to_machine_json(const std::string &datagram)
{
    std::istringstream in(datagram);
    std::string line;
    if (!std::getline(in, line))
        return std::nullopt;
    const std::string start = lower(trim(line));
    // Periodic broadcasts are NOTIFY, answers to our M-SEARCH are "HTTP/1.1 200 OK".
    if (start.rfind("notify", 0) != 0 && start.rfind("http/1.1 200", 0) != 0)
        return std::nullopt;

    std::map<std::string, std::string> h;
    while (std::getline(in, line)) {
        auto colon = line.find(':');
        if (colon == std::string::npos)
            continue;
        h[lower(trim(line.substr(0, colon)))] = trim(line.substr(colon + 1));
    }
    auto get = [&h](const char *k) {
        auto it = h.find(k);
        return it == h.end() ? std::string() : it->second;
    };

    const std::string nt = lower(get("nt").empty() ? get("st") : get("nt"));
    if (nt.find("urn:bambulab-com:device:3dprinter") == std::string::npos)
        return std::nullopt;

    std::string serial = get("usn");
    std::string ip     = get("location");
    if (serial.empty() || ip.empty())
        return std::nullopt;
    // Location is usually a bare IP, but tolerate a URL.
    if (auto p = ip.find("://"); p != std::string::npos) ip = ip.substr(p + 3);
    ip = ip.substr(0, ip.find_first_of(":/"));

    nlohmann::json j;
    j["dev_id"]       = serial;
    j["dev_ip"]       = ip;
    j["dev_name"]     = get("devname.bambu.com").empty() ? serial : get("devname.bambu.com");
    j["dev_type"]     = get("devmodel.bambu.com");
    j["dev_signal"]   = get("devsignal.bambu.com");
    j["connect_type"] = get("devconnect.bambu.com").empty() ? "lan" : lower(get("devconnect.bambu.com"));
    j["bind_state"]   = get("devbind.bambu.com").empty() ? "free" : lower(get("devbind.bambu.com"));
    if (!get("devseclink.bambu.com").empty())
        j["sec_link"] = get("devseclink.bambu.com");
    return j.dump();
}

std::string ssdp_msearch_request()
{
    return "M-SEARCH * HTTP/1.1\r\n"
           "HOST: 239.255.255.250:1990\r\n"
           "MAN: \"ssdp:discover\"\r\n"
           "MX: 3\r\n"
           "ST: urn:bambulab-com:device:3dprinter:1\r\n"
           "\r\n";
}

}} // namespace Slic3r::Waschbaer
