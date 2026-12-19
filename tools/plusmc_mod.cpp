// SPDX-License-Identifier: GPL-3.0-or-later
//
// `plusmc-mod` is the server-side preflight for `.pmcmod` packages. It does
// not load a module: it checks the archive, signature, hashes, version ranges,
// host target and native binary header, then prints the decision.

#include <algorithm>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <accctrl.h>
#include <aclapi.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "modapi/abi_sync.h"
#include "modapi/mod_build.h"
#include "modapi/mod_pack.h"
#include "modapi/package_install.h"
#include "modapi/mod_package.h"
#include "modapi/mod_watch.h"

namespace {

namespace fs = std::filesystem;

void usage() {
  std::cout << "usage:\n"
            << "  plusmc-mod verify <package.pmcmod> [--client] [--key <public.pem>]...\n"
            << "                   [--catalog <file> --catalog-key <root.pem>]\n"
            << "                   [--host <target>] [--engine <version>] [--abi <version>]\n"
            << "                   [--allow-unsigned]\n"
            << "  plusmc-mod pack --dir <staging> --out <package.pmcmod> [--key <private.pem>]\n"
            << "  plusmc-mod extract <package.pmcmod> --out <dir> [--key <public.pem>]...\n"
            << "                   [--catalog <file> --catalog-key <root.pem>]\n"
            << "                   [--allow-unsigned] [--replace]\n"
            << "  plusmc-mod client-pack <package.pmcmod> --key <public.pem> --out <file.pmcpack>\n"
            << "  plusmc-mod host\n"
            << "  plusmc-mod keygen --private <key.pem> --public <key.pem>\n"
            << "  plusmc-mod sign --key <private.pem> --in <mod.json> --out <mod.sig>\n"
            << "  plusmc-mod sync-headers [--check] [--root <repo-root>]\n"
            << "                       [--abi <client_abi.rs> --header <client_abi.h>]\n"
            << "  plusmc-mod build <project-dir> --out <dir>\n"
            << "                   [--targets all|host|<target>,...] [--zig <path>]\n"
            << "                   [--jobs <n>] [--root <repo-root>] [--cargo <path>]\n"
            << "                   [--cmake <path>] [--command-timeout-ms <n>] [--json]\n"
            << "  plusmc-mod watch <project-dir> --out <dir> [--interval-ms <n>]\n"
            << "                   [--max-builds <n>] [--once] [--benchmark <n>]\n"
            << "                   [--json] [--targets ...] [--root <repo-root>]\n";
}

int fail(const std::string& message) {
  std::cerr << "plusmc-mod: " << message << "\n";
  return 2;
}

bool read_file(const fs::path& path, std::string* out, std::string* error) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    *error = "cannot read " + path.string();
    return false;
  }
  out->assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  return true;
}

bool write_file(const fs::path& path, const void* data, std::size_t size, std::string* error) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    *error = "cannot write " + path.string();
    return false;
  }
  out.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
  out.close();
  if (!out) {
    *error = "write failed: " + path.string();
    return false;
  }
  return true;
}

#if defined(_WIN32)
fs::path windows_extended_path(const fs::path& path) {
  std::error_code ec;
  fs::path absolute = path.is_absolute() ? path : fs::absolute(path, ec);
  if (ec)
    absolute = path;
  std::wstring text = absolute.lexically_normal().wstring();
  for (wchar_t& c : text)
    if (c == L'/')
      c = L'\\';
  if (text.rfind(L"\\\\?\\", 0) == 0 || text.rfind(L"\\\\.\\", 0) == 0)
    return fs::path(text);
  if (text.rfind(L"\\\\", 0) == 0)
    return fs::path(L"\\\\?\\UNC\\" + text.substr(2));
  if (text.size() >= 2 && text[1] == L':')
    return fs::path(L"\\\\?\\" + text);
  return absolute;
}

