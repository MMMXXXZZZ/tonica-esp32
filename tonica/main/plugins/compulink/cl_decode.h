// JVC Compu Link words on the wire (jcj83429/jvc_compulink): 8 bits MSB first, each 5 ms high then
// 5 ms (0) or 15 ms (1) low, ended by a 5 ms high. Decoded from rising-edge times only.
// No ESP-IDF includes: unit-tested on the PC (host/unit_tests.cpp).
#pragma once
#include <cstdint>
#include <vector>

struct ClWord {
  uint8_t w;
  int64_t at_us;  // its end pulse's rising edge: when it arrived, however late it is polled
};

class ClDecoder {
 public:
  void rise(int64_t us);  // a rising edge (ISR timestamps, via a ring)
  // Words completed once 40 ms passed since the last rise. Gaps < 7 ms are stray pulses (seen
  // after the amp's power-on words) and count toward the next gap; > 25 ms ends a word
  // (back-to-back words are ~32-35 ms apart); bit = 1 when the gap is > 15 ms; 8 gaps = a word.
  std::vector<ClWord> poll_timed(int64_t now_us);
  std::vector<uint8_t> poll(int64_t now_us);  // words only
  void clear() { rises_.clear(); }

 private:
  std::vector<int64_t> rises_;
};

// Alternating high/low durations (us) for one word: 17 entries, high first and last.
std::vector<uint32_t> cl_encode(uint8_t w);
