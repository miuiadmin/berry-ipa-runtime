// 宿主 libc / libm 安全回退解析器：仅对 ABI 与 Darwin 兼容的标准 C / 数学函数回退到宿主 dlsym
#include "bir/objc.h"

#include <dlfcn.h>
#include <string.h>

namespace {

bool is_safe_libc_fallback_name(const char* s) {
    static const char* const kSafeNames[] = {
        // time
        "time", "clock", "difftime", "mktime", "localtime", "localtime_r", "gmtime", "gmtime_r",
        "asctime", "asctime_r", "ctime", "ctime_r", "strftime", "tzset",
        // random
        "rand", "srand", "random", "srandom", "srand48", "drand48", "lrand48", "mrand48", "lrand48_r",
        // stdlib / strings
        "atoi", "atol", "atoll", "atof", "strtol", "strtoul", "strtoll", "strtoull", "strtod", "strtof",
        "strtold", "abs", "labs", "llabs", "div", "ldiv", "lldiv", "qsort", "bsearch", "putenv",
        "posix_memalign", "aligned_alloc", "valloc", "reallocarray", "malloc_usable_size",
        "strcpy", "strncpy", "strcat", "strncat", "strncmp", "strcasecmp", "strncasecmp",
        "strchr", "strrchr", "strstr", "strcasestr", "strspn", "strcspn", "strpbrk", "strtok",
        "strtok_r", "strsep", "strdup", "strndup", "strnlen", "memchr", "memrchr", "memcmp", "memmove",
        "memmem", "memccpy", "bcmp", "index", "rindex", "strerror", "strerror_r",
        "wcslen", "wcscmp", "wcsncmp", "wmemchr", "wmemcpy", "wmemset", "wcsstr", "wcscpy", "wcscat",
        "mbtowc", "wctomb", "mbstowcs", "wcstombs",
        // stdio
        "fprintf", "sprintf", "snprintf", "vprintf", "vfprintf", "vsprintf", "vsnprintf", "vasprintf",
        "asprintf", "sscanf", "vsscanf", "fdopen", "freopen", "fclose", "fflush", "fread", "fwrite",
        "fseek", "ftell", "fseeko", "ftello", "rewind", "fgetc", "getc", "getchar", "fgets", "fputc",
        "putc", "putchar", "fputs", "ungetc", "feof", "ferror", "clearerr", "fileno", "setvbuf",
        "setbuf", "perror", "remove", "tmpfile", "tmpnam",
        // math
        "acos", "acosf", "acosh", "asin", "asinf", "asinh", "atan", "atanf", "atan2", "atan2f", "atanh",
        "cbrt", "ceil", "ceilf", "copysign", "copysignf", "cos", "cosf", "cosh", "coshf", "erf", "erfc",
        "exp", "exp2", "expf", "expm1", "fabs", "fabsf", "fdim", "floor", "floorf", "fma", "fmaf",
        "fmax", "fmaxf", "fmin", "fminf", "fmod", "fmodf", "frexp", "hypot", "hypotf", "ilogb", "ldexp",
        "lgamma", "llrint", "llround", "log", "log10", "log10f", "log1p", "log2", "logb", "logf",
        "lrint", "lround", "modf", "nextafter", "nexttoward", "pow", "powf", "remainder", "remquo",
        "rint", "round", "roundf", "scalbln", "scalbn", "scalbnf", "sin", "sinf", "sinh", "sinhf",
        "sqrt", "sqrtf", "tan", "tanf", "tanh", "tanhf", "tgamma", "trunc", "truncf",
        // misc POSIX
        "sleep", "nanosleep", "fsync", "ftruncate", "pread", "pwrite", "lseek", "dup", "dup2", "pipe",
        "getpagesize", "getuid", "geteuid", "getgid", "getegid", "getppid", "umask", "isatty",
    };
    for (const char* n : kSafeNames) {
        if (strcmp(s, n) == 0) return true;
    }
    return false;
}

} // namespace

extern "C" void* bir_resolve_host_libc_symbol(const char* s) {
    if (!s || !s[0]) return nullptr;
    if (!is_safe_libc_fallback_name(s)) return nullptr;
    return dlsym(RTLD_DEFAULT, s);
}