// Create or replace a private key with an owner-only protected DACL from the
// first byte written, including paths longer than MAX_PATH.
bool write_private_bytes(const fs::path& path, const char* data, std::size_t size,
                         std::string* error) {
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
    *error = "cannot open current user token for private key ACL";
    return false;
  }
  DWORD needed = 0;
  GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
  std::vector<unsigned char> buffer(needed);
  if (needed == 0 ||
      !GetTokenInformation(token, TokenUser, buffer.data(), needed, &needed)) {
    CloseHandle(token);
    *error = "cannot query current user for private key ACL";
    return false;
  }
  CloseHandle(token);
  TOKEN_USER* user = reinterpret_cast<TOKEN_USER*>(buffer.data());
  EXPLICIT_ACCESSW access{};
  access.grfAccessPermissions = FILE_ALL_ACCESS;
  access.grfAccessMode = SET_ACCESS;
  access.grfInheritance = NO_INHERITANCE;
  access.Trustee.TrusteeForm = TRUSTEE_IS_SID;
  access.Trustee.ptstrName = reinterpret_cast<LPWSTR>(user->User.Sid);
  PACL acl = nullptr;
  if (SetEntriesInAclW(1, &access, nullptr, &acl) != ERROR_SUCCESS || acl == nullptr) {
    *error = "cannot build owner-only private key ACL";
    return false;
  }
  SECURITY_DESCRIPTOR descriptor{};
  if (!InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) ||
      !SetSecurityDescriptorDacl(&descriptor, TRUE, acl, FALSE)) {
    LocalFree(acl);
    *error = "cannot initialize private key security descriptor";
    return false;
  }
  if (!SetSecurityDescriptorControl(&descriptor, SE_DACL_PROTECTED, SE_DACL_PROTECTED)) {
    LocalFree(acl);
    *error = "cannot protect private key security descriptor";
    return false;
  }
  SECURITY_ATTRIBUTES attributes{sizeof(attributes), &descriptor, FALSE};
  const std::wstring wide = windows_extended_path(path).wstring();
  // WRITE_DAC is required for SetSecurityInfo. CreateFileW ignores
  // lpSecurityDescriptor when it opens an existing file, so the protected DACL
  // must also be enforced on the opened handle before writing key material.
  HANDLE file = CreateFileW(wide.c_str(), GENERIC_WRITE | GENERIC_READ | WRITE_DAC, 0,
                            &attributes, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    const DWORD code = GetLastError();
    LocalFree(acl);
    *error = "cannot create private key " + path.string() + " (Windows error " +
             std::to_string(static_cast<unsigned long>(code)) + ")";
    return false;
  }
  // CreateFileW can retain an existing file's old DACL; enforce the protected
  // owner-only ACL on the opened handle before writing any key material.
  const DWORD acl_code = SetSecurityInfo(
      file, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
      nullptr, nullptr, acl, nullptr);
  if (acl_code != ERROR_SUCCESS) {
    CloseHandle(file);
    DeleteFileW(wide.c_str());
    LocalFree(acl);
    *error = "cannot restrict private key ACL (Windows error " +
             std::to_string(static_cast<unsigned long>(acl_code)) + ")";
    return false;
  }
  LocalFree(acl);
  bool ok = true;
  std::size_t offset = 0;
  while (offset < size) {
    DWORD written = 0;
    const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(size - offset, 1u << 20));
    if (!WriteFile(file, data + offset, chunk, &written, nullptr) || written == 0) {
      ok = false;
      break;
    }
    offset += written;
  }
  if (ok)
    ok = FlushFileBuffers(file) != 0;
  CloseHandle(file);
  if (!ok) {
    DeleteFileW(wide.c_str());
    *error = "cannot write private key " + path.string();
    return false;
  }
  return true;
}
#else
bool write_private_bytes(const fs::path& path, const char* data, std::size_t size,
                         std::string* error) {
  const std::string native = path.string();
  int fd = ::open(native.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0) {
    *error = "cannot create private key " + path.string() + ": " + std::strerror(errno);
    return false;
  }
  struct stat status{};
  if (::fstat(fd, &status) != 0 || !S_ISREG(status.st_mode) ||
      ::fchmod(fd, S_IRUSR | S_IWUSR) != 0) {
    const int code = errno;
    ::close(fd);
    *error = "cannot restrict private key permissions: " + std::string(std::strerror(code));
    return false;
  }
  std::size_t offset = 0;
  bool ok = true;
  while (offset < size) {
    const ssize_t written = ::write(fd, data + offset, size - offset);
    if (written < 0 && errno == EINTR)
      continue;
    if (written <= 0) {
      ok = false;
      break;
    }
    offset += static_cast<std::size_t>(written);
  }
  if (::close(fd) != 0)
    ok = false;
  if (!ok) {
    ::unlink(native.c_str());
    *error = "cannot write private key " + path.string();
    return false;
  }
  return true;
}
#endif

