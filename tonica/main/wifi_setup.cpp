#include "wifi_setup.h"
#include <algorithm>
#include <atomic>
#include <cstring>
#include <ctime>
#include <mutex>
#include <strings.h>
#include <vector>
#include "cJSON.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "setup_auth.h"
#include "listenica/zeroconf.h"
#include "status_led.h"

static const char* TAG = "wifi_setup";

namespace {
std::atomic<bool> s_active{false}, s_stop{false}, s_done{false};
std::atomic<int> s_clients{0};
WifiSetupHooks s_hooks;
httpd_handle_t s_srv = nullptr;
std::string s_ap_ssid;
std::vector<std::pair<std::string, int>> s_networks;  // ssid, rssi
esp_netif_t* s_ap_netif = nullptr;
// Home-network access (wifi_setup_lan_start): the routes stay registered; a browser needs a session
// from a button-confirmed unlock. The hotspot itself (someone at the speaker) needs none.
std::atomic<bool> s_lan{false};
std::mutex s_auth_mu;
SetupSessions s_sessions;
UnlockWindow s_unlock;
bool s_sessions_loaded = false;

const char* kCaptivePaths[] = {"/", "/generate_204", "/gen_204", "/hotspot-detect.html", "/connecttest.txt",
                               "/ncsi.txt", "/library/test/success.html"};

void stop();

void scan() {
  wifi_scan_config_t sc = {};
  sc.show_hidden = false;
  // A scan fails while the station is still connecting (ESP_ERR_WIFI_STATE, esp_wifi.h), which it
  // always is while the saved network is missing: stop that attempt first. The disconnect handler
  // doesn't reconnect while the hotspot is up (wifi_setup_active()).
  wifi_ap_record_t cur = {};
  if (esp_wifi_sta_get_ap_info(&cur) != ESP_OK) esp_wifi_disconnect();
  esp_err_t e = esp_wifi_scan_start(&sc, true);
  if (e != ESP_OK) {
    ESP_LOGW(TAG, "network scan failed (%s): the page lists no networks", esp_err_to_name(e));
    return;
  }
  uint16_t n = 24;
  std::vector<wifi_ap_record_t> recs(n);
  if (esp_wifi_scan_get_ap_records(&n, recs.data()) != ESP_OK) return;
  s_networks.clear();
  for (uint16_t i = 0; i < n; i++) {
    std::string ssid((const char*)recs[i].ssid);
    if (ssid.empty() || ssid == s_ap_ssid) continue;
    auto it = std::find_if(s_networks.begin(), s_networks.end(), [&](auto& p) { return p.first == ssid; });
    if (it == s_networks.end()) s_networks.push_back({ssid, recs[i].rssi});
    else it->second = std::max(it->second, int(recs[i].rssi));
  }
  std::sort(s_networks.begin(), s_networks.end(), [](auto& a, auto& b) { return a.second > b.second; });
}

extern const char setup_page_start[] asm("_binary_setup_page_html_start");
extern const char setup_page_end[] asm("_binary_setup_page_html_end");

std::string json_escape(const std::string& s) {
  std::string o;
  for (unsigned char c : s) {
    if (c == '"' || c == '\\') o += '\\', o += char(c);
    else if (c < 0x20) {
      char b[8];
      snprintf(b, sizeof b, "\\u%04x", c);
      o += b;
    } else o += char(c);
  }
  return o;
}

esp_err_t send_json(httpd_req_t* req, const std::string& j, int status = 200) {
  if (status != 200)
    httpd_resp_set_status(req, status == 503   ? "503 Service Unavailable"
                               : status == 403 ? "403 Forbidden"
                               : status == 401 ? "401 Unauthorized"
                               : status == 409 ? "409 Conflict"
                                               : "400 Bad Request");
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, j.data(), j.size());
}

bool via_hotspot(httpd_req_t* req);
bool authorized(httpd_req_t* req);
esp_err_t locked(httpd_req_t* req) {
  return send_json(req, "{\"ok\":false,\"locked\":true,\"message\":\"Unlock Tónica's settings first.\"}", 401);
}

