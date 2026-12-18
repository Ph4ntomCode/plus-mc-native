// SPDX-License-Identifier: GPL-3.0-or-later
// Executable benchmark for the native plugin event-dispatch path.  It loads
// the benchmark fixture through the real Host loader, warms up, times repeated
// Host::fire calls, and checks callback delivery through a plugin command.
#include "pluginapi/plugin.h"
#include "pluginapi/plugin_host.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

struct Result {
  unsigned listeners = 0;
  std::string events;
  unsigned target_callbacks = 0;
  std::vector<double> ns_per_event;
  unsigned long long callbacks = 0;
  bool cancelled = false;
  bool ordering_and_cancellation_verified = false;
  bool unload_verified = false;
};

void set_env(const char* name, const std::string& value) {
#if defined(_WIN32)
  _putenv_s(name, value.c_str());
#else
  setenv(name, value.c_str(), 1);
#endif
}

std::string json_escape(const std::string& text) {
  std::string out;
  for (const char c : text) {
    if (c == '\\' || c == '"')
      out += '\\';
    out += c;
  }
  return out;
}

unsigned long long command_count(mc::plugins::Host& host) {
  std::vector<std::string> replies;
  if (!host.dispatch_command("benchmark", {"bench-count"},
                             [&replies](const std::string& line) { replies.push_back(line); }) ||
      replies.size() != 1)
    throw std::runtime_error("benchmark count command was not handled");
  char* end = nullptr;
  const unsigned long long count = std::strtoull(replies[0].c_str(), &end, 10);
  if (end == replies[0].c_str() || *end != '\0')
    throw std::runtime_error("benchmark count command returned non-numeric data");
  return count;
}

Result run_case(const std::filesystem::path& module, unsigned listeners,
                const std::string& events, unsigned iterations, unsigned repeats,
                unsigned warmup) {
  const std::string suffix = std::to_string(
      static_cast<unsigned long long>(Clock::now().time_since_epoch().count()));
  const std::filesystem::path root =
      std::filesystem::temp_directory_path() / ("plusmc-native-dispatch-" + suffix);
  std::filesystem::create_directories(root);
  const std::filesystem::path copied = root / module.filename();
  std::filesystem::copy_file(module, copied, std::filesystem::copy_options::overwrite_existing);
  {
    std::ofstream manifest(root / "+mc-plugin.toml");
    if (!manifest)
      throw std::runtime_error("cannot create benchmark manifest");
    manifest << "name = \"native-dispatch-benchmark\"\n"
                "version = \"1.0.0\"\n"
                "api = 1\n"
                "library = \"native-dispatch-benchmark\"\n"
                "entry = \"pmc_plugin_entry\"\n";
  }
  set_env("PLUSMC_BENCH_LISTENERS", std::to_string(listeners));
  set_env("PLUSMC_BENCH_EVENTS", events);
  set_env("PLUSMC_BENCH_CANCEL", "0");
  mc::plugins::Host host;
  std::string error;
  if (!host.load_directory(root.string(), &error))
    throw std::runtime_error("benchmark plugin load failed: " + error);
  host.enable_all();
  // Dispatch must preserve registration order, continue after cancellation,
  // clear each listener's cancel field and ignore cancellation on an event
  // the caller marked noncancelable.
  const auto verify_dispatch = [&host](bool cancelable) {
    std::vector<std::string> replies;
    const bool cancelled = host.fire(
        PMC_EVENT_PLAYER_DEATH, nullptr, nullptr,
        [&replies](const std::string& line) { replies.push_back(line); }, cancelable);
    if (replies != std::vector<std::string>{"0:0", "1:0", "2:0"} || cancelled != cancelable)
      throw std::runtime_error("dispatch order/cancellation regression");
  };
  verify_dispatch(true);
  verify_dispatch(false);
  const std::string player = "benchmark";
  const std::string message = "dispatch";
  for (unsigned i = 0; i < warmup; ++i)
    host.fire(PMC_EVENT_PLAYER_CHAT, &player, &message, {}, true);
  const unsigned long long before = command_count(host);
  std::vector<double> samples;
  samples.reserve(repeats);
  bool cancelled = false;
  for (unsigned repeat = 0; repeat < repeats; ++repeat) {
    const auto start = Clock::now();
    for (unsigned i = 0; i < iterations; ++i)
      cancelled = host.fire(PMC_EVENT_PLAYER_CHAT, &player, &message, {}, true);
    const auto elapsed = std::chrono::duration<double, std::nano>(Clock::now() - start).count();
    samples.push_back(elapsed / static_cast<double>(iterations));
  }
  const unsigned long long after = command_count(host);
  unsigned event_kinds = 1;
  unsigned target_index = 0;
  bool target_found = false;
  std::size_t start = 0;
  while (start <= events.size()) {
    const std::size_t end = events.find(',', start);
    const std::string token = events.substr(start, end == std::string::npos ? end : end - start);
    if (!token.empty()) {
      if (std::stoul(token) == PMC_EVENT_PLAYER_CHAT && !target_found) {
        target_index = event_kinds - 1;
        target_found = true;
      }
      ++event_kinds;
    }
    if (end == std::string::npos)
      break;
    start = end + 1;
  }
  if (event_kinds > 0)
    --event_kinds;
  Result result;
  result.listeners = listeners;
  result.events = events;
  result.target_callbacks = target_found && target_index < listeners
                                ? (listeners - 1 - target_index) / event_kinds + 1
                                : 0;
  result.ns_per_event = std::move(samples);
  result.callbacks = after - before;
  result.cancelled = cancelled;
  result.ordering_and_cancellation_verified = true;
  const unsigned long long expected = static_cast<unsigned long long>(result.target_callbacks) *
                                      iterations * repeats;
  if (result.callbacks != expected)
    throw std::runtime_error("benchmark callback count mismatch: expected " +
                             std::to_string(expected) + ", got " +
                             std::to_string(result.callbacks));
  if (result.cancelled)
    throw std::runtime_error("uncancelled benchmark listener unexpectedly cancelled an event");
  host.unload_all();
  std::vector<std::string> replies_after_unload;
  if (host.fire(PMC_EVENT_PLAYER_DEATH, nullptr, nullptr,
                [&replies_after_unload](const std::string& line) {
                  replies_after_unload.push_back(line);
                }, true) || !replies_after_unload.empty() ||
      host.dispatch_command("benchmark", {"bench-count"}, [](const std::string&) {}))
    throw std::runtime_error("unloaded benchmark plugin retained a callback or command");
  result.unload_verified = true;
  std::error_code ignored;
  std::filesystem::remove_all(root, ignored);
  return result;
}

