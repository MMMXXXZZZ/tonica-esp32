#include "plugin_store.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <strings.h>
#include <vector>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_elf.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/pk.h"
#include "mbedtls/sha256.h"
#include "nvs.h"
#include "status_led.h"

static const char* TAG = "plugins";
static const char* NS = "soloist";
extern const char ota_pubkey_start[] asm("_binary_ota_pubkey_pem_start");
extern const char ota_pubkey_end[] asm("_binary_ota_pubkey_pem_end");
void plugin_symbols_register();

// The voice area's phrases use at most 4 KB + 16 x 84 KB (notify.cpp): plugins take its tail.
static constexpr uint32_t kBase = 0x160000, kSlot = 0x20000, kSlots = 20;  // 20 x 128 KB = 2.5 MB

namespace {
struct Entry {
  int slot = -1;
  std::string id, name, version, sha;
  uint32_t size = 0;
  bool official = false;
};

std::mutex s_mu;  // index + job
std::vector<Entry> s_index;
bool s_index_loaded = false;
PluginStoreHooks s_hooks;

// The voice area: partition "voice", or on older partition tables the same unlisted range after ota_1
// (as notify.cpp does, with the same guards). Flash goes through an internal-RAM bounce buffer.
constexpr uint32_t kAreaOff = 0xC20000, kAreaSize = 0x3E0000;
const esp_partition_t* s_part = nullptr;
int s_area = -1;  // -1 unknown, 0 none, 1 usable

bool area_ok() {
  if (s_area >= 0) return s_area == 1;
  s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "voice");
  if (s_part) {
    s_area = s_part->size >= kBase + kSlot * kSlots ? 1 : 0;
  } else {
    uint32_t size = 0;
    bool ok = esp_flash_get_size(esp_flash_default_chip, &size) == ESP_OK && size >= kAreaOff + kAreaSize;
    const esp_partition_t* p = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_1, nullptr);
    if (p && p->address + p->size > kAreaOff) ok = false;  // something lives there: don't touch it
    s_area = ok ? 1 : 0;
  }
  if (!s_area) ESP_LOGW(TAG, "no flash area for plugins");
  return s_area == 1;
}

