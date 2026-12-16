// Waschbaer Slicer: binds the open LanAgent to the function table that
// NetworkAgent used to resolve from Bambu's closed plugin. Only LAN functions are
// provided; every cloud function resolves to nullptr, or to an explicit error
// where a missing function would otherwise look like success.
#include "LanAgentExports.hpp"
#include "LanAgent.hpp"

#include <cstring>

#include "libslic3r/libslic3r_version.h"

namespace Slic3r { namespace Waschbaer {

namespace {

LanAgent *A(void *agent) { return static_cast<LanAgent *>(agent); }

bool        x_check_debug_consistent(bool) { return true; }
// GUI_App::check_networking_version() compares the first 8 chars with SLIC3R_VERSION.
std::string x_get_version() { return SLIC3R_VERSION; }
void       *x_create_agent(std::string log_dir) { return new LanAgent(std::move(log_dir)); }
int         x_destroy_agent(void *agent) { delete A(agent); return 0; }
int         x_init_log(void *) { return 0; }
int         x_set_config_dir(void *agent, std::string dir) { A(agent)->set_config_dir(dir); return 0; }
int         x_set_cert_file(void *, std::string, std::string) { return 0; }
int         x_set_country_code(void *, std::string) { return 0; }
int         x_start(void *) { return 0; }
int         x_set_on_ssdp_msg_fn(void *agent, BBL::OnMsgArrivedFn fn) { A(agent)->set_on_ssdp_msg_fn(std::move(fn)); return 0; }
int         x_set_on_local_connect_fn(void *agent, BBL::OnLocalConnectedFn fn) { A(agent)->set_on_local_connect_fn(std::move(fn)); return 0; }
int         x_set_on_local_message_fn(void *agent, BBL::OnMessageFn fn) { A(agent)->set_on_local_message_fn(std::move(fn)); return 0; }
int         x_set_queue_on_main_fn(void *, BBL::QueueOnMainFn) { return 0; }
int         x_set_extra_http_header(void *, std::map<std::string, std::string>) { return 0; }
bool        x_start_discovery(void *agent, bool start, bool sending) { return A(agent)->start_discovery(start, sending); }
int         x_connect_printer(void *agent, std::string dev_id, std::string dev_ip, std::string username, std::string password, bool use_ssl)
{ return A(agent)->connect_printer(dev_id, dev_ip, username, password, use_ssl); }
int         x_disconnect_printer(void *agent) { return A(agent)->disconnect_printer(); }
int         x_send_message_to_printer(void *agent, std::string dev_id, std::string json_str, int qos, int flag)
{ return A(agent)->send_message_to_printer(dev_id, json_str, qos, flag); }
int         x_start_local_print(void *agent, BBL::PrintParams params, BBL::OnUpdateStatusFn update_fn, BBL::WasCancelledFn cancel_fn)
{ return A(agent)->start_local_print(params, update_fn, cancel_fn); }
int         x_start_send_gcode_to_sdcard(void *agent, BBL::PrintParams params, BBL::OnUpdateStatusFn update_fn, BBL::WasCancelledFn cancel_fn, BBL::OnWaitFn wait_fn)
{ return A(agent)->start_send_gcode_to_sdcard(params, update_fn, cancel_fn, wait_fn); }
int         x_start_sdcard_print(void *agent, BBL::PrintParams params, BBL::OnUpdateStatusFn update_fn, BBL::WasCancelledFn cancel_fn)
{ return A(agent)->start_sdcard_print(params, update_fn, cancel_fn); }
bool        x_is_user_login(void *) { return false; }
bool        x_is_server_connected(void *) { return false; }

// Cloud print paths: NetworkAgent returns 0 ("success") when a function is
// missing, so these must fail loudly instead.
int x_start_print(void *, BBL::PrintParams, BBL::OnUpdateStatusFn update_fn, BBL::WasCancelledFn, BBL::OnWaitFn)
{
    if (update_fn) update_fn(BBL::PrintingStageERROR, BAMBU_NETWORK_ERR_PRINT_SP_POST_TASK_FAILED, "Cloud printing is not available in Waschbaer Slicer");
    return BAMBU_NETWORK_ERR_PRINT_SP_POST_TASK_FAILED;
}
int x_start_local_print_with_record(void *, BBL::PrintParams, BBL::OnUpdateStatusFn update_fn, BBL::WasCancelledFn, BBL::OnWaitFn)
{
    if (update_fn) update_fn(BBL::PrintingStageERROR, BAMBU_NETWORK_ERR_PRINT_WR_POST_TASK_FAILED, "Cloud printing is not available in Waschbaer Slicer");
    return BAMBU_NETWORK_ERR_PRINT_WR_POST_TASK_FAILED;
}

struct Entry { const char *name; void *fn; };

#define WB_ENTRY(n) { "bambu_network_" #n, reinterpret_cast<void *>(&x_##n) }
const Entry k_table[] = {
    WB_ENTRY(check_debug_consistent),
    WB_ENTRY(get_version),
    WB_ENTRY(create_agent),
    WB_ENTRY(destroy_agent),
    WB_ENTRY(init_log),
    WB_ENTRY(set_config_dir),
    WB_ENTRY(set_cert_file),
    WB_ENTRY(set_country_code),
    WB_ENTRY(start),
    WB_ENTRY(set_on_ssdp_msg_fn),
    WB_ENTRY(set_on_local_connect_fn),
    WB_ENTRY(set_on_local_message_fn),
    WB_ENTRY(set_queue_on_main_fn),
    WB_ENTRY(set_extra_http_header),
    WB_ENTRY(start_discovery),
    WB_ENTRY(connect_printer),
    WB_ENTRY(disconnect_printer),
    WB_ENTRY(send_message_to_printer),
    WB_ENTRY(start_local_print),
    WB_ENTRY(start_send_gcode_to_sdcard),
    WB_ENTRY(start_sdcard_print),
    WB_ENTRY(is_user_login),
    WB_ENTRY(is_server_connected),
    WB_ENTRY(start_print),
    WB_ENTRY(start_local_print_with_record),
};
#undef WB_ENTRY

} // namespace

void *lan_agent_function(const char *name)
{
    if (!name) return nullptr;
    for (const Entry &e : k_table)
        if (std::strcmp(e.name, name) == 0)
            return e.fn;
    return nullptr;
}

}} // namespace Slic3r::Waschbaer
