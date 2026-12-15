#include "remote_control.h"
#include <algorithm>
#include <cstring>
#include <strings.h>
#include <mutex>
#include <string>
#include <vector>
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "listenica/version.h"
#include "plugin_host.h"
#include "status_led.h"

static const char* TAG = "remote";

enum class Gesture : uint8_t { Toggle, Next, Prev, Whats, Like, Vol };
enum class Res : uint8_t { Starting, Done, Pending, Ok, Fail, Busy };  // Starting: queued, first answer not in yet

static constexpr int kKeep = 8;                 // ids remembered for retries
static constexpr uint32_t kFirstAnswerMs = 150;  // how long httpd waits for the action's first answer
static constexpr uint32_t kPlayWaitMs = 8000, kLikeWaitMs = 8000;
static constexpr int kVolMin = 3277, kVolMax = 65535;  // 5% .. 100%, as the button
static constexpr uint32_t kPublishEveryMs = 250, kVolFadeMs = 1000, kVolFollowMs = 1500;

struct Entry {
  char id[33] = {0};
  Res res = Res::Fail;
  const char* reason = nullptr;
  uint32_t seq = 0;  // 0 = empty slot
};
struct Job {
  Gesture g;
  int arg;
  uint32_t seq;
};

static Entry s_ring[kKeep];
static int s_next = 0;
static uint32_t s_seq = 0;
static bool s_busy = false;  // the worker is running a gesture (including a pending wait)
static std::mutex s_mu;
static QueueHandle_t s_q = nullptr;
static RemoteHooks s_h;

static uint32_t ms() { return uint32_t(esp_timer_get_time() / 1000); }

static const char* res_name(Res r) {
  switch (r) {
    case Res::Done: return "done";
    case Res::Ok: return "ok";
    case Res::Fail: return "fail";
    case Res::Busy: return "busy";
    default: return "pending";  // Starting, Pending
  }
}

static const char* gesture_name(Gesture g) {
  static const char* n[] = {"toggle", "next", "prev", "whats", "like", "vol"};
  return n[int(g)];
}

static bool lookup(const char* id, Entry& out) {
  std::lock_guard<std::mutex> l(s_mu);
  for (auto& e : s_ring)
    if (e.seq && strcmp(e.id, id) == 0) {
      out = e;
      return true;
    }
  return false;
}

static void set_result(uint32_t seq, Res r, const char* reason = nullptr) {
  std::lock_guard<std::mutex> l(s_mu);
  for (auto& e : s_ring)
    if (e.seq == seq) {
      e.res = r;
      e.reason = reason;
      if (r != Res::Starting && r != Res::Pending) ESP_LOGI(TAG, "%s -> %s%s%s", e.id, res_name(r), reason ? " " : "", reason ? reason : "");
      return;
    }
}

// ------------------------------------------------------------ worker

static bool wait_for(const std::function<int()>& state, uint32_t timeout_ms) {
  for (uint32_t t0 = ms(); ms() - t0 < timeout_ms; vTaskDelay(pdMS_TO_TICKS(50))) {
    int s = state();
    if (s != 0) return s > 0;
  }
  return false;
}

static void fail(uint32_t seq, const char* reason) {
  status_led_fx(LedFx::Fail);
  set_result(seq, Res::Fail, reason);
}

// Volume steps arrive in bursts while the dial turns: follow our own value between steps (Spotify's
// copy lags the throttled publish), publish at most every 250 ms, fade the LED 1 s after the last step.
static uint16_t s_vol = 0;
static uint32_t s_vol_at = 0, s_pub_at = 0;
static bool s_vol_seen = false, s_pub_pending = false, s_fade_pending = false;

static void vol_step(const Job& j) {
  const ButtonActions& a = s_h.actions;
  uint32_t now = ms();
  int v = s_vol_seen && now - s_vol_at < kVolFollowMs ? int(s_vol) : (a.volume_get ? a.volume_get() : -1);
  if (v < 0) return fail(j.seq, "no_session");
  int nv = std::clamp(v + j.arg * 65535 / 100, kVolMin, kVolMax);
  bool limit = (nv == kVolMin && j.arg < 0) || (nv == kVolMax && j.arg > 0);
  status_led_fx(limit ? LedFx::LevelLimit : LedFx::Level, uint8_t(nv >> 8));
  if (a.volume_set_now) a.volume_set_now(uint16_t(nv));
  s_vol = uint16_t(nv);
  s_vol_at = now;
  s_vol_seen = s_fade_pending = true;
  if (now - s_pub_at >= kPublishEveryMs) {
    if (a.volume_publish) a.volume_publish(s_vol);
    s_pub_at = now;
    s_pub_pending = false;
  } else {
    s_pub_pending = true;
  }
  set_result(j.seq, Res::Done);
}

