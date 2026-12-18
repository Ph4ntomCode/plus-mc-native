// SPDX-License-Identifier: GPL-3.0-or-later
// All account services are simulated. Only the encryption transport is real.
#include "login_stream.h"
#include "net/byte_buffer.h"
#include "protocol/framing.h"
#include "server/online_auth.h"
#include <algorithm>
#include <iostream>
#include <stdexcept>

namespace {
using namespace mc;
using namespace mc::account;
void check(bool ok, const char* what) {
  if (!ok)
    throw std::runtime_error(what);
}
Request reply(long status, const std::string& body) {
  return [=](const auto&, const auto&, const auto&) { return Reply{status, body}; };
}
Profile sign_in() {
  Login login;
  login.client = "test-client";
  login.step(reply(400, "private response"));
  check(login.error.find("application ID") != std::string::npos &&
            login.error.find("private") == std::string::npos,
        "application setup error");
  login.step(reply(0, ""));
  check(login.error.find("connection") != std::string::npos, "network error");
  login.step(reply(200, "{"));
  check(!login.error.empty(), "malformed response");
  login.step(reply(
      200,
      R"({"verification_uri":"https://example.invalid/","user_code":"X","device_code":"Y","expires_in":300})"));
  check(!login.error.empty() && login.device.empty(), "unexpected verification site");
  login.step(reply(
      200,
      R"({"verification_uri":"https://microsoft.com/devicelogin","user_code":"ABCD","device_code":"D+1","expires_in":300,"interval":2})"));
  check(login.error.empty() && login.code == "ABCD" && login.interval == 2, "device code");
  login.step(reply(400, R"({"error":"authorization_pending"})"));
  check(login.error.empty() && !login.profile.valid(), "pending");
  login.step(reply(400, R"({"error":"slow_down"})"));
  check(login.error.empty() && login.interval == 7, "poll backoff");
  auto expired = login;
  expired.deadline = 1;
  expired.step(reply(200, "{}"));
  check(expired.error.find("expired") != std::string::npos, "device expiry");
  auto declined = login;
  declined.step(reply(400, R"({"error":"authorization_declined"})"));
  check(declined.error.find("declined") != std::string::npos, "consent declined");
  const BrowserGrant grant{"example+code", "test_verifier", "msauth.dev.plusmc.launcher://auth"};
  auto verify = [&](Reply profile, bool mismatch = false, bool popup = false) {
    auto attempt = login;
    int calls = 0;
    attempt.step(
        [&](const std::string& url, const std::string& body, const std::string& bearer) -> Reply {
          ++calls;
          if (url.find("/token") != std::string::npos &&
              (popup ? body ==
                           "grant_type=authorization_code&client_id=test-client&code=example%2Bcode"
                           "&code_verifier=test_verifier&redirect_uri=msauth%2Edev%2Eplusmc%"
                           "2Elauncher%3A%2F%2Fauth"
                     : body.find("device_code=D%2B1") != std::string::npos))
            return {200, R"({"access_token":"sample-msa"})"};
          if (url.find("/user/authenticate") != std::string::npos &&
              body.find("d=sample-msa") != std::string::npos)
            return {200, R"({"Token":"sample-xbox","DisplayClaims":{"xui":[{"uhs":"123"}]}})"};
          if (url.find("/xsts/authorize") != std::string::npos &&
              body.find("sample-xbox") != std::string::npos)
            return {200,
                    mismatch
                        ? R"({"Token":"other","DisplayClaims":{"xui":[{"uhs":"456"}]}})"
                        : R"({"Token":"sample-xsts","DisplayClaims":{"xui":[{"uhs":"123"}]}})"};
          if (url.find("/login_with_xbox") != std::string::npos &&
              body.find("123;sample-xsts") != std::string::npos)
            return {200, R"({"access_token":"sample-game","expires_in":3600})"};
          if (url.find("/minecraft/profile") != std::string::npos && body.empty() &&
              bearer == "sample-game")
            return profile;
          return {};
        },
        popup ? &grant : nullptr);
    check(calls == (mismatch ? 3 : 5), "account verification sequence");
    return attempt;
  };
  check(!verify({}, true).profile.valid(), "Xbox user mismatch");
  check(!verify({404, ""}).profile.valid(), "missing Java profile");
  check(!verify({200, R"({"name":"Alex","id":"bad"})"}).profile.valid(), "invalid UUID");
  auto signed_in = verify({200, R"({"name":"IceTester","id":"1234567890abcdef1234567890abcdef"})"});
  auto popup =
      verify({200, R"({"name":"IceTester","id":"1234567890abcdef1234567890abcdef"})"}, false, true);
  check(popup.profile.valid() && popup.error.empty(), "browser profile");
  login.step(reply(400, "private error"), &grant);
  check(!login.profile.valid() && login.error.find("redirect") != std::string::npos,
        "browser exchange failure");
  auto p = signed_in.profile;
  check(signed_in.error.empty() && p.valid() && p.uuid()[0] == 0x12 && p.uuid()[15] == 0xef,
        "online profile");
  auto stale = p;
  stale.expires = 1;
  check(stale.record().empty() && !join(stale, "0", reply(204, "")), "expired profile");
  return p;
}
class Loopback : public net::Stream {
  std::vector<uint8_t> bytes;

public:
  bool read_exact(uint8_t* out, size_t n) override {
    if (n > bytes.size())
      return false;
    std::copy_n(bytes.begin(), n, out);
    bytes.erase(bytes.begin(), bytes.begin() + n);
    return true;
  }
  bool write_all(const uint8_t* data, size_t n) override {
    bytes.insert(bytes.end(), data, data + n);
    return true;
  }
};
void encrypted_login(const Profile& profile) {
  Loopback pipe;
  LoginStream client(pipe);
  auto& keys = server::ServerKeys::instance();
  auto& der = keys.public_key_der();
  std::vector<uint8_t> nonce{1, 2, 3, 4};
  net::Writer w;
  w.string("");
  w.varint(der.size());
  w.bytes(der.data(), der.size());
  w.varint(nonce.size());
  w.bytes(nonce.data(), nonce.size());
  w.u8(1);
  auto packet = std::move(w).take();
  std::string error, posted;
  check(!client.enable(packet, -1, &error, reply(204, "")), "offline profile refused");
  current() = profile;
  check(!client.enable({}, -1, &error, reply(204, "")), "malformed request");
  check(!client.enable(packet, -1, &error, reply(403, "")), "join denied");
  check(client.enable(
            packet, -1, &error,
            [&](const auto& url, const auto& body, const auto&) {
              posted = body;
              return Reply{
                  url == "https://sessionserver.mojang.com/session/minecraft/join" ? 204 : 400, {}};
            }),
        "encrypted login");
  auto response = protocol::read_frame(pipe, -1);
  check(response.has_value(), "encryption reply");
  net::Reader r(*response);
  uint32_t id;
  check(r.varint(&id) && id == protocol::checked_packet_id(protocol::serverbound_template_id(
                                   protocol::State::Login, "key")),
        "key packet");
  auto decode = [&] {
    uint32_t n;
    std::vector<uint8_t> block, plain;
    check(r.varint(&n) && r.bytes(n, &block) && keys.decrypt(block.data(), n, &plain),
          "RSA round trip");
    return plain;
  };
  auto secret = decode();
  check(secret.size() == 16 && decode() == nonce && !r.remaining(1), "nonce and secret");
  check(posted.find(server::mc_auth_hex_digest("", secret, der)) != std::string::npos &&
            posted.find(profile.id) != std::string::npos &&
            posted.find(profile.token) != std::string::npos,
        "join digest");
  net::CipherStream peer(pipe, secret.data());
  for (int threshold : {-1, 1, 256}) {
    check(protocol::write_frame(client, threshold, nonce) &&
              protocol::read_frame(peer, threshold) == nonce,
          "encrypted send");
    check(protocol::write_frame(peer, threshold, packet) &&
              protocol::read_frame(client, threshold) == packet,
          "encrypted receive");
  }
  check(!client.enable(packet, -1, &error, reply(204, "")), "duplicate encryption request");
  current() = {};
}
} // namespace
int main() {
  try {
    encrypted_login(sign_in());
    std::cout << "Simulated profile verification and encrypted login passed.\n";
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
