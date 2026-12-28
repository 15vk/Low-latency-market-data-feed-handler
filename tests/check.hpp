// check.hpp - a CHECK macro that stays on in every build type (assert() vanishes under -DNDEBUG).
#pragma once
#include <cstdio>
#include <cstdlib>
static int g_failures = 0;
#define CHECK(...) do { if (!(__VA_ARGS__)) { std::fprintf(stderr, "  CHECK FAILED %s:%d: %s\n", __FILE__, __LINE__, #__VA_ARGS__); ++g_failures; } } while (0)
#define RUN(fn) do { int before = g_failures; std::printf("  %-52s", #fn); std::fflush(stdout); fn(); std::printf("%s\n", g_failures == before ? "ok" : "FAILED"); } while (0)
#define FINISH(name) do { std::printf("%s: %s\n", name, g_failures ? "FAILED" : "all tests passed"); return g_failures ? 1 : 0; } while (0)