int keygen(const fs::path& private_path, const fs::path& public_path) {
  EVP_PKEY_CTX* context = EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr);
  if (context == nullptr)
    return fail("OpenSSL is unavailable");
  EVP_PKEY* key = nullptr;
  const bool generated = EVP_PKEY_keygen_init(context) == 1 && EVP_PKEY_keygen(context, &key) == 1;
  EVP_PKEY_CTX_free(context);
  if (!generated || key == nullptr)
    return fail("cannot generate an Ed25519 key");

  std::string key_error;
  bool ok = false;
  BIO* private_bio = BIO_new(BIO_s_mem());
  if (private_bio != nullptr &&
      PEM_write_bio_PrivateKey(private_bio, key, nullptr, nullptr, 0, nullptr, nullptr) == 1) {
    char* bytes = nullptr;
    const long length = BIO_get_mem_data(private_bio, &bytes);
    ok = bytes != nullptr && length > 0 &&
         write_private_bytes(private_path, bytes, static_cast<std::size_t>(length), &key_error);
  }
  if (private_bio != nullptr)
    BIO_free(private_bio);
  if (!ok && key_error.empty())
    key_error = "cannot encode private key";
  FILE* public_file = ok ? std::fopen(public_path.string().c_str(), "wb") : nullptr;
  if (public_file == nullptr) {
    ok = false;
  } else {
    ok = PEM_write_PUBKEY(public_file, key) == 1;
    std::fclose(public_file);
  }
  EVP_PKEY_free(key);
  if (!ok) {
    std::error_code ignored;
    fs::remove(private_path, ignored);
    return fail(key_error.empty() ? "cannot write the key pair" : key_error);
  }
  return 0;
}

int sign(const fs::path& key_path, const fs::path& input_path, const fs::path& output_path) {
  std::string message;
  std::string error;
  if (!read_file(input_path, &message, &error))
    return fail(error);

  FILE* key_file = std::fopen(key_path.string().c_str(), "rb");
  if (key_file == nullptr)
    return fail("cannot read private key " + key_path.string());
  EVP_PKEY* key = PEM_read_PrivateKey(key_file, nullptr, nullptr, nullptr);
  std::fclose(key_file);
  if (key == nullptr)
    return fail("cannot parse private key " + key_path.string());
  if (EVP_PKEY_base_id(key) != EVP_PKEY_ED25519) {
    EVP_PKEY_free(key);
    return fail("private key is not Ed25519");
  }

  EVP_MD_CTX* context = EVP_MD_CTX_new();
  if (context == nullptr) {
    EVP_PKEY_free(key);
    return fail("OpenSSL is unavailable");
  }
  std::size_t signature_size = 0;
  bool ok =
      EVP_DigestSignInit(context, nullptr, nullptr, nullptr, key) == 1 &&
      EVP_DigestSign(context, nullptr, &signature_size,
                     reinterpret_cast<const unsigned char*>(message.data()), message.size()) == 1;
  std::vector<uint8_t> signature(signature_size);
  if (ok)
    ok =
        EVP_DigestSign(context, signature.data(), &signature_size,
                       reinterpret_cast<const unsigned char*>(message.data()), message.size()) == 1;
  EVP_MD_CTX_free(context);
  EVP_PKEY_free(key);
  if (!ok)
    return fail("cannot sign " + input_path.string());
  signature.resize(signature_size);
  if (!write_file(output_path, signature.data(), signature.size(), &error))
    return fail(error);
  return 0;
}

