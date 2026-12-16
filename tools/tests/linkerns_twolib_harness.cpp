// Host harness, the device's shape (S24 test88, Exynos 2400, imported RADV_Xclipse, 11-23):
// two shared libraries each link their own copy of the static linkernsbypass library.
//   libtwolib_driver.so = libdroiddeckwayland.so's adrenotools (driver.cpp): resolves through load_status.
//   libtwolib_hook.so   = libhook_impl.so (the real hook_impl.cpp): its first linkernsbypass call is
//                         android_get_exported_namespace from hook_android_load_sphal_library.
// The hook's copy must resolve on its own first use (or fail closed), never call address 0.
// The libdl internals are faked in this executable: a fake 'dlopen' whose first word is an aarch64 BL
// to a loader stub (what resolve_linker_symbols decodes), and the __loader_* entry points.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <dlfcn.h>
#include <android/dlext.h>
#include "hook_impl_params.h"

#if !defined(__x86_64__) || !defined(__linux__)
#error x86_64 Linux host only (the fake dlopen below is x86_64 code)
#endif

extern "C" void *twolib_fake_loader_dlopen(const char *, int, const void *);
asm(R"(
    .text
    .globl dlopen
    .type dlopen, @function
    .p2align 4
dlopen:
    .long 0x94000004      /* aarch64 'bl #16': resolve_linker_symbols' __loader_dlopen target = dlopen + 16 */
    .long 0, 0, 0
    jmp twolib_fake_loader_dlopen
    .size dlopen, . - dlopen
)");

using dlopen_t = void *(*)(const char *, int);
static dlopen_t real_dlopen;
static int api_level_calls, loader_dlopen_calls, exported_ns_calls;
static std::string hook_so;

extern "C" int android_get_device_api_level() {
    api_level_calls++;
    const char *api{getenv("TWOLIB_API")};
    return api ? atoi(api) : 30;
}

extern "C" void *twolib_fake_loader_dlopen(const char *name, int, const void *) {
    loader_dlopen_calls++;
    if (!strcmp(name, "ld-android.so") || !strcmp(name, "libdl_android.so"))
        return real_dlopen(nullptr, RTLD_NOW); // dlsym then finds the __loader_* below
    return nullptr;
}

#define FAKE_NS(v) reinterpret_cast<android_namespace_t *>(v)
extern "C" bool __loader_android_link_namespaces_all_libs(android_namespace_t *, android_namespace_t *) { return true; }
extern "C" bool __loader_android_link_namespaces(android_namespace_t *, android_namespace_t *, const char *) { return true; }
extern "C" android_namespace_t *__loader_android_create_namespace(const char *, const char *, const char *, uint64_t,
                                                                 const char *, android_namespace_t *, const void *) {
    return FAKE_NS(0x6000);
}
extern "C" android_namespace_t *__loader_android_get_exported_namespace(const char *name) {
    exported_ns_calls++;
    return !strcmp(name, "sphal") ? FAKE_NS(0x5000) : nullptr;
}

static void *const CUSTOM_DRIVER{reinterpret_cast<void *>(0x7000)};
extern "C" void *android_dlopen_ext(const char *filename, int, const android_dlextinfo *info) {
    std::printf("android_dlopen_ext: %s ns=%p\n", filename, info ? (void *)info->library_namespace : nullptr);
    if (!strcmp(filename, "libhook_impl.so"))
        return real_dlopen(hook_so.c_str(), RTLD_NOW | RTLD_NOLOAD);
    if (!strcmp(filename, "vulkan.radeon.so"))
        return CUSTOM_DRIVER;
    return nullptr;
}

static int fails;
#define CHECK(c, msg) do { if (!(c)) { std::printf("FAIL: %s\n", msg); fails++; } else std::printf("ok: %s\n", msg); } while (0)

int main(int argc, char **argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    if (argc != 3) { std::printf("usage: %s libtwolib_driver.so libtwolib_hook.so\n", argv[0]); return 2; }
    real_dlopen = reinterpret_cast<dlopen_t>(dlsym(RTLD_NEXT, "dlopen"));
    hook_so = argv[2];
    bool resolvable{!getenv("TWOLIB_API") || atoi(getenv("TWOLIB_API")) >= 28};

    void *drv{real_dlopen(argv[1], RTLD_NOW | RTLD_LOCAL)};
    void *hook{real_dlopen(argv[2], RTLD_NOW | RTLD_LOCAL)};
    if (!drv || !hook) { std::printf("FAIL: dlopen: %s\n", dlerror()); return 2; }
    CHECK(api_level_calls == 0, "nothing resolved while the two libraries load (no load-time constructor)");

    auto driverOpen{reinterpret_cast<bool (*)()>(dlsym(drv, "twolib_driver_open"))};
    CHECK(driverOpen() == resolvable, "the driver library's own copy resolves through load_status");
    int loaderCallsAfterDriver{loader_dlopen_calls};

    auto initHookParam{reinterpret_cast<void (*)(const void *)>(dlsym(hook, "init_hook_param"))};
    auto loadSphal{reinterpret_cast<void *(*)(const char *, int)>(dlsym(hook, "hook_android_load_sphal_library"))};
    initHookParam(new HookImplParams(ADRENOTOOLS_DRIVER_CUSTOM, "/drv/temp", "/hook", "/drv/", "vulkan.radeon.so", nullptr, nullptr));

    std::printf("calling hook_android_load_sphal_library through the hook library's own, never-used copy\n");
    void *handle{loadSphal("vulkan.samsung.so", RTLD_NOW)};
    std::printf("returned %p\n", handle);
    if (resolvable) {
        CHECK(loader_dlopen_calls > loaderCallsAfterDriver, "the hook library's copy resolved itself on first use");
        CHECK(exported_ns_calls == 1, "the 'sphal' exported namespace was asked for once");
        CHECK(handle == CUSTOM_DRIVER, "the custom driver is loaded through hook_android_dlopen_ext");
    } else {
        CHECK(handle == nullptr, "fails closed (nullptr) when the linker symbols cannot be resolved");
        CHECK(exported_ns_calls == 0, "no exported namespace call without the resolved symbol");
    }
    if (fails) { std::printf("FAILED %d\n", fails); return 1; }
    std::printf("OK: linkerns_twolib\n");
    return 0;
}
