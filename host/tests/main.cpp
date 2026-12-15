// Runs every TEST() registered by the files in host/tests/. Usage: unit_tests [name-substring]
#include <cstring>
#include <vector>
#include "test.h"

namespace test {
int fails = 0;
namespace {
struct Entry {
  const char* name;
  Fn fn;
};
std::vector<Entry>& registry() {  // function-local: safe whatever order the files initialise in
  static std::vector<Entry> r;
  return r;
}
}  // namespace
Reg::Reg(const char* name, Fn fn) { registry().push_back({name, fn}); }
}  // namespace test

int main(int argc, char** argv) {
  const char* only = argc > 1 ? argv[1] : nullptr;
  int ran = 0;
  for (const auto& t : test::registry()) {
    if (only && !strstr(t.name, only)) continue;
    int before = test::fails;
    t.fn();
    ran++;
    if (test::fails != before) printf("  in %s\n", t.name);
  }
  printf(test::fails ? "%d FAILURE(S) in %d tests\n" : "all unit tests passed (%d tests)\n",
         test::fails ? test::fails : ran, ran);
  return test::fails ? 1 : 0;
}
