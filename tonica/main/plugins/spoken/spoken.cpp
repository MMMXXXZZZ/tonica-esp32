// Spoken Notifications: the voice Tónica speaks with. The firmware keeps the speech engine (what to say,
// stored phrases, mixing over the music); this plugin turns text into audio with a cloud voice.
//
// Providers (each can be left out at build time to measure what it costs, see plugin_sdk/spoken):
//   Gemini            Google's Interactions API, base64 audio inside JSON
//   OpenAI-compatible POST <base>/audio/speech, raw PCM (OpenRouter, Eden AI, LiteLLM, Kokoro-FastAPI...)
//   ElevenLabs        POST /v1/text-to-speech/<voice>?output_format=pcm_24000, raw PCM
//   Custom            your own address, auth header, body template and response type
#include <cstdio>
#include <cstring>
#include <string>

#include "plugin_api.h"

#ifndef SPK_GEMINI
#define SPK_GEMINI 1
#endif
#ifndef SPK_OPENAI
#define SPK_OPENAI 1
#endif
#ifndef SPK_ELEVEN
#define SPK_ELEVEN 1
#endif
#ifndef SPK_CUSTOM
#define SPK_CUSTOM 1
#endif

static const char* const kId = "spoken";
static const tp_host* s_h = nullptr;

// ---- settings
enum { P_GEMINI, P_OPENAI, P_ELEVEN, P_CUSTOM };
static const char* const kProviders[] = {"Gemini", "OpenAI-compatible", "ElevenLabs", "Custom"};
static const char* const kProvHelp[] = {
    "Google AI Studio key. Voices: Kore, Puck, Charon, Aoede... (ai.google.dev, speech generation).",
    "Any service that speaks OpenAI's /audio/speech: OpenRouter (default address), Eden AI "
    "(https://api.edenai.run/v3), or your own LiteLLM, Kokoro-FastAPI or openai-edge-tts.",
    "Voice: the voice ID from your ElevenLabs voice library.",
    "Any other service: describe the request below. {text}, {voice}, {model}, {style} and {key} are "
    "filled in (text and style JSON-escaped)."};
static const char* const kStyleDef[] = {"Waking and authoritative, but respecting multilingual names"};
static const char* const kVoiceDef[] = {"Kore"};
static const char* const kUrlDef[] = {"https://openrouter.ai/api/v1"};
static const char* const kHdrDef[] = {"Authorization"};
static const char* const kHvalDef[] = {"Bearer {key}"};
static const char* const kBodyDef[] = {
    "{\"model\":\"{model}\",\"input\":\"{text}\",\"voice\":\"{voice}\",\"response_format\":\"pcm\"}"};
static const char* const kResp[] = {"Raw audio (16-bit PCM)", "WAV", "JSON with base64 audio"};
static const char* const kJkeyDef[] = {"audio"};

enum { F_PROV, F_KEY, F_VOICE, F_STYLE, F_MODEL, F_URL, F_RATE, F_HDR, F_HVAL, F_BODY, F_RESP, F_JKEY, F_N };
static const tp_field kFields[F_N] = {
    {"prov", "Voice service", TP_ENUM, 0, 0, 3, kProviders, kProvHelp},
    {"key", "API key", TP_SECRET, 0, 0, 300},
    {"voic", "Voice", TP_STRING, 0, 0, 80, kVoiceDef},
    {"styl", "Speaking style (instructions)", TP_STRING, 0, 0, 300, kStyleDef, nullptr, nullptr, TP_STYLE_DEFAULT,
     false, "How it should sound. Not used by ElevenLabs.", "prov=0|1|3"},
    {"modl", "Model", TP_STRING, 0, 0, 80, nullptr, nullptr, nullptr, TP_STYLE_DEFAULT, false,
     "Empty: gemini-3.8-flash-tts (Gemini) or eleven_multilingual_v2 (ElevenLabs). OpenAI-compatible services "
     "need one, e.g. a model ID from OpenRouter's speech models."},
    {"url", "Service address", TP_STRING, 0, 0, 200, kUrlDef, nullptr, nullptr, TP_STYLE_DEFAULT, false,
     "OpenAI-compatible: the base address (…/v1); /audio/speech is added. Custom: the full address.", "prov=1|3"},
    {"rate", "Audio sample rate (Hz)", TP_INT, 24000, 8000, 48000, nullptr, nullptr, nullptr, TP_STYLE_DEFAULT, false,
     "The rate of the raw audio the service returns (often 24000).", "prov=1|3"},
    {"hdr", "Key header name", TP_STRING, 0, 0, 40, kHdrDef, nullptr, nullptr, TP_STYLE_DEFAULT, false, nullptr,
     "prov=3"},
    {"hval", "Key header value", TP_STRING, 0, 0, 120, kHvalDef, nullptr, nullptr, TP_STYLE_DEFAULT, false, nullptr,
     "prov=3"},
    {"body", "Request body (JSON)", TP_STRING, 0, 0, 600, kBodyDef, nullptr, nullptr, TP_STYLE_DEFAULT, false, nullptr,
     "prov=3"},
    {"resp", "The service answers with", TP_ENUM, 0, 0, 2, kResp, nullptr, nullptr, TP_STYLE_DEFAULT, false, nullptr,
     "prov=3"},
    {"jkey", "JSON field with the audio", TP_STRING, 0, 0, 30, kJkeyDef, nullptr, nullptr, TP_STYLE_DEFAULT, false,
     nullptr, "prov=3"},
};

