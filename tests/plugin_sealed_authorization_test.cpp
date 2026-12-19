// SPDX-License-Identifier: GPL-3.0-or-later
//
// Regression coverage for D1/D2/D6: sealed .pmcmod plugins must present a
// valid v2 signed marker matching mod.json and the current engine, load the
// module path signed for this host, and resolve dependencies only through
// sealed package-id/package-version identities. Development plugins keep
// runtime-name/descriptor-version dependencies, with no cross-fallback.
#include "pluginapi/plugin_host.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

int failures = 0;

void check(bool ok, const std::string& label) {
  if (!ok) {
    std::cerr << "FAIL: " << label << "\n";
    ++failures;
  }
}

std::string host_target() {
#if defined(__APPLE__)
#if defined(__aarch64__) || defined(__arm64__)
  return "macos-aarch64";
#elif defined(__x86_64__) || defined(_M_X64)
  return "macos-x86_64";
#endif
#elif defined(__linux__)
#if defined(__aarch64__) || defined(__arm64__)
  return "linux-aarch64";
#elif defined(__x86_64__) || defined(_M_X64)
  return "linux-x86_64";
#endif
#elif defined(_WIN32)
#if defined(_M_ARM64) || defined(__aarch64__)
  return "windows-aarch64";
#elif defined(_M_X64) || defined(__x86_64__)
  return "windows-x86_64";
#endif
#endif
  return "unsupported";
}

void write_file(const fs::path& path, const std::string& text) {
  fs::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << text;
  if (!out)
    throw std::runtime_error("cannot write " + path.string());
}

struct PackageSpec {
  std::string package_id = "org.test.core";
  std::string package_version = "2.4.0";
  std::string runtime_name = "greeter";
  std::string runtime_version = "1.0.0";
  std::string library = "server/{host}/greeter";
  std::string module = "server/{host}/greeter.so";
  std::string engine = ">=0.1.0 <1";
  std::string api = ">=1 <2";
  std::string signature = "signed";
  std::string marker_id_override;
  std::string marker_version_override;
  std::string marker_engine_override;
  std::string depends_json = "";
  bool write_marker = true;
  bool write_mod_json = true;
  bool unsafe_module = false;
  bool corrupt_module = false;
};

fs::path make_dir(const fs::path& root, const std::string& name, const fs::path& module,
                  const PackageSpec& spec) {
  const std::string host = host_target();
  auto replace_host = [&](std::string value) {
    const std::string needle = "{host}";
    for (std::size_t at = value.find(needle); at != std::string::npos;
         at = value.find(needle, at + host.size()))
      value.replace(at, needle.size(), host);
    return value;
  };
  const fs::path dir = root / name;
  fs::create_directories(dir);
  const std::string module_path = spec.unsafe_module ? "server/../evil.so" : replace_host(spec.module);
  const fs::path module_target = dir / replace_host(spec.module);
  fs::create_directories(module_target.parent_path());
  if (!spec.unsafe_module) {
    fs::copy_file(module, module_target, fs::copy_options::overwrite_existing);
    if (spec.corrupt_module)
      write_file(module_target, "not a loadable native module");
  }
  const std::string library = replace_host(spec.library);
  write_file(dir / "+mc-plugin.toml",
             "name = \"" + spec.runtime_name + "\"\nversion = \"" + spec.runtime_version +
                 "\"\napi = 1\nlibrary = \"" + library + "\"\n" + spec.depends_json);
  if (spec.write_mod_json) {
    std::string manifest =
        "{\"schema\":2,\"id\":\"" + spec.package_id + "\",\"name\":\"Sealed\",\"version\":\"" +
        spec.package_version + "\",\"server\":{\"api\":\"" + spec.api + "\",\"engine\":\"" +
        spec.engine + "\",\"targets\":{\"" + host + "\":{\"module\":\"" + module_path + "\"}}}";
    if (!spec.depends_json.empty()) {
      // Runtime manifest depends are for dev plugins; package dependencies are
      // supplied separately by the caller through package_depends.
    }
    manifest += "}";
    write_file(dir / "mod.json", manifest);
  }
  if (spec.write_marker) {
    write_file(dir / ".plusmc-verified",
               "{\"version\":2,\"id\":\"" +
                   (spec.marker_id_override.empty() ? spec.package_id
                                                    : spec.marker_id_override) +
                   "\",\"package_version\":\"" +
                   (spec.marker_version_override.empty() ? spec.package_version
                                                         : spec.marker_version_override) +
                   "\",\"archive_sha256\":\"" + std::string(64, 'a') +
                   "\",\"engine_range\":\"" +
                   (spec.marker_engine_override.empty() ? spec.engine
                                                        : spec.marker_engine_override) +
                   "\",\"signature\":\"" + spec.signature + "\"}\n");
  }
  return dir;
}

