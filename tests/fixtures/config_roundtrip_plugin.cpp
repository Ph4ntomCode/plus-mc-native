// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/plugin.h"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace {
constexpr const char* kValue = "hash # quote \" slash \\\nline";
std::string read_file(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

int on_load(const pmc_host_api* api, void**) {
  const char* legacy = api->config_json(api->host, "/legacy.dot");
  const char* seed = api->config_json(api->host, "/seed/value");
  if ((legacy &&
       (std::string(legacy) != "42" || api->config_int(api->host, "legacy.dot", 0) != 42)) ||
      (seed && std::string(seed) != "1.25"))
    return 1;
  const char* persisted_nul = api->config_json(api->host, "/nul");
  if (persisted_nul && (std::string(persisted_nul) != R"("a\u0000b")" ||
                        api->config_string(api->host, "nul") != nullptr))
    return 1;
  const char* persisted = api->config_json(api->host, "/nested/items/2/a~1b");
  if (persisted && std::string(persisted) != "9223372036854775807")
    return 1;
  const char* current = api->config_string(api->host, "special");
  if (current == nullptr) {
    if (api->config_set_string(api->host, "special", kValue) != PMC_CONFIG_OK)
      return 1;
    current = api->config_string(api->host, "special");
  }
  if (current == nullptr)
    return 1;

  // String pointers are promised to remain valid until unload, even when the
  // same key is replaced. Also prove rejected setter calls leave both live
  // state and the persisted file unchanged.
  const char* retained = current;
  const std::string replacement = "replacement #2";
  if (api->config_set_string(api->host, "special", replacement.c_str()) != PMC_CONFIG_OK ||
      std::string(retained) != kValue)
    return 1;
  current = api->config_string(api->host, "special");
  if (current == nullptr || replacement != current)
    return 1;

  const char* data = api->data_dir(api->host);
  if (data == nullptr)
    return 1;
  const bool json_format = std::filesystem::exists(std::filesystem::path(data) / "config.json");
  const std::filesystem::path config_path =
      std::filesystem::path(data) / (json_format ? "config.json" : "config.toml");
  const std::string before_invalid_calls = read_file(config_path);
  if (before_invalid_calls.empty() ||
      api->config_set_string(api->host, "invalid key", "must not persist") != PMC_CONFIG_INVALID ||
      api->config_set_string(api->host, "special", nullptr) != PMC_CONFIG_INVALID ||
      api->config_set_bool(api->host, "special", 2) != PMC_CONFIG_INVALID)
    return 1;
  current = api->config_string(api->host, "special");
  if (current == nullptr || replacement != current ||
      read_file(config_path) != before_invalid_calls)
    return 1;

  if (api->config_set_string(api->host, "special", kValue) != PMC_CONFIG_OK)
    return 1;
  current = api->config_string(api->host, "special");
  if (current == nullptr || std::string(current) != kValue)
    return 1;

  // Exercise replacement of an existing config.toml on both the first and
  // subsequent host starts, including Windows' atomic-replace path.
  if (api->config_set_int(api->host, "write_probe", 7) != PMC_CONFIG_OK)
    return 1;
  const char* original_json = api->config_json(api->host, "");
  if (!original_json)
    return 1;
  const std::string original_snapshot(original_json);
  if (api->config_set_json(
          api->host, "/nested",
          "{\"items\":[true,1.25,{\"a/b\":9223372036854775807}],\"~key\":\"kept\"}") !=
          PMC_CONFIG_OK ||
      std::string(original_json) != original_snapshot ||
      std::string(api->config_json(api->host, "/nested/items/2/a~1b")) != "9223372036854775807" ||
      std::string(api->config_json(api->host, "/nested/~0key")) != "\"kept\"")
    return 1;
  const std::string before_invalid_json = read_file(config_path);
  if (api->config_set_json(api->host, "/missing/child", "1") != PMC_CONFIG_INVALID ||
      api->config_set_json(api->host, "/nested/items/01", "1") != PMC_CONFIG_INVALID ||
      api->config_set_json(api->host, "/nested", "{\"x\":1,\"x\":2}") != PMC_CONFIG_INVALID ||
      api->config_set_json(api->host, "", "[]") != PMC_CONFIG_INVALID ||
      read_file(config_path) != before_invalid_json)
    return 1;
  if (api->config_set_json(api->host, "/optional", "null") !=
      (json_format ? PMC_CONFIG_OK : PMC_CONFIG_INVALID))
    return 1;
  if (api->config_set_json(api->host, "/nul", R"("a\u0000b")") != PMC_CONFIG_OK ||
      std::string(api->config_json(api->host, "/nul")) != R"("a\u0000b")" ||
      api->config_string(api->host, "nul") != nullptr)
    return 1;
  // Force the final rename to fail and prove the published tree stays intact.
  const auto saved_path = std::filesystem::path(data) / "config.saved";
  std::filesystem::rename(config_path, saved_path);
  std::filesystem::create_directory(config_path);
  const int failure = api->config_set_json(api->host, "/nested/~0key", "\"lost\"");
  const bool preserved = failure == PMC_CONFIG_IO &&
                         std::string(api->config_json(api->host, "/nested/~0key")) == "\"kept\"";
  std::filesystem::remove(config_path);
  std::filesystem::rename(saved_path, config_path);
  if (!preserved)
    return 1;
  const auto count_path = std::filesystem::path(data) / "load_count";
  int count = 0;
  {
    std::ifstream input(count_path);
    input >> count;
  }
  {
    std::ofstream output(count_path);
    output << count + 1;
  }
  std::ofstream marker(std::filesystem::path(data) / "observed.bin",
                       std::ios::binary | std::ios::trunc);
  marker.write(current, static_cast<std::streamsize>(std::string(current).size()));
  return marker ? 0 : 1;
}

const pmc_plugin kPlugin = {sizeof(pmc_plugin),
                            PMC_PLUGIN_ABI_VERSION,
                            "config-roundtrip",
                            "1.0.0",
                            "PlusMC tests",
                            "Config escaping round-trip fixture",
                            on_load,
                            nullptr,
                            nullptr,
                            nullptr};
} // namespace

extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry(void) {
  return &kPlugin;
}