static void vol_housekeeping() {
  uint32_t now = ms();
  if (s_pub_pending && now - s_pub_at >= kPublishEveryMs) {
    if (s_h.actions.volume_publish) s_h.actions.volume_publish(s_vol);
    s_pub_at = now;
    s_pub_pending = false;
    ESP_LOGI(TAG, "volume %d%%", s_vol * 100 / 65535);
  }
  if (s_fade_pending && now - s_vol_at >= kVolFadeMs) {
    status_led_fx(LedFx::FadeWhite);
    s_fade_pending = false;
  }
}

static void run(const Job& j) {
  const ButtonActions& a = s_h.actions;
  if (j.g != Gesture::Vol) status_led_fx(LedFx::Tick);  // as a local press
  switch (j.g) {
    case Gesture::Toggle: {
      ActionResult r = a.toggle_play ? a.toggle_play() : ActionResult::Fail;
      if (r == ActionResult::Fail) return fail(j.seq, "nothing_to_play");
      if (r == ActionResult::Done) return set_result(j.seq, Res::Done);
      set_result(j.seq, Res::Pending);
      status_led_fx(LedFx::PendingWhite);
      if (!wait_for([&a] { return a.is_playing && a.is_playing() ? 1 : 0; }, kPlayWaitMs)) return fail(j.seq, "no_audio");
      status_led_fx(LedFx::FadeWhite);
      return set_result(j.seq, Res::Ok);
    }
    case Gesture::Next:
      if (!a.next || !a.next()) return fail(j.seq, "no_session");
      return set_result(j.seq, Res::Done);
    case Gesture::Prev:
      if (!a.previous || !a.previous(uint32_t(j.arg))) return fail(j.seq, "no_session");
      return set_result(j.seq, Res::Done);
    case Gesture::Whats:
      if (!a.whats_playing || !a.whats_playing())
        return fail(j.seq, s_h.notifications_on && !s_h.notifications_on() ? "notifications_off" : "no_session");
      return set_result(j.seq, Res::Done);
    case Gesture::Like: {
      ActionResult r = a.like ? a.like() : ActionResult::Fail;
      if (r == ActionResult::Fail) return fail(j.seq, "like_failed");
      if (r == ActionResult::Pending) {
        set_result(j.seq, Res::Pending);
        status_led_fx(LedFx::LikePending);
        if (!a.like_state || !wait_for(a.like_state, kLikeWaitMs)) return fail(j.seq, "like_failed");
        status_led_fx(LedFx::LikeDone);
        return set_result(j.seq, Res::Ok);
      }
      status_led_fx(LedFx::LikeDone);  // a follower forwarded it to its leader
      return set_result(j.seq, Res::Done);
    }
    case Gesture::Vol:
      return vol_step(j);
  }
}

static void worker(void*) {
  for (;;) {
    vol_housekeeping();
    TickType_t wait = s_pub_pending || s_fade_pending ? pdMS_TO_TICKS(50) : portMAX_DELAY;
    Job j;
    if (xQueueReceive(s_q, &j, wait) != pdTRUE) continue;
    run(j);
    std::lock_guard<std::mutex> l(s_mu);
    s_busy = false;
  }
}

// ------------------------------------------------------------ http

static cJSON* state_json() {
  RemoteState st = s_h.state ? s_h.state() : RemoteState{};
  cJSON* s = cJSON_CreateObject();
  cJSON_AddBoolToObject(s, "ready", st.ready);
  cJSON_AddBoolToObject(s, "active", st.active);
  cJSON_AddBoolToObject(s, "playing", st.playing);
  if (st.volume >= 0) cJSON_AddNumberToObject(s, "volume", st.volume);
  else cJSON_AddNullToObject(s, "volume");
  cJSON_AddStringToObject(s, "role", st.role);
  if (!st.track.empty()) cJSON_AddStringToObject(s, "track", st.track.c_str());
  if (!st.artist.empty()) cJSON_AddStringToObject(s, "artist", st.artist.c_str());
  cJSON_AddStringToObject(s, "ver", LISTENICA_VERSION);
  return s;
}

static esp_err_t send_json(httpd_req_t* req, cJSON* j, const char* status = nullptr) {
  char* txt = cJSON_PrintUnformatted(j);
  cJSON_Delete(j);
  if (!txt) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
  if (status) httpd_resp_set_status(req, status);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  esp_err_t e = httpd_resp_sendstr(req, txt);
  cJSON_free(txt);
  return e;
}

