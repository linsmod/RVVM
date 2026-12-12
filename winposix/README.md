# winposix

A small POSIX-shaped layer on top of Win32, for C cores that are written once
and should also run on Windows. No MSYS2 runtime, no Cygwin, no pthread, no
third-party libraries: the MinGW-w64 toolchain and `ws2_32` are the whole
dependency list.

The layer exists because Windows has no `sys/socket.h`, no `poll()`, no
`*at()` file family, and no futex - and every program that needs an event loop,
a server socket, or a worker thread ends up writing the same translation
twice. This is one translation, tested once.

## What it provides

| Area | Provides | Notes |
|---|---|---|
| Sockets | `socket()`, `socketpair()`, `bind()`, `listen()`, `accept()`, `connect()`, `send/recv`, `sendto/recvfrom`, `setsockopt`, `shutdown`, `poll`-style readiness | WinSock 2 underneath; sockets get ordinary CRT fd numbers so one fd table holds files and sockets together |
| Files | `open()/openat()`, `read()/write()`, `pread()/pwrite()`, `close()`, `dup()/dup2()`, `fcntl()`, `stat()/fstat()/lstat()`, `*at()` family, `mkdirat()`, `unlinkat()`, `symlink()/link()`, `readdir()/getdents64` (also through `syscall(SYS_getdents64)`) | on Win32 handles; `*at()` resolves `dirfd` through `GetFinalPathNameByHandle` |
| Memory | `mmap()`/`munmap()`/`mprotect()`/`madvise()` | anonymous via `VirtualAlloc`, file-backed via `CreateFileMapping` + `MapViewOfFileEx` |
| Polling | `poll()`, `select()`, `epoll_create1()/epoll_ctl()/epoll_wait()` | epoll is emulated over `poll()` |
| Threads | `wp_thread_create/join/detach`, `wp_thread_interrupt_syscall`, `wp_futex_wait/wake`, `wp_event_t`, `wp_sleep_ns/ms`, `wp_uptime_ms` | `CreateThread` + one auto-reset event per futex waiter; no CRT-per-thread init (see below) |
| Misc | `getrandom()`, `memfd_create()`, `pipe()/pipe2()`, `clock_gettime`, `fsync`, `mkdtemp()/mkstemp()` | |

## What it does not do

These are Windows limits, surfaced as an error or a documented approximation
rather than emulated badly:

- **`fork()` does not exist.** No process model is emulated. A host that needs
  subprocesses should use `CreateProcess` itself.
- **POSIX signal delivery.** `kill()`/`sigaction()` are stubs. A caller that
  needs cancellation must use a flag the target thread polls.
- **`SCM_RIGHTS`** returns `EINVAL`: WinSock cannot pass handles over a socket.
- **Non-blocking write to a full pipe** still blocks - Windows has no primitive
  for "write only if it fits without blocking".
- **`MAP_SHARED` with `PROT_WRITE`** on a file returns `ENODEV`: every process
  has its own view, so sharing would be a lie.
- **A `wp_thread_create` body runs on `CreateThread`, not `_beginthreadex`.**
  Win32 does not register the thread with the CRT, so CRT per-thread state
  (locale, the per-thread `errno`, `strtok`) starts uninitialised on it. Wrap
  such work in `_beginthreadex` yourself if you need it; the layer does not
  impose the CRT call overhead on every thread.
- **`wp_thread_interrupt_syscall` only cancels blocking Win32 I/O** in the
  target thread (`CancelSynchronousIo`, Vista+). A thread parked in a futex or
  running a compute loop is not interrupted - use a flag it polls.
- **Precision of `wp_sleep_ns`** is sub-millisecond only where a high-resolution
  waitable timer exists (Win10 1803+); otherwise it rounds up to 1 ms.
  `wp_uptime_ms` is `GetTickCount64()` and resolves to ~15.6 ms.

## Building

```sh
mingw32-make          # libwinposix.a + selftest
mingw32-make test     # build and run the selftest
mingw32-make clean
```

The selftest covers every layer that is wired up so far: socketpair,
readiness timeout, TCP loopback, files/directories/stat, mmap, pipe + poll and
vector I/O. It prints one line per check and exits non-zero on any failure.

## Using it from another project

```sh
cc -I/path/to/winposix/include -I/path/to/winposix \
   my_core.c /path/to/winposix/*.c -lws2_32
```

or link the prebuilt `libwinposix.a` and add `-lws2_32`.

Include order matters only in one respect: put `winposix/include` **ahead** of
the toolchain's own include path if you want `<sys/socket.h>` and `<poll.h>` to
resolve to this layer's spellings.

### Feature switches

All default to "behave like a plain MinGW program":

| Switch | Default | Effect |
|---|---|---|
| `WP_REDIRECT_STAT` | 0 | `#define`s `stat`/`fstat`/`lstat` to the layer's POSIX-shaped versions (`struct stat` gains `st_blksize`/`st_blocks`). Based on RVVM's needs, not on general use. |
| `WP_SOCKET_MACROS` | 1 | Redirects `socket()`, `bind()`, ... to `wp_socket_*`. Function-like macros, so a struct member of the same name still compiles. |
| `WP_GUEST_UAPI` | 0 | Uses Linux UAPI constant values (AF_INET6=10, SO_REUSEADDR=2, POLLIN=1). Only an emulator forwarding guest syscalls untouched needs this. |
| `WP_NO_LOG` | – | Compile out `WP_TRACE`/`WP_WARN`. |
| `WP_LOG_IMPL` | `wp_log_stderr` | Replace the logging sink: define `void f(const char* level, const char* fmt, va_list ap)`. |

## Logging

`WP_TRACE` is per-event (socket open/close, peer, byte counts) and can be
noisy. `WP_WARN` is for things a caller may need to act on. Both write to
stderr unless you replace `WP_LOG_IMPL`:

```c
static void my_log(const char* level, const char* fmt, va_list ap)
{
    if (strcmp(level, "trace") && verbose) return;
    /* ... */
}

#define WP_LOG_IMPL my_log
#include <winposix.h>
```

## History

Extracted from RVVM's userland emulator, where this layer was built to let a
Linux guest's syscalls run against Win32. The emulator-specific parts
(guest-numbered constants, anchor generations, per-run descriptor tables) stay
in RVVM; what is here is the part that is useful to any program.
