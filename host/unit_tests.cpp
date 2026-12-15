// Offline unit tests. Vectors were produced by tools/listenica (Python), whose
// Shannon implementation was verified against the live access point.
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

using namespace listenica;
static int fails = 0;
#define CHECK(c)                                              \
  do {                                                        \
    if (!(c)) {                                               \
      printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c);     \
      fails++;                                                \
    }                                                         \
  } while (0)

int main() {
  // Shannon
  {
    uint8_t key[32];
    for (int i = 0; i < 32; i++) key[i] = uint8_t(i);
    Shannon s(key, 32);
    s.nonce_u32(7);
    const char* pt = "hello shannon world!!";
    Bytes b(pt, pt + strlen(pt));
    s.encrypt(b.data(), b.size());
    uint8_t mac[4];
    s.finish(mac, 4);
    CHECK(hex(b) == "fcb9216397a89a17f6ab10390fd2cbe12d75c466b8");
    CHECK(hex(mac, 4) == "9db93d2e");
    // decrypt in two pieces (header + payload), as the AP reader does
    Shannon d(key, 32);
    d.nonce_u32(7);
    d.decrypt(b.data(), 3);
    d.decrypt(b.data() + 3, b.size() - 3);
    uint8_t mac2[4];
    d.finish(mac2, 4);
    CHECK(memcmp(b.data(), pt, b.size()) == 0);
    CHECK(memcmp(mac, mac2, 4) == 0);
  }
  // base62
  {
    Bytes g = base62_to_gid("4cOdK2wGLETKBW3PvgPWqT");
    CHECK(hex(g) == "8a37517ba69f47c3aeeee164eecee933");
    CHECK(gid_to_base62(g) == "4cOdK2wGLETKBW3PvgPWqT");
  }
  // AES-CTR + seek
  {
    uint8_t k[16];
    for (int i = 0; i < 16; i++) k[i] = uint8_t(i);
    static const uint8_t iv[16] = {0x72, 0xe0, 0x67, 0xfb, 0xdd, 0xcb, 0xcf, 0x77,
                                   0xeb, 0xe8, 0xbc, 0x64, 0x3f, 0x63, 0x0d, 0x93};
    Bytes z(100, 0);
    Aes128Ctr a(k, iv);
    a.apply(z.data(), z.size());
    CHECK(hex(z) ==
          "beb25cee05d717a831e56d65794babadc86453d27f3be9e23ef96565f4e742c548a60f8a6066ef55f6122532fb3308dac91172"
          "eadd2a202c0fee9caca2b7e2177a41d35861fd361419d80e024736512905b03f1c72a392c0caa5b4f1f9404c3893b30923");
    Bytes z2(63, 0);
    Aes128Ctr a2(k, iv);
    a2.seek(37);
    a2.apply(z2.data(), z2.size());
    CHECK(memcmp(z2.data(), z.data() + 37, 63) == 0);
  }
  // gunzip
  {
    Bytes gz = unhex("1f8b08000000000002ff2bcecfc9cf2c2e5148afca2c50284905b28aa92402006b22dcf05a000000");
    Bytes out;
    CHECK(gunzip(gz.data(), gz.size(), out));
    std::string want;
    for (int i = 0; i < 5; i++) want += "soloist gzip test ";  // must match the gzip fixture above (test data, not a name)
    CHECK(std::string(out.begin(), out.end()) == want);
  }
  // protobuf round trip
  {
    pb::Writer w;
    w.u64(1, 300).str(2, "abc").msg(3, [](pb::Writer& s) { s.u64(1, 7); }).b(4, true);
    pb::Reader r(w.buf);
    CHECK(r.varint_of(1) == 300);
    CHECK(r.str_of(2) == "abc");
    pb::Field f;
    CHECK(r.find(3, f) && pb::Reader(f).varint_of(1) == 7);
    CHECK(r.varint_of(4) == 1);
    CHECK(r.varint_of(9, 42) == 42);
  }
  // base64
  {
    CHECK(base64_encode(Bytes{'h', 'i', '!'}) == "aGkh");
    Bytes d = base64_decode("aGkhIQ==");
    CHECK(std::string(d.begin(), d.end()) == "hi!!");
  }
  // ring
  {
    ByteRing r(8);
    uint32_t g = r.reset();
    uint8_t in[5] = {1, 2, 3, 4, 5}, out[8];
    CHECK(r.write(in, 5, g));
    CHECK(r.read(out, 3, 10) == 3 && out[2] == 3);
    CHECK(r.write(in, 5, g));
    int n = r.read(out, 8, 10);
    n += r.read(out + n, 8 - n, 10);
    CHECK(n == 7 && out[0] == 4 && out[6] == 5);
    r.set_eof(g);
    CHECK(r.read(out, 8, 10) == -1);
  }
  // zeroconf addUser (vector from tools/zeroconf_vector.py, an independent encoder)
  {
    ZeroconfKeys k(unhex("0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f404142434445464748494a4b4c4d4e4f505152535455565758595a5b5c5d5e5f"));
    Credentials c;
    std::string err;
    bool ok = zeroconf_decode_add_user(k, "testuser", "+4PbsKue3g5fZaq/3U2BEvWXSYo2ehQejeP2fSLSn9gCMbL9foZ/dCWcgjFpQMy8vAqMrWbJjdh7hwfYu1orJXsYdvIMSvARty2AbheasYcZGJCigQ2LVGK/zF5boBnKG9oRtJVUruy/od+Awv6ic+wAzsdMW/+rXetMK6+oUe3tAgeV+on52fhEeXMfWQyE", "TsVrM1mmTtnwAtNU9m+i65WFIOXm+oRaH/0N40myyUPCzT+DLlLnNWBkc9ULlrvAuPu6d0NfQbGKN8DB5/pzBig4NBtdOAFJ9/R/jDZZG/40/4EWNkaqq7IgOEclACbN",
                                       "c34da09981ebe7f17a212e30ceb317b10edf254e", c, err);
    CHECK(ok);
    CHECK(c.username == "testuser");
    CHECK(c.auth_type == 1);
    CHECK(hex(c.auth_data) == "c8c9cacbcccdcecfd0d1d2d3d4d5d6d7d8d9dadbdcdddedfe0e1e2e3e4e5e6e7e8e9eaebecedeeeff0f1f2f3f4f5f6f7f8f9fafbfcfdfeff0102");
    // tampered blob must fail the MAC check
    std::string bad = "+4PbsKue3g5fZaq/3U2BEvWXSYo2ehQejeP2fSLSn9gCMbL9foZ/dCWcgjFpQMy8vAqMrWbJjdh7hwfYu1orJXsYdvIMSvARty2AbheasYcZGJCigQ2LVGK/zF5boBnKG9oRtJVUruy/od+Awv6ic+wAzsdMW/+rXetMK6+oUe3tAgeV+on52fhEeXMfWQyE";
    bad[30] = bad[30] == 'A' ? 'B' : 'A';
    CHECK(!zeroconf_decode_add_user(k, "testuser", bad, "TsVrM1mmTtnwAtNU9m+i65WFIOXm+oRaH/0N40myyUPCzT+DLlLnNWBkc9ULlrvAuPu6d0NfQbGKN8DB5/pzBig4NBtdOAFJ9/R/jDZZG/40/4EWNkaqq7IgOEclACbN", "c34da09981ebe7f17a212e30ceb317b10edf254e", c, err));
    CHECK(err == "ERROR-MAC");
    CHECK(form_get("action=addUser&userName=a%2Bb+c&x=1", "userName") == "a+b c");
  }
  // ContextScanner: streamed context-resolve JSON (escapes, non-ASCII, nesting, chunking, bad input)
  {
    const std::string js =
        "{\"metadata\":{\"title\":\"Caf\\u00e9 \\\"quoted\\\" \\\\ back \\/ \xC3\xA9 \xF0\x9F\x8E\xB5\",\"uri\":\"spotify:bogus\"},"
        "\"uri\":\"spotify:playlist:p1\",\"url\":\"context://spotify:playlist:p1\",\"pages\":[{\"page_url\":\"hm://x\","
        "\"next_page_url\":\"hm://context-resolve/v1/page/2?a=1&b=\\u0026\",\"tracks\":["
        "{\"uri\":\"spotify:track:aaa\",\"uid\":\"u1\",\"metadata\":{\"uri\":\"spotify:track:WRONG\",\"tracks\":[{\"uri\":\"spotify:track:NESTED\"}],"
        "\"name\":\"\\ud83c\\udfb5 x\",\"n\":-1.5e3,\"b\":true,\"z\":null,\"e\":{},\"a\":[]}},"
        "{\"uid\":\"u2\",\"uri\":\"spotify:episode:bbb\"},"
        "{\"uid\":\"no-uri\"},"
        "{\"uri\":\"spotify:track:c\\\"c\",\"uid\":\"u3\"}]}]}";
    auto run = [&](size_t chunk) {
      ContextScanner s;
      for (size_t i = 0; i < js.size(); i += chunk)
        s.feed((const uint8_t*)js.data() + i, std::min(chunk, js.size() - i));
      return s;
    };
    for (size_t chunk : {js.size(), size_t(1), size_t(7), size_t(64)}) {
      ContextScanner s = run(chunk);
      CHECK(!s.error);
      CHECK(s.tracks.size() == 3);
      if (s.tracks.size() == 3) {
        CHECK(s.tracks[0].uri == "spotify:track:aaa" && s.tracks[0].uid == "u1");  // nested "uri"s ignored
        CHECK(s.tracks[1].uri == "spotify:episode:bbb" && s.tracks[1].uid == "u2");
        CHECK(s.tracks[2].uri == "spotify:track:c\"c");                             // escape decoded
      }
      CHECK(s.url == "context://spotify:playlist:p1");
      CHECK(s.next_page_url.rfind("hm://context-resolve/v1/page/2?a=1&b=", 0) == 0);
    }
    {
      ContextScanner s(2);  // cap
      s.feed((const uint8_t*)js.data(), js.size());
      CHECK(s.tracks.size() == 2 && s.truncated && !s.error);
    }
    // a page response without "pages" (next_page_url pages) still yields its tracks
    {
      std::string pg = "{\"tracks\":[{\"uri\":\"spotify:track:p\",\"uid\":\"x\"}],\"next_page_url\":\"\"}";
      ContextScanner s;
      s.feed((const uint8_t*)pg.data(), pg.size());
      CHECK(s.tracks.size() == 1 && !s.error && s.next_page_url.empty());
    }
    // malformed inputs: no crash, error flagged, tracks before the fault kept
    const char* bad[] = {
        "{\"tracks\":[{\"uri\":\"spotify:track:ok\"},{\"uri\":\"spotify:track:x\"",  // truncated
        "{\"tracks\":[{\"uri\":\"spotify:track:ok\"},{\"uri\" \"no colon\"}]}",
        "{\"tracks\":[{\"uri\":\"spotify:track:ok\"}]]]]}",
        "{\"a\":}", "{\"a\" : tru,}", "]", "\"\\", "{\"a\":\"ctrl\x01char\"}", "{{{{",
        "{\"tracks\":[{\"uri\":\"spotify:track:ok\"},,]}"};
    for (const char* b : bad) {
      ContextScanner s;
      s.feed((const uint8_t*)b, strlen(b));
      CHECK(s.tracks.size() <= 1);
    }
    {
      ContextScanner s;
      const char* b = "{\"tracks\":[{\"uri\":\"spotify:track:ok\"},{\"uri\" \"no colon\"}]}";
      s.feed((const uint8_t*)b, strlen(b));
      CHECK(s.error && s.tracks.size() == 1);
    }
    {
      std::string deep(200, '[');  // nesting limit
      ContextScanner s;
      s.feed((const uint8_t*)deep.data(), deep.size());
      CHECK(s.error);
    }
  }
  // KeyPacer: the cases of Spotifast's librespot fork (core/src/audio_key.rs tests), with short delays
  {
    const uint32_t gap = 20, b0 = 60, b1 = 100, b2 = 200;
    struct Server {  // answers in turn from `answers` (refusing once they run out), notes when asked
      std::vector<int> answers;
      size_t next = 0;
      std::vector<uint64_t> asked;
      uint64_t t0 = now_ms();
      KeyPacer::Result ask() {
        asked.push_back(now_ms() - t0);
        sleep_ms(5);  // the answer takes a moment
        int a = next < answers.size() ? answers[next++] : 0;
        return a ? KeyPacer::Key : KeyPacer::Refused;
      }
    };
    auto alive = [] { return true; };
    // scheduler slack: 40 ms here; shared CI machines (GitHub sets CI) overshoot short sleeps far more
    const uint64_t slack = getenv("CI") ? 200 : 40;
    auto near = [slack](uint64_t got, uint64_t want) { return got + 2 >= want && got <= want + slack; };
    {  // spaced, one at a time (sequential callers here)
      KeyPacer p(gap, b0, b1, b2);
      Server s{{1, 1, 1}};
      for (int i = 0; i < 3; i++) CHECK(p.request(false, [&] { return s.ask(); }, alive) == KeyPacer::Key);
      CHECK(s.asked.size() == 3 && near(s.asked[1], gap) && near(s.asked[2], 2 * gap));
    }
    {  // a refused key is asked again after a growing back-off, then arrives
      KeyPacer p(gap, b0, b1, b2);
      Server s{{0, 0, 0, 1}};
      CHECK(p.request(false, [&] { return s.ask(); }, alive) == KeyPacer::Key);
      CHECK(s.asked.size() == 4);
      if (s.asked.size() == 4) {
        CHECK(near(s.asked[1] - s.asked[0], b0 + 5));
        CHECK(near(s.asked[2] - s.asked[1], b1 + 5));
        CHECK(near(s.asked[3] - s.asked[2], b2 + 5));
      }
      CHECK(!p.backing_off());
    }
    {  // refused through every retry: reported, and the back-off stays at its longest
      KeyPacer p(gap, b0, b1, b2);
      Server s{{}};
      CHECK(p.request(false, [&] { return s.ask(); }, alive) == KeyPacer::Refused);
      CHECK(s.asked.size() == 4 && p.backing_off());
      uint64_t t = now_ms() - s.t0;
      p.request(true, [&] { return s.ask(); }, alive);  // optional: not sent during the back-off
      CHECK(s.asked.size() == 4);
      (void)t;
    }
    {  // a refusal holds back every request of the session; a key ends the back-off
      KeyPacer p(gap, b0, b1, b2);
      Server s{{0, 1, 1}};
      CHECK(p.request(true, [&] { return s.ask(); }, alive) == KeyPacer::Refused);  // optional: no retry
      CHECK(p.backing_off());
      CHECK(p.request(false, [&] { return s.ask(); }, alive) == KeyPacer::Key);  // another track waits
      CHECK(s.asked.size() == 2 && near(s.asked[1], b0 + 5));
      CHECK(!p.backing_off());
      CHECK(p.request(false, [&] { return s.ask(); }, alive) == KeyPacer::Key);
      CHECK(s.asked.size() == 3 && near(s.asked[2] - s.asked[1], gap));
    }
    {  // a timeout or dead link starts no back-off; a dead session stops waiting
      KeyPacer p(gap, b0, b1, b2);
      CHECK(p.request(false, [] { return KeyPacer::Failed; }, alive) == KeyPacer::Failed);
      CHECK(!p.backing_off());
      Server s{{}};
      p.request(true, [&] { return s.ask(); }, alive);  // one refusal: backing off now
      uint64_t t = now_ms();
      CHECK(p.request(false, [&] { return s.ask(); }, [] { return false; }) == KeyPacer::Failed);
      CHECK(now_ms() - t < 30);
    }
  }
  // OutputHold: the start gate plugins use while an amplifier warms up
  {
    {  // hold_basic
      OutputHold h;
      h.set_enabled(true);
      uint32_t g = h.arm(0);
      h.add_holder(g);
      CHECK(h.held(100));
      h.release(g);
      CHECK(!h.held(100));
    }
    {  // hold_cap: a holder that never releases can't stall playback past 6 s
      OutputHold h;
      h.set_enabled(true);
      h.add_holder(h.arm(0));
      CHECK(h.held(5999));
      CHECK(!h.held(6000));
    }
    {  // hold_rearm_replaces: a new start makes the old one's token stale
      OutputHold h;
      h.set_enabled(true);
      uint32_t g1 = h.arm(0);
      h.add_holder(g1);
      uint32_t g2 = h.arm(500);
      h.add_holder(g2);
      h.release(g1);
      CHECK(h.held(600));
      h.release(g2);
      CHECK(!h.held(600));
    }
    {  // hold_disabled: no plugin wants a hold, so a start never holds
      OutputHold h;
      h.set_enabled(false);
      h.add_holder(h.arm(0));
      CHECK(!h.held(10));
    }
    {  // hold_clear
      OutputHold h;
      h.set_enabled(true);
      h.add_holder(h.arm(0));
      h.clear();
      CHECK(!h.held(10));
    }
    {  // armed but nobody holds: output flows
      OutputHold h;
      h.set_enabled(true);
      h.arm(0);
      CHECK(!h.held(10));
    }
  }
  // Plugin settings: descriptors -> validation, JSON for the setup page, NVS keys
  {
    static const char* const kIn[] = {"Zero", "One", "Two", "Three"};
    static const tp_field kF[] = {
        {"a", "A", TP_BOOL, 1, 0, 1},
        {"n", "N", TP_INT, 3, 0, 6},
        {"in", "In", TP_ENUM, 1, 0, 3, kIn},
        {"t", "T", TP_INT, 2, 0, 5, nullptr, nullptr, nullptr, TP_STYLE_DEFAULT, false, nullptr, nullptr, "in=3",
         "Not with Three"},
    };
    tp_plugin p = {};
    p.id = "test";
    p.name = "Test";
    p.fields = kF;
    p.n_fields = 4;
    std::map<std::string, int> v = tp_defaults(p);
    {  // settings_defaults
      CHECK(v.size() == 4 && v["a"] == 1 && v["n"] == 3 && v["in"] == 1 && v["t"] == 2);
      cJSON* d = tp_describe(p, false, v);
      cJSON* fs = cJSON_GetObjectItem(d, "fields");
      CHECK(cJSON_GetArraySize(fs) == 4);
      CHECK(cJSON_GetObjectItem(cJSON_GetObjectItem(d, "values"), "n")->valueint == 3);
      CHECK(cJSON_IsFalse(cJSON_GetObjectItem(d, "on")));
      CHECK(std::string(cJSON_GetObjectItem(cJSON_GetArrayItem(fs, 3), "disable_if")->valuestring) == "in=3");
      cJSON_Delete(d);
    }
    {  // settings_rejects_range / enum
      auto w = v;
      w["n"] = 7;
      CHECK(!tp_validate(p, w).empty());
      w = v;
      w["in"] = 4;
      CHECK(!tp_validate(p, w).empty());
      CHECK(tp_validate(p, v).empty());
    }
    {  // settings_disabled_kept: a greyed-out field is not validated, its value is kept
      auto w = v;
      w["in"] = 3;
      w["t"] = 99;
      CHECK(tp_validate(p, w).empty());
      CHECK(tp_cond("in=3", w) && !tp_cond("in=2", w));
    }
    {  // settings_parse_save
      cJSON* in = cJSON_Parse("{\"on\":true,\"values\":{\"n\":5,\"in\":2,\"zz\":1}}");
      bool on = false;
      auto w = v;
      CHECK(tp_parse_save(p, in, on, w));
      CHECK(on && w["n"] == 5 && w["in"] == 2 && w.count("zz") == 0 && w["a"] == 1);
      cJSON_Delete(in);
    }
    {  // settings_nvs_key: id (<= 9) + "." + key (<= 4) fits NVS's 15 characters; no existing key has a dot
      CHECK(tp_nvs_key("compulink", "warm") == "compulink.warm");
      CHECK(tp_nvs_key("compulink", "on") == "compulink.on");
    }
  }
  // Plugin settings 1.1: string and secret fields, "any of" conditions
  {
    static const char* const kProv[] = {"A", "B", "C"};
    static const char* const kUrlDef[] = {"https://x.example/v1"};
    static const tp_field kF[] = {
        {"prov", "Provider", TP_ENUM, 0, 0, 2, kProv},
        {"key", "Key", TP_SECRET, 0, 0, 200},
        {"url", "Address", TP_STRING, 0, 0, 100, kUrlDef, nullptr, nullptr, TP_STYLE_DEFAULT, false, nullptr, "prov=1|2"},
    };
    tp_plugin p = {};
    p.id = "spk";
    p.name = "Spk";
    p.fields = kF;
    p.n_fields = 3;
    TpValues v = tp_defaults(p);
    TpStrings s = tp_default_strings(p);
    CHECK(s.size() == 2 && s["key"].empty() && s["url"] == "https://x.example/v1");  // string_defaults
    CHECK(!tp_cond("prov=1|2", v));  // cond_any_of
    v["prov"] = 2;
    CHECK(tp_cond("prov=1|2", v) && !tp_cond("prov=0|1", v));
    s["key"] = "sk-secret";
    cJSON* d = tp_describe(p, true, v, s);
    cJSON* vals = cJSON_GetObjectItem(d, "values");
    CHECK(cJSON_IsTrue(cJSON_GetObjectItem(vals, "key")));  // secret_never_echoed: only "set"
    char* txt = cJSON_PrintUnformatted(d);
    CHECK(std::string(txt).find("sk-secret") == std::string::npos);
    cJSON_free(txt);
    CHECK(std::string(cJSON_GetObjectItem(vals, "url")->valuestring) == "https://x.example/v1");
    cJSON_Delete(d);
    {  // secret_kept_when_empty, cleared with null, string too long rejected
      cJSON* in = cJSON_Parse("{\"values\":{\"key\":\"\",\"url\":\"https://y.example\"}}");
      bool on = true;
      CHECK(tp_parse_save(p, in, on, v, s) && s["key"] == "sk-secret" && s["url"] == "https://y.example");
      cJSON_Delete(in);
      in = cJSON_Parse("{\"values\":{\"key\":null}}");
      CHECK(tp_parse_save(p, in, on, v, s) && s["key"].empty());
      cJSON_Delete(in);
      s["url"] = std::string(101, 'x');
      CHECK(!tp_validate(p, v, s).empty());
      s["url"] = "ok";
      CHECK(tp_validate(p, v, s).empty());
    }
  }
  // Plugin descriptors are checked before anything uses them (a bad one is refused, never a crash)
  {
    static const char* const kTwo[] = {"A", "B"};
    static const char* const kHole[] = {"A", nullptr};
    auto plug = [](const char* id, const tp_field* f, int n) {
      tp_plugin p = {};
      p.api = TP_API;
      p.id = id;
      p.name = "N";
      p.fields = f;
      p.n_fields = n;
      return p;
    };
    static const tp_field kOk[] = {{"on2", "x", TP_BOOL, 0, 0, 1}, {"pick", "y", TP_ENUM, 0, 0, 1, kTwo},
                                   {"key", "k", TP_SECRET, 0, 0, 100}};
    CHECK(tp_check_descriptor(plug("good_1", kOk, 3)).empty());
    CHECK(!tp_check_descriptor(plug("", kOk, 3)).empty());              // descriptor_bad_id
    CHECK(!tp_check_descriptor(plug("toolongid1", kOk, 3)).empty());
    CHECK(!tp_check_descriptor(plug("Bad Id", kOk, 3)).empty());
    static const tp_field kLongKey[] = {{"toolong", "x", TP_BOOL, 0, 0, 1}};
    CHECK(!tp_check_descriptor(plug("p", kLongKey, 1)).empty());        // descriptor_key_length
    static const tp_field kDup[] = {{"a", "x", TP_BOOL, 0, 0, 1}, {"a", "y", TP_BOOL, 0, 0, 1}};
    CHECK(!tp_check_descriptor(plug("p", kDup, 2)).empty());            // descriptor_duplicate_key
    static const tp_field kType[] = {{"a", "x", 9, 0, 0, 1}};
    CHECK(!tp_check_descriptor(plug("p", kType, 1)).empty());           // descriptor_type
    static const tp_field kNoOpts[] = {{"a", "x", TP_ENUM, 0, 0, 1}};
    CHECK(!tp_check_descriptor(plug("p", kNoOpts, 1)).empty());         // descriptor_enum_options
    static const tp_field kHoleOpts[] = {{"a", "x", TP_ENUM, 0, 0, 1, kHole}};
    CHECK(!tp_check_descriptor(plug("p", kHoleOpts, 1)).empty());
    static const tp_field kNoLabel[] = {{"a", nullptr, TP_BOOL, 0, 0, 1}};
    CHECK(!tp_check_descriptor(plug("p", kNoLabel, 1)).empty());
    CHECK(!tp_check_descriptor(plug("p", nullptr, 2)).empty());          // fields missing
    CHECK(tp_nvs_key("compulink", "toolong").empty());                    // too long: no key, no abort
  }
  // Plugin events: Connect snapshots -> playback events
  {
    TpSnap idle{}, playing{true, true, false, false, false}, paused{true, true, true, false, false};
    TpSnap following{false, false, false, true, true};
    auto has = [](const std::vector<int>& e, int x) { return std::find(e.begin(), e.end(), x) != e.end(); };
    CHECK(has(tp_classify(playing, paused), TP_PAUSED));
    CHECK(has(tp_classify(paused, playing), TP_PLAYING));
    CHECK(has(tp_classify(playing, idle), TP_STOPPED));
    CHECK(has(tp_classify(idle, following), TP_FOLLOW_STARTED));
    CHECK(has(tp_classify(following, idle), TP_FOLLOW_STOPPED));
    CHECK(tp_classify(playing, playing).empty());
    CHECK(!has(tp_classify(paused, idle), TP_PAUSED));  // paused -> inactive is a stop, not another pause
    CHECK(has(tp_classify(paused, idle), TP_STOPPED));
  }
  // Compu Link decoder: gap lists logged on the RX-777V (ms between rising edges), 2026-12-14
  {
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
  {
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
  // LAN setup page: button-hold unlock window, sessions, cookie parsing
  {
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
  printf(fails ? "%d FAILURE(S)\n" : "all unit tests passed\n", fails);
  return fails ? 1 : 0;
}
