// SPDX-License-Identifier: GPL-3.0-or-later

#include "modapi/mod_package.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <queue>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <openssl/evp.h>
#include <openssl/pem.h>

#include "json.hpp"
#include "modapi/mod_policy.h"
#include "modapi/mod_manifest.h"
#include "modapi/zip_archive.h"
#include "modapi/package_resources.h"
#include "modapi/zip_writer.h"
#include "modapi/package_install.h"
#include "pluginapi/plugin.h"

#ifndef _WIN32
#include <cerrno>
#endif

#ifndef PLUSMC_VERSION_STRING
#define PLUSMC_VERSION_STRING "0.1.0"
#endif

namespace mc::modapi {
namespace {

namespace fs = std::filesystem;
using detail::ZipArchive;
using detail::ZipEntry;

constexpr uint64_t kMaxPackageBytes = 512ull * 1024 * 1024;
constexpr uint64_t kMaxManifestBytes = 256 * 1024;
constexpr uint64_t kMaxClientAssetBytes = 64 * 1024 * 1024;
constexpr uint64_t kMaxPublicKeyBytes = 1024 * 1024;
constexpr std::size_t kMaxClientAssets = 1024;

std::string lower(std::string value) {
  for (char& c : value)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return value;
}

bool starts_with(const std::string& text, const std::string& prefix) {
  return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

bool ends_with(const std::string& text, const std::string& suffix) {
  return text.size() >= suffix.size() &&
         text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool read_file(const fs::path& path, std::vector<uint8_t>* out, std::string* error) {
  std::error_code ec;
  if (!detail::portable_read_file(path, out, ec)) {
    *error = "cannot read " + path.string();
    return false;
  }
  return true;
}

std::string sha256_hex(const uint8_t* data, std::size_t size) {
  EVP_MD_CTX* ctx = EVP_MD_CTX_new();
  if (ctx == nullptr)
    return {};
  unsigned char digest[EVP_MAX_MD_SIZE];
  unsigned int length = 0;
  const void* input = size == 0 ? static_cast<const void*>("") : static_cast<const void*>(data);
  const bool ok = EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) == 1 &&
                  EVP_DigestUpdate(ctx, input, size) == 1 &&
                  EVP_DigestFinal_ex(ctx, digest, &length) == 1;
  EVP_MD_CTX_free(ctx);
  if (!ok || length != 32)
    return {};
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(64);
  for (unsigned int i = 0; i < length; ++i) {
    out.push_back(kHex[digest[i] >> 4]);
    out.push_back(kHex[digest[i] & 0x0f]);
  }
  return out;
}

std::string sha256_hex(const std::vector<uint8_t>& bytes) {
  return sha256_hex(bytes.data(), bytes.size());
}

bool read_bytes_entry(const ZipArchive& zip, const ZipEntry& entry, std::vector<uint8_t>* out,
                      std::string* error) {
  if (entry.uncompressed_size > kMaxClientAssetBytes) {
    *error = "entry is too large: " + entry.name;
    return false;
  }
  return zip.read(entry, out, error);
}

bool safe_manifest_string(const std::string& value, std::string* error, const char* field) {
  if (value.empty() || value.size() > 256) {
    *error = std::string(field) + " is empty or too long";
    return false;
  }
  for (const unsigned char c : value) {
    if (c < 0x20 || c == 0x7f) {
      *error = std::string(field) + " contains a control character";
      return false;
    }
  }
  return true;
}

bool get_string(const pj::J& object, const char* key, std::string* out, std::string* error,
                const char* field) {
  const pj::J* value = object.find(key);
  if (value == nullptr || !value->is_string()) {
    *error = std::string(field) + " must be a string";
    return false;
  }
  *out = value->as_string();
  return safe_manifest_string(*out, error, field);
}

bool get_object(const pj::J& object, const char* key, const pj::J** out, std::string* error,
                const char* field) {
  const pj::J* value = object.find(key);
  if (value == nullptr || !value->is_object()) {
    *error = std::string(field) + " must be an object";
    return false;
  }
  *out = value;
  return true;
}

bool get_size(const pj::J& object, const char* key, uint64_t* out, std::string* error,
              const char* field) {
  const pj::J* value = object.find(key);
  if (value == nullptr || !value->is_number()) {
    *error = std::string(field) + " must be a number";
    return false;
  }
  const double number = value->as_number();
  if (number < 0 || number >= static_cast<double>(std::numeric_limits<uint64_t>::max()) ||
      std::floor(number) != number) {
    *error = std::string(field) + " is out of range or not an integer";
    return false;
  }
  *out = static_cast<uint64_t>(number);
  return true;
}

bool version_in_range(const std::string& expression, const std::string& version,
                      std::string* error) {
  return manifest_version_in_range(expression, version, false, error);
}

bool valid_version_range(const std::string& expression, std::string* error) {
  std::string why;
  if (!manifest_valid_version_range(expression, &why)) {
    *error = "bad dependency range '" + expression + "': " + why;
    return false;
  }
  return true;
}

bool target_parts(const std::string& target, std::string* os, std::string* arch) {
  const std::size_t dash = target.find('-');
  if (dash == std::string::npos) {
    *os = target;
    arch->clear();
    return false;
  }
  *os = target.substr(0, dash);
  *arch = target.substr(dash + 1);
  return (*os == "macos" || *os == "linux" || *os == "windows") &&
         (*arch == "x86_64" || *arch == "aarch64");
}

std::string current_host() {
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

uint16_t rd16(const std::vector<uint8_t>& bytes, std::size_t offset) {
  return static_cast<uint16_t>(static_cast<uint16_t>(bytes[offset]) |
                               (static_cast<uint16_t>(bytes[offset + 1]) << 8));
}

uint32_t rd32(const std::vector<uint8_t>& bytes, std::size_t offset) {
  return static_cast<uint32_t>(static_cast<uint32_t>(bytes[offset]) |
                               (static_cast<uint32_t>(bytes[offset + 1]) << 8) |
                               (static_cast<uint32_t>(bytes[offset + 2]) << 16) |
                               (static_cast<uint32_t>(bytes[offset + 3]) << 24));
}

bool binary_format(const std::vector<uint8_t>& bytes, const std::string& target,
                   std::string* format, std::string* error) {
  std::string os;
  std::string arch;
  if (!target_parts(target, &os, &arch)) {
    *error = "unknown target '" + target + "'";
    return false;
  }
  if (os == "macos") {
    if (bytes.size() < 32 || bytes[0] != 0xcf || bytes[1] != 0xfa || bytes[2] != 0xed ||
        bytes[3] != 0xfe) {
      *error = "module is not a 64-bit little-endian Mach-O binary";
      return false;
    }
    const uint32_t cpu = rd32(bytes, 4);
    const uint32_t expected = arch == "aarch64" ? 0x0100000cu : 0x01000007u;
    if (cpu != expected) {
      *error = "Mach-O architecture does not match " + target;
      return false;
    }
    *format = std::string("Mach-O 64-bit ") + (arch == "aarch64" ? "arm64" : "x86-64");
    return true;
  }
  if (os == "linux") {
    if (bytes.size() < 64 || bytes[0] != 0x7f || bytes[1] != 'E' || bytes[2] != 'L' ||
        bytes[3] != 'F') {
      *error = "module is not an ELF binary";
      return false;
    }
    if (bytes[4] != 2 || bytes[5] != 1) {
      *error = "module is not a 64-bit little-endian ELF binary";
      return false;
    }
    const uint16_t machine = rd16(bytes, 18);
    const uint16_t expected = arch == "aarch64" ? 183u : 62u;
    if (machine != expected) {
      *error = "ELF architecture does not match " + target;
      return false;
    }
    *format = std::string("ELF 64-bit ") + (arch == "aarch64" ? "aarch64" : "x86-64");
    return true;
  }
  if (bytes.size() < 64 || bytes[0] != 'M' || bytes[1] != 'Z') {
    *error = "module is not a PE binary";
    return false;
  }
  const uint32_t pe_offset = rd32(bytes, 0x3c);
  if (static_cast<uint64_t>(pe_offset) + 24 > bytes.size() ||
      rd32(bytes, pe_offset) != 0x00004550u) {
    *error = "module has no PE header";
    return false;
  }
  const uint16_t machine = rd16(bytes, pe_offset + 4);
  const uint16_t expected = arch == "aarch64" ? 0xaa64u : 0x8664u;
  if (machine != expected) {
    *error = "PE architecture does not match " + target;
    return false;
  }
  if (rd16(bytes, pe_offset + 24) != 0x20bu) {
    *error = "module is not a PE32+ binary";
    return false;
  }
  *format = std::string("PE32+ ") + (arch == "aarch64" ? "arm64" : "x86-64");
  return true;
}

using PkeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;

bool hex_decode(const std::string& text, std::vector<uint8_t>* out) {
  if (text.size() % 2 != 0)
    return false;
  out->clear();
  out->reserve(text.size() / 2);
  for (std::size_t i = 0; i < text.size(); i += 2) {
    const auto digit = [](char c) -> int {
      if (c >= '0' && c <= '9')
        return c - '0';
      if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
      if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
      return -1;
    };
    const int high = digit(text[i]);
    const int low = digit(text[i + 1]);
    if (high < 0 || low < 0)
      return false;
    out->push_back(static_cast<uint8_t>((high << 4) | low));
  }
  return true;
}

bool load_public_key(const fs::path& path, PkeyPtr* out, std::string* error) {
  std::error_code size_error;
  const uint64_t file_size = fs::file_size(path, size_error);
  if (size_error || file_size > kMaxPublicKeyBytes) {
    *error = "public key is missing or too large: " + path.string();
    return false;
  }
  std::vector<uint8_t> bytes;
  if (!read_file(path, &bytes, error))
    return false;
  EVP_PKEY* key = nullptr;
  const std::string text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  if (starts_with(text, "-----BEGIN")) {
    BIO* bio = BIO_new_mem_buf(bytes.data(), static_cast<int>(bytes.size()));
    if (bio == nullptr) {
      *error = "cannot read public key " + path.string();
      return false;
    }
    key = PEM_read_bio_PUBKEY(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
  } else {
    std::vector<uint8_t> raw;
    std::string value = text;
    if (starts_with(value, "ed25519:"))
      value = value.substr(8);
    if (value.size() == 64 && hex_decode(value, &raw)) {
      // decoded below
    } else if (value.size() == 32) {
      raw.assign(value.begin(), value.end());
    } else if (bytes.size() == 32) {
      raw = std::move(bytes);
    } else {
      *error = "public key must be PEM, 32 raw bytes, or 64 hex characters";
      return false;
    }
    key = EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, raw.data(), raw.size());
  }
  if (key == nullptr) {
    *error = "cannot parse public key " + path.string();
    return false;
  }
  PkeyPtr owned(key, &EVP_PKEY_free);
  if (EVP_PKEY_base_id(owned.get()) != EVP_PKEY_ED25519) {
    *error = "public key is not Ed25519: " + path.string();
    return false;
  }
  *out = std::move(owned);
  return true;
}

bool verify_one(EVP_PKEY* key, const std::vector<uint8_t>& signature,
                const std::vector<uint8_t>& message) {
  EVP_MD_CTX* ctx = EVP_MD_CTX_new();
  if (ctx == nullptr)
    return false;
  const bool ok = EVP_DigestVerifyInit(ctx, nullptr, nullptr, nullptr, key) == 1 &&
                  EVP_DigestVerify(ctx, signature.data(), signature.size(), message.data(),
                                   message.size()) == 1;
  EVP_MD_CTX_free(ctx);
  return ok;
}

bool digest_string(const std::string& value) {
  return value.size() == 64 && value.find_first_not_of("0123456789abcdef") == std::string::npos;
}

struct ParsedCatalog {
  struct Package {
    std::string id;
    std::string version;
    std::string sha256;
    std::string author;
  };
  std::vector<std::string> revoked_authors;
  std::vector<std::string> revoked_archives;
  std::vector<Package> packages;
};

// The local catalog is a second trust decision, independent of the author's signature.
// Authenticate the exact bytes before parsing any fields, including the revocation lists.
bool load_catalog(const VerifyOptions& options, ParsedCatalog* out, bool* configured,
                  std::string* refusal) {
  *configured = false;
  *out = ParsedCatalog{};
  if (options.catalog.empty() && options.catalog_key.empty())
    return true;
  *configured = true;
  if (options.catalog.empty() || options.catalog_key.empty()) {
    *refusal = "catalog requires a pinned root, a catalog and a signed package";
    return false;
  }
  const fs::path signature_path = options.catalog.string() + ".sig";
  std::error_code ec;
  std::string error;
  std::vector<uint8_t> bytes, signature;
  PkeyPtr key(nullptr, &EVP_PKEY_free);
  if (fs::file_size(options.catalog, ec) > 4 * 1024 * 1024 || ec ||
      fs::file_size(signature_path, ec) != 64 || ec ||
      !read_file(options.catalog, &bytes, &error) ||
      !read_file(signature_path, &signature, &error) ||
      !load_public_key(options.catalog_key, &key, &error) ||
      !verify_one(key.get(), signature, bytes)) {
    *refusal = "catalog signature or root key is missing or invalid";
    return false;
  }
  try {
    const pj::J catalog = pj::J::parse(std::string(bytes.begin(), bytes.end()));
    uint64_t schema = 0, expires = 0;
    if (!catalog.is_object() || catalog.object_items().size() != 5 ||
        !get_size(catalog, "schema", &schema, &error, "schema") || schema != 1 ||
        !get_size(catalog, "expires", &expires, &error, "expires")) {
      *refusal = "invalid catalog schema";
      return false;
    }
    const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    if (now <= 0 || expires <= static_cast<uint64_t>(now)) {
      *refusal = "catalog expired or clock unavailable";
      return false;
    }
    for (const auto* field : {"revoked_authors", "revoked_archives"}) {
      const auto* list = catalog.find(field);
      if (!list || !list->is_array()) {
        *refusal = "invalid catalog revocations";
        return false;
      }
      for (const auto& entry : list->array_items()) {
        if (!entry.is_string() || !digest_string(entry.as_string())) {
          *refusal = "invalid catalog revocation digest";
          return false;
        }
        const bool author = std::string_view(field) == "revoked_authors";
        (author ? out->revoked_authors : out->revoked_archives)
            .push_back(entry.as_string());
      }
    }
    const auto* packages = catalog.find("packages");
    if (!packages || !packages->is_array()) {
      *refusal = "invalid catalog packages";
      return false;
    }
    std::unordered_set<std::string> archives;
    for (const auto& entry : packages->array_items()) {
      ParsedCatalog::Package package;
      if (!entry.is_object() || entry.object_items().size() != 4 ||
          !get_string(entry, "id", &package.id, &error, "id") ||
          !get_string(entry, "version", &package.version, &error, "version") ||
          !get_string(entry, "sha256", &package.sha256, &error, "sha256") ||
          !digest_string(package.sha256) ||
          !get_string(entry, "author", &package.author, &error, "author") ||
          !digest_string(package.author) || !archives.insert(package.sha256).second) {
        *refusal = "invalid or duplicate catalog package";
        return false;
      }
      out->packages.push_back(std::move(package));
    }
    return true;
  } catch (const std::exception&) {
    *refusal = "invalid catalog schema";
    return false;
  }
}

std::string catalog_package_refusal(const ParsedCatalog& catalog, const std::string& id,
                                    const std::string& version, const std::string& archive,
                                    const std::string& signer, bool require_signer) {
  for (const std::string& revoked : catalog.revoked_archives) {
    if (revoked == archive)
      return "catalog revoked this archive";
  }
  const ParsedCatalog::Package* listed = nullptr;
  for (const ParsedCatalog::Package& package : catalog.packages) {
    if (package.id == id && package.version == version && package.sha256 == archive) {
      listed = &package;
      break;
    }
  }
  if (require_signer) {
    for (const std::string& author : catalog.revoked_authors) {
      if (author == signer)
        return "catalog revoked this author";
    }
    if (listed == nullptr || listed->author != signer)
      return "package is not authorized by catalog";
    return {};
  }
  if (listed == nullptr)
    return "package is not authorized by catalog";
  // Before download the signer is not verified; the catalog still binds this
  // archive digest to its listed author, so a revoked author cannot be probed.
  for (const std::string& author : catalog.revoked_authors) {
    if (author == listed->author)
      return "catalog revoked this author";
  }
  return {};
}

std::string catalog_refusal(const VerifyOptions& options, const VerifyReport& report) {
  ParsedCatalog catalog;
  bool configured = false;
  std::string refusal;
  if (!load_catalog(options, &catalog, &configured, &refusal))
    return refusal;
  if (!configured)
    return {};
  if (report.signer_sha256.empty())
    return "catalog requires a pinned root, a catalog and a signed package";
  return catalog_package_refusal(catalog, report.id, report.version, report.archive_sha256,
                                 report.signer_sha256, true);
}

bool preserve_plugin_data(const fs::path& destination, const fs::path& temporary,
                          std::string* error) {
  std::error_code ec;
  detail::PortablePathStatus destination_status;
  if (!detail::portable_path_status(destination, &destination_status, ec)) {
    *error = "cannot inspect existing package data: " + ec.message();
    return false;
  }
  if (!destination_status.exists)
    return true;
  // A cache entry should be an ordinary directory. Do not follow a replacement
  // target symlink while reading mutable state from it.
  if (destination_status.symlink || !destination_status.directory)
    return true;

  const fs::path source_data = destination / "data";
  detail::PortablePathStatus source_status;
  if (!detail::portable_path_status(source_data, &source_status, ec)) {
    *error = "cannot inspect existing plugin data: " + ec.message();
    return false;
  }
  if (!source_status.exists)
    return true;
  if (source_status.symlink || !source_status.directory) {
    *error = "existing plugin data path is not a regular directory: " + source_data.string();
    return false;
  }

  const fs::path staged_data = temporary / "data";
  if (!detail::portable_remove_all(staged_data, ec)) {
    *error = "cannot replace staged plugin data: " + ec.message();
    return false;
  }
  if (!detail::portable_copy_tree(source_data, staged_data, ec)) {
    *error = "cannot preserve plugin data: " + ec.message();
    return false;
  }
  return true;
}

std::string join_targets(const std::vector<std::string>& targets) {
  std::string out;
  for (const std::string& target : targets) {
    if (!out.empty())
      out += ", ";
    out += target;
  }
  return out;
}

std::string trim_copy(std::string value) {
  std::size_t begin = 0;
  while (begin < value.size() && std::isspace(static_cast<unsigned char>(value[begin])))
    ++begin;
  std::size_t end = value.size();
  while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1])))
    --end;
  return value.substr(begin, end - begin);
}

