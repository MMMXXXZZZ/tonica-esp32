#include "plugin_settings.h"

#include <cassert>
#include <cstdlib>
#include <cstring>
#include <vector>

bool tp_is_string(const tp_field& f) { return f.type == TP_STRING || f.type == TP_SECRET; }

TpValues tp_defaults(const tp_plugin& p) {
  TpValues v;
  for (int i = 0; i < p.n_fields; i++)
    if (!tp_is_string(p.fields[i])) v[p.fields[i].key] = p.fields[i].def;
  return v;
}

TpStrings tp_default_strings(const tp_plugin& p) {
  TpStrings s;
  for (int i = 0; i < p.n_fields; i++)
    if (tp_is_string(p.fields[i])) s[p.fields[i].key] = p.fields[i].options && p.fields[i].options[0] ? p.fields[i].options[0] : "";
  return s;
}

bool tp_cond(const char* cond, const TpValues& v) {
  if (!cond || !*cond) return false;
  const char* eq = strchr(cond, '=');
  if (!eq) return false;
  auto it = v.find(std::string(cond, eq - cond));
  if (it == v.end()) return false;
  for (const char* p = eq + 1; p && *p;) {  // "key=1|2": any of
    if (it->second == atoi(p)) return true;
    p = strchr(p, '|');
    if (p) p++;
  }
  return false;
}

std::string tp_validate(const tp_plugin& p, const TpValues& v) { return tp_validate(p, v, tp_default_strings(p)); }

std::string tp_validate(const tp_plugin& p, const TpValues& v, const TpStrings& s) {
  std::vector<int> ordered;
  for (int i = 0; i < p.n_fields; i++) {
    const tp_field& f = p.fields[i];
    auto it = v.find(f.key);
    int x = it == v.end() ? f.def : it->second;
    ordered.push_back(x);
    if ((f.show_if && !tp_cond(f.show_if, v)) || tp_cond(f.disable_if, v)) continue;
    if (tp_is_string(f)) {
      auto si = s.find(f.key);
      if (si != s.end() && int(si->second.size()) > f.max)
        return std::string(f.label) + ": at most " + std::to_string(f.max) + " characters.";
      continue;
    }
    int lo = f.type == TP_BOOL ? 0 : f.min, hi = f.type == TP_BOOL ? 1 : f.max;
    if (x < lo || x > hi) {
      if (f.type == TP_ENUM) return std::string(f.label) + ": unknown choice.";
      return std::string(f.label) + ": must be between " + std::to_string(lo) + " and " + std::to_string(hi) + ".";
    }
  }
  if (p.check) {
    const char* m = p.check(ordered.data());
    if (m) return m;
  }
  return "";
}

static void add_strings(cJSON* o, const char* name, const char* const* s, int n) {
  if (!s) return;
  cJSON* a = cJSON_AddArrayToObject(o, name);
  for (int i = 0; i < n; i++) cJSON_AddItemToArray(a, s[i] ? cJSON_CreateString(s[i]) : cJSON_CreateNull());
}

cJSON* tp_describe(const tp_plugin& p, bool on, const TpValues& v) { return tp_describe(p, on, v, tp_default_strings(p)); }

cJSON* tp_describe(const tp_plugin& p, bool on, const TpValues& v, const TpStrings& s) {
  cJSON* d = cJSON_CreateObject();
  cJSON_AddStringToObject(d, "id", p.id);
  cJSON_AddStringToObject(d, "name", p.name);
  if (p.version) cJSON_AddStringToObject(d, "version", p.version);
  cJSON_AddBoolToObject(d, "on", on);
  cJSON* fs = cJSON_AddArrayToObject(d, "fields");
  static const char* const kTypes[] = {"bool", "int", "enum", "string", "secret"};
  for (int i = 0; i < p.n_fields; i++) {
    const tp_field& f = p.fields[i];
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "key", f.key);
    cJSON_AddStringToObject(o, "label", f.label);
    cJSON_AddStringToObject(o, "type", kTypes[f.type]);
    cJSON_AddNumberToObject(o, "def", f.def);
    cJSON_AddNumberToObject(o, "min", f.min);
    cJSON_AddNumberToObject(o, "max", f.max);
    int n = f.max - f.min + 1;
    if (f.type == TP_ENUM) {
      add_strings(o, "options", f.options, n);
      add_strings(o, "option_help", f.option_help, n);
      add_strings(o, "option_warning", f.option_warning, n);
    }
    if (f.style == TP_STYLE_TABS) cJSON_AddStringToObject(o, "style", "tabs");
    if (f.restart) cJSON_AddBoolToObject(o, "restart", true);
    if (f.help) cJSON_AddStringToObject(o, "help", f.help);
    if (f.show_if) cJSON_AddStringToObject(o, "show_if", f.show_if);
    if (f.disable_if) cJSON_AddStringToObject(o, "disable_if", f.disable_if);
    if (f.disabled_note) cJSON_AddStringToObject(o, "disabled_note", f.disabled_note);
    cJSON_AddItemToArray(fs, o);
  }
  cJSON* vals = cJSON_AddObjectToObject(d, "values");
  for (int i = 0; i < p.n_fields; i++) {
    const tp_field& f = p.fields[i];
    if (tp_is_string(f)) {
      auto si = s.find(f.key);
      std::string val = si == s.end() ? "" : si->second;
      if (f.type == TP_SECRET) cJSON_AddBoolToObject(vals, f.key, !val.empty());  // never the key itself
      else cJSON_AddStringToObject(vals, f.key, val.c_str());
      continue;
    }
    auto it = v.find(f.key);
    cJSON_AddNumberToObject(vals, f.key, it == v.end() ? f.def : it->second);
  }
  return d;
}

