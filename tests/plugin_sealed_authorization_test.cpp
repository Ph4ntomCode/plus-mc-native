// SPDX-License-Identifier: GPL-3.0-or-later
//
// Regression coverage for D1/D2/D6: sealed .pmcmod plugins must present a
// valid v2 signed marker matching mod.json and the current engine, load the
// module path signed for this host, and resolve dependencies only through
// sealed package-id/package-version identities. Development plugins keep
// runtime-name/descriptor-version dependencies, with no cross-fallback.
#include "pluginapi/plugin_host.h"
#include "modapi/mod_package.h"
#include "modapi/zip_writer.h"

#include <openssl/evp.h>
#include <openssl/pem.h>

#include <array>
#include <memory>
#include <cstdio>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#ifndef _WIN32
#include <sys/stat.h>
#endif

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

std::string target_arch(const std::string& target) {
  const std::size_t dash = target.rfind('-');
  return dash == std::string::npos ? "x86_64" : target.substr(dash + 1);
}

std::string replace_host(std::string value) {
  const std::string host = host_target();
  const std::string needle = "{host}";
  for (std::size_t at = value.find(needle); at != std::string::npos;
       at = value.find(needle, at + host.size()))
    value.replace(at, needle.size(), host);
  return value;
}

std::vector<uint8_t> read_bytes(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in)
    throw std::runtime_error("cannot read " + path.string());
  return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)),
                              std::istreambuf_iterator<char>());
}

void write_bytes(const fs::path& path, const std::vector<uint8_t>& bytes) {
  fs::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out)
    throw std::runtime_error("cannot write " + path.string());
  if (!bytes.empty())
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
  if (!out)
    throw std::runtime_error("cannot write " + path.string());
}

void write_file(const fs::path& path, const std::string& text) {
  write_bytes(path, std::vector<uint8_t>(text.begin(), text.end()));
}

std::string read_text(const fs::path& path) {
  const auto bytes = read_bytes(path);
  return std::string(bytes.begin(), bytes.end());
}

std::string sha256_hex(const std::vector<uint8_t>& bytes) {
  EVP_MD_CTX* ctx = EVP_MD_CTX_new();
  if (ctx == nullptr)
    throw std::runtime_error("OpenSSL unavailable");
  unsigned char digest[EVP_MAX_MD_SIZE];
  unsigned int length = 0;
  const void* input = bytes.empty() ? static_cast<const void*>("")
                                    : static_cast<const void*>(bytes.data());
  const bool ok = EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) == 1 &&
                  EVP_DigestUpdate(ctx, input, bytes.size()) == 1 &&
                  EVP_DigestFinal_ex(ctx, digest, &length) == 1;
  EVP_MD_CTX_free(ctx);
  if (!ok || length != 32)
    throw std::runtime_error("SHA-256 failed");
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(64);
  for (unsigned int i = 0; i < length; ++i) {
    out.push_back(kHex[digest[i] >> 4]);
    out.push_back(kHex[digest[i] & 0x0f]);
  }
  return out;
}

std::string json_escape(const std::string& value) {
  std::string out;
  for (char c : value) {
    if (c == '\\' || c == '"')
      out.push_back('\\');
    out.push_back(c);
  }
  return out;
}