static std::string str(const char* key) {
  char b[640];
  int n = s_h->get_str(kId, key, b, sizeof b);
  return n > 0 ? std::string(b) : std::string();
}

static std::string json_esc(const std::string& s) {
  std::string o;
  for (unsigned char c : s) {
    if (c == '"' || c == '\\') o += '\\', o += char(c);
    else if (c == '\n') o += "\\n";
    else if (c < 0x20) {
      char b[8];
      snprintf(b, sizeof b, "\\u%04x", c);
      o += b;
    } else o += char(c);
  }
  return o;
}

#if SPK_ELEVEN || SPK_CUSTOM
// For a voice or model name inside a URL path or query: everything but unreserved characters as %XX.
static std::string url_enc(const std::string& s) {
  static const char* d = "0123456789ABCDEF";
  std::string o;
  for (unsigned char c : s) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
        c == '.' || c == '~')
      o += char(c);
    else
      o += '%', o += d[c >> 4], o += d[c & 15];
  }
  return o;
}
#endif

#if SPK_CUSTOM
// Built by appending: std::string::replace pulls in a libstdc++ internal the firmware doesn't export.
static std::string fill(const std::string& t, const char* name, const std::string& v) {
  std::string pat = std::string("{") + name + "}", o;
  size_t p = 0;
  for (size_t f = t.find(pat); f != std::string::npos; f = t.find(pat, p)) {
    o.append(t, p, f - p);
    o += v;
    p = f + pat.size();
  }
  o.append(t, p, std::string::npos);
  return o;
}
#endif

static int fail(char* err, int len, const char* why, int st) {
  snprintf(err, size_t(len), "%s", why);
  return st ? st : -1;
}

static int status_error(int st, char* err, int len) {
  if (st == 0) return fail(err, len, "no connection to the voice service", 0);
  if (st == 401 || st == 403) return fail(err, len, "the voice service refused the key", st);
  if (st == 429) return fail(err, len, "the voice service's rate limit was reached", st);
  char b[48];
  snprintf(b, sizeof b, "the voice service returned HTTP %d", st);
  return fail(err, len, b, st);
}

// WAV -> its PCM samples, rate and channel count (the data chunk); false if not a 16-bit PCM WAV.
static bool wav_pcm(const uint8_t* w, size_t n, size_t& off, size_t& len, uint32_t& rate, int& channels) {
  if (n < 12 || memcmp(w, "RIFF", 4) != 0) return false;
  bool fmt_ok = false;
  for (size_t p = 12; p + 8 <= n;) {
    uint32_t sz = w[p + 4] | w[p + 5] << 8 | w[p + 6] << 16 | uint32_t(w[p + 7]) << 24;
    if (memcmp(w + p, "fmt ", 4) == 0 && p + 24 <= n) {
      int format = w[p + 8] | w[p + 9] << 8, bits = w[p + 22] | w[p + 23] << 8;
      channels = w[p + 10] | w[p + 11] << 8;
      rate = w[p + 12] | w[p + 13] << 8 | w[p + 14] << 16 | uint32_t(w[p + 15]) << 24;
      // 1 = PCM, 0xFFFE = extensible (its sub-format is PCM for 16-bit speech services)
      fmt_ok = (format == 1 || format == 0xFFFE) && bits == 16 && (channels == 1 || channels == 2);
    }
    if (memcmp(w + p, "data", 4) == 0) {
      if (!fmt_ok) return false;
      off = p + 8;
      len = sz < n - off ? sz : n - off;
      return true;
    }
    if (sz > n - p - 8) return false;  // a chunk past the end (or a huge size that would wrap): not a usable WAV
    p += 8 + sz + (sz & 1);
  }
  return false;
}

