// JVC Compu Link plugin: powers a JVC amplifier on when music starts, selects Tónica's input, holds the
// audio while it warms up, pauses Spotify when someone switches the amp to another source, and powers it
// off after idle when Tónica switched it on.
//
// It talks to the firmware only through the host table (plugin_api.h): the pulse trains and the edge
// timestamps are firmware services, so the same source builds into the firmware (TP_BUILTIN) or as a
// loadable file that runs from PSRAM.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

#include "cl_decode.h"
#include "cl_logic.h"
#include "plugin_api.h"

static const char* const kId = "compulink";

// ---- settings
static const char* const kInputs[] = {"Phono", "CD", "Tape 1", "Tape 2"};
static const char* const kInputWarn[] = {nullptr, nullptr, nullptr,
                                         "Tónica can't switch Tape 2 on: make sure it's selected on the amplifier."};
static const char* const kWires[] = {"Two pins (recommended)", "One pin"};
static const char* const kWireHelp[] = {
    "GPIO TX ──►|── 1k ──┬── tip\n                     │\ntip ── 22k ──┬── GPIO RX\n             33k\n"
    "GND ─────────┴───────── sleeve\nDiode: 1N5817 or BAT85, stripe toward the 1k.",
    "GPIO TX ── 1k ── tip\nGND ──────────── sleeve"};
static const char* const kWireWarn[] = {
    nullptr,
    "Simpler, but when the amplifier sends, its 5 V exceeds the ESP32's 3.6 V input limit (the 1 kΩ limits the "
    "current). Two-pin wiring stays within spec."};
static const char* const kTape2 = "Not available with Tape 2";
enum { F_IN, F_PWR, F_SEL, F_AWAY, F_WARM, F_IDLE, F_VOX, F_WIRE, F_TX, F_RX, F_N };
static const tp_field kFields[F_N] = {
    {"in", "Tónica is plugged into", TP_ENUM, 1, 0, 3, kInputs, nullptr, kInputWarn},
    {"pwr", "Turn the amplifier on when music starts", TP_BOOL, 1, 0, 1},
    {"sel", "Switch to Tónica's input when music starts", TP_BOOL, 1, 0, 1, nullptr, nullptr, nullptr,
     TP_STYLE_DEFAULT, false, nullptr, nullptr, "in=3", kTape2},
    {"away", "Pause Spotify when the amp switches to another source", TP_BOOL, 1, 0, 1, nullptr, nullptr, nullptr,
     TP_STYLE_DEFAULT, false, nullptr, nullptr, "in=3", kTape2},
    {"warm", "Amplifier warm-up (s)", TP_INT, 3, 0, 6},
    {"idle", "Turn the amplifier off after (min idle, 0 = never)", TP_INT, 15, 0, 240, nullptr, nullptr, nullptr,
     TP_STYLE_DEFAULT, false, "Only when Tónica switched it on and nobody picked another source since."},
    {"vox", "Spoken notifications wake the amplifier", TP_BOOL, 0, 0, 1},
    {"wire", "Wiring", TP_ENUM, 0, 0, 1, kWires, kWireHelp, kWireWarn, TP_STYLE_TABS, true},
    {"tx", "Send pin (GPIO)", TP_INT, 8, 1, 48, nullptr, nullptr, nullptr, TP_STYLE_DEFAULT, true},
    {"rx", "Listen pin (GPIO)", TP_INT, 9, 1, 48, nullptr, nullptr, nullptr, TP_STYLE_DEFAULT, true, nullptr,
     "wire=0"},
};

static const tp_host* s_h = nullptr;

static const char* check(const int* v) {
  if (!s_h->pin_usable(v[F_TX])) return "that send pin is in use or not available on this board.";
  if (v[F_WIRE] == 0 && !s_h->pin_usable(v[F_RX])) return "that listen pin is in use or not available on this board.";
  if (v[F_WIRE] == 0 && v[F_TX] == v[F_RX]) return "the send and listen pins must differ.";
  return nullptr;
}