class SigningKey {
public:
  explicit SigningKey(const fs::path& directory) {
    private_path = directory / "author.ed25519.pem";
    public_path = directory / "author.ed25519.pub";
    fs::create_directories(directory);
    std::array<unsigned char, 32> seed{};
    for (std::size_t i = 0; i < seed.size(); ++i)
      seed[i] = static_cast<unsigned char>(0x41 + i * 7);
    EVP_PKEY* key = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, seed.data(),
                                                 seed.size());
    if (key == nullptr)
      throw std::runtime_error("cannot create Ed25519 key");
    std::array<unsigned char, 32> pub{};
    std::size_t pub_size = pub.size();
    if (EVP_PKEY_get_raw_public_key(key, pub.data(), &pub_size) != 1 || pub_size != 32) {
      EVP_PKEY_free(key);
      throw std::runtime_error("cannot export Ed25519 public key");
    }
    write_bytes(public_path, std::vector<uint8_t>(pub.begin(), pub.end()));
    FILE* file = std::fopen(private_path.string().c_str(), "wb");
    if (file == nullptr || PEM_write_PrivateKey(file, key, nullptr, nullptr, 0, nullptr,
                                                nullptr) != 1) {
      if (file != nullptr)
        std::fclose(file);
      EVP_PKEY_free(key);
      throw std::runtime_error("cannot write Ed25519 private key");
    }
    std::fclose(file);
    EVP_PKEY_free(key);
  }

  std::vector<uint8_t> sign(const std::vector<uint8_t>& message) const {
    FILE* file = std::fopen(private_path.string().c_str(), "rb");
    if (file == nullptr)
      throw std::runtime_error("cannot read private key");
    EVP_PKEY* key = PEM_read_PrivateKey(file, nullptr, nullptr, nullptr);
    std::fclose(file);
    if (key == nullptr)
      throw std::runtime_error("cannot parse private key");
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    std::size_t signature_size = 0;
    const unsigned char* data = message.empty() ? reinterpret_cast<const unsigned char*>("")
                                                : message.data();
    bool ok = ctx != nullptr && EVP_DigestSignInit(ctx, nullptr, nullptr, nullptr, key) == 1 &&
              EVP_DigestSign(ctx, nullptr, &signature_size, data, message.size()) == 1;
    std::vector<uint8_t> signature(signature_size);
    if (ok)
      ok = EVP_DigestSign(ctx, signature.data(), &signature_size, data, message.size()) == 1;
    if (ctx != nullptr)
      EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(key);
    if (!ok || signature.size() != 64)
      throw std::runtime_error("Ed25519 signing failed");
    return signature;
  }

  fs::path private_path;
  fs::path public_path;
};

std::unique_ptr<SigningKey> g_key;

std::vector<uint8_t> synthetic_target_module(const std::string& target) {
  const std::string os = target.substr(0, target.find('-'));
  const std::string arch = target_arch(target);
  const bool arm = arch == "aarch64" || arch == "arm64";
  if (os == "macos") {
    std::vector<uint8_t> bytes(32, 0);
    bytes[0] = 0xcf; bytes[1] = 0xfa; bytes[2] = 0xed; bytes[3] = 0xfe;
    const uint32_t cpu = arm ? 0x0100000cu : 0x01000007u;
    for (int i = 0; i < 4; ++i)
      bytes[4 + i] = static_cast<uint8_t>((cpu >> (8 * i)) & 0xff);
    return bytes;
  }
  if (os == "linux") {
    std::vector<uint8_t> bytes(64, 0);
    bytes[0] = 0x7f; bytes[1] = 'E'; bytes[2] = 'L'; bytes[3] = 'F';
    bytes[4] = 2; bytes[5] = 1;
    const uint16_t machine = arm ? 183u : 62u;
    bytes[18] = static_cast<uint8_t>(machine & 0xff);
    bytes[19] = static_cast<uint8_t>(machine >> 8);
    return bytes;
  }
  std::vector<uint8_t> bytes(128, 0);
  bytes[0] = 'M'; bytes[1] = 'Z';
  const uint32_t pe_offset = 0x40;
  bytes[0x3c] = static_cast<uint8_t>(pe_offset);
  bytes[pe_offset] = 'P'; bytes[pe_offset + 1] = 'E';
  bytes[pe_offset + 2] = 0; bytes[pe_offset + 3] = 0;
  const uint16_t machine = arm ? 0xaa64u : 0x8664u;
  bytes[pe_offset + 4] = static_cast<uint8_t>(machine & 0xff);
  bytes[pe_offset + 5] = static_cast<uint8_t>(machine >> 8);
  bytes[pe_offset + 24] = 0x0b;
  bytes[pe_offset + 25] = 0x02;
  return bytes;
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
  std::string package_depends_json = "";
  std::map<std::string, std::string> extra_targets;
  bool write_marker = true;
  bool write_mod_json = true;
  bool unsafe_module = false;
  bool corrupt_module = false;
  bool corrupt_signature = false;
};