// Audio bytes (raw PCM, or a WAV when `maybe_wav`) -> a new ->alloc'd sample buffer.
static bool to_pcm(const uint8_t* a, size_t n, bool maybe_wav, int16_t** pcm, size_t* samples, uint32_t* rate) {
  size_t off = 0, len = n;
  int ch = 1;
  if (maybe_wav && n >= 4 && memcmp(a, "RIFF", 4) == 0 && !wav_pcm(a, n, off, len, *rate, ch))
    return false;  // a WAV, but not 16-bit PCM: playing it as raw samples would be noise
  *samples = len / 2 / size_t(ch);
  if (!*samples) return false;
  *pcm = static_cast<int16_t*>(s_h->alloc(*samples * 2));
  if (!*pcm) return false;
  if (ch == 1) {
    memcpy(*pcm, a + off, *samples * 2);
  } else {  // stereo -> mono: the average of both channels
    for (size_t i = 0; i < *samples; i++) {
      int16_t l, r;
      memcpy(&l, a + off + i * 4, 2);
      memcpy(&r, a + off + i * 4 + 2, 2);
      (*pcm)[i] = int16_t((int32_t(l) + r) / 2);
    }
  }
  return true;
}

// JSON with base64 audio in `key` -> samples (the decoded audio may itself be a WAV).
static bool b64_pcm(const uint8_t* r, size_t n, const char* key, int16_t** pcm, size_t* samples, uint32_t* rate) {
  size_t at = 0, len = 0;
  if (!s_h->json_longest(reinterpret_cast<const char*>(r), n, key, &at, &len)) return false;
  size_t cap = len / 4 * 3 + 3;
  uint8_t* raw = static_cast<uint8_t*>(s_h->alloc(cap));
  if (!raw) return false;
  int got = s_h->b64_decode(reinterpret_cast<const char*>(r) + at, len, raw, cap);
  bool ok = got > 0 && to_pcm(raw, size_t(got), true, pcm, samples, rate);
  s_h->free(raw);
  return ok;
}