bool area_io(bool write, uint32_t off, uint8_t* buf, size_t n) {
  uint8_t* bounce = static_cast<uint8_t*>(heap_caps_malloc(1024, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  if (!bounce) return false;
  bool ok = true;
  for (size_t done = 0; done < n && ok;) {
    size_t k = n - done < 1024 ? n - done : 1024;
    if (write) memcpy(bounce, buf + done, k);
    ok = (write ? (s_part ? esp_partition_write(s_part, off + done, bounce, k)
                          : esp_flash_write(esp_flash_default_chip, bounce, kAreaOff + off + done, k))
                : (s_part ? esp_partition_read(s_part, off + done, bounce, k)
                          : esp_flash_read(esp_flash_default_chip, bounce, kAreaOff + off + done, k))) == ESP_OK;
    if (ok && !write) memcpy(buf + done, bounce, k);
    done += k;
  }
  heap_caps_free(bounce);
  return ok;
}
bool area_read(uint32_t off, void* dst, size_t n) { return area_ok() && area_io(false, off, static_cast<uint8_t*>(dst), n); }
bool area_write(uint32_t off, const void* src, size_t n) {
  return area_ok() && area_io(true, off, const_cast<uint8_t*>(static_cast<const uint8_t*>(src)), n);
}
bool area_erase(uint32_t off, size_t n) {
  return area_ok() && (s_part ? esp_partition_erase_range(s_part, off, n)
                              : esp_flash_erase_region(esp_flash_default_chip, kAreaOff + off, n)) == ESP_OK;
}


std::string nvs_str(const char* key) {
  nvs_handle_t h;
  std::string v;
  if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return v;
  size_t n = 0;
  if (nvs_get_str(h, key, nullptr, &n) == ESP_OK && n > 1) {
    v.resize(n);
    nvs_get_str(h, key, &v[0], &n);
    v.resize(n - 1);
  }
  nvs_close(h);
  return v;
}

bool nvs_put(const char* key, const std::string& v) {
  nvs_handle_t h;
  if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return false;
  esp_err_t e = v.empty() ? nvs_erase_key(h, key) : nvs_set_str(h, key, v.c_str());
  if (e == ESP_ERR_NVS_NOT_FOUND) e = ESP_OK;
  if (e == ESP_OK) e = nvs_commit(h);
  nvs_close(h);
  if (e != ESP_OK) ESP_LOGE(TAG, "saving %s failed: %s", key, esp_err_to_name(e));
  return e == ESP_OK;
}

void index_load() {  // under s_mu
  if (s_index_loaded) return;
  s_index_loaded = true;
  std::string all = nvs_str("plugidx");
  size_t p = 0;
  while (p < all.size()) {
    size_t e = all.find('\n', p);
    std::string line = all.substr(p, e == std::string::npos ? std::string::npos : e - p);
    p = e == std::string::npos ? all.size() : e + 1;
    std::vector<std::string> f;
    size_t q = 0;
    for (;;) {
      size_t r = line.find('\x1f', q);
      f.push_back(line.substr(q, r == std::string::npos ? std::string::npos : r - q));
      if (r == std::string::npos) break;
      q = r + 1;
    }
    if (f.size() != 7) continue;
    Entry en;
    en.slot = atoi(f[0].c_str());
    en.id = f[1];
    en.name = f[2];
    en.version = f[3];
    en.size = uint32_t(strtoul(f[4].c_str(), nullptr, 10));
    en.sha = f[5];
    en.official = f[6] == "1";
    if (en.slot >= 0 && en.slot < int(kSlots) && en.size <= kSlot) s_index.push_back(en);
  }
}

bool index_save() {  // under s_mu
  std::string all;
  for (const Entry& e : s_index)
    all += std::to_string(e.slot) + '\x1f' + e.id + '\x1f' + e.name + '\x1f' + e.version + '\x1f' +
           std::to_string(e.size) + '\x1f' + e.sha + '\x1f' + (e.official ? "1" : "0") + '\n';
  return nvs_put("plugidx", all);
}

std::string hex(const uint8_t* b, size_t n) {
  static const char* d = "0123456789abcdef";
  std::string s;
  for (size_t i = 0; i < n; i++) s += d[b[i] >> 4], s += d[b[i] & 15];
  return s;
}

std::string sha256_hex(const uint8_t* b, size_t n) {
  uint8_t h[32];
  mbedtls_sha256(b, n, h, 0);
  return hex(h, 32);
}

// Signed text: "tonica-plugin-v1\n<id>\n<version>\n<sha256 hex>" (tools/plugin_pack.py). Covering id and
// version stops an old signed file being served as a newer one; the prefix separates it from firmware.
bool official_signature(const std::string& id, const std::string& version, const std::string& sha_hex,
                        const std::vector<uint8_t>& sig) {
  std::string msg = "tonica-plugin-v1\n" + id + "\n" + version + "\n" + sha_hex;
  uint8_t h[32];
  mbedtls_sha256(reinterpret_cast<const uint8_t*>(msg.data()), msg.size(), h, 0);
  mbedtls_pk_context pk;
  mbedtls_pk_init(&pk);
  int r = mbedtls_pk_parse_public_key(&pk, reinterpret_cast<const unsigned char*>(ota_pubkey_start),
                                      size_t(ota_pubkey_end - ota_pubkey_start));
  if (r == 0) r = mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, h, sizeof h, sig.data(), sig.size());
  mbedtls_pk_free(&pk);
  return r == 0;
}

// ---- downloads (https with the certificate bundle; http allowed: the file is checked either way)
// A manual read loop: esp_http_client ignores the event handler's result, so only this can stop a
// download that trickles in, and it lets redirects use a bigger header buffer.
bool fetch(const std::string& url, size_t max, std::vector<uint8_t>& out, std::string& why) {
  out.clear();
  esp_http_client_config_t hc = {};
  hc.url = url.c_str();
  hc.crt_bundle_attach = esp_crt_bundle_attach;
  hc.timeout_ms = 15000;
  hc.buffer_size = 4096;     // long Location headers (signed CDN addresses of release files)
  hc.buffer_size_tx = 2048;  // the redirected address goes into the request line
  hc.disable_auto_redirect = true;
  esp_http_client_handle_t c = esp_http_client_init(&hc);
  if (!c) return why = "no memory for the download", false;
  const int64_t deadline = esp_timer_get_time() + 120LL * 1000000;  // the whole file, redirects included
  int status = 0;
  esp_err_t e = ESP_OK;
  for (int hops = 0;; hops++) {
    e = esp_http_client_open(c, 0);
    if (e != ESP_OK) break;
    if (esp_http_client_fetch_headers(c) < 0) {
      e = ESP_FAIL;
      break;
    }
    status = esp_http_client_get_status_code(c);
    bool redirect = status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
    if (!redirect) break;
    if (hops >= 5 || esp_timer_get_time() > deadline) {
      why = "too many redirects";
      break;
    }
    esp_http_client_flush_response(c, nullptr);
    e = esp_http_client_set_redirection(c);
    if (e != ESP_OK) break;
  }
  if (why.empty() && (e != ESP_OK || status != 200))
    why = "download failed (" + std::string(esp_err_to_name(e)) + ", HTTP " + std::to_string(status) + ")";
  char buf[1024];
  while (why.empty()) {
    if (esp_timer_get_time() > deadline) {
      why = "the download took more than 2 minutes";
      break;
    }
    int n = esp_http_client_read(c, buf, sizeof buf);
    if (n == -ESP_ERR_HTTP_EAGAIN) continue;
    if (n < 0) {
      why = "the download broke off";
      break;
    }
    if (n == 0) {
      if (!esp_http_client_is_complete_data_received(c)) why = "the download broke off";
      break;
    }
    if (out.size() + size_t(n) > max) {
      why = "the file is larger than allowed";
      break;
    }
    out.insert(out.end(), reinterpret_cast<uint8_t*>(buf), reinterpret_cast<uint8_t*>(buf) + n);
  }
  esp_http_client_close(c);
  esp_http_client_cleanup(c);
  if (!why.empty()) out.clear();
  return why.empty();
}

std::string resolve(const std::string& base, const std::string& rel) {  // a manifest's file names
  if (rel.find("://") != std::string::npos) return rel;
  size_t slash = base.rfind('/');
  return slash == std::string::npos ? rel : base.substr(0, slash + 1) + rel;
}

// ---- the install / uninstall job
enum class St { Idle, Working, NeedButton, Done, Error };
struct Job {
  St st = St::Idle;
  std::string msg, id;
  int64_t button_until = 0;
  bool confirmed = false;
} s_job;

void job_set(St st, const std::string& msg) {
  std::lock_guard<std::mutex> l(s_mu);
  s_job.st = st;
  s_job.msg = msg;
  ESP_LOGI(TAG, "plugin job: %s", msg.c_str());
}

// Dotted numeric versions ("2", "1.10.3"); a non-numeric part compares as text. <0, 0, >0 like strcmp.
int version_cmp(const std::string& a, const std::string& b) {
  size_t i = 0, j = 0;
  while (i < a.size() || j < b.size()) {
    size_t ie = a.find('.', i), je = b.find('.', j);
    std::string pa = i < a.size() ? a.substr(i, ie == std::string::npos ? std::string::npos : ie - i) : "0";
    std::string pb = j < b.size() ? b.substr(j, je == std::string::npos ? std::string::npos : je - j) : "0";
    char *ea, *eb;
    unsigned long na = strtoul(pa.c_str(), &ea, 10), nb = strtoul(pb.c_str(), &eb, 10);
    int c = (*ea || *eb) ? pa.compare(pb) : (na < nb ? -1 : na > nb ? 1 : 0);
    if (c) return c;
    i = ie == std::string::npos ? a.size() : ie + 1;
    j = je == std::string::npos ? b.size() : je + 1;
  }
  return 0;
}

bool api_ok(uint32_t api) { return (api >> 16) == TP_API_MAJOR && (api & 0xFFFF) <= TP_API_MINOR; }

void uninstall_task(void* arg);
// The marketplace's catalog: Tónica's site unless one was set (console `plugin catalog <url>`).
const char* const kDefaultCatalog = "https://tonica.m44.cl/plugins/index.json";
std::string catalog_url() {
  std::string u = nvs_str("plugcat");
  return u.empty() ? kDefaultCatalog : u;
}

struct InstallReq {
  std::string url;           // the plugin's manifest
  bool signed_only = false;  // automatic installs: never ask for the button, refuse unsigned plugins
};

void install_task(void* arg) {
  InstallReq* req = static_cast<InstallReq*>(arg);
  std::string* manifest_url = &req->url;
  std::string why;
  std::vector<uint8_t> man, file, sig;
  do {
    job_set(St::Working, "Reading the plugin's description…");
    if (!fetch(*manifest_url, 8192, man, why)) break;
    man.push_back(0);
    cJSON* j = cJSON_Parse(reinterpret_cast<const char*>(man.data()));
    if (!j) {
      why = "the description isn't valid JSON";
      break;
    }
    auto str = [&](const char* k) {
      cJSON* v = cJSON_GetObjectItem(j, k);
      return cJSON_IsString(v) ? std::string(v->valuestring) : std::string();
    };
    cJSON* api_item = cJSON_GetObjectItem(j, "api");
    double api = cJSON_IsNumber(api_item) ? api_item->valuedouble : -1;  // read before j is freed
    Entry en;
    en.id = str("id");
    en.name = str("name");
    en.version = str("version");
    std::string file_name = str("file"), sig_name = str("sig"), sha = str("sha256");
    cJSON_Delete(j);
    std::string file_url = resolve(*manifest_url, file_name);
    if (en.id.empty() || en.id.size() > 9 || en.name.empty() || en.version.empty() || file_name.empty()) {
      why = "the description is missing id, name, version or file";
      break;
    }
    auto plain = [](const std::string& t, size_t max) {  // no control characters (the index uses them)
      if (t.size() > max) return false;
      for (unsigned char c : t)
        if (c < 0x20 || c == 0x7f) return false;
      return true;
    };
    bool id_ok = true;
    for (char c : en.id) id_ok &= (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
    if (!id_ok || !plain(en.name, 60) || !plain(en.version, 20)) {
      why = "the description has an invalid id, name or version";
      break;
    }
    if (api < 0 || !api_ok(uint32_t(api))) {
      why = "it was made for another version of Tónica's plugin interface";
      break;
    }
    int slot = -1;
    {
      std::lock_guard<std::mutex> l(s_mu);
      index_load();
      bool used[kSlots] = {};
      for (const Entry& e : s_index) {
        used[e.slot] = true;
        if (e.id == en.id) slot = e.slot;  // an update reuses its slot
      }
      for (int i = 0; slot < 0 && i < int(kSlots); i++)
        if (!used[i]) slot = i;
      s_job.id = en.id;
    }
    bool update, older = false;
    {
      std::lock_guard<std::mutex> l(s_mu);
      update = false;
      for (const Entry& e : s_index)
        if (e.id == en.id) {
          update = true;
          older = version_cmp(en.version, e.version) < 0;
        }
      if (!update && s_index.size() >= 8) slot = -2;  // the host loads at most 8 plugins
    }
    if (older) {  // a catalog serving an old (possibly flawed) signed release as the latest
      why = "it's older than the installed version; uninstall first to go back";
      break;
    }
    if (slot == -2) {
      why = "Tónica runs at most 8 plugins: uninstall one first";
      break;
    }
    if (slot < 0) {
      why = "no free plugin space: uninstall one first";
      break;
    }
    if (heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) < 512 * 1024) {  // a failed allocation aborts
      why = "not enough free memory right now; try again when nothing plays";
      break;
    }
    job_set(St::Working, "Downloading " + en.name + "…");
    if (!fetch(file_url, kSlot, file, why)) break;
    en.size = uint32_t(file.size());
    en.sha = sha256_hex(file.data(), file.size());
    if (!sha.empty() && strcasecmp(sha.c_str(), en.sha.c_str()) != 0) {
      why = "the downloaded file doesn't match its description (SHA-256)";
      break;
    }
    if (!sig_name.empty()) {
      if (!fetch(resolve(*manifest_url, sig_name), 256, sig, why)) break;
      if (!official_signature(en.id, en.version, en.sha, sig)) {
        why = "the signature is not Tónica's: refusing a plugin that claims to be official";
        break;
      }
      en.official = true;
    } else if (req->signed_only) {
      why = "it isn't signed by Tónica";
      break;
    } else {  // a third-party plugin: someone at the speaker must agree
      {
        std::lock_guard<std::mutex> l(s_mu);
        s_job.st = St::NeedButton;
        s_job.msg = en.name + " is not signed by Tónica. A plugin is a program with full control of the speaker, "
                    "including your saved keys and Wi-Fi password: only allow it if you trust its author. "
                    "To install it, hold Tónica's button until its light goes off.";
        s_job.confirmed = false;
        s_job.button_until = esp_timer_get_time() / 1000 + 60000;
      }
      status_led_fx(LedFx::UnlockWait);
      bool ok = false;
      while (esp_timer_get_time() / 1000 < s_job.button_until) {
        {
          std::lock_guard<std::mutex> l(s_mu);
          ok = s_job.confirmed;
        }
        if (ok) break;
        vTaskDelay(pdMS_TO_TICKS(200));
      }
      if (!ok) {
        status_led_fx(LedFx::None);
        why = "nobody confirmed at the speaker in time";
        break;
      }
    }
    if (!area_ok()) {
      why = "this Tónica's flash layout has no room for plugins";
      break;
    }
    // flash erases freeze audio: wait until nothing plays (at most 10 minutes), checked right before
    job_set(St::Working, "Waiting for the music to stop to write the plugin…");
    int64_t wait_until = esp_timer_get_time() / 1000 + 600000;
    while (s_hooks.idle && !s_hooks.idle() && esp_timer_get_time() / 1000 < wait_until) vTaskDelay(pdMS_TO_TICKS(1000));
    if (s_hooks.idle && !s_hooks.idle()) {
      why = "music kept playing for 10 minutes; pause it and try again";
      break;
    }
    job_set(St::Working, "Writing " + en.name + "…");
    uint32_t off = kBase + uint32_t(slot) * kSlot;
    if (!area_erase(off, kSlot) || !area_write(off, file.data(), file.size())) {
      why = "couldn't write the plugin to flash";
      break;
    }
    std::vector<uint8_t> back(file.size());
    if (!area_read(off, back.data(), back.size()) || back != file) {
      why = "the written plugin didn't read back correctly";
      break;
    }
    en.slot = slot;
    bool saved;
    {
      std::lock_guard<std::mutex> l(s_mu);
      std::vector<Entry> before = s_index;
      for (size_t i = 0; i < s_index.size(); i++)
        if (s_index[i].id == en.id) s_index.erase(s_index.begin() + i--);
      s_index.push_back(en);
      saved = index_save();
      if (!saved) s_index = before;
    }
    if (!saved) {
      why = "couldn't save the plugin list (settings storage full?)";
      break;
    }
    if (req->signed_only) {  // automatic installs replace a built-in feature: switched on, as it was
      nvs_handle_t h;
      if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, (en.id + ".on").c_str(), 1);
        nvs_commit(h);
        nvs_close(h);
      }
    }
    job_set(St::Done, en.name + " " + en.version + " installed. Tónica is restarting to load it.");
    vTaskDelay(pdMS_TO_TICKS(2500));  // let the page read it
    if (s_hooks.reboot) s_hooks.reboot("plugin installed");
  } while (false);
  if (!why.empty()) job_set(St::Error, "Not installed: " + why + ".");
  delete req;
  vTaskDelete(nullptr);
}

