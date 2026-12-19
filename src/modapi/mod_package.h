// SPDX-License-Identifier: GPL-3.0-or-later
//
// Server-side preflight for `.pmcmod` packages (docs/MOD_DISTRIBUTION.md,
// Phase 13A). This is deliberately a verifier, not a loader: it decides
// whether a package may be handed to the existing native plugin host, and
// explains a refusal without executing anything from the package.

#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace mc::modapi {

struct VerifyOptions {
  // Public keys the operator trusts. Each is a PEM public key, a raw 32-byte
  // Ed25519 key, or 64 hex characters (optionally prefixed `ed25519:`).
  std::vector<std::filesystem::path> trusted_keys;
  // Empty means "this build's host". A non-empty value is for inspecting a
  // package for another machine, not for pretending it is runnable here.
  std::string host_target;
  // Empty means the build's version / ABI.
  std::string engine_version;
  std::string abi_version;
  // Permit a package with no `mod.sig`. A present-but-invalid signature is
  // never excused by this flag.
  bool allow_unsigned = false;
  // Require a canonical signed client export. Server payloads must be absent.
  bool client_only = false;
  // Optional additional policy. Both the signed file and its pinned root are required.
  std::filesystem::path catalog;
  std::filesystem::path catalog_key;
};

struct ModuleReport {
  std::string target;
  std::string path;
  std::string sha256;
  std::string format;
  uint64_t size = 0;
};

struct PackageDependency {
  std::string id;
  std::string range;
};

struct VerifyReport {
  bool ready = false;
  std::string status;
  std::string reason;
  std::string package;
  std::string archive_sha256;
  std::string id;
  std::string name;
  std::string version;
  std::string host;
  std::string engine;
  std::string api;
  std::string engine_range;
  std::string signature;
  std::string signer_sha256;
  std::string client_module;
  std::string client_sha256;
  uint64_t archive_size = 0;
  std::string client_archive_sha256;
  uint64_t client_archive_size = 0;
  ModuleReport module;
  std::vector<PackageDependency> dependencies;
  // Runtime library path from the signed +mc-plugin.toml, if present.
  std::string runtime_library;
  std::vector<std::string> notes;
};

struct DependencyResolution {
  // True for individually verified packages whose complete dependency graph
  // resolves. Entries correspond to the input reports.
  std::vector<bool> accepted;
  std::vector<std::string> reasons;
  // Accepted package indexes in deterministic dependency-first load order.
  std::vector<std::size_t> load_order;
};

struct ExtractOptions {
  VerifyOptions verify;
  // Replace an existing destination directory only after a complete temp
  // extraction has succeeded. False keeps an operator's directory safe.
  bool replace = false;
  // Preserve the existing extracted plugin data directory when replacing a server package.
  // This is mutable runtime state, not archive content, and survives verified refreshes.
  // Preservation failures abort before the existing install is moved or replaced.
  bool preserve_data = false;
  // Optional identity/version/hash the caller already verified. They are
  // rechecked on the extraction snapshot before the cache destination is
  // touched, closing the verify-then-replace race.
  std::string expected_archive_sha256;
  std::string expected_id;
  std::string expected_version;
  // Deterministic fault-injection points used only by the extraction
  // transaction regression: "extract", "marker" and "publish".
  std::string test_hook;
};

struct ExtractReport {
  VerifyReport verification;
  bool extracted = false;
  bool cache_hit = false;
  std::string destination;
  std::string error;
};

// `macos-aarch64`, `macos-x86_64`, `linux-x86_64`, `linux-aarch64`,
// `windows-x86_64` or `windows-aarch64`; `"unsupported"` when the build does
// not recognise its own host.
std::string current_host_target();

// Verify a package without extracting it or loading its module. A refusal is a
// normal result with `ready == false`, not an exception.
// Derive the client export from this same verified snapshot when requested.
VerifyReport verify_package(const std::filesystem::path& path, const VerifyOptions& options,
                            std::vector<uint8_t>* client_archive = nullptr);

// Revalidate an extracted sealed package directory from its retained
// `.plusmc-archive`: verifies the Ed25519 signature with trusted keys, the
// archive/identity/version/engine binding, and byte-equality of every extracted
// file (mutable `data/` excluded) plus the v2 marker. Fails closed when the
// archive, signature, marker or any extracted file is missing, altered or
// symlinked. When `runtime_manifest` is not null, it receives the verified
// `+mc-plugin.toml` text from the archive snapshot so callers never parse
// mutable on-disk metadata after verification.
bool verify_extracted_package(const std::filesystem::path& directory,
                              const VerifyOptions& options, VerifyReport* report,
                              std::string* error, std::string* runtime_manifest = nullptr);

// Validate a configured catalog policy before any network or package action.
// Empty options return an empty string. A partially configured, missing,
// unreadable, invalid or expired catalog returns a refusal reason so callers
// fail closed immediately.
std::string check_catalog_configuration(const VerifyOptions& options);

struct CatalogOffer {
  std::string id;
  std::string version;
  std::string sha256;
};

// Check untrusted manifest offer fields against the signed catalog before a
// download. This enforces revoked archive digests and a matching allowlist
// entry (id, version and archive digest); the signer is checked again after
// the package signature is verified.
std::string catalog_offer_refusal(const VerifyOptions& options,
                                  const std::vector<CatalogOffer>& offers);

// Check a launcher revision against its retained signed archives and current policy.
// Returns packages in advertisement order. A failure leaves no usable results.
bool verify_profile(const std::filesystem::path& directory, const std::string& revision,
                    const VerifyOptions& options, std::vector<VerifyReport>* reports,
                    std::string* error);

// Resolve dependencies across individually verified packages. Duplicate IDs
// are ambiguous and refused; missing, version-incompatible, cyclic, and
// transitively blocked packages are refused while unrelated packages remain
// eligible. Does not load or extract packages.
DependencyResolution resolve_package_dependencies(const std::vector<VerifyReport>& packages);

// Verify, then extract into `destination` via a temporary sibling and a rename.
// A refused package is reported in `verification` and never writes anything.
ExtractReport extract_package(const std::filesystem::path& path,
                              const std::filesystem::path& destination,
                              const ExtractOptions& options);

} // namespace mc::modapi
