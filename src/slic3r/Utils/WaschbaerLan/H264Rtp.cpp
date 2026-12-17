#include "H264Rtp.hpp"

#include <algorithm>

namespace Slic3r { namespace Waschbaer { namespace h264 {

namespace {

constexpr size_t MAX_PICTURE = 8 * 1024 * 1024;

enum NalType { NAL_SLICE = 1, NAL_IDR = 5, NAL_SPS = 7, NAL_PPS = 8, NAL_AUD = 9, NAL_STAP_A = 24, NAL_FU_A = 28 };

void append_nal(Bytes &out, const uint8_t *nal, size_t size)
{
    static const uint8_t start_code[4] = {0, 0, 0, 1};
    out.insert(out.end(), start_code, start_code + 4);
    out.insert(out.end(), nal, nal + size);
}

// Reads the RBSP bits of a NAL unit; reading past the end sets fail().
class BitReader {
public:
    explicit BitReader(const Bytes &nal)
    {
        for (size_t i = 1; i < nal.size(); ++i) {
            if (nal[i] == 3 && i >= 3 && nal[i - 1] == 0 && nal[i - 2] == 0) continue; // emulation prevention
            m_data.push_back(nal[i]);
        }
    }
    uint32_t bit()
    {
        if (m_pos >= m_data.size() * 8) { m_fail = true; return 0; }
        uint32_t b = (m_data[m_pos / 8] >> (7 - m_pos % 8)) & 1;
        ++m_pos;
        return b;
    }
    uint32_t bits(int n)
    {
        uint32_t v = 0;
        while (n-- > 0) v = (v << 1) | bit();
        return v;
    }
    uint32_t ue()
    {
        int zeros = 0;
        while (!m_fail && bit() == 0)
            if (++zeros > 31) { m_fail = true; return 0; }
        return m_fail ? 0 : ((1u << zeros) - 1 + bits(zeros));
    }
    int32_t se()
    {
        uint32_t v = ue();
        return (v & 1) ? int32_t(v / 2 + 1) : -int32_t(v / 2);
    }
    bool fail() const { return m_fail; }

private:
    Bytes  m_data;
    size_t m_pos  = 0;
    bool   m_fail = false;
};

bool b64_decode(const std::string &in, Bytes &out)
{
    out.clear();
    uint32_t acc  = 0;
    int      bits = 0;
    for (char c : in) {
        int v;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+') v = 62;
        else if (c == '/') v = 63;
        else if (c == '=') break;
        else return false;
        acc = (acc << 6) | uint32_t(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(uint8_t(acc >> bits));
        }
    }
    return !out.empty();
}

} // namespace

bool parse_sps_size(const Bytes &sps, int &width, int &height)
{
    if (sps.size() < 4 || (sps[0] & 0x1f) != NAL_SPS) return false;
    BitReader r(sps);
    const uint32_t profile = r.bits(8);
    r.bits(16); // constraint flags, level
    r.ue();     // sps id
    uint32_t chroma = 1;
    bool     separate_planes = false;
    static const uint32_t high_profiles[] = {100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135};
    if (std::find(std::begin(high_profiles), std::end(high_profiles), profile) != std::end(high_profiles)) {
        chroma = r.ue();
        if (chroma > 3) return false;
        if (chroma == 3) separate_planes = r.bit();
        r.ue(); r.ue(); r.bit(); // bit depths, transform bypass
        if (r.bit()) {           // scaling matrices
            for (int i = 0; i < (chroma == 3 ? 12 : 8); ++i) {
                if (!r.bit()) continue;
                int last = 8, next = 8;
                for (int j = 0; j < (i < 6 ? 16 : 64); ++j) {
                    if (next != 0) next = (last + r.se() + 256) % 256;
                    if (next != 0) last = next;
                }
            }
        }
    }
    r.ue(); // log2_max_frame_num
    const uint32_t poc_type = r.ue();
    if (poc_type == 0) {
        r.ue();
    } else if (poc_type == 1) {
        r.bit(); r.se(); r.se();
        const uint32_t n = r.ue();
        if (n > 255) return false;
        for (uint32_t i = 0; i < n; ++i) r.se();
    }
    r.ue(); r.bit(); // reference frames, gaps allowed
    const uint32_t mbs_w = r.ue(), map_h = r.ue();
    if (r.fail() || mbs_w > 1023 || map_h > 1023) return false;
    const bool frame_mbs_only = r.bit();
    if (!frame_mbs_only) r.bit();
    r.bit(); // direct_8x8_inference
    uint32_t crop[4] = {0, 0, 0, 0}; // left, right, top, bottom
    if (r.bit())
        for (auto &c : crop) c = r.ue();
    if (r.fail()) return false;

    const int64_t field = frame_mbs_only ? 1 : 2;
    const bool    mono  = chroma == 0 || separate_planes;
    const int64_t ux    = (mono || chroma == 3) ? 1 : 2;
    const int64_t uy    = ((!mono && chroma == 1) ? 2 : 1) * field;
    const int64_t w     = (int64_t(mbs_w) + 1) * 16 - ux * (int64_t(crop[0]) + crop[1]);
    const int64_t h     = (int64_t(map_h) + 1) * 16 * field - uy * (int64_t(crop[2]) + crop[3]);
    if (w <= 0 || h <= 0) return false;
    width  = int(w);
    height = int(h);
    return true;
}

bool decode_sprop(const std::string &value, Bytes &sps, Bytes &pps)
{
    sps.clear();
    pps.clear();
    size_t pos = 0;
    while (pos <= value.size()) {
        size_t end = value.find(',', pos);
        if (end == std::string::npos) end = value.size();
        Bytes nal;
        if (b64_decode(value.substr(pos, end - pos), nal)) {
            if ((nal[0] & 0x1f) == NAL_SPS && sps.empty()) sps = nal;
            if ((nal[0] & 0x1f) == NAL_PPS && pps.empty()) pps = nal;
        }
        pos = end + 1;
    }
    return !sps.empty() && !pps.empty();
}

bool leading_parameter_sets(const AccessUnit &au, Bytes &sps, Bytes &pps)
{
    if (!au.key || au.data.size() < 8) return false;
    static const uint8_t start_code[4] = {0, 0, 0, 1};
    const auto a = au.data.begin() + 4;
    const auto b = std::search(a, au.data.end(), start_code, start_code + 4);
    if (b == au.data.end()) return false;
    const auto c = std::search(b + 4, au.data.end(), start_code, start_code + 4);
    sps.assign(a, b);
    pps.assign(b + 4, c);
    return true;
}

void Depacketizer::set_parameter_sets(const Bytes &sps, const Bytes &pps)
{
    m_sps = sps;
    m_pps = pps;
}

void Depacketizer::drop_until_key()
{
    m_broken      = true;
    m_in_fragment = false;
    m_fragment.clear();
}

void Depacketizer::feed(const uint8_t *data, size_t size)
{
    if (size < 12 || (data[0] >> 6) != 2) return;
    size_t header = 12 + size_t(data[0] & 0x0f) * 4;
    if (data[0] & 0x10) { // header extension
        if (size < header + 4) return;
        header += 4 + ((size_t(data[header + 2]) << 8) | data[header + 3]) * 4;
    }
    size_t padding = 0;
    if (data[0] & 0x20) {
        padding = data[size - 1];
        if (padding == 0) return;
    }
    if (size < header + padding) return;

    const bool     marker = data[1] & 0x80;
    const uint16_t seq    = uint16_t((data[2] << 8) | data[3]);
    const uint32_t time   = (uint32_t(data[4]) << 24) | (uint32_t(data[5]) << 16) | (uint32_t(data[6]) << 8) | data[7];

    const bool gap = m_have_seq && seq != uint16_t(m_seq + 1);
    if (gap) {
        m_lost += uint16_t(seq - m_seq - 1);
        drop_until_key(); // the end of the current picture may be what's missing
    }
    m_seq      = seq;
    m_have_seq = true;

    if (m_have_time && time != m_time) flush(); // the previous picture had no marker
    if (gap) drop_until_key();                  // ... and so may the start of this one
    m_time      = time;
    m_have_time = true;

    const uint8_t *p = data + header;
    const size_t   n = size - header - padding;
    if (n > 0) {
        const int type = p[0] & 0x1f;
        if (type >= 1 && type <= 23) {
            on_nal(p, n);
        } else if (type == NAL_STAP_A) {
            size_t pos = 1;
            while (pos + 2 <= n) {
                const size_t len = (size_t(p[pos]) << 8) | p[pos + 1];
                pos += 2;
                if (len == 0 || len > n - pos) { drop_until_key(); break; }
                on_nal(p + pos, len);
                pos += len;
            }
        } else if (type == NAL_FU_A && n >= 2) {
            const bool start = p[1] & 0x80, end = p[1] & 0x40;
            if (start) {
                m_fragment.assign(1, uint8_t((p[0] & 0xe0) | (p[1] & 0x1f)));
                m_in_fragment = true;
            }
            if (m_in_fragment) {
                if (m_fragment.size() + n > MAX_PICTURE) {
                    drop_until_key();
                } else {
                    m_fragment.insert(m_fragment.end(), p + 2, p + n);
                    if (end) {
                        on_nal(m_fragment.data(), m_fragment.size());
                        m_in_fragment = false;
                        m_fragment.clear();
                    }
                }
            } else {
                drop_until_key(); // started in the middle of a NAL unit
            }
        }
    }
    if (marker) flush();
}

void Depacketizer::on_nal(const uint8_t *nal, size_t size)
{
    if (size == 0) return;
    switch (nal[0] & 0x1f) {
    case NAL_SPS: m_sps.assign(nal, nal + size); return; // put in front of the key frame in flush()
    case NAL_PPS: m_pps.assign(nal, nal + size); return;
    case NAL_AUD: return;
    case NAL_IDR: m_key = true; m_has_slice = true; break;
    default:
        if ((nal[0] & 0x1f) < NAL_IDR) m_has_slice = true;
        break;
    }
    if (m_picture.size() + size + 4 > MAX_PICTURE) { drop_until_key(); return; }
    append_nal(m_picture, nal, size);
}

void Depacketizer::flush()
{
    if (m_in_fragment) drop_until_key();
    if (m_broken) m_wait_key = true;
    if (m_has_slice && !m_broken && (!m_wait_key || m_key) && !m_sps.empty() && !m_pps.empty()) {
        AccessUnit au;
        au.rtp_time = m_time;
        au.key      = m_key;
        if (m_key) {
            append_nal(au.data, m_sps.data(), m_sps.size());
            append_nal(au.data, m_pps.data(), m_pps.size());
        }
        au.data.insert(au.data.end(), m_picture.begin(), m_picture.end());
        m_wait_key = false;
        m_out(std::move(au));
    }
    m_picture.clear();
    m_has_slice = m_key = m_broken = false;
}

}}} // namespace Slic3r::Waschbaer::h264