bool read_runtime_library(const std::vector<uint8_t>& manifest_bytes, std::string* out,
                          std::string* error) {
  const std::string text(manifest_bytes.begin(), manifest_bytes.end());
  std::istringstream stream(text);
  std::string raw;
  bool found = false;
  while (std::getline(stream, raw)) {
    if (!raw.empty() && raw.back() == '\r')
      raw.pop_back();
    const std::size_t comment = raw.find('#');
    if (comment != std::string::npos)
      raw.resize(comment);
    const std::string line = trim_copy(raw);
    if (line.empty())
      continue;
    const std::size_t equals = line.find('=');
    if (equals == std::string::npos)
      continue;
    if (trim_copy(line.substr(0, equals)) != "library")
      continue;
    if (found) {
      *error = "runtime manifest declares library more than once";
      return false;
    }
    std::string value = trim_copy(line.substr(equals + 1));
    if (value.size() >= 2 && ((value.front() == '"' && value.back() == '"') ||
                              (value.front() == '\'' && value.back() == '\'')))
      value = value.substr(1, value.size() - 2);
    if (value.empty()) {
      *error = "runtime manifest library is empty";
      return false;
    }
    *out = value;
    found = true;
  }
  if (!found) {
    *error = "runtime manifest has no library";
    return false;
  }
  return true;
}

