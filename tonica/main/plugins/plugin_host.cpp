#include "plugin_host.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#include "esp_elf.h"
#include "esp_heap_caps.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "listenica/platform.h"
#include "listenica/player.h"
#include "nvs.h"
#include "plugin_services.h"
#include "plugin_store.h"
#include "plugin_settings.h"

static const char* TAG = "plugins";
static const char* NS = "soloist";

// ---- the built-in plugins
// Built-in plugins: their entry functions (TP_ENTRY with TP_BUILTIN; none at the moment: every plugin is
// installed from the marketplace). Installed plugins join the same table.
static int (*const kBuiltins[])(int, char*[]) = {nullptr};
static constexpr int kMax = 8;
static const tp_plugin* kPlugins[kMax];
static int kCount = 0;

struct Slot {
  bool on = false;
  TpValues vals;
  TpStrings strs;  // string and secret settings
  std::atomic<bool> running{false};
  std::atomic<int> calls{0};  // calls from other tasks (speak, remote) in progress; stop waits for them
};
static Slot s_slots[kMax];
static std::mutex s_mu;  // on + vals
static bool s_loaded = false;

static listenica::Player* s_player = nullptr;
static PluginHostHooks s_hooks;
static QueueHandle_t s_q = nullptr;
static std::atomic<bool> s_check_pending{false};  // one queued state check at a time

enum MsgKind { kCheck, kEvent, kApply, kConsole };
struct Msg {
  MsgKind kind;
  int idx;       // kApply / kConsole: plugin
  int ev;        // kEvent
  uint32_t gen;  // kEvent
  char* text;    // kConsole (heap) / kApply: 1 = a restart field changed
};

static int64_t host_now_ms() { return esp_timer_get_time() / 1000; }

// Crash guard for every plugin call: the plugin being called is noted in RTC memory (kept across a
// crash reset, no flash writes); a crash while it's set switches that plugin off at the next boot.
static RTC_NOINIT_ATTR uint32_t s_rtc_magic;
static RTC_NOINIT_ATTR char s_rtc_id[12];
static constexpr uint32_t kRtcMagic = 0x504c4721;  // "PLG!"
static std::atomic<int> s_in_plugin{0};  // calls run on several tasks: clear the mark after the last
struct InPlugin {
  explicit InPlugin(const char* id) {
    s_in_plugin++;
    snprintf(s_rtc_id, sizeof s_rtc_id, "%s", id);
    s_rtc_magic = kRtcMagic;
  }
  ~InPlugin() {
    if (--s_in_plugin == 0) s_rtc_magic = 0;
  }
};

// A call from outside the worker (notify task, web server): counted, and refused once the plugin is
// stopping, so stop() never runs under it. apply() clears `running` first, then waits for `calls` to drain.
struct OutsideCall {
  Slot& s;
  bool ok;
  explicit OutsideCall(Slot& slot) : s(slot) {
    s.calls++;
    ok = s.running;
    if (!ok) s.calls--;
  }
  ~OutsideCall() {
    if (ok) s.calls--;
  }
};

static void crash_check() {  // boot, before any plugin runs
  esp_reset_reason_t r = esp_reset_reason();
  bool crashed = r == ESP_RST_PANIC || r == ESP_RST_INT_WDT || r == ESP_RST_TASK_WDT || r == ESP_RST_WDT;
  if (s_rtc_magic == kRtcMagic && crashed) {
    s_rtc_id[sizeof s_rtc_id - 1] = 0;
    ESP_LOGE(TAG, "plugin '%s' crashed Tónica: switched off", s_rtc_id);
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
      nvs_set_i32(h, (std::string(s_rtc_id) + ".on").c_str(), 0);
      nvs_commit(h);
      nvs_close(h);
    }
  }
  s_rtc_magic = 0;
}
static int find(const char* id) {
  for (int i = 0; i < kCount; i++)
    if (strcmp(kPlugins[i]->id, id) == 0) return i;
  return -1;
}