void uninstall_task(void* arg) {
  std::string* id = static_cast<std::string*>(arg);
  std::string name = *id;
  bool saved;
  {
    std::lock_guard<std::mutex> l(s_mu);
    index_load();
    std::vector<Entry> before = s_index;
    for (size_t i = 0; i < s_index.size(); i++)
      if (s_index[i].id == *id) {
        name = s_index[i].name;
        s_index.erase(s_index.begin() + i--);
      }
    saved = index_save();
    if (!saved) s_index = before;
  }
  if (!saved) {
    job_set(St::Error, "Not uninstalled: couldn't save the plugin list.");
    delete id;
    vTaskDelete(nullptr);
    return;
  }
  nvs_handle_t h;
  if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {  // off at the next install; settings kept
    nvs_erase_key(h, (*id + ".on").c_str());
    nvs_commit(h);
    nvs_close(h);
  }
  job_set(St::Done, name + " uninstalled. Tónica is restarting.");
  vTaskDelay(pdMS_TO_TICKS(2500));
  if (s_hooks.reboot) s_hooks.reboot("plugin uninstalled");
  delete id;
  vTaskDelete(nullptr);
}

bool job_busy() {  // under s_mu
  return s_job.st == St::Working || s_job.st == St::NeedButton;
}

// ---- HTTP
esp_err_t send_json(httpd_req_t* req, const std::string& j, const char* status = nullptr) {
  if (status) httpd_resp_set_status(req, status);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, j.data(), j.size());
}

