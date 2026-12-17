#include "MqttCodec.hpp"

namespace Slic3r { namespace Waschbaer { namespace mqtt {

static void put_u16(Bytes &out, uint16_t v)
{
    out.push_back(uint8_t(v >> 8));
    out.push_back(uint8_t(v & 0xff));
}

static void put_str(Bytes &out, const std::string &s)
{
    put_u16(out, uint16_t(s.size()));
    out.insert(out.end(), s.begin(), s.end());
}

static Bytes frame(uint8_t type, uint8_t flags, const Bytes &body)
{
    Bytes out;
    out.push_back(uint8_t((type << 4) | (flags & 0x0f)));
    size_t len = body.size();
    do {
        uint8_t byte = uint8_t(len % 128);
        len /= 128;
        if (len > 0) byte |= 0x80;
        out.push_back(byte);
    } while (len > 0);
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

Bytes encode_connect(const std::string &client_id, const std::string &username, const std::string &password, uint16_t keepalive_s)
{
    Bytes body;
    put_str(body, "MQTT");
    body.push_back(4); // protocol level 3.1.1
    uint8_t flags = 0x02; // clean session
    if (!username.empty()) flags |= 0x80;
    if (!password.empty()) flags |= 0x40;
    body.push_back(flags);
    put_u16(body, keepalive_s);
    put_str(body, client_id);
    if (!username.empty()) put_str(body, username);
    if (!password.empty()) put_str(body, password);
    return frame(CONNECT, 0, body);
}

Bytes encode_subscribe(uint16_t packet_id, const std::string &topic, uint8_t qos)
{
    Bytes body;
    put_u16(body, packet_id);
    put_str(body, topic);
    body.push_back(qos & 0x03);
    return frame(SUBSCRIBE, 0x02, body);
}

Bytes encode_publish(const std::string &topic, const std::string &payload)
{
    Bytes body;
    put_str(body, topic);
    body.insert(body.end(), payload.begin(), payload.end());
    return frame(PUBLISH, 0, body);
}

Bytes encode_puback(uint16_t packet_id)
{
    Bytes body;
    put_u16(body, packet_id);
    return frame(PUBACK, 0, body);
}

Bytes encode_pingreq()   { return frame(PINGREQ, 0, {}); }
Bytes encode_disconnect(){ return frame(DISCONNECT, 0, {}); }

void Decoder::feed(const uint8_t *data, size_t len)
{
    m_buf.insert(m_buf.end(), data, data + len);
}

std::optional<Packet> Decoder::next()
{
    if (m_error || m_buf.size() < 2)
        return std::nullopt;
    size_t   remaining = 0;
    size_t   multiplier = 1;
    size_t   pos = 1;
    for (;;) {
        if (pos >= m_buf.size())
            return std::nullopt; // need more bytes for the length
        uint8_t byte = m_buf[pos++];
        remaining += size_t(byte & 0x7f) * multiplier;
        if ((byte & 0x80) == 0)
            break;
        multiplier *= 128;
        if (pos > 4) { m_error = true; return std::nullopt; } // more than 4 length bytes
    }
    if (remaining > MAX_PACKET) { m_error = true; return std::nullopt; }
    if (m_buf.size() < pos + remaining)
        return std::nullopt;
    Packet p;
    p.type  = uint8_t(m_buf[0] >> 4);
    p.flags = uint8_t(m_buf[0] & 0x0f);
    p.body.assign(m_buf.begin() + pos, m_buf.begin() + pos + remaining);
    m_buf.erase(m_buf.begin(), m_buf.begin() + pos + remaining);
    return p;
}

std::optional<int> parse_connack(const Packet &p)
{
    if (p.type != CONNACK || p.body.size() < 2)
        return std::nullopt;
    return int(p.body[1]);
}

std::optional<Publish> parse_publish(const Packet &p)
{
    if (p.type != PUBLISH || p.body.size() < 2)
        return std::nullopt;
    Publish out;
    out.qos = uint8_t((p.flags >> 1) & 0x03);
    size_t tlen = (size_t(p.body[0]) << 8) | p.body[1];
    size_t pos = 2;
    if (pos + tlen > p.body.size())
        return std::nullopt;
    out.topic.assign(p.body.begin() + pos, p.body.begin() + pos + tlen);
    pos += tlen;
    if (out.qos > 0) {
        if (pos + 2 > p.body.size())
            return std::nullopt;
        out.packet_id = uint16_t((p.body[pos] << 8) | p.body[pos + 1]);
        pos += 2;
    }
    out.payload.assign(p.body.begin() + pos, p.body.end());
    return out;
}

}}} // namespace Slic3r::Waschbaer::mqtt