// ---- the tp_host given to plugins
static void h_log(const char* m) { ESP_LOGI(TAG, "%s", m); }
static int h_get(const char* id, const char* key) {
  int i = find(id);
  if (i < 0) return 0;
  std::lock_guard<std::mutex> l(s_mu);
  auto it = s_slots[i].vals.find(key);
  if (it != s_slots[i].vals.end()) return it->second;
  for (int f = 0; f < kPlugins[i]->n_fields; f++)
    if (strcmp(kPlugins[i]->fields[f].key, key) == 0) return kPlugins[i]->fields[f].def;
  return 0;
}
static int h_get_str(const char* id, const char* key, char* out, int len) {
  int i = find(id);
  if (i < 0 || len <= 0) return -1;
  std::lock_guard<std::mutex> l(s_mu);
  auto it = s_slots[i].strs.find(key);
  std::string v = it == s_slots[i].strs.end() ? "" : it->second;
  snprintf(out, size_t(len), "%s", v.c_str());
  return int(v.size());
}
static void h_spawn(const char* name, int stack, int prio, void (*fn)(void*), void* arg) {
  listenica::spawn_thread(name, size_t(stack), true, prio, fn, arg);  // core 0, PSRAM stack: no flash I/O
}
static void h_pause() {
  if (s_hooks.pause_spotify) s_hooks.pause_spotify();
}
static bool h_playing() { return s_hooks.playing_here && s_hooks.playing_here(); }
static void h_hold_add(uint32_t gen) {
  if (s_player) s_player->output_hold().add_holder(gen);
}
static void h_hold_release(uint32_t gen) {
  if (s_player) s_player->output_hold().release(gen);
}
static const tp_host kHost = {
    .api = TP_API,
    .log = h_log,
    .now_ms = host_now_ms,
    .get = h_get,
    .spawn = h_spawn,
    .pause_spotify = h_pause,
    .playing_here = h_playing,
    .hold_add = h_hold_add,
    .hold_release = h_hold_release,
    .print = svc_print,
    .now_us = svc_now_us,
    .sleep_ms = svc_sleep_ms,
    .mutex_new = svc_mutex_new,
    .mutex_lock = svc_mutex_lock,
    .mutex_unlock = svc_mutex_unlock,
    .mutex_free = svc_mutex_free,
    .pin_usable = svc_pin_usable,
    .pulse_open = svc_pulse_open,
    .pulse_send = svc_pulse_send,
    .pulse_done = svc_pulse_done,
    .pulse_busy = svc_pulse_busy,
    .pulse_close = svc_pulse_close,
    .edges_open = svc_edges_open,
    .edges_read = svc_edges_read,
    .edges_close = svc_edges_close,
    .get_str = h_get_str,
    .alloc = svc_alloc,
    .free = svc_free,
    .http = svc_http,
    .b64_decode = svc_b64_decode,
    .json_longest = svc_json_longest,
};

// ---- settings
static bool api_ok(uint32_t api) { return (api >> 16) == TP_API_MAJOR && (api & 0xFFFF) <= TP_API_MINOR; }

// Asks an entry for its descriptor and adds it (under s_mu). False: refused (interface, id, full).
static bool add_plugin(const tp_plugin* p, const char* from) {
  if (!p || !p->id) {
    ESP_LOGW(TAG, "%s: no plugin descriptor", from);
    return false;
  }
  std::string bad = tp_check_descriptor(*p);  // refused, never a crash at boot
  if (!bad.empty()) {
    ESP_LOGW(TAG, "%s: plugin refused: %s", from, bad.c_str());
    return false;
  }
  if (!api_ok(p->api) || kCount >= kMax) {
    ESP_LOGW(TAG, "%s: plugin '%s' refused (interface %u.%u, firmware %u.%u)", from, p->id, unsigned(p->api >> 16),
             unsigned(p->api & 0xFFFF), unsigned(TP_API_MAJOR), unsigned(TP_API_MINOR));
    return false;
  }
  for (int i = 0; i < kCount; i++)
    if (strcmp(kPlugins[i]->id, p->id) == 0) return false;  // already there
  kPlugins[kCount++] = p;
  return true;
}

