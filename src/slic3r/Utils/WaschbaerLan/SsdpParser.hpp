// Waschbaer Slicer: parse the SSDP NOTIFY datagrams Bambu printers broadcast on
// UDP 2021 into the JSON that DeviceManager::on_machine_alive() expects.
#pragma once

#include <optional>
#include <string>

namespace Slic3r { namespace Waschbaer {

// Returns the on_machine_alive() JSON, or nullopt when the datagram is not from
// a Bambu printer or lacks the serial number / IP.
std::optional<std::string> ssdp_to_machine_json(const std::string &datagram);

// M-SEARCH request that makes printers answer right away instead of on their
// next periodic broadcast.
std::string ssdp_msearch_request();

}} // namespace Slic3r::Waschbaer