static esp_err_t reply(httpd_req_t* req, const char* id, Res r, const char* reason, const char* status = nullptr) {
  cJSON* j = cJSON_CreateObject();
  cJSON_AddStringToObject(j, "id", id);
  cJSON_AddStringToObject(j, "result", res_name(r));
  if (reason) cJSON_AddStringToObject(j, "reason", reason);
  cJSON_AddItemToObject(j, "state", state_json());
  return send_json(req, j, status);
}

static bool disabled(httpd_req_t* req) {
  if (!s_h.enabled || s_h.enabled()) return false;
  httpd_resp_set_status(req, "403 Forbidden");
  httpd_resp_set_type(req, "application/json");
  httpd_resp_sendstr(req, "{\"result\":\"fail\",\"reason\":\"disabled\"}");
  return true;
}

static esp_err_t h_cmd_post(httpd_req_t* req) {
  if (disabled(req)) return ESP_OK;
  // JSON only: a cross-origin browser POST with this type needs a CORS preflight, which is never
  // granted, so a web page open on the LAN can't send gestures (a text/plain form post could).
  char ct[48] = {0};
  if (httpd_req_get_hdr_value_str(req, "Content-Type", ct, sizeof ct) != ESP_OK || strncasecmp(ct, "application/json", 16) != 0)
    return reply(req, "", Res::Fail, "bad_request", "415 Unsupported Media Type");
  char body[257];
  size_t len = req->content_len;
  if (len == 0 || len >= sizeof body) return reply(req, "", Res::Fail, "bad_request", "400 Bad Request");
  size_t got = 0;
  while (got < len) {
    int r = httpd_req_recv(req, body + got, len - got);
    if (r <= 0) return ESP_FAIL;  // timeout or closed: the client retries with the same id
    got += size_t(r);
  }
  body[got] = 0;

  cJSON* j = cJSON_Parse(body);
  const cJSON* jid = cJSON_GetObjectItemCaseSensitive(j, "id");
  const cJSON* jg = cJSON_GetObjectItemCaseSensitive(j, "gesture");
  char id[33] = {0};
  bool ok = cJSON_IsString(jid) && jid->valuestring[0] && strlen(jid->valuestring) < sizeof id;
  if (ok) strcpy(id, jid->valuestring);
  Job job = {Gesture::Toggle, 0, 0};
  if (ok && cJSON_IsString(jg)) {
    static const char* names[] = {"toggle", "next", "prev", "whats", "like", "vol"};
    ok = false;
    for (int i = 0; i < 6; i++)
      if (strcmp(jg->valuestring, names[i]) == 0) {
        job.g = Gesture(i);
        ok = true;
      }
  } else {
    ok = false;
  }
  if (ok && job.g == Gesture::Vol) {
    const cJSON* d = cJSON_GetObjectItemCaseSensitive(j, "delta");
    ok = cJSON_IsNumber(d) && d->valueint >= -10 && d->valueint <= 10 && d->valueint != 0;
    if (ok) job.arg = d->valueint;
  } else if (ok && job.g == Gesture::Prev) {
    const cJSON* a = cJSON_GetObjectItemCaseSensitive(j, "first_press_ago_ms");
    if (cJSON_IsNumber(a) && a->valuedouble >= 0) job.arg = int(std::min(a->valuedouble, 60000.0));
  }
  cJSON_Delete(j);
  if (!ok) return reply(req, id, Res::Fail, "bad_request", "400 Bad Request");

  Entry prev;
  if (lookup(id, prev)) return reply(req, id, prev.res, prev.reason);  // a retry: never act twice

  bool ready = s_h.ready && s_h.ready();
  Res r;
  const char* reason = nullptr;
  {
    std::lock_guard<std::mutex> l(s_mu);
    job.seq = ++s_seq;
    if (!ready) {
      r = Res::Fail;
      reason = "not_ready";
    } else if (s_busy) {
      r = Res::Busy;
    } else {
      r = Res::Starting;
      s_busy = true;
    }
    Entry& e = s_ring[s_next];
    s_next = (s_next + 1) % kKeep;
    strcpy(e.id, id);
    e.res = r;
    e.reason = reason;
    e.seq = job.seq;
  }
  ESP_LOGI(TAG, "%s: %s%s", id, gesture_name(job.g), r == Res::Starting ? "" : r == Res::Busy ? " (busy)" : " (not ready)");
  if (r != Res::Starting) return reply(req, id, r, reason);
  if (xQueueSend(s_q, &job, 0) != pdTRUE) {  // can't happen while s_busy guards the single slot
    {
      std::lock_guard<std::mutex> l(s_mu);
      s_busy = false;
    }
    set_result(job.seq, Res::Busy);
    return reply(req, id, Res::Busy, nullptr);
  }
  // Most gestures answer within a few ms; otherwise reply "pending" and let the client poll.
  Entry now;
  now.res = Res::Starting;  // evicted meanwhile: still pending
  for (uint32_t t0 = ms(); lookup(id, now) && now.res == Res::Starting && ms() - t0 < kFirstAnswerMs;)
    vTaskDelay(pdMS_TO_TICKS(10));
  return reply(req, id, now.res, now.reason);
}

