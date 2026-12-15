// Firmware services offered to plugins through tp_host (plugin_api.h): everything that touches
// hardware, timing or interrupts stays here, in firmware memory. A loadable plugin runs from PSRAM,
// so its code must never be an interrupt handler or a timer callback.
#include "plugin_services.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <vector>

#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

// ---- pins
bool svc_pin_usable(int p) {
  // S3: no 22-25; 26-37 flash/octal PSRAM; 0 button, 3/45/46 strapping, 19/20 USB, 43/44 UART0, 48 LED
  if (p < 1 || p > 47 || (p >= 22 && p <= 37) || p == 3 || p == 19 || p == 20 || p == 43 || p == 44 || p == 45 ||
      p == 46)
    return false;
  const int audio[] = {CONFIG_TONICA_PDM_LEFT_GPIO, CONFIG_TONICA_PDM_RIGHT_GPIO, CONFIG_TONICA_PDM_CLK_GPIO,
                       CONFIG_TONICA_I2S_BCK_GPIO,  CONFIG_TONICA_I2S_WS_GPIO,     CONFIG_TONICA_I2S_DOUT_GPIO,
                       CONFIG_TONICA_I2S_MCLK_GPIO};
  for (int a : audio)
    if (a == p) return false;
  return true;
}

static void pin_input(int p) {
  gpio_config_t c = {};
  c.pin_bit_mask = 1ULL << p;
  c.mode = GPIO_MODE_INPUT;  // no pulls, no interrupt
  gpio_config(&c);
}

// ---- pulse trains: an esp_timer one-shot chain, one train at a time, the pin released between
// trains when asked (one-pin wiring: someone else may drive the line)
namespace {
struct Pulse {
  bool used = false;
  int pin = -1;
  bool release = false;
  esp_timer_handle_t timer = nullptr;
  std::deque<std::vector<uint32_t>> q;  // under mu
  std::vector<uint32_t> cur;
  size_t idx = 0;
  uint32_t gap_us = 40000;
  std::atomic<bool> active{false};
  std::atomic<int64_t> last_end{-10000000};
  std::atomic<int> done{0};
};
Pulse s_pulse[2];
std::mutex s_pulse_mu;

void pulse_step(void* arg) {  // esp_timer task
  Pulse& p = *static_cast<Pulse*>(arg);
  if (p.idx == 0) {  // next train: take the line
    std::lock_guard<std::mutex> l(s_pulse_mu);
    if (!p.used || p.q.empty()) return;
    p.cur = std::move(p.q.front());
    p.q.pop_front();
    p.active = true;
    if (p.release) gpio_set_direction(gpio_num_t(p.pin), GPIO_MODE_OUTPUT);
  }
  if (p.idx < p.cur.size()) {
    gpio_set_level(gpio_num_t(p.pin), (p.idx % 2) == 0 ? 1 : 0);  // even: high, odd: low
    esp_timer_start_once(p.timer, p.cur[p.idx++]);
    return;
  }
  gpio_set_level(gpio_num_t(p.pin), 0);  // done: let go of the line
  if (p.release) gpio_set_direction(gpio_num_t(p.pin), GPIO_MODE_INPUT);
  p.idx = 0;
  p.last_end = esp_timer_get_time();
  p.active = false;
  p.done++;
  bool more;
  {
    std::lock_guard<std::mutex> l(s_pulse_mu);
    more = p.used && !p.q.empty();
  }
  if (more) esp_timer_start_once(p.timer, p.gap_us);
}
}  // namespace

int svc_pulse_open(int pin, bool release_between, uint32_t gap_us) {
  if (!svc_pin_usable(pin)) return -1;
  std::lock_guard<std::mutex> l(s_pulse_mu);
  for (int h = 0; h < 2; h++) {
    Pulse& p = s_pulse[h];
    if (p.used) continue;
    esp_timer_create_args_t ta = {};
    ta.callback = pulse_step;
    ta.arg = &p;
    ta.name = "plugin_pulse";
    if (esp_timer_create(&ta, &p.timer) != ESP_OK) return -1;
    p.pin = pin;
    p.release = release_between;
    p.gap_us = gap_us;
    p.idx = 0;
    p.q.clear();
    p.done = 0;
    p.active = false;
    gpio_config_t c = {};
    c.pin_bit_mask = 1ULL << pin;
    c.mode = release_between ? GPIO_MODE_INPUT : GPIO_MODE_OUTPUT;
    gpio_config(&c);
    gpio_set_level(gpio_num_t(pin), 0);
    p.used = true;
    return h;
  }
  return -1;
}