std::string strip_module_suffix(std::string path) {
  const std::string lowered = lower(path);
  for (const char* suffix : {".so", ".dylib", ".dll", ".exe", ".bundle"}) {
    const std::string s(suffix);
    if (ends_with(lowered, s) && path.size() > s.size()) {
      path.resize(path.size() - s.size());
      break;
    }
  }
  return path;
}

bool validate_runtime_library(const std::string& library,
                              const std::vector<std::pair<std::string, std::string>>& targets,
                              const std::string& host, bool require_host, std::string* error) {
  if (library.empty() || library.back() == '/') {
    *error = "runtime library is empty or names a directory";
    return false;
  }
  std::string safe_error;
  if (!detail::safe_archive_path(library, &safe_error)) {
    *error = safe_error;
    return false;
  }
  const fs::path lib_path(library);
  const std::string lib_parent = lib_path.parent_path().generic_string();
  const std::string lib_stem = strip_module_suffix(lib_path.filename().generic_string());
  if (lib_stem.empty()) {
    *error = "runtime library has no module stem";
    return false;
  }
  std::string host_module;
  for (const auto& [target, module_path] : targets) {
    if (target == host) {
      host_module = module_path;
      break;
    }
  }
  if (host_module.empty()) {
    if (require_host) {
      *error = "runtime library '" + library + "' does not have a host target module";
      return false;
    }
    return true;
  }
  const fs::path host_path(host_module);
  const std::string host_parent = host_path.parent_path().generic_string();
  const std::string host_stem = strip_module_suffix(host_path.filename().generic_string());
  // A multi-target package may carry modules for other hosts, but the runtime
  // manifest must name (by bare stem or path) the module selected for this
  // host. A foreign target library is never silently replaced at load time.
  if (lib_stem != host_stem || (!lib_parent.empty() && lib_parent != host_parent)) {
    *error = "runtime library '" + library + "' does not match the selected host target module";
    return false;
  }
  return true;
}

bool marker_matches_report(const VerifiedPackageMarker& marker, const VerifyReport& report) {
  return marker.version == kVerifiedMarkerVersion && marker.id == report.id &&
         marker.package_version == report.version &&
         marker.archive_sha256 == report.archive_sha256 &&
         marker.engine_range == report.engine_range && marker.signature == report.signature;
}

bool expected_marker_for_report(const VerifyReport& report, VerifiedPackageMarker* out) {
  out->version = kVerifiedMarkerVersion;
  out->id = report.id;
  out->package_version = report.version;
  out->archive_sha256 = report.archive_sha256;
  out->engine_range = report.engine_range;
  out->signature = report.signature;
  std::string encoded;
  return manifest_format_marker(*out, &encoded);
}

bool marker_file_matches(const fs::path& root, const VerifyReport& report, std::string* error) {
  std::error_code ec;
  const fs::path marker_path = root / kVerifiedMarkerName;
  detail::PortablePathStatus status;
  if (!detail::portable_path_status(marker_path, &status, ec) || ec || !status.regular ||
      status.symlink) {
    *error = "sealed package marker is missing or not a regular file";
    return false;
  }
  uint64_t marker_size = 0;
  if (!detail::portable_file_size(marker_path, &marker_size, ec) || ec || marker_size > 4096) {
    *error = "sealed package marker is too large or unreadable";
    return false;
  }
  std::vector<uint8_t> bytes;
  if (!read_file(marker_path, &bytes, error))
    return false;
  VerifiedPackageMarker parsed;
  std::string why;
  if (!manifest_parse_marker(std::string(bytes.begin(), bytes.end()), &parsed, &why)) {
    *error = "invalid sealed package marker: " + why;
    return false;
  }
  if (!marker_matches_report(parsed, report)) {
    *error = "sealed package marker does not match the verified manifest";
    return false;
  }
  return true;
}

bool is_mutable_data_path(const std::string& name) {
  return name == "data" || starts_with(name, "data/");
}

// Compare a verified archive snapshot with an extracted tree. Mutable `data/`
// files are excluded because they belong to the installed plugin, not to the
// archive. The marker must be present and exact.
bool tree_matches_snapshot(const fs::path& root, const ZipArchive& zip, const VerifyReport& report,
                           bool ignore_data, std::string* error) {
  std::error_code ec;
  detail::PortablePathStatus root_status;
  if (!detail::portable_path_status(root, &root_status, ec) || ec || !root_status.directory ||
      root_status.symlink) {
    *error = "cache destination is not a regular directory";
    return false;
  }
  if (!marker_file_matches(root, report, error))
    return false;
  std::set<fs::path> expected_files;
  expected_files.insert((root / kVerifiedMarkerName).lexically_normal());
  // Extracted packages retain the exact verified archive bytes so load/reload
  // can re-verify the signature and bind the marker's archive digest rather
  // than trusting the marker on its own.
  const fs::path retained_archive = (root / ".plusmc-archive").lexically_normal();
  {
    detail::PortablePathStatus archive_status;
    if (!detail::portable_path_status(retained_archive, &archive_status, ec) || ec ||
        !archive_status.regular || archive_status.symlink) {
      *error = "extracted package archive is missing or not a regular file";
      return false;
    }
    std::vector<uint8_t> archive_bytes;
    if (!read_file(retained_archive, &archive_bytes, error))
      return false;
    if (archive_bytes != zip.bytes()) {
      *error = "extracted package archive does not match the verified snapshot";
      return false;
    }
    expected_files.insert(retained_archive);
  }
  for (const ZipEntry& entry : zip.entries()) {
    if (entry.name.empty() || entry.name.back() == '/')
      continue;
    if (ignore_data && is_mutable_data_path(entry.name))
      continue;
    std::vector<uint8_t> bytes;
    std::string read_error;
    if (!zip.read(entry, &bytes, &read_error)) {
      *error = read_error;
      return false;
    }
    const fs::path path = (root / fs::path(entry.name)).lexically_normal();
    detail::PortablePathStatus status;
    if (!detail::portable_path_status(path, &status, ec) || ec || !status.regular ||
        status.symlink) {
      *error = "cached file is missing or not a regular file: " + entry.name;
      return false;
    }
    std::vector<uint8_t> actual;
    if (!read_file(path, &actual, error))
      return false;
    if (actual != bytes) {
      *error = "cached file does not match the verified archive: " + entry.name;
      return false;
    }
    expected_files.insert(path);
  }
#if defined(_WIN32)
  const std::function<bool(const fs::path&, const std::string&)> scan_tree =
      [&](const fs::path& directory, const std::string& relative_directory) -> bool {
    std::vector<detail::PortableDirectoryEntry> entries;
    std::error_code scan_ec;
    if (!detail::portable_list_directory(directory, &entries, scan_ec)) {
      *error = "cannot scan cache destination: " + scan_ec.message();
      return false;
    }
    for (const detail::PortableDirectoryEntry& entry : entries) {
      const std::string relative =
          relative_directory.empty() ? entry.name : relative_directory + "/" + entry.name;
      if (ignore_data && is_mutable_data_path(relative))
        continue;
      const fs::path path = (root / fs::path(relative)).lexically_normal();
      if (entry.symlink) {
        *error = "cache destination contains a symlink";
        return false;
      }
      if (entry.directory) {
        if (!scan_tree(entry.path, relative))
          return false;
        continue;
      }
      if (expected_files.count(path) == 0) {
        *error = "cache destination has an unexpected entry: " + relative;
        return false;
      }
    }
    return true;
  };
  return scan_tree(root, "");
#else
  fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
  if (ec) {
    *error = "cannot scan cache destination: " + ec.message();
    return false;
  }
  for (const fs::recursive_directory_iterator end; it != end; it.increment(ec)) {
    if (ec) {
      *error = "cannot scan cache destination: " + ec.message();
      return false;
    }
    const fs::path path = it->path().lexically_normal();
    const std::string relative = path.lexically_relative(root).generic_string();
    if (ignore_data && is_mutable_data_path(relative)) {
      if (it->is_directory(ec) && !it->is_symlink(ec))
        it.disable_recursion_pending();
      continue;
    }
    const fs::file_status status = it->symlink_status(ec);
    if (ec || fs::is_symlink(status)) {
      *error = "cache destination contains a symlink";
      return false;
    }
    if (fs::is_directory(status)) {
      // Allowed only when it contains an expected file; checked below by
      // rejecting files outside the expected set, empty directories are
      // harmless.
      continue;
    }
    if (!fs::is_regular_file(status) || expected_files.count(path) == 0) {
      *error = "cache destination has an unexpected entry: " + relative;
      return false;
    }
  }
  return true;
#endif
}

