#ifndef SPICE_CTX_FILE_PATH_H
#define SPICE_CTX_FILE_PATH_H

#define SCTX_PATH_CAP 4096

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <errno.h>
#include <windows.h>

/* Keep UTF-8 in the runtime. A UTF-16 path needs at most one code unit
 * per UTF-8 byte, including the terminating NUL. */
static inline int sctx_wide_path(const char *path, wchar_t wide[SCTX_PATH_CAP]) {
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, SCTX_PATH_CAP))
        return 1;
    DWORD error = GetLastError();
    errno = error == ERROR_INSUFFICIENT_BUFFER ? ENAMETOOLONG : EILSEQ;
    SetLastError(error);
    return 0;
}
#endif

#endif
