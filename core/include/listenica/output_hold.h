// A start gate for audio output: when playback goes from silent to playing, plugins can hold the
// output back (e.g. while an amplifier warms up). The audio stays in the PCM ring meanwhile, so
// nothing is lost. A hold always ends after kCapMs, so a plugin bug can't stall playback.
#pragma once
#include <atomic>
#include <cstdint>
#include <mutex>

namespace listenica {

class OutputHold {
 public:
  static constexpr int64_t kCapMs = 6000;

  void set_enabled(bool on) { enabled_ = on; }
  bool enabled() const { return enabled_; }

  // A new start: replaces any previous hold (its generation becomes stale). Returns the generation.
  uint32_t arm(int64_t now_ms);
  // Holders of a generation; stale generations are ignored.
  void add_holder(uint32_t gen);
  void release(uint32_t gen);
  // True while armed, enabled, someone holds, and the cap hasn't passed.
  bool held(int64_t now_ms) const;
  void clear();

 private:
  mutable std::mutex mu_;
  std::atomic<bool> enabled_{false};
  std::atomic<bool> armed_{false};  // fast path for the audio loop
  uint32_t gen_ = 0;
  int holders_ = 0;
  int64_t armed_at_ = 0;
};

}  // namespace listenica
