// What Tónica does with a JVC amplifier over Compu Link (docs/plugins-compulink-spec.md 6.4-6.5).
// Pure logic: the plugin feeds it events and the words it hears, and carries out the actions.
// No ESP-IDF includes: unit-tested on the PC (host/unit_tests.cpp).
#pragma once
#include <cstdint>
#include <vector>

struct ClConfig {
  int input = 1;  // 0 Phono, 1 CD, 2 Tape 1, 3 Tape 2 (monitor toggle: never selected, never reported)
  bool pwr = true;    // power on when music starts (and probe whether it was off)
  bool sel = true;    // select Tónica's input when music starts
  bool pause = true;  // pause Spotify when the amp switches to another source
  int warm_s = 3;
  int idle_min = 15;  // 0 = never power off
};

struct ClActions {
  std::vector<uint8_t> send;  // in order, >= 40 ms apart
  uint32_t release_gen = 0;   // release this output-hold generation...
  int64_t release_at = -1;    // ...at this time (ms); -1 = nothing to release
  bool pause_spotify = false;
};

class ClLogic {
 public:
  enum Amp { kUnknown, kOff, kOn };
  static constexpr int64_t kProbeMs = 1200, kIgnoreMs = 7000, kAnswerMs = 2000;

  explicit ClLogic(ClConfig c = ClConfig()) : c_(c) {}
  void configure(const ClConfig& c) { c_ = c; }

  ClActions on_start(int64_t now, uint32_t gen);  // silent -> playing (output held as gen)
  // A spoken notification with no music (output held as gen): wakes the amp like a start, but
  // selects no input and leaves playback state and the idle timer alone.
  ClActions on_voice(int64_t now, uint32_t gen);
  ClActions on_play(int64_t now);                 // playing (again)
  ClActions on_idle(int64_t now);                 // paused / stopped / inactive / transfer away
  ClActions on_word(int64_t now, uint8_t w, bool playing_here);
  ClActions on_external(int64_t now, uint8_t w);  // a word sent for someone else (/remote)
  ClActions tick(int64_t now);

  bool ours() const { return ours_; }
  int amp() const { return amp_; }

 private:
  ClActions release(int64_t at);
  uint8_t select_word() const;
  ClConfig c_;
  int amp_ = kUnknown;
  bool ours_ = false;     // Tónica's B0 woke the amp and nobody selected another source since
  bool playing_ = false;  // a start or play since the last idle
  bool probing_ = false, answered_ = false;
  int64_t probe_at_ = 0, last_b0_ = -100000, ignore_until_ = 0, idle_at_ = -1;
  uint32_t hold_gen_ = 0;
};
