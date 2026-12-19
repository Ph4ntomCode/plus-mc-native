/* C11 consumer built outside the server build from the public header alone. */
#include "pluginapi/plugin.h"
#include <stdio.h>
#include <string.h>

static const pmc_host_api *host_api;

static int32_t floor_cell(double value) {
    int32_t result = (int32_t)value;
    return result - (value < (double)result);
}

static void command(void *opaque, pmc_command *request) {
    pmc_player player = {0};
    char before[256], after[256], response[512];
    const char *state;
    int32_t x, y, z;
    (void)opaque;
    if (request == NULL || request->player == NULL) return;
    player.struct_size = sizeof(player);
    if (host_api->player_get(host_api->host, request->player, &player) != 0) {
        host_api->reply(host_api->host, request->reply, "c-toolchain player lookup failed");
        return;
    }
    x = floor_cell(player.x) + 1;
    y = floor_cell(player.y) + 2;
    z = floor_cell(player.z);
    if (host_api->world_block(host_api->host, x, y, z, before, sizeof(before)) != 0) {
        host_api->reply(host_api->host, request->reply, "c-toolchain initial read failed");
        return;
    }
    state = strcmp(before, "minecraft:stone") == 0 ? "minecraft:diamond_block" : "minecraft:stone";
    if (host_api->world_set_block(host_api->host, x, y, z, state) != 0 ||
        host_api->world_block(host_api->host, x, y, z, after, sizeof(after)) != 0 ||
        strcmp(after, state) != 0) {
        host_api->reply(host_api->host, request->reply, "c-toolchain write/readback failed");
        return;
    }
    (void)snprintf(response, sizeof(response), "c-toolchain wrote %d %d %d %s", x, y, z, after);
    host_api->reply(host_api->host, request->reply, response);
}

static int load(const pmc_host_api *api, void **plugin_data) {
    host_api = api;
    *plugin_data = NULL;
    if (api->command(api->host, "c-toolchain", "/c-toolchain", &command, NULL) != 0) return 1;
    api->log(api->host, PMC_LOG_INFO, "c-toolchain on_load");
    return 0;
}
static void enable(void *opaque) {
    (void)opaque;
    host_api->log(host_api->host, PMC_LOG_INFO, "c-toolchain on_enable");
}
static void disable(void *opaque) {
    (void)opaque;
    host_api->log(host_api->host, PMC_LOG_INFO, "c-toolchain on_disable");
}
static void unload(void *opaque) {
    (void)opaque;
    host_api->log(host_api->host, PMC_LOG_INFO, "c-toolchain on_unload");
}
static const pmc_plugin plugin = {
    sizeof(pmc_plugin), PMC_PLUGIN_ABI_VERSION, "c-toolchain", "1.0.0", "+MC",
    "Separate compiler C11 gameplay fixture", &load, &enable, &disable, &unload
};
PMC_PLUGIN_EXPORT const pmc_plugin *pmc_plugin_entry(void) { return &plugin; }
