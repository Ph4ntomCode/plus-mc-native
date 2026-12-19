// SPDX-License-Identifier: GPL-3.0-or-later
#include "modapi/mod_manifest.h"
#include "modapi/mod_package.h"
#include "modapi/mod_policy.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

using namespace mc::modapi;
namespace fs = std::filesystem;

namespace {

int failures = 0;

void check(bool ok, const char* label) {
  if (!ok) {
    std::cerr << "FAIL: " << label << "\n";
    ++failures;
  }
}

VerifyReport report(const std::string& id, const std::string& version,
                    const std::string& signer, const std::string& archive) {
  VerifyReport r;
  r.ready = true;
  r.status = "ready";
  r.signature = "signed";
  r.id = id;
  r.version = version;
  r.signer_sha256 = signer;
  r.archive_sha256 = archive;
  return r;
}

std::string fill(char c) { return std::string(64, c); }

void test_semver() {
  struct Case {
    const char* left;
    const char* right;
    int expected;
  };
  const Case cases[] = {
      {"1.0.0", "2.0.0", -1},   {"10.0.0", "2.0.0", 1},    {"1.10.0", "1.2.0", 1},
      {"1.2.3", "1.2.3", 0},    {"2.0.0-alpha", "2.0.0", -1}, {"2.0.0-alpha", "2.0.0-beta", -1},
      {"2.0.0-beta.2", "2.0.0-beta.11", -1}, {"2.0.0-rc.1", "2.0.0-beta.11", 1},
      {"2.0.0-1", "2.0.0-alpha", -1}, {"2.0.0-alpha.1", "2.0.0-alpha", 1},
      {"1.2.3+build.1", "1.2.3+build.2", 0},
  };
  for (const Case& c : cases) {
    SemanticVersion left, right;
    std::string error;
    check(parse_semantic_version(c.left, &left, &error), c.left);
    check(parse_semantic_version(c.right, &right, &error), c.right);
    check(compare_semantic_versions(left, right) == c.expected, c.left);
  }
  const char* invalid[] = {"",       "1",          "1.2",        "1.2.3.4", "v1.2.3",
                           "01.2.3", "1.02.3",     "1.2.03",     "1.2.3-",  "1.2.3-01",
                           "1.2.3+", "1.2.3+a..b", "1.2.3-a_b",  "1.x.3",   "1.2.3 "};
  for (const char* text : invalid) {
    SemanticVersion parsed;
    std::string error;
    check(!parse_semantic_version(text, &parsed, &error), text);
    check(!error.empty(), text);
  }
}

void test_transitions() {
  const std::string signer_a = fill('a');
  const std::string signer_b = fill('b');
  const std::string archive1 = fill('1');
  const std::string archive2 = fill('2');
  const std::string archive3 = fill('3');
  const std::string rev1 = fill('c');
  const std::string rev2 = fill('d');

  TrustPolicyState empty;
  auto first = evaluate_policy_transition(empty, {report("mod", "1.0.0", signer_a, archive1)},
                                          false, rev1, "");
  check(first.allowed && first.next.floors.size() == 1 && first.next.members.size() == 1,
        "initial baseline accepted");
  check(first.next.floors[0].version == "1.0.0", "initial floor version");

  auto higher = evaluate_policy_transition(first.next,
                                           {report("mod", "2.0.0", signer_a, archive2)},
                                           false, rev2, rev1);
  check(higher.allowed && higher.next.floors[0].version == "2.0.0", "higher version accepted");
  check(higher.next.floors[0].archive_sha256 == archive2, "higher archive recorded");

  auto lower = evaluate_policy_transition(higher.next,
                                          {report("mod", "1.0.0", signer_a, archive1)},
                                          true, rev1, "");
  check(!lower.allowed && lower.code == "downgrade_blocked" && !lower.approval_required,
        "downgrade blocked even with approval");
  auto weird = evaluate_policy_transition(higher.next,
                                          {report("mod", "10.0.0", signer_a, archive3)},
                                          false, fill('e'), "");
  check(weird.code != "downgrade_blocked", "numeric comparison not lexical");

  auto equal = evaluate_policy_transition(higher.next,
                                          {report("mod", "2.0.0", signer_a, archive2)},
                                          false, rev2, "");
  check(equal.allowed, "equal version and content accepted");

  auto same_version_changed = evaluate_policy_transition(
      higher.next, {report("mod", "2.0.0", signer_a, archive1)}, false, rev1, "");
  check(!same_version_changed.allowed && same_version_changed.approval_required &&
            same_version_changed.code == "identity_change_required",
        "equal version with new content needs approval");
  auto same_version_approved = evaluate_policy_transition(
      higher.next, {report("mod", "2.0.0", signer_a, archive1)}, true, rev1, "");
  check(same_version_approved.allowed &&
            same_version_approved.next.floors[0].archive_sha256 == archive1,
        "approved equal version updates archive identity");

  auto signer_changed = evaluate_policy_transition(
      higher.next, {report("mod", "2.1.0", signer_b, archive3)}, false, rev1, "");
  check(!signer_changed.allowed && signer_changed.code == "identity_change_required",
        "changed signer needs approval");
  auto signer_approved = evaluate_policy_transition(
      higher.next, {report("mod", "2.1.0", signer_b, archive3)}, true, rev1, "");
  check(signer_approved.allowed && signer_approved.next.floors[0].signer_sha256 == signer_b,
        "approved signer change accepted");

  auto invalid = evaluate_policy_transition(higher.next,
                                            {report("mod", "1.x", signer_a, archive1)},
                                            false, rev1, "");
  check(!invalid.allowed && invalid.code == "invalid_version", "invalid version refused");

  auto unexpected_id = evaluate_policy_transition(
      higher.next, {report("other", "1.0.0", signer_a, archive3)}, false, rev1, "");
  check(!unexpected_id.allowed && unexpected_id.code == "identity_change_required",
        "unexpected package id needs approval");
  auto unexpected_id_approved = evaluate_policy_transition(
      higher.next, {report("other", "1.0.0", signer_a, archive3)}, true, rev1, "");
  check(unexpected_id_approved.allowed && unexpected_id_approved.next.floors.size() == 2,
        "approved unexpected id recorded");

  TrustPolicyState two = higher.next;
  two.floors.push_back({"other", "1.0.0", signer_a, archive3});
  two.members = {"mod", "other"};
  auto removed_member = evaluate_policy_transition(
      two, {report("mod", "2.0.0", signer_a, archive2)}, false, rev2, "");
  check(!removed_member.allowed && removed_member.code == "identity_change_required",
        "removed package membership needs approval");
  auto removed_approved = evaluate_policy_transition(
      two, {report("mod", "2.0.0", signer_a, archive2)}, true, rev2, "");
  check(removed_approved.allowed && removed_approved.next.members.size() == 1 &&
            removed_approved.next.floors.size() == 2,
        "approved removal keeps removed floor");

  auto multi_downgrade = evaluate_policy_transition(
      two, {report("mod", "1.0.0", signer_a, archive1), report("other", "2.0.0", signer_a, archive3)},
      true, rev1, "");
  check(!multi_downgrade.allowed && multi_downgrade.code == "downgrade_blocked",
        "multi-pack downgrade blocked");

  auto active_exception = evaluate_policy_transition(
      higher.next, {report("mod", "1.0.0", signer_a, archive1)}, false, rev1, rev1);
  check(active_exception.allowed &&
            active_exception.next.floors[0].version == "2.0.0" &&
            active_exception.next.floors[0].archive_sha256 == archive2,
        "explicit rollback active revision exception preserves floor");
}

void test_persistence() {
  const fs::path root = fs::temp_directory_path() /
                        ("plusmc-policy-test-" + std::to_string(static_cast<long long>(
                                                    fs::file_time_type::clock::now().time_since_epoch().count())));
  std::error_code ec;
  fs::create_directories(root, ec);
  const fs::path path = root / ".plusmc-policy.json";
  TrustPolicyState state;
  bool exists = true;
  std::string error;
  check(read_trust_policy(path, &state, &exists, &error) && !exists, "missing policy accepted");
  state.floors.push_back({"mod", "2.0.0", fill('a'), fill('1')});
  state.members.push_back("mod");
  check(write_trust_policy(path, state, &error), "policy write");
  TrustPolicyState loaded;
  check(read_trust_policy(path, &loaded, &exists, &error) && exists, "policy read");
  check(loaded.floors.size() == 1 && loaded.floors[0].version == "2.0.0" &&
            loaded.floors[0].signer_sha256 == fill('a') && loaded.members.size() == 1,
        "policy round trip");
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << "{not json";
  }
  check(!read_trust_policy(path, &loaded, &exists, &error), "corrupt policy fails closed");
  fs::remove_all(root, ec);
}