esp_err_t h_page(httpd_req_t* req) {  // EMBED_TXTFILES appends a NUL: not part of the page
  httpd_resp_set_type(req, "text/html; charset=utf-8");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, setup_page_start, setup_page_end - setup_page_start - 1);
}

esp_err_t h_state(httpd_req_t* req) {
  if (!authorized(req)) return locked(req);
  std::string nets = "[";
  for (auto& n : s_networks) {
    if (nets.size() > 1) nets += ",";
    nets += "{\"ssid\":\"" + json_escape(n.first) + "\",\"rssi\":" + std::to_string(n.second) + "}";
  }
  nets += "]";
  std::string st = s_hooks.state_json ? s_hooks.state_json() : "{}";
  std::string access = std::string(",\"access\":\"") + (via_hotspot(req) ? "hotspot" : "lan") + "\"";
  return send_json(req, "{\"networks\":" + nets + access + (st.size() > 2 ? "," + st.substr(1) : "}"));
}

esp_err_t h_playlists(httpd_req_t* req) {
  if (!authorized(req)) return locked(req);
  int status = 503;
  std::string j = s_hooks.playlists_json ? s_hooks.playlists_json(status) : "{\"error\":\"unavailable\"}";
  return send_json(req, j, status);
}

static bool read_body(httpd_req_t* req, std::string& body, int max) {
  int len = req->content_len;
  if (len <= 0 || len > max) return false;
  body.assign(len, '\0');
  int got = 0;
  while (got < len) {
    int r = httpd_req_recv(req, &body[got], len - got);
    if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
    if (r <= 0) return false;
    got += r;
  }
  return true;
}

// POSTs that change something must be JSON: a plain web form can't send that (no preflight is ever
// granted), so another site can't post to the speaker even if a browser ignored SameSite.
bool json_request(httpd_req_t* req) {
  char ct[40] = {0};
  return httpd_req_get_hdr_value_str(req, "Content-Type", ct, sizeof ct) == ESP_OK &&
         strncasecmp(ct, "application/json", 16) == 0;
}

esp_err_t h_preview(httpd_req_t* req) {
  if (!authorized(req)) return locked(req);
  std::string body;
  if (!json_request(req) || !read_body(req, body, 2048))
    return send_json(req, "{\"ok\":false,\"message\":\"Bad request.\"}", 400);
  return send_json(req, s_hooks.preview_json ? s_hooks.preview_json(body) : "{\"ok\":false}");
}

esp_err_t h_captive(httpd_req_t* req) {  // OS connectivity checks and "/" -> the setup page
  httpd_resp_set_status(req, "302 Found");
  httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/setup");
  return httpd_resp_send(req, nullptr, 0);
}

void close_task(void* arg) {  // after the reply has reached the phone
  bool reboot = arg != nullptr;
  vTaskDelay(pdMS_TO_TICKS(1500));
  if (s_active) stop();
  if (reboot && s_hooks.reboot) s_hooks.reboot();
  vTaskDelete(nullptr);
}

// The setup routes sit on the board's one web server, so while the hotspot is up they answer on
// the LAN too. True if this request came in on the hotspot itself (local address 192.168.4.1;
// the server's sockets are IPv6, so an IPv4 address arrives as ::ffff:a.b.c.d).
bool via_hotspot(httpd_req_t* req) {
  esp_netif_ip_info_t ip = {};
  if (!s_ap_netif || esp_netif_get_ip_info(s_ap_netif, &ip) != ESP_OK) return false;
  sockaddr_storage a = {};
  socklen_t n = sizeof a;
  if (getsockname(httpd_req_to_sockfd(req), (sockaddr*)&a, &n) != 0) return false;
  if (a.ss_family == AF_INET) return ((sockaddr_in*)&a)->sin_addr.s_addr == ip.ip.addr;
  if (a.ss_family == AF_INET6) {
    const uint8_t* b = ((sockaddr_in6*)&a)->sin6_addr.s6_addr;
    static const uint8_t kMapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    return memcmp(b, kMapped, 12) == 0 && memcmp(b + 12, &ip.ip.addr, 4) == 0;
  }
  return false;
}

int64_t mono_ms() { return esp_timer_get_time() / 1000; }