esp_err_t locked(httpd_req_t* req) {
  return send_json(req, "{\"ok\":false,\"locked\":true}", "401 Unauthorized");
}

bool read_json(httpd_req_t* req, cJSON*& out) {
  char ct[40] = {0};
  if (httpd_req_get_hdr_value_str(req, "Content-Type", ct, sizeof ct) != ESP_OK || strncasecmp(ct, "application/json", 16) != 0)
    return false;
  int len = req->content_len;
  if (len <= 0 || len > 1024) return false;
  std::string b(size_t(len), '\0');
  for (int got = 0; got < len;) {
    int r = httpd_req_recv(req, &b[size_t(got)], size_t(len - got));
    if (r <= 0) return false;
    got += r;
  }
  out = cJSON_Parse(b.c_str());
  return out != nullptr;
}

esp_err_t h_list(httpd_req_t* req) {
  if (s_hooks.authorized && !s_hooks.authorized(req)) return locked(req);
  cJSON* j = cJSON_CreateObject();
  {
    std::lock_guard<std::mutex> l(s_mu);
    index_load();
    uint32_t used = 0;
    cJSON* a = cJSON_AddArrayToObject(j, "installed");
    for (const Entry& e : s_index) {
      cJSON* o = cJSON_CreateObject();
      cJSON_AddStringToObject(o, "id", e.id.c_str());
      cJSON_AddStringToObject(o, "name", e.name.c_str());
      cJSON_AddStringToObject(o, "version", e.version.c_str());
      cJSON_AddNumberToObject(o, "size", e.size);
      cJSON_AddBoolToObject(o, "official", e.official);
      cJSON_AddItemToArray(a, o);
      used += e.size;
    }
    cJSON_AddNumberToObject(j, "used", used);
    cJSON_AddNumberToObject(j, "capacity", area_ok() ? kSlot * kSlots : 0);
    cJSON_AddNumberToObject(j, "slots_free", int(kSlots) - int(s_index.size()));
    cJSON_AddNumberToObject(j, "max_size", kSlot);
    cJSON_AddNumberToObject(j, "api", TP_API);
  }
  cJSON_AddStringToObject(j, "catalog", catalog_url().c_str());
  char* t = cJSON_PrintUnformatted(j);
  std::string r(t);
  cJSON_free(t);
  cJSON_Delete(j);
  return send_json(req, r);
}