// ---- state (under s_mu)
static void* s_mu = nullptr;
static ClLogic s_logic;
static ClDecoder s_dec;
struct Release {
  uint32_t gen;
  int64_t at;
};
static std::vector<Release> s_releases;
static std::deque<std::pair<int, uint32_t>> s_events;  // (event, gen) from the host worker
static std::deque<uint8_t> s_txq;                      // words queued, in order (for "sent" reports)
static volatile bool s_run = false, s_worker_done = true, s_listen = false;
static int s_pulse = -1, s_edges = -1, s_done_seen = 0;
static int s_tx = -1, s_rx = -1;
static bool s_one_pin = false;

struct Lock {
  Lock() { s_h->mutex_lock(s_mu); }
  ~Lock() { s_h->mutex_unlock(s_mu); }
};

static void say(const char* fmt, int a) {
  char b[64];
  snprintf(b, sizeof b, fmt, a);
  s_h->print(b);
}

static void queue_words(const std::vector<uint8_t>& w) {  // under s_mu
  for (uint8_t x : w) {
    std::vector<uint32_t> d = cl_encode(x);
    if (s_h->pulse_send(s_pulse, d.data(), int(d.size()))) s_txq.push_back(x);
  }
}

static void apply(const ClActions& a) {  // under s_mu
  queue_words(a.send);
  if (a.release_at >= 0) s_releases.push_back({a.release_gen, a.release_at});
  if (a.pause_spotify) s_h->pause_spotify();
}

static ClConfig read_config() {
  ClConfig c;
  c.input = s_h->get(kId, "in");
  c.pwr = s_h->get(kId, "pwr");
  c.sel = s_h->get(kId, "sel");
  c.pause = s_h->get(kId, "away");
  c.warm_s = s_h->get(kId, "warm");
  c.idle_min = s_h->get(kId, "idle");
  return c;
}

// ---- worker: words heard, events, the logic's timers, releases
static void worker(void*) {
  int64_t rises[64];
  while (s_run) {
    s_h->sleep_ms(20);
    int64_t now = s_h->now_ms();
    std::vector<ClWord> heard;
    std::vector<uint8_t> sent;
    std::vector<uint32_t> to_release;
    {
      Lock l;
      int n;
      while ((n = s_h->edges_read(s_edges, rises, 64)) > 0)
        for (int i = 0; i < n; i++) s_dec.rise(rises[i]);
      heard = s_dec.poll_timed(s_h->now_us());
      for (int d = s_h->pulse_done(s_pulse); s_done_seen < d && !s_txq.empty(); s_done_seen++) {
        sent.push_back(s_txq.front());
        s_txq.pop_front();
      }
      while (!s_events.empty()) {
        int ev = s_events.front().first;
        uint32_t gen = s_events.front().second;
        s_events.pop_front();
        if (ev == TP_PLAY_STARTING) apply(s_logic.on_start(now, gen));
        else if (ev == TP_VOICE_STARTING && s_h->get(kId, "vox")) apply(s_logic.on_voice(now, gen));
        else if (ev == TP_VOICE_STARTING) s_releases.push_back({gen, now});
        else if (ev == TP_PLAYING) apply(s_logic.on_play(now));
        else if (ev == TP_FOLLOW_STARTED) apply(s_logic.on_start(now, 0));  // a follower has no hold
        else if (ev == TP_PAUSED || ev == TP_STOPPED || ev == TP_FOLLOW_STOPPED) apply(s_logic.on_idle(now));
      }
      // judged by arrival time: this task can run late while TLS handshakes busy core 0
      for (const ClWord& w : heard) apply(s_logic.on_word(w.at_us / 1000, w.w, s_h->playing_here()));
      apply(s_logic.tick(now));
      for (size_t i = 0; i < s_releases.size();)
        if (s_releases[i].at <= now) {
          to_release.push_back(s_releases[i].gen);
          s_releases.erase(s_releases.begin() + i);
        } else {
          i++;
        }
    }
    for (uint32_t g : to_release)
      if (g) s_h->hold_release(g);
    if (s_listen) {
      for (uint8_t w : sent) say("compulink: sent 0x%02X", w);
      for (const ClWord& w : heard) say("compulink: heard 0x%02X", w.w);
    }
  }
  s_worker_done = true;
}

