// SPDX-License-Identifier: GPL-3.0-or-later
// Each case runs in a separate process: HotSpot cannot create a second JVM
// after DestroyJavaVM, even when the first JVM shut down successfully.
#include "bridge/jvm_host.h"

#include <atomic>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
using mc::bridge::JvmHost;
using mc::bridge::JvmOptions;
using mc::bridge::PluginDescriptor;
using mc::bridge::PluginStatus;

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

void expect_ping(JvmHost& host, const std::string& input) {
    std::string reply, error;
    const bool ok = host.ping(input, &reply, &error);
    require(ok, "ping failed: " + error);
    require(reply == "plusmc-bridge:" + input, "Java ping corrupted its payload");
}

void expect_stopped(JvmHost& host) {
    require(!host.running(), "stopped host still reports running");
    std::string reply, error;
    require(!host.ping("after-stop", &reply, &error), "stopped host accepted ping");
    require(!error.empty(), "stopped host omitted its failure diagnostic");
}

void start(JvmHost& host, const JvmOptions& options) {
    std::string error;
    const bool ok = host.start(options, &error);
    require(ok, "start failed: " + error);
    require(host.running(), "started host does not report running");
}

void success(const JvmOptions& options) {
    JvmHost host;
    expect_stopped(host);
    start(host, options);
    expect_ping(host, "");
    expect_ping(host, "ready");
    expect_ping(host, "spaces, quotes '\" and \\ backslashes");
    expect_ping(host, "caf\xc3\xa9 \xe4\xb8\xad\xe6\x96\x87 \xf0\x9f\x8c\x8d");
    expect_ping(host, std::string("embedded\0nul", 12));
    expect_ping(host, std::string(128 * 1024, 'x'));

    // A second host must not try to create another JVM or disturb the first.
    JvmHost other;
    std::string error;
    require(!other.start(options, &error), "second live JVM was accepted");
    require(!error.empty(), "second JVM refusal omitted its diagnostic");
    expect_ping(host, "first-still-alive");

    std::atomic<int> failures{0};
    std::vector<std::thread> callers;
    for (int thread = 0; thread < 8; ++thread) {
        callers.emplace_back([&, thread] {
            for (int call = 0; call < 128; ++call) {
                const auto input = std::to_string(thread) + ":" + std::to_string(call);
                std::string reply, why;
                if (!host.ping(input, &reply, &why) || reply != "plusmc-bridge:" + input)
                    ++failures;
            }
        });
    }
    for (auto& caller : callers) caller.join();
    require(failures == 0, "concurrent pings failed or received another call's reply");

    // The native host forwards the planner's order and Java's per-entry
    // status. Missing fixture JARs must fail in place without corrupting the
    // UTF-8 metadata transfer or the plan result ordering.
    const std::vector<PluginDescriptor> plugins{
        {"paper-\xe6\x8f\x92\xe4\xbb\xb6", "1.0", "example.PaperMain",
         "/plugins/\xe7\xba\xb8.jar", true},
        {"bukkit-second", "2.0", "", "/plugins/second.jar", false}};
    std::vector<PluginStatus> statuses;
    std::string plan_error;
    require(host.plan_plugins(plugins, &statuses, &plan_error),
            "plugin plan handoff failed: " + plan_error);
    require(statuses.size() == 2, "plugin plan handoff changed its row count");
    require(statuses[0].name == plugins[0].name && statuses[0].state == "FAILED",
            "missing Paper JAR was not reported as failed in the same JNI position");
    require(statuses[0].reason.find("not a readable regular file") != std::string::npos,
            "missing Paper JAR lost its Java-side diagnostic");
    require(statuses[1].name == plugins[1].name && statuses[1].state == "FAILED",
            "invalid plugin row was not reported in its original position");
    require(statuses[1].reason == "plugin main class is empty",
            "invalid plugin row lost its Java-side diagnostic");
    statuses.clear();
    require(!host.plan_plugins({}, &statuses, &plan_error),
            "Java runtime accepted a second plugin plan");
    require(plan_error.find("already received") != std::string::npos,
            "second-plan failure lost its cause: " + plan_error);
    expect_ping(host, "after-plugin-plan-failure");

    host.stop();
    host.stop();
    expect_stopped(host);
    error.clear();
    require(!host.start(options, &error), "destroyed JVM was recreated");
    require(!error.empty(), "JVM restart refusal omitted its diagnostic");
    error.clear();
    require(!other.start(options, &error), "another host recreated a destroyed JVM");
    require(!error.empty(), "cross-host restart refusal omitted its diagnostic");
}