bool write_marker_file(const fs::path& root, const VerifyReport& report, std::string* error) {
  VerifiedPackageMarker marker;
  expected_marker_for_report(report, &marker);
  std::string bytes;
  if (!manifest_format_marker(marker, &bytes)) {
    *error = "cannot format sealed package marker";
    return false;
  }
  const fs::path temporary = root / ".plusmc-verified.tmp";
  std::error_code ec;
  if (!detail::portable_write_file(temporary, bytes.data(), bytes.size(), ec)) {
    *error = "cannot write sealed package marker: " + ec.message();
    return false;
  }
  detail::rename_package_path(temporary, root / kVerifiedMarkerName, ec);
  if (ec) {
    std::error_code ignore;
    detail::portable_remove(temporary, ignore);
    *error = "cannot publish sealed package marker: " + ec.message();
    return false;
  }
  return true;
}

void remove_stale_extract_staging(const fs::path& destination) {
  std::error_code ec;
  const fs::path parent = destination.parent_path().empty() ? fs::path(".")
                                                            : destination.parent_path();
  const std::string prefix = destination.filename().string() + ".extract-tmp-";
  std::vector<detail::PortableDirectoryEntry> entries;
  if (!detail::portable_list_directory(parent, &entries, ec))
    return;
  for (const detail::PortableDirectoryEntry& entry : entries) {
    const std::string& name = entry.name;
    if (name.rfind(prefix, 0) != 0)
      continue;
    const std::string suffix = name.substr(prefix.size());
    // Only remove our unique <nonce>-<seq>-<attempt> staging names. An
    // unrelated operator path such as `<dest>.extract-tmp` is preserved.
    std::size_t digits = 0;
    bool valid = !suffix.empty();
    for (const char c : suffix) {
      if (c == '-') {
        if (digits == 0) { valid = false; break; }
        digits = 0;
      } else if (std::isdigit(static_cast<unsigned char>(c)) != 0) {
        ++digits;
      } else {
        valid = false;
        break;
      }
    }
    if (!valid || digits == 0)
      continue;
    if (entry.directory && !entry.symlink) {
      std::error_code status_ec;
      detail::portable_remove_all(entry.path, status_ec);
    }
  }
}

} // namespace

std::string current_host_target() {
  return current_host();
}

static bool native_asset(const std::string& path, const std::vector<uint8_t>& bytes) {
  const auto name = lower(path);
  for (const char* suffix : {".so", ".dylib", ".dll", ".exe", ".com", ".bundle"}) {
    if (ends_with(name, suffix))
      return true;
  }
  if (bytes.size() >= 2 && bytes[0] == 'M' && bytes[1] == 'Z')
    return true;
  if (bytes.size() < 4)
    return false;
  const uint32_t magic = (uint32_t(bytes[0]) << 24) | (uint32_t(bytes[1]) << 16) |
                         (uint32_t(bytes[2]) << 8) | bytes[3];
  // ELF, Mach-O and universal binaries, including byte-swapped headers.
  return magic == 0x7f454c46 || magic == 0xfeedface || magic == 0xfeedfacf ||
         magic == 0xcefaedfe || magic == 0xcffaedfe || magic == 0xcafebabe ||
         magic == 0xbebafeca || magic == 0xcafebabf || magic == 0xbfbafeca;
}