bool svc_pulse_send(int h, const uint32_t* dur_us, int n) {
  if (h < 0 || h > 1 || n <= 0 || n > 64) return false;
  Pulse& p = s_pulse[h];
  std::lock_guard<std::mutex> l(s_pulse_mu);
  if (!p.used || p.q.size() >= 16) return false;
  p.q.emplace_back(dur_us, dur_us + n);
  if (!p.active && p.idx == 0 && !esp_timer_is_active(p.timer)) {  // idle: start, keeping the gap
    int64_t wait = int64_t(p.gap_us) - (esp_timer_get_time() - p.last_end.load());
    esp_timer_start_once(p.timer, uint64_t(wait > 100 ? wait : 100));
  }
  return true;
}

int svc_pulse_done(int h) { return h < 0 || h > 1 ? 0 : s_pulse[h].done.load(); }
bool svc_pulse_busy(int h) { return h >= 0 && h <= 1 && s_pulse[h].active.load(); }

void svc_pulse_close(int h) {
  if (h < 0 || h > 1) return;
  Pulse& p = s_pulse[h];
  esp_timer_handle_t t;
  {
    std::lock_guard<std::mutex> l(s_pulse_mu);
    if (!p.used) return;
    p.used = false;  // a running step sees this and stops taking trains
    p.q.clear();
    t = p.timer;
    p.timer = nullptr;
  }
  esp_timer_stop(t);
  for (int i = 0; i < 50 && p.active; i++) vTaskDelay(pdMS_TO_TICKS(5));  // a train in flight ends by itself
  esp_timer_stop(t);
  esp_timer_delete(t);
  p.active = false;
  p.idx = 0;
  pin_input(p.pin);
  p.pin = -1;
}

// ---- rising-edge timestamps: the ISR only stores the time
namespace {
constexpr int kRing = 64;
struct Edges {
  bool used = false;
  int pin = -1;
  int ignore = -1;  // pulse handle whose own trains are not recorded
  int64_t ring[kRing];
  std::atomic<uint32_t> head{0};
  uint32_t tail = 0;
};
Edges s_edges[2];
bool s_isr_service = false;

void IRAM_ATTR on_rise(void* arg) {
  Edges& e = *static_cast<Edges*>(arg);
  if (e.ignore >= 0 && s_pulse[e.ignore].active.load(std::memory_order_relaxed)) return;
  uint32_t h = e.head.load(std::memory_order_relaxed);
  e.ring[h % kRing] = esp_timer_get_time();
  e.head.store(h + 1, std::memory_order_release);
}
}  // namespace

int svc_edges_open(int pin, int ignore_pulse) {
  if (!svc_pin_usable(pin)) return -1;
  for (int h = 0; h < 2; h++) {
    Edges& e = s_edges[h];
    if (e.used) continue;
    if (!s_isr_service) {
      esp_err_t r = gpio_install_isr_service(0);
      if (r != ESP_OK && r != ESP_ERR_INVALID_STATE) return -1;
      s_isr_service = true;
    }
    e.pin = pin;
    e.ignore = ignore_pulse;
    e.tail = e.head.load();
    // a pin shared with a pulse handle (one pin) stays as that handle set it; otherwise a plain input
    bool shared = ignore_pulse >= 0 && ignore_pulse <= 1 && s_pulse[ignore_pulse].pin == pin;
    if (!shared) pin_input(pin);
    gpio_set_intr_type(gpio_num_t(pin), GPIO_INTR_POSEDGE);
    if (gpio_isr_handler_add(gpio_num_t(pin), on_rise, &e) != ESP_OK) return -1;
    gpio_intr_enable(gpio_num_t(pin));
    e.used = true;
    return h;
  }
  return -1;
}

