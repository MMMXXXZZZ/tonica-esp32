// Sinfónica follower: what it accepts from a leader. Everything a leader sends is attacker-controlled
// (any LAN host can make a speaker follow it), so these bounds are the follower's own.
#include <cstdint>
#include "listenica/group.h"
#include "test.h"

using namespace listenica;

// Frame metadata: the leader's `skip`/`kept` must fit the decoded samples (red team 2026-12-15: a
// skip >= 2^31 passed the signed check and read far outside the decoder output)
TEST(group_frame_keep) {
  CHECK(group::frame_keep(0, 100, 1024) == 100);
  CHECK(group::frame_keep(10, 2000, 1024) == 1014);  // kept clipped to what follows the skip
  CHECK(group::frame_keep(0, 1024, 1024) == 1024);
  CHECK(group::frame_keep(1023, 5, 1024) == 1);
  CHECK(group::frame_keep(1024, 10, 1024) == 0);  // skips everything
  CHECK(group::frame_keep(0x80000000u, 1000, 1024) == 0);
  CHECK(group::frame_keep(0x90000000u, 1000, 1024) == 0);
  CHECK(group::frame_keep(0xFFFFFFFFu, 1, 1024) == 0);
  CHECK(group::frame_keep(0, 0, 1024) == 0);
  CHECK(group::frame_keep(0, 100, 0) == 0);
  CHECK(group::frame_keep(0, 100, -5) == 0);
}

// Voice clips: resampled to 44.1 kHz, so the rate decides the allocation (rate 1 asked for ~17 MB
// from 100 bytes of ADPCM and aborted the board)
TEST(group_voice_out_samples) {
  CHECK(group::voice_out_samples(24000, 24000) == 44100);
  CHECK(group::voice_out_samples(16000, 16000) == 44100);
  CHECK(group::voice_out_samples(48000, 48000) == 44100);
  CHECK(group::voice_out_samples(0, 24000) == 0);
  CHECK(group::voice_out_samples(200, 1) == 0);        // implausible rates are refused
  CHECK(group::voice_out_samples(200, 7999) == 0);
  CHECK(group::voice_out_samples(200, 200000) == 0);
  CHECK(group::voice_out_samples(24000 * 61, 24000) == 0);  // longer than a minute: refused
  CHECK(group::voice_out_samples(24000 * 60, 24000) == 44100 * 60);
}
