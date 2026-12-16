// Host harness: linkernsbypass resolves the linker's hidden symbols only when asked
// (a player's Pixel 8 on an Android beta died with SIGILL in that resolve while the
// wayland library loaded, on a Mali phone that never uses a custom driver).
#include <cstdio>
#include <dlfcn.h>
#include <android/dlext.h>
#include "android_linker_ns.h"

static int api_level_calls;
extern "C" int android_get_device_api_level() { return ++api_level_calls, 27; }
extern "C" void *android_dlopen_ext(const char *, int, const android_dlextinfo *) { return nullptr; }

static int fails;
#define CHECK(c, msg) do { if (!(c)) { std::printf("FAIL: %s\n", msg); fails++; } else std::printf("ok: %s\n", msg); } while (0)

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    CHECK(api_level_calls == 0, "nothing resolved while the library loads (no load-time constructor)");
    CHECK(!linkernsbypass_load_status(), "API < 28: not loaded");
    CHECK(api_level_calls == 1, "first status query resolves once");
    linkernsbypass_load_status();
    CHECK(api_level_calls == 1, "second status query does not resolve again");
    CHECK(android_create_namespace("x", nullptr, nullptr, ANDROID_NAMESPACE_TYPE_SHARED, nullptr, nullptr) == nullptr,
          "create_namespace without the linker symbols returns null (no call through null)");
    CHECK(android_create_namespace_escape("x", nullptr, nullptr, ANDROID_NAMESPACE_TYPE_SHARED, nullptr, nullptr) == nullptr,
          "create_namespace_escape without the linker symbols returns null");
    if (fails) { std::printf("FAILED %d\n", fails); return 1; }
    std::printf("OK: linkerns_lazy\n");
    return 0;
}
