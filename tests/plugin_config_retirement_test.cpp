// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/plugin_host.h"

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <new>
#include <stdexcept>
#include <string>

namespace {
// Count live large C++ allocations rather than process RSS: allocators can
// retain freed pages, and that must not make a resource lifetime test flaky.
struct Allocation {
  void* pointer = nullptr;
  std::size_t bytes = 0;
};
Allocation large_allocations[128];
std::atomic_flag allocation_lock = ATOMIC_FLAG_INIT;
std::size_t live_large_bytes = 0;
void lock_allocations() {
  while (allocation_lock.test_and_set(std::memory_order_acquire)) {
  }
}
void unlock_allocations() {
  allocation_lock.clear(std::memory_order_release);
}
std::size_t retained_bytes() {
  lock_allocations();
  const auto bytes = live_large_bytes;
  unlock_allocations();
  return bytes;
}
void track(void* pointer, std::size_t bytes) {
  if (bytes < 128 * 1024)
    return;
  lock_allocations();
  for (auto& allocation : large_allocations) {
    if (allocation.pointer == nullptr) {
      allocation = {pointer, bytes};
      live_large_bytes += bytes;
      unlock_allocations();
      return;
    }
  }
  std::abort(); // More large allocations than the test permits.
}
void untrack(void* pointer) noexcept {
  lock_allocations();
  for (auto& allocation : large_allocations) {
    if (allocation.pointer == pointer && pointer != nullptr) {
      live_large_bytes -= allocation.bytes;
      allocation = {};
      break;
    }
  }
  unlock_allocations();
}
void require(bool condition, const std::string& message) {
  if (!condition)
    throw std::runtime_error(message);
}
} // namespace

void* operator new(std::size_t bytes) {
  void* pointer = std::malloc(bytes == 0 ? 1 : bytes);
  if (pointer == nullptr)
    throw std::bad_alloc();
  track(pointer, bytes);
  return pointer;
}
void* operator new[](std::size_t bytes) {
  return ::operator new(bytes);
}
void operator delete(void* pointer) noexcept {
  untrack(pointer);
  std::free(pointer);
}
void operator delete[](void* pointer) noexcept {
  ::operator delete(pointer);
}
void operator delete(void* pointer, std::size_t) noexcept {
  ::operator delete(pointer);
}
void operator delete[](void* pointer, std::size_t) noexcept {
  ::operator delete(pointer);
}

int main(int argc, char** argv) {
  if (argc != 3) {
    std::cerr << "usage: plugin_config_retirement_test <module> <run-dir>\n";
    return 2;
  }
  try {
    const std::filesystem::path module(argv[1]), root(argv[2]);
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);
    std::filesystem::copy_file(module, root / module.filename());
    {
      std::ofstream manifest(root / "+mc-plugin.toml");
      manifest << "name = \"config-retirement\"\nversion = \"1.0.0\"\napi = 1\n"
               << "library = \"" << module.stem().string() << "\"\n";
    }
    {
      mc::plugins::Host host;
      const auto baseline = retained_bytes();
      std::string error;
      require(host.load_directory(root.string(), &error), "cannot load config fixture: " + error);
      host.enable_all();
      require(host.plugin_count() == 1 && host.failed_count() == 0, "fixture did not load");
      require(retained_bytes() >= baseline + 2 * 256 * 1024,
              "allocation probe did not observe both config payloads");
      std::size_t reload_bound = 0;
      for (int iteration = 0; iteration != 5; ++iteration) {
        require(host.request_reload("config-retirement", &error), "reload refused: " + error);
        host.tick(static_cast<uint64_t>(iteration));
        require(host.plugin_count() == 1 && host.failed_count() == 0, "fixture reload failed");
        const auto retained = retained_bytes();
        if (iteration == 0)
          reload_bound = retained;
        require(retained <= reload_bound, "retired config payloads accumulated across reloads");
      }
      require(host.request_unload("config-retirement", &error), "unload refused: " + error);
      host.tick(6);
      require(host.plugin_count() == 0 && host.failed_count() == 0, "fixture unload failed");
      require(retained_bytes() <= baseline, "unloaded config payloads survived in retired owners");
      const auto marker = root / "data" / "borrowed-value-valid-through-unload";
      std::ifstream markers(marker);
      std::string line;
      unsigned unloads = 0;
      while (std::getline(markers, line))
        unloads += line == "valid";
      require(unloads == 6, "borrowed config pointer expired before lifecycle cleanup");
      host.unload_all();
    }
    // The host and its loaded module are destroyed before the directory is
    // removed; Windows refuses to delete a loaded DLL.
    std::filesystem::remove_all(root);
    std::cout << "PASS: repeated native reloads released config payloads after lifecycle cleanup\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "FAIL: " << error.what() << '\n';
    return 1;
  }
}