static int speak(const char* text_c, int16_t** pcm, size_t* samples, uint32_t* rate, char* err, int err_len) {
  int prov = s_h->get(kId, "prov");
  std::string key = str("key"), voice = str("voic"), style = str("styl"), model = str("modl"), text = json_esc(text_c);
  std::string url, body;
  const char* hdrs[6];
  int nh = 0;
  std::string auth;
  int resp = 0;  // 0 raw PCM, 1 WAV, 2 JSON + base64
  const char* jkey = "data";
  std::string jkey_s;
  *rate = 24000;
  if (key.empty() && prov != P_CUSTOM) return fail(err, err_len, "no API key set", 401);
  hdrs[nh * 2] = "Content-Type", hdrs[nh * 2 + 1] = "application/json", nh++;
  switch (prov) {
#if SPK_GEMINI
    case P_GEMINI:
      url = std::string("https://generativelanguage.googleapis.com/v1beta/interactions");  // not = "": see fill()
      body = "{\"model\":\"" + json_esc(model.empty() ? "gemini-3.8-flash-tts" : model) +
             "\",\"input\":[{\"type\":\"user_input\",\"content\":[{\"type\":\"text\",\"text\":\"" + text + "\"" +
             (style.empty() ? "" : ",\"annotations\":[{\"type\":\"speech_metadata\",\"style\":\"" + json_esc(style) + "\"}]") +
             "}]}],\"response_format\":{\"type\":\"audio\"},\"generation_config\":{\"speech_config\":[{\"voice\":\"" +
             json_esc(voice) + "\"}]}}";
      hdrs[nh * 2] = "x-goog-api-key", hdrs[nh * 2 + 1] = key.c_str(), nh++;
      resp = 2;
      break;
#endif
#if SPK_OPENAI
    case P_OPENAI: {
      url = str("url");
      while (!url.empty() && url.back() == '/') url.pop_back();
      if (url.size() < 13 || url.compare(url.size() - 13, 13, "/audio/speech") != 0) url += "/audio/speech";
      if (model.empty()) return fail(err, err_len, "set the model for this service", 400);
      body = "{\"model\":\"" + json_esc(model) + "\",\"input\":\"" + text + "\",\"voice\":\"" + json_esc(voice) +
             "\",\"response_format\":\"pcm\"" + (style.empty() ? "" : ",\"instructions\":\"" + json_esc(style) + "\"") + "}";
      auth = "Bearer " + key;
      hdrs[nh * 2] = "Authorization", hdrs[nh * 2 + 1] = auth.c_str(), nh++;
      *rate = uint32_t(s_h->get(kId, "rate"));
      break;
    }
#endif
#if SPK_ELEVEN
    case P_ELEVEN:
      url = "https://api.elevenlabs.io/v1/text-to-speech/" + url_enc(voice) + "?output_format=pcm_24000";
      body = "{\"text\":\"" + text + "\",\"model_id\":\"" + json_esc(model.empty() ? "eleven_multilingual_v2" : model) + "\"}";
      hdrs[nh * 2] = "xi-api-key", hdrs[nh * 2 + 1] = key.c_str(), nh++;
      break;
#endif
#if SPK_CUSTOM
    case P_CUSTOM: {
      url = fill(fill(str("url"), "voice", url_enc(voice)), "model", url_enc(model));
      body = str("body");
      body = fill(fill(fill(fill(fill(body, "text", text), "voice", json_esc(voice)), "model", json_esc(model)),
                       "style", json_esc(style)), "key", json_esc(key));
      std::string hn = str("hdr");
      auth = fill(str("hval"), "key", key);
      if (!hn.empty()) {
        jkey_s = hn;  // keep the header name alive alongside auth
        hdrs[nh * 2] = jkey_s.c_str(), hdrs[nh * 2 + 1] = auth.c_str(), nh++;
      }
      resp = s_h->get(kId, "resp");
      *rate = uint32_t(s_h->get(kId, "rate"));
      break;
    }
#endif
    default:
      return fail(err, err_len, "this voice service isn't included in this build", 400);
  }
  uint8_t* r = nullptr;
  size_t rn = 0;
  int st = s_h->http("POST", url.c_str(), hdrs, nh, body.data(), body.size(), 60000, &r, &rn);
  if (st != 200) {
    status_error(st, err, err_len);
    if (r && rn) {  // the service's own explanation helps most when setting one up
      size_t used = strlen(err), room = size_t(err_len) - used - 1;
      if (room > 4) {
        std::string snip(reinterpret_cast<const char*>(r), rn < 160 ? rn : 160);
        for (char& c : snip)
          if (static_cast<unsigned char>(c) < 0x20) c = ' ';
        snprintf(err + used, room + 1, ": %s", snip.c_str());
      }
    }
    if (r) s_h->free(r);
    return st ? st : -1;
  }
  bool ok;
  if (resp == 2) {
    std::string jk = prov == P_CUSTOM ? str("jkey") : std::string(jkey);
    ok = b64_pcm(r, rn, jk.c_str(), pcm, samples, rate);
  } else {
    ok = to_pcm(r, rn, resp == 1, pcm, samples, rate);
  }
  s_h->free(r);
  if (!ok) return fail(err, err_len, "no usable audio in the voice service's reply", -4);
  return 200;
}

static uint32_t fnv(uint32_t h, const std::string& s) {
  for (unsigned char c : s) h = (h ^ c) * 16777619u;
  return (h ^ 0xff) * 16777619u;
}

static uint32_t voice_hash() {
  uint32_t h = fnv(2166136261u, std::to_string(s_h->get(kId, "prov")));
  for (const char* k : {"voic", "styl", "modl", "url", "body", "hdr"}) h = fnv(h, str(k));
  return h ? h : 1;
}

static bool start(const tp_host* h) {
  s_h = h;
  return true;
}

static const tp_plugin kPlugin = {
    .api = TP_API,
    .id = kId,
    .name = "Spoken Notifications",
    .version = "1",
    .fields = kFields,
    .n_fields = F_N,
    .wants_start_hold = false,
    .start = start,
    .speak = speak,
    .voice_hash = voice_hash,
};

TP_ENTRY(spoken) {
  if (argc < 2) return -1;
  s_h = (const tp_host*)argv[0];
  *(const tp_plugin**)argv[1] = &kPlugin;
  return 0;
}
