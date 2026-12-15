// The plugin host: the built-in plugin table, their settings (NVS), a worker task that runs every
// plugin callback, playback events, the output hold, console and LAN-remote routing.
#pragma once
#include <functional>
#include <cstdint>
#include <string>
#include <vector>
#include "cJSON.h"
#include "plugin_events.h"

namespace listenica {
class Player;
}

struct PluginHostHooks {
  std::function<TpSnap()> snapshot;   // Connect + Sinfónica state, read on the plugin worker
  std::function<bool()> playing_here;
  std::function<void()> pause_spotify;
  std::function<void()> voice_changed;  // a voice plugin started, stopped or changed settings
};

// Settings from NVS (safe before Wi-Fi/Spotify: the hotspot page reads them).
void plugin_host_load();
// Starts the worker and enabled plugins; hooks the Player's start hold. Call once both exist.
void plugin_host_start(listenica::Player* player, PluginHostHooks hooks);
// Connect state changed (from its state listener): cheap, queues a check.
void plugin_host_state_changed();
// /setup/state: adds "plugins":[...] to root.
void plugin_host_state_json(cJSON* root);
// /setup/save "plugins":{<id>:{on, values}}: "" when valid (or absent), else a message. Writes nothing.
std::string plugin_host_validate(const cJSON* plugins);
// Validates, then saves (NVS) and applies: "" when saved (or absent), else a message.
std::string plugin_host_save(const cJSON* plugins);
// "plugin <id> <args>" / "plugin" (list).
void plugin_host_console(const char* args);
// Notify worker, before a voice plays with no music: lets plugins wake the amp; waits while held.
void plugin_host_voice_starting();
// /remote/<id>?query: HTTP status; reply filled with JSON.
int plugin_host_remote(const char* id, const char* query, char* reply, int reply_len);
// For registering /remote/<id> handlers.
int plugin_host_count();
const char* plugin_host_id(int i);

// Voices for spoken notifications: a running plugin that offers one (Spoken Notifications).
bool plugin_voice_available();
uint32_t plugin_voice_hash();  // stored phrases follow it
// text -> 16-bit mono PCM at `rate`. Returns 200, or an HTTP-like status with err set.
int plugin_voice_speak(const std::string& text, std::vector<int16_t>& pcm, uint32_t& rate, std::string& err);
