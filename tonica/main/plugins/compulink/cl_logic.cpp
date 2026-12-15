#include "cl_logic.h"

#include <algorithm>

// Per input (Phono, CD, Tape 1, Tape 2): select word, the PLAY word the amp sends when it switches
// to that input, and the STOP word it sends ~5 s after switching away from it (RX-777V, 2026-12-14).
static const uint8_t kSelect[4] = {0xA1, 0xA3, 0xA4, 0};
static const uint8_t kPlay[4] = {0x87, 0x41, 0x21, 0};
static const uint8_t kStop[4] = {0x86, 0x42, 0x2E, 0};

static bool band_word(uint8_t w) { return w == 0xC2 || w == 0xC3; }

uint8_t ClLogic::select_word() const { return c_.input >= 0 && c_.input < 4 ? kSelect[c_.input] : 0; }

ClActions ClLogic::release(int64_t at) {
  ClActions a;
  if (hold_gen_) {
    a.release_gen = hold_gen_;
    a.release_at = at;
    hold_gen_ = 0;
  }
  return a;
}

ClActions ClLogic::on_start(int64_t now, uint32_t gen) {
  playing_ = true;
  idle_at_ = -1;
  hold_gen_ = gen;
  if (c_.pwr) {  // the probe: a band word back within ~1 s means the amp was off
    probing_ = true;
    answered_ = false;
    probe_at_ = last_b0_ = now;
    ClActions a;
    a.send.push_back(0xB0);
    return a;
  }
  ClActions a = release(now);
  if (c_.sel && select_word()) {
    a.send.push_back(select_word());
    ignore_until_ = now + kIgnoreMs;
  }
  return a;
}

ClActions ClLogic::on_voice(int64_t now, uint32_t gen) {
  hold_gen_ = gen;
  if (playing_ || !c_.pwr) return release(now);  // music flows already, or no power control
  probing_ = true;
  answered_ = false;
  probe_at_ = last_b0_ = now;
  ClActions a;
  a.send.push_back(0xB0);
  return a;
}

ClActions ClLogic::on_play(int64_t) {
  playing_ = true;
  idle_at_ = -1;
  return {};
}

ClActions ClLogic::on_idle(int64_t now) {
  playing_ = false;
  if (ours_ && c_.idle_min > 0) idle_at_ = now + int64_t(c_.idle_min) * 60000;
  return release(now);  // a start paused while probing lets go of its hold
}

ClActions ClLogic::on_word(int64_t now, uint8_t w, bool playing_here) {
  ClActions a;
  if (band_word(w)) {
    amp_ = kOn;
    if (now - last_b0_ > kAnswerMs) {  // nobody here asked: switched on by hand (or another controller)
      ours_ = false;
      return a;
    }
    if (probing_ && !answered_) {  // the probe's answer: it was off, Tónica woke it
      answered_ = true;
      ours_ = true;
      if (!playing_ && c_.idle_min > 0) idle_at_ = now + int64_t(c_.idle_min) * 60000;
      return release(std::max(now, probe_at_ + int64_t(c_.warm_s) * 1000));
    }
    return a;
  }
  if (now < ignore_until_) return a;  // the amp's reaction to our own select word
  bool away = w == 0xA2;              // tuner selected
  for (int i = 0; i < 4; i++)
    if (kPlay[i] && w == kPlay[i] && i != c_.input) away = true;
  if (c_.input >= 0 && c_.input < 3 && w == kStop[c_.input]) away = true;
  if (!away) return a;
  ours_ = false;
  idle_at_ = -1;
  a.pause_spotify = c_.pause && c_.input != 3 && playing_here;
  return a;
}

ClActions ClLogic::on_external(int64_t now, uint8_t w) {
  if (w == 0xB1) {
    amp_ = kOff;
    ours_ = false;
    idle_at_ = -1;
  } else if (w == 0xB0) {
    last_b0_ = now;  // its answer is not an outside power-on, nor ours
  } else if ((w & 0xF0) == 0xA0 && w <= 0xA5) {
    ignore_until_ = now + kIgnoreMs;
    if (w != select_word()) {  // another source chosen from outside: someone else uses the amp now
      ours_ = false;
      idle_at_ = -1;
    }
  }
  return {};
}

ClActions ClLogic::tick(int64_t now) {
  ClActions a;
  if (probing_ && now >= probe_at_ + kProbeMs) {
    probing_ = false;
    if (!answered_) {
      amp_ = kOn;  // silence: it was already on
      a = release(now);
    }
    if (playing_ && c_.sel && select_word()) {
      a.send.push_back(select_word());
      ignore_until_ = now + kIgnoreMs;
    }
  }
  if (idle_at_ >= 0 && now >= idle_at_) {
    idle_at_ = -1;
    if (ours_ && !playing_) {
      a.send.push_back(0xB1);
      amp_ = kOff;
      ours_ = false;
    }
  }
  return a;
}
