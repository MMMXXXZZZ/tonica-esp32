// Installed (loadable) plugins: files in the unused tail of the voice area, a list in NVS, an install /
// update / uninstall job, the boot-time loader and its crash guard, and the /setup/plugins routes.
#pragma once
#include <functional>
#include <string>
#include "esp_http_server.h"
#include "plugin_api.h"

struct PluginStoreHooks {
  std::function<bool()> idle;                       // nothing plays or speaks: flash may be written
  std::function<void(const char* why)> reboot;      // restart (an install or uninstall finishes there)
  std::function<bool(httpd_req_t*)> authorized;     // the setup page's lock
};

// Loads every installed plugin into PSRAM and hands each descriptor to `add` (main task, at boot).
// A plugin whose load or start crashed the previous boot is skipped and switched off.
void plugin_store_boot(const tp_host* host, std::function<bool(const tp_plugin*, const char* from)> add);
void plugin_store_routes(httpd_handle_t srv, PluginStoreHooks hooks);
// Crash guard around a plugin's start(): mark before, clear after (plugin worker: internal stack).
void plugin_store_guard(const char* id);
void plugin_store_unguard();
bool plugin_store_confirm_waiting();  // an unsigned install waits for the button
bool plugin_store_confirm();          // the button hold completed
void plugin_store_set_catalog(const std::string& url);  // "" = Tónica's site (the default)
bool plugin_store_installed(const char* id);
// Installs a signed plugin from the catalog without the page (no button: unsigned ones are refused).
void plugin_store_auto_install(const char* id, uint32_t delay_ms = 90000);
int plugin_store_uninstall(const char* id);  // 200 started (restarts when done), 404 not installed, 409 busy