void stop_race(const JvmOptions& options) {
    JvmHost host;
    start(host, options);
    std::atomic<int> ready{0}, completed{0}, failures{0};
    std::atomic<bool> go{false};
    std::vector<std::thread> callers;
    for (int thread = 0; thread < 12; ++thread) {
        callers.emplace_back([&, thread] {
            ++ready;
            while (!go.load()) std::this_thread::yield();
            for (int call = 0; call < 64; ++call) {
                const auto input = std::to_string(thread) + ":" + std::to_string(call);
                std::string reply, why;
                const bool ok = host.ping(input, &reply, &why);
                if ((ok && reply != "plusmc-bridge:" + input) || (!ok && why.empty()))
                    ++failures;
                ++completed;
            }
        });
    }
    while (ready != 12) std::this_thread::yield();
    go = true;
    while (completed < 12) std::this_thread::yield();
    // Two concurrent shutdown callers must not race to join the same thread.
    std::thread stopper([&] { host.stop(); });
    host.stop();
    stopper.join();
    for (auto& caller : callers) caller.join();
    require(completed == 12 * 64, "shutdown stranded a queued request");
    require(failures == 0, "shutdown produced corrupt replies or silent refusals");
    expect_stopped(host);
}

void start_failure(const JvmOptions& options, const std::string& diagnostic) {
    JvmHost host;
    std::string error;
    require(!host.start(options, &error), "invalid JVM/bootstrap was accepted");
    require(!error.empty(), "startup failure omitted its diagnostic");
    require(diagnostic.empty() || error.find(diagnostic) != std::string::npos,
            "startup diagnostic lost its cause: " + error);
    host.stop();
    host.stop();
    expect_stopped(host);
}

void ping_failure(const JvmOptions& options) {
    JvmHost host;
    start(host, options);
    std::string reply, error;
    require(!host.ping("throw", &reply, &error), "Java ping exception was ignored");
    require(error.find("fixture-ping-failure") != std::string::npos,
            "Java ping exception lost its cause: " + error);
    expect_ping(host, "after-exception");
    host.stop();
    expect_stopped(host);
}

void shutdown_failure(const JvmOptions& options) {
    JvmHost host;
    start(host, options);
    expect_ping(host, "before-shutdown");
    std::string error;
    require(!host.stop(&error), "Java shutdown exception was ignored");
    require(error.find("fixture-shutdown-failure") != std::string::npos,
            "Java shutdown exception lost its cause: " + error);
    const auto first = error;
    error.clear();
    require(!host.stop(&error), "repeated shutdown forgot its failure");
    require(error == first, "repeated shutdown changed its failure diagnostic");
    expect_stopped(host);
}
} // namespace

int main(int argc, char** argv) {
    try {
        require(argc >= 2, "usage: bridge-jvm-host-test <case> [jdk-home classpath [diagnostic]]");
        const std::string name = argv[1];
        if (name == "stub") {
            require(!JvmHost::supported(), "stub test requires JVM-disabled build");
            start_failure({}, "");
        } else {
            require(argc >= 4, "JVM case requires jdk-home and classpath");
            require(JvmHost::supported(), "JVM case requires JVM-enabled build");
            const JvmOptions options{argv[2], argv[3]};
            if (name == "success") success(options);
            else if (name == "stop-race") stop_race(options);
            else if (name == "start-failure") start_failure(options, argc > 4 ? argv[4] : "");
            else if (name == "ping-failure") ping_failure(options);
            else if (name == "shutdown-failure") shutdown_failure(options);
            else throw std::runtime_error("unknown case: " + name);
        }
        std::cout << "PASS " << name << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}