int verify(const std::string& package, const mc::modapi::VerifyOptions& options) {
  const mc::modapi::VerifyReport report = mc::modapi::verify_package(package, options);
  std::cout << "status: " << report.status << "\n";
  std::cout << "package: " << report.package << "\n";
  std::cout << "archive sha256: " << report.archive_sha256 << "\n";
  std::cout << "id: " << report.id << "\n";
  std::cout << "name: " << report.name << "\n";
  std::cout << "version: " << report.version << "\n";
  std::cout << "host: " << report.host << "\n";
  std::cout << "engine: " << report.engine << "\n";
  std::cout << "abi: " << report.api << "\n";
  std::cout << "author sha256: " << report.signer_sha256 << "\n";
  std::cout << "signature: " << report.signature << "\n";
  if (!report.module.target.empty()) {
    std::cout << "target: " << report.module.target << "\n";
    std::cout << "module: " << report.module.path << "\n";
    std::cout << "module format: " << report.module.format << "\n";
    std::cout << "module sha256: " << report.module.sha256 << "\n";
    std::cout << "module size: " << report.module.size << "\n";
  }
  if (!report.reason.empty())
    std::cout << "reason: " << report.reason << "\n";
  for (const std::string& note : report.notes)
    std::cout << "note: " << note << "\n";
  return report.ready ? 0 : 1;
}


int sync_headers_command(int argc, char** argv) {
  fs::path abi;
  fs::path header;
  fs::path root;
  bool check = false;
  for (int i = 2; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--abi" && i + 1 < argc)
      abi = argv[++i];
    else if (arg == "--header" && i + 1 < argc)
      header = argv[++i];
    else if (arg == "--root" && i + 1 < argc)
      root = argv[++i];
    else if (arg == "--check")
      check = true;
    else
      return fail("unknown sync-headers argument " + arg);
  }
  if (abi.empty() != header.empty())
    return fail("sync-headers needs --abi and --header together");
  if (!root.empty() && !abi.empty())
    return fail("use either --root or --abi/--header, not both");
  if (abi.empty()) {
    const fs::path base = root.empty() ? mc::modapi::default_source_root() : root;
    abi = base / "sdk" / "abi" / "client_abi.rs";
    header = base / "sdk" / "include" / "plusmc" / "generated" / "client_abi.h";
  }
  mc::modapi::AbiSyncResult result;
  if (!mc::modapi::sync_client_abi_files(abi, header, check, &result)) {
    std::cerr << "plusmc-mod: " << result.error << "\n";
    return 1;
  }
  if (check)
    std::cout << "header in sync: " << header.string() << "\n";
  else if (result.changed)
    std::cout << "synced: " << header.string() << "\n";
  else
    std::cout << "header in sync: " << header.string() << "\n";
  return 0;
}

void handle_build_cancel(int) {
  mc::modapi::request_build_cancel();
}


