// SPDX-License-Identifier: GPL-3.0-or-later
//
// docs/PAPER_100_PLAN.md: boot the genuine Paper classes from +MC's own
// JvmHost, not from a standalone driver. This tool is the probe host for the
// `paper-motd-live` status gate: it starts the bridge JVM, boots Paper headless
// inside it, serves a +MC status port fed by Paper's server-list ping event,
// holds long enough for an external socket check, and stops Paper through its
// own save path. Paper's idle pools keep the JVM alive, so the host process
// exits instead of destroying it.
//
//   plusmc-paper-host --java-home H --bridge-jar J --paper-boot-jar P \
//       --server-jar S --libraries L --patch-dir D --data-dir W \
//       [--plugins DIR] [--status-port N] [--ping-timeout-ms N] \
//       [--ping-queue-cap N] [--hold-ms N]
//
// The Paper server JAR is never on the application class path: the bridge
// loader receives the small `paper-boot` JAR, and Paper's own classes load in
// the child-first loader that `EmbeddedPaper` creates.

#include "bridge/jvm_host.h"
#include "net/tcp_server.h"
#include "server/status.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

namespace {

struct Args {
  std::string java_home;
  std::string bridge_jar;
  std::string paper_boot_jar;
  std::string server_jar;
  std::string libraries;
  std::string patch_dir;
  std::string plugins_dir;
  std::string data_dir;
  int status_port = 0;
  bool status_enabled = false;
  // Upper bound on one Paper ping round trip, so a stalled Paper cannot hold a
  // status reply open. On expiry the reply keeps the base MOTD.
  long ping_timeout_ms = 2000;
  // Upper bound on pings that are on the JVM worker or queued. Past it the
  // reply keeps the base MOTD at once, so repeated timeouts cannot pile work.
  long ping_queue_cap = static_cast<long>(mc::bridge::kMaxOutstandingPaperPings);
  long hold_ms = 3000;
};

void usage() {
  std::cerr << "usage: plusmc-paper-host --java-home H --bridge-jar J "
               "--paper-boot-jar P --server-jar S --libraries L --patch-dir D "
               "--data-dir W [--plugins DIR] [--status-port N] "
               "[--ping-timeout-ms N] [--ping-queue-cap N] [--hold-ms N]\n";
}

bool parse(int argc, char** argv, Args* args, std::string* error) {
  for (int index = 1; index < argc; ++index) {
    const std::string flag = argv[index];
    auto next = [&](std::string* value) {
      if (index + 1 >= argc) {
        *error = flag + " needs a value";
        return false;
      }
      *value = argv[++index];
      return true;
    };
    if (flag == "--java-home") {
      if (!next(&args->java_home))
        return false;
    } else if (flag == "--bridge-jar") {
      if (!next(&args->bridge_jar))
        return false;
    } else if (flag == "--paper-boot-jar") {
      if (!next(&args->paper_boot_jar))
        return false;
    } else if (flag == "--server-jar") {
      if (!next(&args->server_jar))
        return false;
    } else if (flag == "--libraries") {
      if (!next(&args->libraries))
        return false;
    } else if (flag == "--patch-dir") {
      if (!next(&args->patch_dir))
        return false;
    } else if (flag == "--plugins") {
      if (!next(&args->plugins_dir))
        return false;
    } else if (flag == "--data-dir") {
      if (!next(&args->data_dir))
        return false;
    } else if (flag == "--status-port") {
      std::string value;
      if (!next(&value))
        return false;
      try {
        const long port = std::stol(value);
        if (port < 0 || port > 65535)
          throw std::out_of_range(value);
        args->status_port = static_cast<int>(port);
        args->status_enabled = true;
      } catch (...) {
        *error = "invalid --status-port: " + value;
        return false;
      }
    } else if (flag == "--ping-timeout-ms") {
      std::string value;
      if (!next(&value))
        return false;
      try {
        args->ping_timeout_ms = std::stol(value);
      } catch (...) {
        *error = "invalid --ping-timeout-ms: " + value;
        return false;
      }
    } else if (flag == "--ping-queue-cap") {
      std::string value;
      if (!next(&value))
        return false;
      try {
        args->ping_queue_cap = std::stol(value);
      } catch (...) {
        *error = "invalid --ping-queue-cap: " + value;
        return false;
      }
    } else if (flag == "--hold-ms") {
      std::string value;
      if (!next(&value))
        return false;
      try {
        args->hold_ms = std::stol(value);
      } catch (...) {
        *error = "invalid --hold-ms: " + value;
        return false;
      }
    } else {
      *error = "unknown argument: " + flag;
      return false;
    }
  }
  if (args->java_home.empty() || args->bridge_jar.empty() || args->paper_boot_jar.empty() ||
      args->server_jar.empty() || args->libraries.empty() || args->patch_dir.empty() ||
      args->data_dir.empty()) {
    *error = "missing a required argument";
    return false;
  }
  if (args->hold_ms < 0 || args->hold_ms > 60'000) {
    *error = "--hold-ms must be between 0 and 60000";
    return false;
  }
  if (args->ping_timeout_ms < 1 || args->ping_timeout_ms > 60'000) {
    *error = "--ping-timeout-ms must be between 1 and 60000";
    return false;
  }
  if (args->ping_queue_cap < 1 || args->ping_queue_cap > 64) {
    *error = "--ping-queue-cap must be between 1 and 64";
    return false;
  }
  return true;
}

} // namespace

