// An ABI-prefix plugin whose descriptor physically ends immediately before the
// optional on_unload callback. The protected page catches a host that reads a
// callback beyond the size the descriptor advertises.
#include "pluginapi/plugin.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace {

struct TruncatedDescriptor {
  uint32_t struct_size;
  uint32_t abi_version;
  const char* name;
  const char* version;
  const char* author;
  const char* description;
  int (*on_load)(const pmc_host_api*, void**);
  void (*on_enable)(void*);
  void (*on_disable)(void*);
};

static_assert(sizeof(TruncatedDescriptor) == offsetof(pmc_plugin, on_unload));

const pmc_host_api* g_api = nullptr;

void log_line(const char* message) {
  g_api->log(g_api->host, PMC_LOG_INFO, message);
}

int plugin_load(const pmc_host_api* api, void** plugin_data) {
  g_api = api;
  *plugin_data = nullptr;
  log_line("truncated descriptor fixture: on_load called");
  return 0;
}

void plugin_enable(void*) {
  log_line("truncated descriptor fixture: on_enable called");
}

void plugin_disable(void*) {
  log_line("truncated descriptor fixture: on_disable called");
}

const pmc_plugin* make_descriptor(bool partial_tail = false) {
#if defined(_WIN32)
  SYSTEM_INFO info{};
  GetSystemInfo(&info);
  const std::size_t page_size = info.dwPageSize;
  void* mapping = VirtualAlloc(nullptr, page_size * 2, MEM_RESERVE | MEM_COMMIT,
                               PAGE_READWRITE);
  if (mapping == nullptr)
    return nullptr;
  DWORD previous = 0;
  auto* guard = static_cast<char*>(mapping) + page_size;
  if (!VirtualProtect(guard, page_size, PAGE_NOACCESS, &previous))
    return nullptr;
#else
  const long page = sysconf(_SC_PAGESIZE);
  if (page <= 0)
    return nullptr;
  const std::size_t page_size = static_cast<std::size_t>(page);
  void* mapping = mmap(nullptr, page_size * 2, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (mapping == MAP_FAILED)
    return nullptr;
  auto* guard = static_cast<char*>(mapping) + page_size;
  if (mprotect(guard, page_size, PROT_NONE) != 0)
    return nullptr;
#endif
  const std::size_t declared_size = sizeof(TruncatedDescriptor) + (partial_tail ? 1 : 0);
  auto* location = static_cast<char*>(mapping) + page_size - declared_size;
  const TruncatedDescriptor descriptor{
      static_cast<uint32_t>(declared_size),
      PMC_PLUGIN_ABI_VERSION,
      partial_tail ? "partial" : "truncated",
      "1.0.0",
      "+MC",
      "Test fixture: descriptor omits the optional on_unload tail.",
      &plugin_load,
      &plugin_enable,
      &plugin_disable,
  };
  // Copy bytes so the partial-tail variant may end at an unaligned guard-page
  // boundary without constructing an unaligned C++ descriptor object.
  std::memcpy(location, &descriptor, sizeof(descriptor));
  if (partial_tail)
    location[sizeof(descriptor)] = static_cast<char>(0xff);
  return reinterpret_cast<const pmc_plugin*>(location);
}

} // namespace

extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_truncated_plugin_entry(void) {
  static const pmc_plugin* descriptor = make_descriptor();
  return descriptor;
}

extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_partial_plugin_entry(void) {
  static const pmc_plugin* descriptor = make_descriptor(true);
  return descriptor;
}