int watch_command(int argc, char** argv) {
  if (argc < 3) {
    usage();
    return 2;
  }
  if (argv[2][0] == '-')
    return fail("watch needs <project-dir> before options");
  mc::modapi::BuildOptions options;
  options.project_dir = argv[2];
  bool json = false;
  bool once = false;
  long benchmark_iterations = 0;
  long max_builds = 0;
  long interval_ms = 500;
  bool interval_specified = false;
  long debounce_ms = 0;
  const auto parse_long = [&](int& index, long minimum, long maximum, long* out) -> bool {
    const std::string value = argv[++index];
    char* end = nullptr;
    const long parsed = std::strtol(value.c_str(), &end, 10);
    if (end == value.c_str() || *end != '\0' || parsed < minimum || parsed > maximum)
      return false;
    *out = parsed;
    return true;
  };
  for (int i = 3; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--out" && i + 1 < argc)
      options.output_dir = argv[++i];
    else if (arg == "--targets" && i + 1 < argc)
      options.targets = argv[++i];
    else if (arg == "--root" && i + 1 < argc)
      options.source_root = argv[++i];
    else if (arg == "--zig" && i + 1 < argc)
      options.zig_executable = argv[++i];
    else if (arg == "--cargo" && i + 1 < argc)
      options.cargo_executable = argv[++i];
    else if (arg == "--cmake" && i + 1 < argc)
      options.cmake_executable = argv[++i];
    else if (arg == "--jobs" && i + 1 < argc) {
      long value = 0;
      if (!parse_long(i, 1, 256, &value))
        return fail("--jobs needs an integer in 1..256");
      options.jobs = static_cast<int>(value);
    } else if (arg == "--command-timeout-ms" && i + 1 < argc) {
      long value = 0;
      if (!parse_long(i, 1, 3600000, &value))
        return fail("--command-timeout-ms needs an integer in 1..3600000");
      options.command_timeout_ms = static_cast<int>(value);
    } else if (arg == "--interval-ms" && i + 1 < argc) {
      if (!parse_long(i, 1, 60000, &interval_ms))
        return fail("--interval-ms needs an integer in 1..60000");
      interval_specified = true;
    } else if (arg == "--debounce-ms" && i + 1 < argc) {
      if (!parse_long(i, 0, 60000, &debounce_ms))
        return fail("--debounce-ms needs an integer in 0..60000");
    } else if (arg == "--max-builds" && i + 1 < argc) {
      if (!parse_long(i, 1, 100000, &max_builds))
        return fail("--max-builds needs an integer in 1..100000");
    } else if (arg == "--benchmark" && i + 1 < argc) {
      if (!parse_long(i, 1, 100000, &benchmark_iterations))
        return fail("--benchmark needs an integer in 1..100000");
    } else if (arg == "--once") {
      once = true;
    } else if (arg == "--json") {
      json = true;
    } else {
      return fail("unknown watch argument " + arg);
    }
  }
  std::signal(SIGINT, handle_build_cancel);
  std::signal(SIGTERM, handle_build_cancel);
#ifdef SIGBREAK
  std::signal(SIGBREAK, handle_build_cancel);
#endif

  std::vector<fs::path> excluded;
  if (!options.output_dir.empty())
    excluded.push_back(options.output_dir);
  mc::modapi::ProjectWatchState watcher(options.project_dir, excluded);
  std::string error;
  mc::modapi::ProjectWatchStats stats;
  if (benchmark_iterations > 0) {
    const auto start = std::chrono::steady_clock::now();
    if (!watcher.scan(&stats, &error))
      return fail(error);
    long changed_scans = 0;
    for (long i = 0; i < benchmark_iterations; ++i) {
      // When an explicit poll interval is given, exercise the same cadence as
      // the live watch loop: wait one interval, then rescan.
      if (interval_specified && interval_ms > 0) {
        const auto wake = std::chrono::steady_clock::now() + std::chrono::milliseconds(interval_ms);
        while (std::chrono::steady_clock::now() < wake && !mc::modapi::build_cancel_requested())
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (mc::modapi::build_cancel_requested())
          return 1;
      }
      if (!watcher.scan(&stats, &error))
        return fail(error);
      if (stats.changed)
        ++changed_scans;
    }
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count();
    if (json) {
      std::cout << "{\"files\":" << watcher.file_count()
                << ",\"iterations\":" << benchmark_iterations
                << ",\"interval_ms\":" << interval_ms
                << ",\"changed_scans\":" << changed_scans
                << ",\"elapsed_ms\":" << elapsed_ms << "}\n";
    } else {
      std::cout << "watch benchmark: files=" << watcher.file_count()
                << " iterations=" << benchmark_iterations
                << " interval_ms=" << interval_ms
                << " changed_scans=" << changed_scans
                << " elapsed_ms=" << elapsed_ms << "\n";
    }
    return 0;
  }

  long attempts = 0;
  while (!mc::modapi::build_cancel_requested()) {
    if (!watcher.scan(&stats, &error))
      return fail(error);
    if (stats.changed) {
      if (debounce_ms > 0) {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(debounce_ms);
        while (std::chrono::steady_clock::now() < deadline &&
               !mc::modapi::build_cancel_requested())
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (mc::modapi::build_cancel_requested())
          break;
      }
      if (!json)
        std::cout << "watch: change detected, building" << std::endl;
      mc::modapi::BuildResult result;
      const bool ok = mc::modapi::build_mod_project(options, &result);
      ++attempts;
      if (json) {
        std::cout << mc::modapi::build_result_json(result) << "\n" << std::flush;
      } else if (ok) {
        std::cout << "watch: built " << result.name << " for "
                  << result.artifacts.size() << " target(s)" << std::endl;
      } else {
        std::cerr << "plusmc-mod: " << result.error << std::endl;
      }
      if (mc::modapi::build_cancel_requested())
        break;
      if (once || (max_builds > 0 && attempts >= max_builds))
        break;
    } else if (once) {
      break;
    }
    const auto wake = std::chrono::steady_clock::now() + std::chrono::milliseconds(interval_ms);
    while (std::chrono::steady_clock::now() < wake &&
           !mc::modapi::build_cancel_requested())
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return mc::modapi::build_cancel_requested() ? 1 : 0;
}

int build_command(int argc, char** argv) {
  if (argc < 3) {
    usage();
    return 2;
  }
  if (argv[2][0] == '-') return fail("build needs <project-dir> before options");
  mc::modapi::BuildOptions options;
  options.project_dir = argv[2];
  bool json = false;
  for (int i = 3; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--out" && i + 1 < argc)
      options.output_dir = argv[++i];
    else if (arg == "--targets" && i + 1 < argc)
      options.targets = argv[++i];
    else if (arg == "--root" && i + 1 < argc)
      options.source_root = argv[++i];
    else if (arg == "--zig" && i + 1 < argc)
      options.zig_executable = argv[++i];
    else if (arg == "--cargo" && i + 1 < argc)
      options.cargo_executable = argv[++i];
    else if (arg == "--cmake" && i + 1 < argc)
      options.cmake_executable = argv[++i];
    else if (arg == "--jobs" && i + 1 < argc) {
      const std::string value = argv[++i];
      char* end = nullptr;
      const long parsed = std::strtol(value.c_str(), &end, 10);
      if (end == value.c_str() || *end != '\0' || parsed < 1 || parsed > 256)
        return fail("--jobs needs an integer in 1..256");
      options.jobs = static_cast<int>(parsed);
    } else if (arg == "--command-timeout-ms" && i + 1 < argc) {
      const std::string value = argv[++i];
      char* end = nullptr;
      const long parsed = std::strtol(value.c_str(), &end, 10);
      if (end == value.c_str() || *end != '\0' || parsed < 1 || parsed > 3600000)
        return fail("--command-timeout-ms needs an integer in 1..3600000");
      options.command_timeout_ms = static_cast<int>(parsed);
    } else if (arg == "--json") {
      json = true;
    } else {
      return fail("unknown build argument " + arg);
    }
  }
  std::signal(SIGINT, handle_build_cancel);
  std::signal(SIGTERM, handle_build_cancel);
#ifdef SIGBREAK
  std::signal(SIGBREAK, handle_build_cancel);
#endif
  mc::modapi::BuildResult result;
  const bool ok = mc::modapi::build_mod_project(options, &result);
  if (json) {
    std::cout << mc::modapi::build_result_json(result) << "\n";
  } else if (ok) {
    const fs::path root =
        options.source_root.empty() ? mc::modapi::default_source_root() : options.source_root;
    std::cout << "header in sync: "
              << (root / "sdk" / "include" / "plusmc" / "generated" / "client_abi.h").string()
              << "\n";
    std::cout << "built " << result.name << " (" << result.language << ", " << result.kind
              << ") for " << result.artifacts.size() << " target(s)\n";
    for (const auto& artifact : result.artifacts)
      std::cout << "  " << artifact.target << ": " << artifact.path.string() << " ("
                << artifact.format << ", " << artifact.size << " bytes)\n";
  } else {
    std::cerr << "plusmc-mod: " << result.error << "\n";
  }
  return ok ? 0 : 1;
}
} // namespace


