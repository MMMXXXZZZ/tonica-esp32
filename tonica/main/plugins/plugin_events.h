// Playback events for plugins, from two consecutive Connect snapshots (plus Sinfónica following).
// No ESP-IDF includes: unit-tested on the PC (host/unit_tests.cpp).
#pragma once
#include <vector>
#include "plugin_api.h"

struct TpSnap {
  bool active = false;   // this device holds the Spotify session
  bool playing = false;  // Spotify's is_playing (true while paused too)
  bool paused = false;
  bool following = false;       // Sinfónica follower
  bool leader_playing = false;  // ...and the leader plays
};

// TP_PLAYING, TP_PAUSED, TP_STOPPED, TP_FOLLOW_STARTED, TP_FOLLOW_STOPPED, in that order of checks.
std::vector<int> tp_classify(const TpSnap& prev, const TpSnap& next);
