// Minimal test registry for the offline unit tests: each file adds tests with TEST(name) { ... CHECK(...); }
// and tests/main.cpp runs them all. A failed CHECK prints its file and line and the run continues.
#pragma once
#include <cstdio>

namespace test {
extern int fails;
using Fn = void (*)();
struct Reg {
  Reg(const char* name, Fn fn);
};
}  // namespace test

#define CHECK(c)                                              \
  do {                                                        \
    if (!(c)) {                                               \
      printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c);     \
      test::fails++;                                          \
    }                                                         \
  } while (0)

#define TEST(name)                                      \
  static void name();                                   \
  static const test::Reg test_reg_##name(#name, name);  \
  static void name()