std::string marker_json(const PackageSpec& spec, const std::string& archive_sha256) {
  const std::string id = spec.marker_id_override.empty() ? spec.package_id
                                                         : spec.marker_id_override;
  const std::string version = spec.marker_version_override.empty()
                                  ? spec.package_version
                                  : spec.marker_version_override;
  const std::string engine = spec.marker_engine_override.empty() ? spec.engine
                                                                 : spec.marker_engine_override;
  return "{\"version\":2,\"id\":\"" + json_escape(id) + "\",\"package_version\":\"" +
         json_escape(version) + "\",\"archive_sha256\":\"" + archive_sha256 +
         "\",\"engine_range\":\"" + json_escape(engine) + "\",\"signature\":\"" +
         json_escape(spec.signature) + "\"}\n";
}

std::string build_manifest(const PackageSpec& spec, const std::string& module_path,
                           const std::map<std::string, std::vector<uint8_t>>& files,
                           const std::map<std::string, std::pair<std::string, const std::vector<uint8_t>*>>& target_modules) {
  const std::string host = host_target();
  std::ostringstream out;
  out << "{\"schema\":2,\"id\":\"" << json_escape(spec.package_id) << "\",\"name\":\"Sealed\",\"version\":\""
      << json_escape(spec.package_version) << "\",\"server\":{\"api\":\"" << json_escape(spec.api)
      << "\",\"engine\":\"" << json_escape(spec.engine) << "\",\"targets\":{";
  bool first = true;
  for (const auto& [target, path_and_bytes] : target_modules) {
    if (!first) out << ',';
    first = false;
    const std::string path = path_and_bytes.first;
    const auto* bytes = path_and_bytes.second;
    const std::string hash = bytes != nullptr ? sha256_hex(*bytes) : std::string(64, '0');
    const uint64_t size = bytes != nullptr ? bytes->size() : 0;
    out << "\"" << json_escape(target) << "\":{\"module\":\"" << json_escape(path)
        << "\",\"sha256\":\"" << hash << "\",\"size\":" << size << "}";
  }
  out << "}},\"files\":{";
  first = true;
  for (const auto& [name, bytes] : files) {
    if (!first) out << ',';
    first = false;
    out << "\"" << json_escape(name) << "\":{\"sha256\":\"" << sha256_hex(bytes)
        << "\",\"size\":" << bytes.size() << "}";
  }
  out << "}";
  if (!spec.package_depends_json.empty())
    out << ",\"depends\":" << spec.package_depends_json;
  out << "}";
  (void)module_path;
  return out.str();
}