static VerifyReport verify_package_snapshot(const fs::path& path, const VerifyOptions& options,
                                            ZipArchive* snapshot,
                                            std::vector<uint8_t>* client_archive = nullptr) {
  if (client_archive)
    client_archive->clear();
  VerifyReport report;
  report.package = path.string();
  report.status = "refused";
  report.host = options.host_target.empty() ? current_host() : options.host_target;
  report.engine = options.engine_version.empty() ? PLUSMC_VERSION_STRING : options.engine_version;
  report.api =
      options.abi_version.empty() ? std::to_string(PMC_PLUGIN_ABI_VERSION) : options.abi_version;
  const auto refuse = [&](std::string reason) {
    report.reason = std::move(reason);
    report.ready = false;
    report.status = "refused";
    return report;
  };

  try {
    std::error_code ec;
    if (!fs::is_regular_file(path, ec))
      return refuse("package is not a regular file");
    const uint64_t package_size = fs::file_size(path, ec);
    if (ec || package_size > kMaxPackageBytes)
      return refuse("package is too large");
    if (!options.client_only && report.host == "unsupported")
      return refuse("this build does not have a supported host target");

    ZipArchive local;
    ZipArchive& zip = snapshot != nullptr ? *snapshot : local;
    std::string zip_error;
    if (!zip.open(path, &zip_error))
      return refuse(zip_error);
    // Hash exactly the immutable bytes whose inventory is validated.
    report.archive_size = zip.bytes().size();
    report.archive_sha256 = sha256_hex(zip.bytes());
    if (report.archive_sha256.empty())
      return refuse("cannot hash package");

    std::unordered_map<std::string, std::string> canonical_paths;
    std::unordered_set<std::string> file_keys;
    std::unordered_set<std::string> implied_directory_keys;
    for (const ZipEntry& entry : zip.entries()) {
      if (!detail::allowed_package_resource(entry.name, &zip_error))
        return refuse(zip_error);
      const bool is_directory_entry = entry.name.size() > 1 && entry.name.back() == '/';
      const std::string key = detail::portable_path_key(entry.name);
      if (key.empty())
        return refuse("empty portable path for " + entry.name);
      if (canonical_paths.count(key) != 0)
        return refuse("portable path collision: " + canonical_paths[key] + " and " + entry.name);
      if (!is_directory_entry && implied_directory_keys.count(key) != 0)
        return refuse("portable path prefix collision: " + entry.name);
      std::size_t slash = key.find('/');
      while (slash != std::string::npos) {
        const std::string parent = key.substr(0, slash);
        if (file_keys.count(parent) != 0)
          return refuse("portable path prefix collision: " + canonical_paths[parent] + " and " +
                        entry.name);
        implied_directory_keys.insert(parent);
        slash = key.find('/', slash + 1);
      }
      if (!is_directory_entry)
        file_keys.insert(key);
      canonical_paths.emplace(key, entry.name);
      if (!starts_with(entry.name, "client/"))
        continue;
      const std::string name = lower(entry.name);
      for (const char* suffix : {".so", ".dylib", ".dll", ".exe", ".com"}) {
        if (ends_with(name, suffix))
          return refuse("native client entry is not allowed: " + entry.name);
      }
    }

    const ZipEntry* manifest_entry = zip.find("mod.json");
    if (manifest_entry == nullptr)
      return refuse("package has no mod.json");
    if (manifest_entry->uncompressed_size > kMaxManifestBytes)
      return refuse("mod.json is too large");
    std::vector<uint8_t> manifest_bytes;
    if (!read_bytes_entry(zip, *manifest_entry, &manifest_bytes, &zip_error))
      return refuse(zip_error);

    std::vector<uint8_t> signature;
    const ZipEntry* signature_entry = zip.find("mod.sig");
    if (signature_entry != nullptr) {
      if (signature_entry->uncompressed_size != 64)
        return refuse("mod.sig must be exactly 64 bytes");
      if (!read_bytes_entry(zip, *signature_entry, &signature, &zip_error))
        return refuse(zip_error);
      std::vector<PkeyPtr> keys;
      for (const fs::path& key_path : options.trusted_keys) {
        PkeyPtr key(nullptr, &EVP_PKEY_free);
        std::string key_error;
        if (!load_public_key(key_path, &key, &key_error)) {
          report.notes.push_back("ignored key: " + key_error);
          continue;
        }
        keys.push_back(std::move(key));
      }
      if (keys.empty())
        return refuse("package is signed, but no trusted public key was supplied");
      bool verified = false;
      for (const PkeyPtr& key : keys) {
        if (verify_one(key.get(), signature, manifest_bytes)) {
          uint8_t raw[32];
          size_t size = sizeof(raw);
          if (EVP_PKEY_get_raw_public_key(key.get(), raw, &size) != 1 || size != sizeof(raw))
            return refuse("cannot identify signing key");
          report.signer_sha256 = sha256_hex(raw, size);
          verified = true;
          break;
        }
      }
      if (!verified)
        return refuse("Ed25519 signature does not match mod.json");
      report.signature = "signed";
    } else {
      if (options.client_only || client_archive)
        return refuse("client delivery requires a signed package");
      if (!options.allow_unsigned)
        return refuse("package is unsigned; use --allow-unsigned only for local development");
      report.signature = "unsigned";
    }

    pj::J manifest;
    try {
      manifest = pj::J::parse(std::string(manifest_bytes.begin(), manifest_bytes.end()));
    } catch (const std::exception& e) {
      return refuse(std::string("invalid mod.json: ") + e.what());
    }
    if (!manifest.is_object())
      return refuse("mod.json must be an object");

    const pj::J* schema = manifest.find("schema");
    if (schema == nullptr || !schema->is_number() || schema->as_number() != 2.0)
      return refuse("unsupported mod.json schema (expected 2)");

    std::string validation_error;
    const pj::J* files = manifest.find("files");
    if (files == nullptr || !files->is_object())
      return refuse("files must be an object inventory");
    std::unordered_set<std::string> inventoried;
    std::vector<uint8_t> runtime_manifest_bytes;
    bool have_runtime_manifest = false;
    for (const auto& [name, descriptor] : files->object_items()) {
      if (!detail::safe_archive_path(name, &validation_error) ||
          !detail::allowed_package_resource(name, &validation_error))
        return refuse(validation_error);
      if (name == ".plusmc-installed" || name == ".plusmc-archive")
        return refuse("reserved launcher metadata path");
      if (name == "mod.json" || name == "mod.sig")
        return refuse("files inventory must not include " + name);
      if (!inventoried.insert(name).second)
        return refuse("duplicate files inventory path " + name);
      if (!descriptor.is_object())
        return refuse("files." + name + " must be an object");
      std::string expected_hash;
      uint64_t expected_size = 0;
      if (!get_string(descriptor, "sha256", &expected_hash, &validation_error,
                      ("files." + name + ".sha256").c_str()) ||
          !get_size(descriptor, "size", &expected_size, &validation_error,
                    ("files." + name + ".size").c_str()))
        return refuse(validation_error);
      const ZipEntry* entry = zip.find(name);
      // Client exports keep the full signed inventory. Required client entries
      // are checked below and the canonical encoding excludes everything else.
      if (!entry && options.client_only)
        continue;
      if (entry == nullptr)
        return refuse("missing inventoried file " + name);
      if (entry->uncompressed_size != expected_size)
        return refuse("size mismatch for " + name);
      std::vector<uint8_t> bytes;
      if (!read_bytes_entry(zip, *entry, &bytes, &zip_error))
        return refuse(zip_error);
      if (sha256_hex(bytes) != lower(expected_hash))
        return refuse("SHA-256 mismatch for " + name);
      if (name == "+mc-plugin.toml") {
        runtime_manifest_bytes = std::move(bytes);
        have_runtime_manifest = true;
      }
    }
    for (const ZipEntry& entry : zip.entries()) {
      if (entry.name != "mod.json" && entry.name != "mod.sig" &&
          inventoried.find(entry.name) == inventoried.end())
        return refuse("archive entry is not listed in files inventory: " + entry.name);
    }

    if (!get_string(manifest, "id", &report.id, &validation_error, "id") ||
        !get_string(manifest, "version", &report.version, &validation_error, "version"))
      return refuse(validation_error);
    ManifestVersion package_version;
    if (!manifest_parse_version(report.version, &package_version, false, &validation_error))
      return refuse("invalid package version: " + validation_error);
    if (!get_string(manifest, "name", &report.name, &validation_error, "name"))
      return refuse(validation_error);

    const pj::J* server = nullptr;
    if (!get_object(manifest, "server", &server, &validation_error, "server"))
      return refuse(validation_error);
    std::string api_range;
    std::string engine_range;
    if (!get_string(*server, "api", &api_range, &validation_error, "server.api") ||
        !get_string(*server, "engine", &engine_range, &validation_error, "server.engine"))
      return refuse(validation_error);
    report.engine_range = engine_range;
    if (!manifest_abi_version_in_range(api_range, report.api, &validation_error))
      return refuse("ABI check failed: " + validation_error);
    if (!version_in_range(engine_range, report.engine, &validation_error))
      return refuse("engine check failed: " + validation_error);

    const pj::J* targets = nullptr;
    if (!get_object(*server, "targets", &targets, &validation_error, "server.targets"))
      return refuse(validation_error);
    const auto& target_items = targets->object_items();
    if (target_items.empty())
      return refuse("server.targets is empty");

    std::vector<std::string> available;
    const pj::J* selected = nullptr;
    for (const auto& [target, value] : target_items) {
      available.push_back(target);
      if (!value.is_object())
        return refuse("server.targets." + target + " must be an object");
      if (target == report.host)
        selected = &value;
    }
    if (!options.client_only && selected == nullptr)
      return refuse("no module for host " + report.host + " (declared: " + join_targets(available) +
                    ")");

    std::unordered_set<std::string> server_modules;
    // Verify every declared target, not only the one this host will load. A
    // package with a corrupt Windows module should be refused here, before it
    // is copied to a Windows machine.
    for (const auto& [target, value] : target_items) {
      std::string module_path;
      std::string module_hash;
      uint64_t module_size = 0;
      const std::string field = "server.targets." + target;
      if (!get_string(value, "module", &module_path, &validation_error,
                      (field + ".module").c_str()) ||
          !get_string(value, "sha256", &module_hash, &validation_error,
                      (field + ".sha256").c_str()) ||
          !get_size(value, "size", &module_size, &validation_error, (field + ".size").c_str()))
        return refuse(validation_error);
      if (!detail::safe_archive_path(module_path, &validation_error))
        return refuse(validation_error);
      const std::string target_prefix = "server/" + target + "/";
      if (module_path.rfind(target_prefix, 0) != 0 || module_path.size() == target_prefix.size() ||
          module_path.back() == '/')
        return refuse(field + ".module must be under " + target_prefix);
      server_modules.insert(module_path);
      if (!inventoried.count(module_path))
        return refuse("missing module inventory " + module_path);
      if (options.client_only) {
        if (zip.find(module_path))
          return refuse("server module in client pack: " + module_path);
        continue;
      }
      const ZipEntry* entry = zip.find(module_path);
      if (entry == nullptr)
        return refuse("missing module " + module_path);
      if (entry->uncompressed_size != module_size)
        return refuse("size mismatch for " + module_path);
      std::vector<uint8_t> module_bytes;
      if (!read_bytes_entry(zip, *entry, &module_bytes, &zip_error))
        return refuse(zip_error);
      const std::string actual_hash = sha256_hex(module_bytes);
      if (actual_hash != lower(module_hash))
        return refuse("SHA-256 mismatch for " + module_path);
      std::string format;
      if (!binary_format(module_bytes, target, &format, &validation_error))
        return refuse(target + ": " + validation_error);
      if (target == report.host) {
        report.module.target = target;
        report.module.path = module_path;
        report.module.sha256 = actual_hash;
        report.module.format = format;
        report.module.size = module_size;
      }
    }
    if (!options.client_only && report.module.path.empty())
      return refuse("selected module was not verified");
    if (!options.client_only && zip.find("+mc-plugin.toml") == nullptr)
      return refuse("package has no +mc-plugin.toml");
    if (!options.client_only) {
      std::vector<std::pair<std::string, std::string>> declared_targets;
      for (const auto& [target, value] : target_items) {
        const pj::J* module = value.find("module");
        if (module != nullptr && module->is_string())
          declared_targets.emplace_back(target, module->as_string());
      }
      if (!have_runtime_manifest || runtime_manifest_bytes.empty())
        return refuse("runtime manifest was not inventoried");
      if (!read_runtime_library(runtime_manifest_bytes, &report.runtime_library,
                                &validation_error))
        return refuse(validation_error);
      if (!validate_runtime_library(report.runtime_library, declared_targets, report.host, true,
                                    &validation_error))
        return refuse(validation_error);
      // Executable binary content belongs only at the signed server module
      // path(s); a native payload hidden in assets or metadata is refused on
      // every platform. The check is deliberately independent of suffix.
      for (const ZipEntry& entry : zip.entries()) {
        if (entry.name.size() > 1 && entry.name.back() == '/')
          continue;
        if (entry.name == "mod.json" || entry.name == "mod.sig" ||
            server_modules.count(entry.name) != 0)
          continue;
        if (entry.uncompressed_size > kMaxClientAssetBytes)
          continue;
        std::vector<uint8_t> bytes;
        if (!read_bytes_entry(zip, entry, &bytes, &zip_error))
          return refuse(zip_error);
        if (native_asset(entry.name, bytes))
          return refuse("native binary outside declared server module: " + entry.name);
      }
    }

    const bool delivery = options.client_only || client_archive;
    std::vector<detail::ZipWriteEntry> payload;
    if (const pj::J* client = manifest.find("client"); client != nullptr) {
      if (!client->is_object())
        return refuse("client must be an object");
      std::string mode;
      if (const pj::J* mode_value = client->find("mode"); mode_value != nullptr) {
        if (!mode_value->is_string())
          return refuse("client.mode must be a string");
        mode = mode_value->as_string();
        if (mode != "none" && mode != "optional" && mode != "required")
          return refuse("client.mode must be none, optional or required");
      }
      if (const pj::J* module = client->find("module"); module != nullptr) {
        if (!module->is_object())
          return refuse("client.module must be an object");
        std::string client_path;
        std::string client_hash;
        uint64_t client_size = 0;
        if (!get_string(*module, "path", &client_path, &validation_error, "client.module.path") ||
            !get_string(*module, "sha256", &client_hash, &validation_error,
                        "client.module.sha256") ||
            !get_size(*module, "size", &client_size, &validation_error, "client.module.size"))
          return refuse(validation_error);
        if (!starts_with(client_path, "client/") || client_path.size() < 5 ||
            client_path.compare(client_path.size() - 5, 5, ".wasm") != 0)
          return refuse("client.module.path must be a .wasm file under client/");
        const ZipEntry* entry = zip.find(client_path);
        if (entry == nullptr)
          return refuse("missing client module " + client_path);
        if (entry->uncompressed_size != client_size)
          return refuse("size mismatch for " + client_path);
        std::vector<uint8_t> bytes;
        if (!read_bytes_entry(zip, *entry, &bytes, &zip_error))
          return refuse(zip_error);
        if (sha256_hex(bytes) != lower(client_hash))
          return refuse("SHA-256 mismatch for " + client_path);
        if (delivery) {
          constexpr uint8_t wasm_header[] = {0, 'a', 's', 'm', 0x0d, 0, 1, 0};
          if (server_modules.count(client_path) || bytes.size() < sizeof(wasm_header) ||
              !std::equal(std::begin(wasm_header), std::end(wasm_header), bytes.begin()))
            return refuse("invalid client WASM header: " + client_path);
          payload.push_back({client_path, std::move(bytes)});
        }
        if (mode != "none") {
          report.client_module = client_path;
          report.client_sha256 = lower(client_hash);
        }
      } else if (mode == "required" || mode == "optional") {
        return refuse("client.mode is " + mode + " but no client module is declared");
      }
      if (const pj::J* assets = client->find("assets"); assets != nullptr) {
        if (!assets->is_array())
          return refuse("client.assets must be an array");
        if (assets->array_items().size() > kMaxClientAssets)
          return refuse("client.assets has too many entries");
        for (const pj::J& asset : assets->array_items()) {
          if (!asset.is_object())
            return refuse("client.assets entries must be objects");
          std::string asset_path;
          std::string asset_hash;
          uint64_t asset_size = 0;
          if (!get_string(asset, "path", &asset_path, &validation_error, "client.assets.path") ||
              !get_string(asset, "sha256", &asset_hash, &validation_error,
                          "client.assets.sha256") ||
              !get_size(asset, "size", &asset_size, &validation_error, "client.assets.size"))
            return refuse(validation_error);
          if (!starts_with(asset_path, "assets/"))
            return refuse("client asset '" + asset_path + "' must be under assets/");
          const ZipEntry* entry = zip.find(asset_path);
          if (entry == nullptr)
            return refuse("missing client asset " + asset_path);
          if (entry->uncompressed_size != asset_size)
            return refuse("size mismatch for " + asset_path);
          std::vector<uint8_t> bytes;
          if (!read_bytes_entry(zip, *entry, &bytes, &zip_error))
            return refuse(zip_error);
          if (sha256_hex(bytes) != lower(asset_hash))
            return refuse("SHA-256 mismatch for " + asset_path);
          if (delivery) {
            if (server_modules.count(asset_path) || native_asset(asset_path, bytes))
              return refuse("native client asset is not allowed: " + asset_path);
            payload.push_back({asset_path, std::move(bytes)});
          }
        }
      }
    }

    if (const pj::J* depends = manifest.find("depends"); depends != nullptr) {
      if (!depends->is_array())
        return refuse("depends must be an array");
      std::unordered_set<std::string> dependency_ids;
      for (const pj::J& dependency : depends->array_items()) {
        std::string dependency_id;
        std::string dependency_range;
        if (!dependency.is_object() ||
            !get_string(dependency, "id", &dependency_id, &validation_error, "depends.id") ||
            !get_string(dependency, "range", &dependency_range, &validation_error, "depends.range"))
          return refuse(validation_error.empty() ? "each dependency must be an object"
                                                 : validation_error);
        if (!valid_version_range(dependency_range, &validation_error))
          return refuse(validation_error);
        if (!dependency_ids.insert(dependency_id).second)
          return refuse("duplicate dependency id " + dependency_id);
        report.dependencies.push_back({std::move(dependency_id), std::move(dependency_range)});
      }
    }

    if (auto reason = catalog_refusal(options, report); !reason.empty())
      return refuse(reason);
    if (delivery) {
      payload.push_back({"mod.json", std::move(manifest_bytes)});
      payload.push_back({"mod.sig", std::move(signature)});
      std::vector<uint8_t> encoded;
      if (!detail::encode_zip(std::move(payload), &encoded, &zip_error))
        return refuse(zip_error);
      if (encoded.size() > kMaxPackageBytes)
        return refuse("client pack is too large");
      if (options.client_only && zip.bytes() != encoded)
        return refuse("expected canonical client pack with only declared client content");
      report.client_archive_sha256 = sha256_hex(encoded);
      report.client_archive_size = encoded.size();
      if (report.client_archive_sha256.empty())
        return refuse("cannot hash client pack");
      if (client_archive)
        *client_archive = std::move(encoded);
    }
    report.status = "ready";
    report.ready = true;
    return report;
  } catch (const std::exception& e) {
    return refuse(std::string("verification failed: ") + e.what());
  }
}

