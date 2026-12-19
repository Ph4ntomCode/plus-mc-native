/* A C11-only consumer of the public native plugin ABI.
 *
 * Keep this fixture free of C++ conveniences: the acceptance test compiles
 * this file with the configured C compiler and loads the resulting module in
 * a real PlusMC server.
 */
#include "pluginapi/plugin.h"

#include <stdio.h>

static const pmc_host_api *c_plugin_api = NULL;

static int c_plugin_load(const pmc_host_api *api, void **plugin_data) {
    c_plugin_api = api;
    const char *directory = api->data_dir(api->host);
    char message[1024];
    if (directory == NULL || directory[0] == '\0') {
        return 2;
    }
    (void)snprintf(message, sizeof(message), "c-abi fixture: data dir %s", directory);
    api->log(api->host, PMC_LOG_INFO, message);
    api->log(api->host, PMC_LOG_INFO, "c-abi fixture: on_load called from C11");
    *plugin_data = NULL;
    return 0;
}

static void c_plugin_enable(void *plugin_data) {
    (void)plugin_data;
    c_plugin_api->log(c_plugin_api->host, PMC_LOG_INFO, "c-abi fixture: on_enable called from C11");
}

static void c_plugin_disable(void *plugin_data) {
    (void)plugin_data;
    c_plugin_api->log(c_plugin_api->host, PMC_LOG_INFO, "c-abi fixture: on_disable called from C11");
}

static void c_plugin_unload(void *plugin_data) {
    (void)plugin_data;
    c_plugin_api->log(c_plugin_api->host, PMC_LOG_INFO, "c-abi fixture: on_unload called from C11");
}

static const pmc_plugin c_plugin = {
    sizeof(pmc_plugin),
    PMC_PLUGIN_ABI_VERSION,
    "c-abi",
    "1.0.0",
    "+MC",
    "C11 ABI acceptance fixture",
    &c_plugin_load,
    &c_plugin_enable,
    &c_plugin_disable,
    &c_plugin_unload,
};

PMC_PLUGIN_EXPORT const pmc_plugin *pmc_plugin_entry(void) {
    return &c_plugin;
}