bool tp_parse_save(const tp_plugin& p, const cJSON* in, bool& on, TpValues& v) {
  TpStrings s = tp_default_strings(p);
  return tp_parse_save(p, in, on, v, s);
}

bool tp_parse_save(const tp_plugin& p, const cJSON* in, bool& on, TpValues& v, TpStrings& s) {
  if (!cJSON_IsObject(in)) return false;
  const cJSON* o = cJSON_GetObjectItemCaseSensitive(in, "on");
  if (o) {
    if (!cJSON_IsBool(o)) return false;
    on = cJSON_IsTrue(o);
  }
  const cJSON* vals = cJSON_GetObjectItemCaseSensitive(in, "values");
  if (!vals) return true;
  if (!cJSON_IsObject(vals)) return false;
  for (int i = 0; i < p.n_fields; i++) {
    const cJSON* x = cJSON_GetObjectItemCaseSensitive(vals, p.fields[i].key);
    if (!x) continue;
    if (tp_is_string(p.fields[i])) {
      if (cJSON_IsNull(x)) s[p.fields[i].key].clear();
      else if (!cJSON_IsString(x)) return false;
      else if (p.fields[i].type == TP_SECRET && !*x->valuestring) continue;  // "" = keep the saved key
      else s[p.fields[i].key] = x->valuestring;
      continue;
    }
    if (cJSON_IsBool(x)) v[p.fields[i].key] = cJSON_IsTrue(x) ? 1 : 0;
    else if (cJSON_IsNumber(x)) v[p.fields[i].key] = x->valueint;
    else return false;
  }
  return true;
}

std::string tp_nvs_key(const char* id, const char* key) {
  std::string k = std::string(id) + "." + key;  // no existing NVS key contains a dot
  return k.size() <= 15 ? k : std::string();
}

static bool ident(const char* s, size_t max) {  // [a-z0-9_], 1..max characters
  if (!s || !*s || strlen(s) > max) return false;
  for (const char* c = s; *c; c++)
    if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '_')) return false;
  return true;
}

std::string tp_check_descriptor(const tp_plugin& p) {
  if (!ident(p.id, 9)) return "its id must be 1-9 characters of a-z, 0-9 or _";
  if (!p.name || !*p.name) return "it has no name";
  if (p.n_fields < 0 || p.n_fields > 32 || (p.n_fields > 0 && !p.fields)) return "its settings list is invalid";
  for (int i = 0; i < p.n_fields; i++) {
    const tp_field& f = p.fields[i];
    if (!ident(f.key, 4)) return "a setting key must be 1-4 characters of a-z, 0-9 or _";
    for (int k = 0; k < i; k++)
      if (strcmp(p.fields[k].key, f.key) == 0) return std::string("setting '") + f.key + "' appears twice";
    if (!f.label) return std::string("setting '") + f.key + "' has no label";
    if (f.type < TP_BOOL || f.type > TP_SECRET) return std::string("setting '") + f.key + "' has an unknown type";
    if (f.type == TP_INT && f.min > f.max) return std::string("setting '") + f.key + "' has min above max";
    if (f.type == TP_ENUM) {
      if (f.min < 0 || f.max < f.min || f.max - f.min >= 32 || !f.options)
        return std::string("setting '") + f.key + "' has invalid choices";
      for (int o = 0; o <= f.max - f.min; o++)
        if (!f.options[o]) return std::string("setting '") + f.key + "' has a missing choice";
    }
    if ((f.type == TP_STRING || f.type == TP_SECRET) && (f.max <= 0 || f.max > 2000))
      return std::string("setting '") + f.key + "' has an invalid length";
  }
  return "";
}