esp_err_t h_job(httpd_req_t* req) {
  if (s_hooks.authorized && !s_hooks.authorized(req)) return locked(req);
  static const char* const kNames[] = {"idle", "working", "need_button", "done", "error"};
  cJSON* j = cJSON_CreateObject();
  {
    std::lock_guard<std::mutex> l(s_mu);
    cJSON_AddStringToObject(j, "state", kNames[int(s_job.st)]);
    cJSON_AddStringToObject(j, "message", s_job.msg.c_str());
    cJSON_AddStringToObject(j, "id", s_job.id.c_str());
  }
  char* t = cJSON_PrintUnformatted(j);
  std::string r(t);
  cJSON_free(t);
  cJSON_Delete(j);
  return send_json(req, r);
}

esp_err_t h_install(httpd_req_t* req) {
  if (s_hooks.authorized && !s_hooks.authorized(req)) return locked(req);
  cJSON* j = nullptr;
  if (!read_json(req, j)) return send_json(req, "{\"ok\":false,\"message\":\"Bad request.\"}", "400 Bad Request");
  cJSON* u = cJSON_GetObjectItem(j, "manifest");
  std::string url = cJSON_IsString(u) ? u->valuestring : "";
  cJSON_Delete(j);
  if (url.rfind("https://", 0) != 0 && url.rfind("http://", 0) != 0)
    return send_json(req, "{\"ok\":false,\"message\":\"That isn't a web address.\"}", "400 Bad Request");
  {
    std::lock_guard<std::mutex> l(s_mu);
    if (job_busy()) return send_json(req, "{\"ok\":false,\"message\":\"Another install is running.\"}", "409 Conflict");
    s_job = Job();
    s_job.st = St::Working;
    s_job.msg = "Starting…";
  }
  // internal-RAM stack: TLS, and it writes flash
  auto* r = new InstallReq{url};
  if (xTaskCreatePinnedToCore(install_task, "plugin_install", 8192, r, 3, nullptr, 0) != pdPASS) {
    delete r;
    job_set(St::Error, "Not installed: no memory to start.");
  }
  return send_json(req, "{\"ok\":true}");
}

