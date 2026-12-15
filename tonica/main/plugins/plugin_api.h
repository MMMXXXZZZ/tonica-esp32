// Tónica plugin interface. C-shaped on purpose (plain structs and function pointers, no C++ types),
// so the same plugin code can later be built as a loadable file (docs/plugins-compulink-spec.md, 9).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Playback events (on_event). TP_PLAY_STARTING and TP_VOICE_STARTING carry the output-hold
// generation; the plugin host has already added this plugin as a holder when wants_start_hold.
enum {
  TP_PLAY_STARTING,   // output goes from silent to playing (load that plays, resume, transfer here)
  TP_PLAYING,
  TP_PAUSED,
  TP_STOPPED,         // stop, inactive, transfer away, session lost
  TP_FOLLOW_STARTED,  // Sinfónica: following a playing leader
  TP_FOLLOW_STOPPED,
  TP_VOICE_STARTING,  // a spoken notification is about to play with no music flowing
};

// The interface version. A plugin states the version it was built for; the firmware loads it only if
// the major parts match and its own minor is at least the plugin's (new host fields are appended).
#define TP_API_MAJOR 1
#define TP_API_MINOR 1
#define TP_API ((TP_API_MAJOR << 16) | TP_API_MINOR)

// 1.1: TP_STRING and TP_SECRET (a key: never sent back to the page). For both, `max` is the longest
// length and `options`, if set, points to one string: the default. Conditions may name several
// values: "prov=1|2".
enum { TP_BOOL, TP_INT, TP_ENUM, TP_STRING, TP_SECRET };
enum { TP_STYLE_DEFAULT, TP_STYLE_TABS };

// One setting. Keys: at most 4 characters (NVS key "<id>.<key>" <= 15). Conditions name another
// field: "key=value". An enum has options[min..max]; option_help / option_warning (same length,
// entries may be null) are shown under it when that option is chosen.
typedef struct tp_field {
  const char* key;
  const char* label;
  int type;
  int def, min, max;
  const char* const* options;
  const char* const* option_help;
  const char* const* option_warning;
  int style;
  bool restart;            // takes effect after a restart
  const char* help;
  const char* show_if;     // hidden unless true
  const char* disable_if;  // greyed out (value kept, ignored) while true
  const char* disabled_note;
} tp_field;

// What the firmware offers a plugin.
typedef struct tp_host {
  uint32_t api;  // TP_API of the firmware
  void (*log)(const char* msg);
  int64_t (*now_ms)(void);
  // A plugin's setting (its default if unset). Any plugin can read any plugin's settings, secrets
  // included: plugins are native code with full access to the speaker, so this is no extra exposure.
  int (*get)(const char* id, const char* key);
  void (*spawn)(const char* name, int stack, int prio, void (*fn)(void*), void* arg);  // core 0
  void (*pause_spotify)(void);
  bool (*playing_here)(void);
  void (*hold_add)(uint32_t gen);
  void (*hold_release)(uint32_t gen);
  // Hardware and timing live in the firmware (a loadable plugin runs from PSRAM: never an interrupt
  // or a timer callback). Pulse trains: alternating high/low durations in us, high first.
  // Timing limits: trains run on the esp_timer task and the edge interrupt is masked while flash is
  // written (settings saves, phrase renders, OTA, plugin installs). A train can then stretch or an edge
  // be missed: expect a late or garbled frame now and then, never rely on a single one.
  void (*print)(const char* line);  // a console line
  int64_t (*now_us)(void);
  void (*sleep_ms)(uint32_t ms);
  void* (*mutex_new)(void);
  void (*mutex_lock)(void* m);
  void (*mutex_unlock)(void* m);
  void (*mutex_free)(void* m);
  bool (*pin_usable)(int pin);  // not used by the board, audio or flash
  int (*pulse_open)(int pin, bool release_between, uint32_t gap_us);
  bool (*pulse_send)(int h, const uint32_t* dur_us, int n);
  int (*pulse_done)(int h);  // trains finished since open
  bool (*pulse_busy)(int h);
  void (*pulse_close)(int h);
  int (*edges_open)(int pin, int ignore_pulse);  // rising-edge timestamps (us)
  int (*edges_read)(int h, int64_t* out, int max);
  void (*edges_close)(int h);
  // ---- 1.1
  int (*get_str)(const char* id, const char* key, char* out, int len);  // a string setting; its length
  void* (*alloc)(size_t n);  // PSRAM, for big buffers (audio); free with ->free
  void (*free)(void* p);
  // An HTTPS request (certificate bundle; http too). headers: name, value, name, value...
  // Returns the HTTP status (0: no connection); *resp is allocated by the host (->free it).
  int (*http)(const char* method, const char* url, const char* const* headers, int n_headers, const void* body,
              size_t body_len, int timeout_ms, uint8_t** resp, size_t* resp_len);
  int (*b64_decode)(const char* in, size_t in_len, uint8_t* out, size_t out_max);  // bytes, or -1
  // The longest string value of `key` anywhere in a JSON text (e.g. base64 audio): its range.
  bool (*json_longest)(const char* json, size_t len, const char* key, size_t* at, size_t* n);
} tp_host;

typedef struct tp_plugin {
  uint32_t api;    // TP_API it was built against
  const char* id;  // ASCII, at most 9 characters (console "plugin <id>", /remote/<id>, NVS keys)
  const char* name;
  const char* version;
  const tp_field* fields;
  int n_fields;
  bool wants_start_hold;
  bool (*start)(const tp_host* host);  // enable (or boot while enabled); false = failed, stays off
  void (*stop)(void);                  // disable: free everything, release pins and holds
  void (*on_event)(int ev, uint32_t gen);
  void (*on_settings_changed)(void);
  void (*console)(const char* args);   // "plugin <id> <args>" on the serial console
  // LAN remote (/remote/<id>?query): fill reply (JSON), return the HTTP status. Optional.
  int (*remote)(const char* query, char* reply, int reply_len);
  // Cross-field checks after the per-field ones: values in field order; null or a message. Optional.
  const char* (*check)(const int* values);
  // ---- 1.1: a voice for spoken notifications (optional; read only from plugins built for >= 1.1)
  // text -> 16-bit mono PCM in *pcm (->alloc'd, the host frees it). Returns 200, or an HTTP-like status
  // (0 = no connection) with a short reason in err.
  int (*speak)(const char* text, int16_t** pcm, size_t* samples, uint32_t* rate, char* err, int err_len);
  uint32_t (*voice_hash)(void);  // changes with the voice: stored phrases are spoken again
} tp_plugin;

// The plugin's entry: argv[0] = the host table, argv[1] = where to store the plugin's descriptor.
// Built as a loadable file it is main(); built into the firmware (TP_BUILTIN) it is tp_entry_<id>().
#ifdef TP_BUILTIN
#define TP_ENTRY(id) int tp_entry_##id(int argc, char* argv[])
#elif defined(__cplusplus)
#define TP_ENTRY(id) extern "C" int main(int argc, char* argv[])
#else
#define TP_ENTRY(id) int main(int argc, char* argv[])
#endif

#ifdef __cplusplus
}
#endif
