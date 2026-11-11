// SPDX-License-Identifier: GPL-3.0-or-later
//
// `plusmc-client`: the Phase 14A native headless probe. It is a normal C++
// executable linked against the engine's protocol code; no JVM is started or
// embedded.

#include "headless_client.h"

#include <charconv>
#include <cstdint>
#include <iostream>
#include <string>
#include <string_view>

namespace {

void usage(const char* program) {
  std::cout << "Usage: " << program << " [options]\n"
            << "\n"
            << "Join a plusmc 777 server with a native C++ headless client.\n"
            << "\n"
            << "Options:\n"
            << "  --host <host>       Server address (default 127.0.0.1)\n"
            << "  --port <port>       Server port (default 25565)\n"
            << "  --name <name>       Offline player name, 1..16 bytes (default NativeClient)\n"
            << "  --chat <message>    Message to send and wait for (default "
               "\"hello from plusmc-client\")\n"
            << "  --no-chat           Join and move without sending chat\n"
            << "  --timeout <ms>      Socket receive timeout, 1000..120000 (default 30000)\n"
            << "  --json              Print one machine-readable report\n"
            << "  --help              Show this help\n";
}

bool parse_int(std::string_view text, int minimum, int maximum, int* out) {
  int value = 0;
  const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
  if (result.ec != std::errc() || result.ptr != text.data() + text.size())
    return false;
  if (value < minimum || value > maximum)
    return false;
  *out = value;
  return true;
}

std::string json_escape(std::string_view text) {
  std::string out;
  out.reserve(text.size() + 8);
  for (const char c : text) {
    const unsigned char byte = static_cast<unsigned char>(c);
    switch (c) {
    case '"':
      out += "\\\"";
      break;
    case '\\':
      out += "\\\\";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    case '\t':
      out += "\\t";
      break;
    default:
      if (byte < 0x20) {
        constexpr char kHex[] = "0123456789abcdef";
        out += "\\u00";
        out += kHex[byte >> 4];
        out += kHex[byte & 0x0F];
      } else {
        out += c;
      }
    }
  }
  return out;
}

void print_json(const mc::client::HeadlessSummary& summary) {
  std::cout << "{\"ok\":" << (summary.ok ? "true" : "false")
            << ",\"protocol\":" << summary.protocol
            << ",\"name\":\"" << json_escape(summary.name) << "\""
            << ",\"compression\":" << summary.compression
            << ",\"brand\":\"" << json_escape(summary.brand) << "\""
            << ",\"registries\":" << summary.registries
            << ",\"tag_bytes\":" << summary.tag_bytes
            << ",\"joined\":" << (summary.joined ? "true" : "false")
            << ",\"entity_id\":" << summary.entity_id
            << ",\"view_distance\":" << summary.view_distance
            << ",\"chunks\":" << summary.chunks
            << ",\"batch_count\":" << summary.batch_count
            << ",\"first_chunk\":[" << summary.first_chunk_x << ","
            << summary.first_chunk_z << "]"
            << ",\"entities\":" << summary.entity_packets
            << ",\"inventory_slots\":" << summary.inventory_slots
            << ",\"system_chats\":" << summary.system_chats
            << ",\"chat_echo\":" << (summary.chat_echo ? "true" : "false")
            << ",\"jvm\":false"
            << ",\"elapsed_ms\":" << summary.elapsed_ms;
  if (!summary.error.empty())
    std::cout << ",\"error\":\"" << json_escape(summary.error) << "\"";
  std::cout << "}\n";
}

void print_human(const mc::client::HeadlessSummary& summary) {
  if (!summary.ok) {
    std::cerr << "plusmc-client: " << summary.error << "\n";
    return;
  }
  std::cout << "plusmc-client: native C++ session, protocol " << summary.protocol
            << ", no JVM\n";
  std::cout << "login: name=" << summary.name;
  if (summary.compression >= 0)
    std::cout << " compression=" << summary.compression;
  std::cout << "\n";
  std::cout << "configuration: brand=" << (summary.brand.empty() ? "(none)" : summary.brand)
            << " registries=" << summary.registries
            << " tags=" << summary.tag_bytes << " bytes\n";
  std::cout << "play: entity=" << summary.entity_id
            << " view_distance=" << summary.view_distance
            << " chunks=" << summary.chunks
            << " batch=" << summary.batch_count
            << " first_chunk=(" << summary.first_chunk_x << "," << summary.first_chunk_z
            << ")\n";
  if (summary.inventory_slots >= 0)
    std::cout << "inventory: " << summary.inventory_slots << " slots\n";
  if (summary.system_chats > 0)
    std::cout << "chat: " << summary.system_chats << " system message(s)"
              << (summary.chat_echo ? ", echo confirmed" : "") << "\n";
  std::cout << "done in " << summary.elapsed_ms << " ms\n";
}

} // namespace

int main(int argc, char** argv) {
  mc::client::HeadlessOptions options;
  bool json = false;

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    auto next = [&](std::string_view option) -> std::string_view {
      if (i + 1 >= argc) {
        std::cerr << "plusmc-client: " << option << " needs a value\n";
        return {};
      }
      return argv[++i];
    };

    if (arg == "--help" || arg == "-h") {
      usage(argv[0]);
      return 0;
    } else if (arg == "--json") {
      json = true;
    } else if (arg == "--no-chat") {
      options.chat.clear();
    } else if (arg == "--host") {
      const std::string_view value = next("--host");
      if (value.empty()) {
        std::cerr << "plusmc-client: --host needs a non-empty value\n";
        return 2;
      }
      options.host.assign(value);
    } else if (arg == "--port") {
      const std::string_view value = next("--port");
      int port = 0;
      if (!parse_int(value, 1, 65535, &port)) {
        std::cerr << "plusmc-client: --port must be 1..65535\n";
        return 2;
      }
      options.port = static_cast<uint16_t>(port);
    } else if (arg == "--name") {
      const std::string_view value = next("--name");
      if (value.empty() || value.size() > 16) {
        std::cerr << "plusmc-client: --name must be 1..16 UTF-8 bytes\n";
        return 2;
      }
      options.name.assign(value);
    } else if (arg == "--chat") {
      const std::string_view value = next("--chat");
      if (value.size() > 256) {
        std::cerr << "plusmc-client: --chat must be at most 256 UTF-8 bytes\n";
        return 2;
      }
      options.chat.assign(value);
    } else if (arg == "--timeout") {
      const std::string_view value = next("--timeout");
      if (!parse_int(value, 1000, 120000, &options.timeout_ms)) {
        std::cerr << "plusmc-client: --timeout must be 1000..120000 ms\n";
        return 2;
      }
    } else {
      std::cerr << "plusmc-client: unknown option " << arg << "\n";
      usage(argv[0]);
      return 2;
    }
  }

  mc::client::HeadlessSummary summary;
  const int status = mc::client::run_headless(options, &summary);
  if (json)
    print_json(summary);
  else
    print_human(summary);
  return status;
}