void write_result(std::ostream& out, const Result& result) {
  std::vector<double> sorted = result.ns_per_event;
  std::sort(sorted.begin(), sorted.end());
  const double median = sorted.size() % 2 == 0
                            ? (sorted[sorted.size() / 2 - 1] + sorted[sorted.size() / 2]) / 2
                            : sorted[sorted.size() / 2];
  const double p95 = sorted[static_cast<std::size_t>(std::ceil(0.95 * sorted.size())) - 1];
  out << "{\"listeners\":" << result.listeners << ",\"events\":\""
      << json_escape(result.events) << "\",\"target_callbacks\":"
      << result.target_callbacks << ",\"callbacks\":" << result.callbacks
      << ",\"cancelled\":" << (result.cancelled ? "true" : "false")
      << ",\"ordering_and_cancellation_verified\":"
      << (result.ordering_and_cancellation_verified ? "true" : "false")
      << ",\"unload_verified\":" << (result.unload_verified ? "true" : "false")
      << ",\"median_ns_per_event\":" << median
      << ",\"p95_ns_per_event\":" << p95 << ",\"samples_ns_per_event\":[";
  for (std::size_t i = 0; i < result.ns_per_event.size(); ++i) {
    if (i != 0)
      out << ',';
    out << result.ns_per_event[i];
  }
  out << "]}";
}

} // namespace

int main(int argc, char** argv) {
  if (argc < 3 || argc > 6) {
    std::cerr << "usage: native_dispatch_benchmark <module> <output.json> "
                 "[iterations] [repeats] [warmup]\n";
    return 2;
  }
  try {
    const std::filesystem::path module(argv[1]);
    const std::filesystem::path output(argv[2]);
    const unsigned iterations = argc > 3 ? static_cast<unsigned>(std::stoul(argv[3])) : 100000;
    const unsigned repeats = argc > 4 ? static_cast<unsigned>(std::stoul(argv[4])) : 10;
    const unsigned warmup = argc > 5 ? static_cast<unsigned>(std::stoul(argv[5])) : 1000;
    if (iterations == 0 || repeats == 0)
      throw std::runtime_error("iterations and repeats must be positive");
    const std::vector<std::pair<unsigned, std::string>> cases = {
        {1, "10"}, {8, "10"}, {64, "10"}, {256, "10"},
        {1, "1,2,3,10,11,12,20,21,30,40"},
        {8, "1,2,3,10,11,12,20,21,30,40"},
        {64, "1,2,3,10,11,12,20,21,30,40"},
        {256, "1,2,3,10,11,12,20,21,30,40"}};
    std::ofstream file(output);
    if (!file)
      throw std::runtime_error("cannot open benchmark output: " + output.string());
    file << "{\"iterations\":" << iterations << ",\"repeats\":" << repeats
         << ",\"warmup\":" << warmup
         << ",\"median_method\":\"middle-or-average\",\"p95_method\":\"nearest-rank\""
         << ",\"cases\":[\n";
    for (std::size_t i = 0; i < cases.size(); ++i) {
      if (i != 0)
        file << ",\n";
      write_result(file, run_case(module, cases[i].first, cases[i].second, iterations, repeats,
                                  warmup));
    }
    file << "\n]}\n";
    std::cout << "PASS: native dispatch benchmark written to " << output << "\n";
  } catch (const std::exception& error) {
    std::cerr << "FAIL: " << error.what() << "\n";
    return 1;
  }
  return 0;
}
