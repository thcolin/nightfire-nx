/* Desktop POSIX glue (macOS, Linux): the executable's folder and exec. */
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#include "nightfire.h"

static char s_cache[PATH_MAX + 8] = "cache";

void nf_platform_init(int argc, char **argv, char *exe_dir, size_t cap)
{
    char path[PATH_MAX], real[PATH_MAX], *slash;
#ifdef __APPLE__
    uint32_t n = sizeof path;
    if (_NSGetExecutablePath(path, &n) != 0)
#else
    ssize_t n = readlink("/proc/self/exe", path, sizeof path - 1);
    if (n > 0)
        path[n] = 0;
    else
#endif
        snprintf(path, sizeof path, "%s", argc > 0 ? argv[0] : ".");
    if (realpath(path, real) && (slash = strrchr(real, '/')) != NULL) {
        *slash = 0;
        snprintf(exe_dir, cap, "%s", real);
    }
    snprintf(s_cache, sizeof s_cache, "%s/cache", exe_dir);
}

const char *nf_cache_dir(void)
{
    return s_cache;
}

void nf_platform_exec(const char *prog)
{
    char *args[] = { (char *)prog, NULL };
    execv(prog, args);
}