static bool register_entry(int (*entry)(int, char*[]), const char* from) {
  const tp_plugin* p = nullptr;
  char* argv[2] = {(char*)&kHost, (char*)&p};
  if (entry(2, argv) != 0) p = nullptr;
  return add_plugin(p, from);
}

void plugin_host_load() {
  std::lock_guard<std::mutex> l(s_mu);
  if (s_loaded) return;
  s_loaded = true;
  crash_check();
  for (auto e : kBuiltins)
    if (e) register_entry(e, "built-in");
  plugin_store_boot(&kHost, add_plugin);  // installed plugins, from flash into PSRAM (boot, main task)
  nvs_handle_t h;
  bool open = nvs_open(NS, NVS_READONLY, &h) == ESP_OK;
  for (int i = 0; i < kCount; i++) {
    const tp_plugin& p = *kPlugins[i];
    s_slots[i].vals = tp_defaults(p);
    s_slots[i].strs = tp_default_strings(p);
    int32_t x;
    if (open && nvs_get_i32(h, tp_nvs_key(p.id, "on").c_str(), &x) == ESP_OK) s_slots[i].on = x != 0;
    for (int f = 0; f < p.n_fields && open; f++) {
      std::string k = tp_nvs_key(p.id, p.fields[f].key);
      if (tp_is_string(p.fields[f])) {
        size_t n = 0;
        if (nvs_get_str(h, k.c_str(), nullptr, &n) == ESP_OK && n > 0) {
          std::string v(n, '\0');
          nvs_get_str(h, k.c_str(), &v[0], &n);
          v.resize(n - 1);
          s_slots[i].strs[p.fields[f].key] = v;
        }
      } else if (nvs_get_i32(h, k.c_str(), &x) == ESP_OK) {
        s_slots[i].vals[p.fields[f].key] = int(x);
      }
    }
  }
  if (open) nvs_close(h);
}

static void update_hold_enabled() {
  if (!s_player) return;
  bool want = false;
  for (int i = 0; i < kCount; i++) want |= s_slots[i].running && kPlugins[i]->wants_start_hold;
  s_player->output_hold().set_enabled(want);
}

// ---- worker: every plugin callback runs here, in order
static void post(const Msg& m) {
  if (!s_q || xQueueSend(s_q, &m, 0) != pdTRUE) {
    if (m.kind == kConsole) free(m.text);
    ESP_LOGW(TAG, "plugin queue full: dropped a message (%d)", m.kind);
  }
}

static void dispatch(int ev, uint32_t gen) {
  for (int i = 0; i < kCount; i++)
    if (s_slots[i].running && kPlugins[i]->on_event) {
      InPlugin g(kPlugins[i]->id);
      kPlugins[i]->on_event(ev, gen);
    }
}

static void apply(int i, bool restart_changed) {
  const tp_plugin& p = *kPlugins[i];
  bool on;
  {
    std::lock_guard<std::mutex> l(s_mu);
    on = s_slots[i].on;
  }
  InPlugin guard(p.id);  // stop, start and settings changes are all guarded (no flash writes)
  if (s_slots[i].running && (!on || restart_changed)) {
    s_slots[i].running = false;  // no new outside calls from here on
    for (int t = 0; s_slots[i].calls > 0 && t < 3000; t++) vTaskDelay(pdMS_TO_TICKS(10));  // a speak: <= 30 s
    if (s_slots[i].calls > 0) ESP_LOGW(TAG, "%s: stopping while a call is still running", p.id);
    if (p.stop) p.stop();
    if (s_player) s_player->output_hold().clear();  // never leave a start held by a stopped plugin
    ESP_LOGI(TAG, "%s stopped", p.id);
  }
  if (on && !s_slots[i].running) {
    bool ok = !p.start || p.start(&kHost);
    s_slots[i].running = ok;
    ESP_LOGI(TAG, "%s %s", p.id, ok ? "started" : "failed to start: left off");
  } else if (on && p.on_settings_changed) {
    p.on_settings_changed();
  }
  update_hold_enabled();
  if ((p.api & 0xFFFF) >= 1 && p.speak && s_hooks.voice_changed) s_hooks.voice_changed();  // phrases re-rendered
}