int svc_edges_read(int h, int64_t* out, int max) {
  if (h < 0 || h > 1 || !s_edges[h].used) return 0;
  Edges& e = s_edges[h];
  uint32_t head = e.head.load(std::memory_order_acquire);
  if (head - e.tail > uint32_t(kRing)) e.tail = head - kRing;  // overrun: keep the newest
  int n = 0;
  for (; e.tail != head && n < max; e.tail++) out[n++] = e.ring[e.tail % kRing];
  return n;
}

void svc_edges_close(int h) {
  if (h < 0 || h > 1 || !s_edges[h].used) return;
  Edges& e = s_edges[h];
  gpio_intr_disable(gpio_num_t(e.pin));
  gpio_isr_handler_remove(gpio_num_t(e.pin));
  e.used = false;
  bool shared = false;
  for (auto& p : s_pulse) shared |= p.used && p.pin == e.pin;
  if (!shared) pin_input(e.pin);
  e.pin = -1;
}

// ---- small helpers
int64_t svc_now_us() { return esp_timer_get_time(); }
void svc_sleep_ms(uint32_t ms) { vTaskDelay(pdMS_TO_TICKS(ms ? ms : 1)); }
void* svc_mutex_new() { return xSemaphoreCreateMutex(); }
void svc_mutex_lock(void* m) {
  if (m) xSemaphoreTake(SemaphoreHandle_t(m), portMAX_DELAY);
}
void svc_mutex_unlock(void* m) {
  if (m) xSemaphoreGive(SemaphoreHandle_t(m));
}
void svc_mutex_free(void* m) {
  if (m) vSemaphoreDelete(SemaphoreHandle_t(m));
}
void svc_print(const char* line) {
  printf("%s\n", line);
  fflush(stdout);
}

// ---- 1.1: memory, HTTPS, base64, JSON (for voice plugins)
#include "esp_heap_caps.h"
#include "listenica/http.h"
#include "mbedtls/base64.h"

void* svc_alloc(size_t n) { return heap_caps_malloc(n ? n : 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
void svc_free(void* p) { heap_caps_free(p); }

int svc_http(const char* method, const char* url, const char* const* headers, int n_headers, const void* body,
             size_t body_len, int timeout_ms, uint8_t** resp, size_t* resp_len) {
  *resp = nullptr;
  *resp_len = 0;
  listenica::Headers h;
  for (int i = 0; i < n_headers * 2; i += 2) h[headers[i]] = headers[i + 1];
  const uint8_t* b = static_cast<const uint8_t*>(body);
  listenica::HttpClient http;
  listenica::HttpResponse r =
      http.request(method, url, h, listenica::Bytes(b, b + body_len), uint32_t(timeout_ms > 0 ? timeout_ms : 15000));
  http.close();
  if (!r.body.empty()) {
    uint8_t* out = static_cast<uint8_t*>(svc_alloc(r.body.size()));
    if (out) {
      memcpy(out, r.body.data(), r.body.size());
      *resp = out;
      *resp_len = r.body.size();
    }
  }
  return r.status;
}

int svc_b64_decode(const char* in, size_t in_len, uint8_t* out, size_t out_max) {
  size_t n = 0;
  if (mbedtls_base64_decode(out, out_max, &n, reinterpret_cast<const unsigned char*>(in), in_len) != 0) return -1;
  return int(n);
}

bool svc_json_longest(const char* d, size_t n, const char* key, size_t* at, size_t* len) {
  std::string pat = std::string("\"") + key + "\"";
  size_t p = 0;
  *len = 0;
  for (;;) {
    const char* f = static_cast<const char*>(memmem(d + p, n - p, pat.data(), pat.size()));
    if (!f) break;
    p = size_t(f - d) + pat.size();
    while (p < n && (d[p] == ' ' || d[p] == ':' || d[p] == '\n' || d[p] == '\r' || d[p] == '\t')) p++;
    if (p >= n || d[p] != '"') continue;
    const char* e = static_cast<const char*>(memchr(d + p + 1, '"', n - p - 1));
    if (!e) break;
    size_t l = size_t(e - d) - p - 1;
    if (l > *len) {
      *at = p + 1;
      *len = l;
    }
    p = size_t(e - d);
  }
  return *len > 0;
}
