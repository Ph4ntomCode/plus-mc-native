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

// One Paper plugin command's answer. `handled` is Paper's command-map result;
// `output` holds the chat lines the plugin sent to the command sender, in the
// order it sent them.
struct PaperCommandReply {
  bool handled = false;
  std::vector<std::string> output;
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
  // Fire Paper's real PlayerJoinEvent for a player +MC accepted. The bridge
  // places a real Paper ServerPlayer (CraftPlayer) with this name and UUID in
  // Paper's player list at the first world's spawn, so Paper's own online count
  // and plugin APIs see the player. The event runs on Paper's server thread and
  // `timeout` bounds the wait. On timeout the queued call still fires later;
  // the caller only loses the answer, and a join event for a player who has
  // already left can follow. Fails unless `boot_paper` succeeded and the bridge
  // JAR carries the Paper join entry point.
  bool paper_join(const std::string& name, const std::string& uuid,
                  std::chrono::milliseconds timeout, std::string* status,
                  std::string* error);
  // Remove a left +MC session's real Paper player. Paper's PlayerList.remove
  // fires its own PlayerQuitEvent and removes the player from the online list;
  // `status` is the bridge's "paper:LEAVE removed=true|false" line. It runs on
  // Paper's server thread and `timeout` bounds the wait. On timeout the queued
  // call still runs later; the caller only loses the answer. Fails unless
  // `boot_paper` succeeded and the bridge JAR carries the Paper quit entry
  // point.
  bool paper_leave(const std::string& name, const std::string& uuid,
                   std::chrono::milliseconds timeout, std::string* status,
                   std::string* error);
  // Run an unmodified Paper plugin command for a +MC player on Paper's server
  // thread. The sender is the session's real Paper CraftPlayer/ServerPlayer,
  // and `reply` receives the chat lines the plugin sent back. Fails unless
  // `boot_paper` succeeded and the bridge JAR carries the Paper command entry
  // point. `timeout` bounds the queue wait and the execution; on timeout the
  // queued call may still run and its answer is lost. The line is capped at
  // 4096 bytes before it crosses the JNI boundary.
  bool paper_command(const std::string& name, const std::string& uuid,
                     const std::string& line, std::chrono::milliseconds timeout,
                     PaperCommandReply* reply, std::string* error);
  // List the plugin command root names registered in Paper's command map. Each
  // name is lower-case and free of namespace aliases; vanilla wrapper commands
  // are skipped. Fails unless `boot_paper` succeeded and the bridge JAR carries
  // the Paper command-list entry point. `timeout` bounds the wait.
  bool paper_commands(std::chrono::milliseconds timeout,
                      std::vector<std::string>* names, std::string* error);
  // Ask Paper's real command map for tab completions for a +MC player's line.
  // The line has no leading slash and is capped at 4096 bytes. Paper runs the
  // plugin's suggestion handler on its server thread as the session's real
  // player. Fails unless `boot_paper` succeeded and the bridge JAR carries the
  // Paper suggestion entry point. `timeout` bounds the wait.
  bool paper_suggest(const std::string& name, const std::string& uuid,
                     const std::string& line, std::chrono::milliseconds timeout,
                     std::vector<std::string>* suggestions, std::string* error);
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
