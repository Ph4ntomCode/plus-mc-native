// SPDX-License-Identifier: GPL-3.0-or-later
//
// Shared semantic-version and persistent trust-policy state for signed mod
// delivery. The launcher and its user interfaces use this one implementation
// for version ordering and anti-rollback decisions.

#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "modapi/mod_package.h"

namespace mc::modapi {

struct SemanticVersion {
  std::uint64_t major = 0;
  std::uint64_t minor = 0;
  std::uint64_t patch = 0;
  std::vector<std::string> prerelease;
  std::string build;
};

// Parse a strict SemVer 2.0.0 string (MAJOR.MINOR.PATCH, optional prerelease
// and build metadata). Shorthand versions such as "1" or "1.2", a leading
// "v", leading zeroes and malformed identifiers are rejected.
bool parse_semantic_version(std::string_view text, SemanticVersion* out, std::string* error);

// Compare SemVer precedence (build metadata is ignored). Returns -1, 0 or 1.
int compare_semantic_versions(const SemanticVersion& left, const SemanticVersion& right);

struct PolicyPackageFloor {
  std::string id;
  std::string version;
  std::string signer_sha256;
  std::string archive_sha256;
};

struct TrustPolicyState {
  // Highest accepted version and identity for each package id. A package
  // removed from the active set keeps its floor so a later downgrade cannot
  // return under the same id.
  std::vector<PolicyPackageFloor> floors;
  // Package ids in the last accepted package set.
  std::vector<std::string> members;
};

bool policy_has_baseline(const TrustPolicyState& state);

// Read or write the per-profile `.plusmc-policy.json` state. A missing file is
// reported with exists=false and success=true. A present but malformed,
// unreadable or non-regular state file is an error (fail closed).
bool read_trust_policy(const std::filesystem::path& path, TrustPolicyState* state, bool* exists,
                       std::string* error);
bool write_trust_policy(const std::filesystem::path& path, const TrustPolicyState& state,
                        std::string* error);

// Write a regular file through a same-directory temporary, sync the contents,
// and replace the destination without deleting the old file first. Refuses
// symbolic links and directories at the destination.
bool write_atomic_file(const std::filesystem::path& path, const std::string& text,
                       std::string* error);

// Flush directory metadata (entry creation, rename and unlink records) to the
// platform's durability point. Returns false and sets `error` when the
// platform reports a real failure; unsupported directory flush operations on
// Windows are documented as a platform limitation rather than hidden.
bool sync_directory(const std::filesystem::path& directory, std::string* error);

// Build an initial floor from a previously verified active profile.
TrustPolicyState policy_state_from_reports(const std::vector<VerifyReport>& reports);

struct PolicyTransition {
  bool allowed = false;
  bool approval_required = false;
  // Stable machine-readable code for launchers: downgrade_blocked,
  // identity_change_required, invalid_version, policy_corrupt or
  // invalid_policy_input.
  std::string code;
  std::string reason;
  TrustPolicyState next;
};

// Decide whether a fully verified package set may be installed. `approve_identity`
// permits package-id, signer and same-version content changes after explicit
// user approval, but it never permits a lower version. If the offered set is
// already the active revision (for example after an explicit rollback), the
// current policy state is preserved.
PolicyTransition evaluate_policy_transition(const TrustPolicyState& current,
                                            const std::vector<VerifyReport>& verified,
                                            bool approve_identity,
                                            const std::string& offered_revision,
                                            const std::string& active_revision);

} // namespace mc::modapi
