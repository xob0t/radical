/* libnx NROs use statically linked bindings. Fail the runtime's optional
 * NativeLibrary fallback cleanly when no registered resolver matches. */
#pragma once
#define RTLD_LAZY 1
#define RTLD_LOCAL 0
static inline void *dlopen(const char *path, int mode) {
    (void)path;
    (void)mode;
    return 0;
}
static inline void *dlsym(void *handle, const char *name) {
    (void)handle;
    (void)name;
    return 0;
}
static inline int dlclose(void *handle) {
    (void)handle;
    return -1;
}
