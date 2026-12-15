// Firmware services for plugins (exposed through tp_host): pins, pulse trains, edge timestamps, locks.
#pragma once
#include <cstddef>
#include <cstdint>

bool svc_pin_usable(int pin);
// Pulse trains on a pin (alternating high/low durations in us, high first). release_between: the pin
// is an input between trains (one-pin wiring); gap_us: the least time between trains.
int svc_pulse_open(int pin, bool release_between, uint32_t gap_us);  // handle, or -1
bool svc_pulse_send(int h, const uint32_t* dur_us, int n);           // queued (false: full or bad)
int svc_pulse_done(int h);                                            // trains finished since open
bool svc_pulse_busy(int h);
void svc_pulse_close(int h);
// Rising-edge timestamps (esp_timer us). ignore_pulse: a pulse handle whose own trains aren't recorded.
int svc_edges_open(int pin, int ignore_pulse);
int svc_edges_read(int h, int64_t* out, int max);
void svc_edges_close(int h);
int64_t svc_now_us();
void svc_sleep_ms(uint32_t ms);
void* svc_mutex_new();
void svc_mutex_lock(void* m);
void svc_mutex_unlock(void* m);
void svc_mutex_free(void* m);
void svc_print(const char* line);
// 1.1
void* svc_alloc(size_t n);
void svc_free(void* p);
int svc_http(const char* method, const char* url, const char* const* headers, int n_headers, const void* body,
             size_t body_len, int timeout_ms, uint8_t** resp, size_t* resp_len);
int svc_b64_decode(const char* in, size_t in_len, uint8_t* out, size_t out_max);
bool svc_json_longest(const char* json, size_t len, const char* key, size_t* at, size_t* n);
