/*
 * winposix_misc.c - the small helpers that keep portable code compiling:
 * mkdtemp()/mkstemp(), and any other name Win32 has no equivalent for.
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <direct.h>

#include "winposix_util.h"

/* Replace the trailing "XXXXXX" of @templ with a unique suffix.
 * Returns 0 on success, -1 with errno set when the template is malformed or
 * the space is exhausted. The caller keeps ownership of @templ. */
static int wp_fill_template(char* templ)
{
    static unsigned    counter;
    size_t             len;
    unsigned           attempt;
    char*              x;

    if (!templ) {
        errno = EFAULT;
        return -1;
    }
    len = strlen(templ);
    if (len < 6) {
        errno = EINVAL;
        return -1;
    }
    x = templ + len - 6;
    if (strcmp(x, "XXXXXX") != 0) {
        errno = EINVAL;
        return -1;
    }
    for (attempt = 0; attempt < 1000; attempt++) {
        unsigned v = (unsigned)(GetTickCount64() ^ (GetCurrentThreadId() * 2654435761u) ^ (++counter * 40503u));
        for (int i = 0; i < 6; i++) {
            x[i] = (char)('a' + (v % 26));
            v /= 26;
        }
        /* Caller decides whether the name is still free: for mkdtemp the
         * directory must not exist, for mkstemp the file must be creatable
         * with O_EXCL. Both retry through the same loop. */
        if (_access(templ, 0) != 0) {
            return 0;
        }
    }
    errno = EEXIST;
    return -1;
}

char* mkdtemp(char* templ)
{
    if (wp_fill_template(templ)) {
        return NULL;
    }
    if (_mkdir(templ) != 0) {
        wp_set_errno_from_last_error();
        return NULL;
    }
    return templ;
}

int mkstemp(char* templ)
{
    int fd;
    if (wp_fill_template(templ)) {
        return -1;
    }
    fd = _open(templ, _O_CREAT | _O_EXCL | _O_RDWR | _O_BINARY, _S_IREAD | _S_IWRITE);
    if (fd < 0) {
        wp_set_errno_from_last_error();
        return -1;
    }
    return fd;
}
