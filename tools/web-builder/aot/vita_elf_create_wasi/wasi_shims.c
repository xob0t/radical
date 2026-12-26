/* Clean-room MIT WASI compatibility shims for building vitasdk/vita-toolchain's
 * vita-elf-create against BSD elftoolchain libelf and MIT libyaml with wasi-sdk.
 * Zero GPL/LGPL dependencies.
 */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

void vwarnx(const char *fmt, va_list ap) {
    fprintf(stderr, "vita-elf-create: ");
    if (fmt) vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
}

void vwarn(const char *fmt, va_list ap) {
    int e = errno;
    fprintf(stderr, "vita-elf-create: ");
    if (fmt) {
        vfprintf(stderr, fmt, ap);
        fprintf(stderr, ": ");
    }
    fprintf(stderr, "%s\n", strerror(e));
}

void warnx(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vwarnx(fmt, ap);
    va_end(ap);
}

void warn(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vwarn(fmt, ap);
    va_end(ap);
}

void verrx(int eval, const char *fmt, va_list ap) {
    vwarnx(fmt, ap);
    exit(eval);
}

void verr(int eval, const char *fmt, va_list ap) {
    vwarn(fmt, ap);
    exit(eval);
}

void errx(int eval, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    verrx(eval, fmt, ap);
    va_end(ap);
}

void err(int eval, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    verr(eval, fmt, ap);
    va_end(ap);
}

/* vita-elf.c uses anonymous mmap solely as a zero-initialized segment buffer and checks
 * `if (vaddr == NULL)` on failure (matching its Windows `#define mmap(...) malloc(size)`).
 * BSD elftoolchain libelf uses fd-backed mmap and checks `== MAP_FAILED` to fall back to read().
 */
void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t offset) {
    (void)addr;
    (void)prot;
    (void)offset;
    if ((flags & MAP_ANON) && fd == -1) {
        void *p = calloc(1, len ? len : 1);
        if (!p) {
            errno = ENOMEM;
            return NULL;
        }
        return p;
    }
    errno = ENOSYS;
    return MAP_FAILED;
}

int munmap(void *addr, size_t len) {
    (void)len;
    if (!addr || addr == MAP_FAILED)
        return 0;
    free(addr);
    return 0;
}