esp_err_t h_uninstall(httpd_req_t* req) {
  if (s_hooks.authorized && !s_hooks.authorized(req)) return locked(req);
  cJSON* j = nullptr;
  if (!read_json(req, j)) return send_json(req, "{\"ok\":false,\"message\":\"Bad request.\"}", "400 Bad Request");
  cJSON* u = cJSON_GetObjectItem(j, "id");
  std::string id = cJSON_IsString(u) ? u->valuestring : "";
  cJSON_Delete(j);
  int r = plugin_store_uninstall(id.c_str());
  if (r == 404) return send_json(req, "{\"ok\":false,\"message\":\"Not installed.\"}", "404 Not Found");
  if (r == 409) return send_json(req, "{\"ok\":false,\"message\":\"Another install is running.\"}", "409 Conflict");
  return send_json(req, "{\"ok\":true}");
}
}  // namespace

// ---- boot loading and the crash guard
void plugin_store_guard(const char* id) { nvs_put("plugguard", id ? id : ""); }
void plugin_store_unguard() { nvs_put("plugguard", ""); }

void plugin_store_boot(const tp_host* host, std::function<bool(const tp_plugin*, const char* from)> add) {
  plugin_symbols_register();
  std::string guard = nvs_str("plugguard");
  esp_reset_reason_t why = esp_reset_reason();
  bool crashed = why == ESP_RST_PANIC || why == ESP_RST_INT_WDT || why == ESP_RST_TASK_WDT || why == ESP_RST_WDT;
  if (!guard.empty()) {
    if (crashed) {  // that plugin took the board down while loading or starting: off, not again
      ESP_LOGE(TAG, "plugin '%s' crashed Tónica while starting: switched off", guard.c_str());
      nvs_handle_t h;
      if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, (guard + ".on").c_str(), 0);
        nvs_commit(h);
        nvs_close(h);
      }
    }
    plugin_store_unguard();
  }
  std::vector<Entry> list;
  {
    std::lock_guard<std::mutex> l(s_mu);
    index_load();
    list = s_index;
  }
  for (const Entry& e : list) {
    if (!area_ok()) break;
    if (crashed && e.id == guard) continue;
    uint8_t* buf = static_cast<uint8_t*>(heap_caps_aligned_alloc(4, e.size, MALLOC_CAP_SPIRAM));
    if (!buf) continue;
    bool ok = area_read(kBase + uint32_t(e.slot) * kSlot, buf, e.size) &&
              sha256_hex(buf, e.size) == e.sha;
    if (!ok) {
      ESP_LOGE(TAG, "plugin '%s': stored file is damaged; not loaded", e.id.c_str());
      heap_caps_free(buf);
      continue;
    }
    plugin_store_guard(e.id.c_str());
    auto* elf = static_cast<esp_elf_t*>(heap_caps_calloc(1, sizeof(esp_elf_t), MALLOC_CAP_SPIRAM));
    int r = elf ? esp_elf_init(elf) : -1;
    if (r == 0) r = esp_elf_relocate(elf, buf, e.size);
    heap_caps_free(buf);
    const tp_plugin* p = nullptr;
    char* argv[2] = {(char*)host, (char*)&p};
    if (r == 0) r = esp_elf_request(elf, 0, 2, argv);
    plugin_store_unguard();
    if (r != 0 || !p || p->id != e.id || !add(p, "installed")) {
      ESP_LOGE(TAG, "plugin '%s' could not be loaded (%d)", e.id.c_str(), r);
      if (elf) {  // nothing of it runs: free it
        esp_elf_deinit(elf);
        heap_caps_free(elf);
      }
      continue;
    }
    ESP_LOGI(TAG, "plugin '%s' %s loaded (%u bytes, %s)", e.id.c_str(), e.version.c_str(), unsigned(e.size),
             e.official ? "official" : "third-party");
  }
}

