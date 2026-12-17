// Waschbaer Slicer: minimal MQTT 3.1.1 packet codec for talking to Bambu printers
// on the local network. Pure byte handling, no I/O, so it can be unit tested.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r { namespace Waschbaer { namespace mqtt {

using Bytes = std::vector<uint8_t>;

enum PacketType : uint8_t {
    CONNECT     = 1,
    CONNACK     = 2,
    PUBLISH     = 3,
    PUBACK      = 4,
    SUBSCRIBE   = 8,
    SUBACK      = 9,
    PINGREQ     = 12,
    PINGRESP    = 13,
    DISCONNECT  = 14,
};

Bytes encode_connect(const std::string &client_id, const std::string &username, const std::string &password, uint16_t keepalive_s);
Bytes encode_subscribe(uint16_t packet_id, const std::string &topic, uint8_t qos);
Bytes encode_publish(const std::string &topic, const std::string &payload);   // QoS 0
Bytes encode_puback(uint16_t packet_id);
Bytes encode_pingreq();
Bytes encode_disconnect();

struct Packet {
    uint8_t type  = 0;
    uint8_t flags = 0;
    Bytes   body;
};

// Incremental decoder: feed raw bytes as they arrive, pop complete packets.
class Decoder {
public:
    // Max packet we accept. Printer reports are tens of KB; 16 MB is generous.
    static constexpr size_t MAX_PACKET = 16u * 1024u * 1024u;

    void feed(const uint8_t *data, size_t len);
    // Returns a packet when one is complete. Sets error() on malformed input.
    std::optional<Packet> next();
    bool error() const { return m_error; }

private:
    Bytes m_buf;
    bool  m_error = false;
};

// CONNACK body -> return code (0 = accepted, 4 = bad user/pass, 5 = not authorized).
std::optional<int> parse_connack(const Packet &p);

struct Publish {
    std::string topic;
    std::string payload;
    uint8_t     qos       = 0;
    uint16_t    packet_id = 0;
};
std::optional<Publish> parse_publish(const Packet &p);

}}} // namespace Slic3r::Waschbaer::mqtt
