// C++ support every loadable Tónica plugin links with (the loader links plugins with -nostdlib).
// Globals with destructors register them here; a plugin is only unloaded on uninstall, after stop(),
// so its destructors never need to run. Weak: ESP-IDF's own app link defines them too.
extern "C" {
__attribute__((weak)) void* __dso_handle = &__dso_handle;
__attribute__((weak)) int __cxa_atexit(void (*)(void*), void*, void*) { return 0; }
}