void plugin_store_routes(httpd_handle_t srv, PluginStoreHooks hooks) {
  static bool done = false;
  if (done || !srv) return;
  done = true;
  s_hooks = std::move(hooks);
  const httpd_uri_t routes[] = {
      {.uri = "/setup/plugins", .method = HTTP_GET, .handler = h_list, .user_ctx = nullptr},
      {.uri = "/setup/plugins/job", .method = HTTP_GET, .handler = h_job, .user_ctx = nullptr},
      {.uri = "/setup/plugins/install", .method = HTTP_POST, .handler = h_install, .user_ctx = nullptr},
      {.uri = "/setup/plugins/uninstall", .method = HTTP_POST, .handler = h_uninstall, .user_ctx = nullptr},
  };
  for (auto& r : routes) httpd_register_uri_handler(srv, &r);
}

bool plugin_store_confirm_waiting() {
  std::lock_guard<std::mutex> l(s_mu);
  return s_job.st == St::NeedButton && esp_timer_get_time() / 1000 < s_job.button_until && !s_job.confirmed;
}

bool plugin_store_confirm() {
  std::lock_guard<std::mutex> l(s_mu);
  if (s_job.st != St::NeedButton || s_job.confirmed) return false;
  s_job.confirmed = true;
  return true;
}