static void worker(void*) {
  TpSnap prev;
  if (s_hooks.snapshot) prev = s_hooks.snapshot();
  for (int i = 0; i < kCount; i++) apply(i, false);
  Msg m;
  for (;;) {
    bool got = xQueueReceive(s_q, &m, pdMS_TO_TICKS(500)) == pdTRUE;
    if (got && m.kind == kEvent) {
      dispatch(m.ev, m.gen);
    } else if (got && m.kind == kApply) {
      apply(m.idx, m.text != nullptr);
    } else if (got && m.kind == kConsole) {
      const tp_plugin& p = *kPlugins[m.idx];
      if (!s_slots[m.idx].running) printf("ERR %s is off\n", p.id);
      else if (p.console) {
        InPlugin g(p.id);
        p.console(m.text);
      }
      else printf("ERR %s has no console commands\n", p.id);
      fflush(stdout);
      free(m.text);
    }
    // state changes (also polled: Sinfónica following doesn't go through Connect); nothing to do
    // while no plugin runs
    if (!got || m.kind == kCheck) {
      if (got) s_check_pending = false;
      bool any = false;
      for (int i = 0; i < kCount; i++) any |= s_slots[i].running;
      if (!s_hooks.snapshot || !any) continue;
      TpSnap now = s_hooks.snapshot();
      for (int ev : tp_classify(prev, now)) dispatch(ev, 0);
      prev = now;
    }
  }
}

// Player thread, synchronously at every silent->playing start (only while the hold is enabled):
// add the holders now, before audio can flow, then let the worker tell the plugins.
static void on_start(uint32_t gen, void*) {
  int held = 0;
  for (int i = 0; i < kCount; i++)
    if (s_slots[i].running && kPlugins[i]->wants_start_hold) {
      s_player->output_hold().add_holder(gen);
      held++;
    }
  Msg m = {kEvent, -1, TP_PLAY_STARTING, gen, nullptr};
  if (!s_q || xQueueSend(s_q, &m, 0) != pdTRUE)
    for (int k = 0; k < held; k++) s_player->output_hold().release(gen);  // nobody would release it
}

void plugin_host_start(listenica::Player* player, PluginHostHooks hooks) {
  if (s_q) return;
  plugin_host_load();
  s_player = player;
  s_hooks = std::move(hooks);
  s_q = xQueueCreate(16, sizeof(Msg));
  player->set_start_listener(on_start, nullptr);
  // internal-RAM stack (plugins may touch drivers); priority 6 on core 0, above the network tasks, so a
  // start reaches the plugins (and B0 goes out) while TLS handshakes busy the core; it mostly waits
  xTaskCreatePinnedToCore(worker, "plugins", 4096, nullptr, 6, nullptr, 0);
}

void plugin_host_state_changed() {
  if (!s_q || s_check_pending.exchange(true)) return;  // a check is queued already: it reads the latest state
  Msg m = {kCheck, -1, 0, 0, nullptr};
  if (xQueueSend(s_q, &m, 0) != pdTRUE) s_check_pending = false;
}

// ---- setup page
void plugin_host_state_json(cJSON* root) {
  plugin_host_load();
  cJSON* a = cJSON_AddArrayToObject(root, "plugins");
  std::lock_guard<std::mutex> l(s_mu);
  for (int i = 0; i < kCount; i++) {
    cJSON* d = tp_describe(*kPlugins[i], s_slots[i].on, s_slots[i].vals, s_slots[i].strs);
    if ((kPlugins[i]->api & 0xFFFF) >= 1 && kPlugins[i]->speak) cJSON_AddBoolToObject(d, "voice", true);  // gets a preview
    cJSON_AddItemToArray(a, d);
  }
}