void test_ranges_and_markers() {
  using namespace mc::modapi;
  std::string error;
  for (const char* valid : {">=1 <2", ">=1.2.3, <2.0.0", "!=1.5.0", "=1.2.3", "1.2", "1"}) {
    error.clear();
    check(manifest_valid_version_range(valid, &error), valid);
    check(error.empty(), valid);
  }
  for (const char* invalid : {"", " ", ",", ",>=1", ">=1,", ">=1,,<2", ">=1, ,<2",
                              ">=", "<x", ">=1.2.3.4"}) {
    error.clear();
    check(!manifest_valid_version_range(invalid, &error), invalid);
    check(!error.empty(), invalid);
  }
  check(manifest_version_in_range(">=2 <3", "2.4.0", true, &error), "range 2.4.0");
  check(!manifest_version_in_range(">=3", "2.4.0", true, &error), "range rejects 2.4.0");
  check(manifest_version_in_range(">=1 <2", "0.1.0", false, &error) == false,
        "engine 0.1.0 not in >=1 <2");
  check(manifest_abi_version_in_range(">=1 <2", "1", &error), "ABI shorthand");

  VerifiedPackageMarker marker;
  marker.id = "org.test.core";
  marker.package_version = "2.4.0-beta.1";
  marker.archive_sha256 = fill('a');
  marker.engine_range = ">=0.1.0 <1";
  marker.signature = "signed";
  std::string encoded;
  check(manifest_format_marker(marker, &encoded), "marker format");
  check(encoded.find("\"version\":2") != std::string::npos, "marker v2 field");
  VerifiedPackageMarker parsed;
  error.clear();
  check(manifest_parse_marker(encoded, &parsed, &error), "marker parse");
  check(parsed.id == marker.id && parsed.package_version == marker.package_version &&
            parsed.archive_sha256 == marker.archive_sha256 &&
            parsed.engine_range == marker.engine_range && parsed.signature == marker.signature,
        "marker round trip");
  check(!manifest_parse_marker("{\"version\":1,\"id\":\"x\"}", &parsed, &error),
        "marker v1 refused");
  check(!manifest_parse_marker("{}", &parsed, &error), "empty marker refused");
  const std::string missing_field =
      "{\"version\":2,\"id\":\"x\",\"package_version\":\"1.0.0\","
      "\"archive_sha256\":\"" + fill('a') + "\",\"engine_range\":\"*\",\"signature\":\"signed\"}";
  check(!manifest_parse_marker(missing_field, &parsed, &error), "invalid engine range marker");
}

} // namespace

int main() {
  test_semver();
  test_ranges_and_markers();
  test_transitions();
  test_persistence();
  if (failures != 0) {
    std::cerr << failures << " policy check(s) failed\n";
    return 1;
  }
  std::cout << "mod policy checks passed\n";
  return 0;
}
