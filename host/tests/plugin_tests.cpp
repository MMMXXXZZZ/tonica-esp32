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

// Plugin settings: descriptors -> validation, JSON for the setup page, NVS keys
TEST(plugin_settings) {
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
TEST(plugin_settings_1_1) {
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
TEST(plugin_descriptors_are_checked_before_an) {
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
TEST(plugin_events) {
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
