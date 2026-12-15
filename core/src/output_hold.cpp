#include "listenica/output_hold.h"

namespace listenica {

uint32_t OutputHold::arm(int64_t now_ms) {
  std::lock_guard<std::mutex> l(mu_);
  gen_++;
  holders_ = 0;
  armed_at_ = now_ms;
  armed_ = true;
  return gen_;
}

void OutputHold::add_holder(uint32_t gen) {
  std::lock_guard<std::mutex> l(mu_);
  if (gen == gen_ && armed_) holders_++;
}

void OutputHold::release(uint32_t gen) {
  std::lock_guard<std::mutex> l(mu_);
  if (gen != gen_ || holders_ == 0) return;
  if (--holders_ == 0) armed_ = false;
}

bool OutputHold::held(int64_t now_ms) const {
  if (!armed_ || !enabled_) return false;
  std::lock_guard<std::mutex> l(mu_);
  return armed_ && holders_ > 0 && now_ms < armed_at_ + kCapMs;
}

void OutputHold::clear() {
  std::lock_guard<std::mutex> l(mu_);
  holders_ = 0;
  armed_ = false;
}

}  // namespace listenica
