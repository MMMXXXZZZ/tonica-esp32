// Offline unit tests (split from host/unit_tests.cpp, 2026-12-15). Runner: tests/main.cpp.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "listenica/ap_session.h"
#include "listenica/crypto.h"
#include "listenica/output_hold.h"
#include "cl_decode.h"
#include "cl_logic.h"
#include "plugin_events.h"
#include "setup_auth.h"
#include "plugin_settings.h"
#include "listenica/pb.h"
#include "listenica/ring.h"
#include "listenica/shannon.h"
#include "listenica/spclient.h"
#include "listenica/zeroconf.h"
#include "test.h"

using namespace listenica;

// LAN setup page: button-hold unlock window, sessions, cookie parsing
TEST(lan_setup_page) {
  uint8_t rnd[16];
  for (int i = 0; i < 16; i++) rnd[i] = uint8_t(i * 7 + 1);
  const int64_t day = 86400;
  const int64_t T = 1767225600;  // 2026-01-01: a clock SNTP has set
  {  // sessions: issue, check, expiry, at most 4 kept (oldest dropped), clear, persist
    SetupSessions s;
    std::string a = s.issue(T + 1000, rnd);
    CHECK(a.size() == 32 && s.valid(a, T + 1000) && s.valid(a, T + 1000 + 30 * day - 1));
    CHECK(!s.valid(a, T + 1000 + 30 * day));
    CHECK(!s.valid("", T + 1000) && !s.valid("nope", T + 1000));
    std::vector<std::string> t;
    for (int k = 0; k < 4; k++) {
      rnd[0] = uint8_t(100 + k);
      t.push_back(s.issue(T + 2000 + k, rnd));
    }
    CHECK(!s.valid(a, T + 3000));  // fifth issued: the oldest went
    CHECK(s.valid(t[0], T + 3000) && s.valid(t[3], T + 3000));
    SetupSessions r;
    CHECK(r.load(s.save()) && r.valid(t[2], T + 3000) && !r.valid(a, T + 3000));
    CHECK(!r.load("garbage;") || !r.valid(t[2], T + 3000));
    s.clear();
    CHECK(!s.valid(t[3], T + 3000));
  }
  {  // "lock now": a browser drops its own session; the others stay
    SetupSessions s;
    rnd[0] = 1;
    std::string a = s.issue(T, rnd);
    rnd[0] = 2;
    std::string b = s.issue(T, rnd);
    CHECK(s.revoke(a) && !s.valid(a, T + 1) && s.valid(b, T + 1));
    CHECK(!s.revoke(a) && !s.revoke("") && !s.revoke("nope"));
  }
  {  // issued before SNTP set the clock: valid now, and its 30 days start once the clock is real
    SetupSessions s;
    rnd[0] = 3;
    std::string a = s.issue(5000, rnd);  // a 1970 clock
    CHECK(s.valid(a, 5000) && s.valid(a, T));  // not expired by the clock jumping to 2026
    CHECK(!s.settle(6000));                    // still no real clock: nothing to do
    CHECK(s.settle(T) && !s.settle(T + 5));    // the clock arrived: settled once
    CHECK(s.valid(a, T + 30 * day - 1) && !s.valid(a, T + 30 * day));
    SetupSessions r;
    rnd[0] = 4;
    std::string b = r.issue(5000, rnd);
    SetupSessions q;
    CHECK(q.load(r.save()) && q.valid(b, T));  // the waiting state survives a restart
  }
  // unlock windows are addressed by a random 128-bit token known only to the browser that asked
  uint8_t ra[16], rb[16], rc[16];
  for (int i = 0; i < 16; i++) ra[i] = uint8_t(i + 1), rb[i] = uint8_t(i + 50), rc[i] = uint8_t(i + 100);
  {  // unlock: one window, confirmed by the button, claimed once with its token
    UnlockWindow w;
    std::string t = w.request(0, ra);
    CHECK(t.size() == 32 && w.open(10) && w.status(t, 10) == UnlockWindow::kPending);
    CHECK(w.confirm(3500));
    CHECK(w.status(t, 3600) == UnlockWindow::kConfirmed && !w.open(3600));
    CHECK(w.claim(t, 3600));
    CHECK(!w.claim(t, 3700));  // only once
  }
  {  // unlock_token_required: another token (a guessed one) can't see or claim the window
    UnlockWindow w;
    std::string t = w.request(0, ra);
    w.confirm(3500);
    std::string other(32, '0');
    CHECK(w.status(other, 3600) == UnlockWindow::kUnknown && !w.claim(other, 3600) && !w.claim("", 3600));
    CHECK(w.claim(t, 3600));
  }
  {  // unlock: expires after 60 s
    UnlockWindow w;
    std::string t = w.request(0, ra);
    CHECK(w.open(59999) && !w.open(60000));
    CHECK(w.status(t, 60000) == UnlockWindow::kExpired && !w.confirm(60001) && !w.claim(t, 60001));
  }
  {  // unlock_confirmed_expires: confirmed but not claimed within 30 s, it lapses
    UnlockWindow w;
    std::string t = w.request(0, ra);
    w.confirm(4000);
    CHECK(w.status(t, 33999) == UnlockWindow::kConfirmed);
    CHECK(w.status(t, 34000) == UnlockWindow::kExpired && !w.claim(t, 34000));
  }
  {  // unlock: a second request while one is open cancels both
    UnlockWindow w;
    std::string a = w.request(0, ra);
    std::string b = w.request(1000, rb);
    CHECK(b.empty() && w.status(a, 1000) == UnlockWindow::kCancelled && !w.open(1000));
    CHECK(!w.confirm(1500) && !w.claim(a, 1500));
    std::string c = w.request(5000, rc);  // a fresh one afterwards works
    CHECK(c.size() == 32 && c != a && w.confirm(6000) && w.claim(c, 6000));
  }
  {  // unlock: nothing open, a hold confirms nothing; unknown tokens
    UnlockWindow w;
    CHECK(!w.confirm(10) && w.status("42", 10) == UnlockWindow::kUnknown && !w.claim("42", 10));
  }
  {  // cookie header parsing
    CHECK(cookie_value("tonica_s=abc123", "tonica_s") == "abc123");
    CHECK(cookie_value("x=1; tonica_s=deadbeef; y=2", "tonica_s") == "deadbeef");
    CHECK(cookie_value("xtonica_s=no; tonica_s=yes", "tonica_s") == "yes");
    CHECK(cookie_value("x=1", "tonica_s").empty() && cookie_value("", "tonica_s").empty());
  }
}
