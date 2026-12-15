#include "cl_decode.h"

void ClDecoder::rise(int64_t us) {
  if (rises_.size() < 256) rises_.push_back(us);  // a noisy line can't grow this without bound
}

std::vector<uint8_t> ClDecoder::poll(int64_t now_us) {
  std::vector<uint8_t> out;
  for (const ClWord& w : poll_timed(now_us)) out.push_back(w.w);
  return out;
}

std::vector<ClWord> ClDecoder::poll_timed(int64_t now_us) {
  std::vector<ClWord> words;
  if (rises_.empty() || now_us - rises_.back() < 40000) return words;
  std::vector<int64_t> word;  // gaps of the word being read
  int64_t carry = 0, last = 0;  // last: the latest rise of the word being read
  auto finish = [&] {
    if (word.size() == 8) {
      unsigned v = 0;
      for (int64_t g : word) v = (v << 1) | (g > 15000 ? 1u : 0u);
      words.push_back({uint8_t(v), last});
    }
    word.clear();
  };
  for (size_t i = 1; i < rises_.size(); i++) {
    int64_t g = rises_[i] - rises_[i - 1] + carry;
    carry = 0;
    if (g < 7000) {  // still too short: a stray pulse, keep adding
      carry = g;
      continue;
    }
    if (g > 25000) finish();
    else word.push_back(g);
    last = rises_[i];
  }
  finish();
  rises_.clear();
  return words;
}

std::vector<uint32_t> cl_encode(uint8_t w) {
  std::vector<uint32_t> d;
  for (int i = 7; i >= 0; i--) {
    d.push_back(5000);
    d.push_back(((w >> i) & 1) ? 15000 : 5000);
  }
  d.push_back(5000);
  return d;
}
