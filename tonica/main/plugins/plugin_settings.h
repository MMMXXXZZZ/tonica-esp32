// Plugin settings from their descriptors: defaults, validation, setup-page JSON, NVS key names.
// No ESP-IDF includes: unit-tested on the PC (host/unit_tests.cpp).
#pragma once
#include <map>
#include <string>
#include "cJSON.h"
#include "plugin_api.h"

using TpValues = std::map<std::string, int>;
using TpStrings = std::map<std::string, std::string>;  // TP_STRING / TP_SECRET fields

TpValues tp_defaults(const tp_plugin& p);
TpStrings tp_default_strings(const tp_plugin& p);
bool tp_is_string(const tp_field& f);
// "key=value" against the current values; null or empty = false.
bool tp_cond(const char* cond, const TpValues& v);
// Empty if valid, else a message for the setup page. Hidden and greyed-out fields are not checked.
std::string tp_validate(const tp_plugin& p, const TpValues& v);
std::string tp_validate(const tp_plugin& p, const TpValues& v, const TpStrings& s);
// {id, name, version, on, fields:[...], values:{...}} for /setup/state. Caller frees.
cJSON* tp_describe(const tp_plugin& p, bool on, const TpValues& v);
// Secrets appear only as true/false (set or not), never their value.
cJSON* tp_describe(const tp_plugin& p, bool on, const TpValues& v, const TpStrings& s);
// {on, values:{...}} from /setup/save into on/v (unknown keys ignored). False if malformed.
bool tp_parse_save(const tp_plugin& p, const cJSON* in, bool& on, TpValues& v);
// Strings too: a secret sent as "" keeps its value, null clears it.
bool tp_parse_save(const tp_plugin& p, const cJSON* in, bool& on, TpValues& v, TpStrings& s);
// "<id>.<key>", or "" if it wouldn't fit NVS's 15 characters (tp_check_descriptor refuses those).
std::string tp_nvs_key(const char* id, const char* key);
// "" if the descriptor is safe to use (id, keys, types, enum options...), else why it's refused.
std::string tp_check_descriptor(const tp_plugin& p);
