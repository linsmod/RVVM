/*
 * winposix_util.c - errno mapping and the library-wide init/teardown.
 */

#include "winposix_util.h"

#include <windows.h>

int wp_errno_from_win32(unsigned long err)
{
    switch (err) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
        case ERROR_INVALID_NAME:
        case ERROR_INVALID_DRIVE:
            return ENOENT;
        case ERROR_ALREADY_EXISTS:
        case ERROR_FILE_EXISTS:
            return EEXIST;
        case ERROR_ACCESS_DENIED:
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION:
        case ERROR_WRITE_PROTECT:
            return EACCES;
        case ERROR_NOT_ENOUGH_MEMORY:
        case ERROR_OUTOFMEMORY:
        case ERROR_INVALID_ADDRESS:
            return ENOMEM;
        case ERROR_DISK_FULL:
        case ERROR_HANDLE_DISK_FULL:
            return ENOSPC;
        case ERROR_PRIVILEGE_NOT_HELD:
            return EPERM;
        case ERROR_NOT_A_REPARSE_POINT:
        case ERROR_INVALID_PARAMETER:
            return EINVAL;
        case ERROR_DIRECTORY:
            return ENOTDIR;
        case ERROR_NO_MORE_FILES:
            return 0;
        case ERROR_BROKEN_PIPE:
        case ERROR_PIPE_NOT_CONNECTED:
            return EPIPE;
        case ERROR_OPERATION_ABORTED:
        case ERROR_CANCELLED:
            return EINTR;
        case ERROR_NOT_SUPPORTED:
        case ERROR_CALL_NOT_IMPLEMENTED:
            return ENOSYS;
        case ERROR_SEM_TIMEOUT:
        case ERROR_TIMEOUT:
            return ETIMEDOUT;
        case ERROR_MORE_DATA:
            return EMSGSIZE;
        default:
            return EIO;
    }
}

void wp_set_errno_from_last_error(void)
{
    int e = wp_errno_from_win32(GetLastError());
    if (e) {
        errno = e;
    }
}

void wp_winposix_init(void)
{
    /* Sockets do their own lazy WSAStartup (see winposix_socket.c); nothing
     * else needs a process-wide setup today. Kept as a real function so that
     * callers can put it at startup without a version bump later. */
}

void wp_winposix_deinit(void)
{
}
