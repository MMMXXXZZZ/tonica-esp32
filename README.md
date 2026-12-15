<h1 align="center"><img width="923" height="522" alt="tonica_banner" src="https://github.com/MMMXXXZZZ/tonica-esp32/raw/main/tonica_banner.svg" /></h1>

<p align="center">
<a href="https://tonica.m44.cl"><strong>Install</strong> (latest)</a> •
<a href="https://github.com/MMMXXXZZZ/tonica-esp32/issues"><strong>Report a bug</strong></a> •
<a href="https://tonica.m44.cl/licenses.txt"><strong>Licenses</strong></a>
</p>

<p align="center">
A Spotify Connect solution for the ESP32-S3, member of the <strong>Listenica</strong> family.
</p>

<p align="center">
<a href="https://github.com/MMMXXXZZZ/tonica-esp32/actions/workflows/tonica-esp32.yml"><img src="https://github.com/MMMXXXZZZ/tonica-esp32/actions/workflows/tonica-esp32.yml/badge.svg" alt="Tónica ESP32-S3 build"></a>
<a href="https://github.com/MMMXXXZZZ/tonica-esp32/actions/workflows/listenica-windows.yml"><img src="https://github.com/MMMXXXZZZ/tonica-esp32/actions/workflows/listenica-windows.yml/badge.svg" alt="Listenica Windows build"></a>
<a href="https://github.com/MMMXXXZZZ/tonica-esp32/actions/workflows/listenica-macos.yml"><img src="https://github.com/MMMXXXZZZ/tonica-esp32/actions/workflows/listenica-macos.yml/badge.svg" alt="Listenica macOS build"></a>
</p>

## About