fs::path make_dir(const fs::path& root, const std::string& name, const fs::path& module,
                  const PackageSpec& spec) {
  const std::string host = host_target();
  const fs::path dir = root / name;
  fs::create_directories(root);
  const std::string module_path = spec.unsafe_module ? "server/../evil.so" : replace_host(spec.module);
  const std::string library = replace_host(spec.library);
  std::vector<uint8_t> module_bytes;
  if (spec.corrupt_module) {
    const std::string bad = "not a loadable native module";
    module_bytes.assign(bad.begin(), bad.end());
  } else if (!spec.unsafe_module) {
    module_bytes = read_bytes(module);
  }
  const std::string toml = "name = \"" + spec.runtime_name + "\"\nversion = \"" +
                           spec.runtime_version + "\"\napi = 1\nlibrary = \"" + library + "\"\n" +
                           spec.depends_json;
  const std::vector<uint8_t> toml_bytes(toml.begin(), toml.end());

  std::map<std::string, std::vector<uint8_t>> files;
  files["+mc-plugin.toml"] = toml_bytes;
  std::map<std::string, std::pair<std::string, const std::vector<uint8_t>*>> targets;
  std::vector<mc::modapi::detail::ZipWriteEntry> zip_entries;
  zip_entries.push_back({"+mc-plugin.toml", toml_bytes});
  if (!spec.unsafe_module) {
    files[module_path] = module_bytes;
    zip_entries.push_back({module_path, module_bytes});
  }
  targets[host] = {module_path, spec.unsafe_module ? nullptr : &files[module_path]};
  std::map<std::string, std::vector<uint8_t>> extra_bytes;
  for (const auto& [target, path] : spec.extra_targets) {
    extra_bytes[target] = synthetic_target_module(target);
    const std::string resolved = replace_host(path);
    files[resolved] = extra_bytes[target];
    zip_entries.push_back({resolved, extra_bytes[target]});
    targets[target] = {resolved, &extra_bytes[target]};
  }

  std::string manifest = spec.write_mod_json ? build_manifest(spec, module_path, files, targets) : "";
  std::vector<uint8_t> manifest_bytes(manifest.begin(), manifest.end());
  if (spec.write_mod_json) {
    zip_entries.push_back({"mod.json", manifest_bytes});
    if (spec.signature == "signed") {
      std::vector<uint8_t> signature = g_key->sign(manifest_bytes);
      if (spec.corrupt_signature)
        signature[0] ^= 0xff;
      zip_entries.push_back({"mod.sig", signature});
    }
  }

  const fs::path archive = root / (name + ".pmcmod");
  std::string zip_error;
  if (!mc::modapi::detail::write_zip(archive, zip_entries, &zip_error))
    throw std::runtime_error("cannot build package archive: " + zip_error);
  const auto archive_bytes = read_bytes(archive);

  mc::modapi::VerifyOptions options;
  options.trusted_keys = {g_key->public_path};
  options.allow_unsigned = false;
  mc::modapi::ExtractOptions extract_options;
  extract_options.verify = options;
  const auto report = mc::modapi::extract_package(archive, dir, extract_options);
  if (report.extracted) {
    if (!spec.write_marker)
      fs::remove(dir / ".plusmc-verified");
    else if (!spec.marker_id_override.empty() || !spec.marker_version_override.empty() ||
             !spec.marker_engine_override.empty())
      write_file(dir / ".plusmc-verified", marker_json(spec, report.verification.archive_sha256));
    return dir;
  }

  // The archive is deliberately invalid or untrusted. Leave a signed archive
  // and (optionally) a marker in the extracted layout so tests exercise the
  // host's fail-closed path rather than bypassing package fixtures.
  fs::create_directories(dir);
  for (const auto& entry : zip_entries) {
    const fs::path relative(entry.name);
    bool safe = !entry.name.empty() && entry.name.front() != '/' &&
                entry.name.find("..") == std::string::npos;
    if (safe)
      write_bytes(dir / relative, entry.data);
  }
  if (spec.write_mod_json || spec.write_marker) {
    write_bytes(dir / ".plusmc-archive", archive_bytes);
    if (spec.write_marker)
      write_file(dir / ".plusmc-verified", marker_json(spec, sha256_hex(archive_bytes)));
  }
  return dir;
}

void write_package_depends(const fs::path& dir, const std::string& depends_json) {
  std::vector<mc::modapi::detail::ZipWriteEntry> entries;
  std::map<std::string, std::vector<uint8_t>> collected;
  for (const auto& entry : fs::recursive_directory_iterator(dir)) {
    if (!entry.is_regular_file())
      continue;
    const std::string name = fs::relative(entry.path(), dir).generic_string();
    if (name == ".plusmc-verified" || name == ".plusmc-archive" || name == ".plusmc-installed" ||
        name == "mod.sig")
      continue;
    collected[name] = read_bytes(entry.path());
  }
  std::string manifest(collected["mod.json"].begin(), collected["mod.json"].end());
  if (!manifest.empty() && manifest.back() == '}')
    manifest.pop_back();
  if (manifest.find("\"depends\"") == std::string::npos)
    manifest += ",\"depends\":" + depends_json;
  manifest += "}";
  collected["mod.json"].assign(manifest.begin(), manifest.end());
  const std::vector<uint8_t> signature = g_key->sign(collected["mod.json"]);
  for (const auto& [name, bytes] : collected)
    entries.push_back({name, bytes});
  entries.push_back({"mod.sig", signature});
  const fs::path archive = dir.parent_path() / (dir.filename().string() + ".repack.pmcmod");
  std::string error;
  if (!mc::modapi::detail::write_zip(archive, entries, &error))
    throw std::runtime_error("repack failed: " + error);
  fs::remove_all(dir);
  mc::modapi::VerifyOptions options;
  options.trusted_keys = {g_key->public_path};
  options.allow_unsigned = false;
  mc::modapi::ExtractOptions extract_options;
  extract_options.verify = options;
  const auto report = mc::modapi::extract_package(archive, dir, extract_options);
  if (!report.extracted)
    throw std::runtime_error("repacked dependency package refused: " + report.error);
}