// ---- plugin callbacks
static bool start(const tp_host* h) {
  s_h = h;
  int v[F_N];
  for (int i = 0; i < F_N; i++) v[i] = h->get(kId, kFields[i].key);
  if (check(v)) {
    h->log("compulink: bad pins, not started");
    return false;
  }
  if (!s_mu) s_mu = h->mutex_new();
  s_one_pin = v[F_WIRE] == 1;
  s_tx = v[F_TX];
  s_rx = s_one_pin ? s_tx : v[F_RX];
  {
    Lock l;
    s_logic = ClLogic(read_config());
    s_dec.clear();
    s_releases.clear();
    s_events.clear();
    s_txq.clear();
  }
  s_pulse = h->pulse_open(s_tx, s_one_pin, 40000);  // >= 40 ms between words
  if (s_pulse < 0) return false;
  s_done_seen = 0;
  s_edges = h->edges_open(s_rx, s_pulse);  // our own pulses aren't heard
  if (s_edges < 0) {
    h->pulse_close(s_pulse);
    s_pulse = -1;
    return false;
  }
  s_run = true;
  s_worker_done = false;
  h->spawn("compulink", 4096, 6, worker, nullptr);  // above the network tasks (5), like /remote; it only waits
  char m[80];
  snprintf(m, sizeof m, "compulink: %s, send GPIO %d, listen GPIO %d", s_one_pin ? "one pin" : "two pins", s_tx, s_rx);
  h->log(m);
  return true;
}

static void stop() {
  s_run = false;
  for (int i = 0; i < 50 && !s_worker_done; i++) s_h->sleep_ms(10);
  s_h->edges_close(s_edges);
  s_h->pulse_close(s_pulse);
  s_edges = s_pulse = -1;
  std::vector<uint32_t> held;
  {
    Lock l;
    for (auto& r : s_releases) held.push_back(r.gen);
    s_releases.clear();
    s_txq.clear();
  }
  for (uint32_t g : held)
    if (g) s_h->hold_release(g);
  s_tx = s_rx = -1;
  s_listen = false;
}

static void on_event(int ev, uint32_t gen) {
  Lock l;
  s_events.push_back({ev, gen});
}

static void on_settings_changed() {
  Lock l;
  s_logic.configure(read_config());
}

static bool parse_hex(const std::string& s, uint8_t& out) {
  char* end = nullptr;
  long v = strtol(s.c_str(), &end, 16);
  if (s.empty() || s.size() > 2 || *end || v < 0 || v > 0xFF) return false;
  out = uint8_t(v);
  return true;
}

static void send_external(const std::vector<uint8_t>& w) {
  Lock l;
  int64_t now = s_h->now_ms();
  for (uint8_t x : w) s_logic.on_external(now, x);
  queue_words(w);
}

// "send <hex...>", "listen on|off", "status"
static void console(const char* args) {
  std::string a(args);
  size_t sp = a.find(' ');
  std::string cmd = a.substr(0, sp), rest = sp == std::string::npos ? "" : a.substr(sp + 1);
  if (cmd == "send") {
    std::vector<uint8_t> w;
    size_t p = 0;
    while (p < rest.size()) {
      size_t q = rest.find(' ', p);
      std::string t = rest.substr(p, q == std::string::npos ? std::string::npos : q - p);
      p = q == std::string::npos ? rest.size() : q + 1;
      if (t.empty()) continue;
      uint8_t x;
      if (!parse_hex(t, x) || w.size() >= 16) {
        s_h->print("ERR usage: plugin compulink send <hex> [<hex> ...]");
        return;
      }
      w.push_back(x);
    }
    if (w.empty()) s_h->print("ERR usage: plugin compulink send <hex> [<hex> ...]");
    else send_external(w);
  } else if (cmd == "listen") {
    s_listen = rest == "on";
    s_h->print(s_listen ? "OK compulink listen on" : "OK compulink listen off");
  } else if (cmd == "status") {
    static const char* const kAmp[] = {"unknown", "off", "on"};
    char b[160];
    {
      Lock l;
      snprintf(b, sizeof b, "compulink: amp %s, %s, send GPIO %d, listen GPIO %d (%s)", kAmp[s_logic.amp()],
               s_logic.ours() ? "switched on by Tónica" : "not switched on by Tónica", s_tx, s_rx,
               s_one_pin ? "one pin" : "two pins");
    }
    s_h->print(b);
  } else {
    s_h->print("ERR usage: plugin compulink send <hex...> | listen on|off | status");
  }
}

