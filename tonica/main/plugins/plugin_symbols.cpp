// The few library functions a loadable plugin may link against beyond the loader's defaults (it already
// exports memcpy, memset, strchr, strlen, strtol...). Everything else reaches the firmware through the
// tp_host table. The list comes from `xtensa-esp32s3-elf-readelf -r` of the CompuLink plugin; a plugin
// needing more fails to load with the missing name in the log.
#include <bits/functexcept.h>

#include <cstdio>
#include <cstring>
#include <new>

#include "esp_elf.h"

extern "C" long long __divdi3(long long, long long);
// libstdc++ internals reached through inline std::string code (e.g. "text" + a string): private, so named
// by their linker names. Plugins are built with the same ESP-IDF toolchain as the firmware.
extern "C" void tp_string_replace_cold() asm("_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE15_M_replace_coldEPcjPKcjj");

static void* op_new(size_t n) { return ::operator new(n); }
static void op_delete(void* p, size_t n) { ::operator delete(p, n); }

static const struct esp_elfsym kPluginSymbols[] = {
    ESP_ELFSYM_EXPORT(memchr),
    ESP_ELFSYM_EXPORT(memcmp),
    ESP_ELFSYM_EXPORT(memmove),
    ESP_ELFSYM_EXPORT(snprintf),
    ESP_ELFSYM_EXPORT(strncmp),
    ESP_ELFSYM_EXPORT(__divdi3),
    ESP_ELFSYM_EXPORT_NAMED("_Znwj", op_new),     // operator new(size_t)
    ESP_ELFSYM_EXPORT_NAMED("_ZdlPvj", op_delete),  // operator delete(void*, size_t)
    ESP_ELFSYM_EXPORT_NAMED("_ZSt17__throw_bad_allocv", std::__throw_bad_alloc),
    ESP_ELFSYM_EXPORT_NAMED("_ZSt19__throw_logic_errorPKc", std::__throw_logic_error),
    ESP_ELFSYM_EXPORT_NAMED("_ZSt20__throw_length_errorPKc", std::__throw_length_error),
    ESP_ELFSYM_EXPORT_NAMED("_ZSt24__throw_out_of_range_fmtPKcz", std::__throw_out_of_range_fmt),
    ESP_ELFSYM_EXPORT_NAMED("_ZSt28__throw_bad_array_new_lengthv", std::__throw_bad_array_new_length),
    ESP_ELFSYM_EXPORT_NAMED("_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE15_M_replace_coldEPcjPKcjj",
                            tp_string_replace_cold),
    ESP_ELFSYM_END,
};

void plugin_symbols_register() {
  static bool done = false;
  if (!done) done = esp_elf_register_symbol(kPluginSymbols) == 0;
}
