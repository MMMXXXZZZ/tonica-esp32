// Access to the setup page from the home network: a browser asks for an unlock window, someone at
// the speaker holds its button until the light goes off, and that browser gets a session cookie.
// No ESP-IDF includes: unit-tested on the PC (host/unit_tests.cpp). The glue is in wifi_setup.cpp.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

// Browser sessions: random 128-bit tokens (hex), 30 days, at most 4 (the oldest goes first).
// One issued before SNTP has set the clock waits (expiry 0) and gets its 30 days from settle().
class SetupSessions {
 public:
  static constexpr int64_t kLifeS = 30 * 86400;
  static constexpr int64_t kClockFloorS = 1735689600;  // 2025-01-01: earlier means the clock isn't set
  static constexpr size_t kMax = 4;
  std::string issue(int64_t now_s, const uint8_t rnd[16]);
  bool valid(const std::string& token, int64_t now_s) const;
  bool revoke(const std::string& token);  // "lock now"; false if it wasn't there
  bool settle(int64_t now_s);             // start waiting sessions' 30 days; true if any changed (save)
  void clear() { s_.clear(); }
  std::string save() const;              // "token:expiry;..." for NVS
  bool load(const std::string& packed);  // false (and empty) if malformed

 private:
  struct S {
    std::string token;
    int64_t expires;
  };
  std::vector<S> s_;
};

// One unlock window at a time: open for 60 s; a second request while one is open cancels both, so
// nobody else on the network can slip a request in front of the owner's button press. A window is
// addressed by a random 128-bit token that only the browser that asked receives: nobody can watch or
// claim someone else's. A confirmed window must be claimed within 30 s.
class UnlockWindow {
 public:
  enum Status { kUnknown, kPending, kConfirmed, kCancelled, kExpired };
  static constexpr int64_t kOpenMs = 60000, kClaimMs = 30000;
  std::string request(int64_t now_ms, const uint8_t rnd[16]);  // its token; "" = refused (both cancelled)
  bool open(int64_t now_ms) const;  // waiting for the button
  bool confirm(int64_t now_ms);     // the button hold completed; false if nothing was open
  Status status(const std::string& token, int64_t now_ms) const;
  bool claim(const std::string& token, int64_t now_ms);  // confirmed, in time, not yet claimed (once)

 private:
  std::string token_;
  Status st_ = kUnknown;
  int64_t opened_ = 0, confirmed_ = 0;
  bool claimed_ = false;
};

// The value of a cookie in a Cookie header ("" if absent).
std::string cookie_value(const std::string& header, const std::string& name);