std::string plugin_host_validate(const cJSON* plugins) {
  if (!plugins) return "";
  if (!cJSON_IsObject(plugins)) return "Bad plugin settings.";
  plugin_host_load();
  for (int i = 0; i < kCount; i++) {
    const tp_plugin& p = *kPlugins[i];
    const cJSON* in = cJSON_GetObjectItemCaseSensitive(plugins, p.id);
    if (!in) continue;
    bool on;
    TpValues v;
    TpStrings st;
    {
      std::lock_guard<std::mutex> l(s_mu);
      on = s_slots[i].on;
      v = s_slots[i].vals;
      st = s_slots[i].strs;
    }
    if (!tp_parse_save(p, in, on, v, st)) return std::string(p.name) + ": bad settings.";
    std::string err = tp_validate(p, v, st);
    if (!err.empty()) return std::string(p.name) + ": " + err;
  }
  return "";
}

std::string plugin_host_save(const cJSON* plugins) {
  std::string err = plugin_host_validate(plugins);
  if (!err.empty() || !plugins) return err;
  for (int i = 0; i < kCount; i++) {
    const tp_plugin& p = *kPlugins[i];
    const cJSON* in = cJSON_GetObjectItemCaseSensitive(plugins, p.id);
    if (!in) continue;
    bool on;
    TpValues v;
    TpStrings st;
    {
      std::lock_guard<std::mutex> l(s_mu);
      on = s_slots[i].on;
      v = s_slots[i].vals;
      st = s_slots[i].strs;
    }
    if (!tp_parse_save(p, in, on, v, st)) return std::string(p.name) + ": bad settings.";
    std::string err = tp_validate(p, v, st);
    if (!err.empty()) return std::string(p.name) + ": " + err;
    bool restart_changed = false, changed = false;
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return "Couldn't save the settings.";
    {
      std::lock_guard<std::mutex> l(s_mu);
      if (on != s_slots[i].on) {
        nvs_set_i32(h, tp_nvs_key(p.id, "on").c_str(), on ? 1 : 0);
        changed = true;
      }
      for (int f = 0; f < p.n_fields; f++) {
        const char* k = p.fields[f].key;
        if (tp_is_string(p.fields[f])) {
          if (st[k] == s_slots[i].strs[k]) continue;
          if (st[k].empty()) nvs_erase_key(h, tp_nvs_key(p.id, k).c_str());
          else nvs_set_str(h, tp_nvs_key(p.id, k).c_str(), st[k].c_str());
        } else {
          if (v[k] == s_slots[i].vals[k]) continue;
          nvs_set_i32(h, tp_nvs_key(p.id, k).c_str(), v[k]);
        }
        changed = true;
        restart_changed |= p.fields[f].restart;
      }
      s_slots[i].on = on;
      s_slots[i].vals = v;
      s_slots[i].strs = st;
    }
    nvs_commit(h);
    nvs_close(h);
    if (changed) post({kApply, i, 0, 0, restart_changed ? (char*)1 : nullptr});
  }
  return "";
}

// ---- console and LAN remote
void plugin_host_console(const char* args) {
  while (*args == ' ') args++;
  if (!*args) {
    for (int i = 0; i < kCount; i++)
      printf("plugin %s: %s%s\n", kPlugins[i]->id, s_slots[i].on ? "on" : "off",
             s_slots[i].running ? ", running" : "");
    if (!kCount) printf("no plugins\n");
    fflush(stdout);
    return;
  }
  if (strncmp(args, "catalog", 7) == 0 && (!args[7] || args[7] == ' ')) {  // plugin catalog [<url>|default]
    std::string url = args[7] ? args + 8 : "";
    if (url == "default") url.clear();
    plugin_store_set_catalog(url);
    printf("OK plugin catalog %s\n", url.empty() ? "is Tónica's site (default)" : "set");
    fflush(stdout);
    return;
  }
  if (strncmp(args, "uninstall ", 10) == 0) {  // serial: someone with the board in hand
    int r = plugin_store_uninstall(args + 10);
    printf(r == 200 ? "OK uninstalling (restarts when done)\n" : r == 404 ? "ERR not installed\n" : "ERR busy\n");
    fflush(stdout);
    return;
  }
  if (strncmp(args, "auto ", 5) == 0) {  // the automatic signed install, now (tests the catalog path)
    plugin_store_auto_install(args + 5, 1000);
    printf("OK automatic install of %s starting (log: plugins)\n", args + 5);
    fflush(stdout);
    return;
  }
  const char* sp = strchr(args, ' ');
  std::string id = sp ? std::string(args, sp - args) : std::string(args);
  int i = find(id.c_str());
  if (i < 0) {
    printf("ERR unknown plugin '%s'\n", id.c_str());
    fflush(stdout);
    return;
  }
  post({kConsole, i, 0, 0, strdup(sp ? sp + 1 : "")});
}

