#include "plugin_events.h"

static bool sounding(const TpSnap& s) { return s.active && s.playing && !s.paused; }
static bool follow_playing(const TpSnap& s) { return s.following && s.leader_playing; }

std::vector<int> tp_classify(const TpSnap& prev, const TpSnap& next) {
  std::vector<int> ev;
  if (prev.active && !next.active) {
    ev.push_back(TP_STOPPED);
  } else if (!sounding(prev) && sounding(next)) {
    ev.push_back(TP_PLAYING);
  } else if (sounding(prev) && next.active && !sounding(next)) {
    ev.push_back(TP_PAUSED);
  }
  if (!follow_playing(prev) && follow_playing(next)) ev.push_back(TP_FOLLOW_STARTED);
  else if (follow_playing(prev) && !follow_playing(next)) ev.push_back(TP_FOLLOW_STOPPED);
  return ev;
}
