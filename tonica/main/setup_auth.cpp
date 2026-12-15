#include "setup_auth.h"

#include <cstdio>
#include <cstdlib>

std::string SetupSessions::issue(int64_t now_s, const uint8_t rnd[16]) {
  char hex[33];
  for (int i = 0; i < 16; i++) snprintf(hex + i * 2, 3, "%02x", rnd[i]);
  if (s_.size() >= kMax) s_.erase(s_.begin());  // oldest first
  s_.push_back({hex, now_s < kClockFloorS ? 0 : now_s + kLifeS});
  return hex;
}

bool SetupSessions::valid(const std::string& token, int64_t now_s) const {
  if (token.size() != 32) return false;
  for (const S& s : s_)
    if (s.token == token) return s.expires == 0 || now_s < s.expires;
  return false;
}

bool SetupSessions::revoke(const std::string& token) {
  if (token.size() != 32) return false;
  for (size_t i = 0; i < s_.size(); i++)
    if (s_[i].token == token) {
      s_.erase(s_.begin() + i);
      return true;
    }
  return false;
}

bool SetupSessions::settle(int64_t now_s) {
  if (now_s < kClockFloorS) return false;
  bool changed = false;
  for (S& s : s_)
    if (s.expires == 0) s.expires = now_s + kLifeS, changed = true;
  return changed;
}

std::string SetupSessions::save() const {
  std::string o;
  for (const S& s : s_) o += s.token + ":" + std::to_string(s.expires) + ";";
  return o;
}

bool SetupSessions::load(const std::string& packed) {
  std::vector<S> out;
  size_t p = 0;
  while (p < packed.size()) {
    size_t c = packed.find(':', p), e = packed.find(';', p);
    if (c == std::string::npos || e == std::string::npos || c > e || c - p != 32) {
      s_.clear();
      return false;
    }
    out.push_back({packed.substr(p, 32), strtoll(packed.c_str() + c + 1, nullptr, 10)});
    p = e + 1;
  }
  if (out.size() > kMax) out.erase(out.begin(), out.end() - kMax);
  s_ = out;
  return true;
}

static std::string hex16(const uint8_t b[16]) {
  char h[33];
  for (int i = 0; i < 16; i++) snprintf(h + i * 2, 3, "%02x", b[i]);
  return h;
}

std::string UnlockWindow::request(int64_t now_ms, const uint8_t rnd[16]) {
  if (open(now_ms)) {  // someone else asked too: nobody gets this one
    st_ = kCancelled;
    return "";
  }
  token_ = hex16(rnd);
  st_ = kPending;
  opened_ = now_ms;
  claimed_ = false;
  return token_;
}

bool UnlockWindow::open(int64_t now_ms) const { return st_ == kPending && now_ms < opened_ + kOpenMs; }

bool UnlockWindow::confirm(int64_t now_ms) {
  if (!open(now_ms)) return false;
  st_ = kConfirmed;
  confirmed_ = now_ms;
  return true;
}

UnlockWindow::Status UnlockWindow::status(const std::string& token, int64_t now_ms) const {
  if (token.size() != 32 || token != token_) return kUnknown;
  if (st_ == kPending && !open(now_ms)) return kExpired;
  if (st_ == kConfirmed && now_ms >= confirmed_ + kClaimMs) return kExpired;
  return st_;
}

bool UnlockWindow::claim(const std::string& token, int64_t now_ms) {
  if (status(token, now_ms) != kConfirmed || claimed_) return false;
  claimed_ = true;
  return true;
}

std::string cookie_value(const std::string& header, const std::string& name) {
  size_t p = 0;
  while (p < header.size()) {
    while (p < header.size() && (header[p] == ' ' || header[p] == ';')) p++;
    size_t e = header.find(';', p);
    std::string part = header.substr(p, e == std::string::npos ? std::string::npos : e - p);
    if (part.size() > name.size() && part.compare(0, name.size(), name) == 0 && part[name.size()] == '=')
      return part.substr(name.size() + 1);
    if (e == std::string::npos) break;
    p = e + 1;
  }
  return "";
}