// /remote/compulink?cmd=power_on|power_off|input|volume_up|volume_down|mute[&input=phono|cd|tape1]
//                   ?send=<hex>[,<hex>...]   (at most 8)
static std::string query_value(const char* q, const char* key) {
  size_t n = strlen(key);
  for (const char* p = q; p && *p;) {
    if (strncmp(p, key, n) == 0 && p[n] == '=') {
      const char* e = strchr(p + n + 1, '&');
      return std::string(p + n + 1, e ? size_t(e - (p + n + 1)) : strlen(p + n + 1));
    }
    p = strchr(p, '&');
    if (p) p++;
  }
  return "";
}

static int remote(const char* query, char* reply, int len) {
  std::string cmd = query_value(query, "cmd"), send = query_value(query, "send");
  std::vector<uint8_t> w;
  auto bad = [&](const char* m) {
    snprintf(reply, len, "{\"ok\":false,\"error\":\"%s\"}", m);
    return 400;
  };
  if (!send.empty()) {
    size_t p = 0;
    while (p <= send.size()) {
      size_t q = send.find(',', p);
      std::string t = send.substr(p, q == std::string::npos ? std::string::npos : q - p);
      uint8_t x;
      if (!parse_hex(t, x)) return bad("send: hex words separated by commas");
      w.push_back(x);
      if (w.size() > 8) return bad("send: at most 8 words");
      if (q == std::string::npos) break;
      p = q + 1;
    }
  } else if (cmd == "power_on") {
    w = {0xB0};
  } else if (cmd == "power_off") {
    w = {0xB1};
  } else if (cmd == "volume_up") {
    w = {0xA6};
  } else if (cmd == "volume_down") {
    w = {0xA7};
  } else if (cmd == "mute") {
    w = {0xA8};
  } else if (cmd == "input") {
    std::string in = query_value(query, "input");
    int i = in.empty() ? s_h->get(kId, "in") : in == "phono" ? 0 : in == "cd" ? 1 : in == "tape1" ? 2 : -1;
    static const uint8_t kSel[] = {0xA1, 0xA3, 0xA4};
    if (i < 0 || i > 2) return bad(in.empty() ? "input: Tape 2 can't be selected" : "input: phono, cd or tape1");
    w = {kSel[i]};
  } else {
    return bad("cmd: power_on, power_off, input, volume_up, volume_down or mute; or send=<hex>");
  }
  send_external(w);
  int n = snprintf(reply, len, "{\"ok\":true,\"queued\":[");
  for (size_t i = 0; i < w.size() && n < len; i++) n += snprintf(reply + n, len - n, "%s\"%02X\"", i ? "," : "", w[i]);
  if (n < len) snprintf(reply + n, len - n, "]}");
  return 200;
}

static const tp_plugin kPlugin = {
    .api = TP_API,
    .id = kId,
    .name = "JVC Compu Link",
    .version = "1",
    .fields = kFields,
    .n_fields = F_N,
    .wants_start_hold = true,
    .start = start,
    .stop = stop,
    .on_event = on_event,
    .on_settings_changed = on_settings_changed,
    .console = console,
    .remote = remote,
    .check = check,
};

TP_ENTRY(compulink) {
  if (argc < 2) return -1;
  s_h = (const tp_host*)argv[0];
  *(const tp_plugin**)argv[1] = &kPlugin;
  return 0;
}
