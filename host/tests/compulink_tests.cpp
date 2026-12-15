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

// Compu Link decoder: gap lists logged on the RX-777V (ms between rising edges), 2026-12-14
TEST(compu_link_decoder) {
  auto feed = [](const std::vector<double>& gaps_ms) {
    ClDecoder d;
    int64_t t = 1000000;
    d.rise(t);
    for (double g : gaps_ms) d.rise(t += int64_t(g * 1000));
    CHECK(d.poll(t + 39000).empty());  // still inside the word's quiet time
    return d.poll(t + 40000);
  };
  using W = std::vector<uint8_t>;
  CHECK(feed({10, 10, 19.9, 10, 10, 10, 10, 19.9}) == W{0x21});                                       // cl_clean
  CHECK(feed({19.9, 10, 19.9, 10, 10, 10, 19.8, 9.8, 35.2, 19.9, 19.9, 10, 10, 10, 10, 19.8, 19.7}) ==
        (W{0xA2, 0xC3}));                                                                              // cl_back_to_back
  CHECK(feed({19.9, 19.9, 5.0, 5.0, 19.9, 5.0, 5.0, 10, 10, 9.8}) == W{0xD0});                         // cl_stray_mid
  CHECK(feed({19.9, 19.9, 10, 10, 10, 10, 19.8, 9.8, 5}) == W{0xC2});                                   // cl_stray_tail
  CHECK(feed({12, 3}).empty());                                                                         // cl_garbage
  {  // cl_word_time: each word carries the time of its end pulse, not of the (possibly late) poll
    ClDecoder d;
    int64_t t = 5000000;
    std::vector<double> g = {19.9, 10, 19.9, 10, 10, 10, 19.8, 9.8, 35.2, 19.9, 19.9, 10, 10, 10, 10, 19.8, 19.7};
    std::vector<int64_t> rises = {t};
    for (double x : g) rises.push_back(rises.back() + int64_t(x * 1000));
    for (int64_t r : rises) d.rise(r);
    std::vector<ClWord> w = d.poll_timed(rises.back() + 1500000);  // polled 1.5 s late
    CHECK(w.size() == 2 && w[0].w == 0xA2 && w[1].w == 0xC3);
    CHECK(w.size() == 2 && w[0].at_us == rises[8] && w[1].at_us == rises.back());
  }
  for (int w = 0; w < 256; w++) {  // cl_encode_roundtrip
    std::vector<uint32_t> d = cl_encode(uint8_t(w));
    CHECK(d.size() == 17 && d.front() == 5000 && d.back() == 5000);
    ClDecoder dec;
    int64_t t = 0;
    for (size_t i = 0; i < d.size(); i += 2) {
      dec.rise(t);
      t += d[i] + (i + 1 < d.size() ? d[i + 1] : 0);
    }
    W got = dec.poll(t + 40000);
    CHECK(got.size() == 1 && got[0] == w);
  }
}