int main(int argc, char** argv) {
  if (argc < 2) {
    usage();
    return 2;
  }
  const std::string command = argv[1];
  if (command == "sync-headers")
    return sync_headers_command(argc, argv);
  if (command == "build")
    return build_command(argc, argv);
  if (command == "watch")
    return watch_command(argc, argv);
  if (command == "host") {
    std::cout << mc::modapi::current_host_target() << "\n";
    return 0;
  }
  if (command == "keygen") {
    fs::path private_path;
    fs::path public_path;
    for (int i = 2; i < argc; ++i) {
      const std::string arg = argv[i];
      if (arg == "--private" && i + 1 < argc)
        private_path = argv[++i];
      else if (arg == "--public" && i + 1 < argc)
        public_path = argv[++i];
      else
        return fail("unknown keygen argument " + arg);
    }
    if (private_path.empty() || public_path.empty())
      return fail("keygen needs --private and --public");
    return keygen(private_path, public_path);
  }
  if (command == "sign") {
    fs::path key_path;
    fs::path input_path;
    fs::path output_path;
    for (int i = 2; i < argc; ++i) {
      const std::string arg = argv[i];
      if (arg == "--key" && i + 1 < argc)
        key_path = argv[++i];
      else if (arg == "--in" && i + 1 < argc)
        input_path = argv[++i];
      else if (arg == "--out" && i + 1 < argc)
        output_path = argv[++i];
      else
        return fail("unknown sign argument " + arg);
    }
    if (key_path.empty() || input_path.empty() || output_path.empty())
      return fail("sign needs --key, --in and --out");
    return sign(key_path, input_path, output_path);
  }
  if (command == "pack") {
    fs::path source;
    fs::path output;
    fs::path key;
    for (int i = 2; i < argc; ++i) {
      const std::string arg = argv[i];
      if (arg == "--dir" && i + 1 < argc)
        source = argv[++i];
      else if (arg == "--out" && i + 1 < argc)
        output = argv[++i];
      else if (arg == "--key" && i + 1 < argc)
        key = argv[++i];
      else
        return fail("unknown pack argument " + arg);
    }
    if (source.empty() || output.empty())
      return fail("pack needs --dir and --out");
    mc::modapi::PackOptions options;
    options.source_dir = source;
    options.output_path = output;
    options.signing_key = key;
    const mc::modapi::PackReport report = mc::modapi::pack_directory(options);
    if (!report.ok)
      return fail(report.error);
    std::cout << "packed: " << output.string() << "\n";
    std::cout << "archive sha256: " << report.archive_sha256 << "\n";
    return 0;
  }
  if (command == "extract") {
    if (argc < 3) {
      usage();
      return 2;
    }
    const std::string package = argv[2];
    fs::path destination;
    bool replace = false;
    mc::modapi::ExtractOptions options;
    for (int i = 3; i < argc; ++i) {
      const std::string arg = argv[i];
      if (arg == "--out" && i + 1 < argc)
        destination = argv[++i];
      else if (arg == "--key" && i + 1 < argc)
        options.verify.trusted_keys.emplace_back(argv[++i]);
      else if (arg == "--catalog" && i + 1 < argc)
        options.verify.catalog = argv[++i];
      else if (arg == "--catalog-key" && i + 1 < argc)
        options.verify.catalog_key = argv[++i];
      else if (arg == "--host" && i + 1 < argc)
        options.verify.host_target = argv[++i];
      else if (arg == "--engine" && i + 1 < argc)
        options.verify.engine_version = argv[++i];
      else if (arg == "--abi" && i + 1 < argc)
        options.verify.abi_version = argv[++i];
      else if (arg == "--allow-unsigned")
        options.verify.allow_unsigned = true;
      else if (arg == "--replace")
        replace = true;
      else if (arg == "--preserve-data")
        options.preserve_data = true;
      else if (arg == "--test-fault" && i + 1 < argc)
        options.test_hook = argv[++i];
      else
        return fail("unknown extract argument " + arg);
    }
    if (destination.empty())
      return fail("extract needs --out");
    options.replace = replace;
    const mc::modapi::ExtractReport report =
        mc::modapi::extract_package(package, destination, options);
    if (!report.extracted) {
      std::cout << "status: refused\n";
      std::cout << "reason: " << report.error << "\n";
      return 1;
    }
    std::cout << "status: extracted\n";
    std::cout << "cache: " << (report.cache_hit ? "hit" : "rebuilt") << "\n";
    std::cout << "package: " << report.verification.package << "\n";
    std::cout << "destination: " << report.destination << "\n";
    std::cout << "archive sha256: " << report.verification.archive_sha256 << "\n";
    std::cout << "id: " << report.verification.id << "\n";
    std::cout << "version: " << report.verification.version << "\n";
    return 0;
  }
  if (command == "verify" || command == "client-pack") {
    fs::path output;
    if (argc < 3) {
      usage();
      return 2;
    }
    mc::modapi::VerifyOptions options;
    const std::string package = argv[2];
    for (int i = 3; i < argc; ++i) {
      const std::string arg = argv[i];
      if (arg == "--key" && i + 1 < argc)
        options.trusted_keys.emplace_back(argv[++i]);
      else if (arg == "--catalog" && i + 1 < argc)
        options.catalog = argv[++i];
      else if (arg == "--catalog-key" && i + 1 < argc)
        options.catalog_key = argv[++i];
      else if (arg == "--host" && i + 1 < argc)
        options.host_target = argv[++i];
      else if (arg == "--engine" && i + 1 < argc)
        options.engine_version = argv[++i];
      else if (arg == "--abi" && i + 1 < argc)
        options.abi_version = argv[++i];
      else if (command == "client-pack" && arg == "--out" && i + 1 < argc)
        output = argv[++i];
      else if (command == "verify" && arg == "--client")
        options.client_only = true;
      else if (command == "verify" && arg == "--allow-unsigned")
        options.allow_unsigned = true;
      else
        return fail("unknown verify argument " + arg);
    }
    if (command == "verify")
      return verify(package, options);
    if (output.empty())
      return fail("client-pack needs --out");
    std::vector<uint8_t> bytes;
    const auto report = mc::modapi::verify_package(package, options, &bytes);
    if (!report.ready) {
      std::cerr << "client-pack refused: " << report.reason << "\n";
      return 1;
    }
    fs::path scratch;
    std::string error;
    if (!mc::modapi::detail::reserve_package_directory(output, ".export-", &scratch, &error))
      return fail(error);
    const auto staged = scratch / "pack";
    const bool installed = write_file(staged, bytes.data(), bytes.size(), &error) &&
        mc::modapi::detail::install_package_path(staged, output, false, &error);
    std::error_code ec;
    fs::remove_all(scratch, ec);
    if (!installed)
      return fail(error);
    std::cout << "client sha256: " << report.client_archive_sha256 << "\n"
              << "client bytes: " << report.client_archive_size << "\n";
    return 0;
  }
  usage();
  return 2;
}