Tónica is a clean-room Spotify Connect receiver modelled on [librespot](https://github.com/librespot-org/librespot).
It runs entirely on the board (no Pi or PC in the audio path), shows up in the Spotify app like any Connect
speaker, logs in with your own Premium account and plays through a USB-C audio adapter (or an I2S DAC).

- **Listenica**: Shared protocol and player core. Also an executable to test network's multi-room capabilities
- **Tónica**: ESP32-S3 speaker, self-sufficient
- **Sinfónica**: Multi-speaker Tónica mode, automatic discovery and sync

## Features

- Gapless, queues, autoplay, Jams, "Like" song.
- Decoding 'Very High' 320 kbps on ESP32-S3 at ~6.3x.
- Install via [browser](https://tonica.m44.cl) on USB, configure via LAN address (tonica-xxxxxx.local).
- *NEW:* Install plugins via the built-in system.
  - Spoken Notifications ("What's Playing?") with Gemini, ElevenLabs, OpenAI, and compatible providers.
- Attached to your Spotify Premium account. Share the speaker or restrict it to deny guests.
- BOOT button on the ESP-32 board acts as main control (playback, "what's playing", volume, hotspot setup, Sinfónica multiroom).
- Automatic updates, LED status, auto-recovery and rollback on update errors.

## Plugins

| Plugin | What it does |
|---|---|
| Spoken Notifications | Reads notifications aloud using TTS providers |
| JVC Compu Link | Control your JVC amp via CompuLink |

## Hardware

- YD-ESP32-S3 N16R8 (16 MB flash, 8 MB octal PSRAM). Flash through the **COM** (CH343) USB-C port; power it from a
  5 V / 1 A wall adapter for listening (PC USB power crackles).
- Audio: a USB-C audio adapter on the native **USB** port (bridge the board's **USB-OTG** pads), or an I2S DAC
  (PCM5102A / MAX98357A: BCK=GPIO5, WS=GPIO6, DIN=GPIO7; pins in `settings.conf`).
- The RGB LED needs the board's **RGB** solder jumper bridged.

## Building

```powershell
tonica\build.ps1                              # build (applies tonica\settings.conf first)
tonica\build.ps1 flash COM5                   # first flash over USB
# if you didn't add Wi-Fi creds, join "Tónica-Setup-xxxx" hotspot to set up, then sign in to
# Spotify with the code shown
```

On LAN the board serves `/status`, `/log` and `/events` (event history), plus `/ota` (token-protected).
`secrets/` holds OAuth tokens, reusable credentials, the device id and the OTA token.

### Settings page on the home network

`http://tonica-xxxxxx.local/setup` shows the same settings page as the setup hotspot. It is locked: press
**Unlock**, then hold Tónica's button while its light breathes blue, until the light goes off. That browser
stays unlocked for 30 days (at most 4 browsers; changing the owner signs them all out) or until you press
**Lock settings on this device**. Only one unlock can wait at a time: a second request cancels both.
Changing the owner still needs the hotspot or USB. The page is plain HTTP, so on a network you don't trust,
type API keys on the hotspot instead.

### Plugins

Optional extras that load from flash at boot (into PSRAM), so they cost nothing unless installed. On the
setup page (home network), **Plugins ›** opens the marketplace: *Available* lists the catalog
(`https://tonica.m44.cl/plugins/index.json`), *Installed* offers Update and Uninstall. Installing writes the
plugin while nothing plays, then Tónica restarts; switch it on with its card on the setup page. Room for 20
plugins of up to 128 KB, at most 8 installed.

Plugins signed by Tónica install directly. Any other plugin is native code with full control of the speaker
(including saved keys and the Wi-Fi password): installing one asks you to hold Tónica's button until its
light goes off. A plugin that crashes the board is switched off at the next boot. A manifest is a JSON file:
`{"api": 65537, "id": "[a-z0-9_]{1,9}", "name": "...", "version": "1.2", "file": "x.elf", "sha256": "..."}`
(`file` relative to the manifest; plus `"sig"` for Tónica's own). Build plugins with ESP-IDF from
`tonica/plugin_sdk/` (examples: `hello`, `compulink`, `spoken`); the interface is
`tonica/main/plugins/plugin_api.h`.

Serial console: `plugin` (list), `plugin catalog <url>|default`, `plugin uninstall <id>`.

### Spoken Notifications plugin

Tónica says what's playing (4 presses), announces guests, autoplay and Wi-Fi problems. Choose a service and
paste its API key in the plugin's settings: Gemini, an OpenAI-compatible `/audio/speech` service (default
OpenRouter), ElevenLabs, or a custom request with `{text}`, `{voice}`, `{model}`, `{style}` and `{key}`
placeholders. **Preview on speaker** shows the service's answer. Fixed phrases are rendered once and kept in
flash. Speakers that used the built-in Gemini voice before 0.5.0 get this plugin installed and switched on
by themselves, with the same key.

### Remote control API

Other devices on the LAN (a Zigbee dial, a home-automation hub, a script) can send the button's
short gestures and learn what happened, e.g. to show it on their own LEDs. It is off until the owner ticks
"Let other devices control Tónica" on the setup page (while off, `/remote/*` answers 403
`{"reason":"disabled"}`). Find the speaker by mDNS `_listenica._tcp` with TXT `role=tonica`. A follower in a Sinfónica group forwards to its leader.
There is no token: these are the gestures anyone at the speaker could make. The POST needs
`Content-Type: application/json`, so a web page open on the LAN can't send them cross-origin.

`POST /remote/cmd` `{"id":"<client id, ≤ 32 chars>","gesture":"toggle"}` replies at once:
`{"id":…,"result":…,"reason":…,"state":{…}}`.

| gesture | action | extra field |
| --- | --- | --- |
| `toggle` | pause/resume; idle: take over a playing device, resume, or play the preset | |
| `next` / `prev` | skip | `first_press_ago_ms` (`prev` within 3 s goes back a song) |
| `whats` | speak the current track (notifications on) | |
| `like` | Like the current track | |
| `vol` | volume step | `delta`: -10..10 percent points |

`result`: `done`, `pending` (poll `GET /remote/cmd?id=<id>` until it changes), `ok` (a pending
action succeeded), `fail` with `reason` (`no_session`, `nothing_to_play`, `no_audio`, `like_failed`,
`notifications_off`, `not_ready`, `bad_request`), or `busy` (an earlier gesture is still running;
this one was dropped). Use a new `id` per gesture and the same one for retries: the last 8 ids keep
their result, so a retry never acts twice. `GET /remote/state` returns the `state` object alone:
`ready`, `active`, `playing`, `volume` (0–100), `role` (`solo`/`leader`/`follower`), `track`,
`artist`, `ver`.

### JVC Compu Link plugin

For JVC amplifiers and receivers with a Compu Link jack (3.5 mm mono, tested on an RX-777V). When music
starts, Tónica powers the amplifier on, switches it to Tónica's input and holds the audio until it has
warmed up, so nothing is cut off. If someone switches the amplifier to another source, Spotify pauses.
After the idle time it powers the amplifier off again, but only if Tónica switched it on and nobody
picked another source since. Install it from the marketplace, then switch it on and set it up with its card
on the setup page.

Wiring, two pins (within the ESP32's limits):

```
GPIO8 ──►|── 1k ──┬── tip        diode: 1N5817 or BAT85, stripe toward the 1k
                  │
tip ── 22k ──┬── GPIO9
             33k
GND ─────────┴────────── sleeve
```

One pin (`GPIO8 ── 1k ── tip`, sleeve to GND) also works, but the amplifier's 5 V then exceeds the ESP32's
3.6 V input limit whenever it sends. Tape 2 on these amplifiers is a tape-monitor switch Tónica can't
operate: select it on the amplifier yourself. With "Let other devices control Tónica" on,
`POST /remote/compulink?cmd=power_on|power_off|input|volume_up|volume_down|mute` (or `?send=<hex>,…`,
at most 8 words; `Content-Type: application/json`) sends words to the amplifier; Tónica keeps track of
them, so they never trigger the switch-away pause. Serial console: `plugin compulink send <hex>…`,
`plugin compulink listen on|off`, `plugin compulink status`.

### Update endpoint

Opening `http://tonica-xxxxxx.local/update` in a browser (or `GET`/`POST /update`) checks GitHub for
the latest official release and installs it if it is newer than the running firmware, also on
development builds and with automatic updates turned off; the page follows the check and the restart.
`?check` only checks; `?status` starts nothing. No token: the image must carry the release signature,
so nothing but an official release can be installed. It runs only while the speaker is idle, at most
once a minute. JSON clients (`Accept: application/json`, or any POST) get `202 {"started":true,…}` or
`409` with `reason` `running`, `busy` or `cooldown`, plus `running`, `current` and the `last` result.

## Licences

Tónica and Listenica are MIT-licensed ([`LICENSE`](LICENSE)). Third-party software in the firmware and the host, with its licences: [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) (full texts in [`licenses/`](licenses/)).