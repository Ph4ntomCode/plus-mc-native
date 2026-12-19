#include "pluginapi/plugin.h"
#include <stddef.h>
#include <stdio.h>
#include <string.h>

static const pmc_host_api *host_api;
static int appended_available;

static void command(void *data, pmc_command *request) {
    char response[512];
    const char *version;
    (void)data;
    if (request == NULL || request->struct_size <
        offsetof(pmc_command, reply) + sizeof(request->reply)) return;
    version = host_api->server_version(host_api->host);
    (void)snprintf(response, sizeof(response),
        "historical-abi prefix-ok host_size=%u compiled_size=%zu append_available=%d tick=%llu server=%s",
        host_api->struct_size, sizeof(pmc_host_api), appended_available,
        (unsigned long long)host_api->tick_count(host_api->host),
        version == NULL ? "(none)" : version);
    host_api->reply(host_api->host, request->reply, response);
    host_api->log(host_api->host, PMC_LOG_INFO, "historical-abi command invoked");
}

static int load(const pmc_host_api *api, void **plugin_data) {
    char message[192];
    if (api == NULL || api->struct_size <
        offsetof(pmc_host_api, server_version) + sizeof(api->server_version)) return 1;
    if (api->abi_version != PMC_PLUGIN_ABI_VERSION || api->log == NULL ||
        api->command == NULL || api->reply == NULL || api->tick_count == NULL ||
        api->server_version == NULL || plugin_data == NULL) return 2;
    host_api = api;
    /* The appended field itself is never read until its entire slot exists. */
#ifndef PMC_PRIOR_HEADER
    appended_available = api->struct_size >=
        offsetof(pmc_host_api, config_set_json) + sizeof(api->config_set_json);
    if (appended_available) {
        const char *value;
        if (!api->config_json || !api->config_set_json ||
            api->config_set_json(api->host, "/probe", "[17,42]") != PMC_CONFIG_OK) return 3;
        value = api->config_json(api->host, "/probe/1");
        if (!value || strcmp(value, "42") != 0) return 5;
        api->log(api->host, PMC_LOG_INFO, "historical-abi config_set_json + config_json = 42");
    }
#endif
    *plugin_data = NULL;
    if (api->command(api->host, "historicalabi", "/historicalabi", command, NULL) != 0) return 4;
    (void)snprintf(message, sizeof(message),
        "historical-abi prefix host_size=%u compiled_size=%zu append_available=%d",
        api->struct_size, sizeof(pmc_host_api), appended_available);
    api->log(api->host, PMC_LOG_INFO, message);
    api->log(api->host, PMC_LOG_INFO, "historical-abi on_load");
    return 0;
}
static void enable(void *data) {
    (void)data; host_api->log(host_api->host, PMC_LOG_INFO, "historical-abi on_enable");
}
static void disable(void *data) {
    (void)data; host_api->log(host_api->host, PMC_LOG_INFO, "historical-abi on_disable");
}
static void unload(void *data) {
    (void)data; host_api->log(host_api->host, PMC_LOG_INFO, "historical-abi on_unload");
}
static const pmc_plugin plugin = {
    sizeof(pmc_plugin), PMC_PLUGIN_ABI_VERSION, "historical-abi", "1.0.0", "+MC",
    "Guarded current-header consumer of a historical ABI prefix",
    load, enable, disable, unload
};
PMC_PLUGIN_EXPORT const pmc_plugin *pmc_plugin_entry(void) { return &plugin; }