void sessions_load() {  // under s_auth_mu
  if (s_sessions_loaded) return;
  s_sessions_loaded = true;
  nvs_handle_t h;
  if (nvs_open("soloist", NVS_READONLY, &h) != ESP_OK) return;
  char buf[256];
  size_t n = sizeof buf;
  if (nvs_get_str(h, "setupsess", buf, &n) == ESP_OK) s_sessions.load(buf);
  nvs_close(h);
}

void sessions_save() {  // under s_auth_mu; called from the web server task (internal-RAM stack)
  nvs_handle_t h;
  if (nvs_open("soloist", NVS_READWRITE, &h) != ESP_OK) return;
  std::string v = s_sessions.save();
  if (v.empty()) nvs_erase_key(h, "setupsess");
  else nvs_set_str(h, "setupsess", v.c_str());
  nvs_commit(h);
  nvs_close(h);
}

// From the hotspot (someone at the speaker), always; from the home network, with a session cookie.
bool authorized(httpd_req_t* req) {
  if (via_hotspot(req)) return true;
  size_t n = httpd_req_get_hdr_value_len(req, "Cookie");
  if (n == 0 || n > 1024) return false;
  std::string c(n + 1, '\0');
  if (httpd_req_get_hdr_value_str(req, "Cookie", &c[0], n + 1) != ESP_OK) return false;
  c.resize(n);
  std::lock_guard<std::mutex> l(s_auth_mu);
  sessions_load();
  int64_t now = int64_t(time(nullptr));
  if (s_sessions.settle(now)) sessions_save();  // issued before SNTP: their 30 days start now
  return s_sessions.valid(cookie_value(c, "tonica_s"), now);
}

// POST /setup/lock: this browser's session ends ("Lock now"); other browsers keep theirs.
esp_err_t h_lock(httpd_req_t* req) {
  if (!json_request(req)) return send_json(req, "{\"ok\":false,\"message\":\"Bad request.\"}", 400);
  size_t n = httpd_req_get_hdr_value_len(req, "Cookie");
  if (n > 0 && n <= 1024) {
    std::string c(n + 1, '\0');
    if (httpd_req_get_hdr_value_str(req, "Cookie", &c[0], n + 1) == ESP_OK) {
      c.resize(n);
      std::lock_guard<std::mutex> l(s_auth_mu);
      sessions_load();
      if (s_sessions.revoke(cookie_value(c, "tonica_s"))) sessions_save();
    }
  }
  httpd_resp_set_hdr(req, "Set-Cookie", "tonica_s=; Max-Age=0; Path=/setup; HttpOnly; SameSite=Strict");
  ESP_LOGI(TAG, "setup locked by a browser");
  return send_json(req, "{\"ok\":true}");
}

// POST /setup/unlock: open a 60 s window for the button. JSON only, so a web page can't open (and
// thereby cancel) windows behind the owner's back.
esp_err_t h_unlock_post(httpd_req_t* req) {
  char ct[40] = {0};
  if (httpd_req_get_hdr_value_str(req, "Content-Type", ct, sizeof ct) != ESP_OK || strncasecmp(ct, "application/json", 16) != 0)
    return send_json(req, "{\"ok\":false,\"message\":\"Bad request.\"}", 400);
  if (via_hotspot(req)) return send_json(req, "{\"ok\":true,\"status\":\"ok\"}");  // nothing to unlock there
  std::string token;
  {
    uint8_t rnd[16];
    esp_fill_random(rnd, sizeof rnd);
    std::lock_guard<std::mutex> l(s_auth_mu);
    token = s_unlock.request(mono_ms(), rnd);
  }
  if (token.empty()) {  // another browser asked at the same time: nobody gets this window
    status_led_fx(LedFx::None);
    ESP_LOGW(TAG, "setup unlock: two requests at once, both cancelled");
    return send_json(req, "{\"ok\":false,\"status\":\"cancelled\"}", 409);
  }
  status_led_fx(LedFx::UnlockWait);
  ESP_LOGI(TAG, "setup unlock: waiting for the button (60 s)");
  return send_json(req, "{\"ok\":true,\"token\":\"" + token + "\",\"seconds\":60}");  // only this browser knows it
}