VerifyReport verify_package(const fs::path& path, const VerifyOptions& options,
                            std::vector<uint8_t>* client_archive) {
  return verify_package_snapshot(path, options, nullptr, client_archive);
}

bool verify_extracted_package(const fs::path& directory, const VerifyOptions& options,
                              VerifyReport* report, std::string* error,
                              std::string* runtime_manifest) {
  const auto fail = [&](std::string message) {
    if (error != nullptr)
      *error = std::move(message);
    return false;
  };
  if (report == nullptr)
    return fail("missing verification report destination");
  std::error_code ec;
  detail::PortablePathStatus directory_status;
  if (!detail::portable_path_status(directory, &directory_status, ec) || ec ||
      !directory_status.directory || directory_status.symlink)
    return fail("extracted package is not a regular directory");
  const fs::path archive = directory / ".plusmc-archive";
  detail::PortablePathStatus archive_status;
  if (!detail::portable_path_status(archive, &archive_status, ec) || ec ||
      !archive_status.regular || archive_status.symlink)
    return fail("extracted package archive is missing or not a regular file");
  ZipArchive zip;
  VerifyReport verified = verify_package_snapshot(archive, options, &zip);
  if (!verified.ready)
    return fail(verified.reason.empty() ? "extracted package verification failed"
                                        : verified.reason);
  if (verified.signature != "signed")
    return fail("sealed package is not signed");
  std::string why;
  if (!tree_matches_snapshot(directory, zip, verified, true, &why))
    return fail(why);
  if (runtime_manifest != nullptr) {
    const ZipEntry* entry = zip.find("+mc-plugin.toml");
    if (entry == nullptr)
      return fail("extracted package has no +mc-plugin.toml");
    std::vector<uint8_t> bytes;
    std::string read_error;
    if (!zip.read(*entry, &bytes, &read_error))
      return fail(read_error);
    runtime_manifest->assign(bytes.begin(), bytes.end());
  }
  *report = std::move(verified);
  return true;
}

