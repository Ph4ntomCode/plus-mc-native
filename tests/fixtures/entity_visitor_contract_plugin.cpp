// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/plugin.h"

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace {
struct Visits {
  std::vector<int32_t> ids;
  bool snapshots_valid = true;
};

void collect(void* opaque, const pmc_entity* entity) {
  auto& visits = *static_cast<Visits*>(opaque);
  if (entity == nullptr || entity->struct_size != sizeof(pmc_entity)) {
    visits.snapshots_valid = false;
    return;
  }
  visits.ids.push_back(entity->entity_id);
}

struct ThrowProbe {
  int calls = 0;
};

void throw_on_second(void* opaque, const pmc_entity*) {
  auto& probe = *static_cast<ThrowProbe*>(opaque);
  if (++probe.calls == 2)
    throw std::runtime_error("intentional entity visitor failure");
}

bool has_expected_ids(const Visits& visits) {
  return visits.snapshots_valid && visits.ids == std::vector<int32_t>{101, 102, 103};
}

struct State {
  const pmc_host_api* api;
};

int on_load(const pmc_host_api* api, void** plugin_data) {
  if (api == nullptr || api->entities == nullptr || api->host == nullptr)
    return 1;

  // A null callback is an invalid request, even when a world is available.
  if (api->entities(nullptr, &collect, nullptr) != -1 ||
      api->entities(api->host, nullptr, nullptr) != -1)
    return 2;

  // A complete traversal returns the number of successfully delivered
  // snapshots in lookup order.
  Visits complete;
  if (api->entities(api->host, &collect, &complete) != 3 || !has_expected_ids(complete))
    return 3;

  // A throwing callback is contained. Traversal stops on that callback, which
  // is excluded from the count because it did not complete normally.
  ThrowProbe probe;
  if (api->entities(api->host, &throw_on_second, &probe) != 1 || probe.calls != 2)
    return 4;

  // The failed traversal must not poison a later call through the same host API.
  Visits after_failure;
  if (api->entities(api->host, &collect, &after_failure) != 3 || !has_expected_ids(after_failure))
    return 5;
  *plugin_data = new State{api};
  return 0;
}

void on_enable(void* opaque) {
  auto* state = static_cast<State*>(opaque);
  const pmc_host_api* api = state != nullptr ? state->api : nullptr;
  if (api == nullptr || api->entities == nullptr || api->host == nullptr)
    throw std::runtime_error("missing host table during on_enable");

  // The test host makes its world lookup unavailable after on_load. No visitor
  // should run and the ABI must return its documented no-world result.
  Visits no_world;
  if (api->entities(api->host, &collect, &no_world) != -1 || !no_world.ids.empty())
    throw std::runtime_error("unavailable entity lookup did not fail safely");
}

void on_unload(void* opaque) {
  delete static_cast<State*>(opaque);
}

const pmc_plugin descriptor = {sizeof(pmc_plugin),
                               PMC_PLUGIN_ABI_VERSION,
                               "entity-visitor-contract",
                               "1.0.0",
                               "tests",
                               "Pins safe entity visitor error handling",
                               &on_load,
                               &on_enable,
                               nullptr,
                               &on_unload};
} // namespace

extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry(void) {
  return &descriptor;
}