void plugin_host_voice_starting() {
  if (!s_player || !s_player->output_hold().enabled() || (s_hooks.playing_here && s_hooks.playing_here())) return;
  uint32_t gen = s_player->output_hold().arm(host_now_ms());
  int held = 0;
  for (int i = 0; i < kCount; i++)
    if (s_slots[i].running && kPlugins[i]->wants_start_hold) {
      s_player->output_hold().add_holder(gen);
      held++;
    }
  if (!held) return;
  post({kEvent, -1, TP_VOICE_STARTING, gen, nullptr});
  while (s_player->output_hold().held(host_now_ms())) vTaskDelay(pdMS_TO_TICKS(20));  // ends by 6 s at most
}

int plugin_host_remote(const char* id, const char* query, char* reply, int reply_len) {
  int i = find(id);
  if (i < 0 || !kPlugins[i]->remote) {
    snprintf(reply, reply_len, "{\"ok\":false,\"error\":\"unknown\"}");
    return 404;
  }
  OutsideCall call(s_slots[i]);
  if (!call.ok) {
    snprintf(reply, reply_len, "{\"ok\":false,\"error\":\"%s off\"}", id);
    return 409;
  }
  if (reply_len > 0) reply[0] = 0;  // a plugin that writes nothing sends an empty object, not garbage
  InPlugin g(kPlugins[i]->id);
  int st = kPlugins[i]->remote(query, reply, reply_len);
  if (reply_len > 1 && !reply[0]) snprintf(reply, size_t(reply_len), "{}");
  return st;  // web server task: plugins only queue work here
}

int plugin_host_count() { return kCount; }
const char* plugin_host_id(int i) { return i >= 0 && i < kCount ? kPlugins[i]->id : ""; }

// ---- voices for spoken notifications (notify.cpp)
static int voice_index() {  // a running plugin built for >= 1.1 that offers a voice
  for (int i = 0; i < kCount; i++)
    if (s_slots[i].running && (kPlugins[i]->api & 0xFFFF) >= 1 && kPlugins[i]->speak) return i;
  return -1;
}

bool plugin_voice_available() { return voice_index() >= 0; }

uint32_t plugin_voice_hash() {
  int i = voice_index();
  if (i < 0 || !kPlugins[i]->voice_hash) return 0;
  OutsideCall call(s_slots[i]);
  if (!call.ok) return 0;
  InPlugin g(kPlugins[i]->id);
  return kPlugins[i]->voice_hash();
}

int plugin_voice_speak(const std::string& text, std::vector<int16_t>& pcm, uint32_t& rate, std::string& err) {
  int i = voice_index();
  OutsideCall call(s_slots[i < 0 ? 0 : i]);
  if (i < 0 || !call.ok) {
    err = "no voice plugin";
    return -1;
  }
  int16_t* out = nullptr;
  size_t n = 0;
  char e[256] = {0};
  rate = 24000;
  int st;
  {
    InPlugin g(kPlugins[i]->id);
    st = kPlugins[i]->speak(text.c_str(), &out, &n, &rate, e, sizeof e);
  }
  if (st == 200 && out && n) pcm.assign(out, out + n);
  if (out) svc_free(out);
  if (st != 200 || pcm.empty()) err = e[0] ? e : "no audio";
  return st;
}