void write_package_depends(const fs::path& dir, const std::string& depends_json) {
  // Rewrite mod.json with the same identity fields plus package depends.
  std::ifstream in(dir / "mod.json");
  std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  if (!text.empty() && text.back() == '}')
    text.pop_back();
  text += ",\"depends\":" + depends_json + "}";
  write_file(dir / "mod.json", text);
}

} // namespace

int main(int argc, char** argv) {
  if (argc != 5) {
    std::cerr << "usage: plugin_sealed_authorization_test <greeter-module> <caretaker-module> "
                 "<enable-failure-module> <run-dir>\n";
    return 2;
  }
  const fs::path greeter = fs::absolute(argv[1]);
  const fs::path caretaker = fs::absolute(argv[2]);
  const fs::path enable_failure = fs::absolute(argv[3]);
  const fs::path root = fs::absolute(argv[4]);
  std::error_code ec;
  fs::remove_all(root, ec);
  fs::create_directories(root);

  try {
    // D1: a valid signed marker matching mod.json loads.
    {
      mc::plugins::Host host;
      const fs::path dir = make_dir(root / "valid", "core", greeter, PackageSpec{});
      std::string error;
      check(host.load_directory(dir.string(), &error), "valid sealed load call");
      check(host.plugin_count() == 1 && host.failed_count() == 0, "valid sealed loaded");
      check(host.loaded_plugins().size() == 1 &&
                host.loaded_plugins()[0].name == "greeter" &&
                host.loaded_plugins()[0].version == "1.0.0",
            "valid sealed runtime metadata");
      host.enable_all();
      check(host.loaded_plugins().size() == 1 && host.loaded_plugins()[0].enabled,
            "valid sealed enabled");
      host.unload_all();
    }

    // D6: marker validation runs on every sealed load; missing/unsigned/mismatched
    // markers and manifest identity mismatches are refused.
    {
      struct Bad {
        const char* label;
        PackageSpec spec;
      };
      std::vector<Bad> cases;
      {
        PackageSpec spec;
        spec.write_marker = false;
        cases.push_back({"missing marker", spec});
      }
      {
        PackageSpec spec;
        spec.write_mod_json = false;
        cases.push_back({"marker without mod.json", spec});
      }
      {
        PackageSpec spec;
        spec.signature = "unsigned";
        cases.push_back({"unsigned marker", spec});
      }
      {
        PackageSpec spec;
        spec.marker_id_override = "org.test.other";
        cases.push_back({"marker id mismatch", spec});
      }
      {
        PackageSpec spec;
        spec.marker_version_override = "9.9.9";
        cases.push_back({"marker version mismatch", spec});
      }
      {
        PackageSpec spec;
        spec.marker_engine_override = ">=2 <3";
        cases.push_back({"marker engine mismatch", spec});
      }
      {
        PackageSpec spec;
        spec.engine = ">=99 <100";
        spec.marker_engine_override = ">=99 <100";
        cases.push_back({"engine range rejects current engine", spec});
      }
      {
        PackageSpec spec;
        spec.unsafe_module = true;
        cases.push_back({"unsafe signed module path", spec});
      }
      {
        PackageSpec spec;
        spec.library = "server/foreign/greeter";
        cases.push_back({"foreign runtime library", spec});
      }
      {
        PackageSpec spec;
        spec.library = "/server/absolute/greeter";
        cases.push_back({"absolute runtime library", spec});
      }
      {
        PackageSpec spec;
        spec.corrupt_module = true;
        cases.push_back({"failed sealed module load", spec});
      }
      for (std::size_t i = 0; i < cases.size(); ++i) {
        mc::plugins::Host host;
        const fs::path dir = make_dir(root / ("bad-" + std::to_string(i)), "pkg",
                                      greeter, cases[i].spec);
        std::string error;
        check(host.load_directory(dir.string(), &error), std::string(cases[i].label) + " call");
        check(host.plugin_count() == 0 && host.failed_count() == 1,
              std::string(cases[i].label) + " refused");
      }
    }

    // D2: one manifest may declare several server/<target>/ modules; the
    // runtime library must name the selected host target module, and the
    // sealed loader opens that host target's signed binary.
    {
      mc::plugins::Host host;
      const std::string target_host = host_target();
      const std::string other =
          target_host == "windows-x86_64" ? "linux-x86_64" : "windows-x86_64";
      PackageSpec spec;
      const fs::path dir = make_dir(root / "multi-target", "pkg", greeter, spec);
      std::ifstream in(dir / "mod.json");
      std::string manifest((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      const std::string marker =
          "\"targets\":{\"" + target_host + "\":{\"module\":\"server/" + target_host +
          "/greeter.so\"},\"" + other + "\":{\"module\":\"server/" + other +
          "/greeter.so\"}}";
      const std::size_t begin = manifest.find("\"targets\":");
      const std::size_t end = manifest.find("}}", begin) + 2;
      manifest.replace(begin, end - begin, marker);
      write_file(dir / "mod.json", manifest);
      std::string error;
      check(host.load_directory(dir.string(), &error), "multi-target load call");
      check(host.plugin_count() == 1 && host.failed_count() == 0,
            "multi-target host module loaded");
      host.unload_all();
    }
    {
      mc::plugins::Host host;
      PackageSpec spec;
      spec.library = "server/other/greeter";
      const fs::path dir = make_dir(root / "multi-target-foreign", "pkg", greeter, spec);
      std::string error;
      check(host.load_directory(dir.string(), &error), "foreign library load call");
      check(host.plugin_count() == 0 && host.failed_count() == 1,
            "foreign runtime library refused instead of silently remapped");
      host.unload_all();
    }
    {
      mc::plugins::Host host;
      const std::string target_host = host_target();
      const std::string other =
          target_host == "windows-x86_64" ? "linux-x86_64" : "windows-x86_64";
      PackageSpec spec;
      const fs::path dir = make_dir(root / "multi-target-bad-path", "pkg", greeter, spec);
      std::ifstream in(dir / "mod.json");
      std::string manifest((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      const std::string marker =
          "\"targets\":{\"" + target_host + "\":{\"module\":\"server/" + other +
          "/greeter.so\"}}";
      const std::size_t begin = manifest.find("\"targets\":");
      const std::size_t end = manifest.find("}}", begin) + 2;
      manifest.replace(begin, end - begin, marker);
      write_file(dir / "mod.json", manifest);
      std::string error;
      check(host.load_directory(dir.string(), &error), "foreign target path load call");
      check(host.plugin_count() == 0 && host.failed_count() == 1,
            "target module outside its server/<target>/ tree refused");
      host.unload_all();
    }

    // D1: sealed package dependencies use package id + package version from
    // mod.json/marker only, and are loaded dependency-first even when path
    // names sort dependent before core.
    {
      mc::plugins::Host host;
      PackageSpec core;
      core.package_id = "org.test.core";
      core.package_version = "2.4.0";
      core.runtime_name = "greeter";
      core.library = "server/{host}/greeter";
      core.module = "server/{host}/greeter.so";
      PackageSpec dependent;
      dependent.package_id = "org.test.dependent";
      dependent.package_version = "1.0.0";
      dependent.runtime_name = "caretaker";
      dependent.runtime_version = "1.0.0";
      dependent.library = "server/{host}/caretaker";
      dependent.module = "server/{host}/caretaker.so";
      const fs::path root_dep = root / "deps";
      make_dir(root_dep, "a-dependent", caretaker, dependent);
      const fs::path dependent_dir = root_dep / "a-dependent";
      // Runtime metdata already written; add signed package constraint.
      {
        std::ifstream in(dependent_dir / "mod.json");
        std::string manifest((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        // Skip adding depends_json into runtime manifest (it is not used for
        // sealed plugins); patch mod.json instead.
        write_package_depends(dependent_dir,
                              "[{\"id\":\"org.test.core\",\"range\":\">=2 <3\"}]");
        (void)manifest;
      }
      make_dir(root_dep, "b-core", greeter, core);
      std::string error;
      check(host.load_directory(root_dep.string(), &error), "sealed deps load call");
      const auto loaded = host.loaded_plugins();
      check(host.plugin_count() == 2 && host.failed_count() == 0, "sealed deps loaded");
      check(loaded.size() == 2 && loaded[0].name == "greeter" && loaded[1].name == "caretaker",
            "sealed dependency loaded first");
      host.unload_all();
    }
    {
      mc::plugins::Host host;
      PackageSpec dependent;
      dependent.package_id = "org.test.dependent";
      dependent.runtime_name = "caretaker";
      dependent.library = "server/{host}/caretaker";
      dependent.module = "server/{host}/caretaker.so";
      const fs::path root_dep = root / "deps-bad-range";
      const fs::path dir = make_dir(root_dep, "dependent", caretaker, dependent);
      write_package_depends(dir, "[{\"id\":\"org.test.core\",\"range\":\">=3\"}]");
      std::string error;
      check(host.load_directory(dir.string(), &error), "bad sealed range call");
      check(host.plugin_count() == 0 && host.failed_count() == 1,
            "missing sealed package refused");
    }
    {
      mc::plugins::Host host;
      PackageSpec core;
      core.package_id = "org.test.core";
      core.package_version = "2.4.0";
      const fs::path root_dep = root / "deps-core";
      make_dir(root_dep, "core", greeter, core);
      PackageSpec dependent;
      dependent.package_id = "org.test.dependent";
      dependent.runtime_name = "caretaker";
      dependent.library = "server/{host}/caretaker";
      dependent.module = "server/{host}/caretaker.so";
      const fs::path dep_dir = make_dir(root_dep, "dependent", caretaker, dependent);
      write_package_depends(dep_dir, "[{\"id\":\"org.test.core\",\"range\":\">=3\"}]");
      std::string error;
      check(host.load_directory((root_dep / "core").string(), &error), "core load");
      check(host.load_directory(dep_dir.string(), &error), "range mismatch call");
      check(host.plugin_count() == 1 && host.failed_count() == 1,
            "sealed package version range mismatch refused");
      host.unload_all();
    }

    // D4: sealed dependency resolution uses strict SemVer precedence for
    // prereleases and ignores build metadata on both sides of a range.
    {
      mc::plugins::Host host;
      const fs::path root_sem = root / "semver-deps";
      PackageSpec core;
      core.package_id = "org.test.semver.core";
      core.package_version = "2.0.0-rc.2+build.7";
      const fs::path core_dir = make_dir(root_sem, "core", greeter, core);
      PackageSpec dependent;
      dependent.package_id = "org.test.semver.dependent";
      dependent.runtime_name = "caretaker";
      dependent.library = "server/{host}/caretaker";
      dependent.module = "server/{host}/caretaker.so";
      const fs::path dep_dir = make_dir(root_sem, "dependent", caretaker, dependent);
      write_package_depends(
          dep_dir, "[{\"id\":\"org.test.semver.core\",\"range\":\">=2.0.0-rc.1 <2.0.0\"}]");
      std::string error;
      check(host.load_directory(core_dir.string(), &error), "semver core load");
      check(host.load_directory(dep_dir.string(), &error), "semver prerelease dep call");
      check(host.plugin_count() == 2 && host.failed_count() == 0,
            "prerelease and build metadata satisfy sealed dependency range");
      host.unload_all();
    }
    {
      mc::plugins::Host host;
      const fs::path root_sem = root / "semver-deps-build";
      PackageSpec core;
      core.package_id = "org.test.semver.core";
      core.package_version = "2.0.0-rc.2+build.7";
      const fs::path core_dir = make_dir(root_sem, "core", greeter, core);
      PackageSpec dependent;
      dependent.package_id = "org.test.semver.dependent";
      dependent.runtime_name = "caretaker";
      dependent.library = "server/{host}/caretaker";
      dependent.module = "server/{host}/caretaker.so";
      const fs::path dep_dir = make_dir(root_sem, "dependent", caretaker, dependent);
      write_package_depends(
          dep_dir, "[{\"id\":\"org.test.semver.core\",\"range\":\"=2.0.0-rc.2+different\"}]");
      std::string error;
      check(host.load_directory(core_dir.string(), &error), "semver build core load");
      check(host.load_directory(dep_dir.string(), &error), "semver build dep call");
      check(host.plugin_count() == 2 && host.failed_count() == 0,
            "build metadata ignored in sealed dependency equality");
      host.unload_all();
    }
    {
      mc::plugins::Host host;
      const fs::path root_sem = root / "semver-deps-refused";
      PackageSpec core;
      core.package_id = "org.test.semver.core";
      core.package_version = "2.0.0-rc.2+build.7";
      const fs::path core_dir = make_dir(root_sem, "core", greeter, core);
      PackageSpec dependent;
      dependent.package_id = "org.test.semver.dependent";
      dependent.runtime_name = "caretaker";
      dependent.library = "server/{host}/caretaker";
      dependent.module = "server/{host}/caretaker.so";
      const fs::path dep_dir = make_dir(root_sem, "dependent", caretaker, dependent);
      write_package_depends(
          dep_dir, "[{\"id\":\"org.test.semver.core\",\"range\":\">=2.0.0 <2.1.0\"}]");
      std::string error;
      check(host.load_directory(core_dir.string(), &error), "semver refused core load");
      check(host.load_directory(dep_dir.string(), &error), "semver released range dep call");
      check(host.plugin_count() == 1 && host.failed_count() == 1,
            "prerelease does not satisfy released sealed dependency range");
      host.unload_all();
    }

    // D1: no cross-fallback between sealed package identities and dev runtime
    // names.
    {
      mc::plugins::Host host;
      PackageSpec core;
      core.package_id = "org.test.core";
      core.package_version = "2.4.0";
      core.runtime_name = "greeter";
      const fs::path root_cross = root / "cross-a";
      const fs::path core_dir = make_dir(root_cross, "core", greeter, core);
      PackageSpec dev;
      dev.runtime_name = "caretaker";
      dev.library = "server/{host}/caretaker";
      dev.module = "server/{host}/caretaker.so";
      dev.write_marker = false;
      dev.write_mod_json = false;
      dev.depends_json = "depends = [\"greeter >=1\"]\n";
      const fs::path dev_dir = make_dir(root_cross, "dev", caretaker, dev);
      std::string error;
      check(host.load_directory((root_cross / "dev").string(), &error), "dev load no sealed");
      // Load dev first: it should load; sealed core afterwards must not satisfy
      // a later dev dependency created in the same load_directory call.
      host.unload_all();
      mc::plugins::Host host2;
      check(host2.load_directory(root_cross.string(), &error), "cross root call");
      check(host2.plugin_count() == 1 && host2.failed_count() == 1,
            "dev dependency does not fall back to sealed package");
      host2.unload_all();
      (void)core_dir;
      (void)dev_dir;
    }
    {
      mc::plugins::Host host;
      PackageSpec dev;
      dev.runtime_name = "greeter";
      dev.library = "server/{host}/greeter";
      dev.module = "server/{host}/greeter.so";
      dev.write_marker = false;
      dev.write_mod_json = false;
      const fs::path root_cross = root / "cross-b";
      make_dir(root_cross, "dev-greeter", greeter, dev);
      PackageSpec dependent;
      dependent.package_id = "greeter";
      dependent.package_version = "1.0.0";
      dependent.runtime_name = "caretaker";
      dependent.library = "server/{host}/caretaker";
      dependent.module = "server/{host}/caretaker.so";
      const fs::path dep_dir = make_dir(root_cross, "sealed-dep", caretaker, dependent);
      write_package_depends(dep_dir, "[{\"id\":\"greeter\",\"range\":\">=1\"}]");
      std::string error;
      check(host.load_directory(root_cross.string(), &error), "cross b call");
      check(host.plugin_count() == 1 && host.failed_count() == 1,
            "sealed dependency does not fall back to dev runtime name");
      host.unload_all();
    }

    // D1: duplicate runtime names and duplicate sealed package IDs refuse
    // the later candidate while the first valid package still loads.
    {
      mc::plugins::Host host;
      const fs::path root_dup = root / "dup-name";
      PackageSpec a;
      a.package_id = "org.test.dup.a";
      PackageSpec b;
      b.package_id = "org.test.dup.b";
      make_dir(root_dup, "a", greeter, a);
      make_dir(root_dup, "b", greeter, b);
      std::string error;
      check(host.load_directory(root_dup.string(), &error), "duplicate name load call");
      check(host.plugin_count() == 1 && host.failed_count() == 1,
            "duplicate runtime name refused one candidate");
      host.unload_all();
    }
    {
      mc::plugins::Host host;
      const fs::path root_dup = root / "dup-id";
      PackageSpec a;
      a.package_id = "org.test.dup";
      PackageSpec b;
      b.package_id = "org.test.dup";
      b.runtime_name = "caretaker";
      b.library = "server/{host}/caretaker";
      b.module = "server/{host}/caretaker.so";
      make_dir(root_dup, "a", greeter, a);
      make_dir(root_dup, "b", caretaker, b);
      std::string error;
      check(host.load_directory(root_dup.string(), &error), "duplicate id load call");
      check(host.plugin_count() == 1 && host.failed_count() == 1,
            "duplicate sealed package id refused");
      host.unload_all();
    }

    // D1: a sealed package that loads but fails activation must not satisfy a
    // sealed dependency; both the failing plugin and its dependent are refused.
    {
      mc::plugins::Host host;
      const fs::path root_fail = root / "sealed-enable-failure";
      PackageSpec failing;
      failing.package_id = "org.test.sealed.fail";
      failing.package_version = "1.0.0";
      failing.runtime_name = "enable-failure";
      failing.library = "server/{host}/enable-failure";
      failing.module = "server/{host}/enable-failure.so";
      const fs::path fail_dir = make_dir(root_fail, "a-fail", enable_failure, failing);
      PackageSpec dependent;
      dependent.package_id = "org.test.sealed.fail.dependent";
      dependent.package_version = "1.0.0";
      dependent.runtime_name = "caretaker";
      dependent.library = "server/{host}/caretaker";
      dependent.module = "server/{host}/caretaker.so";
      const fs::path dep_dir = make_dir(root_fail, "b-dependent", caretaker, dependent);
      write_package_depends(
          dep_dir, "[{\"id\":\"org.test.sealed.fail\",\"range\":\">=1 <2\"}]");
      std::string error;
      (void)fail_dir;
      check(host.load_directory(root_fail.string(), &error),
            "sealed enable-failure load call");
      check(host.plugin_count() == 2 && host.failed_count() == 0,
            "sealed enable-failure plugins load before activation");
      host.enable_all();
      check(host.plugin_count() == 0 && host.failed_count() == 2,
            "sealed failed activation refuses dependent and satisfies no dependency");
      host.unload_all();
    }

    // D6: reload revalidates the sealed marker and leaves the working plugin
    // in place when the marker is removed or tampered.
    {
      mc::plugins::Host host;
      const fs::path dir = make_dir(root / "reload", "core", greeter, PackageSpec{});
      std::string error;
      check(host.load_directory(dir.string(), &error), "reload initial load");
      host.enable_all();
      check(host.plugin_count() == 1, "reload initial plugin");
      fs::remove(dir / ".plusmc-verified");
      check(host.request_reload("greeter", &error), "reload request accepted");
      host.tick(1);
      check(host.plugin_count() == 1 && host.loaded_plugins().size() == 1 &&
                host.loaded_plugins()[0].name == "greeter",
            "reload refused after marker removed and kept original");
      host.unload_all();
    }
    // D6: reload rechecks the engine range. An engine range change in both
    // the signed-manifest copy and the sealed marker refuses the reload and
    // keeps the working plugin loaded.
    {
      mc::plugins::Host host;
      const fs::path dir = make_dir(root / "reload-engine", "core", greeter, PackageSpec{});
      std::string error;
      check(host.load_directory(dir.string(), &error), "reload engine initial load");
      host.enable_all();
      check(host.plugin_count() == 1, "reload engine initial plugin");
      for (const char* name : {"mod.json", ".plusmc-verified"}) {
        const fs::path path = dir / name;
        std::ifstream in(path, std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(in)),
                         std::istreambuf_iterator<char>());
        const std::string from = ">=0.1.0 <1";
        const std::string to = ">=2 <3";
        const std::size_t at = text.find(from);
        check(at != std::string::npos, std::string("engine range present in ") + name);
        if (at != std::string::npos)
          text.replace(at, from.size(), to);
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << text;
      }
      check(host.request_reload("greeter", &error), "reload engine request accepted");
      host.tick(1);
      check(host.plugin_count() == 1 && host.loaded_plugins().size() == 1 &&
                host.loaded_plugins()[0].name == "greeter" &&
                host.loaded_plugins()[0].version == "1.0.0",
            "reload refused after engine range change and kept original");
      host.unload_all();
    }
    // D1: reloading a sealed package while a loaded sealed dependent requires
    // it is refused, even if the candidate changes the package version, and
    // the original dependency instance remains active.
    {
      mc::plugins::Host host;
      const fs::path root_reload_dep = root / "reload-dependent";
      PackageSpec core;
      core.package_id = "org.test.reload.core";
      core.package_version = "2.4.0";
      const fs::path core_dir = make_dir(root_reload_dep, "b-core", greeter, core);
      PackageSpec dependent;
      dependent.package_id = "org.test.reload.dependent";
      dependent.package_version = "1.0.0";
      dependent.runtime_name = "caretaker";
      dependent.library = "server/{host}/caretaker";
      dependent.module = "server/{host}/caretaker.so";
      const fs::path dep_dir = make_dir(root_reload_dep, "a-dependent", caretaker, dependent);
      write_package_depends(
          dep_dir, "[{\"id\":\"org.test.reload.core\",\"range\":\">=2 <3\"}]");
      std::string error;
      check(host.load_directory(core_dir.string(), &error), "reload dependent core load");
      host.enable_all();
      check(host.plugin_count() == 1 && host.failed_count() == 0,
            "reload dependent core enabled");
      // Queue the reload before loading the dependent, so the refusal must be
      // rechecked when the queued lifecycle operation runs.
      check(host.request_reload("greeter", &error), "reload dependent request accepted");
      check(host.load_directory(dep_dir.string(), &error),
            "reload dependent later load");
      host.enable_all();
      check(host.plugin_count() == 2 && host.failed_count() == 0,
            "reload dependent loaded after queued request");
      for (const char* name : {"mod.json", ".plusmc-verified"}) {
        const fs::path path = core_dir / name;
        std::ifstream in(path, std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(in)),
                         std::istreambuf_iterator<char>());
        const std::size_t at = text.find("2.4.0");
        check(at != std::string::npos, std::string("core version present in ") + name);
        if (at != std::string::npos)
          text.replace(at, 5, "3.0.0");
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << text;
      }
      host.tick(1);
      const auto loaded = host.loaded_plugins();
      bool core_unchanged = false;
      bool dependent_present = false;
      for (const auto& plugin : loaded) {
        if (plugin.name == "greeter" && plugin.version == "1.0.0" && plugin.enabled)
          core_unchanged = true;
        if (plugin.name == "caretaker" && plugin.version == "1.0.0" && plugin.enabled)
          dependent_present = true;
      }
      check(host.plugin_count() == 2 && core_unchanged && dependent_present,
            "reload refused while sealed dependent loaded and original kept");
      std::string blocked_error;
      check(!host.request_reload("greeter", &blocked_error) &&
                blocked_error.find("depends on it") != std::string::npos,
            "reload request refused with loaded sealed dependent");
      host.unload_all();
    }
  } catch (const std::exception& e) {
    std::cerr << "FAIL: exception: " << e.what() << "\n";
    return 1;
  }

  if (failures != 0) {
    std::cerr << failures << " sealed authorization check(s) failed\n";
    return 1;
  }
  std::cout << "sealed plugin authorization checks passed\n";
  return 0;
}
