// SPDX-License-Identifier: GPL-3.0-or-later
#include "account.h"
#include "json.hpp"
#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#ifdef HAVE_LIBCURL
#include <curl/curl.h>
#endif

namespace mc::account {
namespace {
bool safe(const std::string& s) {
  return !s.empty() && s.size() <= 12288 && std::all_of(s.begin(), s.end(), [](unsigned char c) {
    return c > 32 && c < 127 && c != '"' && c != '\\';
  });
}
std::string field(const pj::J& object, const char* key) {
  auto value = object.at(key).as_string();
  if (!safe(value))
    throw std::runtime_error("invalid field");
  return value;
}
int seconds(const pj::J& object, const char* key) {
  const auto n = object.at(key).as_number();
  if (!(n >= 1 && n <= 604800 && std::floor(n) == n))
    throw std::runtime_error("invalid duration");
  return static_cast<int>(n);
}
std::string encode(const std::string& value) {
  std::string result;
  constexpr char hex[] = "0123456789ABCDEF";
  for (unsigned char c : value) {
    if (std::isalnum(c) || c == '-' || c == '_')
      result += c;
    else {
      result += '%';
      result += hex[c >> 4];
      result += hex[c & 15];
    }
  }
  return result;
}
std::string user_hash(const pj::J& response) {
  return field(response.at("DisplayClaims").at("xui").array_items().at(0), "uhs");
}
#ifdef HAVE_LIBCURL
size_t collect(char* data, size_t size, size_t count, void* context) {
  auto& body = *static_cast<std::string*>(context);
  if (size && count > (1024 * 1024 - body.size()) / size)
    return 0;
  body.append(data, size * count);
  return size * count;
}
#endif
} // namespace
Profile& current() {
  static Profile profile;
  return profile;
}
std::string application_id() {
  if (auto* id = std::getenv("PLUSMC_MICROSOFT_CLIENT_ID"))
    return id;
#ifdef PLUSMC_MICROSOFT_CLIENT_ID
  return PLUSMC_MICROSOFT_CLIENT_ID;
#else
  return {};
#endif
}
bool Profile::valid() const {
  return expires > std::time(nullptr) && safe(token) && !name.empty() && name.size() <= 16 &&
         name.find_first_not_of(
             "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") ==
             std::string::npos &&
         id.size() == 32 && id.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos;
}
std::array<uint8_t, 16> Profile::uuid() const {
  std::array<uint8_t, 16> bytes{};
  if (valid())
    for (size_t i = 0; i < 16; i++)
      std::from_chars(id.data() + 2 * i, id.data() + 2 * i + 2, bytes[i], 16);
  return bytes;
}
std::string Profile::record() const {
  return valid() ? name + " " + id + " " + std::to_string(expires) + " " + token + "\n" : "";
}
bool read_profile(const std::string& name) {
  // The probe must leave the next record intact for the game it starts.
  std::setvbuf(stdin, nullptr, _IONBF, 0);
  char line[16384];
  if (!std::fgets(line, sizeof(line), stdin))
    return false;
  std::string data(line);
  if (data.empty() || data.back() != '\n')
    return false;
  data.pop_back();
  const auto a = data.find(' '), b = data.find(' ', a + 1), c = data.find(' ', b + 1);
  if (a != name.size() || data.substr(0, a) != name || b != a + 33 || c == std::string::npos)
    return false;
  Profile p{name, data.substr(a + 1, 32), data.substr(c + 1)};
  auto parsed = std::from_chars(data.data() + b + 1, data.data() + c, p.expires);
  if (parsed.ec != std::errc{} || parsed.ptr != data.data() + c || !p.valid())
    return false;
  current() = std::move(p);
  return true;
}
#ifdef HAVE_LIBCURL
static int progress(void* context, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
  return static_cast<std::atomic_bool*>(context)->load() ? 1 : 0;
}
static Reply send_https(const std::string& url, const std::string& body, const std::string& bearer,
                        std::atomic_bool* cancelled) {
  static const bool ready = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
  if (!ready)
    return {};
  std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
  if (!curl)
    return {};
  Reply response{};
  auto* c = curl.get();
  curl_slist* headers = nullptr;
  headers = curl_slist_append(headers, "Accept: application/json");
  if (!body.empty())
    headers = curl_slist_append(headers, body.front() == '{'
                                             ? "Content-Type: application/json"
                                             : "Content-Type: application/x-www-form-urlencoded");
  if (url.find(".xboxlive.com/") != std::string::npos)
    headers = curl_slist_append(headers, "x-xbl-contract-version: 1");
  if (!bearer.empty())
    headers = curl_slist_append(headers, ("Authorization: Bearer " + bearer).c_str());
  curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(c, CURLOPT_URL, url.c_str());
  curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
  if (cancelled) {
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, progress);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, cancelled);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
  }
  curl_easy_setopt(c, CURLOPT_TIMEOUT, 12L);
  curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 5L);
  curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, collect);
  curl_easy_setopt(c, CURLOPT_WRITEDATA, &response.body);
  if (!body.empty())
    curl_easy_setopt(c, CURLOPT_POSTFIELDS, body.c_str());
  if (curl_easy_perform(c) == CURLE_OK)
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &response.status);
  curl_slist_free_all(headers);
  return response;
}
#else
static Reply send_https(const std::string&, const std::string&, const std::string&,
                        std::atomic_bool*) {
  return {};
}
#endif
Reply https(const std::string& url, const std::string& body, const std::string& bearer) {
  return send_https(url, body, bearer, nullptr);
}
void Login::step(const Request& override_request, const BrowserGrant* grant) {
  auto request = [&](const std::string& url, const std::string& body, const std::string& bearer) {
    if (*cancelled)
      return Reply{};
    return override_request ? override_request(url, body, bearer)
                            : send_https(url, body, bearer, cancelled.get());
  };
  const std::string base = "https://login.microsoftonline.com/consumers/oauth2/v2.0/";
  const std::string services = "https://api.minecraftservices.com/";
  profile = {};
  error = "Microsoft sign-in failed. Try again.";
  try {
    if (!safe(client)) {
      error = "Microsoft app ID missing.";
      return;
    }
#ifndef HAVE_LIBCURL
    if (!override_request) {
      error = "This build has no HTTPS support.";
      return;
    }
#endif
    if (!grant && device.empty()) {
      auto r = request(base + "devicecode",
                       "client_id=" + encode(client) + "&scope=XboxLive.signin", {});
      if (r.status == 0)
        error = "Cannot reach Microsoft. Check your connection and try again.";
      else if (r.status == 400 || r.status == 401)
        error = "Check the application ID and device sign-in settings for PlusMC.";
      if (r.status != 200)
        return;
      auto obj = pj::J::parse(r.body);
      auto uri = field(obj, "verification_uri");
      if (uri != "https://www.microsoft.com/link" && uri != "https://microsoft.com/link" &&
          uri != "https://microsoft.com/devicelogin" &&
          uri != "https://www.microsoft.com/devicelogin")
        return;
      verification_uri = std::move(uri);
      device = field(obj, "device_code");
      code = field(obj, "user_code");
      if (code.size() > 16)
        return;
      deadline = std::time(nullptr) + seconds(obj, "expires_in");
      if (obj.has("interval"))
        interval = seconds(obj, "interval");
      error.clear();
      return;
    }
    Reply r{};
    if (grant) {
      if (!safe(grant->code) || !safe(grant->verifier) || !safe(grant->redirect))
        return;
      r = request(base + "token", "grant_type=authorization_code&client_id=" + encode(client) +
                                      "&code=" + encode(grant->code) +
                                      "&code_verifier=" + encode(grant->verifier) +
                                      "&redirect_uri=" + encode(grant->redirect), {});
      if (r.status != 200) {
        error = r.status == 0 ? "Cannot reach Microsoft. Check your connection."
                              : "Microsoft sign-in failed. Check the app ID and macOS redirect URI.";
        return;
      }
    } else {
      if (deadline <= std::time(nullptr)) {
        error = "Code expired. Sign in again.";
        return;
      }
      r = request(base + "token",
                  "grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Adevice_code&client_id=" +
                      encode(client) + "&device_code=" + encode(device), {});
    }
    if (r.status == 400) {
      auto reason = field(pj::J::parse(r.body), "error");
      if (reason == "authorization_pending" || reason == "slow_down") {
        if (reason == "slow_down")
          interval += 5;
        error.clear();
      } else if (reason == "authorization_declined" || reason == "access_denied")
        error = "Microsoft sign-in declined.";
      else if (reason == "invalid_client" || reason == "unauthorized_client")
        error = "Check the application ID and device sign-in settings for PlusMC.";
      else if (reason == "expired_token")
        error = "Code expired. Sign in again.";
      return;
    }
    if (r.status != 200)
      return;
    const auto msa = field(pj::J::parse(r.body), "access_token");
    error = "Could not verify your Xbox profile.";
    r = request(
        "https://user.auth.xboxlive.com/user/authenticate",
        R"({"Properties":{"AuthMethod":"RPS","SiteName":"user.auth.xboxlive.com","RpsTicket":"d=)" +
            msa + R"("},"RelyingParty":"http://auth.xboxlive.com","TokenType":"JWT"})",
        {});
    if (r.status != 200)
      return;
    auto xbox = pj::J::parse(r.body);
    auto hash = user_hash(xbox);
    r = request("https://xsts.auth.xboxlive.com/xsts/authorize",
                R"({"Properties":{"SandboxId":"RETAIL","UserTokens":[")" + field(xbox, "Token") +
                    R"("]},"RelyingParty":"rp://api.minecraftservices.com/","TokenType":"JWT"})",
                {});
    if (r.status != 200)
      return;
    auto xsts = pj::J::parse(r.body);
    if (hash != user_hash(xsts))
      return;
    error = "Minecraft sign-in failed.";
    r = request(services + "authentication/login_with_xbox",
                R"({"identityToken":"XBL3.0 x=)" + hash + ";" + field(xsts, "Token") + R"("})", {});
    if (r.status == 403)
      error = "Minecraft denied access. Check the registered app and account permissions.";
    if (r.status != 200)
      return;
    auto minecraft = pj::J::parse(r.body);
    auto token = field(minecraft, "access_token");
    auto expires = std::time(nullptr) + seconds(minecraft, "expires_in") - 30;
    error = "Could not verify your Java profile.";
    r = request(services + "minecraft/profile", {}, token);
    if (r.status == 404)
      error = "No Java Edition profile found.";
    if (r.status != 200)
      return;
    auto obj = pj::J::parse(r.body);
    Profile verified{field(obj, "name"), field(obj, "id"), token, expires};
    if (!verified.valid())
      return;
    profile = std::move(verified);
    error.clear();
  } catch (const std::exception&) { /* Never include service responses in errors. */
  }
}
bool join(const Profile& p, const std::string& digest, const Request& request) {
  if (!p.valid())
    return false;
  return request("https://sessionserver.mojang.com/session/minecraft/join",
                 R"({"accessToken":")" + p.token + R"(","selectedProfile":")" + p.id +
                     R"(","serverId":")" + digest + R"("})",
                 {})
             .status == 204;
}
} // namespace mc::account