void plugin_store_set_catalog(const std::string& url) { nvs_put("plugcat", url); }

bool plugin_store_installed(const char* id) {
  std::lock_guard<std::mutex> l(s_mu);
  index_load();
  for (const Entry& e : s_index)
    if (e.id == id) return true;
  return false;
}

// Finds `id` in the catalog (retrying while offline: every minute for 10 minutes, from 90 s after boot)
// and installs it if it is signed. The install job itself waits for silence before writing flash.
static void auto_install_task(void* arg) {
  std::string* id = static_cast<std::string*>(arg);  // "<delay ms> <id>"
  uint32_t delay_ms = uint32_t(strtoul(id->c_str(), nullptr, 10));
  id->erase(0, id->find(' ') + 1);
  vTaskDelay(pdMS_TO_TICKS(delay_ms));
  std::string cat = catalog_url(), manifest, why;
  for (int attempt = 0; attempt < 10 && manifest.empty(); attempt++) {
    if (attempt) vTaskDelay(pdMS_TO_TICKS(60000));
    std::vector<uint8_t> body;
    why.clear();
    if (!fetch(cat, 16384, body, why)) continue;
    body.push_back(0);
    cJSON* j = cJSON_Parse(reinterpret_cast<const char*>(body.data()));
    cJSON* list = j ? cJSON_GetObjectItem(j, "plugins") : nullptr;
    cJSON* p;
    cJSON_ArrayForEach(p, list) {
      cJSON *pid = cJSON_GetObjectItem(p, "id"), *m = cJSON_GetObjectItem(p, "manifest");
      if (cJSON_IsString(pid) && cJSON_IsString(m) && *id == pid->valuestring) manifest = resolve(cat, m->valuestring);
    }
    cJSON_Delete(j);
    if (manifest.empty() && why.empty()) break;  // the catalog answered: it doesn't offer this plugin
  }
  bool started = false;
  if (!manifest.empty()) {
    std::lock_guard<std::mutex> l(s_mu);
    if (!job_busy()) {
      s_job = Job();
      s_job.st = St::Working;
      s_job.msg = "Installing " + *id + " by itself…";
      auto* r = new InstallReq{manifest, true};
      started = xTaskCreatePinnedToCore(install_task, "plugin_install", 8192, r, 3, nullptr, 0) == pdPASS;
      if (!started) delete r;
    }
  }
  ESP_LOGI(TAG, "automatic install of %s: %s", id->c_str(),
           started ? "started" : manifest.empty() ? ("not in the catalog " + why).c_str() : "busy");
  delete id;
  vTaskDelete(nullptr);
}

void plugin_store_auto_install(const char* id, uint32_t delay_ms) {
  auto* s = new std::string(std::to_string(delay_ms) + " " + id);
  if (xTaskCreatePinnedToCore(auto_install_task, "plugin_auto", 6144, s, 3, nullptr, 0) != pdPASS) delete s;
}

int plugin_store_uninstall(const char* id_c) {
  std::string id = id_c;
  {
    std::lock_guard<std::mutex> l(s_mu);
    index_load();
    bool found = false;
    for (const Entry& e : s_index) found |= e.id == id;
    if (!found) return 404;
    if (job_busy()) return 409;
    s_job = Job();
    s_job.st = St::Working;
    s_job.msg = "Uninstalling…";
    s_job.id = id;
  }
  xTaskCreatePinnedToCore(uninstall_task, "plugin_rm", 4096, new std::string(id), 3, nullptr, 0);
  return 200;
}
