#pragma once

namespace Slic3r { namespace Waschbaer {

// Returns the in-tree implementation for a "bambu_network_*" plugin symbol, or
// nullptr when the function is cloud-only and intentionally not provided.
void *lan_agent_function(const char *name);

}} // namespace Slic3r::Waschbaer