// GET /setup/unlock?t=<token>: pending / cancelled / expired / ok (sets the session cookie, once).
esp_err_t h_unlock_get(httpd_req_t* req) {
  char q[64] = {0}, v[40] = {0};
  std::string id;
  if (httpd_req_get_url_query_str(req, q, sizeof q) == ESP_OK && httpd_query_key_value(q, "t", v, sizeof v) == ESP_OK)
    id = v;
  std::string token;
  UnlockWindow::Status st;
  {
    std::lock_guard<std::mutex> l(s_auth_mu);
    int64_t now = mono_ms();
    st = s_unlock.status(id, now);
    if (st == UnlockWindow::kConfirmed && s_unlock.claim(id, now)) {
      sessions_load();
      uint8_t rnd[16];
      esp_fill_random(rnd, sizeof rnd);
      token = s_sessions.issue(int64_t(time(nullptr)), rnd);
      sessions_save();
    }
  }
  if (!token.empty()) {
    std::string cookie = "tonica_s=" + token + "; Max-Age=2592000; Path=/setup; HttpOnly; SameSite=Strict";
    httpd_resp_set_hdr(req, "Set-Cookie", cookie.c_str());
    ESP_LOGI(TAG, "setup unlocked for a browser");
    return send_json(req, "{\"ok\":true,\"status\":\"ok\"}");
  }
  static const char* const kNames[] = {"unknown", "pending", "claimed", "cancelled", "expired"};
  return send_json(req, std::string("{\"ok\":false,\"status\":\"") + kNames[st] + "\"}");
}

esp_err_t h_save(httpd_req_t* req) {
  if (!authorized(req)) return locked(req);
  int len = req->content_len;
  if (!json_request(req) || len <= 0 || len > 4096) return send_json(req, "{\"ok\":false,\"message\":\"Bad request.\"}", 400);
  std::string body(len, '\0');
  int got = 0;
  while (got < len) {
    int r = httpd_req_recv(req, &body[got], len - got);
    if (r <= 0) return ESP_FAIL;
    got += r;
  }
  // a new owner needs someone at the speaker: on its hotspot (button hold) or its USB cable. Decided on
  // the parsed JSON: a text search misses a key written with escapes ("chang\u0065_owner").
  bool change_owner = false;
  if (cJSON* pj = cJSON_Parse(body.c_str())) {
    change_owner = cJSON_GetObjectItem(pj, "change_owner") != nullptr;
    cJSON_Delete(pj);
  }
  if (change_owner && !via_hotspot(req))
    return send_json(req, "{\"ok\":false,\"message\":\"Change the owner from Tónica's own hotspot.\"}", 403);
  bool close = false, reboot = false;
  bool hotspot = s_active;  // the LED and closing belong to the hotspot; the home network just saves
  if (hotspot) status_led_fx(LedFx::PendingWhite);
  std::string reply = s_hooks.save ? s_hooks.save(body, close, reboot) : "{\"ok\":false}";
  esp_err_t e = send_json(req, reply);
  if (hotspot && close) {
    s_done = true;
    status_led_fx(LedFx::GreenFlash);
    xTaskCreatePinnedToCore(close_task, "setup_close", 3072, reboot ? (void*)1 : nullptr, 3, nullptr, 0);
  } else if (!hotspot && reboot) {  // e.g. a new name or quality from the home network
    xTaskCreatePinnedToCore(close_task, "setup_close", 3072, (void*)1, 3, nullptr, 0);
  } else if (hotspot) {
    status_led_fx(s_clients > 0 ? LedFx::CyanBreathe : LedFx::CyanBlink);
  }
  return e;
}