std::string check_catalog_configuration(const VerifyOptions& options) {
  ParsedCatalog catalog;
  bool configured = false;
  std::string refusal;
  if (!load_catalog(options, &catalog, &configured, &refusal))
    return refusal;
  return {};
}

std::string catalog_offer_refusal(const VerifyOptions& options,
                                  const std::vector<CatalogOffer>& offers) {
  ParsedCatalog catalog;
  bool configured = false;
  std::string refusal;
  if (!load_catalog(options, &catalog, &configured, &refusal))
    return refusal;
  if (!configured)
    return {};
  for (const CatalogOffer& offer : offers) {
    const std::string refusal = catalog_package_refusal(catalog, offer.id, offer.version,
                                                        offer.sha256, {}, false);
    if (!refusal.empty())
      return refusal;
  }
  return {};
}

bool verify_profile(const fs::path& directory, const std::string& revision,
                    const VerifyOptions& options, std::vector<VerifyReport>* reports,
                    std::string* error) {
  reports->clear();
  const auto fail = [&](std::string message) {
    *error = std::move(message);
    return false;
  };
  try {
    const auto regular = [](const fs::path& path) {
      return fs::is_regular_file(fs::symlink_status(path));
    };
    const auto marked = [&](const fs::path& root, const std::string& hash) {
      const auto marker = root / ".plusmc-installed";
      std::vector<uint8_t> bytes;
      return fs::is_directory(fs::symlink_status(root)) && regular(marker) &&
             fs::file_size(marker) == 65 && read_file(marker, &bytes, error) &&
             std::string(bytes.begin(), bytes.end()) == hash + "\n";
    };
    if (!digest_string(revision) || !marked(directory, revision))
      return fail("invalid installed revision");
    std::vector<std::string> hashes;
    std::set<fs::path> expected{directory / ".plusmc-installed"};
    if (regular(directory / ".plusmc-archive")) {
      hashes.push_back(revision);
    } else {
      const auto index = directory / "manifest.json";
      expected.insert(index);
      std::vector<uint8_t> bytes, seed;
      if (!regular(index) || fs::file_size(index) > kMaxManifestBytes || !read_file(index, &bytes, error))
        return fail("missing package-set index");
      const auto doc = pj::J::parse(std::string(bytes.begin(), bytes.end()));
      std::string hash;
      const auto* packs = doc.is_object() ? doc.find("packs") : nullptr;
      if (!packs || !packs->is_array() || packs->array_items().size() < 2 ||
          !get_string(doc, "sha256", &hash, error, "sha256") || hash != revision ||
          !fs::is_directory(fs::symlink_status(directory / "packages")))
        return fail("invalid package-set index");
      for (const auto& pack : packs->array_items()) {
        if (!pack.is_string() || !digest_string(pack.as_string()))
          return fail("invalid member hash");
        hashes.push_back(pack.as_string());
        seed.insert(seed.end(), hashes.back().begin(), hashes.back().end());
        seed.push_back('\n');
      }
      if (sha256_hex(seed) != revision)
        return fail("package-set digest mismatch");
    }
    std::vector<VerifyReport> checked;
    for (const auto& hash : hashes) {
      const auto root = hashes.size() == 1 ? directory : directory / "packages" / hash;
      const auto archive = root / ".plusmc-archive";
      if (!marked(root, hash) || !regular(archive))
        return fail("invalid installed package");
      expected.insert(root / ".plusmc-installed");
      expected.insert(root / kVerifiedMarkerName);
      expected.insert(archive);
      ZipArchive zip;
      auto client_policy = options;
      client_policy.client_only = true;
      auto report = verify_package_snapshot(archive, client_policy, &zip);
      if (!report.ready || report.signature != "signed" || report.archive_sha256 != hash)
        return fail(report.reason.empty() ? "installed archive mismatch" : report.reason);
      std::string marker_error;
      if (!marker_file_matches(root, report, &marker_error))
        return fail(marker_error);
      for (const auto& entry : zip.entries()) {
        if (ends_with(entry.name, "/"))
          continue;
        const auto path = root / entry.name;
        std::vector<uint8_t> original, installed;
        if (!expected.insert(path).second || !regular(path) ||
            fs::file_size(path) != entry.uncompressed_size || !zip.read(entry, &original, error) ||
            !read_file(path, &installed, error) || installed != original)
          return fail("installed file mismatch: " + entry.name);
      }
      checked.push_back(std::move(report));
    }
    for (const auto& entry : fs::recursive_directory_iterator(directory)) {
      const auto status = entry.symlink_status();
      if (!fs::is_directory(status) && (!fs::is_regular_file(status) || !expected.count(entry.path())))
        return fail("unexpected entry in installed revision");
    }
    const auto graph = resolve_package_dependencies(checked);
    for (std::size_t i = 0; i < checked.size(); ++i)
      if (!graph.accepted[i])
        return fail(graph.reasons[i]);
    *reports = std::move(checked);
    return true;
  } catch (const std::exception& e) {
    return fail(std::string("invalid installed profile: ") + e.what());
  }
}

DependencyResolution resolve_package_dependencies(const std::vector<VerifyReport>& packages) {
  DependencyResolution result;
  const std::size_t count = packages.size();
  result.accepted.resize(count, true);
  result.reasons.resize(count);
  std::unordered_map<std::string, std::vector<std::size_t>> by_id;

  for (std::size_t i = 0; i < count; ++i) {
    const VerifyReport& package = packages[i];
    if (!package.ready) {
      result.accepted[i] = false;
      result.reasons[i] = package.reason.empty() ? "package was not verified" : package.reason;
      continue;
    }
    by_id[package.id].push_back(i);
  }

  for (const auto& [id, indexes] : by_id) {
    if (indexes.size() < 2)
      continue;
    for (const std::size_t index : indexes) {
      result.accepted[index] = false;
      result.reasons[index] = "duplicate package id '" + id + "'";
    }
  }

  // Edges point from a dependency to its dependent, which is the order needed
  // by Kahn's algorithm below.
  std::vector<std::vector<std::size_t>> dependents(count);
  std::vector<std::vector<std::size_t>> dependencies(count);
  for (std::size_t i = 0; i < count; ++i) {
    if (!result.accepted[i])
      continue;
    for (const PackageDependency& dependency : packages[i].dependencies) {
      const auto found = by_id.find(dependency.id);
      if (found == by_id.end()) {
        result.accepted[i] = false;
        result.reasons[i] = "missing dependency '" + dependency.id + "'";
        break;
      }
      if (found->second.size() != 1) {
        result.accepted[i] = false;
        result.reasons[i] = "dependency '" + dependency.id + "' has duplicate package ids";
        break;
      }
      const std::size_t dependency_index = found->second.front();
      if (!packages[dependency_index].ready) {
        result.accepted[i] = false;
        result.reasons[i] = "dependency '" + dependency.id + "' is not verified";
        break;
      }
      std::string range_error;
      if (!version_in_range(dependency.range, packages[dependency_index].version, &range_error)) {
        result.accepted[i] = false;
        result.reasons[i] = "dependency '" + dependency.id + "' version " +
                            packages[dependency_index].version + " does not satisfy '" +
                            dependency.range + "'";
        break;
      }
      dependencies[i].push_back(dependency_index);
      dependents[dependency_index].push_back(i);
    }
  }

  // Use an iterative topological pass so a large untrusted package set cannot
  // exhaust the C++ call stack. Unemitted nodes are either cycle members or
  // transitively blocked by a cycle.
  std::vector<std::size_t> cycle_indegree(count, 0);
  std::queue<std::size_t> cycle_ready;
  for (std::size_t i = 0; i < count; ++i) {
    if (!result.accepted[i])
      continue;
    for (const std::size_t dependency_index : dependencies[i]) {
      if (result.accepted[dependency_index])
        ++cycle_indegree[i];
    }
    if (cycle_indegree[i] == 0)
      cycle_ready.push(i);
  }
  std::vector<bool> emitted(count, false);
  while (!cycle_ready.empty()) {
    const std::size_t dependency_index = cycle_ready.front();
    cycle_ready.pop();
    emitted[dependency_index] = true;
    for (const std::size_t dependent_index : dependents[dependency_index]) {
      if (result.accepted[dependent_index] && --cycle_indegree[dependent_index] == 0)
        cycle_ready.push(dependent_index);
    }
  }
  std::queue<std::size_t> refused;
  for (std::size_t i = 0; i < count; ++i) {
    if (result.accepted[i] && !emitted[i]) {
      result.accepted[i] = false;
      result.reasons[i] = "dependency graph contains a cycle affecting '" + packages[i].id + "'";
    }
  }
  for (std::size_t i = 0; i < count; ++i) {
    if (!result.accepted[i])
      refused.push(i);
  }
  while (!refused.empty()) {
    const std::size_t dependency_index = refused.front();
    refused.pop();
    for (const std::size_t dependent_index : dependents[dependency_index]) {
      if (!result.accepted[dependent_index])
        continue;
      result.accepted[dependent_index] = false;
      result.reasons[dependent_index] = "dependency '" + packages[dependency_index].id +
                                       "' was refused: " + result.reasons[dependency_index];
      refused.push(dependent_index);
    }
  }

  std::vector<std::size_t> indegree(count, 0);
  auto earlier = [&packages](std::size_t left, std::size_t right) {
    if (packages[left].id != packages[right].id)
      return packages[left].id < packages[right].id;
    if (packages[left].package != packages[right].package)
      return packages[left].package < packages[right].package;
    return left < right;
  };
  std::set<std::size_t, decltype(earlier)> ready(earlier);
  for (std::size_t i = 0; i < count; ++i) {
    if (!result.accepted[i])
      continue;
    for (const std::size_t dependency_index : dependencies[i]) {
      if (result.accepted[dependency_index])
        ++indegree[i];
    }
    if (indegree[i] == 0)
      ready.insert(i);
  }
  while (!ready.empty()) {
    const std::size_t dependency_index = *ready.begin();
    ready.erase(ready.begin());
    result.load_order.push_back(dependency_index);
    for (const std::size_t dependent_index : dependents[dependency_index]) {
      if (!result.accepted[dependent_index])
        continue;
      if (--indegree[dependent_index] == 0)
        ready.insert(dependent_index);
    }
  }
  return result;
}