static esp_err_t h_cmd_get(httpd_req_t* req) {
  if (disabled(req)) return ESP_OK;
  char q[64] = {0}, id[33] = {0};
  if (httpd_req_get_url_query_str(req, q, sizeof q) != ESP_OK || httpd_query_key_value(q, "id", id, sizeof id) != ESP_OK)
    return reply(req, "", Res::Fail, "bad_request", "400 Bad Request");
  Entry e;
  if (!lookup(id, e)) return reply(req, id, Res::Fail, "unknown_id", "404 Not Found");
  return reply(req, id, e.res, e.reason);
}

static esp_err_t h_state(httpd_req_t* req) { return disabled(req) ? ESP_OK : send_json(req, state_json()); }

// POST /remote/<plugin id>?cmd=... (or the same keys in a JSON body): a plugin's own remote commands,
// e.g. /remote/compulink?cmd=volume_up. POST + JSON only, like /remote/cmd: a web page can't send it.
static esp_err_t h_plugin(httpd_req_t* req) {
  if (disabled(req)) return ESP_OK;
  char ct[40] = {0};
  if (httpd_req_get_hdr_value_str(req, "Content-Type", ct, sizeof ct) != ESP_OK || strncasecmp(ct, "application/json", 16) != 0) {
    httpd_resp_set_status(req, "415 Unsupported Media Type");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"POST with Content-Type: application/json\"}");
  }
  char q[160] = {0};
  httpd_req_get_url_query_str(req, q, sizeof q);
  std::string query = q;
  if (req->content_len > 0 && req->content_len < 512) {  // JSON body keys become query keys
    std::string body(req->content_len, '\0');
    int got = 0;
    while (got < int(body.size())) {
      int r = httpd_req_recv(req, &body[got], body.size() - got);
      if (r <= 0) break;
      got += r;
    }
    if (cJSON* j = cJSON_Parse(body.c_str())) {
      for (cJSON* it = j->child; it; it = it->next)
        if (cJSON_IsString(it) && it->string)
          query += std::string(query.empty() ? "" : "&") + it->string + "=" + it->valuestring;
      cJSON_Delete(j);
    }
  }
  const char* id = req->uri + strlen("/remote/");
  std::string pid(id, strcspn(id, "?"));
  char out[256] = {0};
  int status = plugin_host_remote(pid.c_str(), query.c_str(), out, sizeof out);
  const char* st = status == 200 ? "200 OK" : status == 400 ? "400 Bad Request" : status == 409 ? "409 Conflict" : "404 Not Found";
  httpd_resp_set_status(req, st);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_sendstr(req, out);
}

void remote_control_start(httpd_handle_t srv, RemoteHooks hooks) {
  if (!srv || s_q) return;
  s_h = std::move(hooks);
  s_q = xQueueCreate(1, sizeof(Job));
  // Priority 6: above the network tasks (5) so a gesture starts at once. PSRAM stack: the actions
  // are the button's, which run from a PSRAM stack too (nothing here touches flash).
  xTaskCreatePinnedToCoreWithCaps(worker, "remote", 4096, nullptr, 6, nullptr, 0, MALLOC_CAP_SPIRAM);
  httpd_uri_t u[] = {
      {.uri = "/remote/cmd", .method = HTTP_POST, .handler = h_cmd_post, .user_ctx = nullptr},
      {.uri = "/remote/cmd", .method = HTTP_GET, .handler = h_cmd_get, .user_ctx = nullptr},
      {.uri = "/remote/state", .method = HTTP_GET, .handler = h_state, .user_ctx = nullptr},
  };
  for (auto& x : u)
    if (httpd_register_uri_handler(srv, &x) != ESP_OK) ESP_LOGE(TAG, "could not register %s", x.uri);
  static std::vector<std::string> s_uris;  // kept alive with the server
  for (int i = 0; i < plugin_host_count(); i++) {
    s_uris.push_back(std::string("/remote/") + plugin_host_id(i));
    httpd_uri_t x = {.uri = s_uris.back().c_str(), .method = HTTP_POST, .handler = h_plugin, .user_ctx = nullptr};
    if (httpd_register_uri_handler(srv, &x) != ESP_OK) ESP_LOGE(TAG, "could not register %s", x.uri);
  }
  ESP_LOGI(TAG, "remote control on /remote/cmd");
}
