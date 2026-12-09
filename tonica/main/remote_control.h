#pragma once
// LAN remote control: any client on the network (a Zigbee dial, a home-automation hub, a script)
// sends the button's gestures and gets the outcome back, to show it on its own LEDs or log it:
//   POST /remote/cmd          (Content-Type: application/json) {"id":"<=32 chars","gesture":"toggle|next|prev|whats|like|vol", "delta":-10..10,
//                             "first_press_ago_ms":n} -> {"id","result":"done|pending|ok|fail|busy","reason"?,"state"}
//   GET  /remote/cmd?id=<id>  the stored result (poll while "pending")
//   GET  /remote/state        {"ready","active","playing","volume","role","track","artist","ver"}
// The gestures run the button's ButtonActions (the Sinfónica-aware set) on a worker task, with the
// same LED effects as a local press; httpd only queues and replies. The last 8 ids keep their results,
// so a retried POST never acts twice. No token: these are the button's guest-level gestures.
// Off by default: the owner turns it on in the setup page ("Let other devices control Tónica").
#include <functional>
#include <string>
#include "button.h"
#include "esp_http_server.h"

struct RemoteState {
  bool ready = false, active = false, playing = false;
  int volume = -1;          // 0..100, -1 unknown
  const char* role = "solo";  // solo / leader / follower
  std::string track, artist;
};

struct RemoteHooks {
  ButtonActions actions;                   // the same set button_start() gets
  std::function<bool()> enabled;           // the setup page's switch (off: 403 "disabled")
  std::function<bool()> ready;             // logged in and Connect up (or following a leader)
  std::function<bool()> notifications_on;  // to tell notifications_off from nothing playing
  std::function<RemoteState()> state;
};

void remote_control_start(httpd_handle_t srv, RemoteHooks hooks);