// Compu Link amp logic (spec 6.4-6.5): CD unless stated, warm-up 3 s, idle 15 min
TEST(compu_link_amp_logic) {
  using W = std::vector<uint8_t>;
  const int64_t kIdle = 15 * 60000;
  ClConfig cd;  // defaults: CD, pwr, sel, pause on
  auto mk = [&](ClConfig c = ClConfig()) { return ClLogic(c); };
  auto was_off = [&](ClLogic& l) {  // start at 0, amp answers the probe at 760 ms
    ClActions a = l.on_start(0, 1);
    CHECK(a.send == W{0xB0} && a.release_at < 0);  // cl_start_sends_probe
    a = l.on_word(760, 0xC3, true);
    CHECK(l.ours() && l.amp() == ClLogic::kOn);
    CHECK(a.release_gen == 1 && a.release_at == 3000);
    a = l.tick(1200);
    CHECK(a.send == W{0xA3});  // the input once the probe window ends
  };
  {  // cl_was_off
    ClLogic l = mk();
    was_off(l);
  }
  {  // cl_was_on
    ClLogic l = mk();
    l.on_start(0, 1);
    CHECK(l.tick(1199).send.empty());
    ClActions a = l.tick(1200);
    CHECK(a.release_gen == 1 && a.release_at == 1200 && a.send == W{0xA3});
    CHECK(!l.ours() && l.amp() == ClLogic::kOn);
  }
  {  // cl_no_answer_plays_and_never_owns
    ClLogic l = mk();
    l.on_start(0, 1);
    l.tick(1200);
    l.on_idle(2000);
    CHECK(l.tick(2000 + kIdle).send.empty());
  }
  {  // cl_idle_off
    ClLogic l = mk();
    was_off(l);
    l.on_idle(10000);
    CHECK(l.tick(10000 + kIdle - 1).send.empty());
    CHECK(l.tick(10000 + kIdle).send == W{0xB1});
    CHECK(!l.ours() && l.amp() == ClLogic::kOff);
  }
  {  // cl_play_cancels_idle
    ClLogic l = mk();
    was_off(l);
    l.on_idle(10000);
    l.on_play(20000);
    CHECK(l.tick(10000 + kIdle).send.empty());
  }
  {  // cl_switch_away_play_word (front panel: PLAY of the new source at once)
    ClLogic l = mk();
    was_off(l);
    ClActions a = l.on_word(9000, 0x21, true);
    CHECK(a.pause_spotify && !l.ours());
    l.on_idle(9500);
    CHECK(l.tick(9500 + kIdle).send.empty());
  }
  {  // cl_switch_away_stop_word (STOP of Tónica's input, ~5 s later)
    ClLogic l = mk();
    was_off(l);
    CHECK(l.on_word(9000, 0x42, true).pause_spotify && !l.ours());
  }
  {  // cl_switch_away_not_playing: nothing to pause, but no longer ours
    ClLogic l = mk();
    was_off(l);
    CHECK(!l.on_word(9000, 0x87, false).pause_spotify && !l.ours());
  }
  {  // cl_own_select_ignored: STOPs caused by Tónica's own A3 (ignore window 7 s from the send)
    ClLogic l = mk();
    was_off(l);  // A3 sent at 1200
    CHECK(!l.on_word(6600, 0x86, true).pause_spotify && !l.on_word(6900, 0x2E, true).pause_spotify);
    CHECK(!l.on_word(7000, 0x42, true).pause_spotify);  // even CD STOP inside the window
    CHECK(l.ours());
    CHECK(l.on_word(8300, 0x42, true).pause_spotify);  // after the window it counts
  }
  {  // the other sources' STOPs never mean "switched away from CD"
    ClLogic l = mk();
    was_off(l);
    CHECK(!l.on_word(20000, 0x86, true).pause_spotify && !l.on_word(20000, 0x2E, true).pause_spotify && l.ours());
  }
  {  // cl_hand_power_on: band word with no recent B0 from Tónica
    ClLogic l = mk();
    l.on_word(50000, 0xC2, false);
    CHECK(l.amp() == ClLogic::kOn && !l.ours());
  }
  {  // cl_tape2: no select word, no switch-away pause
    ClConfig c;
    c.input = 3;
    ClLogic l = mk(c);
    l.on_start(0, 1);
    l.on_word(760, 0xC3, true);
    CHECK(l.tick(1200).send.empty());
    CHECK(!l.on_word(9000, 0x21, true).pause_spotify);
  }
  {  // cl_pwr_off_setting: no probe, no hold, just the input
    ClConfig c;
    c.pwr = false;
    ClLogic l = mk(c);
    ClActions a = l.on_start(0, 1);
    CHECK(a.send == W{0xA3} && a.release_gen == 1 && a.release_at == 0);
  }
  {  // cl_sel_off_setting
    ClConfig c;
    c.sel = false;
    ClLogic l = mk(c);
    l.on_start(0, 1);
    CHECK(l.tick(1200).send.empty());
  }
  {  // cl_rapid_restart: play, pause, play inside the probe window
    ClLogic l = mk();
    CHECK(l.on_start(0, 1).send == W{0xB0});
    ClActions a = l.on_idle(300);
    CHECK(a.release_gen == 1 && a.release_at == 300);  // the paused start lets go of its hold
    a = l.on_start(500, 2);
    CHECK(a.send == W{0xB0});
    a = l.tick(1700);
    CHECK(a.release_gen == 2 && a.send == W{0xA3});
    l.on_idle(2000);
    CHECK(l.tick(2000 + kIdle).send.empty());  // never answered: not ours, no B1
  }
  {  // cl_external_power_off (/remote/compulink)
    ClLogic l = mk();
    was_off(l);
    l.on_external(9000, 0xB1);
    CHECK(!l.ours() && l.amp() == ClLogic::kOff);
    l.on_idle(9500);
    CHECK(l.tick(9500 + kIdle).send.empty());
  }
  {  // cl_external_select_no_pause: and another input chosen from outside means the amp isn't ours any more
    ClLogic l = mk();
    was_off(l);
    l.on_external(20000, 0xA4);
    CHECK(!l.on_word(25400, 0x42, true).pause_spotify);
    CHECK(!l.ours());
    l.on_idle(30000);
    CHECK(l.tick(30000 + kIdle).send.empty());  // nobody switches off the amp someone uses
  }
  {  // external select of Tónica's own input keeps ownership
    ClLogic l = mk();
    was_off(l);
    l.on_external(20000, 0xA3);
    CHECK(l.ours());
  }
  {  // cl_voice_wakes_then_idles: a notification wakes an off amp; it goes off after the idle time
    ClLogic l = mk();
    ClActions a = l.on_voice(0, 7);
    CHECK(a.send == W{0xB0});
    a = l.on_word(760, 0xC3, false);
    CHECK(l.ours() && a.release_gen == 7 && a.release_at == 3000);
    CHECK(l.tick(1200).send.empty());  // a voice doesn't select the input
    CHECK(l.tick(760 + kIdle).send == W{0xB1});
  }
  {  // cl_voice_keeps_idle_timer: a notification while paused doesn't cancel a running idle timer
    ClLogic l = mk();
    was_off(l);
    l.on_idle(10000);
    l.on_voice(20000, 8);
    l.tick(21200);
    CHECK(l.tick(10000 + kIdle).send == W{0xB1});
  }
  {  // cl_voice_while_playing: music already flows, nothing to probe
    ClLogic l = mk();
    was_off(l);
    ClActions a = l.on_voice(5000, 9);
    CHECK(a.send.empty() && a.release_gen == 9 && a.release_at == 5000);
  }
  {  // warm-up shorter than the answer: release when the answer comes
    ClConfig c;
    c.warm_s = 0;
    ClLogic l = mk(c);
    l.on_start(0, 1);
    ClActions a = l.on_word(760, 0xC3, true);
    CHECK(a.release_gen == 1 && a.release_at == 760);
  }
}
