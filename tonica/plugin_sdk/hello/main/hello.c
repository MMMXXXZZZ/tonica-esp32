// Loadable-plugin spike: the firmware calls main() with argv[0] = the host table and argv[1] = where
// to put this plugin's descriptor. It may only call the firmware through the host table.
#include "plugin_api.h"

static const tp_host* s_host;

static bool start(const tp_host* h) {
  h->log("hello: started from a loaded file");
  return true;
}

static const tp_plugin kPlugin = {.api = TP_API, .id = "hello", .name = "Hello", .version = "1", .start = start};

int main(int argc, char* argv[]) {
  if (argc < 2) return -1;
  s_host = (const tp_host*)argv[0];
  *(const tp_plugin**)argv[1] = &kPlugin;
  s_host->log("hello: main() ran");
  return 0;
}