int main(int argc, char** argv) {
  Args args;
  std::string error;
  if (!parse(argc, argv, &args, &error)) {
    std::cerr << "plusmc-paper-host: " << error << "\n";
    usage();
    return 2;
  }

  mc::bridge::JvmHost host;
  mc::bridge::JvmOptions options;
  options.java_home = args.java_home;
  options.classpath = args.bridge_jar;
  options.paper_boot_jar = args.paper_boot_jar;
  options.paper_data_dir = args.data_dir;
  if (!host.start(options, &error)) {
    std::cerr << "plusmc-paper-host: JVM start failed: " << error << "\n";
    return 1;
  }

  mc::bridge::PaperBootOptions paper;
  paper.server_jar = args.server_jar;
  paper.libraries = args.libraries;
  paper.patch_dir = args.patch_dir;
  paper.plugins_dir = args.plugins_dir;
  paper.data_dir = args.data_dir;
  std::string status;
  if (!host.boot_paper(paper, &status, &error)) {
    std::cerr << "plusmc-paper-host: Paper boot failed: " << error << "\n";
    host.stop();
    return 1;
  }
  std::cout << "BRIDGE-PAPER-READY " << status << std::endl;

  // The status listener belongs to +MC, not to Paper. Its MOTD comes from the
  // real PaperServerListPingEvent, so an unmodified MOTD plugin changes what a
  // network client sees while Paper itself still owns no TCP port.
  mc::net::TcpServer status_server;
  if (args.status_enabled) {
    mc::server::StatusInfo info;
    info.version_name = "26.3";
    info.protocol = 777;
    info.motd = "plusmc-paper-host";
    info.max_players = 20;
    info.online_players = 0;
    // The hook owns its time limit and queue cap: a stalled Paper answers late
    // or not at all, the client gets the base MOTD, and the status thread is
    // never held forever.
    const auto ping_timeout = std::chrono::milliseconds(args.ping_timeout_ms);
    const auto ping_queue_cap = static_cast<std::size_t>(args.ping_queue_cap);
    mc::server::StatusMotdProvider motd_provider = [&host, ping_timeout, ping_queue_cap](
                                                       const mc::server::StatusInfo& info) {
      std::string motd;
      std::string ping_error;
      if (!host.paper_ping(info.motd, info.online_players, info.max_players, info.protocol,
                           info.version_name, ping_timeout, ping_queue_cap, &motd, &ping_error)) {
        std::cerr << "plusmc-paper-host: ping bridge failed: " << ping_error << "\n";
        return info.motd;
      }
      return motd;
    };
    mc::net::TcpServer::Options options;
    options.host = "127.0.0.1";
    options.port = static_cast<uint16_t>(args.status_port);
    options.handler = [info, motd_provider](mc::net::Connection& connection) {
      mc::server::run_status_session(connection, info, motd_provider);
    };
    if (!status_server.start(std::move(options))) {
      std::cerr << "plusmc-paper-host: status listener failed on port " << args.status_port << "\n";
      host.stop_paper(&status, &error);
      host.stop();
      return 1;
    }
    std::cout << "BRIDGE-STATUS-READY port=" << status_server.port()
              << " ping_timeout_ms=" << args.ping_timeout_ms
              << " ping_queue_cap=" << args.ping_queue_cap << std::endl;
    std::string probe;
    if (host.paper_ping("SENTINEL-MOTD-plusmc", 0, 20, 777, "26.3", ping_timeout, ping_queue_cap,
                        &probe, &error)) {
      std::cout << "BRIDGE-PING-PROBE changed=" << (probe != "SENTINEL-MOTD-plusmc")
                << " bytes=" << probe.size() << std::endl;
    } else {
      std::cerr << "plusmc-paper-host: ping probe failed: " << error << "\n";
    }
  }

  std::this_thread::sleep_for(std::chrono::milliseconds(args.hold_ms));

  if (args.status_enabled)
    status_server.shutdown();

  if (!host.stop_paper(&status, &error)) {
    std::cerr << "plusmc-paper-host: Paper stop failed: " << error << "\n";
    host.stop();
    return 1;
  }
  std::cout << "BRIDGE-PAPER-STOPPED " << status << std::endl;

  if (!host.stop(&error)) {
    std::cerr << "plusmc-paper-host: host teardown failed: " << error << "\n";
    return 1;
  }
  std::cout << "BRIDGE-JVM-STOPPED" << std::endl;
  return 0;
}
