// Host stand-in for libdroiddeckwayland.so's adrenotools part (driver.cpp): its own copy of
// linkernsbypass (linked with --exclude-libs like the real one), resolved by load_status.
#include <android_linker_ns.h>

extern "C" __attribute__((visibility("default"))) bool twolib_driver_open() {
    if (!linkernsbypass_load_status())
        return false;
    auto hookNs{android_create_namespace("adrenotools-libvulkan", "/hook", nullptr, ANDROID_NAMESPACE_TYPE_SHARED, nullptr, nullptr)};
    return hookNs && linkernsbypass_link_namespace_to_default_all_libs(hookNs);
}