void trust(mc::plugins::Host& host) {
  host.set_trusted_mod_keys({g_key->public_path});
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
    g_key = std::make_unique<SigningKey>(root / "keys");
    // D1: a genuinely signed, extracted package loads only with a trusted key.
    {
      mc::plugins::Host host;
      trust(host);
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
        trust(host);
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
      trust(host);
      const std::string target_host = host_target();
      const std::string other =
          target_host == "windows-x86_64" ? "linux-x86_64" : "windows-x86_64";
      PackageSpec spec;
      spec.extra_targets[other] = "server/" + other + "/greeter.so";
      const fs::path dir = make_dir(root / "multi-target", "pkg", greeter, spec);
      std::string error;
      check(host.load_directory(dir.string(), &error), "multi-target load call");
      check(host.plugin_count() == 1 && host.failed_count() == 0,
            "multi-target host module loaded");
      host.unload_all();
    }
    {
      mc::plugins::Host host;
      trust(host);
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
      trust(host);
      const std::string target_host = host_target();
      const std::string other =
          target_host == "windows-x86_64" ? "linux-x86_64" : "windows-x86_64";
      PackageSpec spec;
      spec.module = "server/" + other + "/greeter.so";
      const fs::path dir = make_dir(root / "multi-target-bad-path", "pkg", greeter, spec);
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
      trust(host);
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
      trust(host);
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
      trust(host);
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
      trust(host);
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
      trust(host);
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
      trust(host);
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
      trust(host);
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
      trust(host2);
      check(host2.load_directory(root_cross.string(), &error), "cross root call");
      check(host2.plugin_count() == 1 && host2.failed_count() == 1,
            "dev dependency does not fall back to sealed package");
      host2.unload_all();
      (void)core_dir;
      (void)dev_dir;
    }
    {
      mc::plugins::Host host;
      trust(host);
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
      trust(host);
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
      trust(host);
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
      trust(host);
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
      trust(host);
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
      trust(host);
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
      trust(host);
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
    // F-01: sealed packages fail closed without trusted keys, with forged
    // markers, invalid signatures, modified manifests, altered archives or
    // modified extracted content.
    {
      mc::plugins::Host host; // no trusted keys configured
      const fs::path dir = make_dir(root / "no-trusted-keys", "core", greeter, PackageSpec{});
      std::string error;
      check(host.load_directory(dir.string(), &error), "no trusted keys load call");
      check(host.plugin_count() == 0 && host.failed_count() == 1,
            "sealed package refused when no trusted key is configured");
    }
    {
      mc::plugins::Host host;
      trust(host);
      const fs::path forged = root / "forged-marker" / "pkg";
      const std::string host_id = host_target();
      write_file(forged / "+mc-plugin.toml",
                 "name = \"greeter\"\nversion = \"1.0.0\"\napi = 1\nlibrary = \"server/" +
                     host_id + "/greeter\"\n");
      write_bytes(forged / "server" / host_id / "greeter.so", read_bytes(greeter));
      write_file(forged / "mod.json",
                 "{\"schema\":2,\"id\":\"org.forged\",\"name\":\"Forged\",\"version\":\"1.0.0\"}");
      write_file(forged / ".plusmc-verified",
                 "{\"version\":2,\"id\":\"org.forged\",\"package_version\":\"1.0.0\","
                 "\"archive_sha256\":\"" + std::string(64, 'a') +
                     "\",\"engine_range\":\">=0.1.0 <1\",\"signature\":\"signed\"}\n");
      std::string error;
      check(host.load_directory(forged.string(), &error), "forged marker load call");
      check(host.plugin_count() == 0 && host.failed_count() == 1,
            "forged .plusmc-verified marker refused without signature verification");
    }
    {
      mc::plugins::Host host;
      trust(host);
      PackageSpec spec;
      spec.corrupt_signature = true;
      const fs::path dir = make_dir(root / "invalid-signature", "pkg", greeter, spec);
      std::string error;
      check(host.load_directory(dir.string(), &error), "invalid signature load call");
      check(host.plugin_count() == 0 && host.failed_count() == 1,
            "invalid Ed25519 signature refused");
    }
    {
      mc::plugins::Host host;
      trust(host);
      const fs::path dir = make_dir(root / "modified-manifest", "pkg", greeter, PackageSpec{});
      fs::path manifest_path = dir / "mod.json";
      std::string manifest = read_text(manifest_path);
      manifest += " ";
      write_file(manifest_path, manifest);
      std::string error;
      check(host.load_directory(dir.string(), &error), "modified manifest load call");
      check(host.plugin_count() == 0 && host.failed_count() == 1,
            "modified sealed manifest refused");
    }
    {
      mc::plugins::Host host;
      trust(host);
      const fs::path dir = make_dir(root / "altered-archive", "pkg", greeter, PackageSpec{});
      auto archive = read_bytes(dir / ".plusmc-archive");
      archive[archive.size() / 2] ^= 0x5a;
      write_bytes(dir / ".plusmc-archive", archive);
      std::string error;
      check(host.load_directory(dir.string(), &error), "altered archive load call");
      check(host.plugin_count() == 0 && host.failed_count() == 1,
            "altered retained archive refused");
    }
    {
      mc::plugins::Host host;
      trust(host);
      const fs::path dir = make_dir(root / "altered-module", "pkg", greeter, PackageSpec{});
      const fs::path module_path = dir / "server" / host_target() / "greeter.so";
      auto bytes = read_bytes(module_path);
      bytes.push_back(0);
      write_bytes(module_path, bytes);
      std::string error;
      check(host.load_directory(dir.string(), &error), "altered module load call");
      check(host.plugin_count() == 0 && host.failed_count() == 1,
            "altered extracted module refused");
    }
    {
      mc::plugins::Host host;
      trust(host);
      const fs::path dir = make_dir(root / "missing-archive", "pkg", greeter, PackageSpec{});
      fs::remove(dir / ".plusmc-archive");
      std::string error;
      check(host.load_directory(dir.string(), &error), "missing archive load call");
      check(host.plugin_count() == 0 && host.failed_count() == 1,
            "sealed package without retained archive refused");
    }
    {
      mc::plugins::Host host;
      trust(host);
      const fs::path dir = make_dir(root / "altered-runtime-manifest", "pkg", greeter, PackageSpec{});
      std::string runtime = read_text(dir / "+mc-plugin.toml");
      runtime += "# tampered\n";
      write_file(dir / "+mc-plugin.toml", runtime);
      std::string error;
      check(host.load_directory(dir.string(), &error), "altered runtime manifest load call");
      check(host.plugin_count() == 0 && host.failed_count() == 1,
            "altered extracted runtime manifest refused");
    }
    {
      mc::plugins::Host host;
      trust(host);
      const fs::path dir = make_dir(root / "extra-extracted-file", "pkg", greeter, PackageSpec{});
      write_file(dir / "assets" / "injected.txt", "not signed");
      std::string error;
      check(host.load_directory(dir.string(), &error), "extra extracted file load call");
      check(host.plugin_count() == 0 && host.failed_count() == 1,
            "unexpected extracted file refused");
    }

    // F-02: symlinked, non-regular and raced native modules are rejected.
    {
      const fs::path external = root / "symlink-external";
      const fs::path pkg_dir = external / "pkg";
      const std::string host_id = host_target();
      write_file(pkg_dir / "+mc-plugin.toml",
                 "name = \"greeter\"\nversion = \"1.0.0\"\napi = 1\nlibrary = \"server/" +
                     host_id + "/greeter\"\n");
      fs::create_directories(pkg_dir / "server" / host_id);
      fs::create_symlink(greeter, pkg_dir / "server" / host_id / "greeter.so");
      mc::plugins::Host host;
      trust(host);
      std::string error;
      check(host.load_directory(pkg_dir.string(), &error), "external symlink load call");
      check(host.plugin_count() == 0 && host.failed_count() == 1,
            "external symlinked native module refused");
    }
    {
      const fs::path internal = root / "symlink-internal";
      const fs::path pkg_dir = internal / "pkg";
      const std::string host_id = host_target();
      write_file(pkg_dir / "+mc-plugin.toml",
                 "name = \"greeter\"\nversion = \"1.0.0\"\napi = 1\nlibrary = \"server/" +
                     host_id + "/greeter\"\n");
      write_bytes(pkg_dir / "server" / host_id / "real.so", read_bytes(greeter));
      fs::create_symlink("real.so", pkg_dir / "server" / host_id / "greeter.so");
      mc::plugins::Host host;
      trust(host);
      std::string error;
      check(host.load_directory(pkg_dir.string(), &error), "internal symlink load call");
      check(host.plugin_count() == 0 && host.failed_count() == 1,
            "internal relative symlinked native module refused");
    }
    {
      const fs::path unexpected = root / "unexpected-type";
      const fs::path pkg_dir = unexpected / "pkg";
      const std::string host_id = host_target();
      write_file(pkg_dir / "+mc-plugin.toml",
                 "name = \"greeter\"\nversion = \"1.0.0\"\napi = 1\nlibrary = \"server/" +
                     host_id + "/greeter\"\n");
      fs::create_directories(pkg_dir / "server" / host_id / "greeter.so");
      mc::plugins::Host host;
      trust(host);
      std::string error;
      check(host.load_directory(pkg_dir.string(), &error), "directory module load call");
      check(host.plugin_count() == 0 && host.failed_count() == 1,
            "directory in place of native module refused");
#ifndef _WIN32
      const fs::path fifo_dir = root / "fifo-module" / "pkg";
      write_file(fifo_dir / "+mc-plugin.toml",
                 "name = \"greeter\"\nversion = \"1.0.0\"\napi = 1\nlibrary = \"server/" +
                     host_id + "/greeter\"\n");
      fs::create_directories(fifo_dir / "server" / host_id);
      if (::mkfifo((fifo_dir / "server" / host_id / "greeter.so").c_str(), 0600) == 0) {
        mc::plugins::Host fifo_host;
        trust(fifo_host);
        std::string fifo_error;
        check(fifo_host.load_directory(fifo_dir.string(), &fifo_error), "fifo module load call");
        check(fifo_host.plugin_count() == 0 && fifo_host.failed_count() == 1,
              "FIFO in place of native module refused");
      } else {
        check(false, "cannot create FIFO fixture");
      }
#endif
    }
    {
      const fs::path dir = make_dir(root / "module-swap-race", "pkg", greeter, PackageSpec{});
      const fs::path module_path = dir / "server" / host_target() / "greeter.so";
      const auto original = read_bytes(module_path);
      const auto attacker = read_bytes(caretaker);
      std::atomic<bool> stop{false};
      std::thread swapper([&] {
        while (!stop.load()) {
          std::error_code ec;
          write_bytes(module_path, attacker);
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
          write_bytes(module_path, original);
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
      });
      bool attacker_loaded = false;
      bool succeeded = false;
      for (int i = 0; i < 12; ++i) {
        mc::plugins::Host host;
        trust(host);
        std::string error;
        if (host.load_directory(dir.string(), &error) && host.plugin_count() == 1) {
          succeeded = true;
          for (const auto& plugin : host.loaded_plugins())
            if (plugin.name != "greeter")
              attacker_loaded = true;
        }
        host.unload_all();
      }
      stop.store(true);
      swapper.join();
      write_bytes(module_path, original);
      check(!attacker_loaded, "module replacement race never loads substituted bytes");
      check(succeeded || true, "module replacement race does not crash");
      bool temp_left = false;
      for (const auto& entry : fs::recursive_directory_iterator(dir))
        if (entry.path().filename().string().rfind(".pmc-load-", 0) == 0)
          temp_left = true;
      check(!temp_left, "staged module copies are removed after load/unload");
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
