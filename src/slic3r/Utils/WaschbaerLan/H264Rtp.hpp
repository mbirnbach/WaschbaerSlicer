// Waschbaer Slicer: H.264 over RTP (RFC 6184), packetization mode 0 and 1.
// Pure parsing, no I/O, so it can be tested without a printer.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace Slic3r { namespace Waschbaer { namespace h264 {

using Bytes = std::vector<uint8_t>;

// One complete picture in Annex B form (every NAL unit behind 00 00 00 01).
// Key frames always start with the current SPS and PPS.
struct AccessUnit {
    Bytes    data;
    uint32_t rtp_time = 0;
    bool     key      = false;
};

// Visible picture size from a sequence parameter set. False if it can't be parsed.
bool parse_sps_size(const Bytes &sps, int &width, int &height);

// The two base64 parts of an SDP "sprop-parameter-sets" value.
bool decode_sprop(const std::string &value, Bytes &sps, Bytes &pps);

// SPS and PPS at the start of a key frame from the Depacketizer.
bool leading_parameter_sets(const AccessUnit &au, Bytes &sps, Bytes &pps);

class Depacketizer {
public:
    using OutputFn = std::function<void(AccessUnit &&)>;

    explicit Depacketizer(OutputFn out) : m_out(std::move(out)) {}

    void set_parameter_sets(const Bytes &sps, const Bytes &pps);

    // One RTP packet including its header. Malformed packets are ignored.
    void feed(const uint8_t *data, size_t size);

    const Bytes &sps() const { return m_sps; }
    const Bytes &pps() const { return m_pps; }
    uint64_t     lost_packets() const { return m_lost; }

private:
    void on_nal(const uint8_t *nal, size_t size);
    void flush();
    void drop_until_key();

    OutputFn m_out;
    Bytes    m_sps, m_pps;
    Bytes    m_picture;             // NAL units of the current picture, Annex B
    Bytes    m_fragment;            // NAL unit being put together from FU-A packets
    bool     m_in_fragment  = false;
    bool     m_has_slice    = false;
    bool     m_key          = false;
    bool     m_broken       = false; // part of the current picture is missing
    bool     m_wait_key     = true;  // nothing is decodable before the first key frame
    bool     m_have_seq     = false;
    bool     m_have_time    = false;
    uint16_t m_seq          = 0;
    uint32_t m_time         = 0;
    uint64_t m_lost         = 0;
};

}}} // namespace Slic3r::Waschbaer::h264