// Captive DNS: answer every A query with 192.168.4.1.
void dns_task(void*) {
  int s = socket(AF_INET, SOCK_DGRAM, 0);
  sockaddr_in a = {};
  a.sin_family = AF_INET;
  a.sin_port = htons(53);
  a.sin_addr.s_addr = htonl(INADDR_ANY);
  if (s < 0 || bind(s, (sockaddr*)&a, sizeof a) != 0) {
    ESP_LOGW(TAG, "DNS: bind failed");
    if (s >= 0) close(s);
    vTaskDelete(nullptr);
  }
  timeval tv = {1, 0};
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  uint8_t buf[512];
  while (!s_stop) {
    sockaddr_in from = {};
    socklen_t fl = sizeof from;
    int n = recvfrom(s, buf, sizeof buf - 16, 0, (sockaddr*)&from, &fl);
    if (n < 12) continue;
    // keep the header + first question, then append one A answer
    size_t q = 12;
    while (q < size_t(n) && buf[q]) q += buf[q] + 1;
    q += 5;  // terminating 0 + QTYPE + QCLASS
    if (q > size_t(n)) continue;
    buf[2] = 0x81;  // response, recursion desired
    buf[3] = 0x80;  // recursion available, no error
    buf[6] = 0, buf[7] = 1;  // ANCOUNT = 1
    buf[8] = buf[9] = buf[10] = buf[11] = 0;
    const uint8_t ans[] = {0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 192, 168, 4, 1};
    memcpy(buf + q, ans, sizeof ans);
    sendto(s, buf, q + sizeof ans, 0, (sockaddr*)&from, fl);
  }
  close(s);
  vTaskDelete(nullptr);
}

void on_ap_event(void*, esp_event_base_t, int32_t id, void*) {
  if (id == WIFI_EVENT_AP_STACONNECTED) s_clients++;
  else if (id == WIFI_EVENT_AP_STADISCONNECTED && s_clients > 0) s_clients--;
  if (!s_done) status_led_fx(s_clients > 0 ? LedFx::CyanBreathe : LedFx::CyanBlink);
}

void stop() {
  for (const char* p : kCaptivePaths) httpd_unregister_uri_handler(s_srv, p, HTTP_GET);
  if (!s_lan) {  // the home-network page keeps them
    httpd_unregister_uri_handler(s_srv, "/setup", HTTP_GET);
    httpd_unregister_uri_handler(s_srv, "/setup/state", HTTP_GET);
    httpd_unregister_uri_handler(s_srv, "/setup/playlists", HTTP_GET);
    httpd_unregister_uri_handler(s_srv, "/setup/save", HTTP_POST);
    httpd_unregister_uri_handler(s_srv, "/setup/preview", HTTP_POST);
  }
  esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_AP_STACONNECTED, on_ap_event);
  esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_AP_STADISCONNECTED, on_ap_event);
  s_stop = true;
  esp_wifi_set_mode(WIFI_MODE_STA);
  s_active = false;
  // reconnects were paused while the hotspot was up: resume them if the station is offline
  wifi_ap_record_t cur = {};
  if (esp_wifi_sta_get_ap_info(&cur) != ESP_OK) esp_wifi_connect();
}

void timeout_task(void* arg) {
  uint32_t timeout_s = uint32_t(uintptr_t(arg));
  uint64_t end = esp_timer_get_time() / 1000 + uint64_t(timeout_s) * 1000;
  while (!s_done && uint64_t(esp_timer_get_time() / 1000) < end) vTaskDelay(pdMS_TO_TICKS(1000));
  if (!s_done) {
    ESP_LOGW(TAG, "no network configured in %u s; hotspot closed", unsigned(timeout_s));
    stop();
    status_led_fx(LedFx::Fail);
  }
  vTaskDelete(nullptr);
}
}  // namespace

bool wifi_setup_active() { return s_active; }
int wifi_setup_clients() { return s_clients; }

void wifi_setup_stop() {
  if (!s_active) return;
  s_done = true;  // ends the timeout task without its failure blink
  stop();
  status_led_fx(LedFx::None);
  ESP_LOGI(TAG, "hotspot closed");
}

const httpd_uri_t kRoutes[] = {
    {.uri = "/setup", .method = HTTP_GET, .handler = h_page, .user_ctx = nullptr},
    {.uri = "/setup/state", .method = HTTP_GET, .handler = h_state, .user_ctx = nullptr},
    {.uri = "/setup/playlists", .method = HTTP_GET, .handler = h_playlists, .user_ctx = nullptr},
    {.uri = "/setup/save", .method = HTTP_POST, .handler = h_save, .user_ctx = nullptr},
    {.uri = "/setup/preview", .method = HTTP_POST, .handler = h_preview, .user_ctx = nullptr},
};

