// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace mc::bridge {

struct JvmOptions {
  std::filesystem::path java_home;
  // The bridge bootstrap JAR (not the plugins directory).
  std::filesystem::path classpath;
  // Optional classes for the real headless Paper boot (compiled for JDK 25).
  // The file is exposed to the bridge loader as a system property; the Paper
  // server JAR itself is never on the application class path.
  std::filesystem::path paper_boot_jar;
  // When set, the JVM starts with `-Duser.dir` pointing here, so Paper's
  // relative paths (eula.txt, server.properties, world, logs) resolve inside
  // this directory and never in the host process's working directory. It must
  // be set before JVM creation: Java caches the default directory early.
  std::filesystem::path paper_data_dir;
};

// Metadata in the native planner's already-resolved enable order. The Java
// bridge currently records this plan but does not load the plugin class.
struct PluginDescriptor {
  std::string name;
  std::string version;
  std::string main_class;
  std::filesystem::path jar;
  bool paper = false;
};

struct PluginStatus {
  std::string name;
  std::string state;
  std::string reason;
};

// The runtime inputs for one Paper boot. `data_dir` is required and is passed
// to Paper as `--universe`, so Paper's `world/`, `plugins/`, `logs/` and
// `server.properties` never land in the host process's working directory.
// `plugins_dir` may be empty; when it is set, its JARs are copied into
// `data_dir/plugins/` before Paper initialises. Only one Paper boot is possible
// per JVM lifetime.
struct PaperBootOptions {
  std::filesystem::path server_jar;
  std::filesystem::path libraries;
  std::filesystem::path patch_dir;
  std::filesystem::path plugins_dir;
  std::filesystem::path data_dir;
};

// The most Paper pings that may wait at once: one on the worker and the rest
// queued. A ping past this bound fails at once with a "queue is full" error,
// so repeated status timeouts cannot pile work on the single JVM worker; the
// caller keeps its base MOTD.
inline constexpr std::size_t kMaxOutstandingPaperPings = 8;

// All JNI operations, including creation and destruction, run on one owned
// thread. ping() may be called concurrently; stop() drains accepted calls and
// rejects new ones. HotSpot permits only one JVM lifetime per process. When
// Paper was booted, stop() stops Paper first; Paper's idle non-daemon pools
// keep the JVM alive, so the host process exits instead of calling
// DestroyJavaVM. A second Paper boot is refused.
class JvmHost {
 public:
  JvmHost();
  ~JvmHost();
  JvmHost(const JvmHost&) = delete;
  JvmHost& operator=(const JvmHost&) = delete;

  bool start(const JvmOptions& options, std::string* error);
  bool ping(const std::string& input, std::string* reply, std::string* error);
  bool plan_plugins(const std::vector<PluginDescriptor>& plugins,
                    std::vector<PluginStatus>* results, std::string* error);
  // Boot the genuine Paper classes inside this JVM. `status` is the Java
  // bridge's machine-readable line, e.g. "paper:READY plugins=0 levels=3
  // listener=false ...". Fails when the bridge bootstrap has no Paper support
  // or when Paper does not reach readiness.
  bool boot_paper(const PaperBootOptions& options, std::string* status,
                  std::string* error);
  // Stop Paper without destroying the JVM. `stop()` also does this before its
  // teardown, so a caller only needs this to verify the Paper path separately.
  bool stop_paper(std::string* status, std::string* error);
  // Fire the real Paper server-list ping event with +MC's status values and
  // return the MOTD that loaded plugins left behind. Paper itself has no
  // listener, so the caller owns the network port. Fails unless `boot_paper`
  // succeeded and the bridge JAR carries the Paper ping entry point.
  // `timeout` bounds the wait, including the time the call sits in the queue:
  // a busy or stuck Paper never blocks a status reply. On timeout the call
  // returns false with a "timed out" error and the event may still complete in
  // the background; the caller keeps its base MOTD. A non-positive timeout
  // returns at once unless the answer is already waiting. A timed-out call
  // keeps its queue slot until the worker answers, so `max_outstanding`
  // (values below 1 count as 1) bounds pings that are running or queued; past
  // it this method returns false at once with a "queue is full" error and
  // sends nothing to the worker.
  bool paper_ping(const std::string& motd, int online, int max, int protocol,
                  const std::string& version, std::chrono::milliseconds timeout,
                  std::size_t max_outstanding,
                  std::string* motd_out, std::string* error);
  void stop();
  // Reports Java shutdown exceptions or a failed DestroyJavaVM. After a Paper
  // boot the JVM is left alive (Paper's pools do not stop), so this reports the
  // host teardown only. Repeated stop calls return the same result until
  // another start attempt.
  bool stop(std::string* error);
  bool running() const;
  static bool supported();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mc::bridge