ExtractReport extract_package(const fs::path& path, const fs::path& destination,
                              const ExtractOptions& options) {
  ExtractReport report;
  report.destination = destination.string();
  ZipArchive zip;
  report.verification = verify_package_snapshot(path, options.verify, &zip);
  if (!report.verification.ready) {
    report.error = report.verification.reason;
    return report;
  }
  if (destination.empty()) {
    report.error = "destination is empty";
    return report;
  }
  if (!options.expected_archive_sha256.empty() &&
      lower(options.expected_archive_sha256) != report.verification.archive_sha256) {
    report.error = "archive changed before extraction: expected SHA-256 " +
                   options.expected_archive_sha256 + ", got " +
                   report.verification.archive_sha256;
    return report;
  }
  if (!options.expected_id.empty() && options.expected_id != report.verification.id) {
    report.error = "archive changed before extraction: expected id " + options.expected_id +
                   ", got " + report.verification.id;
    return report;
  }
  if (!options.expected_version.empty() && options.expected_version != report.verification.version) {
    report.error = "archive changed before extraction: expected version " +
                   options.expected_version + ", got " + report.verification.version;
    return report;
  }
  // Normalize operator input before constructing a sibling staging path. In
  // particular, a trailing separator must not turn staging into a child of
  // the destination that will later be replaced.
  fs::path normalized_destination = destination.lexically_normal();
  while (normalized_destination != normalized_destination.root_path() &&
         normalized_destination.filename().empty())
    normalized_destination = normalized_destination.parent_path();
  if (normalized_destination == normalized_destination.root_path() ||
      normalized_destination == fs::path(".")) {
    report.error = "destination must be a non-root directory";
    return report;
  }
  detail::PackageDestinationLock lock;
  if (!lock.acquire(normalized_destination, &report.error)) {
    return report;
  }
  if (!detail::recover_interrupted_install(normalized_destination, &report.error)) {
    return report;
  }
  remove_stale_extract_staging(normalized_destination);

  std::error_code ec;
  detail::PortablePathStatus existing_status;
  if (!detail::portable_path_status(normalized_destination, &existing_status, ec)) {
    report.error = "cannot inspect extraction destination: " + ec.message();
    return report;
  }
  const bool destination_exists = existing_status.exists;
  if (destination_exists && !options.replace) {
    report.error = "destination already exists: " + normalized_destination.string();
    return report;
  }
  // Preserved plugin data must be a regular directory (or absent). Check
  // before cache reuse as well, so a non-directory `data` path is reported as
  // a refresh failure rather than silently accepted as a cache hit.
  if (options.preserve_data && destination_exists && existing_status.directory &&
      !existing_status.symlink) {
    std::error_code data_ec;
    const fs::path source_data = normalized_destination / "data";
    detail::PortablePathStatus data_status;
    if (!detail::portable_path_status(source_data, &data_status, data_ec)) {
      report.error = "cannot inspect existing plugin data: " + data_ec.message();
      return report;
    }
    if (data_status.exists && (data_status.symlink || !data_status.directory)) {
      report.error =
          "existing plugin data path is not a regular directory: " + source_data.string();
      return report;
    }
  }
  // Reuse a cache entry only when its marker matches the verified snapshot and
  // every non-data file is byte-identical. Mutable `data/` is preserved.
  if (destination_exists && options.replace) {
    std::string cache_error;
    if (tree_matches_snapshot(normalized_destination, zip, report.verification, true,
                              &cache_error)) {
      report.extracted = true;
      report.cache_hit = true;
      return report;
    }
  }

  fs::path temporary;
  try {
    if (!detail::reserve_package_directory(normalized_destination, ".extract-tmp-", &temporary,
                                           &report.error)) {
      return report;
    }
    std::string zip_error;
    for (const ZipEntry& entry : zip.entries()) {
      const fs::path target = temporary / fs::path(entry.name);
      if (!entry.name.empty() && entry.name.back() == '/') {
        if (!detail::portable_create_directories(target, ec) && ec) {
          report.error = "cannot create " + target.string() + ": " + ec.message();
          detail::portable_remove_all(temporary, ec);
          return report;
        }
        continue;
      }
      std::vector<uint8_t> bytes;
      if (!zip.read(entry, &bytes, &zip_error)) {
        report.error = zip_error;
        detail::portable_remove_all(temporary, ec);
        return report;
      }
      if (!target.parent_path().empty() &&
          !detail::portable_create_directories(target.parent_path(), ec) && ec) {
        report.error = "cannot create " + target.parent_path().string() + ": " + ec.message();
        detail::portable_remove_all(temporary, ec);
        return report;
      }
      if (!detail::portable_write_file(target, bytes.data(), bytes.size(), ec)) {
        report.error = "cannot write " + target.string() + ": " + ec.message();
        detail::portable_remove_all(temporary, ec);
        return report;
      }
    }
    // Retain the exact verified archive snapshot inside the extracted tree so
    // load/reload can cryptographically re-verify signature and content binding.
    const fs::path retained_archive = temporary / ".plusmc-archive";
    if (!detail::portable_write_file(retained_archive, zip.bytes().data(), zip.bytes().size(),
                                     ec)) {
      report.error = "cannot write " + retained_archive.string() + ": " + ec.message();
      detail::portable_remove_all(temporary, ec);
      return report;
    }

    if (options.test_hook == "extract") {
      report.error = "injected extraction failure";
      detail::portable_remove_all(temporary, ec);
      return report;
    }

    if (options.preserve_data) {
      std::string preserve_error;
      if (!preserve_plugin_data(normalized_destination, temporary, &preserve_error)) {
        report.error = preserve_error;
        detail::portable_remove_all(temporary, ec);
        return report;
      }
    }

    if (!write_marker_file(temporary, report.verification, &report.error)) {
      detail::portable_remove_all(temporary, ec);
      return report;
    }
    if (options.test_hook == "marker") {
      report.error = "injected marker failure";
      detail::portable_remove_all(temporary, ec);
      return report;
    }
    std::string staged_error;
    if (!tree_matches_snapshot(temporary, zip, report.verification, true, &staged_error)) {
      report.error = "staged extraction failed verification: " + staged_error;
      detail::portable_remove_all(temporary, ec);
      return report;
    }
    if (options.test_hook == "publish") {
      report.error = "injected publish failure";
      detail::portable_remove_all(temporary, ec);
      return report;
    }
    if (!detail::install_package_path(temporary, normalized_destination, options.replace,
                                      &report.error)) {
      detail::portable_remove_all(temporary, ec);
      return report;
    }
    report.extracted = true;
    return report;
  } catch (const std::exception& e) {
    if (!temporary.empty()) {
      std::error_code cleanup;
      detail::portable_remove_all(temporary, cleanup);
    }
    report.error = std::string("extraction failed: ") + e.what();
    return report;
  }
}

} // namespace mc::modapi