void wifi_setup_lan_start(httpd_handle_t srv, WifiSetupHooks hooks) {
  if (!srv || s_lan) return;
  if (!s_active) s_hooks = std::move(hooks);  // the hotspot set the same hooks already
  s_srv = srv;
  for (auto& r : kRoutes) httpd_register_uri_handler(srv, &r);  // already there if the hotspot runs: fine
  const httpd_uri_t unlock[] = {
      {.uri = "/setup/unlock", .method = HTTP_POST, .handler = h_unlock_post, .user_ctx = nullptr},
      {.uri = "/setup/unlock", .method = HTTP_GET, .handler = h_unlock_get, .user_ctx = nullptr},
      {.uri = "/setup/lock", .method = HTTP_POST, .handler = h_lock, .user_ctx = nullptr},
  };
  for (auto& r : unlock) httpd_register_uri_handler(srv, &r);
  s_lan = true;
  ESP_LOGI(TAG, "setup page on the home network: http://<name>.local/setup (unlock with the button)");
}

bool setup_authorized(httpd_req_t* req) { return authorized(req); }

bool setup_unlock_waiting() {
  std::lock_guard<std::mutex> l(s_auth_mu);
  return s_unlock.open(mono_ms());
}

bool setup_unlock_confirm() {
  std::lock_guard<std::mutex> l(s_auth_mu);
  return s_unlock.confirm(mono_ms());
}

void setup_sessions_clear() {
  std::lock_guard<std::mutex> l(s_auth_mu);
  sessions_load();
  s_sessions.clear();
  sessions_save();
}

bool wifi_setup_start(httpd_handle_t srv, const std::string& device_id, uint32_t timeout_s, WifiSetupHooks hooks) {
  if (s_active.exchange(true) || !srv) return false;
  if (!s_lan) s_hooks = std::move(hooks);  // never swapped while the home-network page may be using them
  s_srv = srv;
  s_stop = s_done = false;
  s_clients = 0;
  s_ap_ssid = "Tónica-Setup-" + device_id.substr(0, 4);
  if (!s_ap_netif) s_ap_netif = esp_netif_create_default_wifi_ap();

  wifi_config_t ap = {};
  memcpy(ap.ap.ssid, s_ap_ssid.data(), s_ap_ssid.size());
  ap.ap.ssid_len = uint8_t(s_ap_ssid.size());
  ap.ap.authmode = WIFI_AUTH_OPEN;  // only after a 15 s button hold or with no Wi-Fi saved; 5-minute limit
  ap.ap.max_connection = 2;
  wifi_ap_record_t cur = {};
  ap.ap.channel = esp_wifi_sta_get_ap_info(&cur) == ESP_OK ? cur.primary : 1;  // AP must share the STA channel
  esp_wifi_set_mode(WIFI_MODE_APSTA);
  esp_wifi_set_config(WIFI_IF_AP, &ap);
  scan();

  esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_STACONNECTED, on_ap_event, nullptr);
  esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_STADISCONNECTED, on_ap_event, nullptr);
  if (!s_lan)
    for (auto& r : kRoutes) httpd_register_uri_handler(srv, &r);
  for (const char* path : kCaptivePaths) {
    httpd_uri_t c = {.uri = path, .method = HTTP_GET, .handler = h_captive, .user_ctx = nullptr};
    httpd_register_uri_handler(srv, &c);
  }
  xTaskCreatePinnedToCore(dns_task, "captive_dns", 3072, nullptr, 3, nullptr, 0);
  if (timeout_s) xTaskCreatePinnedToCore(timeout_task, "setup_timeout", 2560, (void*)uintptr_t(timeout_s), 2, nullptr, 0);
  status_led_fx(LedFx::CyanBlink);
  ESP_LOGI(TAG, "hotspot '%s' up (open, channel %d)%s: join it and open http://192.168.4.1/setup", s_ap_ssid.c_str(),
           ap.ap.channel, timeout_s ? "" : ", until a network is configured");
  return true;
}
