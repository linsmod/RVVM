/*
rvvm_user.c - RVVM Linux binary emulator
Copyright (C) 2024  LekKit <github.com/LekKit>
              2023  nebulka1

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program.  If not, see <https://www.gnu.org/licenses/>.
*/

/*
 * This thing is hugely WIP, altho it runs static binaries fairly well.
 * With dynamic binaries, it usually either crashes in ld-linux.so, or
 * in random executable locations... Debugging this is a nightmare.
 *
 * Upon debugging this thing, I figured it would be a good idea to remove
 * CPU/syscall emulation out of the equation, so simply test a combination
 * of ELF loader + stack setup thingy. So there is a native x86_64 jump_start()
 * implementation to do exactly that
 *
 * Some helpful resources:
 *   https://jborza.com/post/2021-05-11-riscv-linux-syscalls/
 *   https://gpages.juszkiewicz.com.pl/syscalls-table/syscalls.html
 *
 * Now if we ever get this to work, here are some interesting further goals:
 *
 * - Implement some kind of fake /usr overlay so you can still run RISC-V
 *   binaries without chroot, and without putting RISC-V libs into your system
 *
 * - Allow to run Linux binaries on non-Linux host to some degree. The ELF
 *   loader runs even on Windows (lol), so do the rest of RVVM abstractions.
 *   So maybe for many simple syscalls we can do exactly that, at least on Mac/BSD..
 *
 * - Ask some guys that use qemu-user for build system purposes to try out rvvm-user :D
 *   With some local JIT patches rvvm-user already beats qemu-user on statically
 *   built benches
 */

#include "feature_test.h"

//#define RVVM_USER_TEST
//#define RVVM_USER_TEST_X86
//#define RVVM_USER_TEST_RISCV

// Guard this for now
#if defined(RVVM_USER_TEST)

// Guest fd numbers passed through the syscall dispatch are not host fds,
// GCC static analyzer (-fanalyzer) misinterprets them as leaked descriptors
#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ >= 12
#pragma GCC diagnostic ignored "-Wanalyzer-fd-leak"
#pragma GCC diagnostic ignored "-Wanalyzer-fd-use-after-close"
#pragma GCC diagnostic ignored "-Wanalyzer-fd-double-close"
#pragma GCC diagnostic ignored "-Wanalyzer-fd-access-mode-mismatch"
#endif

#include <stdio.h>
#include <stdarg.h>   // vsnprintf(), for the generated /proc files

#include <errno.h>
#include <unistd.h>

#include <time.h>     // clock_gettime(), etc
#include <signal.h>   // sigaction(), etc

#include <sched.h>    // sched_getaffinity()

#include <fcntl.h>    // O_RDONLY

#include <sys/types.h>
#include <sys/param.h>

#include <sys/time.h> // setitimer()

// File stuff
#include <dirent.h>    // readdir(), etc
#include <sys/file.h>  // fcntl(), flock(), fallocate(), openat()
#include <sys/uio.h>   // readv(), writev()
#include <sys/stat.h>  // mknodat(), mkdirat(), fchmod(), fchmodat(), fstatat(), fstat(), umask(), statx()
#include <sys/mount.h> // struct statfs

// VMA manipulation
#include <sys/mman.h> // mmap(), munmap(), mprotect()
#include <sys/shm.h>  // shmget(), shmctl(), shmat(), shmdt()

// Sockets
#include <sys/socket.h>
#include <sys/ioctl.h>  // ioctl()
#include <sys/select.h> // select()
#include <poll.h>       // poll()

// Misc
#include <sys/times.h>    // times()
#include <sys/wait.h>     // wait4()
#include <sys/resource.h> // getrusage()
#include <grp.h>          // setgroups()

// Host-driven sessions (rvvm_session_pty_* below) make a *real* pty for the host
// to drive, so the host side needs the terminal vocabulary rather than the
// guest's simulated one: grantpt/unlockpt/ptsname for the pair, termios for the
// window size, and stdlib for posix_openpt. Absent on Windows, which is why the
// whole block is behind __linux__ - there a session is built the other way round
// (see the pty section's note on /dev).
#if defined(__linux__)
#include <stdlib.h>      // posix_openpt()
#include <termios.h>      // struct winsize, tc*attr()
#endif

// Event notification: native epoll on Linux, emulated over poll() on win32
// (see src/win/posix_shim.c)
#if defined(__linux__) || defined(_WIN32)
#include <sys/epoll.h>   // epoll_create1(), epoll_ctl(), epoll_wait()
#endif

// Linux-specific stuff
#ifdef __linux__
#include <sys/eventfd.h> // eventfd()
#include <sys/sysinfo.h> // sysinfo()
#include <sys/fsuid.h>   // setfsuid(), setfsgid()
#include <sys/vfs.h>     // struct statfs

// Put syscall headers here
#include <linux/futex.h> // FUTEX_*
#include <linux/stat.h>  // struct statx
#include <sys/syscall.h> // SYS_*
#include <unistd.h>
#endif

#include "rvvm_user.h" // rvvm_user_console_sink typedef (this file's own public header)
#include "virtpass/vp_shadow.h" // guest rootfs "shape" index (rvvm_user_set_shadow)
#include "core/rvvm_memfs.h"    // the memory filesystem a tmpfs mount is served by
#include "core/rvvm_fs.h"       // ... and the shape both filesystems answer through
#include "rvvmlib.h"

#if defined(_WIN32)
#include <io.h>      // _get_osfhandle(), for "is this number still open?"
#include <windows.h> // GetFileType(), for "is this a disk file?"


/* winposix_socket.c owns the WinSock-backed descriptors (see
 * winposix_socket.h). The
 * userland asks it whether one of its CRT anchors is a socket, because such an
 * anchor is a "NUL" device underneath and fstat() would report a character
 * device for it (see the newfstat case). */
int win_socket_is_fd(int fd);
const char* win_socket_peer_str(int fd);
uint64_t win_socket_anchor_gen(int fd);
void win_socket_anchor_ref(int fd);
void win_socket_anchor_unref(int fd);
int  win_socket_close(int fd);
/* A second handle on the same connection, at a fresh anchor (a fork() gives the
 * child its own: see userland_fd_table_inherit). */
int  win_socket_dup(int fd);
/* Readiness of a socket anchor, for the slice-wise wait behind a blocking read
 * (see userland_wait_socket_readable). 1 = readable, 0 = timed out, -1 = error. */
int  win_socket_wait_readable(int fd, int timeout_ms);
/* Readiness bits for the same anchor (WIN_POLLIN / WIN_POLLOUT). A socket is one
 * of our own descriptors, so poll()/select() ask here instead of handing its
 * number to the host - anchor numbers are not CRT descriptors. */
int  win_socket_wait(int fd, short events, int timeout_ms);
/* Switch an anchor between blocking and non-blocking for the duration of one
 * connect(2) (see userland_connect_interruptible). 0 on success, -1 otherwise. */
int  win_socket_set_nonblock(int fd, int on);
#else
/* Not a WinSock build, so the anchors do not exist - and a guest socket here is
 * a real host socket, with no anchor table, no generation and no reference to
 * take. "This number is not an anchor" is therefore the true answer, not a
 * placeholder.
 *
 * Stubs rather than an #if at each call site, because that is the whole point:
 * ten call sites each carrying their own `#if defined(_WIN32)` is ten chances
 * for the next one to be added without it, and that is how the Android build
 * came to stop compiling - ac9041b introduced the anchor generation and put its
 * call sites in unguarded, so clang failed on every one of them with "call to
 * undeclared function".
 *
 * Each stub answers what win_socket.c answers for a number that is not a live
 * anchor, and every caller is already written against that: each one either
 * tests the answer, or sits in a branch only an anchor can reach. The fd slot's
 * anchor_gen field stays in the struct as a diagnostic, recorded 0 here. */
static inline int         win_socket_is_fd(int fd)       { (void)fd; return 0; }
static inline int         win_socket_wait_readable(int fd, int timeout_ms) { (void)fd; (void)timeout_ms; return -1; }
static inline const char* win_socket_peer_str(int fd)    { (void)fd; return "?"; }
static inline uint64_t    win_socket_anchor_gen(int fd)  { (void)fd; return 0; }
static inline void        win_socket_anchor_ref(int fd)  { (void)fd; }
static inline void        win_socket_anchor_unref(int fd) { (void)fd; }
static inline int         win_socket_close(int fd)       { (void)fd; return -1; }
static inline int         win_socket_dup(int fd)         { (void)fd; return -1; }
static inline int         win_socket_set_nonblock(int fd, int on) { (void)fd; (void)on; return -1; }
#endif
#include "elf_load.h"
#include "mem_ops.h"
#include "utils.h"
#include "blk_io.h"
#include "threading.h"
#include "vma_ops.h"
#include "spinlock.h"
#include "rvtimer.h"
#include "stacktrace.h"
#include "../cpu/riscv_hart.h" // riscv_hart_queue_pause() for clean userland shutdown
#include "../cpu/riscv_cpu.h"  // riscv_jit_flush_cache() when the image is replaced (execve)

/* Android NDK API Proxy - vp_cmdpost integration (single copy lives in src/virtpass) */
#include "virtpass/vp_cmdpost.h"

/* The guest-visible mount of the host's bundled asset tree (VP_ASSET_MOUNT) */
#include "virtpass/vp_asset.h"

#if defined(ANDROID)
#include <android/log.h>

// Android-specific I/O callback using logcat
ssize_t android_console_sink(int fd, const void* buf, size_t count)
{
    if (fd == 1 || fd == 2) { // stdout or stderr
        const char* data = (const char*)buf;
        if (data && count) {
            char sbuf[1024];
            size_t copy = count < sizeof(sbuf) - 1 ? count : sizeof(sbuf) - 1;
            memcpy(sbuf, data, copy);
            sbuf[copy] = '\0';
            __android_log_print(ANDROID_LOG_INFO, "RVVM-GUEST", "%s", sbuf);

            /* Forward the raw bytes to the JNI console bridge, which buffers
             * them into lines for the app UI and its log file.
             *
             * The descriptor travels with them, and it is the guest's own: a
             * console write reaches this callback with host_fd == the number
             * the guest wrote to, because a console is an attach rather than a
             * descriptor (see userland_fd_is_console). That is what lets a
             * client tell a program's stderr from its stdout - they are
             * indistinguishable by the time they reach the virtual TTY, which
             * shows both on one screen, and keeping them apart is the only way
             * a reader can act on the difference. The two callers that pass 1
             * literally are the host's own echo of a signal and the
             * /dev/console writer; both are the shell's side of the line. */
            extern void jni_guest_output(int fd, const char* data, size_t count);
            jni_guest_output(fd, data, count);
        }
        return count;
    } else {
        // For other file descriptors, use default write
        return write(fd, buf, count);
    }
}
#endif

#define RVVM_USER_RISCV64

#ifdef RVVM_USER_RISCV64
typedef uint64_t uapi_size_t;
typedef uint64_t uapi_ulong_t;
typedef int64_t  uapi_long_t;
#else
typedef uint32_t uapi_size_t;
typedef uint32_t uapi_ulong_t;
typedef int32_t  uapi_long_t;
#endif

#define UAPI_PATH_MAX 4096

// asm-generic AT_FDCWD: the guest's "resolve against the current directory"
// dirfd. Part of the guest ABI, so it is spelled out here rather than taken
// from the host's <fcntl.h>.
#define UAPI_AT_FDCWD (-100)

/*
 * Guest-visible errno values (riscv64 Linux UAPI).
 *
 * These are deliberately spelled out instead of being taken from <errno.h>:
 * the emulator host may number its errors differently (BSD/macOS puts EAGAIN at
 * 35, win32 puts the whole socket family at 100+), so the two sets must never be
 * mixed. Anything that leaves a host call has to be translated first - see
 * host_to_uapi_errno().
 */
#define UAPI_EPERM           1
#define UAPI_ENOENT          2
#define UAPI_ESRCH           3
#define UAPI_EINTR           4
#define UAPI_EIO             5
#define UAPI_ENXIO           6
#define UAPI_E2BIG           7
#define UAPI_ENOEXEC         8
#define UAPI_EBADF           9
#define UAPI_ECHILD          10
#define UAPI_EAGAIN          11
#define UAPI_EWOULDBLOCK     11 // Alias of EAGAIN
#define UAPI_ENOMEM          12
#define UAPI_EACCESS         13
#define UAPI_EFAULT          14
#define UAPI_ENOTBLK         15
#define UAPI_EBUSY           16
#define UAPI_EEXIST          17
#define UAPI_EXDEV           18
#define UAPI_ENODEV          19
#define UAPI_ENOTDIR         20
#define UAPI_EISDIR          21
#define UAPI_EINVAL          22
#define UAPI_ENFILE          23
#define UAPI_EMFILE          24
#define UAPI_ENOTTY          25
#define UAPI_ETXTBSY         26
#define UAPI_EFBIG           27
#define UAPI_ENOSPC          28
#define UAPI_ESPIPE          29
#define UAPI_EROFS           30
#define UAPI_EMLINK          31
#define UAPI_EPIPE           32
#define UAPI_EDOM            33
#define UAPI_ERANGE          34

/* mount(2) and umount2(2) flags, from asm-generic/mount.h - the same numbers on
 * every Linux arch riscv64 runs on, and spelled UAPI_* like the errno block above
 * so nothing here has to have the guest's headers. Only the ones this core acts
 * on are named: the rest of MS_* is not here because a flag that is not
 * implemented is not something to accept quietly. */
#define UAPI_MS_RDONLY       1
#define UAPI_MS_NOSUID       2
#define UAPI_MS_NODEV        4
#define UAPI_MS_NOEXEC       8
#define UAPI_MS_REMOUNT      32
#define UAPI_MNT_DETACH      2
#define UAPI_EDEADLK         35
#define UAPI_ENAMETOOLONG    36
#define UAPI_ENOLCK          37
#define UAPI_ENOSYS          38
#define UAPI_ENOTEMPTY       39
#define UAPI_ELOOP           40
#define UAPI_ENOMSG          42
#define UAPI_EIDRM           43
#define UAPI_ENOSTR          60
#define UAPI_ENODATA         61
#define UAPI_ETIME           62
#define UAPI_ENOSR           63
#define UAPI_ENOLINK         67
#define UAPI_EPROTO          71
#define UAPI_EBADMSG         74
#define UAPI_EOVERFLOW       75
#define UAPI_EILSEQ          84
#define UAPI_ERESTART        85
#define UAPI_ESTRPIPE        86
#define UAPI_EUSERS          87
#define UAPI_ENOTSOCK        88
#define UAPI_EDESTADDRREQ    89
#define UAPI_EMSGSIZE        90
#define UAPI_EPROTOTYPE      91
#define UAPI_ENOPROTOOPT     92
#define UAPI_EPROTONOSUPPORT 93
#define UAPI_ESOCKTNOSUPPORT 94
#define UAPI_EOPNOTSUPP      95
#define UAPI_ENOTSUP         95 // Alias of EOPNOTSUPP
#define UAPI_EPFNOSUPPORT    96
#define UAPI_EAFNOSUPPORT    97
#define UAPI_EADDRINUSE      98
#define UAPI_EADDRNOTAVAIL   99
#define UAPI_ENETDOWN        100
#define UAPI_ENETUNREACH     101
#define UAPI_ENETRESET       102
#define UAPI_ECONNABORTED    103
#define UAPI_ECONNRESET      104
#define UAPI_ENOBUFS         105
#define UAPI_EISCONN         106
#define UAPI_ENOTCONN        107
#define UAPI_ESHUTDOWN       108
#define UAPI_ETOOMANYREFS    109
#define UAPI_ETIMEDOUT       110
#define UAPI_ECONNREFUSED    111
#define UAPI_EHOSTDOWN       112
#define UAPI_EHOSTUNREACH    113
#define UAPI_EALREADY        114
#define UAPI_EINPROGRESS     115
#define UAPI_ESTALE          116
#define UAPI_EDQUOT          122
#define UAPI_ENOMEDIUM       123
#define UAPI_EMEDIUMTYPE     124
#define UAPI_ECANCELED       125
#define UAPI_EOWNERDEAD      130
#define UAPI_ENOTRECOVERABLE 131

// RISC-V UAPI struct definitions & conversions
struct uapi_new_utsname {
    char sysname[65];
    char nodename[65];
    char release[65];
    char version[65];
    char machine[65];
    char domainname[65];
};

// Guest iovec: iov_base is a *guest* address. Guest and host are both LP64 so
// the layout matches, but the pointer values do not (see rvvm_iovec_from_guest).
struct uapi_iovec {
    uapi_ulong_t base;
    uapi_ulong_t len;
};

// Guest msghdr: msg_name / msg_iov / msg_control are guest addresses
struct uapi_msghdr {
    uapi_ulong_t name;
    uint32_t     namelen;
    uint32_t     _pad;
    uapi_ulong_t iov;
    uapi_ulong_t iovlen;
    uapi_ulong_t control;
    uapi_ulong_t controllen;
    uint32_t     flags;
    uint32_t     _pad2;
};

struct uapi_stat {
    uapi_ulong_t dev;
    uapi_ulong_t ino;
    uint32_t     mode;
    uint32_t     nlink;
    uint32_t     uid;
    uint32_t     gid;
    uapi_ulong_t rdev;
    uapi_ulong_t pad1;
    uapi_long_t  size;
    int32_t      blksize;
    int32_t      pad2;
    uapi_long_t  blocks;
    uapi_long_t  atime;
    uapi_ulong_t atime_nsec;
    uapi_long_t  mtime;
    uapi_ulong_t mtime_nsec;
    uapi_long_t  ctime;
    uapi_ulong_t ctime_nsec;
    uint32_t     unused4;
    uint32_t     unused5;
};

struct uapi_statfs64 {
    uapi_size_t type;
    uapi_size_t bsize;
    uint64_t blocks;
    uint64_t bfree;
    uint64_t bavail;
    uint64_t files;
    uint64_t ffree;
    struct {
        int32_t val[2];
    } fsid;
    uapi_size_t namelen;
    uapi_size_t frsize;
    uapi_size_t flags;
    uapi_size_t spare[4];
};

/* The RISC-V/Linux sysinfo(2) layout. The host call fills a host struct on
 * Linux; elsewhere (Win32) it is generated from the registry, so `free`/`ps`
 * see the guest's own numbers rather than the emulator host's. */
struct uapi_sysinfo {
    uapi_long_t  uptime;      /* seconds since boot */
    uapi_ulong_t loads[3];
    uapi_ulong_t totalram;    /* in units of mem_unit */
    uapi_ulong_t freeram;
    uapi_ulong_t sharedram;
    uapi_ulong_t bufferram;
    uapi_ulong_t totalswap;
    uapi_ulong_t freeswap;
    uint16_t     procs;
    uint16_t     pad;
    uapi_ulong_t totalhigh;
    uapi_ulong_t freehigh;
    uint32_t     mem_unit;    /* totalram/freeram are multiples of this */
};

/* asm-generic sigaction layout, which is what this guest ABI uses: handler,
 * flags, restorer, mask. The generic musl header lists sa_mask before
 * sa_flags, but riscv64 takes the kernel's order - verified against a live
 * faulthandler registration: SA_SIGINFO|SA_ONSTACK (0x48000000) was seen at
 * offset 8, which the previous field order mistook for the signal mask. */
struct uapi_sigaction {
    uapi_size_t  handler;
    uapi_ulong_t flags;
    uapi_size_t  restorer;
    uapi_ulong_t mask;
};

struct uapi_sigaltstack {
    uapi_size_t sp;
    int32_t flags;
    uapi_size_t size;
};

struct uapi_sched_param {
    int32_t sched_priority;
};

struct uapi_cap_data_struct {
    uint32_t effective;
    uint32_t permitted;
    uint32_t inheritable;
};

union uapi_epoll_data {
    uapi_size_t ptr;
    int32_t     fd;
    uint32_t    u32;
    uint64_t    u64;
};

struct uapi_epoll_event {
    uint32_t event;
    union uapi_epoll_data data;
};

struct uapi_timeval32 {
    uapi_long_t tv_sec;
    uapi_long_t tv_usec;
};

struct uapi_timespec32 {
    uapi_long_t tv_sec;
    uapi_long_t tv_nsec;
};

struct uapi_timespec {
    uint64_t tv_sec;
    uint64_t tv_nsec;
};

struct uapi_timeval {
    uint64_t tv_sec;
    uint64_t tv_usec;
};

struct uapi_itimerval {
    struct uapi_timeval it_interval;
    struct uapi_timeval it_value;
};

/* RISC-V 64 Linux struct flock. The guest ABI is fixed (short, short, off_t,
 * off_t, pid_t); the host struct differs per libc, so the core converts. */
struct uapi_flock {
    int16_t l_type;
    int16_t l_whence;
    int64_t l_start;
    int64_t l_len;
    int32_t l_pid;
};

/* RISC-V 64 Linux struct tms: clock_t is long (64-bit), four fields. The host
 * struct tms is not this shape on every host (mingw clock_t is 32-bit), so it
 * is converted field by field rather than copied. */
struct uapi_tms {
    int64_t utime;
    int64_t stime;
    int64_t cutime;
    int64_t cstime;
};

BUILD_ASSERT(sizeof(struct uapi_timespec) == 16);
BUILD_ASSERT(sizeof(struct uapi_timeval) == 16);
BUILD_ASSERT(sizeof(struct uapi_itimerval) == 32);
BUILD_ASSERT(sizeof(struct uapi_tms) == 32);
BUILD_ASSERT(sizeof(struct uapi_flock) == 32);

struct uapi_pollfd {
    int32_t  fd;
    uint16_t events;
    uint16_t revents;
};

struct uapi_linux_dirent64 {
    uint64_t d_ino;
    int64_t  d_off;
    uint16_t d_reclen;
    uint8_t  d_type;
    char     d_name[0];
};

#ifdef __riscv

BUILD_ASSERT(sizeof(struct uapi_stat) == sizeof(struct stat));
BUILD_ASSERT(sizeof(struct uapi_statfs64) == sizeof(struct statfs));

#endif

#ifdef __linux__
// struct statx is a fixed-width kernel UAPI layout (every field is __u32/__u64),
// so the guest's view of the buffer is byte-identical to the host's and statx()
// needs no field conversion - unlike struct stat, which is architecture-specific.
BUILD_ASSERT(sizeof(struct statx) == 256);
BUILD_ASSERT(sizeof(struct statx_timestamp) == 16);
#endif

/* Guest-visible identity for a host-backed file. The host's st_dev/st_ino are
 * host filesystem metadata (on Windows st_ino is the NTFS file id), so the
 * guest gets a stable opaque inode and one fixed device instead. Hashing only
 * the inode keeps stat(2), statx(2) and getdents64's d_ino in agreement. */
/* dev 0:1. statx reports a device as major/minor, stat as a dev_t; keeping
 * this value equal to makedev(0, 1) is what lets the two agree. */
#define RVVM_GUEST_DEV       1u
#define RVVM_GUEST_DEV_MAJOR 0u
#define RVVM_GUEST_DEV_MINOR 1u

static uint64_t guest_ino_hash(uint64_t ino)
{
    uint64_t h = 1469598103934665603ULL;
    h ^= ino;
    h *= 1099511628211ULL;
    h ^= h >> 32;
    return h ? h : 1;
}

static void uapi_stat_convert(struct uapi_stat* dst, const struct stat* src,
                              bool host_backed)
{
    dst->dev = host_backed ? (uint64_t)RVVM_GUEST_DEV : (uint64_t)src->st_dev;
    dst->ino = host_backed ? guest_ino_hash((uint64_t)src->st_ino)
                           : (uint64_t)src->st_ino;
    dst->mode = src->st_mode;
    dst->nlink = src->st_nlink;
    dst->uid = src->st_uid;
    dst->gid = src->st_gid;
    dst->rdev = src->st_rdev;
    dst->pad1 = 0;
    dst->size = src->st_size;
    dst->blksize = src->st_blksize;
    dst->pad2 = 0;
    dst->blocks = src->st_blocks;
    dst->atime = src->st_atime;
    dst->atime_nsec = 0;
    dst->mtime = src->st_mtime;
    dst->mtime_nsec = 0;
    dst->ctime = src->st_ctime;
    dst->ctime_nsec = 0;
}

/* Guest-visible permission bits are a shadow on hosts whose stat cannot
 * express them (the win32 CRT reports every writable file as 0666 and every
 * directory as 0777, whatever the guest chmod'ed it to). A chmod that the
 * guest performed is recorded here by the file's own identity - (st_dev,
 * st_ino), immune to descriptor recycling - and re-applied whenever the object
 * is stat'ed again. sshd refuses a host key whose mode carries group/other
 * bits, so this is load-bearing for it. On a Linux host the recorded mode is
 * the mode the host already reports: the round-trip changes nothing. */
#define MODE_OVERRIDE_MAX 8192   /* an installed package is hundreds of files */
typedef struct {
    uint64_t dev;
    uint64_t ino;
    uint32_t mode;
    bool     used;
} mode_override_t;
static mode_override_t* mode_overrides;
static int              mode_override_count;   /* slots allocated so far */
static spinlock_t       mode_override_lock = RVVM_LOCK_INIT;

/* The table grows on demand: dropping a mode because the array filled up is
 * worse than a flat default - the guest then sees a 0644 host key where it
 * wrote 0600, and sshd silently refuses to start. */
static bool mode_override_grow(int want)
{
    int   have = mode_override_count;
    int   next = have ? have * 2 : 256;
    void* grown;

    if (want <= have) {
        return true;
    }
    while (next < want) {
        next *= 2;
    }
    if (next > MODE_OVERRIDE_MAX) {
        next = MODE_OVERRIDE_MAX;
        if (next <= have) {
            return false;
        }
    }
    grown = safe_realloc(mode_overrides, (size_t)next * sizeof(*mode_overrides));
    if (!grown) {
        return false;
    }
    mode_overrides = grown;
    for (int i = have; i < next; i++) {
        mode_overrides[i] = (mode_override_t){0};
    }
    mode_override_count = next;
    return true;
}

/* The key is compared through these rather than field-to-field: st_dev is not
 * the same width everywhere (the win32 compat headers widen it, the CRT does
 * not), and comparing a signed int to an unsigned long long silently promotes
 * one to the other's sign - two prints of the same number from a key that
 * nonetheless compares unequal. */
static uint64_t mode_key_dev(const struct stat* st)
{
    return (uint64_t)st->st_dev & 0xffffffffULL;
}

static uint64_t mode_key_ino(const struct stat* st)
{
    return (uint64_t)st->st_ino;
}

static void mode_override_record(const struct stat* st, uint32_t mode)
{
    uint64_t dev = mode_key_dev(st);
    uint64_t ino = mode_key_ino(st);

    spin_lock(&mode_override_lock);
    for (int i = 0; i < mode_override_count; i++) {
        if (mode_overrides[i].used &&
            mode_overrides[i].dev == dev && mode_overrides[i].ino == ino) {
            mode_overrides[i].mode = mode;
            spin_unlock(&mode_override_lock);
            return;
        }
    }
    for (int i = 0; i < mode_override_count; i++) {
        if (!mode_overrides[i].used) {
            mode_overrides[i].used = true;
            mode_overrides[i].dev  = dev;
            mode_overrides[i].ino  = ino;
            mode_overrides[i].mode = mode;
            spin_unlock(&mode_override_lock);
            return;
        }
    }
    if (mode_override_grow(mode_override_count + 1)) {
        mode_override_t* slot = &mode_overrides[mode_override_count - 1];
        for (int i = 0; i < mode_override_count; i++) {
            if (!mode_overrides[i].used) {
                slot = &mode_overrides[i];
                break;
            }
        }
        slot->used = true;
        slot->dev  = dev;
        slot->ino  = ino;
        slot->mode = mode;
    }
    spin_unlock(&mode_override_lock);
}

static void stat_apply_mode_override(struct stat* st)
{
    uint64_t dev = mode_key_dev(st);
    uint64_t ino = mode_key_ino(st);

    spin_lock(&mode_override_lock);
    for (int i = 0; i < mode_override_count; i++) {
        if (mode_overrides[i].used &&
            mode_overrides[i].dev == dev && mode_overrides[i].ino == ino) {
            st->st_mode = (st->st_mode & S_IFMT) | (mode_overrides[i].mode & 07777u);
            break;
        }
    }
    spin_unlock(&mode_override_lock);
}

/* A chmod() that records itself: after the host call went through, the object
 * is stat'ed for its identity so every later stat reports the guest's mode */
static void mode_override_capture_fstat(int host_fd, uint32_t mode)
{
    struct stat st = {0};
    if (fstat(host_fd, &st) == 0) {
        mode_override_record(&st, mode);
    }
}

/* The identity table is the authority on a file's mode: a chmod that arrived
 * on an open descriptor never named a path, so the path entry still carries
 * the mode the file was *created* with. Whoever persists a path asks here
 * first, and only falls back to the path entry when the identity is unknown. */
static bool mode_override_lookup(const struct stat* st, uint32_t* mode)
{
    uint64_t dev   = mode_key_dev(st);
    uint64_t ino   = mode_key_ino(st);
    bool     found = false;

    spin_lock(&mode_override_lock);
    for (int i = 0; i < mode_override_count; i++) {
        if (mode_overrides[i].used &&
            mode_overrides[i].dev == dev && mode_overrides[i].ino == ino) {
            *mode = mode_overrides[i].mode;
            found = true;
            break;
        }
    }
    spin_unlock(&mode_override_lock);
    return found;
}

/* ------------------------------------------------------------------ *
 * The same modes, persisted                                           *
 *                                                                    *
 * The (dev, ino) table above lives in this process only, so a run     *
 * that ends forgets every guest chmod - and the host filesystem has   *
 * nowhere to keep them, which is the whole reason the table exists.    *
 * The bits therefore also go to a small text file beside the run's     *
 * writable layer (a host hands rvvm_user_set_mode_store() its path);   *
 * it is keyed by host path, re-applied to the identity table on load,  *
 * and a rename carries the entry to the new name. A path that no      *
 * longer exists is simply dropped: the synthesis below it takes over. *
 * ------------------------------------------------------------------ */
typedef struct {
    char*    path;
    uint32_t mode;
} mode_path_t;
static mode_path_t* mode_paths;
static int          mode_path_count;
static int          mode_path_cap;
static char         mode_store_path[UAPI_PATH_MAX];
static bool         mode_store_loaded;
static bool         mode_store_dirty;
static time_t       mode_store_flush_time;
static spinlock_t   mode_store_lock      = RVVM_LOCK_INIT;
static spinlock_t   mode_store_load_lock = RVVM_LOCK_INIT;
static rvvm_event_t mode_store_wake      = RVVM_EVENT_INIT;
static bool         mode_store_flusher_started;

static void mode_store_ensure_loaded(void);
static void mode_store_flush(void);
static bool mode_path_persistable(const char* path);

static char* mode_path_strdup(const char* path)
{
    size_t len  = strlen(path) + 1;
    char*  copy = safe_malloc(len);
    memcpy(copy, path, len);
    return copy;
}

/* Rewrite the store from the in-memory table. The whole read-modify-write is
 * serialized: a guest syscall and the flusher thread can arrive at once, and
 * two fopen("w") on one file interleave into garbage.
 *
 * The identity table is asked for each path's mode before the path entry is
 * used - a chmod that came in on an open descriptor (install(1) creates at
 * 0644 and then fchmods to 0600) never names a path, so the entry alone would
 * persist the create mode and lose the chmod. */
static void mode_store_flush(void)
{
    FILE* f;

    /* Never write before the old file was read back: an O_CREAT record can be
     * the very first thing a guest does, and flushing first would truncate the
     * store down to that single entry. */
    mode_store_ensure_loaded();
    if (!mode_store_path[0]) {
        return;
    }
    spin_lock(&mode_store_lock);
    if (!mode_store_dirty) {
        spin_unlock(&mode_store_lock);
        return;
    }
    f = fopen(mode_store_path, "w");
    if (f) {
        for (int i = 0; i < mode_path_count; i++) {
            uint32_t    mode = mode_paths[i].mode;
            struct stat st   = {0};
            if (!mode_paths[i].path) {
                continue;
            }
            if (stat(mode_paths[i].path, &st) == 0) {
                mode_override_lookup(&st, &mode);
            }
            fprintf(f, "%o\t%s\n", mode & 07777u, mode_paths[i].path);
        }
        fclose(f);
        mode_store_dirty      = false;
        mode_store_flush_time = time(NULL);
    }
    spin_unlock(&mode_store_lock);
}

/* Insert or update @path's entry. The caller holds mode_store_lock. */
static void mode_path_set_locked(const char* path, uint32_t mode)
{
    for (int i = 0; i < mode_path_count; i++) {
        if (mode_paths[i].path && !strcmp(mode_paths[i].path, path)) {
            mode_paths[i].mode = mode;
            return;
        }
    }
    if (mode_path_count == mode_path_cap) {
        int   cap   = mode_path_cap ? mode_path_cap * 2 : 64;
        void* grown = safe_realloc(mode_paths, (size_t)cap * sizeof(*mode_paths));
        if (!grown) {
            return;
        }
        mode_paths = grown;
        for (int k = mode_path_count; k < cap; k++) {
            mode_paths[k] = (mode_path_t){0};
        }
        mode_path_cap = cap;
    }
    mode_paths[mode_path_count].path = mode_path_strdup(path);
    mode_paths[mode_path_count].mode = mode;
    mode_path_count++;
}

static void mode_override_record_path(const char* host_path, uint32_t mode, bool persist)
{
    struct stat st = {0};
    bool        keep;

    if (!host_path || !*host_path) {
        return;
    }
    /* The store is keyed by host path, so it would leak the host layout if a
     * hostfs chmod (or an old file) put a path outside the run's root in it.
     * The mode still applies to the identity table below - the guest's chmod
     * is honoured for this run - but only paths under the root prefix are
     * persisted. */
    keep = mode_path_persistable(host_path);
    spin_lock(&mode_store_lock);
    if (keep) {
        mode_path_set_locked(host_path, mode);
    }
    if (persist && keep) {
        mode_store_dirty = true;
    }
    spin_unlock(&mode_store_lock);

    /* The identity table is what stat consults; the path is only its handle */
    if (stat(host_path, &st) == 0) {
        mode_override_record(&st, mode);
    }
    /* Coalesced: a package install records hundreds of these, and the file is
     * rewritten at most once a second. The flusher thread comes back for the
     * tail of the burst, which no later record would carry. */
    if (persist && keep && time(NULL) != mode_store_flush_time) {
        mode_store_flush();
    }
}

/* The caller holds mode_store_load_lock. */
static void mode_store_load(void)
{
    char  line[UAPI_PATH_MAX + 32];
    FILE* f;

    if (!mode_store_path[0]) {
        mode_store_loaded = true;
        return;
    }
    f = fopen(mode_store_path, "r");
    if (f) {
        while (fgets(line, sizeof(line), f)) {
            unsigned mode = 0;
            char*    path = strchr(line, '\t');
            if (!path) {
                continue;
            }
            *path = 0;
            path++;
            path[strcspn(path, "\r\n")] = 0;
            if (sscanf(line, "%o", &mode) != 1 || !*path) {
                continue;
            }
            mode_override_record_path(path, (uint32_t)mode, false);
        }
        fclose(f);
    }
    mode_store_loaded = true;
}

static void mode_store_ensure_loaded(void)
{
    if (mode_store_loaded) {
        return;
    }
    spin_lock(&mode_store_load_lock);
    if (!mode_store_loaded) {
        mode_store_load();
    }
    spin_unlock(&mode_store_load_lock);
}

/* A rename takes the entry with it: apk writes name.tmp and renames it into
 * place, and without this the mode stays filed under a name that is gone. */
static void mode_path_rename(const char* from, const char* to)
{
    if (!from || !to || !*from || !*to) {
        return;
    }
    /* A rootfs entry renamed onto a hostfs path would move a host path into
     * the store; leave it filed under its old (root-relative) name instead. */
    if (!mode_path_persistable(to)) {
        return;
    }
    spin_lock(&mode_store_lock);
    for (int i = 0; i < mode_path_count; i++) {
        if (mode_paths[i].path && !strcmp(mode_paths[i].path, from)) {
            char* moved = mode_path_strdup(to);
            safe_free(mode_paths[i].path);
            mode_paths[i].path = moved;
            mode_store_dirty   = true;
            break;
        }
    }
    spin_unlock(&mode_store_lock);
}

/* Records are coalesced to at most one rewrite a second, so the tail of a
 * burst stays dirty until the next mode change - which for a daemon that
 * chmods once and then runs forever never comes. This thread closes that
 * window and is a no-op while nothing is dirty. */
static void* mode_store_flusher_main(void* arg)
{
    UNUSED(arg);
    for (;;) {
        rvvm_event_wait(&mode_store_wake, 200000000ULL);
        mode_store_flush();
    }
    return NULL;
}

PUBLIC void rvvm_user_set_mode_store(const char* path)
{
    if (path && *path) {
        rvvm_strlcpy(mode_store_path, path, sizeof(mode_store_path));
    } else {
        mode_store_path[0] = 0;
    }
    /* A store is named once per run: the previous one's entries must not leak
     * into it. Loaded lazily, because the run's tree may not be unpacked yet
     * when the host names the file and every stat below would then miss. */
    spin_lock(&mode_store_lock);
    for (int i = 0; i < mode_path_count; i++) {
        safe_free(mode_paths[i].path);
    }
    mode_path_count  = 0;
    mode_store_dirty = false;
    spin_unlock(&mode_store_lock);
    mode_store_loaded = false;

    if (mode_store_path[0] && !mode_store_flusher_started) {
        rvvm_thread_t* thread;
        mode_store_flusher_started = true;
        thread = rvvm_thread_create(mode_store_flusher_main, NULL);
        if (thread) {
            rvvm_thread_detach(thread);
        }
    }
}

static void uapi_statfs64_convert(struct uapi_statfs64* dst, const struct statfs* src)
{
    dst->type = src->f_type;
    dst->bsize = src->f_bsize;
    dst->blocks = src->f_blocks;
    dst->bfree = src->f_bfree;
    dst->bavail = src->f_bavail;
    dst->files = src->f_files;
    dst->ffree = src->f_ffree;
    memcpy(&dst->fsid, &src->f_fsid, sizeof(dst->fsid));
    dst->namelen = 256;
    dst->frsize = src->f_bsize;
    dst->flags = src->f_flags;
}

/*
static void uapi_sigaction_convert(struct uapi_sigaction* dst, const struct sigaction* src)
{
    dst->handler = src->sa_handler;
    dst->flags = src->sa_flags;
    memcpy(&dst->mask, &src->sa_flags, sizeof(dst->mask));
}
*/

/*
 * The machine whose guest memory the calling thread is running in, or NULL when
 * it is not running a guest at all (the RVVM_USER_TEST* native modes, where
 * guest == host).
 *
 * This used to be a file-scope global written by rvvm_user_linux_ex(), and it
 * made the whole module a singleton: with a second guest in the process, one
 * instance's syscalls would translate their pointers through the other
 * instance's memory. Guest memory is a private buffer per machine, so that is
 * not merely the wrong byte range - it is the wrong buffer, and any address
 * that happened to fall inside the other one would read or write that guest's
 * memory instead. The per-thread context already knows its machine (see uctx(),
 * bound on entry to every guest thread), so the translation helpers take it
 * from there.
 *
 * Defined next to uctx() below; declared here because these helpers come first.
 */
static rvvm_machine_t* cur_machine(void);

// Short cast rvvm_addr_t -> void*
static void* to_ptr(rvvm_addr_t addr)
{
    rvvm_machine_t* machine = cur_machine();

    if (!machine) {
        // RVVM_USER_TEST* modes run the guest natively, guest == host
        return (void*)(size_t)addr;
    }
    // Guest RAM is exactly [mem.addr, mem.addr + mem.size). Below it sits the
    // guest's unmapped NULL page (callers test the result for NULL, so a bare
    // offset must not make addr 0 look valid), above it there is nothing at all:
    // rejecting the upper end keeps a bogus guest address from turning into a
    // wild pointer into the host's own address space.
    if (addr < machine->mem.addr || (addr - machine->mem.addr) >= machine->mem.size) {
        return NULL;
    }
    // Read-only translation: to_ptr() must not unshare, or a caller that only
    // inspects guest memory would make the page private and every later write
    // would pay for a copy. A caller that WRITES has to say so with to_ptr_wr();
    // getting that wrong yields a pointer into the read-only shared base and a
    // fault on the store, which is the intended loud failure.
    return rvvm_ram_read_ptr(&machine->mem, (size_t)(addr - machine->mem.addr));
}

// Writable counterpart of to_ptr(). Unshares the page on demand. Every writer
// in the tree has to use this one; the set of them is classified by the syscall
// ABI rather than by the call site, because for thirteen sites the call site says
// nothing - see the classification tables in the commit message.
static void* to_ptr_wr(rvvm_addr_t addr)
{
    rvvm_machine_t* machine = cur_machine();

    if (!machine) {
        // RVVM_USER_TEST* modes run the guest natively, guest == host
        return (void*)(size_t)addr;
    }
    if (addr < machine->mem.addr || (addr - machine->mem.addr) >= machine->mem.size) {
        return NULL;
    }
    return rvvm_ram_ptr(&machine->mem, (size_t)(addr - machine->mem.addr), true);
}

// Range-checked variant: the whole [addr, addr + size) window must lie inside
// guest RAM. Use it wherever the host itself touches guest memory (copy, zero,
// struct write) or hands a buffer to host code, so a bogus guest pointer fails
// with -EFAULT instead of corrupting the host address space.
//
// A NULL result means "no single host pointer covers this range", which is not
// the same as "bad address". Once guest RAM is a page table, a range that
// straddles the shared/private boundary is a normal outcome: the caller has to
// copy it a page at a time with guest_copy_read()/guest_copy_write(). Use those
// directly for a guest-supplied size rather than range-checking by hand.
//
// Reads must not unshare: a caller that only looks at a page should not make it
// private, or a guest that merely scans its own address space would pay for a
// copy of everything it touched.
static void* to_ptr_sz(rvvm_addr_t addr, size_t size)
{
    rvvm_machine_t* machine = cur_machine();

    if (!machine) {
        return (void*)(size_t)addr;
    }
    if (addr < machine->mem.addr) {
        return NULL;
    }
    rvvm_addr_t off = addr - machine->mem.addr;
    if (size > machine->mem.size || off > machine->mem.size - size) {
        return NULL;
    }
    return rvvm_ram_read_ptr_range(&machine->mem, off, size);
}

// Writable range form. Returns NULL when the range cannot be made contiguous in
// host memory - which is a normal outcome, not a fault, and the caller has to
// fall back to guest_copy_write(). With write=true the range is unshared before
// the contiguity test, so a NULL here may still have unshared pages; that is
// safe, because the fallback would have unshared exactly the same ones.
static void* to_ptr_sz_wr(rvvm_addr_t addr, size_t size)
{
    rvvm_machine_t* machine = cur_machine();

    if (!machine) {
        return (void*)(size_t)addr;
    }
    if (addr < machine->mem.addr) {
        return NULL;
    }
    rvvm_addr_t off = addr - machine->mem.addr;
    if (size > machine->mem.size || off > machine->mem.size - size) {
        return NULL;
    }
    return rvvm_ram_ptr_range(&machine->mem, off, size, true);
}

/*
 * Page-at-a-time copies between host buffers and guest RAM. These are the bottom
 * layer: to_ptr_sz() above only hands back a pointer when the range is genuinely
 * contiguous in host memory, and these are what a caller does when it is not.
 *
 * They walk the range page by page and ask for one page at a time, so a large
 * guest-supplied read costs a copy only of the pages that are not already
 * contiguous in the shared base - which, for a machine that has just booted, is
 * none of them.
 */
static void guest_copy_read(rvvm_addr_t addr, void* host_buf, size_t size)
{
    rvvm_machine_t* machine = cur_machine();
    size_t          ps;
    uint8_t*        dst = (uint8_t*)host_buf;

    if (!machine || !host_buf) {
        return;
    }
    ps = vma_page_size();
    while (size) {
        size_t      off = (size_t)(addr - machine->mem.addr);
        size_t      chunk;
        const void* src;
        if (addr < machine->mem.addr || off >= machine->mem.size) {
            return;
        }
        chunk = machine->mem.size - off;
        if (chunk > size) {
            chunk = size;
        }
        if (chunk > ps) {
            chunk = ps;
        }
        // One page at a time, so a range that is contiguous in the shared base
        // costs a bounds test and a bitmap test per page and no copying at all.
        src = rvvm_ram_const_ptr(&machine->mem, off);
        if (!src) {
            return;
        }
        memcpy(dst, src, chunk);
        dst += chunk;
        addr += chunk;
        size -= chunk;
    }
}

static bool guest_copy_write(rvvm_addr_t addr, const void* host_buf, size_t size)
{
    rvvm_machine_t* machine = cur_machine();
    size_t          ps;
    const uint8_t*  src = (const uint8_t*)host_buf;

    if (!machine || !host_buf) {
        return false;
    }
    ps = vma_page_size();
    while (size) {
        size_t off;
        size_t chunk;
        void*  dst;
        if (addr < machine->mem.addr) {
            return false;
        }
        off = (size_t)(addr - machine->mem.addr);
        if (off >= machine->mem.size) {
            return false;
        }
        chunk = machine->mem.size - off;
        if (chunk > size) {
            chunk = size;
        }
        if (chunk > ps) {
            chunk = ps;
        }
        // Unshare only the pages this write really touches - the whole point of
        // the page table, and why a large guest write costs its own size rather
        // than the guest's.
        dst = rvvm_ram_ptr(&machine->mem, off & ~(ps - 1), true);
        if (!dst) {
            return false;
        }
        memcpy((uint8_t*)dst + (off & (ps - 1)), src, chunk);
        src += chunk;
        addr += chunk;
        size -= chunk;
    }
    return true;
}

// Short cast rvvm_addr_t -> const char*
static const char* to_str(rvvm_addr_t addr)
{
    return (const char*)to_ptr(addr);
}

// Host pointer inside guest memory -> rvvm_addr_t
static rvvm_addr_t to_addr(const void* ptr)
{
    rvvm_machine_t* machine = cur_machine();

    if (!machine) {
        return (rvvm_addr_t)(size_t)ptr;
    }
    return (rvvm_addr_t)(((const uint8_t*)ptr) - ((const uint8_t*)machine->mem.data)) + machine->mem.addr;
}

#include <core/rvvm_user.h>

PUBLIC void* rvvm_user_guest_ptr(uint64_t addr)
{
    return to_ptr((rvvm_addr_t)addr);
}

PUBLIC uint64_t rvvm_user_host_ptr(const void* ptr)
{
    rvvm_machine_t* machine;

    if (!ptr) {
        return 0;
    }
    machine = cur_machine();
    if (!machine) {
        return (uint64_t)(size_t)ptr;
    }
    const uint8_t* data = (const uint8_t*)machine->mem.data;
    const uint8_t* p    = (const uint8_t*)ptr;
    if (p < data || (size_t)(p - data) >= machine->mem.size) {
        return 0;
    }
    return machine->mem.addr + (uint64_t)(p - data);
}

/* ============================================================
 * Guest virtual memory allocator
 *
 * Guest memory is a private buffer owned by the userland machine, so brk() and
 * mmap() carve ranges out of it instead of calling into the host VMA layer:
 * the host address of a guest mapping means nothing to the guest, and the MMU
 * can only serve guest memory from that one contiguous buffer.
 * ============================================================ */

/* The image, the brk heap, the mmap arena and the stack, all derived from the
 * one per-host number in <core/rvvm.h> (USERLAND_MEM_SIZE). These are the names
 * the rest of this file uses; the addresses themselves live with the size they
 * come from, because the bounds below are only checkable where all of them are. */
#define GUEST_MMAP_BASE  USERLAND_MMAP_BASE
#define GUEST_STACK_SIZE USERLAND_STACK_SIZE
#define GUEST_DYN_BASE   USERLAND_DYN_BASE
/* How much of the stack reservation is zeroed before the initial frame is built.
 * The stack grows down by writing, so nothing below the frame is ever read
 * before it is written; only the top of the reservation has to be clean (it is
 * where the frame, its alignment gap and any slack live). Zeroing the whole
 * reservation made it all resident at boot for nothing. */
#define GUEST_STACK_ZERO 0x100000UL // 1 MiB
#define GUEST_PAGE_SIZE  0x1000UL

/* Every one of those is a guest address the allocator hands out, so shrinking
 * the address space - which is what lets a 32-bit host hold a few guest
 * processes instead of one - is only safe while these hold. The failure mode if
 * one stops holding is a guest that brks or mmaps its way into the stack
 * reservation: a corruption, not a clean -EFAULT. Checked here because this is
 * the only place the stack and the mmap base are both visible. */
BUILD_ASSERT(USERLAND_MMAP_BASE < USERLAND_MEM_BASE + USERLAND_MEM_SIZE - USERLAND_STACK_SIZE);
BUILD_ASSERT(USERLAND_STACK_SIZE > GUEST_STACK_ZERO);
/* An mmap arena worth the name: a guest that mmaps one buffer must not find the
 * whole arena smaller than that buffer. */
BUILD_ASSERT(USERLAND_MEM_BASE + USERLAND_MEM_SIZE - USERLAND_STACK_SIZE - USERLAND_MMAP_BASE
             >= 16UL * 1024 * 1024);

typedef struct {
    rvvm_addr_t addr;
    size_t      size;
} guest_range_t;

#define GUEST_FREE_MAX 64

/* ============================================================
 * Guest processes
 *
 * What a guest means by a process - its pid, its parent, how it exited - is the
 * emulator's own: a host pid means nothing to a guest, and two guests in one host
 * process (the Android launcher runs several) must not see each other's. The
 * records live in the instance's registry so a parent can still find a child that
 * is already gone, which is what a zombie is and what wait4() consumes.
 *
 * How a process is *run* is separate from what it is: host_pid says a host
 * process of its own executes it (the hosts that can fork() serve a guest fork()
 * that way today), while host_pid == 0 means this address space runs it - which
 * is what a fork() served in-process will produce.
 * ============================================================ */

/* How many descriptors a guest process may have tracked. Beyond it a descriptor
 * behaves as if the table did not exist: whoever closes it, closes it. */
#define USERLAND_FD_TABLE_MAX 4096

/* Descriptors this userland serves from its own objects rather than a host fd
 * (a pty end, a /dev entry). The fd table's close path needs to know, and it
 * comes long before the implementations (see the pty section). */
struct userland_pty;
struct rvvm_userland;   // The context type itself is defined further below
static bool userland_pty_by_fd(int fd, struct userland_pty** out_pty, bool* out_master);
static void userland_pty_ref(struct userland_pty* pty, bool master);
static void userland_pty_release(struct userland_pty* pty, bool master);
static bool userland_pty_readable(struct userland_pty* pty, bool master);
static int  userland_pty_open_master(void);
static int  userland_pty_open_slave(uint32_t index);
// A controlling terminal is claimed and dropped from three places (TIOCSCTTY /
// TIOCNOTTY, setsid, and the teardown of the address space that owned it), so
// its implementation lives with the pty section but is named here.
static void userland_clear_ctty(struct rvvm_userland* ctx);
static bool userland_dev_by_fd(int fd, int* out_dev);
static int  userland_dev_fd(int dev);
/* The thread on this host thread was ended (see current_user_thread). Used by
 * the blocking read helpers above its definition. */
static bool userland_thread_finished(void);
static int64_t userland_pty_read(struct userland_pty* pty, bool master, void* buf,
                                 size_t count, bool block);
static int64_t userland_pty_write(struct userland_pty* pty, bool master, const void* buf,
                                  size_t count, struct rvvm_userland* ctx, bool block);
static int64_t userland_dev_read(int dev, void* buf, size_t count, bool block);
static int64_t userland_dev_write(int dev, const void* buf, size_t count);
static bool userland_sim_fd(int host_fd);
static bool userland_own_fd(int host_fd);
/* One read/write through the same dispatch read(2)/write(2) use: a pty end and
 * a /dev entry are served here, the console from the virtual TTY, and the rest
 * by the host descriptor behind the guest's number. sendfile(2) needs this
 * because both of its descriptors are ordinary guest fds. */
static int64_t userland_read_fd(struct rvvm_userland* ctx, int fd, void* buf,
                                size_t count, bool block);
static int64_t userland_write_fd(struct rvvm_userland* ctx, int fd, const void* buf,
                                 size_t count, bool block);

/* ============================================================
 * procfs (/proc) the userland serves itself
 *
 * A userland guest runs on a directory tree the host materializes, which has no
 * kernel behind it: /proc exists as a plain (empty) directory, so `ps`, `top`
 * and every tool that walks it see nothing - and `ps` in particular is handed
 * by busybox, which reads /proc/<pid>/{stat,status,cmdline} for every pid it
 * finds. The process registry (see rvvm_process_t) already knows every process
 * of this run and its job-control identity, so the files are generated here
 * from that registry rather than from a host file system.
 *
 * The files live behind descriptors of a reserved number range, exactly like
 * the /dev nodes: the guest's number is an ordinary slot of the fd table, the
 * payload is one of these records, and read()/lseek()/fstat()/close() dispatch
 * on it (see userland_proc_by_fd).
 * ============================================================ */
#define RVVM_PROC_FD_BASE  0x7D000000   /* far above any host fd or /dev node */
#define RVVM_PROC_FD_MAX   64
#define RVVM_PROC_PID_MAX  256          /* Processes one snapshot can carry     */
#define RVVM_PROC_NAME_MAX 64           /* Longest leaf name we serve           */
#define RVVM_PROC_BUF_MAX  4096         /* Biggest generated file (status)      */
#define RVVM_PROC_CMDLINE_MAX 256       /* argv snapshot kept per process        */

struct rvvm_userland;
static uint64_t userland_monotonic_ns(void);   // defined with the guest timers
/* Whether @fd (a host-fd-table payload) is a procfs descriptor, and its
 * reference/release pair. The fd table's own close path (which is defined long
 * before the procfs section) needs them: a procfs descriptor rides on an
 * emulator object, not a host fd, so it is released here rather than closed. */
static bool userland_proc_is_fd(int fd);
static void userland_proc_fd_ref(int fd);
static void userland_proc_fd_release(int fd);
/* The same question for an eventfd's counter object (see the eventfd section):
 * the per-descriptor flag path is defined before it and has to recognise one. */
static bool userland_eventfd_is_fd(int fd);
static int64_t userland_proc_getdents(int fd, void* out, size_t size);
static int64_t userland_proc_read(int fd, void* buf, size_t count);
static int64_t userland_proc_lseek(int fd, int64_t off, int whence);
/* The synthetic fd for a procfs directory or file, or a negative UAPI errno.
 * Defined with the rest of the procfs section. */
static rvvm_addr_t userland_proc_open_path(const char* abs, uint32_t self_pid,
                                           int flags, bool cloexec);
/* The pid of the process on this host thread - what "/proc/self" resolves to.
 * Used by the path syscalls that run before the procfs section is defined. */
static uint32_t userland_current_pid(void);
/* Whether @abs names a procfs path, and what stat(2)/readlink(2) report for it.
 * False means "not ours", and the caller continues with the host. */
static bool userland_proc_path_stat(const char* abs, uint32_t self_pid, bool follow,
                                    struct stat* st);
/* 1 = ours and *out holds the target length, 0 = ours but not a symlink (the
 * caller answers EINVAL), 2 = ours and there is no name to give (the caller
 * answers ENOENT), -1 = not ours. */
static int userland_proc_readlink(const char* abs, uint32_t self_pid, char* buffer,
                                  size_t size, rvvm_addr_t* out);

/* One slot of a process's fd table: the host fd it rides on, plus the flags that
 * belong to the slot rather than to what it points at.
 *
 * Sharing the *open file description* is the host's business - dup(2) makes the
 * host hand out another fd on the same description, so offsets and status stay
 * shared without this table modelling any of it. What the host cannot do is the
 * per-process side: which slots a process holds, which of them execve() closes,
 * and which host fd a guest fd actually is - because two guest processes in one
 * host process cannot both own host fd 1.
 *
 * Every slot owns the host number it names: a fork()ed child gets its own copy
 * of each descriptor (see userland_fd_table_inherit), so closing one side never
 * takes the number away from the other. What is shared is the *open file
 * description*, not the number. */
/* What a slot's number is a name of. The console used to be a slot like the
 * others, holding the host's own 0/1/2 - which is how two number spaces came
 * to share one set of numbers: a plain file the host handed out number 0 (a core
 * launched with its standard handles detached has no stdin to skip) landed on
 * the console's own handle, and dup(2) of it then copied the console instead of
 * the file. Saying what a slot *is* keeps the guest's numbers and the host's
 * apart, and lets the console be an attach rather than a borrowed handle. */
typedef enum {
    FD_BACKEND_HOST    = 0,   // a host descriptor; the slot's fd is that number
    FD_BACKEND_SIM     = 1,   // an object this userland serves: a pty end, a
                               // /dev entry, a generated /proc file, a socket
                               // anchor. The fd field is this layer's own number
    FD_BACKEND_CONSOLE = 2,   // the run's console (see userland_console)
} rvvm_fd_backend_t;

typedef struct {
    int  fd;       // The host fd (HOST) or this layer's own number (SIM); unused
                   // by CONSOLE, which is an attach rather than a handle
    bool cloexec;  // FD_CLOEXEC: execve() closes this slot
    bool used;     // The slot holds a descriptor
    // What the number is a name of. A console is the run's screen, not a
    // descriptor: reads come from the keyboard (rvvm_user_tty_input) and writes
    // are parsed by the VTerm, never from the host process's own std handles. It
    // is cleared the moment a real descriptor is put on the number - `cmd < file`
    // then reads the file, which is the whole point of the distinction - and
    // dup(2) of a console slot is a console, on whatever number it lands.
    rvvm_fd_backend_t backend;
    // The guest's open-file flag word, for the descriptors this userland serves
    // itself (a pty end, a /dev entry, the console). A host descriptor's flags
    // live where they are acted on - the host, which keeps the guest's own word
    // per fd - so this stays 0 for them and F_GETFL asks the host instead.
    uint32_t flags;
    // The anchor generation this slot was filed under, or 0 for a descriptor that
    // rides on no anchor (a console, a plain host fd, an emulator-owned object).
    // Purely diagnostic since the anchor numbers moved to their own range: the
    // fd Wr trace and /proc/<pid>/fd peers read it, nothing decides on it.
    uint64_t anchor_gen;
    // Whether *this slot* holds a reference on the anchor it names. The
    // reference is what keeps the anchor's number out of the CRT's free list
    // while a slot points at it, so taking and dropping it has to be driven by
    // the slot that took it - not by asking what the number looks like now,
    // which is how the two sides drifted apart: the inherit side took a
    // reference only for a socket anchor, while close dropped one
    // unconditionally, and the surplus release handed the number back to the
    // CRT while another process' slot still named it.
    //
    // Only socket anchors need one: an ordinary file's host descriptor is the
    // file, open, and the CRT cannot reuse its number while it is.
    bool holds_anchor_ref;
    // The guest path this descriptor was opened with, or NULL when the
    // descriptor does not name a file (a socket, a pipe, a console) or when
    // this layer does not know it. It exists for /proc/<pid>/fd/<n>, whose whole
    // job is to tell a process the name of a descriptor it holds - apk reads
    // that link to find where the file it just wrote went, and builds a
    // destination from the answer.
    //
    // A pointer, not a buffer: the table has USERLAND_FD_TABLE_MAX slots per
    // process and a UAPI_PATH_MAX array in each would cost 16 MB of address
    // space for a process that may hold three descriptors. Each slot owns its
    // own string, so a dup or a fork copies it and a close frees it, and no two
    // slots ever share storage.
    char* path;
} rvvm_fd_entry_t;
typedef struct rvvm_process {
    uint32_t     pid;         // Guest-visible process id
    uint32_t     ppid;        // Its parent's pid (a root reports USERLAND_ROOT_PARENT_ID)
    int          host_pid;    // Host process running it, 0 = this address space
    bool         run_root;    // The process the host launched: its exit ends the run
    uint32_t     refs;        // Registry plus every thread/waiter holding a pointer
    uint32_t     exited;      // Its exit_status below is valid
    int          exit_status; // wait(2) status word
    uint32_t     vfork_done;  // It execed or exited: a vfork() parent stops waiting
    rvvm_event_t exit_event;  // Woken when it exits (or vfork_done turns), for wait4()

    // --- Job control ---
    // A process group and a session are what the terminal's line discipline
    // signals: ^C goes to the foreground *group*, not to whichever process
    // happened to be reading. Both are ids out of the same pid space (a group
    // id is the pid of its leader), so no extra table is needed - a process is
    // identified by pid, and its group by pgid.
    uint32_t     pgid;        // Its process group (== its own pid when it leads one)
    uint32_t     sid;         // Its session (== its own pid for a session leader)
    // Stopped by SIGTSTP/SIGSTOP/SIGTTIN/SIGTTOU and waiting for SIGCONT. A
    // stopped process is parked, not exited: its exit_status is meaningless
    // until it really exits, which is exactly what WIFSTOPPED reports.
    uint32_t     stopped;
    int          stop_signal; // Which signal stopped it (the wait status reports it)
    uint32_t     stop_reported; // A wait4(WUNTRACED) already told its parent
    uint32_t     continued;   // SIGCONT arrived; a wait4(WCONTINUED) waiter consumes it

    struct rvvm_userland* child_ctx; // The address space an in-process fork()ed
                                // child runs in: its threads are registered
                                // there, not in the parent's, so a signal that
                                // ends this process has to stop them through
                                // it. Valid while the process is not exited
                                // (its machine dies with its last thread); set
                                // by the fork path only.
    struct rvvm_userland* parent_ctx; // The context its parent runs in, so an
                                // exit/stop/continue can raise SIGCHLD there.
                                // NULL for the run's root, which has no parent.

    // --- What /proc reports about it (see the procfs section) ---
    // The image's short name (Linux TASK_COMM_LEN), the argv strings joined by
    // NULs, and the monotonic time it was launched. Set at launch and at every
    // successful execve() by userland_proc_set_image(); a fork()ed child starts
    // with a copy (see the record-copying in the clone path).
    char         comm[16];
    char         cmdline[RVVM_PROC_CMDLINE_MAX];
    uint16_t     cmdline_len;
    uint64_t     start_ms;    // Monotonic milliseconds, for /proc/<pid>/stat
} rvvm_process_t;

typedef struct {
    rvvm_hart_t*    cpu;
    rvvm_process_t* proc;         // The process this thread belongs to
    uint32_t*       child_cleartid;
    uint32_t        tid;          // Guest-visible thread id
    uint32_t        finished;     // Set by userland shutdown to stop this vCPU
    // What host call it is parked in, if any ("connect", "socket read", ...).
    // Diagnostic only: it is what "fork: child threads linger" prints so a
    // leaked machine names the call that would not come back.
    const char*     wait_note;
} rvvm_user_thread_t;

/* ============================================================
 * Userland instance context
 *
 * This module keeps all of its per-guest state on file-scope statics, which
 * makes it a de-facto singleton: a second guest would fight the first one for
 * the address-space allocator, the thread registry and the callbacks.
 *
 * rvvm_userland_t is where that state belongs instead - one instance per
 * rvvm_machine_t, attached through the machine's userdata slot. The fields
 * mirror the file-scope globals one-for-one, so migrating them is a mechanical
 * rename rather than a redesign.
 *
 * Staged migration: the struct is introduced and attached to the machine here,
 * while the globals it shadows are still the ones in use, so this step changes
 * no behaviour. Later steps move one group at a time into the context.
 * ============================================================ */

/* ============================================================
 * Asset mount: directory fds
 *
 * Everywhere else in this file a guest fd *is* a host fd, and the host opens
 * whatever the guest asked for. An asset directory breaks that: the tree is not a
 * directory on the host at all (it lives inside the app package), so there is no
 * host fd to hand out. The mount therefore hands out a synthetic fd from a
 * reserved range and keeps the fd -> enumeration-handle mapping here;
 * getdents64(), close() and fstat() consult it before falling through to the
 * host.
 * ============================================================ */
#define RVVM_ASSET_DIR_FD_BASE  0x7A000000  /* far above any host fd */
#define RVVM_ASSET_DIR_MAX      8
#define RVVM_ASSET_DIR_NAME_MAX 256

/* Descriptors the mount handed out and has not seen closed. The emulator runs no
 * process teardown, so these are what a run that ends mid-read would otherwise
 * leave behind; see the sweep in userland_destroy(). */
#define RVVM_ASSET_FD_MAX       64

/* DT_* values, as getdents64 callers expect them. DT_UNKNOWN leaves the type to
 * the reader, which the mount answers through stat(). */
#define RVVM_DT_UNKNOWN 0
#define RVVM_DT_CHR     2
#define RVVM_DT_DIR     4
#define RVVM_DT_REG     8
#define RVVM_DT_LNK     10

typedef struct {
    int      fd;            /* synthetic fd the guest holds; 0 = free slot      */
    void*    dir;           /* host enumeration handle                          */
    uint32_t phase;         /* 0 = ".", 1 = "..", 2.. = host entries            */
    uint64_t ino;           /* handed out as d_ino / d_off                      */
    uint8_t  pending_type;
    bool     has_pending;   /* pending holds an entry already pulled from the host */
    char     pending[RVVM_ASSET_DIR_NAME_MAX];
} rvvm_asset_dir_t;

/* ============================================================
 * Guest rootfs shadow: directory replay
 *
 * A directory in the guest rootfs is a real host directory *plus* the archive's
 * symlinks, which no host directory can hold (Windows needs a privilege to
 * create one, and a minirootfs has 335 of them). The guest's fd stays the host's
 * own directory fd - so lseek()/fstat()/fchdir() need no synthetic branch at
 * all - and this table only remembers how much of the shadow's part of the
 * listing has been handed out. Emitting it before the host walk is what makes
 * "ls /bin" show the applet links.
 * ============================================================ */
#define RVVM_SHADOW_DIR_MAX      8
#define RVVM_SHADOW_DIR_NAME_MAX 256

typedef struct {
    int      fd;           /* host dir fd the guest holds; 0 = free slot       */
    uint32_t dir_index;    /* shadow entry index of the directory              */
    uint32_t next_child;   /* shadow child to consider next                    */
    /* A directory whose listing the core supplies by itself, rather than one the
     * archive knows - /dev, whose devices are synthesized and so exist nowhere
     * in the host tree. NULL for an archive directory. */
    const char* const* names;
    uint32_t name_count;
    uint32_t name_next;
    uint64_t ino;          /* handed out as d_ino/d_off                        */
    bool     links_done;   /* the core's part is exhausted, the host owns the rest */
    bool     has_pending;  /* pending holds a name already pulled from the index */
    uint8_t  pending_type;
    char     pending[RVVM_SHADOW_DIR_NAME_MAX];
} rvvm_shadow_dir_t;

/* ============================================================
 * Memory filesystem descriptors
 *
 * A descriptor on a tmpfs names an inode of one mount's storage, not a host fd:
 * the module is asked by inode (rvvm_memfs_read_at and friends), so what has to
 * live between two syscalls - the cursor, the guest flags, and the inode
 * reference that keeps the file alive across a rename or an unlink - lives here,
 * and the number the guest sees is one of this layer's own. The storage is
 * referenced as well (rvvm_memfs_ref), so a descriptor keeps reading across an
 * unmount of the mount point it was opened through.
 *
 * 256 open files on one tmpfs is far more than a guest holds at once; past that
 * open() answers EMFILE rather than growing a table per run.
 * ============================================================ */
#define RVVM_MEMFS_FD_BASE  0x7E000000  /* far above any host fd */
#define RVVM_MEMFS_FD_MAX   256

typedef struct {
    int           fd;      /* RVVM_MEMFS_FD_BASE + slot; 0 = free slot         */
    rvvm_memfs_t* fs;      /* the mount's storage, one reference held          */
    uint32_t      ino;     /* the inode this descriptor names, pinned          */
    uint64_t      off;     /* read/write cursor                                */
    uint32_t      pos;     /* getdents cursor (see rvvm_sys_memfs_getdents)    */
    uint32_t      flags;   /* guest open flags, for F_GETFL                    */
    uint8_t       kind;    /* rvvm_memfs_kind_t, captured at open              */
} rvvm_memfs_fd_t;

/* One descriptor the procfs hands out (see the "procfs" section). A directory
 * carries a snapshot of the pid list taken when it was opened - a listing that
 * changed under the reader mid-walk would be worse than a slightly stale one -
 * plus the fixed names the core knows; a file carries its generated text and a
 * read cursor. refs counts the slots reaching it (a dup, or a fork() that could
 * not make a host copy), like a pty end. */
typedef struct {
    int      fd;          /* RVVM_PROC_FD_BASE + slot; 0 = free               */
    uint32_t refs;
    bool     is_dir;
    bool     is_root;     /* A /proc root listing (fixed names are pid-less)   */
    bool     fds_as_links;/* a /proc/<pid>/fd listing: pids[] hold fd numbers  */
    // A regular file: the text generated at open, and how much was read.
    char*    data;
    size_t   size;
    size_t   pos;
    // A directory: the pids found when it was opened, and how far the walk got.
    uint32_t pids[RVVM_PROC_PID_MAX];
    uint32_t pid_count;
    uint32_t phase;       /* 0 ".", 1 "..", then names[], then pids[]          */
    const char* const* names;
    uint32_t name_count;
    uint64_t ino;         /* getdents cursor (d_ino/d_off), dirs only          */
    uint32_t ino_stable;  /* st_ino, from the path it was opened by            */
} rvvm_proc_fd_t;

// Virtual TTY input ring (cooked bytes waiting for the guest) and the
// canonical line buffer under construction. Both are small: this is an
// interactive console, not a pipe.
#define TTY_IN_RING 4096
#define TTY_IN_LINE 1024

/*
 * c_cc: the control characters a terminal's line discipline acts on, indexed the
 * way the guest ABI does (asm-generic). A zero entry is _POSIX_VDISABLE: the key
 * is data, not a control character.
 *
 * Those values are not decoration. An interactive line editor runs the terminal
 * in raw mode - ICANON, ECHO and ISIG all off - and then has to recognise its own
 * keys from the bytes it reads, comparing them against the c_cc it got from
 * TCGETS. busybox's ash does exactly that (libbb/lineedit.c, the default branch:
 * "initial_settings.c_cc[VINTR] != 0 && ic_raw == initial_settings.c_cc[VINTR]"),
 * so a TCGETS that reports VINTR = 0 leaves ^C at an idle prompt as a dead key:
 * the shell never sees a signal (ISIG is off) and never matches the byte either.
 */
#define TTY_CC_VINTR   0
#define TTY_CC_VERASE  2
#define TTY_CC_VEOF    4
#define TTY_CC_VSUSP   10
#define TTY_CC_NCCS    32

/* What a Linux tty answers before the guest changes anything (asm-generic
 * defaults). VMIN/VTIME stay in the array because the guest reads them back, but
 * the emulated read never blocks on a count. */
static void tty_cc_init(uint8_t cc[TTY_CC_NCCS])
{
    memset(cc, 0, TTY_CC_NCCS);
    cc[0]  = 0x03;   // VINTR     ^C
    cc[1]  = 0x1C;   // VQUIT     ^backslash
    cc[2]  = 0x7F;   // VERASE    DEL
    cc[3]  = 0x15;   // VKILL     ^U
    cc[4]  = 0x04;   // VEOF      ^D
    cc[6]  = 0x01;   // VMIN      1
    cc[8]  = 0x11;   // VSTART    ^Q
    cc[9]  = 0x13;   // VSTOP     ^S
    cc[10] = 0x1A;   // VSUSP     ^Z
    cc[12] = 0x12;   // VREPRINT  ^R
    cc[13] = 0x0F;   // VDISCARD  ^O
    cc[14] = 0x17;   // VWERASE   ^W
    cc[15] = 0x16;   // VLNEXT    ^V
}

/* ECHOCTL's notation for a control character: "^X" (and "^?" for DEL), then
 * CRLF because that is what a terminal echoes. The key can be any byte the guest
 * put in VINTR/VSUSP - "stty intr ^X" has to echo ^X, not the default ^C. */
static void tty_caret_note(uint8_t c, char out[4])
{
    out[0] = '^';
    out[1] = (char)(c == 0x7F ? '?' : (c + 0x40));
    out[2] = '\r';
    out[3] = '\n';
}

/* ============================================================
 * Mounts
 *
 * What answers a guest path, and which kind of answer it is. This replaces a
 * five-element array of directories that skipped the hostfs prefix, and the
 * replacement is worth the shape because the kinds are not the same thing and
 * the array could not say which was which:
 *
 *   RVVM_MOUNT_CORE    the core synthesizes the whole subtree. /proc is
 *                      userland_proc_*, /dev is userland_dev_* and the pty pair.
 *                      No host file is involved, and prefixing one would aim at
 *                      a directory nobody made.
 *   RVVM_MOUNT_HOSTFS  the host's own tree, reached directly - a host directory
 *                      mounted at a guest path of its own, and the reason a
 *                      prefix is not simply applied to everything.
 *   RVVM_MOUNT_MEMFS   storage the core owns: a rvvm_memfs_t, private to the run
 *                      and bounded by whatever size= the mount asked for. What a
 *                      tmpfs mount becomes - a host directory would outlive the
 *                      run and could not be bounded, which is the one thing a
 *                      tmpfs promises not to be.
 *   RVVM_MOUNT_ROOTFS  nothing answers. What rvvm_path_owner() reports for a path
 *                      no row covers, which is only reachable when there is no
 *                      namespace to ask - it is not a row, and the run's own root
 *                      is one now.
 *
 * The root row is /, and it is built at run time rather than copied from a
 * constant because where its bytes are is decided then: RVVM_MOUNT_HOSTFS with the
 * prefix directory when the host named one, RVVM_MOUNT_MEMFS with an empty
 * filesystem when it did not. That second case is what "this run has no rootfs"
 * means - a mount at "/" that is empty, not a namespace that switches translation
 * off - and it is what lets the root be one more row with one more provider. See
 * mount_row_is_root(), rvvm_user_set_prefix() and userland_root_backing_sync().
 *
 * The table is per context and seeded from a constant, and mount(2)/umount2(2)
 * edit it. /proc/mounts is generated from it rather than shipped as a string in
 * the archive: that string claimed six mounts, one of which (devpts) nothing
 * implements, and a guest's mount(1), df and /proc/mounts all believed it.
 */
typedef enum {
    RVVM_MOUNT_ROOTFS = 0,
    RVVM_MOUNT_CORE,
    RVVM_MOUNT_HOSTFS,
    RVVM_MOUNT_MEMFS,
} rvvm_mount_provider_t;

#define RVVM_MOUNT_MAX      16
#define RVVM_MOUNT_PATH_MAX  64
#define RVVM_MOUNT_OPT_MAX   48

/* What the default /tmp and /var/tmp are bounded to. A tmpfs is storage the run
 * owns, and the one thing a tmpfs promises is a bound - a guest writing without
 * one would spend the host's memory to the last page before it saw an error. A
 * fixed count rather than a share of RAM, for the reason memfs_parse_size()
 * refuses percentages: there is no machine memory here to take a share of, only
 * bytes this filesystem hands out. Large enough for what guests put in /tmp -
 * package managers, build trees - and small enough that a runaway write stops
 * somewhere. */
#define RVVM_TMPFS_DEFAULT_SIZE (262144ull * 1024)

/* The mount point the procfs name operations answer at. They are attached only
 * to the row whose path is this one (see mount_row_set_fs), and the name syscalls
 * hand the ops a mount-relative path, which the ops reconstruct into the
 * guest-absolute path the proc parser expects. */
#define RVVM_PROC_MOUNT_POINT "/proc"

/* The same for the /dev row, whose name operations are refusals too: the
 * devices it serves are generated objects, not names a guest can change. */
#define RVVM_DEV_MOUNT_POINT "/dev"
/* Longest host directory a row can name. Longer than the guest-path bound because
 * a host path is the longer of the two (a build tree inside a user profile), and
 * a source longer than this is refused rather than truncated: a mount that quietly
 * points at a prefix of the directory asked for is worse than one that fails. */
#define RVVM_MOUNT_HOST_MAX 1024

typedef struct {
    char                  path[RVVM_MOUNT_PATH_MAX];
    char                  fstype[24];
    char                  options[RVVM_MOUNT_OPT_MAX];
    rvvm_mount_provider_t provider;
    /* The storage of a RVVM_MOUNT_MEMFS row, NULL for every other kind: the
     * core's own filesystem for that mount point, freed when the row goes. A
     * field in the row rather than an index into a side table because the row's
     * lifetime is exactly the filesystem's. */
    rvvm_memfs_t*         memfs;
    /* Where a RVVM_MOUNT_HOSTFS row's bytes are, when they are not simply the
     * host's tree at the same path.
     *
     * Empty means exactly that: the host's own tree at the same path, which is
     * what a HOSTFS row built by hand would be. Non-empty is a
     * host directory mounted at a guest path of its own, which is what
     * rvvm_user_mount_hostfs() and mount -t hostfs build: the WSL drvfs / MinGW /c
     * shape, where the guest's namespace says where and the host's says what.
     *
     * Last in the struct so the default rows' positional initializers - one
     * brace per row, four fields - keep meaning what they meant. */
    char                  host_path[RVVM_MOUNT_HOST_MAX];
    /* The name operations of the filesystem this row is, with what they operate
     * on - a view in the rvvm_fs.h shape, set from the storage when the row is
     * built or its backing changes. Today a MEMFS row's view of its memfs; NULL
     * for a row the core synthesizes (proc, dev) and for one that is a window
     * onto the host tree, whose name operations are not this shape yet. The
     * name syscalls dispatch on this field rather than on the provider column:
     * "does the row answer names itself" is the question, and "which provider"
     * is how it happens to be true. The view owns nothing - the storage above
     * does - so mount_row_release() is unchanged by it. */
    const rvvm_fs_ops_t*  ops;
    void*                 priv;
} rvvm_mount_t;

/* Point a row's dispatch at its storage. Called wherever the storage is set or
 * replaced: the defaults' build, mount_row_add() and the root's backing change. */
static const rvvm_fs_ops_t* procfs_fs_ops(void);
static const rvvm_fs_ops_t* devfs_fs_ops(void);

/* The sysfs this core generates, built into a read-only storage at run start:
 * the same moment Linux's kernel builds its own. The tree is the minimal set a
 * guest's tools walk - the class and device skeletons, the one hart's online
 * state - and it grows by being generated here, not by a guest writing into
 * it: the storage stays read-only for the life of the mount, which is what
 * makes "ro" in the row's options a report rather than a wish. */
static void sysfs_populate(rvvm_memfs_t* fs)
{
    rvvm_fs_t view = rvvm_fs_view_memfs(fs);
    size_t    done = 0;

    /* The population is the generation: the kernel writes sysfs before the
     * guest runs, and so does this. The storage is read-only again before
     * anything can see the row. */
    rvvm_memfs_set_read_only(fs, false);
    rvvm_fs_mkdir(&view, "/class", 0755);
    rvvm_fs_mkdir(&view, "/class/net", 0755);
    rvvm_fs_mkdir(&view, "/devices", 0755);
    rvvm_fs_mkdir(&view, "/devices/system", 0755);
    rvvm_fs_mkdir(&view, "/devices/system/cpu", 0755);
    rvvm_fs_mkdir(&view, "/devices/system/cpu/cpu0", 0755);
    rvvm_fs_create_file(&view, "/devices/system/cpu/online", 0444);
    rvvm_fs_write(&view, "/devices/system/cpu/online", 0, "0\n", 2, &done);
    rvvm_fs_create_file(&view, "/devices/system/cpu/cpu0/online", 0444);
    rvvm_fs_write(&view, "/devices/system/cpu/cpu0/online", 0, "1\n", 2, &done);
    rvvm_memfs_set_read_only(fs, true);
}

static void mount_row_set_fs(rvvm_mount_t* m)
{
    m->ops  = NULL;
    m->priv = NULL;
    if (m->provider == RVVM_MOUNT_MEMFS && m->memfs) {
        rvvm_fs_t view = rvvm_fs_view_memfs(m->memfs);
        m->ops  = view.ops;
        m->priv = view.priv;
    } else if (m->provider == RVVM_MOUNT_CORE &&
               !strcmp(m->path, RVVM_PROC_MOUNT_POINT)) {
        /* The core rows whose name operations the shared shape can carry:
         * the refusals. A proc or dev mounted elsewhere is still a recorded,
         * reported row that serves nothing - which is what mount_e2e pins. */
        m->ops = procfs_fs_ops();
    } else if (m->provider == RVVM_MOUNT_CORE &&
               !strcmp(m->path, RVVM_DEV_MOUNT_POINT)) {
        m->ops = devfs_fs_ops();
    }
}

/* The run's mount namespace: ONE of these per run, shared by every process in
 * it, refcounted because a child outlives the process that forked it.
 *
 * Per-context was the first attempt and it is wrong in a way only a test shows.
 * A mount is a property of a namespace, not of a process, and busybox's mount is
 * a forked child that mounts and exits: with the table in the context, the mount
 * was recorded in a copy that died with the child, so mount(2) returned success,
 * umount(2) then said EINVAL because nothing was mounted, and /proc/mounts never
 * mentioned it. Linux has the same shape - CLONE_NEWNS shares a namespace across
 * processes - and the id space below is shared for the same reason: two branches
 * of a fork tree that advance a counter per process hand out the same number
 * twice.
 *
 * Locked because a mount can arrive on one thread while another's syscall reads
 * the table, and unlike the id space this one is genuinely mutated at runtime.
 */
typedef struct rvvm_mount_ns {
    spinlock_t    lock;
    uint32_t      refs;
    unsigned      count;
    rvvm_mount_t  mounts[RVVM_MOUNT_MAX];
} rvvm_mount_ns_t;

/*
 * The run's UTS name: what uname(2) reports as nodename/domainname, shared by
 * every process of the run and refcounted, exactly like the mount namespace.
 *
 * It cannot live in the per-process context: `hostname web` runs in a child
 * process, and a copy there would succeed and change nothing the shell behind
 * it can see. Linux puts these two strings in the UTS namespace; so does this.
 */
typedef struct rvvm_uts_ns {
    spinlock_t    lock;
    uint32_t      refs;
    char          hostname[65];
    char          domainname[65];
} rvvm_uts_ns_t;

static struct rvvm_uts_ns* userland_utsns_new(void)
{
    struct rvvm_uts_ns* ns = safe_new_obj(rvvm_uts_ns_t);
    /* RVVM_HOSTNAME names the run - the supervisor fills it from the instance
     * label, so `us start web` boots a machine that calls itself "web". */
    const char* host = getenv("RVVM_HOSTNAME");
    *ns = (struct rvvm_uts_ns){
        .lock = SPINLOCK_INIT,
        .refs = 1,
    };
    rvvm_strlcpy(ns->hostname, (host && host[0]) ? host : "rvvm-user",
                 sizeof(ns->hostname));
    return ns;
}

static void userland_utsns_ref(struct rvvm_uts_ns* ns)
{
    if (ns) {
        atomic_add_uint32(&ns->refs, 1);
    }
}

static void userland_utsns_unref(struct rvvm_uts_ns* ns)
{
    if (ns && atomic_sub_uint32(&ns->refs, 1) == 1) {
        free(ns);
    }
}

static void userland_utsns_name(struct rvvm_uts_ns* ns, char* hostname,
                                char* domainname, size_t len)
{
    if (!ns) {
        rvvm_strlcpy(hostname, "rvvm-user", len);
        if (domainname) {
            domainname[0] = '\0';
        }
        return;
    }
    spin_lock(&ns->lock);
    rvvm_strlcpy(hostname, ns->hostname, len);
    if (domainname) {
        rvvm_strlcpy(domainname, ns->domainname, len);
    }
    spin_unlock(&ns->lock);
}

/* Defined with the mount syscalls; the defaults below ask for it, because a
 * tmpfs row's options are written from the storage rather than from the request. */
static void tmpfs_options(char* options, size_t size, rvvm_memfs_t* memfs, bool read_only);

static struct rvvm_mount_ns* userland_mountns_new(const char* root_host_dir)
{
    /* SPINLOCK_INIT is a brace initializer, so the whole struct goes down in one
     * shot rather than field by field - and these come with it. Every row but the
     * root is a constant: /dev and /proc the core synthesizes, /sys a generated
     * read-only view, /tmp and /var/tmp memory filesystems whose storage is built
     * below - and none of them depends on where this run's root lives. The memory
     * rows' options are rewritten from their storage once it exists, so the string
     * a guest reads in /proc/mounts is the one the storage wrote. */
    static const rvvm_mount_t defaults[] = {
        { "/dev",     "devtmpfs", "rw,nosuid,size=65536k,mode=755",         RVVM_MOUNT_CORE   },
        { "/sys",     "sysfs",   "ro,relatime",                            RVVM_MOUNT_MEMFS  },
        { "/proc",    "proc",    "rw,nosuid,nodev,noexec,relatime",        RVVM_MOUNT_CORE   },
        { "/tmp",     "tmpfs",   "rw,relatime",                            RVVM_MOUNT_MEMFS  },
        { "/var/tmp", "tmpfs",   "rw,relatime",                            RVVM_MOUNT_MEMFS  },
        /* POSIX shared memory lives here, and everything that names it
         * (sem_open, shm_open, or a tool that lists the namespace) expects the
         * directory to be a tmpfs mount rather than a plain directory. */
        { "/dev/shm", "tmpfs",   "rw,relatime",                            RVVM_MOUNT_MEMFS  },
    };
    struct rvvm_mount_ns* ns = safe_new_obj(rvvm_mount_ns_t);
    unsigned              i;

    *ns = (struct rvvm_mount_ns){
        .lock  = SPINLOCK_INIT,
        .refs  = 1,
        .count = STATIC_ARRAY_SIZE(defaults) + 1,
    };
    /* The root is built rather than copied, because it is the one row whose
     * backing is decided at run time: the prefix directory when the host named
     * one, an empty memory filesystem when it did not. That second case is what
     * "this run has no rootfs" means now - not a namespace that switches
     * translation off, but a mount at "/" with nothing in it yet, so a program
     * that needs no files at all can run against nothing and a program that wants
     * somewhere to write has a filesystem that dies with the run. */
    rvvm_strlcpy(ns->mounts[0].path, "/", sizeof(ns->mounts[0].path));
    if (root_host_dir) {
        rvvm_strlcpy(ns->mounts[0].fstype, "rootfs", sizeof(ns->mounts[0].fstype));
        rvvm_strlcpy(ns->mounts[0].options, "rw,relatime", sizeof(ns->mounts[0].options));
        ns->mounts[0].provider = RVVM_MOUNT_HOSTFS;
    } else {
        rvvm_strlcpy(ns->mounts[0].fstype, "tmpfs", sizeof(ns->mounts[0].fstype));
        rvvm_strlcpy(ns->mounts[0].options, "rw,relatime", sizeof(ns->mounts[0].options));
        ns->mounts[0].provider = RVVM_MOUNT_MEMFS;
        ns->mounts[0].memfs    = rvvm_memfs_create(false, 0);
        mount_row_set_fs(&ns->mounts[0]);
        if (!ns->mounts[0].memfs) {
            /* Nearly unreachable - safe_new_obj() above would already have aborted
             * on a machine this short of memory - and a namespace whose root has no
             * storage is still better than no namespace at all: the row answers
             * nothing, which is what an empty root answers, and the guest is told
             * rather than left to work it out. */
            rvvm_warn("no memory for the root filesystem; this run has no / to speak of");
        }
    }
    memcpy(ns->mounts + 1, defaults, sizeof(defaults));
    /* The tmpfs rows get the storage their type promised, here where the root's
     * is built too: a static constant cannot hold a pointer to something the run
     * owns. The options are then written from that storage, so /proc/mounts
     * reports the size the guest is really under - and on the way it drops
     * nosuid and nodev, because nothing here enforces them (mount(2) refuses
     * the flags) and a row reporting them would be the kind of lie this table
     * exists to stop telling. A row whose storage could not be built answers
     * nothing, exactly like the memory-backed root without storage above. */
    for (i = 1; i < ns->count; ++i) {
        rvvm_mount_t* m = &ns->mounts[i];
        if (m->provider == RVVM_MOUNT_MEMFS && !m->memfs) {
            if (!strcmp(m->fstype, "sysfs")) {
                /* A generated view, not a budget: read-only for its whole life,
                 * and no size= because nothing a guest stores is bounded here -
                 * there is nothing a guest stores at all. */
                m->memfs = rvvm_memfs_create(true, 0);
                if (m->memfs) {
                    sysfs_populate(m->memfs);
                    rvvm_strlcpy(m->options, "ro,relatime", sizeof(m->options));
                }
            } else {
                m->memfs = rvvm_memfs_create(false, RVVM_TMPFS_DEFAULT_SIZE);
                if (m->memfs) {
                    tmpfs_options(m->options, sizeof(m->options), m->memfs, false);
                }
            }
            if (!m->memfs) {
                rvvm_warn("no memory for the %s filesystem; it answers nothing", m->path);
            }
        }
        /* Every default row gets its dispatch pointed at whatever it owns - the
         * tmpfs and sysfs rows their storage, /proc and /dev their name
         * operations. */
        mount_row_set_fs(m);
    }
    return ns;
}

static void userland_mountns_ref(struct rvvm_mount_ns* ns)
{
    if (ns) {
        atomic_add_uint32(&ns->refs, 1);
    }
}

/* Give back everything a row owns beyond its own strings. Called wherever a row
 * is erased: umount, an absorbed inner mount, and the namespace itself. The row
 * is left for the caller to memset or drop; this only releases what it holds. */
static void mount_row_release(rvvm_mount_t* m)
{
    if (m->memfs) {
        rvvm_memfs_free(m->memfs);
        m->memfs = NULL;
    }
}

/* Whether @m is the run's own root row. By path rather than by provider, because
 * that is what actually distinguishes it: a hostfs row is RVVM_MOUNT_HOSTFS too,
 * but the root is the row the prefix belongs to - the one whose host directory is
 * the rootfs, the one mount(2) may not replace and umount2(2) may not remove. */
static bool mount_row_is_root(const rvvm_mount_t* m)
{
    return m && m->path[0] == '/' && m->path[1] == '\0';
}

/* Point the root row at @host_backed: the prefix directory when true, an empty
 * memory filesystem when false. Returns the storage it displaced, which may be
 * NULL, and sets @placed false when the table has no root row - in which case
 * @fresh is untouched and still the caller's to free.
 *
 * Takes @fresh rather than allocating it: this runs under the namespace lock, and
 * an allocator there would sit in front of every other thread's lookup. */
static rvvm_memfs_t* mount_root_set_backing(struct rvvm_mount_ns* ns, bool host_backed,
                                            rvvm_memfs_t* fresh, bool* placed)
{
    unsigned i;

    for (i = 0; i < ns->count; ++i) {
        rvvm_mount_t* m = &ns->mounts[i];
        rvvm_memfs_t* old;
        if (!mount_row_is_root(m)) {
            continue;
        }
        old         = m->memfs;
        m->memfs    = fresh;
        m->provider = host_backed ? RVVM_MOUNT_HOSTFS : RVVM_MOUNT_MEMFS;
        mount_row_set_fs(m);
        /* The type is what /proc/mounts reports as the filesystem, and the two
         * cases are not the same one: a root backed by a host directory is a
         * rootfs, a root backed by memory is a tmpfs. */
        rvvm_strlcpy(m->fstype, host_backed ? "rootfs" : "tmpfs", sizeof(m->fstype));
        rvvm_strlcpy(m->options, "rw,relatime", sizeof(m->options));
        *placed = true;
        return old;
    }
    *placed = false;
    return NULL;
}

static void userland_mountns_unref(struct rvvm_mount_ns* ns)
{
    if (ns && atomic_sub_uint32(&ns->refs, 1) == 1) {
        unsigned i;
        for (i = 0; i < ns->count; ++i) {
            mount_row_release(&ns->mounts[i]);
        }
        safe_free(ns);
    }
}

typedef struct rvvm_userland {
    // Machine this context belongs to; identical to rvvm_machine_t::userdata
    rvvm_machine_t* machine;

    // --- Configuration & callbacks (group A) ---
    rvvm_user_console_sink    console_sink;
    rvvm_user_exit_callback  exit_callback;
    // Opaque host context. The host puts whatever it needs to reach from a
    // guest's syscall path here (VirtPass: its vp_cmdpost_t); the core only
    // hands it back through rvvm_user_host_ctx().
    void*                    host_ctx;
    // Host monotonic nanoseconds at the moment this run was created. Guest
    // uptime and CLOCK_MONOTONIC are measured from here, so they do not reveal
    // when the host booted; forked address spaces inherit it (a run is one
    // uptime, not one per process).
    uint64_t                 run_start_ns;
    // Whether the guest may name a host directory in mount(2) itself. Default
    // false: hostfs is a host-granted capability, not a guest default. The
    // host's own rvvm_user_mount_hostfs() calls are unaffected by this.
    bool                     guest_hostfs_allowed;
    const char*              prefix_path;
    // Prefix set through rvvm_user_set_prefix(): the string is owned here
    char*                    prefix_owned;
    // root= from the command line: the guest directory that becomes "/", NULL
    // when the guest's / is the rootfs. Kept apart from prefix_path because they
    // are different things - this one is a guest path, that one a host path - and
    // the two compose rather than replace each other. Owned here; the shadow view
    // keeps its own normalized copy. See rvvm_user_set_guest_root().
char*                    guest_root_path;
    // The run's mount namespace, shared with every process of the run and
    // refcounted - see rvvm_mount_ns_t for why it is not per context.
    struct rvvm_mount_ns*    mountns;
    bool                     fake_root;
    // Guest credentials. fake_uid/fake_gid are the *real* (saved) ids and are
    // what stat() reports as the file owner; the e* twins are what the guest
    // runs as. They are kept apart because Linux lets an unprivileged process
    // give a privilege away and never take it back, and a guest that checks
    // (OpenSSH's permanently_set_uid does, fatally) sees the difference: a
    // single id would let setuid(0) succeed after the drop.
    int                      fake_uid;
    int                      fake_euid;
    int                      fake_gid;
    int                      fake_egid;
    // Per-address-space resource limits, as prlimit64(2) reports them. Recorded
    // and reported back, not enforced - see rvvm_sys_prlimit().
    uint64_t                 rlim_cur[16];
    uint64_t                 rlim_max[16];
    // File creation mask, see umask(2) and guest_create_mode(). Per address
    // space because Linux's is per process, and inherited across fork.
    uint32_t                 umask;
    // The run's UTS name (hostname/domainname), shared with every process of
    // the run and refcounted - the same reasoning as mountns above.
    struct rvvm_uts_ns*      utsns;
    // Guest-virtual working directory. Relative paths in guest syscalls are
    // resolved against this, never against the host process's own cwd: the host
    // cwd is wherever the emulator happened to be started from, which has
    // nothing to do with the guest's namespace, and unwrap_path() can only turn
    // it back into a guest path when it literally starts with the prefix.
    char                     cwd[UAPI_PATH_MAX];

    // Host-provided asset tree, mounted at VP_ASSET_MOUNT. The ops are the
    // host's (rvvm_user_set_assets); the core only routes paths into them.
    const rvvm_asset_ops_t*  asset_ops;
    void*                    asset_user;
    // Open directories inside the mount, keyed by their synthetic fd.
    rvvm_asset_dir_t         asset_dirs[RVVM_ASSET_DIR_MAX];
    // Descriptors the mount handed out, for the run-end sweep. 0 = free slot.
    int                      asset_fds[RVVM_ASSET_FD_MAX];

    // The archive "shape" of the guest's rootfs (rvvm_user_set_shadow). The host
    // materializes the regular files into prefix_path and hands the index over
    // here; what the host directory cannot express - symlinks above all - is
    // answered from it. NULL when the host mounts no archive.
    //
    // shadow is the index itself, kept for the things that are not a lookup:
    // the NULL test, and vp_shadow_first_child() (which walks an index, not a
    // path, and so is already inside whatever root the view chose).
    vp_shadow_t*             shadow;
    // The same index seen through root=, and what every path lookup goes through.
    // Rebuilt whenever the index or the root changes - one pointer and one path -
    // which is cheaper than keeping a second copy of the root in step by hand,
    // and cannot get out of step.
    vp_shadow_view_t          shadow_view;
    // Real host directory fds whose listing must also carry the shadow's links.
    rvvm_shadow_dir_t        shadow_dirs[RVVM_SHADOW_DIR_MAX];
    // Open descriptors on the memory filesystems (a tmpfs mount). Keyed by the
    // synthetic fd the guest holds; see rvvm_memfs_fd_t.
    rvvm_memfs_fd_t          memfs_fds[RVVM_MEMFS_FD_MAX];

    // --- Guest virtual memory allocator (group B) ---
    spinlock_t    guest_lock;
    guest_range_t guest_free[GUEST_FREE_MAX];
    size_t        guest_free_num;
    rvvm_addr_t   guest_bump;
    rvvm_addr_t   guest_mmap_end;
    rvvm_addr_t   guest_stack_base;
    rvvm_addr_t   guest_stack_top;
    rvvm_addr_t   guest_brk_start;
    rvvm_addr_t   guest_brk_end;
    rvvm_addr_t   guest_brk_ptr;
    spinlock_t    brk_lock;

    // --- Guest process image (group C) ---
    struct uapi_sigaction siga[64];
    elf_desc_t            elf;
    elf_desc_t            interp;
    // Host paths of the two images above, for crash symbolization
    // (proc_symbolize() via RVVM_ADDR2LINE). Per instance: an addr2line lookup
    // without the right image resolves frames into the wrong program entirely.
    char                  main_elf_path[UAPI_PATH_MAX];
    char                  interp_elf_path[UAPI_PATH_MAX];
    // The main image as the *guest* spells it: argv[0] of the launch, or the
    // path an execve() replaced the image with. This - not main_elf_path - is
    // what /proc/self/exe reports. The host path names a file the guest has no
    // way to open, and anything deriving its installation directory from the
    // link (zig does exactly that) then fails on a path it cannot resolve.
    char                  main_guest_path[UAPI_PATH_MAX];

    // --- Thread registry & lifecycle (group D) ---
    spinlock_t                    userland_threads_lock;
    vector_t(rvvm_user_thread_t*) userland_threads;
    rvvm_user_thread_t*           userland_main_thread;
    uint32_t                      userland_exit_reported;
    uint32_t                      userland_suspend;
    uint32_t                      userland_parked;
    // Set once the guest is past jump_start()'s console reset, i.e. actually
    // running. A host that feeds the console from outside the guest thread (the
    // Win32 stdin pump) waits for it: bytes delivered earlier are erased by
    // that reset, which is deliberately a fresh console rather than a
    // type-ahead buffer carried over from the previous guest.
    uint32_t                      userland_started;

    // --- Job control (see rvvm_process_t's pgid/sid) ---
    // The context that forked this one, NULL for a run's root. The tree they
    // form is the *family*, and it is what a process group is searched in: a
    // session's terminal must be able to signal a group whose members live in
    // address spaces other than the one that wrote to it.
    // The pid namespace this address space belongs to: the root of the fork
    // tree it was created in. Unlike parent_ctx this survives the death of the
    // immediate parent (Linux reparents to init inside the same namespace),
    // which is what lets an orphan still signal its former relatives.
    struct rvvm_userland*         family_root_ctx;
    struct rvvm_userland*         parent_ctx;
    // Every address space this one forked. The family is otherwise only
    // linked upwards, and that upward link is the one that goes stale: a
    // child outlives its parent (sshd daemonizing out of the session shell
    // that started it), so a context that goes away has to be able to reach
    // the children it leaves behind and cut their link to it. A process
    // record cannot carry that reach - it may be reaped long before its
    // child is gone - so the children are filed here.
    vector_t(struct rvvm_userland*) children;
    spinlock_t                    children_lock;
    // Park word of a stopped address space: while nonzero every vCPU of this
    // context sits in rvvm_futex_wait() at its wrap-loop boundary. Deliberately
    // separate from userland_suspend - a host suspend must not read as a stopped
    // job, and a ^Z on one session must not park the whole launcher.
    uint32_t                      userland_stop_req;
    // Foreground process group of the console (fd 0/1/2, /dev/tty, /dev/ttyN).
    // 0 means nobody claimed one yet, and TIOCGPGRP then answers the caller -
    // what a shell that has not set up job control expects to see.
    uint32_t                      tty_fg_pgid;
    // The terminal this address space's session controls: the pty slave a
    // session leader named with TIOCSCTTY, which is what open("/dev/tty") has to
    // answer - vi, less and login reach "my terminal" through it, and a session
    // whose /dev/tty is the run's console is a session reading somebody else's
    // terminal. NULL = none claimed, and the console is then the fallback: the
    // right answer for a guest whose terminal actually is the console (rvvm_ash
    // without a session server). Held with a slave reference, so the pair lives
    // exactly as long as a session owns it.
    struct userland_pty*          ctty;

    // --- Guest process registry (group F) ---
    // Every process this run knows about, live or zombie: a parent finds its
    // children here (wait4), and a pid passed to kill() is validated against it
    // instead of being handed to the host.
    spinlock_t                proc_lock;
    vector_t(rvvm_process_t*) procs;
    // The id space this run hands pids and tids out of, shared with every
    // address space of the family and refcounted (see rvvm_taskid_space_t).
    // A per-context counter cannot work: two branches of the fork tree that
    // advance in parallel hand out the same number to two live processes.
    struct rvvm_taskid_space* taskids;
    // The guest process this address space belongs to. An address space is one
    // process, so this is the pid its fd table and its /proc entry answer to.
    // The trace prefix carries the pid of the *thread* doing the work, which
    // during a fork is the parent's - so a line that mutates a child's table
    // reads as if the parent had done it to itself. Naming the owner here is
    // what tells the two apart.
    uint32_t                  pid;
    // The launched image is an init, so the run root is pid 1 (see
    // userland_image_is_init()). Set per launch, like the id space.
    bool                      init_pid1;

    // --- Descriptors of the process this address space runs ---
    // The slot number is the guest fd, the entry carries the host fd it rides on.
    // It lives here rather than on a process record because it belongs to the
    // address space: an in-process fork() gives the child its own context, and
    // with it its own table (the parent's host fd numbers are worthless to it).
    rvvm_fd_entry_t fds[USERLAND_FD_TABLE_MAX];

    // --- Guest signal delivery ---
    // One process-wide pending signal (console ^C with a handler registered
    // via rt_sigaction, or an in-guest kill to itself). The first vCPU thread
    // that reaches its wrap-loop boundary consumes it: a signal frame is
    // built on the guest stack and the registered handler runs; the handler
    // returns through an rt_sigreturn trampoline inside the frame, and the
    // wrap loop restores the interrupted context.
    volatile uint32_t sig_pending;    // signal number awaiting delivery, 0 = none
    volatile uint32_t sig_return;     // rt_sigreturn seen: restore at the boundary
    volatile uint32_t sig_inflight;   // handler on the stack (same-number re-entry queues instead)
    volatile uint32_t sig_inflight_sig; // which signal that handler is for, 0 = none
    volatile uint64_t sig_frame;      // guest address of the in-flight frame
    // The guest's signal mask, in the guest's own 64-bit sigset shape. The host
    // sigset_t is bigger here, which is why rt_sigprocmask must not hand the
    // guest's oldset buffer to the host: see that syscall's implementation.
    uint64_t sig_mask;
    // The alternate signal stack, in the guest's own stack_t shape (see
    // sigaltstack below). sigaltstack() is per-process in Linux, so these live
    // on the address space rather than on one vCPU.
    rvvm_addr_t altstack_sp;
    uint64_t    altstack_size;
    uint32_t    altstack_flags;
    bool        altstack_on;      // a frame is currently running on it

    // --- Guest virtual TTY (libvterm, optional) ---
    // When tty_cb is set, guest writes to fd 1/2 are parsed by libvterm and the
    // host renders the screen itself instead of writing raw bytes to a tty.
    //
    // The console is a host-owned *session* (rvvm_tty_t, defined below): the
    // session holds the VTerm and the lock that serializes every access to it,
    // and it outlives this machine - that is what lets the host keep rendering
    // (and scrolling through) the last screen after the guest is gone.
    // rvvm_tty_attach() installs the host's session here; when the host attaches
    // none, the first write creates an internal one (tty_owned) so fd 1/2 still
    // parses into a screen for a host that only registered a callback.
    rvvm_tty_t*              tty;
    bool                     tty_owned;     // internally created, free with the machine
    rvvm_user_tty_callback   tty_cb;
    void*                    tty_userdata;

    // --- Guest virtual TTY input (group E) ---
    // The keyboard side of the console. The host hands us the bytes a real
    // terminal would receive (rvvm_user_tty_input); they run through the line
    // discipline the guest's termios advertises (ICRNL, ICANON line assembly
    // with erase, ECHO) and the cooked result is what read(0, ...) returns.
    spinlock_t   tty_in_lock;      // guards the ring + pending line below
    rvvm_event_t tty_in_event;     // wakes a read(0) blocked with nothing to read
    rvvm_event_t tty_room_event;   // wakes a parked keyboard once the guest reads
    uint8_t      tty_cooked[TTY_IN_RING];
    size_t       tty_cooked_head;  // read cursor into the ring
    size_t       tty_cooked_len;   // bytes waiting for the guest
    uint8_t      tty_line[TTY_IN_LINE];
    size_t       tty_line_len;     // canonical line under construction
    uint8_t      tty_esc_state;    // canonical scan: 0 none, 1 saw ESC, 2 in CSI params
    uint8_t      tty_esc_hold[16]; // bytes held by that scan, across bursts
    uint8_t      tty_esc_hold_len;
    uint32_t     tty_lflag;        // c_lflag from the last TCGETS/TCSETS
    uint32_t     tty_iflag;        // c_iflag from the last TCSETS (ICRNL is acted on)
    uint8_t      tty_cc[TTY_CC_NCCS];  // c_cc from the last TCSETS (VINTR, VERASE, VEOF, VSUSP)
    uint32_t     tty_eof_pending;  // Ctrl-D delivered: next read returns 0
    bool         tty_in_eof;       // teardown: unblock reads that are waiting

    // --- Guest timers ---
    // The state behind the guest's ITIMER_REAL (see userland_setitimer_real);
    // NULL until the guest first arms one.
    struct userland_itimer* itimer;

    // --- Guest pseudo-terminals ---
    // The open pairs live in a process-wide table, not here: an in-process
    // fork() hands the child the same pty fd, and both address spaces have to
    // reach the same pair (see userland_pty_*).
} rvvm_userland_t;

// Context attached to a userland machine, NULL for a non-userland machine
static inline rvvm_userland_t* rvvm_userland_ctx(rvvm_machine_t* machine)
{
    return machine ? (rvvm_userland_t*)machine->userdata : NULL;
}

/*
 * Guest virtual TTY backed by libvterm.
 *
 * Guest writes to fd 1/2 are fed to a VTerm instance which maintains the screen
 * matrix (handling '\r', ANSI escapes, scrolling, ...). The host renders the
 * screen via the tty callback it registered. The rendering host is responsible
 * for calling vterm_screen_flush_damage() and reading cells; here we just push
 * bytes in and notify the host that new output arrived.
 */
#include <vterm.h>

/* Default grid of a terminal session whose opener did not pick one, and of the
 * internal session created when no host attached one (see user_tty_init). The
 * grid of an attached session belongs to whoever opened it - the Android
 * console, for instance, follows its viewport height - so these two are then
 * only the fallback answers for "no session attached". */
#define VTERM_ROWS 24
#define VTERM_COLS 80

/* ============================================================
 * rvvm_tty - host-owned terminal session
 * ============================================================
 * The screen matrix and the lock that serializes every access to it live here,
 * NOT on the machine, and that split is the point: a machine *is* the guest's
 * lifetime (fd 1/2 parsing, the line discipline, the winsize ioctl all end with
 * the run), while the console is the host's - it keeps rendering the frozen
 * last screen, and scrolling through it, with no machine left to ask.
 *
 * A host opens one session for the lifetime of its console, attaches it before
 * each run and detaches it once the guest thread is gone:
 *
 *     rvvm_tty_t* tty = rvvm_tty_open(24, 80);
 *     rvvm_tty_attach(tty, machine);      // guest fd 1/2 now parses into it
 *     ... rvvm_user_linux_ex() ...
 *     rvvm_tty_detach(tty, machine);      // screen, lock and size stay valid
 *
 * The session also owns everything a renderer draws: the packed cell grid
 * (rvvm_tty_snapshot), the scrollback ring behind it, the view position and the
 * repaint hint - so a host is left with the actual drawing and nothing else.
 * No machine pointer is involved in any of it, which is what lets a console be
 * rendered and scrolled after the guest exited (Ctrl-C included): exactly when
 * reading the output back matters most.
 *
 * Threading: the lock is the same one the core takes while parsing guest output
 * (user_tty_write) and echoing host input, so a host snapshot can never see a
 * half-parsed escape sequence. Attach/detach are not locked: they are the
 * host's start- and end-of-run points, where no guest thread is running.
 * ============================================================ */
/* History rows kept per session. The ring is allocated with the session, which
 * is the same budget the Android host used to keep in a static array of its
 * own. */
#define RVT_TTY_SB_LINES 1000

struct rvvm_tty {
    VTerm*       vt;
    VTermScreen* screen;    /* the screen of vt, for the packing callbacks */
    spinlock_t   lock;

    /* Scrollback: libvterm's sb_pushline is a notification - the row is handed
     * over and then forgotten - so a console that can be scrolled has to store
     * the lines itself. They go in already packed, the very cells a snapshot
     * hands out, which makes a window that reaches into history a copy rather
     * than a second rendering path. Ring of RVT_TTY_SB_LINES rows, each `cols`
     * cells wide; the oldest is at sb_count - 1. */
    rvvm_tty_cell_t* sb;
    int          cols;      /* grid width, fixed for the session's lifetime */
    int          sb_count;
    int          sb_next;

    /* View: where the snapshot window sits. It follows the live screen until a
     * host drags it back, and a view parked in history stays on the lines being
     * read while output keeps arriving (see rvvm_tty_sb_pushline). */
    int          scroll;
    bool         follow;

    /* Cursor visibility: libvterm's DECTCEM state (ESC [ ? 25 h / l), which a
     * full-screen guest toggles to park or hide the cursor. libvterm reports it
     * only through a screen callback, so it is recorded here. */
    bool         cursor_visible;

    /* Repaint hint. Written under the lock, read without it (a poller only ever
     * compares two values), hence the volatile. */
    volatile int serial;
};

/* The cell layout hosts read out of their own arrays (the Android renderer
 * hands its int[] straight to rvvm_tty_snapshot) must stay exactly 4 x 32 bits:
 * this fails to compile if it ever grows padding. */
typedef char rvvm_tty_cell_layout_check[sizeof(rvvm_tty_cell_t) == 16 ? 1 : -1];

/* One VTerm cell -> a packed rvvm_tty_cell_t. Both the live screen and the
 * scrollback rows are packed here, so a line looks the same the moment it
 * scrolls off the top and when it is later read back out of history. The cursor
 * bit belongs to the snapshot and is deliberately left out here. */
static void rvvm_tty_pack_cell(VTermScreen* scr, const VTermScreenCell* cell,
                               rvvm_tty_cell_t* out)
{
    uint32_t cp = cell->chars[0];
    uint32_t flags = 0;
    if (cp == (uint32_t)-1) {
        cp = 0; /* double-width gap: lead char already drawn */
    } else if (cp) {
        if (cell->attrs.bold)      flags |= RVT_TTY_BOLD;
        if (cell->attrs.underline) flags |= RVT_TTY_UNDERLINE;
        /* libvterm's own wcwidth covers CJK *and* emoji (U+1F300+); a
         * hand-rolled codepoint range list misses the latter and renders them
         * overlapping the next cell. */
        if (cell->width == 2)      flags |= RVT_TTY_WIDE;
    }
    /* Colors: resolve defaults and indexed palette to ARGB. */
    VTermColor fg = cell->fg, bg = cell->bg;
    if (VTERM_COLOR_IS_DEFAULT_FG(&fg)) {
        out->fg = 0xFFDCDCDC; /* light gray on black */
    } else {
        vterm_screen_convert_color_to_rgb(scr, &fg);
        out->fg = 0xFF000000u | ((uint32_t)fg.rgb.red << 16) |
                  ((uint32_t)fg.rgb.green << 8) | (uint32_t)fg.rgb.blue;
    }
    if (VTERM_COLOR_IS_DEFAULT_BG(&bg)) {
        out->bg = 0xFF000000; /* black */
    } else {
        vterm_screen_convert_color_to_rgb(scr, &bg);
        out->bg = 0xFF000000u | ((uint32_t)bg.rgb.red << 16) |
                  ((uint32_t)bg.rgb.green << 8) | (uint32_t)bg.rgb.blue;
    }
    if (cell->attrs.reverse) {
        uint32_t t = out->fg; out->fg = out->bg; out->bg = t;
        flags |= RVT_TTY_REVERSE;
    }
    out->cp    = cp;
    out->flags = flags;
}

/* A blank cell of the session's shape: what a scrollback row is padded with
 * when libvterm hands over fewer columns than the session is wide, and what a
 * window reading past the stored history gets. */
static void rvvm_tty_blank_cell(rvvm_tty_cell_t* out)
{
    out->cp    = 0;
    out->fg    = 0xFFDCDCDC;
    out->bg    = 0xFF000000;
    out->flags = 0;
}

/* Reached from the guest thread while it parses its own output, with the
 * session lock held (the core holds it across that write), never outside it. */
static int rvvm_tty_sb_pushline(int cols, const VTermScreenCell* cells, void* user)
{
    rvvm_tty_t* tty = user;
    rvvm_tty_cell_t* row = tty->sb + (size_t)tty->sb_next * tty->cols;
    for (int c = 0; c < tty->cols; c++) {
        if (c < cols) {
            rvvm_tty_pack_cell(tty->screen, &cells[c], row + c);
        } else {
            rvvm_tty_blank_cell(row + c);
        }
    }
    tty->sb_next = (tty->sb_next + 1) % RVT_TTY_SB_LINES;
    if (tty->sb_count < RVT_TTY_SB_LINES) {
        tty->sb_count++;
    }
    /* A view dragged back is anchored on the lines it is showing: one line
     * pushed is one more line between it and the live bottom, otherwise the
     * text would drift up under the reader on every output burst. */
    if (!tty->follow && tty->scroll < tty->sb_count) {
        tty->scroll++;
    }
    tty->serial++;
    return 1;
}

/* The guest asked for the scrollback to go away (CSI 3 J, a reset). It is gone,
 * so a view parked in it has nowhere to be but back on the live screen. */
static int rvvm_tty_sb_clear(void* user)
{
    rvvm_tty_t* tty = user;
    tty->sb_count = 0;
    tty->sb_next  = 0;
    tty->scroll   = 0;
    tty->follow   = true;
    tty->serial++;
    return 1;
}

/* Termprop notifications come from the guest thread (it parses the output that
 * carries them), so this only records the value. */
static int rvvm_tty_settermprop(VTermProp prop, VTermValue* val, void* user)
{
    rvvm_tty_t* tty = user;
    if (prop == VTERM_PROP_CURSORVISIBLE && val) {
        tty->cursor_visible = val->boolean;
    }
    return 1;
}

/* settermprop records cursor visibility; sb_pushline / sb_clear keep the
 * session's own scrollback. The rest must stay NULL: moverect_user() skips
 * damagerect() when a moverect callback answers, so hooking it would lose the
 * damage markings of every scrolled row and the host would stop repainting a
 * scrolling screen - and sb_popline is only asked for when libvterm shrinks a
 * screen, where this session drops the rows rather than storing them back. */
static const VTermScreenCallbacks rvvm_tty_screen_cbs = {
    .damage      = NULL,
    .moverect    = NULL,
    .movecursor  = NULL,
    .settermprop = rvvm_tty_settermprop,
    .bell        = NULL,
    .resize      = NULL,
    .sb_pushline = rvvm_tty_sb_pushline,
    .sb_popline  = NULL,
    .sb_clear    = rvvm_tty_sb_clear,
};

PUBLIC rvvm_tty_t* rvvm_tty_open(int rows, int cols)
{
    if (rows < 1) rows = VTERM_ROWS;
    if (cols < 1) cols = VTERM_COLS;

    rvvm_tty_t* tty = safe_new_obj(rvvm_tty_t);
    tty->vt = vterm_new(rows, cols);
    if (!tty->vt) {
        safe_free(tty);
        return NULL;
    }
    /* UTF-8 is OFF by default in libvterm; without it CJK/emoji get mangled
     * into latin1 before reaching the cells. */
    vterm_set_utf8(tty->vt, 1);

    tty->cols           = cols;
    tty->follow         = true;
    tty->cursor_visible = true;
    tty->sb             = safe_calloc((size_t)RVT_TTY_SB_LINES * cols,
                                      sizeof(rvvm_tty_cell_t));

    /* The screen carries the session as its callback data: sb_pushline and
     * sb_clear keep the scrollback, settermprop the cursor visibility, and the
     * serial is bumped from all of them. Installed before the first reset so
     * the screen starts from a known state. */
    tty->screen = vterm_obtain_screen(tty->vt);
    vterm_screen_set_callbacks(tty->screen, &rvvm_tty_screen_cbs, tty);
    vterm_screen_reset(tty->screen, true);
    return tty;
}

PUBLIC void rvvm_tty_close(rvvm_tty_t* tty)
{
    if (!tty) {
        return;
    }
    /* The lifetime rule belongs to the caller: close only once no guest is
     * attached, since a running guest parses its own output into this VTerm. */
    vterm_free(tty->vt);
    safe_free(tty->sb);
    safe_free(tty);
}

PUBLIC void rvvm_tty_lock(rvvm_tty_t* tty)
{
    if (tty) {
        spin_lock(&tty->lock);
    }
}

PUBLIC void rvvm_tty_unlock(rvvm_tty_t* tty)
{
    if (tty) {
        spin_unlock(&tty->lock);
    }
}

/* The libvterm instance behind the session. Every use has to be inside
 * rvvm_tty_lock() ... rvvm_tty_unlock(), the same lock the guest's own output
 * is parsed under. */
PUBLIC void* rvvm_tty_vterm(rvvm_tty_t* tty)
{
    return tty ? tty->vt : NULL;
}

/* Wipe the screen for a fresh run: the cells, the scrollback, the view and the
 * cursor state all belong to the run that just ended. Takes the lock itself;
 * called between runs, from the host's UI thread. */
PUBLIC void rvvm_tty_reset(rvvm_tty_t* tty)
{
    if (!tty) {
        return;
    }
    rvvm_tty_lock(tty);
    /* libvterm's screen reset does not re-announce the termprop (CURSORVISIBLE
     * is only reported on DECTCEM and DECRC), so a guest that hid its cursor
     * must not leave the next run without one. */
    tty->cursor_visible = true;
    tty->sb_count       = 0;
    tty->sb_next        = 0;
    tty->scroll         = 0;
    tty->follow         = true;
    vterm_screen_reset(tty->screen, true);
    tty->serial++;
    rvvm_tty_unlock(tty);
}

/* Resize the grid - the host viewport owns it. Takes the lock itself (the
 * renderer calls this from its layout path, with no lock held), and the guest
 * observes the new size through TIOCGWINSZ on its next query. */
PUBLIC void rvvm_tty_resize(rvvm_tty_t* tty, int rows, int cols)
{
    if (!tty || rows < 1) {
        return;
    }
    rvvm_tty_lock(tty);
    /* The column count is part of the session: the scrollback is stored that
     * wide, so a resize with a different cols is ignored rather than silently
     * re-striding history. A host that wants another width opens the session
     * with it. */
    if (cols != tty->cols) {
        cols = tty->cols;
    }
    vterm_set_size(tty->vt, rows, cols);
    tty->serial++;
    rvvm_tty_unlock(tty);
}

/* Grid size of the session. Caller holds the lock. */
PUBLIC void rvvm_tty_get_size(rvvm_tty_t* tty, int* rows, int* cols)
{
    int r = VTERM_ROWS, c = VTERM_COLS;
    if (tty) {
        vterm_get_size(tty->vt, &r, &c);
    }
    if (rows) *rows = r;
    if (cols) *cols = c;
}

/* Back to the live screen - anything that makes the lines being written the
 * ones worth showing (typing, a new run). Caller holds the lock. */
static void rvvm_tty_follow_locked(rvvm_tty_t* tty)
{
    if (!tty->follow || tty->scroll) {
        tty->follow = true;
        tty->scroll = 0;
        tty->serial++;
    }
}

PUBLIC void rvvm_tty_scroll(rvvm_tty_t* tty, int lines)
{
    if (!tty || !lines) {
        return;
    }
    rvvm_tty_lock(tty);
    int scroll = (tty->follow ? 0 : tty->scroll) + lines;
    if (scroll <= 0) {
        /* Dragged back past the live bottom: re-pin the view there. */
        tty->follow = true;
        scroll = 0;
    } else {
        if (scroll > tty->sb_count) {
            scroll = tty->sb_count;
        }
        tty->follow = false;
    }
    tty->scroll = scroll;
    tty->serial++;
    rvvm_tty_unlock(tty);
}

PUBLIC int rvvm_tty_serial(rvvm_tty_t* tty)
{
    return tty ? tty->serial : 0;
}

PUBLIC int rvvm_tty_snapshot(rvvm_tty_t* tty, rvvm_tty_cell_t* out, int out_cells,
                             rvvm_tty_view_t* view)
{
    if (!tty || !out || !view) {
        return 0;
    }

    rvvm_tty_lock(tty);
    int rows = 0, cols = 0;
    vterm_get_size(tty->vt, &rows, &cols);
    if (rows < 1 || cols < 1) {
        rvvm_tty_unlock(tty);
        return 0;
    }
    /* The view is filled even when the caller's buffer is too small, so it can
     * size the buffer from it and call again. */
    view->rows        = rows;
    view->cols        = cols;
    view->serial      = tty->serial;
    view->scroll      = 0;
    view->scrollback_lines = tty->sb_count;
    view->cursor_row  = -1;
    view->cursor_col  = -1;
    if (out_cells < rows * cols) {
        rvvm_tty_unlock(tty);
        return 0;
    }

    /* libvterm defers part of its screen state to the damage queue: pending
     * scroll/damage is only folded into the matrix here, and a cell read before
     * that can still be the previous generation of the screen. */
    vterm_screen_flush_damage(tty->screen);

    /* The window: the last `rows` lines of "history + screen", shifted up by the
     * scrollback offset, clamped to what is actually stored so a view parked in
     * history cannot ask for lines that have been recycled. */
    int scroll = tty->follow ? 0 : tty->scroll;
    if (scroll > tty->sb_count) scroll = tty->sb_count;
    if (scroll < 0) scroll = 0;
    /* The scrollback is stored tty->cols cells wide, so a grid of another width
     * cannot read it: only reachable if a host resized the VTerm behind the
     * session's back (rvvm_tty_resize pins the column count). */
    if (cols != tty->cols) {
        scroll = 0;
    }

    /* Where the guest's own cursor sits, read in the same locked pass as the
     * cells. -1/-1 means "no cursor to draw": the guest hid it (DECTCEM), the
     * VTerm has none yet, or the view is scrolled away from the live screen,
     * where the cursor is not on screen at all. */
    VTermPos cursor = { -1, -1 };
    if (!scroll && tty->cursor_visible) {
        vterm_state_get_cursorpos(vterm_obtain_state(tty->vt), &cursor);
    }

    for (int r = 0; r < rows; r++) {
        /* Output row r is line (r - scroll) counted from the live screen's top
         * row; a negative line is that many rows above it, in history. */
        int line = r - scroll;
        rvvm_tty_cell_t* rowout = out + (size_t)r * cols;
        if (line < 0) {
            int idx = tty->sb_count + line; /* -1 = the newest stored row */
            if (idx >= 0) {
                int slot = (tty->sb_next - tty->sb_count + idx + RVT_TTY_SB_LINES)
                           % RVT_TTY_SB_LINES;
                memcpy(rowout, tty->sb + (size_t)slot * tty->cols,
                       (size_t)cols * sizeof(*rowout));
            } else {
                for (int c = 0; c < cols; c++) {
                    rvvm_tty_blank_cell(rowout + c); /* never drawn */
                }
            }
            continue;
        }
        for (int c = 0; c < cols; c++) {
            VTermPos pos = { line, c };
            VTermScreenCell cell;
            memset(&cell, 0, sizeof(cell));
            vterm_screen_get_cell(tty->screen, pos, &cell);
            rvvm_tty_pack_cell(tty->screen, &cell, rowout + c);
            /* The cursor cell keeps its own colours: the renderer inverts them
             * for the block, so it needs the cell as the guest drew it. */
            if (line == cursor.row && c == cursor.col) {
                rowout[c].flags |= RVT_TTY_CURSOR;
            }
        }
    }

    view->scroll     = scroll;
    view->cursor_row = cursor.row;
    view->cursor_col = cursor.col;
    rvvm_tty_unlock(tty);
    return rows * cols;
}

/* Make @tty the console of @machine - the modern spelling of the old
 * rvvm_user_set_tty0(). Called before rvvm_user_linux_ex(). A session already
 * attached is replaced; only an internal one is freed here, since a host
 * session belongs to the host. */
PUBLIC void rvvm_tty_attach(rvvm_tty_t* tty, rvvm_machine_t* machine)
{
    rvvm_userland_t* ctx = rvvm_userland_ctx(machine);
    if (!ctx) {
        return;
    }
    if (ctx->tty && ctx->tty_owned) {
        rvvm_tty_close(ctx->tty);
    }
    ctx->tty       = tty;
    ctx->tty_owned = false;
}

/* Unhook the console from @machine. Only the pointer goes: the session keeps
 * its screen, its lock and its size, which is what keeps the last screen
 * renderable - and scrollable - after the run, Ctrl-C included. Call once the
 * guest thread has fully unwound; the core must not read the session after
 * this. */
PUBLIC void rvvm_tty_detach(rvvm_tty_t* tty, rvvm_machine_t* machine)
{
    rvvm_userland_t* ctx = rvvm_userland_ctx(machine);
    if (!ctx || ctx->tty != tty) {
        return;
    }
    ctx->tty       = NULL;
    ctx->tty_owned = false;
}

static void user_tty_init(rvvm_userland_t* ctx)
{
    if (ctx->tty) {
        /* A session is attached: it owns the screen, there is nothing to make. */
        return;
    }
    /* No host session attached: build an internal one so fd 1/2 still parses
     * into a screen for a host that only registered a tty callback. */
    rvvm_tty_t* tty = rvvm_tty_open(VTERM_ROWS, VTERM_COLS);
    if (!tty) {
        return;
    }
    ctx->tty       = tty;
    ctx->tty_owned = true;
}

static size_t tty_cooked_push(rvvm_userland_t* ctx, const void* buf, size_t len);
static size_t tty_cooked_push_front(rvvm_userland_t* ctx, const void* buf, size_t len);

/* Whether this run's console is being served as a terminal.
 *
 * One fact behind three faces that have to agree: the termios answers that make
 * isatty() true (the ioctl path), the output cooking and the screen for fd 1/2
 * (user_tty_write), and the line discipline on the input side
 * (rvvm_user_tty_input). A console nobody serves is a plain pipe to the host fd
 * - and then it is honestly not a terminal on all three faces at once, which is
 * what a driver piping a script into it wants back.
 *
 * Asked in one place because it is one question: two of the three faces tested
 * ctx->tty and the third tested ctx->tty || ctx->tty_cb, so a host that had
 * registered a callback but not yet produced output answered isatty() "no"
 * while its own output was already being cooked - one fact, two answers, which
 * is what "one state machine written twice" looks like from the guest's side.
 * (The session can also be attached by the host through rvvm_tty_attach(), and
 * then ctx->tty is set from the start.) */
static bool userland_console_is_terminal(rvvm_userland_t* ctx)
{
    return ctx && (ctx->tty != NULL || ctx->tty_cb != NULL);
}

// Feed guest output on fd 1/2 through libvterm. No-op unless a session exists -
// either attached by the host via rvvm_tty_attach() or created on demand when a
// host registered a tty callback. This only mirrors the bytes into the screen
// matrix; the caller still forwards them to the host's console_sink / host fd,
// so both sinks stay live.
static void user_tty_write(rvvm_userland_t* ctx, int fd, const void* buf, size_t count)
{
    if (!userland_console_is_terminal(ctx)) {
        return;
    }
    user_tty_init(ctx);
    if (!ctx->tty || !buf || !count) {
        return;
    }
    /* ONLCR emulation: guest stdio emits bare LF, a real tty's line
     * discipline turns it into CRLF before the terminal sees it, and
     * libvterm's LF only moves down without returning the carriage. */
    const uint8_t* p = buf;
    size_t start = 0;
    rvvm_tty_t* tty = ctx->tty;
    /* The VTerm is also touched by host keyboard echo and by the host's screen
     * snapshot, so every access goes through the session's own lock. */
    spin_lock(&tty->lock);
    for (size_t i = 0; i < count; ++i) {
        if (p[i] != '\n') {
            continue;
        }
        vterm_input_write(tty->vt, (const char*)p + start, i - start);
        vterm_input_write(tty->vt, "\r\n", 2);
        start = i + 1;
    }
    if (start < count) {
        vterm_input_write(tty->vt, (const char*)p + start, count - start);
    }
    /* A guest that asks where the cursor is (ESC [ 6 n) is telling us it will
     * block until it hears back. This is the one place that sees the question
     * and holds the answer: the VTerm it was just written to is the screen
     * whose cursor the guest is asking about. Answering here, at the moment of
     * the question, is what makes the reply land while the guest is still
     * waiting for it - an answer synthesised later, or by a client on the far
     * end of a pipe, races the app's own termios and can arrive after it
     * restored canonical mode, where a report is not typing and is not wanted.
     *
     * Counted under the VTerm lock, pushed after releasing it: the input ring
     * has its own lock, and the guest-input path takes them in the other order
     * (tty_in_lock, then tty->lock), so nesting them here would deadlock. */
    int dsr = 0;
    for (size_t i = 0; i + 3 < count; ++i) {
        if (p[i] == 0x1b && p[i + 1] == '[' && p[i + 2] == '6' && p[i + 3] == 'n') {
            dsr++;
            i += 3;
        }
    }
    VTermPos cur = { 0, 0 };
    if (dsr) {
        vterm_state_get_cursorpos(vterm_obtain_state(tty->vt), &cur);
    }
    tty->serial++;  /* there is a newer screen than the last snapshot */
    spin_unlock(&tty->lock);
    if (dsr) {
        char reply[32];
        int  n = snprintf(reply, sizeof(reply), "\x1b[%d;%dR", cur.row + 1, cur.col + 1);
        spin_lock(&ctx->tty_in_lock);
        /* Dropped rather than queued with back-pressure (tty_cooked_push_wait):
         * this runs on the guest's own thread, which is the thread that would
         * have to read the ring to make room - parking here would park the only
         * reader. A full ring at this point means the guest has TTY_IN_RING
         * bytes of typing it has not read yet, and the report is the smaller
         * loss. */
        tty_cooked_push_front(ctx, reply, (size_t)n);
        spin_unlock(&ctx->tty_in_lock);
        rvvm_event_wake(&ctx->tty_in_event);
        RVVM_TRC(RVVM_TRC_TTY, "tty:  answered %d cursor query(s) with %.*s",
                  dsr, n, reply);
    }
    // Notify the host; it decides when to flush/render (throttling is its job).
    if (ctx->tty_cb) {
        ctx->tty_cb(ctx->tty_userdata, fd, tty->vt);
    }
}

// Write raw bytes into the VTerm with no line-discipline translation,
// serialized against the guest's own fd 1/2 output, then nudge the host
// renderer. Used for keyboard echo, where the caller already passes the exact
// screen content ("\r\n" for Enter, the back/blank/back sequence of
// user_tty_erase_echo() for erase, ...).
static void user_tty_vt_write(rvvm_userland_t* ctx, const char* buf, size_t len)
{
    if (!ctx->tty || !buf || !len) {
        return;
    }
    rvvm_tty_t* tty = ctx->tty;
    spin_lock(&tty->lock);
    vterm_input_write(tty->vt, buf, len);
    tty->serial++;  /* echo is screen output too */
    spin_unlock(&tty->lock);
    if (ctx->tty_cb) {
        ctx->tty_cb(ctx->tty_userdata, 1, tty->vt);
    }
}

/*
 * Minimal termios/winsize answers for the virtual TTY. Guest libc probes
 * fd 1/2 with ioctl(TCGETS) for isatty(); without an answer stdio fully
 * buffers stdout and nothing shows up until exit. Struct layouts and
 * ioctl numbers follow the asm-generic guest ABI, not the host's.
 */
#define UAPI_TCGETS     0x5401
#define UAPI_TCSETS     0x5402
#define UAPI_TCSETSW    0x5403
#define UAPI_TCSETSF    0x5404

/* Defined further down with the path trace (wrap_guest_path_ex); shared by the
 * TCSETS trace here so one env var turns on both. */
static THREAD_LOCAL rvvm_addr_t tls_cur_syscall;   // definition lives with it
#define UAPI_TIOCGWINSZ 0x5413
#define UAPI_TIOCSWINSZ 0x5414
/* The pty-master ioctls (asm-generic): ptsname() and grantpt()/unlockpt() are
 * nothing but these two. */
#define UAPI_TIOCGPTN    0x80045430
#define UAPI_TIOCSPTLCK  0x40045431
/* Session and process-group ioctls a shell asks its controlling terminal. */
#define UAPI_TIOCGPGRP   0x540F
#define UAPI_TIOCSPGRP   0x5410
#define UAPI_TIOCSCTTY   0x540E
#define UAPI_TIOCNOTTY   0x5422

/*
 * ioctl's third argument is an out-parameter for the request codes that fill a
 * buffer and a source for the ones that take a value, and the request code is the
 * only thing that decides - nothing at the call site can tell, which is why the
 * three ioctl call sites are textually identical and why reading them cannot
 * settle it. This is the concrete case where the classification has to come from
 * the ABI rather than from the code.
 *
 * The set-request list is short, and the default is writable because the two
 * mistakes are not symmetric: treating a set-request as a get-request unshares a
 * page unnecessarily - one 4 KiB copy on a path that is already a syscall - while
 * treating a get-request as a set-request hands the emulator a pointer into the
 * shared read-only base and faults inside the ioctl. An unrecognised request
 * therefore gets the writable accessor.
 */
static void* to_ptr_ioctl(rvvm_addr_t addr, uint64_t cmd)
{
    switch (cmd) {
    case UAPI_TIOCSPGRP:     // session leader group: a source
    case UAPI_TIOCSCTTY:     // controlling terminal: a source
    case UAPI_TIOCSPTLCK:    // unlockpt(): a source
        return to_ptr(addr);
    default:
        // TCGETS, TIOCGWINSZ and TIOCGPTN fill; so may anything not listed.
        return to_ptr_wr(addr);
    }
}
#define UAPI_FIONREAD    0x541B
/* Signals whose disposition the emulator has to act on itself, because it
 * cannot run a host-installed handler for the guest. asm-generic numbering, the
 * guest ABI's. */
#define UAPI_SIGILL      4
#define UAPI_SIGINT      2
#define UAPI_SIGKILL     9
#define UAPI_SIGSEGV    11
#define UAPI_SIGALRM    14
#define UAPI_SIGTERM    15
#define UAPI_SIGCHLD    17
#define UAPI_SIGCONT    18
#define UAPI_SIGSTOP    19
#define UAPI_SIGTSTP    20
#define UAPI_SIGTTIN    21
#define UAPI_SIGTTOU    22
#define UAPI_SIGURG     23
#define UAPI_SIGWINCH   28

/* rt_sigprocmask(how) - asm-generic, the guest ABI's. */
#define UAPI_SIG_BLOCK    0
#define UAPI_SIG_UNBLOCK  1
#define UAPI_SIG_SETMASK  2

/* sigaltstack(2) and the one sigaction flag that decides where a frame lands.
 * CPython's faulthandler installs an alternate stack precisely so it can run
 * after a SIGSEGV; without the syscall it dies at initialization with ENOSYS. */
#define UAPI_SS_DISABLE   0x00000002
#define UAPI_SS_ONSTACK   0x00000001
#define UAPI_SA_ONSTACK   0x08000000
#define UAPI_SA_SIGINFO   0x00000004
#define UAPI_MINSIGSTKSZ  2048

/*
 * Termios bits the virtual TTY's input path acts on (asm-generic values, the
 * guest ABI's, not the host's). TTY_*_DEFAULT is the state TCGETS reports
 * before the guest changes anything and therefore what the line discipline
 * starts in - it must stay in sync with the TCGETS answer in user_tty_ioctl().
 */
#define TTY_IFLAG_ICRNL    0x0100  // input CR -> NL
#define TTY_IFLAG_IXON     0x0400  // Ctrl-S/Ctrl-Q flow control (reported only)
#define TTY_IFLAG_DEFAULT  (TTY_IFLAG_ICRNL | TTY_IFLAG_IXON)
#define TTY_LFLAG_ISIG     0x0001  // Ctrl-C: signal the foreground process
#define TTY_LFLAG_ICANON   0x0002  // canonical: assemble lines, handle erase
#define TTY_LFLAG_ECHO     0x0008  // echo typed characters
#define TTY_LFLAG_ECHOE    0x0010  // erase echoes as "\b \b"
#define TTY_LFLAG_ECHOK    0x0020  // kill echoes the line
#define TTY_LFLAG_IEXTEN   0x8000
#define TTY_LFLAG_DEFAULT  (TTY_LFLAG_ISIG | TTY_LFLAG_ICANON | TTY_LFLAG_ECHO | \
                            TTY_LFLAG_ECHOE | TTY_LFLAG_ECHOK | TTY_LFLAG_IEXTEN)

// asm-generic struct termios: 4 flag words + c_line + c_cc[32] + 2 speeds
typedef struct __attribute__((packed)) {
    uint32_t c_iflag, c_oflag, c_cflag, c_lflag;
    uint8_t  c_line;
    uint8_t  c_cc[32];
    uint32_t c_ispeed, c_ospeed;
} uapi_termios_t;

typedef struct {
    uint16_t ws_row, ws_col, ws_xpixel, ws_ypixel;
} uapi_winsize_t;

// Defined further down (it belongs with the TLS it reads); the TTY ioctl and the
// line discipline need it before that.
static inline rvvm_userland_t* uctx(void);

// Job control, also defined far below: the TTY ioctl answers for the console's
// foreground group, the line discipline signals it, and a child's exit/stop
// raises SIGCHLD in its parent's address space.
static rvvm_userland_t* userland_family_root(rvvm_userland_t* ctx);
static size_t userland_signal_group(rvvm_userland_t* ctx, uint32_t pgid, uint32_t sig);
static void userland_notify_parent(rvvm_userland_t* actor, rvvm_process_t* proc, uint32_t sig);

static int64_t user_tty_ioctl(uint64_t cmd, void* arg, int32_t pid)
{
    switch (cmd) {
        case UAPI_TCGETS: {
            uapi_termios_t t;
            memset(&t, 0, sizeof(t));
            t.c_iflag = uctx()->tty_iflag;
            t.c_oflag = 0x1 | 0x4;          // OPOST | ONLCR (matches user_tty_write LF->CRLF)
            t.c_cflag = 0x30 | 0x80 | 0xF;  // CS8 | CREAD | B38400
            t.c_lflag = uctx()->tty_lflag;
            memcpy(t.c_cc, uctx()->tty_cc, TTY_CC_NCCS);
            t.c_ispeed = t.c_ospeed = 0xF;  // B38400
            memcpy(arg, &t, sizeof(t));
            /* isatty() is exactly this probe succeeding; without the trace a
             * "console looks dead" symptom cannot be told apart from a guest
             * that went non-interactive because TCGETS never landed here. */
                RVVM_TRC(RVVM_TRC_TTY, "tty:  syscall %ld TCGETS -> console isatty=yes (canon=%d echo=%d isig=%d)",
                          (long)tls_cur_syscall,
                          (int)!!(t.c_lflag & TTY_LFLAG_ICANON),
                          (int)!!(t.c_lflag & TTY_LFLAG_ECHO),
                          (int)!!(t.c_lflag & TTY_LFLAG_ISIG));
            return 0;
        }
        case UAPI_TIOCGWINSZ: {
            /* Report the attached session's real grid rather than the
             * compile-time default: the host may have resized it to match its
             * viewport (the Android console derives its row count from the view
             * height while keeping the column count fixed), and a full-screen
             * guest lays itself out from this value - answering 24x80 while the
             * host shows, say, 60 rows would leave most of them permanently
             * blank. With no session attached this stays the built-in 24x80. */
            rvvm_userland_t* ctx = uctx();
            uapi_winsize_t ws = { VTERM_ROWS, VTERM_COLS, 0, 0 };
            if (ctx && ctx->tty) {
                int rows = VTERM_ROWS, cols = VTERM_COLS;
                rvvm_tty_lock(ctx->tty);
                rvvm_tty_get_size(ctx->tty, &rows, &cols);
                rvvm_tty_unlock(ctx->tty);
                if (rows > 0 && rows <= 0xFFFF) ws.ws_row = (uint16_t)rows;
                if (cols > 0 && cols <= 0xFFFF) ws.ws_col = (uint16_t)cols;
            }
            memcpy(arg, &ws, sizeof(ws));
            return 0;
        }
        case UAPI_TCSETS:
        case UAPI_TCSETSW:
        case UAPI_TCSETSF:
            // The guest's terminal modes are honoured for what shapes the input
            // path: ICANON / ECHO / ECHOE / ISIG and the c_cc characters the
            // line discipline acts on (VINTR, VERASE, VEOF, VSUSP). That is what
            // lets a full-screen app turn off canonical mode and receive raw
            // keys - and what lets a line editor in raw mode tell its own ^C
            // from a typed byte. The remaining words stay fixed, matching
            // TCGETS above.
            if (arg) {
                const uapi_termios_t* t = arg;
                uctx()->tty_lflag = t->c_lflag;
                uctx()->tty_iflag = t->c_iflag;
                memcpy(uctx()->tty_cc, t->c_cc, TTY_CC_NCCS);
                    RVVM_TRC(RVVM_TRC_TTY, "tty:  syscall %ld TCSETS lflag=%lx (canon=%d echo=%d isig=%d vintr=%02x)",
                              (long)tls_cur_syscall, (unsigned long)t->c_lflag,
                              (int)!!(t->c_lflag & TTY_LFLAG_ICANON),
                              (int)!!(t->c_lflag & TTY_LFLAG_ECHO),
                              (int)!!(t->c_lflag & TTY_LFLAG_ISIG),
                              (unsigned)t->c_cc[TTY_CC_VINTR]);
            }
            return 0;
        case UAPI_TIOCSWINSZ:
            // Window size changes: accepted and ignored. The grid belongs to
            // the host (it is sized to the host viewport, see TIOCGWINSZ
            // above), so a guest-requested resize does not move it.
            return 0;
        case UAPI_TIOCGPGRP: {
            /* The console's foreground group, as tcsetpgrp(3) last set it. With
             * none claimed the caller is the answer, which is what a shell
             * without job control expects: it compares this with getpgrp() and,
             * when the two agree, concludes it is in the foreground - two
             * different answers would send it round the loop of signalling
             * itself, which is exactly how job control ends up "turned off". */
            rvvm_userland_t* root = userland_family_root(uctx());
            uint32_t         fg   = root->tty_fg_pgid ? root->tty_fg_pgid : (uint32_t)pid;
            if (!arg) {
                return -UAPI_EINVAL;
            }
            memcpy(arg, &fg, sizeof(fg));
            return 0;
        }
        case UAPI_TIOCSPGRP: {
            /* tcsetpgrp(3): who this terminal's line discipline signals. The
             * group lives in the console's family, so it is recorded at the
             * family root - the context the input path reads it back from. A
             * pgid whose last member is already gone is still accepted, which
             * is what Linux does (the check is that it is in the session). */
            uint32_t pgid = 0;
            if (!arg) {
                return -UAPI_EINVAL;
            }
            memcpy(&pgid, arg, sizeof(pgid));
            userland_family_root(uctx())->tty_fg_pgid = pgid;
            return 0;
        }
        case UAPI_TIOCSCTTY:
            /* A session can own the console too: accepting is what keeps a shell
             * from deciding the terminal is somebody else's, and with no claim
             * recorded /dev/tty already answers the console. One terminal at a
             * time, though - a caller that claimed a pty is refused, the way
             * Linux refuses a second controlling terminal. */
            if (uctx()->ctty) {
                return -UAPI_EPERM;
            }
            return 0;
        case UAPI_TIOCNOTTY:
            userland_clear_ctty(uctx());
            return 0;
    }
    return -UAPI_ENOTTY;
}

/* ============================================================
 * Guest virtual TTY input
 *
 * The keyboard half of the console. The host hands us the byte sequence a
 * real terminal receives (printable UTF-8, '\r' for Enter, 0x7F for
 * Backspace, ESC sequences for the arrows, ...); we run the line discipline
 * the guest's termios advertises and queue the cooked bytes for read(0).
 *
 * This lives here rather than in each host on purpose: the VTerm, the termios
 * answers and the output line discipline are already in this file, so both
 * the Android and the win32 host get identical console behaviour for free.
 * ============================================================ */

// Queue cooked bytes for the guest. Caller holds tty_in_lock. Returns the
// number of bytes actually queued (the ring may be full).
static size_t tty_cooked_push(rvvm_userland_t* ctx, const void* buf, size_t len)
{
    const uint8_t* p = buf;
    size_t space = TTY_IN_RING - ctx->tty_cooked_len;
    if (len > space) {
        len = space;
    }
    for (size_t i = 0; i < len; ++i) {
        size_t idx = (ctx->tty_cooked_head + ctx->tty_cooked_len) % TTY_IN_RING;
        ctx->tty_cooked[idx] = p[i];
        ctx->tty_cooked_len++;
    }
    return len;
}

// Queue cooked bytes for the guest, in front of whatever is already waiting.
// Caller holds tty_in_lock. For a terminal's answer to a cursor query: the
// guest asked the question while input typed by a script was already queued,
// and it is about to read that answer first. A report appended behind the
// script is read as the first characters of the script - the line is eaten as
// a malformed report and the shell waits for a line that never comes. The
// head cursor moves back into space already consumed, so nothing queued is
// moved or lost.
static size_t tty_cooked_push_front(rvvm_userland_t* ctx, const void* buf, size_t len)
{
    const uint8_t* p = buf;
    size_t space = TTY_IN_RING - ctx->tty_cooked_len;
    if (len > space) {
        len = space;
    }
    if (!len) {
        return 0;
    }
    ctx->tty_cooked_head =
        (ctx->tty_cooked_head + TTY_IN_RING - len) % TTY_IN_RING;
    for (size_t i = 0; i < len; ++i) {
        size_t idx = (ctx->tty_cooked_head + i) % TTY_IN_RING;
        ctx->tty_cooked[idx] = p[i];
    }
    ctx->tty_cooked_len += len;
    return len;
}

// Drain up to len bytes out of the ring. Caller holds tty_in_lock.
static size_t tty_cooked_pop(rvvm_userland_t* ctx, void* buf, size_t len)
{
    uint8_t* p = buf;
    if (len > ctx->tty_cooked_len) {
        len = ctx->tty_cooked_len;
    }
    for (size_t i = 0; i < len; ++i) {
        p[i] = ctx->tty_cooked[ctx->tty_cooked_head];
        ctx->tty_cooked_head = (ctx->tty_cooked_head + 1) % TTY_IN_RING;
    }
    ctx->tty_cooked_len -= len;
    return len;
}

/* How long a parked keyboard waits before looking at the ring again. Only the
 * timeout matters: it is what makes a run reset (which empties the ring) or a
 * teardown visible without a wake. The same 5ms the pty end parks with. */
#define TTY_ROOM_POLL_NS 5000000ULL

/*
 * Queue cooked bytes for the guest, waiting for room rather than dropping any.
 *
 * The pty end has the same rule for the same reason (see
 * rvvm_session_pty_input): a client typing faster than a shell can read is a
 * client whose keystrokes are about to be lost, and keystrokes are the one
 * thing a terminal must not lose. Waiting is what back-pressure means here -
 * the host's keyboard pump parks inside this call and stops reading its console,
 * so the typing queues in that console's own buffer, which is where a terminal
 * that has fallen behind puts it.
 *
 * The unit goes in whole, after waiting for all of it: a reader takes whatever
 * is at the head of the ring, so a push in pieces would hand it half a line -
 * or half an escape sequence, which is worse.
 *
 * The caller holds tty_in_lock, and it is dropped while waiting or the reader
 * could never make room. The discipline's own state (the line under assembly,
 * the ESC scan) is visible to another caller for that window; one keyboard
 * calls this per run, the same single-caller assumption the read side makes
 * about a single reader (see user_tty_read). Parking here is a host thread's
 * business only - every caller of rvvm_user_tty_input() is one (the win32
 * window, the console pipe, the Android input thread, rvvm_user's own pump),
 * never a guest thread. A guest thread parking here would be the very reader
 * that has to drain the ring, which is why the cursor report still pushes
 * without waiting (see user_tty_write).
 */
static void tty_cooked_push_wait(rvvm_userland_t* ctx, const void* buf, size_t len)
{
    if (!len) {
        return;
    }
    for (;;) {
        if (ctx->tty_in_eof) {
            return;   /* torn down: the run is over and nothing will read this */
        }
        if (TTY_IN_RING - ctx->tty_cooked_len >= len) {
            tty_cooked_push(ctx, buf, len);
            return;
        }
        /* Full: the guest has to read before there is room, so wake it (there
         * is data waiting now) and wait for the room it makes. */
        spin_unlock(&ctx->tty_in_lock);
        rvvm_event_wake(&ctx->tty_in_event);
        rvvm_event_wait(&ctx->tty_room_event, TTY_ROOM_POLL_NS);
        spin_lock(&ctx->tty_in_lock);
    }
}

/*
 * Columns of screen the character just echoed occupies.
 *
 * Read back from the VTerm rather than from a width table of our own: libvterm
 * decides which cells a character fills (its wcwidth covers CJK and emoji, and
 * is not part of its public API), and the host renderer draws exactly those
 * cells, so a private table could disagree with both and leave half a
 * character behind. The cursor sits one column past the character, where the
 * cell under it answers the question; against the right margin libvterm parks
 * it as a phantom *on* the character instead (see putglyph() in state.c), and
 * there the start column gives the width away, a wide glyph being unable to
 * start at the last column.
 */
static int user_tty_erased_cols(rvvm_userland_t* ctx)
{
    if (!ctx->tty) {
        return 1;
    }
    /* Take the screen from the session's VTerm instead of a cached pointer: the
     * screen travels with the VTerm, and asking for it is what keeps the erase
     * echo honest for a session the host attached moments ago - a NULL screen
     * here would silently degrade every erase to a single column.
     * vterm_obtain_screen() just returns the existing screen for a VTerm that
     * has one. */
    VTerm*       vt  = ctx->tty->vt;
    VTermScreen* scr = vterm_obtain_screen(vt);
    VTermState*  st  = vterm_obtain_state(vt);
    int cols = 1;
    int trows = VTERM_ROWS, tcols = VTERM_COLS;

    spin_lock(&ctx->tty->lock);
    /* The right margin is wherever the VTerm currently ends: the host may have
     * resized it to its viewport, so the compile-time default is only the
     * fallback. */
    vterm_get_size(vt, &trows, &tcols);
    /* Pending scrolls are only folded into the matrix here, and a cell read
     * before that can still be the previous generation of the screen. */
    vterm_screen_flush_damage(scr);
    VTermPos cur;
    vterm_state_get_cursorpos(st, &cur);

    VTermScreenCell cell;
    if (vterm_screen_get_cell(scr, cur, &cell) && cell.chars[0]
        && cur.col + cell.width >= tcols) {
        cols = cell.width;              // right margin: cursor on the character
    } else if (cur.col > 0
        && vterm_screen_get_cell(scr, (VTermPos){ cur.row, cur.col - 1 }, &cell)) {
        /* One column back is either the gap cell of a wide character - the
         * chars[0] == -1 marker the host renderer keys on as well - or the
         * character itself, when it was a narrow one. */
        cols = cell.chars[0] == (uint32_t)-1 ? 2 : 1;
    }
    spin_unlock(&ctx->tty->lock);
    return cols;
}

// Echo an erase: back over the character's cells, blank them, and return the
// cursor to where it was, so the next keystroke lands in the same place. With
// ECHOE clear a real terminal only moves the cursor and leaves the character
// visible.
static void user_tty_erase_echo(rvvm_userland_t* ctx, int cols, bool echoe)
{
    char seq[3 * 8];
    size_t n = 0;
    if (cols < 1) {
        cols = 1;
    } else if (cols > 8) {
        cols = 8;                       // no character is wider than this
    }
    for (int i = 0; i < cols; ++i) {
        seq[n++] = '\b';
    }
    if (echoe) {
        for (int i = 0; i < cols; ++i) {
            seq[n++] = ' ';
        }
        for (int i = 0; i < cols; ++i) {
            seq[n++] = '\b';
        }
    }
    user_tty_vt_write(ctx, seq, n);
}

// How many bytes the lead byte of a UTF-8 sequence claims, 0 if it is not one.
static int tty_utf8_seq_len(uint8_t b)
{
    if (b < 0x80)         return 1;
    if ((b & 0xE0) == 0xC0) return 2;
    if ((b & 0xF0) == 0xE0) return 3;
    if ((b & 0xF8) == 0xF0) return 4;
    return 0;                   // a continuation byte, or an invalid lead
}

/*
 * Drop the last character from the pending line, and report how many bytes went
 * away (0 when the line is already empty).
 *
 * A character, not a byte, which is the whole point of this function: the line
 * holds UTF-8, so erasing one byte of a multi-byte character would hand the
 * guest an invalid sequence and would take three Backspaces to remove one CJK
 * character. The tail is walked back over the continuation bytes onto the lead
 * byte, and the whole sequence is taken only when the lead byte claims exactly
 * the bytes that are there: anything malformed (a stray continuation byte, a
 * sequence truncated at the head of the line) is erased a byte at a time, so a
 * broken burst cannot swallow the character before it.
 *
 * Note that this is one *codepoint*, the same unit a Linux tty's VERASE
 * removes: a combining mark that got in as its own codepoint, or one emoji of a
 * ZWJ sequence, still takes a press each.
 */
static size_t tty_line_erase(rvvm_userland_t* ctx)
{
    size_t len = ctx->tty_line_len;
    if (!len) {
        return 0;
    }
    size_t start = len - 1;
    size_t nbytes = 1;
    if (ctx->tty_line[start] & 0x80) {
        while (start > 0 && (ctx->tty_line[start] & 0xC0) == 0x80) {
            start--;
        }
        nbytes = len - start;
        if ((ctx->tty_line[start] & 0xC0) == 0x80
            || tty_utf8_seq_len(ctx->tty_line[start]) != (int)nbytes) {
            start = len - 1;        // not a well-formed sequence: last byte only
            nbytes = 1;
        }
    }
    ctx->tty_line_len = start;
    return nbytes;
}

// Defined with the guest signal delivery below the syscall dispatch.
static bool userland_deliver_signal(rvvm_userland_t* ctx, uint32_t sig);

// Run one host input burst through the line discipline.
static void user_tty_input(rvvm_userland_t* ctx, const void* buf, size_t len)
{
    const uint8_t* p = buf;
    bool wake = false;
    bool interrupt = false;
    bool susp = false;

    spin_lock(&ctx->tty_in_lock);

    uint32_t lflag = ctx->tty_lflag;
    uint32_t iflag = ctx->tty_iflag;
    uint8_t  vintr = ctx->tty_cc[TTY_CC_VINTR];
    uint8_t  vsusp = ctx->tty_cc[TTY_CC_VSUSP];
    uint8_t  verase = ctx->tty_cc[TTY_CC_VERASE];
    uint8_t  veof   = ctx->tty_cc[TTY_CC_VEOF];
    bool canon = (lflag & TTY_LFLAG_ICANON) != 0;
    bool icrnl = (iflag & TTY_IFLAG_ICRNL) != 0;
    bool echo  = (lflag & TTY_LFLAG_ECHO)   != 0;
    bool echoe = (lflag & TTY_LFLAG_ECHOE)  != 0;
    bool isig  = (lflag & TTY_LFLAG_ISIG)   != 0;

    for (size_t i = 0; i < len; ++i) {
        uint8_t c = p[i];

        // ICRNL: the keyboard's Enter arrives as CR and reads back as NL -
        // but only while the guest still has ICRNL set. A full-screen program
        // that switches to raw mode clears it (it does its own key handling),
        // and then Enter has to stay CR: that is the byte vi waits for before
        // it will accept an ex command.
        if (icrnl && c == '\r') {
            c = '\n';
        }

        // ISIG: Ctrl-C and Ctrl-Z are not data. A real tty signals the
        // foreground process group, drops the pending line and never hands the
        // byte over. Which signal that is, and what its default disposition
        // does to the group, is decided after the loop. The keys come from the
        // guest's own c_cc, so "stty intr ^X" means what it says, and a zero
        // entry (_POSIX_VDISABLE) leaves the byte as ordinary input.
        if (isig && ((vintr && c == vintr) || (vsusp && c == vsusp))) {
            const bool  ctrl_c = (vintr && c == vintr);
            char        note[4];
            tty_caret_note(c, note);
            interrupt |= ctrl_c;
            susp      |= !ctrl_c;
            ctx->tty_line_len = 0;
            ctx->tty_esc_state = 0;
            ctx->tty_esc_hold_len = 0;
            /* Echoed like ECHOCTL makes a real tty do: the ^C notation is the
             * line discipline's doing, independent of the guest's ECHO - and
             * an interactive shell edits in raw mode (ECHO off), so tying the
             * echo to it would leave ^C invisible exactly where it matters.
             * The notation goes to both sinks the guest's own console writes
             * use: the VTerm screen, and the raw console - a console host
             * (rvvm_ash) displays the raw one and never renders the screen.
             * The raw leg mirrors the DEV_CONSOLE write: console_sink when the
             * host installed one, the host's stdout otherwise. */
            user_tty_vt_write(ctx, note, 4);
            if (ctx->console_sink) {
                ctx->console_sink(1, note, 4);
            } else {
                ssize_t raw_echo = write(1, note, 4);
                (void)raw_echo;
            }
            continue;
        }

        if (!canon) {
            // Raw mode (guest cleared ICANON): hand the byte straight through
            // and echo it verbatim - the guest owns its own line editing.
            // A canonical scan caught mid-sequence cannot continue here: the
            // held bytes go over untouched, since the guest may well be the
            // one waiting for the report the scan was matching.
            /* The held piece and this byte are one unit - a reader must not be
             * handed half an escape sequence - so they are built here and
             * queued in a single push. */
            uint8_t piece[2 + sizeof(ctx->tty_esc_hold) + 1];
            size_t  plen = 0;
            if (ctx->tty_esc_state == 1) {
                piece[plen++] = 0x1b;
            } else if (ctx->tty_esc_state == 2) {
                piece[plen++] = 0x1b;
                piece[plen++] = '[';
                memcpy(piece + plen, ctx->tty_esc_hold, ctx->tty_esc_hold_len);
                plen += ctx->tty_esc_hold_len;
            }
            ctx->tty_esc_state = 0;
            ctx->tty_esc_hold_len = 0;
            piece[plen++] = c;
            tty_cooked_push_wait(ctx, piece, plen);
            if (echo) {
                user_tty_vt_write(ctx, (const char*)&c, 1);
            }
            wake = true;
            continue;
        }

        // --- canonical mode ---
        // The host terminal answers a guest's ESC[6n cursor query by putting
        // ESC[<row>;<col>R back into the input - the same channel as typed
        // keys. The guest asks (and consumes the answer) in raw mode, but the
        // answer can come back after it restored canonical mode (busybox ash
        // runs every command that way), so the scan below has to recognise a
        // report in either mode or the reply is read as the start of a typed
        // line. What a real terminal never does is *echo* the report - that is
        // what would put a "[30;1R" prefix on the prompt - and it does not put
        // it in the line being assembled, which would do the same. It goes to
        // the guest's read(0) and nowhere else. Raw mode passes everything
        // through untouched - the waiting guest consumes the report itself.
        if (c == 0x1b && ctx->tty_esc_state != 1) {
            // Hold a fresh ESC: it may grow into a cursor report.
            ctx->tty_esc_state = 1;
            ctx->tty_esc_hold_len = 0;
            continue;
        }
        if (ctx->tty_esc_state) {
            if (ctx->tty_esc_state == 1) {
                if (c == '[') {
                    ctx->tty_esc_state = 2;
                    ctx->tty_esc_hold_len = 0;
                    continue;
                }
                // Not a CSI: it was a plain ESC key. Deliver it, then let c
                // fall through to the ordinary handling below.
                ctx->tty_esc_state = 0;
                if (echo) {
                    user_tty_vt_write(ctx, "\x1b", 1);
                }
                if (ctx->tty_line_len < sizeof(ctx->tty_line)) {
                    ctx->tty_line[ctx->tty_line_len++] = 0x1b;
                }
            } else if ((c >= '0' && c <= '9') || c == ';') {
                if (ctx->tty_esc_hold_len < sizeof(ctx->tty_esc_hold)) {
                    ctx->tty_esc_hold[ctx->tty_esc_hold_len++] = c;
                    continue;
                }
                // Parameter overflow: not a report we care to match. Deliver
                // everything held, then let c fall through below.
                ctx->tty_esc_state = 0;
                if (echo) {
                    user_tty_vt_write(ctx, "\x1b[", 2);
                }
                if (ctx->tty_line_len + 2 <= sizeof(ctx->tty_line)) {
                    ctx->tty_line[ctx->tty_line_len++] = 0x1b;
                    ctx->tty_line[ctx->tty_line_len++] = '[';
                }
                        } else if (c == 'R' && ctx->tty_esc_hold_len < sizeof(ctx->tty_esc_hold)) {
                // A complete cursor-position report. It is not typing - it is
                // not echoed, and it does not join the line being assembled -
                // but it IS the answer the guest is parked waiting for, and it
                // was being dropped whole. That left an interactive shell
                // blocked on its first prompt with no way out, which reads as
                // a dead console and is not one: the guest asked a question
                // and the terminal was swallowing the answer. Delivered to
                // read(0) instead, which is where the app that asked expects
                // to find it.
                /* One insertion, in order: pushing the three pieces
                 * separately would reverse them, and the guest reads this as
                 * a single report. */
                char report[3 + sizeof(ctx->tty_esc_hold) + 1];
                report[0] = 0x1b;
                report[1] = '[';
                memcpy(report + 2, ctx->tty_esc_hold, ctx->tty_esc_hold_len);
                report[2 + ctx->tty_esc_hold_len] = 'R';
                tty_cooked_push_front(ctx, report, 3 + ctx->tty_esc_hold_len);
                RVVM_TRC(RVVM_TRC_TTY, "tty:  delivered cursor report ESC[%.*sR",
                          (int)ctx->tty_esc_hold_len, (const char*)ctx->tty_esc_hold);
                ctx->tty_esc_state = 0;
                ctx->tty_esc_hold_len = 0;
                wake = true;
                continue;
            }
 else {
                // The sequence is not a report: deliver what was held, then
                // let c fall through to the ordinary handling below.
                ctx->tty_esc_state = 0;
                if (echo) {
                    user_tty_vt_write(ctx, "\x1b[", 2);
                }
                if (ctx->tty_line_len + 2 <= sizeof(ctx->tty_line)) {
                    ctx->tty_line[ctx->tty_line_len++] = 0x1b;
                    ctx->tty_line[ctx->tty_line_len++] = '[';
                }
                if (echo) {
                    user_tty_vt_write(ctx, (const char*)ctx->tty_esc_hold, ctx->tty_esc_hold_len);
                }
                for (size_t h = 0; h < ctx->tty_esc_hold_len && ctx->tty_line_len < sizeof(ctx->tty_line); ++h) {
                    ctx->tty_line[ctx->tty_line_len++] = ctx->tty_esc_hold[h];
                }
                ctx->tty_esc_hold_len = 0;
            }
        }

        if (verase && c == verase) {
            // Erase the last character, whole: one Backspace takes one
            // character the user typed, however many bytes of UTF-8 that is,
            // out of the line the guest will read and off the screen.
            if (ctx->tty_line_len) {
                int cols = user_tty_erased_cols(ctx);
                tty_line_erase(ctx);
                if (echo) {
                    user_tty_erase_echo(ctx, cols, echoe);
                }
            }
            continue;
        }

        if (veof && c == veof) {
            // Ctrl-D: deliver the pending line as-is; on an empty line it is
            // the classic end-of-file, which read(0) reports as 0.
            if (ctx->tty_line_len) {
                tty_cooked_push_wait(ctx, ctx->tty_line, ctx->tty_line_len);
                ctx->tty_line_len = 0;
            } else {
                ctx->tty_eof_pending = 1;
            }
            wake = true;
            continue;
        }

        if (c == '\n') {
            // Enter: flush the assembled line, newline included.
            if (echo) {
                user_tty_vt_write(ctx, "\r\n", 2);
            }
            if (ctx->tty_line_len && ctx->tty_line_len < sizeof(ctx->tty_line)) {
                /* The line and its newline go in as one unit: a canonical-mode
                 * read(2) waits for a whole line, so a reader that could see the
                 * line without the newline ending it would be handed half a
                 * command. The buffer has room for the newline in every case but
                 * a line already at its full width. */
                ctx->tty_line[ctx->tty_line_len++] = '\n';
                tty_cooked_push_wait(ctx, ctx->tty_line, ctx->tty_line_len);
                ctx->tty_line_len = 0;
            } else {
                /* An empty line, or one at the full width: the one case that
                 * hands the newline over on its own. */
                tty_cooked_push_wait(ctx, ctx->tty_line, ctx->tty_line_len);
                ctx->tty_line_len = 0;
                tty_cooked_push_wait(ctx, "\n", 1);
            }
            wake = true;
            continue;
        }

        if (ctx->tty_line_len < sizeof(ctx->tty_line)) {
            ctx->tty_line[ctx->tty_line_len++] = c;
            if (echo) {
                user_tty_vt_write(ctx, (const char*)&c, 1);
            }
        }
    }

    spin_unlock(&ctx->tty_in_lock);
    if (wake) {
        rvvm_event_wake(&ctx->tty_in_event);
    }
    if (interrupt || susp) {
        /* The foreground process group first: a running command dies with
         * 128+SIGINT, or parks on ^Z and is reported as WIFSTOPPED to the shell
         * waiting for it. With nothing of that group alive the signal is the
         * reader's own - an interactive shell with no job running - and takes
         * its disposition there: a registered handler runs (the shell's own ^C
         * handling), and with none the run ends, which is what 130 = 128 +
         * SIGINT has always meant here. */
        uint32_t sig = interrupt ? UAPI_SIGINT : UAPI_SIGTSTP;
        uint32_t fg  = userland_family_root(ctx)->tty_fg_pgid;
        if (!userland_signal_group(ctx, fg, sig)) {
            if (!userland_deliver_signal(ctx, sig)) {
                rvvm_user_stop(ctx->machine, 128 + (int)sig);
            }
        }
    }
}

// True while a cooked byte, a pending EOF, or a torn-down TTY is available.
static bool user_tty_readable(rvvm_userland_t* ctx)
{
    return ctx->tty_cooked_len || ctx->tty_eof_pending || ctx->tty_in_eof;
}

/*
 * Serve read(0, ...) from the virtual TTY.
 *
 * @block  when true and nothing is queued, wait for host input instead of
 *         returning early. The first iovec of a readv() blocks, the rest do
 *         not, so a multi-segment read returns as soon as the console drains.
 *
 * Returns the byte count, 0 for EOF, or a negative errno. A single reader is
 * assumed (an interactive console is read by one thread at a time): the wake
 * below rouses one waiter per queued burst.
 */
static int64_t user_tty_read(rvvm_userland_t* ctx, void* buf, size_t count, bool block)
{
    if (!buf) {
        return -UAPI_EFAULT;
    }
    if (!count) {
        return 0;
    }

    for (;;) {
        spin_lock(&ctx->tty_in_lock);
        if (atomic_load_uint32(&ctx->sig_pending) || userland_thread_finished()) {
            // A signal arrived while the guest was parked on read(0) - or the
            // thread was ended: return -EINTR so the vCPU reaches the delivery
            // boundary / unwinds. The handler runs before the guest observes
            // the EINTR.
            spin_unlock(&ctx->tty_in_lock);
            return -UAPI_EINTR;
        }
        if (ctx->tty_cooked_len) {
            size_t n = tty_cooked_pop(ctx, buf, count);
            spin_unlock(&ctx->tty_in_lock);
            /* Room appeared: a keyboard parked because the ring was full has to
             * hear about it, or the rest of a paste waits out the poll. */
            rvvm_event_wake(&ctx->tty_room_event);
                /* What the guest's read(0) actually gets: the byte-level
                 * truth about control characters (0x03/0x04/DEL/ESC...) the
                 * guest's line editor has to make sense of. */
                char shown[64];
                size_t s = 0;
                for (size_t i = 0; i < n && s < sizeof(shown) - 4; ++i) {
                    uint8_t ch = ((uint8_t*)buf)[i];
                    if (ch >= 0x20 && ch < 0x7f) {
                        shown[s++] = (char)ch;
                    } else {
                        shown[s++] = '\\';
                        shown[s++] = 'x';
                        shown[s++] = "0123456789abcdef"[ch >> 4];
                        shown[s++] = "0123456789abcdef"[ch & 15];
                    }
                }
                shown[s] = 0;
                RVVM_TRC(RVVM_TRC_TTY, "tty:  read(0) -> %u \"%s\"", (unsigned)n, shown);
            return (int64_t)n;
        }
        if (ctx->tty_eof_pending) {
            ctx->tty_eof_pending = 0;
            spin_unlock(&ctx->tty_in_lock);
            return 0;
        }
        if (ctx->tty_in_eof) {
            spin_unlock(&ctx->tty_in_lock);
            return 0;
        }
        spin_unlock(&ctx->tty_in_lock);

        if (!block) {
            return 0;
        }
        rvvm_event_wait(&ctx->tty_in_event, RVVM_EVENT_INFINITE);
    }
}

void rvvm_user_set_tty_callback(rvvm_machine_t* machine, rvvm_user_tty_callback callback, void* userdata)
{
    rvvm_userland_t* ctx = rvvm_userland_ctx(machine);
    if (!ctx) {
        return;
    }
    ctx->tty_cb       = callback;
    ctx->tty_userdata = userdata;
}

/*
 * Push host keyboard input toward the guest's virtual TTY.
 *
 * `buf`/`len` is the byte sequence a real terminal would receive from the
 * keyboard: printable UTF-8, '\r' for Enter, 0x7F for Backspace, "\x1b[A" and
 * friends for the arrow keys, 0x03/0x04 for Ctrl-C/Ctrl-D. The bytes are run
 * through the line discipline the guest's termios advertises (ICRNL, ICANON
 * line assembly, ECHO) and the cooked result is what the guest's read(0, ...)
 * / readv(0, ...) returns. Echo is written into the VTerm, so the host's next
 * snapshot shows the typing.
 *
 * Safe to call from any thread, but the bytes are serialized against the
 * guest's own fd 1/2 output through the session lock. A no-op when no TTY is
 * attached.
 */
void rvvm_user_tty_input(rvvm_machine_t* machine, const void* buf, size_t len)
{
    rvvm_userland_t* ctx = rvvm_userland_ctx(machine);
    if (!ctx || !buf || !len) {
        return;
    }
    if (!userland_console_is_terminal(ctx)) {
        return; // no virtual TTY attached: nowhere to echo and nothing to read
    }
    user_tty_init(ctx);
    if (ctx->tty) {
        /* Typing belongs to the live screen: a view parked in history comes
         * home first, or the echo of what is being typed would land off screen
         * and the console would look dead. The view is the session's state, so
         * the reset belongs here rather than in every host. */
        rvvm_tty_lock(ctx->tty);
        rvvm_tty_follow_locked(ctx->tty);
        rvvm_tty_unlock(ctx->tty);
    }
    user_tty_input(ctx, buf, len);
}

/*
 * Context of the guest the calling thread is running, for the deep helpers that
 * have no hart to reach the machine through. Set once per guest thread when it
 * enters the wrap loop - guest threads are 1:1 with host threads and a hart
 * never migrates between them - so a plain TLS variable is enough.
 */
#ifndef THREAD_LOCAL
#define THREAD_LOCAL
#endif
static THREAD_LOCAL rvvm_userland_t* tls_userland = NULL;

static inline rvvm_userland_t* uctx(void)
{
    return tls_userland;
}

/* Guest-visible monotonic time: host monotonic minus the run's start. Internal
 * waits keep calling userland_monotonic_ns() directly - they need the host
 * clock, not the guest's rebased one. */
static uint64_t guest_uptime_ns(void)
{
    rvvm_userland_t* ctx = uctx();
    uint64_t         now = userland_monotonic_ns();

    if (!ctx || now <= ctx->run_start_ns) {
        return 0;
    }
    return now - ctx->run_start_ns;
}

/* Linux's clock ids (the guest passes these numbers; the host's headers need
 * not define every one of them). */
#define RVVM_CLOCK_MONOTONIC       1
#define RVVM_CLOCK_MONOTONIC_RAW   4
#define RVVM_CLOCK_MONOTONIC_COARSE 6
#define RVVM_CLOCK_BOOTTIME        7

/* /proc/stat's btime is the guest's boot epoch, not the host's: the wall clock
 * minus the run's uptime. */
static unsigned long long guest_btime(void)
{
    uint64_t now = (uint64_t)time(NULL);
    uint64_t up  = guest_uptime_ns() / 1000000000ULL;
    return (unsigned long long)(now > up ? now - up : 0);
}

/* The machine the calling thread is running a guest in, or NULL when it is not
 * running one. Declared with the translation helpers at the top of the file,
 * which is where the singleton it replaces used to live. */
static rvvm_machine_t* cur_machine(void)
{
    rvvm_userland_t* ctx = uctx();
    return ctx ? ctx->machine : NULL;
}

// Reset the guest address-space allocator for a fresh run (rvvm_user_linux)
static void guest_vm_init(void)
{
    rvvm_userland_t* ctx = uctx();
    ctx->guest_stack_top  = (ctx->machine->mem.addr + ctx->machine->mem.size) & ~(rvvm_addr_t)(GUEST_PAGE_SIZE - 1);
    ctx->guest_stack_base = ctx->guest_stack_top - GUEST_STACK_SIZE;
    ctx->guest_mmap_end   = ctx->guest_stack_base;
    ctx->guest_bump       = GUEST_MMAP_BASE;
    ctx->guest_brk_start  = 0;
    ctx->guest_brk_end    = GUEST_MMAP_BASE;
    ctx->guest_brk_ptr    = 0;
    ctx->guest_free_num   = 0;

    /* A fresh address space has no alternate signal stack: sigaltstack() must
     * answer SS_DISABLE until the guest installs one, and execve() drops the
     * old one along with the address space it lived in. */
    ctx->altstack_sp    = 0;
    ctx->altstack_size  = 0;
    ctx->altstack_flags = UAPI_SS_DISABLE;
    ctx->altstack_on    = false;
}

// Hand out @size bytes of guest address space, zeroed like a fresh mapping
static bool guest_range_alloc(rvvm_addr_t* out, rvvm_addr_t hint, size_t size, bool fixed)
{
    rvvm_userland_t* ctx = uctx();
    size = align_size_up(size, GUEST_PAGE_SIZE);
    if (!size) {
        return false;
    }

    if (fixed) {
        /* A fixed mapping may legitimately land below the mmap area: a dynamic
         * loader maps .bss / guard pages right next to the image, and mremap()
         * moves a mapping wherever it fits. Only the NULL page and the mmap
         * ceiling are off limits - like Linux, such a mapping replaces
         * whatever was there. */
        if (hint < GUEST_PAGE_SIZE || hint + size > ctx->guest_mmap_end) {
            return false;
        }
        RVVM_TRC(RVVM_TRC_MMAP, "DBG fixed map: %llx..%llx (bump %llx, %u hole(s))",
                 (unsigned long long)hint, (unsigned long long)(hint + size),
                 (unsigned long long)ctx->guest_bump,
                 (unsigned)ctx->guest_free_num);
        memset(to_ptr_wr(hint), 0, size);
        *out = hint;
        return true;
    }

    // First fit in the free list
    for (size_t i = 0; i < ctx->guest_free_num; ++i) {
        if (ctx->guest_free[i].size >= size) {
            rvvm_addr_t addr = ctx->guest_free[i].addr;
            ctx->guest_free[i].addr += size;
            ctx->guest_free[i].size -= size;
            if (!ctx->guest_free[i].size) {
                ctx->guest_free[i] = ctx->guest_free[--ctx->guest_free_num];
            }
            memset(to_ptr_wr(addr), 0, size);
            *out = addr;
            return true;
        }
    }

    // Then a hint above the bump pointer, then the bump pointer itself
    if (hint >= ctx->guest_bump && hint >= GUEST_MMAP_BASE && hint + size <= ctx->guest_mmap_end) {
        memset(to_ptr_wr(hint), 0, size);
        *out = hint;
        return true;
    }
    if (ctx->guest_bump + size > ctx->guest_mmap_end) {
        return false;
    }
    rvvm_addr_t addr = ctx->guest_bump;
    ctx->guest_bump += size;
    if (size >= (1u << 20)) {
        RVVM_TRC(RVVM_TRC_MMAP, "DBG alloc: zeroing %llx bytes at %llx (mmap_end %llx)", (long long)size, (long long)addr,
                  (long long)ctx->guest_mmap_end);
    }
    memset(to_ptr_wr(addr), 0, size);
    if (size >= (1u << 20)) {
        RVVM_TRC(RVVM_TRC_MMAP, "DBG alloc: zeroed ok");
    }
    *out = addr;
    return true;
}

static void guest_range_free(rvvm_addr_t addr, size_t size)
{
    rvvm_userland_t* ctx = uctx();
    rvvm_addr_t end = align_size_up(addr + size, GUEST_PAGE_SIZE);
    addr            = align_size_down(addr, GUEST_PAGE_SIZE);
    size            = end - addr;
    if (addr < GUEST_MMAP_BASE || addr + size > ctx->guest_mmap_end || !size) {
        return;
    }
    for (size_t i = 0; i < ctx->guest_free_num; ++i) {
        if (ctx->guest_free[i].addr + ctx->guest_free[i].size == addr) {
            ctx->guest_free[i].size += size;
            return;
        }
        if (addr + size == ctx->guest_free[i].addr) {
            ctx->guest_free[i].addr = addr;
            ctx->guest_free[i].size += size;
            return;
        }
    }
    if (ctx->guest_free_num < GUEST_FREE_MAX) {
        ctx->guest_free[ctx->guest_free_num].addr = addr;
        ctx->guest_free[ctx->guest_free_num].size = size;
        ctx->guest_free_num++;
    }
}

/*
 * A host libc that does not define one of these names cannot return it either,
 * so the entry is neutralised with a value errno can never take (errno is
 * always positive) instead of breaking the build. win32 lacks all of them.
 */
#ifndef ENOTBLK
#define ENOTBLK (-1)
#endif
#ifndef ERESTART
#define ERESTART (-1)
#endif
#ifndef ESTRPIPE
#define ESTRPIPE (-1)
#endif
#ifndef EUSERS
#define EUSERS (-1)
#endif
#ifndef ESOCKTNOSUPPORT
#define ESOCKTNOSUPPORT (-1)
#endif
#ifndef EPFNOSUPPORT
#define EPFNOSUPPORT (-1)
#endif
#ifndef ESHUTDOWN
#define ESHUTDOWN (-1)
#endif
#ifndef ETOOMANYREFS
#define ETOOMANYREFS (-1)
#endif
#ifndef EHOSTDOWN
#define EHOSTDOWN (-1)
#endif
#ifndef ESTALE
#define ESTALE (-1)
#endif
#ifndef EDQUOT
#define EDQUOT (-1)
#endif
#ifndef ENOMEDIUM
#define ENOMEDIUM (-1)
#endif
#ifndef EMEDIUMTYPE
#define EMEDIUMTYPE (-1)
#endif

/*
 * Host -> guest errno translation.
 *
 * The guest was built against the riscv64 Linux UAPI numbers; the host has its
 * own set (BSD/macOS moves EAGAIN to 35, win32 moves the whole socket family to
 * 100+) and the two only happen to agree for the low codes. Letting a host errno
 * through untouched therefore hands the guest a *different* error than the one
 * that happened: host ENOSYS(40) reads as guest ELOOP, host ENAMETOOLONG(38) as
 * guest ENOSYS, host EWOULDBLOCK(140) as nothing at all.
 *
 * Lookups are keyed by the host value, which makes an alias pair such as
 * EOPNOTSUPP/ENOTSUP or EWOULDBLOCK/EAGAIN harmless: both spellings are present
 * and resolve to the same guest code, the first match wins. On a Linux or
 * Android host every entry is an identity mapping, so the table is a no-op there
 * and the platform default is unchanged.
 */
static const struct host_guest_errno {
    int host, guest;
} host_guest_errno_map[] = {
    // Base set
    { EPERM, UAPI_EPERM },
    { ENOENT, UAPI_ENOENT },
    { ESRCH, UAPI_ESRCH },
    { EINTR, UAPI_EINTR },
    { EIO, UAPI_EIO },
    { ENXIO, UAPI_ENXIO },
    { E2BIG, UAPI_E2BIG },
    { ENOEXEC, UAPI_ENOEXEC },
    { EBADF, UAPI_EBADF },
    { ECHILD, UAPI_ECHILD },
    { EAGAIN, UAPI_EAGAIN },
    { EWOULDBLOCK, UAPI_EWOULDBLOCK },
    { ENOMEM, UAPI_ENOMEM },
    { EACCES, UAPI_EACCESS },
    { EFAULT, UAPI_EFAULT },
    { ENOTBLK, UAPI_ENOTBLK },
    { EBUSY, UAPI_EBUSY },
    { EEXIST, UAPI_EEXIST },
    { EXDEV, UAPI_EXDEV },
    { ENODEV, UAPI_ENODEV },
    { ENOTDIR, UAPI_ENOTDIR },
    { EISDIR, UAPI_EISDIR },
    { EINVAL, UAPI_EINVAL },
    { ENFILE, UAPI_ENFILE },
    { EMFILE, UAPI_EMFILE },
    { ENOTTY, UAPI_ENOTTY },
    { ETXTBSY, UAPI_ETXTBSY },
    { EFBIG, UAPI_EFBIG },
    { ENOSPC, UAPI_ENOSPC },
    { ESPIPE, UAPI_ESPIPE },
    { EROFS, UAPI_EROFS },
    { EMLINK, UAPI_EMLINK },
    { EPIPE, UAPI_EPIPE },
    { EDOM, UAPI_EDOM },
    { ERANGE, UAPI_ERANGE },

    // File, process and IPC (the point where Linux and the hosts diverge)
    { EDEADLK, UAPI_EDEADLK },
    { ENAMETOOLONG, UAPI_ENAMETOOLONG },
    { ENOLCK, UAPI_ENOLCK },
    { ENOSYS, UAPI_ENOSYS },
    { ENOTEMPTY, UAPI_ENOTEMPTY },
    { ELOOP, UAPI_ELOOP },
    { ENOMSG, UAPI_ENOMSG },
    { EIDRM, UAPI_EIDRM },
    { ENOSTR, UAPI_ENOSTR },
    { ENODATA, UAPI_ENODATA },
    { ETIME, UAPI_ETIME },
    { ENOSR, UAPI_ENOSR },
    { ENOLINK, UAPI_ENOLINK },
    { EPROTO, UAPI_EPROTO },
    { EBADMSG, UAPI_EBADMSG },
    { EOVERFLOW, UAPI_EOVERFLOW },
    { EILSEQ, UAPI_EILSEQ },
    { ERESTART, UAPI_ERESTART },
    { ESTRPIPE, UAPI_ESTRPIPE },
    { EUSERS, UAPI_EUSERS },
    { EDQUOT, UAPI_EDQUOT },
    { ENOMEDIUM, UAPI_ENOMEDIUM },
    { EMEDIUMTYPE, UAPI_EMEDIUMTYPE },
    { ECANCELED, UAPI_ECANCELED },
    { EOWNERDEAD, UAPI_EOWNERDEAD },
    { ENOTRECOVERABLE, UAPI_ENOTRECOVERABLE },

    // Sockets and network: a whole 40-entry block apart on win32
    { ENOTSOCK, UAPI_ENOTSOCK },
    { EDESTADDRREQ, UAPI_EDESTADDRREQ },
    { EMSGSIZE, UAPI_EMSGSIZE },
    { EPROTOTYPE, UAPI_EPROTOTYPE },
    { ENOPROTOOPT, UAPI_ENOPROTOOPT },
    { EPROTONOSUPPORT, UAPI_EPROTONOSUPPORT },
    { ESOCKTNOSUPPORT, UAPI_ESOCKTNOSUPPORT },
    { EOPNOTSUPP, UAPI_EOPNOTSUPP },
    { ENOTSUP, UAPI_ENOTSUP },
    { EPFNOSUPPORT, UAPI_EPFNOSUPPORT },
    { EAFNOSUPPORT, UAPI_EAFNOSUPPORT },
    { EADDRINUSE, UAPI_EADDRINUSE },
    { EADDRNOTAVAIL, UAPI_EADDRNOTAVAIL },
    { ENETDOWN, UAPI_ENETDOWN },
    { ENETUNREACH, UAPI_ENETUNREACH },
    { ENETRESET, UAPI_ENETRESET },
    { ECONNABORTED, UAPI_ECONNABORTED },
    { ECONNRESET, UAPI_ECONNRESET },
    { ENOBUFS, UAPI_ENOBUFS },
    { EISCONN, UAPI_EISCONN },
    { ENOTCONN, UAPI_ENOTCONN },
    { ESHUTDOWN, UAPI_ESHUTDOWN },
    { ETOOMANYREFS, UAPI_ETOOMANYREFS },
    { ETIMEDOUT, UAPI_ETIMEDOUT },
    { ECONNREFUSED, UAPI_ECONNREFUSED },
    { EHOSTDOWN, UAPI_EHOSTDOWN },
    { EHOSTUNREACH, UAPI_EHOSTUNREACH },
    { EALREADY, UAPI_EALREADY },
    { EINPROGRESS, UAPI_EINPROGRESS },
    { ESTALE, UAPI_ESTALE },
};

// Return last errno like a syscall interface
static int last_errno(void)
{
    int host_err = errno;
    for (size_t i = 0; i < STATIC_ARRAY_SIZE(host_guest_errno_map); ++i) {
        if (host_guest_errno_map[i].host == host_err) {
            return -host_guest_errno_map[i].guest;
        }
    }
    /*
     * Not in the table: either a host call that failed without setting errno
     * (0, which is not a real error code) or a host error we have never seen.
     * Hand it through rather than inventing a code, but make a genuinely new one
     * visible once so the table can be extended.
     */
    if (host_err > 0) {
        DO_ONCE({ rvvm_warn("Unmapped host errno %d leaked to the guest", host_err); });
    }
    return -host_err;
}

// Return negative values on -1 error like a syscall interface does
static rvvm_addr_t errno_ret(int64_t val)
{
    if (val == -1) {
        return last_errno();
    } else {
        return val;
    }
}

PUBLIC void rvvm_user_set_console_sink(rvvm_machine_t* machine, rvvm_user_console_sink callback)
{
    rvvm_userland_t* ctx = rvvm_userland_ctx(machine);
    if (ctx) ctx->console_sink = callback;
}

/* Bind/reach the host's own context for this machine. The core never looks
 * inside it - it is the host's state that has to be reachable from a guest's
 * syscall path, where the only thing available is the vCPU (cpu->machine). */
PUBLIC void rvvm_user_set_host_ctx(rvvm_machine_t* machine, void* host_ctx)
{
    rvvm_userland_t* ctx = rvvm_userland_ctx(machine);
    if (ctx) ctx->host_ctx = host_ctx;
}

PUBLIC void* rvvm_user_host_ctx(rvvm_machine_t* machine)
{
    rvvm_userland_t* ctx = rvvm_userland_ctx(machine);
    return ctx ? ctx->host_ctx : NULL;
}

PUBLIC void rvvm_user_set_exit_callback(rvvm_machine_t* machine, rvvm_user_exit_callback callback)
{
    rvvm_userland_t* ctx = rvvm_userland_ctx(machine);
    if (ctx) ctx->exit_callback = callback;
}

/*
 * Whether @path is already a host-absolute path.
 *
 * Both spellings, because the hosts are not one platform: a POSIX build wants a
 * leading '/', and a Windows build has to recognise "C:\dir" and the UNC form
 * "\\server\share" as well - a prefix starting with a drive letter is absolute
 * there and looks relative to a check that only looks for '/'.
 *
 * MinGW's CRT accepts '/'-separated absolute paths, so a leading '/' counts on
 * Windows too. That is the one place the two platforms are deliberately not
 * treated differently: the alternative is rejecting a path the host's own
 * syscalls would have accepted, which buys nothing.
 */
static bool host_path_is_absolute(const char* path)
{
    if (!path || !path[0]) {
        return false;
    }
    if (path[0] == '/' || path[0] == '\\') {
        return true;
    }
    /* "C:" alone is the drive's current directory, not an absolute path, so it
     * needs the separator after it to count. */
    return path[1] == ':' && (path[2] == '/' || path[2] == '\\');
}

/*
 * @path as a host-absolute path, or NULL when it cannot be made one.
 *
 * A relative path is joined onto the current working directory rather than
 * refused, because the callers are hosts naming a directory they can see, and
 * "runtime/rootfs" is a thing a person types. It is resolved HERE, once, at the
 * point a host hands over a prefix - and that is the whole reason this is not
 * done in map_abs_path_ex() or wherever the path is finally used:
 *
 *   - rvvm_user_linux_ex() chdir()s into the prefix, which moves the cwd; a
 *     prefix still relative afterwards would resolve against the directory it
 *     just entered, so "./rootfs/etc/x" would become "<rootfs>/rootfs/etc/x".
 *   - path_wrapped() compares a getcwd() result against the prefix as a literal
 *     string, so a relative prefix can never match and the "already wrapped,
 *     don't chdir again" test never passes.
 *   - the prefix is concatenated onto guest paths and handed to host syscalls,
 *     which resolve a relative result against whatever the cwd is by then.
 *
 * All three want an absolute string, and all three are downstream of the setter.
 * Making the invariant "a stored prefix is absolute" hold at the one place a
 * host sets it is what keeps three consumers from each having to know it.
 *
 * NULL when getcwd() fails: a prefix that cannot be resolved must not be stored,
 * because storing it would put back exactly the bug this removes.
 */
static const char* host_path_absolute(char* buffer, size_t size, const char* path)
{
    char    cwd[UAPI_PATH_MAX];
    size_t  at = 0;

    if (!path || !path[0]) {
        return NULL;
    }
    if (host_path_is_absolute(path)) {
        return path;
    }
    if (!getcwd(cwd, sizeof(cwd))) {
        return NULL;
    }
    at = rvvm_strlcpy(buffer, cwd, size);
    if (at >= size) {
        return NULL;
    }
    /* One separator, and only when there is not already one: the cwd can end in
     * a separator on Windows ("C:\") and a doubled one is harmless there but is
     * a different string to the hostfs path a test compares against. */
    if (at > 0 && buffer[at - 1] != '/' && buffer[at - 1] != '\\') {
        if (at + 1 >= size) {
            return NULL;
        }
        buffer[at++] = '/';
        buffer[at]   = '\0';
    }
    rvvm_strlcpy(buffer + at, path, size - at);
    return buffer;
}

/* Make the root row agree with where the run's "/" actually lives: the prefix
 * directory when there is one, an empty memory filesystem when there is not.
 *
 * Called from rvvm_user_set_prefix() and from the namespace's own creation, which
 * are the two moments the answer can change - a host is free to name a rootfs
 * after the context exists (vp_bundle_mount does, and win32_cmdpost_bridge.c and
 * jni_bridge.c both do), so the machine has to be right whether that happened
 * before the table was built or after. */
static void userland_root_backing_sync(rvvm_userland_t* ctx)
{
    rvvm_memfs_t* fresh  = NULL;
    rvvm_memfs_t* old;
    bool          placed = false;

    if (!ctx || !ctx->mountns) {
        /* Nothing to point yet: the namespace is built from the same answer when
         * it appears. */
        return;
    }
    if (!ctx->prefix_path) {
        /* Built outside the lock: allocating under the namespace lock would put an
         * allocator in front of every other thread's lookup. */
        fresh = rvvm_memfs_create(false, 0);
        if (!fresh) {
            rvvm_warn("no memory for the root filesystem; the guest keeps the empty "
                      "root it had");
            return;
        }
    }
    spin_lock(&ctx->mountns->lock);
    old = mount_root_set_backing(ctx->mountns, ctx->prefix_path != NULL, fresh, &placed);
    spin_unlock(&ctx->mountns->lock);
    rvvm_memfs_free(old);       /* freeing NULL is a no-op, and so is freeing a
                                 * storage the row never took */
    if (!placed) {
        rvvm_memfs_free(fresh);
    }
}

PUBLIC void rvvm_user_set_prefix(rvvm_machine_t* machine, const char* prefix)
{
    rvvm_userland_t* ctx = rvvm_userland_ctx(machine);
    char             absolute[UAPI_PATH_MAX];
    const char*      resolved;

    if (!ctx) {
        return;
    }
    safe_free(ctx->prefix_owned);
    ctx->prefix_owned = NULL;
    ctx->prefix_path  = NULL;
    if (prefix && prefix[0]) {
        /* Resolved here rather than by each host: this setter is where a host
         * hands over a real rootfs, so it is the host boundary. See
         * host_path_absolute() for what breaks downstream if the stored string is
         * relative. */
        resolved = host_path_absolute(absolute, sizeof(absolute), prefix);
        if (!resolved) {
            rvvm_warn("prefix %s is relative and the working directory could not be "
                      "read; the guest's root becomes an empty filesystem", prefix);
        } else {
            /* From `resolved`, not from `absolute`: the helper returns the
             * caller's own pointer when the path was already absolute, having
             * written nothing to the buffer - so reading the buffer there would
             * hand back whatever was on the stack. */
            size_t len = strlen(resolved) + 1;
            char*  copy = safe_malloc(len);
            memcpy(copy, resolved, len);
            ctx->prefix_owned = copy;
            ctx->prefix_path  = copy;
        }
    }
    /* The other half of what a prefix means: it is the root row's host directory,
     * so naming one - or naming none - moves where "/" is. */
    userland_root_backing_sync(ctx);
}

PUBLIC const char* rvvm_user_get_prefix(rvvm_machine_t* machine)
{
    rvvm_userland_t* ctx = rvvm_userland_ctx(machine);
    return ctx ? ctx->prefix_path : NULL;
}

PUBLIC void rvvm_user_set_guest_hostfs(rvvm_machine_t* machine, bool allow)
{
    rvvm_userland_t* ctx = rvvm_userland_ctx(machine);

    if (ctx) {
        ctx->guest_hostfs_allowed = allow;
    }
}

/*
 * The command line's arguments are scanned by rvvm_cmdline_get()/
 * rvvm_cmdline_has() in utils.c. They are not re-implemented here: the core, the
 * logger and both hosts all ask questions of one string, and three scanners over
 * it is three answers to disagree.
 */

PUBLIC void rvvm_user_set_cmdline(rvvm_machine_t* machine, const char* str)
{
    const char* root;

    if (!machine) {
        return;
    }
    /* rvvm_set_cmdline() rather than a private store: the device tree copy and
     * /proc/cmdline have to come from the same call, or a kernel guest and a
     * userland guest on this machine disagree about what it was booted with. */
    rvvm_set_cmdline(machine, str ? str : "");

    /* Only root=. See the header for why init= is not here: it names the first
     * program, and that is a question about what this host installed, which the
     * core cannot answer. */
    root = rvvm_cmdline_get(machine->cmdline, "root");
    rvvm_user_set_guest_root(machine, root);
}

PUBLIC const char* rvvm_user_get_cmdline(rvvm_machine_t* machine)
{
    return machine ? machine->cmdline : "";
}

PUBLIC const char* rvvm_user_cmdline_arg(rvvm_machine_t* machine, const char* key)
{
    return machine ? rvvm_cmdline_get(machine->cmdline, key) : NULL;
}

PUBLIC bool rvvm_user_cmdline_has(rvvm_machine_t* machine, const char* key)
{
    return machine && rvvm_cmdline_has(machine->cmdline, key);
}


PUBLIC void rvvm_user_set_assets(rvvm_machine_t* machine, const rvvm_asset_ops_t* ops, void* userdata)
{
    rvvm_userland_t* ctx = rvvm_userland_ctx(machine);
    if (ctx) {
        ctx->asset_ops  = ops;
        ctx->asset_user = userdata;
    }
}

PUBLIC void rvvm_user_set_shadow(rvvm_machine_t* machine, vp_shadow_t* shadow)
{
    rvvm_userland_t* ctx = rvvm_userland_ctx(machine);
    if (ctx) {
        ctx->shadow = shadow;
        /* The view holds the index pointer as well as the root, so a new index
         * means a new view even when the root did not change. */
        vp_shadow_view_init(&ctx->shadow_view, shadow, ctx->guest_root_path);
        /* A new index is a new namespace: any directory replay from a previous
         * one would list names that no longer exist. */
        memset(ctx->shadow_dirs, 0, sizeof(ctx->shadow_dirs));
    }
}

/*
 * root=: the guest directory that becomes "/".
 *
 * NOT the hostfs base. Those are two different things and conflating them is
 * what this used to do - root= went straight into rvvm_user_set_prefix(), so a
 * boot argument named a host directory, and the same command line meant
 * different runs on two machines because the rootfs sits under the APK's private
 * directory on Android and under the release tree on win32. A boot argument that
 * is not portable is not a boot argument.
 *
 * So root= is a path in the guest's own namespace, and it composes with the
 * prefix instead of replacing it:
 *
 *     guest /foo  ->  <prefix><root>/foo
 *
 * which is what chroot(2) does. On the index side it is the same idea from the
 * other end: every lookup goes through ctx->shadow_view, which prepends the root
 * before asking the index. Both halves are needed and neither is sufficient -
 * applying only the prefix half was measured and a guest chrooted into /sbin
 * still read /etc/resolv.conf, because the answer came from the index.
 *
 * Accepted forms, and nothing else:
 *
 *   absent, "", "/"   no chroot. The guest's "/" is the rootfs, which is what a
 *                     boot without root= means and what every run here did
 *                     before this argument existed.
 *   "/some/path"      that directory, relative to the prefix.
 *
 * A relative path is refused rather than resolved against the process's cwd:
 * cwd is wherever the host happened to be started, so `root=runtime/rootfs` and
 * `root=/runtime/rootfs` would be two different machines' roots on the same
 * build. An unusable root= is worse than none - it would chroot the run into
 * somewhere empty and every failure afterwards would be about the wrong thing.
 *
 * Only takes effect when the root is a host directory, because that is the only
 * case where there is something for it to be relative to. With no prefix the root
 * is an empty memory filesystem (see userland_root_backing_sync()), which has no
 * directory to name a part of - so a root= is refused rather than quietly ignored,
 * since an empty root that is not the one asked for is worse than a refusal: every
 * failure afterwards would be about the wrong directory.
 */
PUBLIC void rvvm_user_set_guest_root(rvvm_machine_t* machine, const char* root)
{
    rvvm_userland_t* ctx = rvvm_userland_ctx(machine);
    char             normalized[VP_SHADOW_PATH_MAX];

    if (!ctx) {
        return;
    }
    /* Reset first, so a refused root leaves the whole index visible rather than
     * the previous root - a run whose second root= was rejected should not be
     * left in the first one's subtree by accident. */
    safe_free(ctx->guest_root_path);
    ctx->guest_root_path = NULL;

    if (root && root[0] && !(root[0] == '/' && root[1] == '\0')) {
        if (root[0] != '/') {
            rvvm_warn("root=%s is not an absolute path; ignoring it (the guest's / "
                      "stays the rootfs)", root);
        } else if (!vp_shadow_normalize(normalized, sizeof(normalized), root)) {
            rvvm_warn("root=%s is not a usable path; ignoring it", root);
        } else {
            /* Normalized before it is stored, so every later comparison against
             * it - and the view's own copy - is against one spelling. Copied
             * rather than pointed at, because `normalized` is this frame's. */
            size_t n = strlen(normalized) + 1;
            char*  copy = safe_malloc(n);
            memcpy(copy, normalized, n);
            ctx->guest_root_path = copy;
        }
    }
    /* Rebuilt even when nothing changed: this is the one place the view and the
     * root can disagree, and there is no second path by which they are kept in
     * step. */
    vp_shadow_view_init(&ctx->shadow_view, ctx->shadow, ctx->guest_root_path);
    /* Directory replays are dropped as well as the view being rebuilt. A tracked
     * directory holds an index into the shadow, chosen by a lookup under the
     * PREVIOUS root, and a getdents64() on it would replay that subtree's names
     * into a directory that is now somewhere else. Same reasoning as
     * rvvm_user_set_shadow(): a different namespace cannot answer a cursor from
     * the old one. It costs a re-open of each directory, which nothing does
     * often, and it is the difference between a chroot that hides /etc and one
     * that lists it until the guest happens to re-open the directory. */
    memset(ctx->shadow_dirs, 0, sizeof(ctx->shadow_dirs));
}

PUBLIC const char* rvvm_user_get_guest_root(rvvm_machine_t* machine)
{
    rvvm_userland_t* ctx = rvvm_userland_ctx(machine);
    return ctx ? ctx->guest_root_path : NULL;
}

static bool proc_mem_readable(const void* addr, size_t size)
{
    static int fd = 0;
    DO_ONCE({
        fd = vma_anon_memfd(4096);
        if (fd < 0) rvvm_fatal("Failed to create memfd!");
    });
    return write(fd, addr, size) == (ssize_t)size;
}

/*
 * Guest symbolization for crash backtraces. Setting RVVM_ADDR2LINE to an
 * addr2line (or llvm-addr2line, the CLIs are compatible) makes the crash
 * report batch-hand the guest addresses of every frame to that tool together
 * with the ELF image they belong to, which is still on the host disk:
 *
 *   RVVM_ADDR2LINE=C:/msys64/mingw64/bin/addr2line.exe
 *
 * turns a frame into "CL_Init (client/cl_main.c:812)" instead of a bare
 * relocation offset. Off by default (no environment variable, no subprocess).
 *
 * The image paths are per instance, not file-scope: they live in
 * rvvm_userland_t (group C) and are read back through uctx() when a crash is
 * reported - with a second guest in the process, a shared pair of paths would
 * resolve one guest's frames against the other's symbols.
 */

#if defined(_WIN32)
#define proc_popen  _popen
#define proc_pclose _pclose
#else
#define proc_popen  popen
#define proc_pclose pclose
#endif

static void proc_symbolize(const char* label, const char* elf, const rvvm_addr_t* addrs, size_t count)
{
    const char* tool = getenv("RVVM_ADDR2LINE");
    if (!tool || !tool[0] || !elf || !elf[0] || !count) {
        return;
    }
    // One tool invocation per image: addresses as arguments, two output lines
    // (function, location) per address
    char cmd[4096];
#if defined(_WIN32)
    /* The Win32 CRT spawns the tool itself instead of going through a shell,
     * and hands the first word to CreateProcess() verbatim: quoting the
     * program name makes it fail with "The filename, directory name, or volume
     * label syntax is incorrect.", while quoted *arguments* are fine. */
    if (rvvm_strfind(tool, " ")) {
        rvvm_warn("RVVM_ADDR2LINE path must not contain spaces");
        return;
    }
    size_t len = rvvm_snprintf(cmd, sizeof(cmd), "%s -f -C -e \"%s\"", tool, elf);
#else
    // popen() goes through a shell, so quote the commands and paths
    size_t len = rvvm_snprintf(cmd, sizeof(cmd), "\"%s\" -f -C -e \"%s\"", tool, elf);
#endif
    size_t used = 0;
    for (size_t i = 0; i < count; ++i) {
        if (len >= sizeof(cmd) - 32) {
            break; // Command line limit, symbolize what fits
        }
        len += rvvm_snprintf(cmd + len, sizeof(cmd) - len, " 0x%llx", (unsigned long long)addrs[i]);
        used++;
    }
    if (!used) {
        return;
    }

    FILE* pipe = proc_popen(cmd, "r");
    if (!pipe) {
        rvvm_warn("Failed to run %s", tool);
        return;
    }
    rvvm_warn("Symbols (%s):", label);
    for (size_t i = 0; i < used; ++i) {
        char func[256] = {0};
        char loc[512]  = {0};
        if (!fgets(func, sizeof(func), pipe) || !fgets(loc, sizeof(loc), pipe)) {
            rvvm_warn(" * * * Symbolizer output ended early!");
            break;
        }
        // Trim trailing line endings
        for (size_t j = 0; func[j]; ++j) {
            if (func[j] == '\n' || func[j] == '\r') func[j] = 0;
        }
        for (size_t j = 0; loc[j]; ++j) {
            if (loc[j] == '\n' || loc[j] == '\r') loc[j] = 0;
        }
        rvvm_warn("  %llx: %s (%s)", (unsigned long long)addrs[i], func, loc);
    }
    proc_pclose(pipe);
}

/*
 * The hostfs base a fresh context starts with, when nobody named another.
 *
 * It used to be "/home/lekkit/stuff/userland/debian" - one developer's home
 * directory, hardcoded, on every build of every platform. It was a directory
 * that exists on exactly one machine on earth, so every other build inherited a
 * prefix pointing at nothing and said so on stderr before it did anything else:
 *
 *     ERROR: Failed to chdir to userland prefix /home/lekkit/stuff/userland/debian
 *
 * That line is worse than noise. It arrives before the guest's first
 * instruction, on every run, including the many that go on to work - because
 * rvvm_user_linux_ex() installs a rootfs over it (see rvvm_user_set_prefix in
 * the win32 bridge and jni_bridge.c) and the run is fine. So the one diagnostic a
 * user sees first is a developer's path failing, and the habit it trains is to
 * ignore stderr.
 *
 * "./runtime/rootfs" is the directory the release tree already uses: that is
 * where vp_bundle_mount() and win32_guest_rootfs_mount() materialize the rootfs
 * (see vp_rootfs.h's VP_BUNDLE_DIR and the "runtime/rootfs" in jni_bridge.c), so
 * the default now points at where the rootfs actually is rather than at a
 * memory of someone's desktop. A host that installs its own still overwrites it,
 * which is why this is only ever a starting point - see ctx->prefix_path.
 *
 * NULL is the answer for a run with no rootfs at all, and it is what the riscv
 * build already uses: the guest's / is then an empty memory filesystem rather
 * than a window onto the host (see userland_root_backing_sync()). It is still not
 * the default here, because the default is meant to point at where the rootfs
 * really is - and a run that wants no rootfs can now ask for one, which it could
 * not before: -no-rootfs in the runner, or simply never calling the setter.
 *
 * Relative, which is worth being straight about: rvvm_user_linux_ex() chdir()s
 * into this (line ~16697), so the default resolves against the cwd the binary was
 * started in. Every host that installs a rootfs overwrites it with an absolute
 * path first - win32_cmdpost_bridge.c and jni_bridge.c both call
 * rvvm_user_set_prefix() with the real location, and the win32 side goes out of
 * its way to locate the bundle by the executable's own directory rather than the
 * cwd. So this default only decides a bare `rvvm_user <elf>` from a release
 * directory, which is the one case where "next to the binary" is what the caller
 * meant anyway. An absolute default was the other option and was worse: it would
 * have to name a build machine's layout to be right anywhere.
 */
#ifndef __riscv
#define USERLAND_DEFAULT_PREFIX "./runtime/rootfs"
#else
#define USERLAND_DEFAULT_PREFIX NULL
#endif

// Defaults applied when a userland context is created (see rvvm_user_linux)
#define USERLAND_DEFAULT_FAKE_ROOT true

/* Component-aware prefix match: "/tmp" has to be followed by '/' or end the
 * path. A bare rvvm_strfind() prefix test also accepted "/tmpfoo", which took
 * any such path out of the prefix and onto the host's own root - a guest could
 * leave its namespace just by naming a directory "/tmp-something". The
 * backslash is for host paths on Windows (the mode store asks the same
 * question of a path the host handed it). */
static bool path_has_prefix(const char* path, const char* prefix)
{
    size_t len = rvvm_strlen(prefix);
    return rvvm_strfind(path, prefix) == path &&
           (path[len] == '/' || path[len] == '\\' || path[len] == 0);
}

/* Is @path something the run's mode store may persist? It is keyed by host
 * path, so only paths under the root prefix belong in it; a hostfs chmod (or a
 * stale entry) outside the root would write the host layout into a file the
 * guest used to be able to read. A run whose root is memory has no host paths
 * of its own, so nothing is persisted there. */
static bool mode_path_persistable(const char* path)
{
    rvvm_userland_t* ctx = uctx();
    if (!ctx) {
        return true;    /* no context (host-side call): leave it to the caller */
    }
    if (!ctx->prefix_path) {
        return false;
    }
    return path_has_prefix(path, ctx->prefix_path);
}

/* ============================================================
 * Mounts
 *
 * The type and the table are declared above rvvm_userland_t, which holds the
 * per-run set. What follows is the lookup and the one place the answer is used.
 */

/* Forward-declared for mount(2)/umount2(2) below, which sit above its
 * definition: a mount point is a guest path, and it has to be made absolute and
 * normalized before it can be looked up in the table, exactly as chdir()'s own
 * check does it. The alternative - moving those two below the path code - would
 * put the namespace they edit on the far side of the path code from the
 * namespace they belong to. */
static bool guest_path_absolutize(char* out, size_t size, const char* path);

/* The mount whose path covers @path, longest match first, or NULL, for the
 * callers that ask whether @path is a mount point - mount(2), umount2(2) - and
 * NOT for path resolution, which wants rvvm_mount_covering() below (the "/" row
 * is deliberately not a match here). Caller holds the namespace lock. See
 * rvvm_mount_ns_t for why the table is not per context. */
static const rvvm_mount_t* rvvm_mount_find(const struct rvvm_mount_ns* ns, const char* path)
{
    const rvvm_mount_t* best = NULL;
    size_t               best_len = 0;
    unsigned             i;

    if (!ns || !path) {
        return NULL;
    }
    for (i = 0; i < ns->count; ++i) {
        const rvvm_mount_t* m = &ns->mounts[i];
        size_t               len;
        /* "/" is in the table for /proc/mounts and is deliberately not a match:
         * every absolute guest path starts with it, so matching it would put
         * every path on a mount and hand the question back to the caller. The
         * run's root is the prefix, which answers a different question. */
        if (m->path[0] == '/' && m->path[1] == '\0') {
            continue;
        }
        len = rvvm_strlen(m->path);
        if (len <= best_len || !path_has_prefix(path, m->path)) {
            continue;
        }
        best = m;
        best_len = len;
    }
    return best;
}

/* The mount row that covers @path as a *namespace* question: longest match
 * first, with the run's own root ("/") as the fallback for anything the table
 * does not otherwise cover. Caller holds the namespace lock.
 *
 * Not the same question as rvvm_mount_find() above, and the difference is why
 * both exist:
 *
 *   rvvm_mount_find()      "is @path itself a mount point (or under one)" -
 *                          mount(2)/umount2(2) ask this, and "/" must NOT count
 *                          there, because every path is under it and finding it
 *                          would make every mount(2) an EBUSY.
 *   rvvm_mount_covering()  "who answers @path" - path resolution asks this, and
 *                          "/" is exactly the answer for a path nothing else
 *                          covers.
 *
 * The "/" row is matched by hand rather than through path_has_prefix(): that
 * helper requires a component boundary after the prefix, and "/foo" has none
 * after the bare "/". The root row covers every absolute path, not the paths
 * that start with a "/" component. */
static const rvvm_mount_t* rvvm_mount_covering(const struct rvvm_mount_ns* ns, const char* path)
{
    const rvvm_mount_t* best = NULL;
    size_t               best_len = 0;
    unsigned             i;

    if (!ns || !path) {
        return NULL;
    }
    for (i = 0; i < ns->count; ++i) {
        const rvvm_mount_t* m = &ns->mounts[i];
        size_t               len;
        bool                 hit;
        if (m->path[0] == '/' && m->path[1] == '\0') {
            len = 1;
            hit = (path[0] == '/');
        } else {
            len = rvvm_strlen(m->path);
            hit = path_has_prefix(path, m->path);
        }
        if (!hit || len <= best_len) {
            continue;
        }
        best     = m;
        best_len = len;
    }
    return best;
}

/* Who answers a guest-absolute path, and the row that says so. @mount is NULL and
 * @provider ROOTFS when nothing but the run's own root covers it - reported that
 * way rather than as the "/" row, so no caller mistakes the root row for a
 * provider with storage of its own. That stops being a distinction the day "/"
 * is served by a real mount (the empty MEMFS root is the next change), and this
 * struct is where that change lands: the answer becomes a provider rather than a
 * boolean. */
typedef struct {
    const rvvm_mount_t*   mount;
    rvvm_mount_provider_t provider;
} rvvm_path_owner_t;

/* Caller holds the namespace lock. */
static rvvm_path_owner_t rvvm_path_owner(const struct rvvm_mount_ns* ns, const char* path)
{
    rvvm_path_owner_t owner;

    owner.mount    = rvvm_mount_covering(ns, path);
    owner.provider = owner.mount ? owner.mount->provider : RVVM_MOUNT_ROOTFS;
    if (owner.provider == RVVM_MOUNT_ROOTFS) {
        owner.mount = NULL;
    }
    return owner;
}

/* Is @abs backed by the host? A host-backed root is a HOSTFS row by provider
 * (see mount_root_set_backing), and so is a hostfs mount; proc/dev/tmpfs/asset
 * paths are the core's own. statx needs to know before it asks the host, so it
 * can keep the same synthetic identity stat(2) gives those rows. */
static bool guest_path_is_host_backed(const char* abs)
{
    rvvm_userland_t*  ctx = uctx();
    rvvm_path_owner_t owner;
    bool              backed = false;

    if (!ctx || !ctx->mountns || !abs) {
        return false;
    }
    spin_lock(&ctx->mountns->lock);
    owner = rvvm_path_owner(ctx->mountns, abs);
    if (owner.mount && (owner.provider == RVVM_MOUNT_HOSTFS ||
                        mount_row_is_root(owner.mount))) {
        backed = true;
    }
    spin_unlock(&ctx->mountns->lock);
    return backed;
}

/* Where a guest-absolute path hangs on the host, if anywhere.
 *
 * The rule is the one the array implemented, unchanged in its first two cases: a
 * path covered by a row of its own does not get the prefix, UNLESS the run's own
 * rootfs has that directory - a minirootfs ships /dev as an empty
 * directory, and sending an access to the host's root, where it does not exist,
 * would lose a directory the guest can see in its own listing. (/tmp ships as
 * one too, but its row owns the name out of its own storage now, so its paths
 * never reach this lookup.) The lookup is on
 * the mount point itself, never on the full path, because a name that does not
 * exist yet has no entry of its own and asking about it would send that very
 * open() to the host.
 *
 * What the callers get is not a yes/no but a directory: @dir is the host directory
 * the path hangs under, and NULL means it has no host form at all. The old boolean
 * could only say "prefix it" or "do not", which was enough while the only host
 * directory in the table was the prefix; a row that names a host directory of its
 * own needs the third answer, and this is where it is decided once.
 *
 * @with_guest_root says whether the run's root= applies inside @dir. It does only
 * for the prefix, because that is the only directory root= is defined against: it
 * says which part of the rootfs the guest calls "/", and a host tree mounted at
 * /mnt/c is not a rootfs at all.
 *
 * Every answer comes from the table, including the one that used to be read off
 * the prefix: prefix == NULL no longer means "the guest's paths are the host's
 * paths". It means the root row is memory-backed, and a memory-backed root has no
 * host directory for a prefix to be put in front of, so its paths have no host
 * form - which is what the callers of memfs_mount_for() are for.
 *
 * @rest is what goes after @dir, and the two cases are genuinely different shapes:
 * the prefix is a *parent*, so the whole guest path goes under it, while a mount
 * owns its own name - /mnt/c maps to the directory itself and only what comes after
 * /mnt/c belongs below it. @rest points into @path and is "" at the mount point.
 *
 * Caller holds the namespace lock: this is half table and half shadow, and the
 * shadow can be replaced under it by another thread. */
static void path_host_mapping(const rvvm_userland_t* ctx, const char* path,
                              const char** dir, const char** rest, bool* with_guest_root)
{
    rvvm_path_owner_t owner;

    *dir             = NULL;
    *rest            = path;
    *with_guest_root = false;
    if (!ctx->mountns || !path) {
        return;
    }
    owner = rvvm_path_owner(ctx->mountns, path);
    if (!owner.mount) {
        /* No row answers at all, which only happens before the namespace exists.
         * The prefix is then the only thing left. */
        *dir             = ctx->prefix_path;
        *with_guest_root = true;
        return;
    }
    if (mount_row_is_root(owner.mount)) {
        /* The run's own root. Host-backed it takes the prefix - that is what the
         * prefix is; memory-backed there is no host directory to put in front of
         * anything, so the path has no host form at all and the syscall layer
         * answers it out of the storage. */
        if (owner.provider == RVVM_MOUNT_HOSTFS) {
            *dir             = ctx->prefix_path;
            *with_guest_root = true;
        }
        return;
    }
    if (ctx->shadow && vp_shadow_view_lookup(&ctx->shadow_view, owner.mount->path) != NULL) {
        /* A mount the rootfs also ships as a real directory - a minirootfs has /dev
         * as an empty one - so the host directory wins and that means the
         * prefix rather than the row's own path. A memory-backed row never gets
         * here: the syscalls that would ask have already answered out of the
         * storage, which is the whole point of the row owning its name. */
        *dir             = ctx->prefix_path;
        *with_guest_root = true;
        return;
    }
    if (owner.provider == RVVM_MOUNT_HOSTFS) {
        /* A hostfs row. An empty host_path is the host's own tree at the same path,
         * which needs no rewriting and no directory to name; a named one is a host
         * directory mounted where the guest asked for it, and it owns that name:
         * /mnt/c IS the directory, and only what follows it goes below. */
        if (owner.mount->host_path[0]) {
            *dir  = owner.mount->host_path;
            *rest = path + strlen(owner.mount->path);
        }
        return;
    }
    /* A core subtree or a memory filesystem: served by the row itself, and
     * prefixing it would aim at a directory nobody made. */
}

/* Parse a tmpfs `size=` value: a byte count, or one of the usual k/m/g suffixes,
 * which is what mount(8) and an fstab line both write. Linux additionally accepts
 * a percentage of RAM, and that is deliberately not read here: this filesystem's
 * size is a count of bytes it hands out, so a share of a machine's memory would
 * be a number with nothing to answer it - and reading "50%" as 50 bytes would be
 * far worse than refusing it. Returns false when the text is not a size. */
static bool memfs_parse_size(const char* text, uint64_t* out)
{
    uint64_t    value = 0;
    const char* p     = text;

    if (!p || !*p) {
        return false;
    }
    while (*p >= '0' && *p <= '9') {
        /* Refused rather than wrapped: a count that stops fitting is not a limit
         * anything will reach, and a wrapped one would be a small limit that looks
         * real. The bound is 62 bits because the suffix still multiplies. */
        if (value > (((uint64_t)1 << 62) / 10)) {
            return false;
        }
        value = value * 10 + (uint64_t)(*p - '0');
        p++;
    }
    if (p == text) {
        return false; /* no digits at all */
    }
    if (*p) {
        uint64_t mul;
        switch (*p) {
            case 'k': case 'K': mul = 1024ULL; break;
            case 'm': case 'M': mul = 1024ULL * 1024ULL; break;
            case 'g': case 'G': mul = 1024ULL * 1024ULL * 1024ULL; break;
            default: return false; /* a suffix this does not know */
        }
        p++;
        if (*p) {
            return false; /* trailing rubbish after the suffix */
        }
        if (value && mul > (((uint64_t)1 << 62) / value)) {
            return false;
        }
        value *= mul;
    }
    *out = value;
    return true;
}

/* The two fields of a tmpfs's mount data this core acts on: `size=`, and `ro`.
 * The data is a comma-separated list.
 *
 * `ro` is read from here as well as from the flags because mount(8) does not
 * always put it in the flags: for a filesystem whose name it does not recognise
 * it passes the whole option list through instead, which is exactly how
 * `mount -t tmpfs -o ro ...` arrives. Both spellings are honoured and either one
 * asking for ro is enough, since a caller that wrote it twice did not mean rw.
 * `rw` needs no arm: writable is what a mount is unless something says otherwise.
 *
 * Fields that are not modelled are ignored rather than refused. mount(8) adds
 * mode=, uid= and friends on its own initiative, and failing a mount over an
 * option that would not have changed the answer stops a routine boot for nothing.
 * A size= that is present and unreadable is EINVAL, which is the one case where
 * ignoring it would leave the guest with a limit it did not ask for. Returns 0
 * with @have_size false when there is no size= at all. */
static rvvm_addr_t memfs_mount_options(const char* data, uint64_t* size_out,
                                       bool* have_size, bool* read_only_out)
{
    const char* p = data;

    *have_size = false;
    while (p && *p) {
        const char* comma = strchr(p, ',');
        size_t      len   = comma ? (size_t)(comma - p) : strlen(p);

        if (len > 5 && !strncmp(p, "size=", 5)) {
            char num[32];
            if (len - 5 >= sizeof(num)) {
                return -UAPI_EINVAL;
            }
            memcpy(num, p + 5, len - 5);
            num[len - 5] = '\0';
            if (!memfs_parse_size(num, size_out)) {
                return -UAPI_EINVAL;
            }
            *have_size = true;
        } else if (len == 2 && !strncmp(p, "ro", 2)) {
            *read_only_out = true;
        }
        if (!comma) {
            break;
        }
        p = comma + 1;
    }
    return 0;
}

/* The row mounted at exactly @abs, or NULL. Deliberately not rvvm_mount_find():
 * that answers "which mount covers this path" with the longest prefix, which is
 * the right question for resolving a path and the wrong one for anything that
 * asks about a mount point itself - a remount of /mnt/sub must not find /mnt and
 * turn that read-only instead. Caller holds the namespace lock. */
static rvvm_mount_t* mount_row_exact(struct rvvm_mount_ns* ns, const char* abs)
{
    unsigned i;

    for (i = 0; i < ns->count; ++i) {
        if (!strcmp(ns->mounts[i].path, abs)) {
            return &ns->mounts[i];
        }
    }
    return NULL;
}

/* The options string a tmpfs row reports, which is what /proc/mounts hands the
 * guest. Written from the storage rather than from the request, so the flag and
 * the size a guest reads there are the ones it is really under: a row that said rw
 * over storage that refuses every write is the kind of lie this whole table exists
 * to stop telling.
 *
 * Takes the storage rather than the row so a row can be described before it exists
 * - which is what mount_row_add() needs, since the string has to be ready by the
 * time the row goes in. */
static void tmpfs_options(char* options, size_t size, rvvm_memfs_t* memfs, bool read_only)
{
    uint64_t limit = rvvm_memfs_size_limit(memfs);

    if (limit) {
        snprintf(options, size, "%s,relatime,size=%lluk",
                 read_only ? "ro" : "rw", (unsigned long long)(limit / 1024));
    } else {
        snprintf(options, size, "%s,relatime", read_only ? "ro" : "rw");
    }
}

/* The row about to be added. A struct rather than eight arguments, and the reason
 * mount(2) and rvvm_user_mount_hostfs() can share one code path: they differ only
 * in which of these they fill in. */
typedef struct {
    const char*           fstype;
    rvvm_mount_provider_t provider;
    const char*           host_path; /* a host directory, for a HOSTFS row that names one */
    rvvm_memfs_t*         memfs;     /* ownership passes to the row on success */
    bool                  read_only; /* a tmpfs whose writes are refused */
} rvvm_mount_spec_t;

/* Add one row at @abs.
 *
 * Refuses a target something already covers, and that is deliberate rather than
 * merely enforced: mounting over a mount needs a tree rather than a longest-match
 * list, and a stack is the wrong shape to ask "what covers here" of. It also
 * absorbs any mount already inside @abs, because longest-match would otherwise
 * leave the outer row answering for the inner path's children and /proc/mounts
 * would list two mounts where one covers both; whatever the absorbed row owned goes
 * with it, so a nested tmpfs does not leak its filesystem. @spec.memfs is freed on
 * every failure, so no caller has to remember to.
 *
 * Does not take the lock itself: the two callers are a syscall and a host API, and
 * neither holds it. */
static rvvm_addr_t mount_row_add(rvvm_userland_t* ctx, const char* abs,
                                 const rvvm_mount_spec_t* spec)
{
    rvvm_mount_t* row;
    unsigned      i;

    spin_lock(&ctx->mountns->lock);
    if (rvvm_mount_find(ctx->mountns, abs)) {
        spin_unlock(&ctx->mountns->lock);
        rvvm_memfs_free(spec->memfs);
        return -UAPI_EBUSY;
    }
    if (ctx->mountns->count >= RVVM_MOUNT_MAX) {
        spin_unlock(&ctx->mountns->lock);
        rvvm_memfs_free(spec->memfs);
        return -UAPI_ENOSPC;
    }
    for (i = 0; i < ctx->mountns->count; ++i) {
        rvvm_mount_t* m = &ctx->mountns->mounts[i];
        unsigned      j;
        if (mount_row_is_root(m)) {
            continue; /* the root is not absorbed by anything */
        }
        if (path_has_prefix(m->path, abs)) {
            mount_row_release(m);
            for (j = i; j + 1 < ctx->mountns->count; ++j) {
                ctx->mountns->mounts[j] = ctx->mountns->mounts[j + 1];
            }
            ctx->mountns->count--;
            memset(&ctx->mountns->mounts[ctx->mountns->count], 0, sizeof(rvvm_mount_t));
            i--;
        }
    }
    row = &ctx->mountns->mounts[ctx->mountns->count];
    memset(row, 0, sizeof(*row));
    rvvm_strlcpy(row->path, abs, sizeof(row->path));
    rvvm_strlcpy(row->fstype, spec->fstype, sizeof(row->fstype));
    row->provider = spec->provider;
    row->memfs    = spec->memfs;
    mount_row_set_fs(row);
    if (spec->host_path) {
        rvvm_strlcpy(row->host_path, spec->host_path, sizeof(row->host_path));
    }
    if (spec->provider == RVVM_MOUNT_MEMFS) {
        /* From the storage, so the row reports the flag and the size it is really
         * under. */
        tmpfs_options(row->options, sizeof(row->options), spec->memfs, spec->read_only);
    } else {
        rvvm_strlcpy(row->options, "rw,relatime", sizeof(row->options));
    }
    ctx->mountns->count++;
    spin_unlock(&ctx->mountns->lock);
    /* A new mount changes what paths resolve to, so a directory replay from the old
     * table would list names that are no longer there - the same reason
     * rvvm_user_set_shadow() drops them. */
    memset(ctx->shadow_dirs, 0, sizeof(ctx->shadow_dirs));
    return 0;
}

/* mount(2) and umount2(2) against the table.
 *
 * These used to be answered without consulting anything: mount(2) returned
 * success for five fstypes and ENOSYS for the rest, umount2(2) returned success
 * always, and neither changed the namespace. The success was there because init
 * and getty refuse to go on otherwise - a real constraint, and not a reason to
 * keep pretending now that there is a table to be honest with.
 *
 *   proc        RVVM_MOUNT_CORE.   The core synthesizes it (userland_proc_*).
 *   devtmpfs    RVVM_MOUNT_CORE.   userland_dev_* and the pty pair.
 *   devpts      RVVM_MOUNT_CORE.   The same, and it is a real capability that
 *                                  was never expressed: /dev/pts holds the
 *                                  rvvm_session_pty_* pairs.
 *   tmpfs       RVVM_MOUNT_MEMFS.  A memory filesystem the mount owns.
 *   sysfs       RVVM_MOUNT_MEMFS.  A generated read-only view, the procfs of
 *                                  device and bus state: the same storage with
 *                                  the write side off for its whole life.
 *   hostfs      RVVM_MOUNT_HOSTFS. A host directory the source names, mounted where
 *                                  the guest asks. This core's name for what WSL
 *                                  calls drvfs and MinGW spells /c - it is the same
 *                                  thing rvvm_user_mount_hostfs() builds, and the
 *                                  reason a host tree the guest may reach is a
 *                                  mount rather than a mode.
 *
 * Anything else is ENOSYS - which is what it already was, and is now for a reason
 * a caller can act on rather than by accident.
 *
 * A tmpfs is the one filesystem here whose bytes the core has: private to the
 * run, dying with the mount, and the only place a size= or a read-only flag has
 * anything behind it. So `data=size=64k` bounds what a guest can store and
 * MS_RDONLY makes every write fail, and both are enforced by the storage rather
 * than recorded on the row - /proc/mounts then reports what is really there,
 * including on a remount, because the string is written from the storage.
 *
 * What is still refused is what would be a lie: MS_NODEV, MS_NOSUID and MS_NOEXEC
 * have nothing behind them for any filesystem here, and MS_RDONLY has nothing
 * behind it for a proc row, since those are served by code that does not
 * implement the check. A sysfs needs no flag: it is read-only whatever the
 * guest asks, because its content is generated rather than stored.
 */
static rvvm_addr_t rvvm_user_mount(const char* source, const char* target,
                                   const char* fstype, unsigned long flags,
                                   const char* data)
{
    rvvm_userland_t*      ctx = uctx();
    rvvm_mount_provider_t provider;
    rvvm_memfs_t*         memfs      = NULL;
    uint64_t              size_limit = 0;
    bool                  have_size  = false;
    bool                  read_only  = false;
    const char*           host_path  = NULL;
    char                  host_abs[RVVM_MOUNT_HOST_MAX];
    char                  abs[UAPI_PATH_MAX];

    if (!target) {
        return -UAPI_EFAULT;
    }
    if (!guest_path_absolutize(abs, sizeof(abs), target)) {
        return -UAPI_ENAMETOOLONG;
    }
    /* The root is the run's own filesystem and a mount cannot replace it, which
     * is what Linux says too. Checked before the fstype, so mounting over "/"
     * is EINVAL rather than an ENOSYS that names the wrong problem. */
    if (abs[0] == '/' && abs[1] == '\0') {
        return -UAPI_EINVAL;
    }

    /* A flag with nothing behind it is worse than a refusal: a guest that mounts
     * /tmp nodev and then writes to it has been told it cannot. Nothing here
     * enforces nodev, nosuid or noexec for any filesystem, so those are refused -
     * checked before the remount below, so the answer does not depend on which row
     * is involved. */
    if (flags & (UAPI_MS_NOSUID | UAPI_MS_NODEV | UAPI_MS_NOEXEC)) {
        return -UAPI_EINVAL;
    }

    /* MS_REMOUNT asks about a mount that is already there, and init and mount(8)
     * pass it routinely. A remount may also leave the filesystem out entirely -
     * mount(8) does - so it is answered before the fstype is looked at: the row
     * already knows what it is. */
    if (flags & UAPI_MS_REMOUNT) {
        int           rc;
        spin_lock(&ctx->mountns->lock);
        {
            rvvm_mount_t* m = mount_row_exact(ctx->mountns, abs);
            rc = 0;
            if (!m) {
                /* Not a mount point, so there is nothing to remount. Linux
                 * answers EINVAL here as well. */
                rc = -UAPI_EINVAL;
            } else if (m->provider == RVVM_MOUNT_MEMFS && m->memfs) {
                bool ro = (flags & UAPI_MS_RDONLY) != 0;
                if (!ro && !strcmp(m->fstype, "sysfs")) {
                    /* Nothing in a sysfs becomes writable by being remounted:
                     * the view is generated, and unlocking the storage would
                     * let a guest add names to a tree that reports the core's
                     * own state. EINVAL, the answer for a remount that cannot
                     * mean what it says. */
                    rc = -UAPI_EINVAL;
                } else {
                    /* A remount is how a guest turns a mount read-only or writable
                     * again - mount -o remount,ro is the ordinary way - and until now
                     * it was answered with a success that changed nothing. It sets the
                     * storage's flag and rewrites the row's options from it, so what
                     * /proc/mounts says and what the storage does stay one thing. A
                     * remount of anything else still changes nothing, and that is
                     * honest: those rows have no writable state to turn off. */
                    rvvm_memfs_set_read_only(m->memfs, ro);
                    tmpfs_options(m->options, sizeof(m->options), m->memfs, ro);
                }
            }
        }
        spin_unlock(&ctx->mountns->lock);
        return rc;
    }

    /* From here on it is a new mount, and one without a filesystem is a mount this
     * core cannot create. */
    if (!fstype) {
        return -UAPI_EFAULT;
    }

    {
        /* The filesystems this core provides, as a table rather than a chain of
         * string compares. mount(2) in Linux knows no filesystem by name either:
         * it asks which one answers and dispatches. A new filesystem joins by
         * being added here, not by being spelled into a branch. */
        static const struct {
            const char*           name;
            rvvm_mount_provider_t provider;
        } fstypes[] = {
            { "proc",     RVVM_MOUNT_CORE   },
            { "devtmpfs", RVVM_MOUNT_CORE   },
            { "devpts",   RVVM_MOUNT_CORE   },
            /* sysfs is a generated view like procfs, carried by the same
             * storage a tmpfs has - but read-only for its whole life, because
             * a guest does not write sysfs, the core generates it. */
            { "sysfs",    RVVM_MOUNT_MEMFS  },
            /* tmpfs is the one filesystem whose bytes the core owns: private,
             * dies with the run, and the only place a size= or a read-only
             * flag can have anything behind it. A host directory would
             * outlive the run and could not be bounded, so a tmpfs gets
             * storage that belongs to the mount. */
            { "tmpfs",    RVVM_MOUNT_MEMFS  },
            { "hostfs",   RVVM_MOUNT_HOSTFS },
        };
        unsigned f;

        provider = RVVM_MOUNT_ROOTFS;
        for (f = 0; f < STATIC_ARRAY_SIZE(fstypes); ++f) {
            if (!strcmp(fstype, fstypes[f].name)) {
                provider = fstypes[f].provider;
                break;
            }
        }
        if (provider == RVVM_MOUNT_ROOTFS) {
            rvvm_info("mount(%s, %s, %s): %s is not a filesystem this core provides",
                      source ? source : "(none)", abs, fstype, fstype);
            return -UAPI_ENOSYS;
        }
        if (provider == RVVM_MOUNT_HOSTFS && !strcmp(fstype, "hostfs")) {
            /* A host directory mounted at a guest path, named by the source - which
             * is what mount(2)'s source argument is: host-side metadata about where
             * the bytes are, not a path the guest resolves. That is host
             * information, and a guest naming it is asking to see part of the host.
             * It is therefore a capability the host grants explicitly, not a
             * default that comes with being root in the guest: a host that wants
             * its own tree visible mounts it with rvvm_user_mount_hostfs(), which
             * bypasses this check. */
            if (!source || !source[0]) {
                return -UAPI_EINVAL;
            }
            if (!ctx->guest_hostfs_allowed) {
                rvvm_info("mount(%s, %s, hostfs): guest hostfs is not granted by "
                          "the host", source, abs);
                return -UAPI_EPERM;
            }
        }
    }

    /* A flag with nothing behind it is worse than a refusal: a guest that mounts
     * /tmp nodev and then writes to it has been told it cannot. Nothing here
     * enforces nodev, nosuid or noexec for any filesystem, so those are refused. */
    if (flags & (UAPI_MS_NOSUID | UAPI_MS_NODEV | UAPI_MS_NOEXEC)) {
        return -UAPI_EINVAL;
    }
    /* MS_RDONLY is the one of them a memory-backed row can honour, because it is
     * served by storage that owns the check. For anything else it stays refused:
     * a proc row served by code that never looks at the flag would be a mount
     * point that says ro while writing still works. */
    if ((flags & UAPI_MS_RDONLY) && provider != RVVM_MOUNT_MEMFS) {
        return -UAPI_EINVAL;
    }
    read_only = (flags & UAPI_MS_RDONLY) != 0;
    if (!strcmp(fstype, "sysfs")) {
        /* A sysfs is generated, not stored: no flag a guest passes makes it
         * writable, so the storage is born read-only whatever mount(8) asked
         * for - and the row reports ro, which is the report of a fact. */
        read_only = true;
    }
    if (provider == RVVM_MOUNT_HOSTFS && !strcmp(fstype, "hostfs")) {
        const char* done;
        /* Resolved against the host's working directory, because it is a host
         * path: this is the setter's job in rvvm_user_set_prefix() for the same
         * reason - a relative directory would resolve against whatever the guest
         * did to the process's cwd next. */
        if (strlen(source) >= sizeof(host_abs)) {
            /* Refused rather than truncated: a row pointing at a prefix of the
             * directory named would serve the wrong files, quietly. */
            return -UAPI_ENAMETOOLONG;
        }
        done = host_path_absolute(host_abs, sizeof(host_abs), source);
        if (!done) {
            return -UAPI_EINVAL;
        }
        host_path = done;
    }
    if (provider == RVVM_MOUNT_MEMFS) {
        bool data_ro = false;
        if (memfs_mount_options(data, &size_limit, &have_size, &data_ro)) {
            /* An unreadable size=, which is the one field that changes the answer:
             * mounting anyway would give the guest a limit it did not ask for, or
             * none where it asked for one. @have_size is not consulted - absent
             * means no limit, which is what zero already says. */
            return -UAPI_EINVAL;
        }
        /* A `ro` in the data counts as much as the flag: mount(8) puts it there for
         * a filesystem it does not know by name, which this one is. */
        read_only = read_only || data_ro;
    }

    /* A tmpfs gets storage of its own, built before the row exists and outside
     * the lock: nothing can see it until the row points at it, and allocating
     * under the namespace lock would serialize every mounter behind an
     * allocator. Every early return below hands it back (freeing NULL is a
     * no-op for the mounts that have none). */
    if (provider == RVVM_MOUNT_MEMFS) {
        memfs = rvvm_memfs_create((flags & UAPI_MS_RDONLY) != 0, size_limit);
        if (!memfs) {
            return -UAPI_ENOMEM;
        }
    }

    {
        /* The row is added by the one function that knows how, so a hostfs mount
         * arriving through mount(2) and one arriving through
         * rvvm_user_mount_hostfs() cannot drift apart. */
        rvvm_mount_spec_t spec;
        rvvm_addr_t       rc;

        spec.fstype    = fstype;
        spec.provider  = provider;
        spec.host_path = host_path;
        spec.memfs     = memfs;
        spec.read_only = read_only;
        rc = mount_row_add(ctx, abs, &spec);
        if (rc == 0) {
            rvvm_info("mount(%s, %s, %s): mounted", source ? source : "(none)", abs, fstype);
        }
        return rc;
    }
}

static rvvm_addr_t rvvm_user_umount(const char* target, int flags)
{
    rvvm_userland_t* ctx = uctx();
    char              abs[UAPI_PATH_MAX];
    unsigned          i;

    if (!target) {
        return -UAPI_EFAULT;
    }
    if (!guest_path_absolutize(abs, sizeof(abs), target)) {
        return -UAPI_ENAMETOOLONG;
    }
    if (abs[0] == '/' && abs[1] == '\0') {
        return -UAPI_EINVAL;
    }
    spin_lock(&ctx->mountns->lock);
    for (i = 0; i < ctx->mountns->count; ++i) {
        rvvm_mount_t* m = &ctx->mountns->mounts[i];
        if (m->path[0] == '/' && m->path[1] == '\0') {
            continue;
        }
        if (!strcmp(m->path, abs)) {
            unsigned j;
            /* Released before the shift, while @m is still the row: a tmpfs that
             * is unmounted gives its bytes back here. */
            mount_row_release(m);
            for (j = i; j + 1 < ctx->mountns->count; ++j) {
                ctx->mountns->mounts[j] = ctx->mountns->mounts[j + 1];
            }
            ctx->mountns->count--;
            memset(&ctx->mountns->mounts[ctx->mountns->count], 0, sizeof(rvvm_mount_t));
            spin_unlock(&ctx->mountns->lock);
            memset(ctx->shadow_dirs, 0, sizeof(ctx->shadow_dirs));
            rvvm_info("umount2(%s): unmounted%s", abs,
                      (flags & UAPI_MNT_DETACH) ? " (detached)" : "");
            return 0;
        }
    }
    spin_unlock(&ctx->mountns->lock);
    /* EINVAL, not EBUSY: a path that is not a mount point is not busy, and
     * nothing here is ever busy, since a mount point is a table row rather than
     * a directory something can be using. MNT_DETACH is accepted and treated as
     * an ordinary unmount - there is nothing to detach from, and it is gone
     * either way. */
    return -UAPI_EINVAL;
}

/* --- statfs, answered by the filesystem the path belongs to ---------------- */

/* The superblock identifiers a guest's df and its fstab tooling read out of
 * statfs(2). Linux's own numbers: a filesystem that claimed another's magic
 * would have the same kind of tools believing the wrong thing about it as a
 * /proc/mounts row would. */
#define RVVM_STATFS_TMPFS_MAGIC    0x01021994u
#define RVVM_STATFS_PROC_MAGIC     0x00009FA0u
#define RVVM_STATFS_DEVTMPFS_MAGIC 0x64626774u
#define RVVM_STATFS_DEVPTS_MAGIC   0x00001CD1u
#define RVVM_STATFS_SYSFS_MAGIC    0x62656572u

/* statfs(2) for a memory filesystem, from the storage itself. The blocks are
 * the size= the mount asked for and the free ones are what is still unspent of
 * it - a df on /tmp is a question about the tmpfs's budget, and the host disk's
 * answer would be a lie with the row's name on it. The node counts are the
 * storage's own bounds (see RVVM_MEMFS_MAX_NODES), which is where its ENOSPC
 * really comes from when the bytes are not the binding one.
 *
 * A tmpfs mounted without a size= is bounded by nothing but memory, so it
 * reports half of the guest's RAM - which is what Linux's own default tmpfs
 * reports, and here it is the same kind of true: the storage dies with a run
 * that lives in that memory. */
static void memfs_fill_statfs(struct statfs* st, rvvm_memfs_t* fs)
{
    rvvm_userland_t* ctx   = uctx();
    uint64_t         limit = rvvm_memfs_size_limit(fs);
    uint64_t         used  = rvvm_memfs_used(fs);
    uint64_t         total = limit ? limit : (ctx ? ctx->machine->mem.size / 2 : 0);
    const uint64_t   bsize = 4096;

    memset(st, 0, sizeof(*st));
    st->f_type   = RVVM_STATFS_TMPFS_MAGIC;
    st->f_bsize  = (long)bsize;
    st->f_blocks = total / bsize;
    st->f_bfree  = (total > used) ? (total - used) / bsize : 0;
    st->f_bavail = st->f_bfree;
    st->f_files  = RVVM_MEMFS_MAX_NODES;
    st->f_ffree  = (RVVM_MEMFS_MAX_NODES > rvvm_memfs_count(fs))
                 ? RVVM_MEMFS_MAX_NODES - rvvm_memfs_count(fs) : 0;
    {
        /* Written as the two words it is rather than through the host struct's
         * own spelling of f_fsid, which names its members differently per libc.
         * The fsid is the filesystem's own device number, so two memory
         * filesystems never identify as the same one. */
        int32_t fsid[2] = { (int32_t)rvvm_memfs_dev(fs), 0 };
        memcpy(&st->f_fsid, fsid, sizeof(fsid));
    }
    st->f_namelen = RVVM_MEMFS_NAME_MAX - 1;
    st->f_frsize  = (long)bsize;
    /* The one flag a storage can enforce is the read-only one, and it is
     * enforced: rvvm_memfs_set_read_only() turns the next write into EROFS. */
    st->f_flags = rvvm_memfs_read_only(fs) ? 0x1 /* ST_RDONLY */ : 0;
}

/* statfs(2) for a row the core synthesizes - /proc, /dev, /dev/pts. Linux
 * answers these with a superblock full of zeros beyond the magic and the block
 * size: there is no storage behind a procfs, and saying so is the honest shape. */
static void core_fill_statfs(struct statfs* st, const char* fstype)
{
    uint32_t magic = 0;

    if (!strcmp(fstype, "proc")) {
        magic = RVVM_STATFS_PROC_MAGIC;
    } else if (!strcmp(fstype, "devtmpfs")) {
        magic = RVVM_STATFS_DEVTMPFS_MAGIC;
    } else if (!strcmp(fstype, "devpts")) {
        magic = RVVM_STATFS_DEVPTS_MAGIC;
    } else if (!strcmp(fstype, "sysfs")) {
        magic = RVVM_STATFS_SYSFS_MAGIC;
    }
    memset(st, 0, sizeof(*st));
    st->f_type    = magic;
    st->f_bsize   = 4096;
    st->f_namelen = 255;
    st->f_frsize  = 4096;
}

/* statfs(2) for a host-backed row. The blocks are a fixed guest budget, not the
 * host volume's: a guest that can read 1000G/97% is reading the host's disk
 * usage, and a `df` is not worth that. The root gets a plausible 1 GiB; a
 * hostfs mount gets a smaller fixed budget. Neither number is a quota - the
 * host still stores the bytes - but they are the guest's view, not the host's
 * own accounting. */
#define RVVM_STATFS_EXT4_MAGIC 0x0000EF53u
#define RVVM_GUEST_ROOT_BYTES  (1024ULL * 1024ULL * 1024ULL)
#define RVVM_GUEST_HOSTFS_BYTES (64ULL * 1024ULL * 1024ULL)

static void synthetic_fill_statfs(struct statfs* st, uint64_t bytes,
                                  uint64_t files)
{
    const uint64_t bsize = 4096;
    uint64_t       blocks = bytes / bsize;
    uint64_t       free_blocks = blocks / 4 * 3;

    memset(st, 0, sizeof(*st));
    st->f_type    = RVVM_STATFS_EXT4_MAGIC;
    st->f_bsize   = (long)bsize;
    st->f_frsize  = (long)bsize;
    st->f_blocks  = (long)blocks;
    st->f_bfree   = (long)free_blocks;
    st->f_bavail  = (long)free_blocks;
    st->f_files   = (long)files;
    st->f_ffree   = (long)(files / 4 * 3);
    st->f_namelen = 255;
}

/* statfs(2)/fstatfs64(2) against the table.
 *
 * statfs is a question about a filesystem, and which filesystem answers is what
 * the table says: the row covering the path replies out of its own state - a
 * memfs from its storage, a core row from fixed superblock facts, a host-backed
 * row from the fixed guest budget above. Nothing falls through to the host
 * statfs: the host volume's capacity/usage is host information, and a guest
 * reading `df` must not learn it. Returns false only when the table has no row
 * at all.
 *
 * The reference is taken under the namespace lock and the storage is asked
 * after it, so an unmount on another thread cannot free what this call is
 * still reading - the same shape memfs_mount_for() keeps. */
static bool rvvm_sys_statfs_abs(const char* abs, struct statfs* st)
{
    rvvm_userland_t*      ctx = uctx();
    rvvm_path_owner_t     owner;
    rvvm_memfs_t*         fs = NULL;
    char                  fstype[sizeof(ctx->mountns->mounts[0].fstype)];
    bool                  answered = false;

    fstype[0] = '\0';
    spin_lock(&ctx->mountns->lock);
    owner = rvvm_path_owner(ctx->mountns, abs);
    if (owner.mount) {
        rvvm_strlcpy(fstype, owner.mount->fstype, sizeof(fstype));
        /* A sysfs row rides on the same storage a tmpfs does, but it is not a
         * budget: nothing is stored there, so its statfs is the generated
         * filesystem's, not the storage's. */
        if (owner.provider == RVVM_MOUNT_MEMFS && owner.mount->memfs &&
            strcmp(fstype, "sysfs")) {
            fs = rvvm_memfs_ref(owner.mount->memfs);
        }
    }
    spin_unlock(&ctx->mountns->lock);

    if (fs) {
        memfs_fill_statfs(st, fs);
        rvvm_memfs_free(fs);
        answered = true;
    } else if (owner.mount && (owner.provider == RVVM_MOUNT_CORE ||
                               !strcmp(fstype, "sysfs"))) {
        core_fill_statfs(st, fstype);
        answered = true;
    } else if (owner.mount && mount_row_is_root(owner.mount)) {
        /* A host-backed root is a HOSTFS row by provider (see
         * mount_root_set_backing), so the path test has to come before the
         * generic hostfs budget. */
        synthetic_fill_statfs(st, RVVM_GUEST_ROOT_BYTES, 65536);
        answered = true;
    } else if (owner.mount && owner.provider == RVVM_MOUNT_HOSTFS) {
        synthetic_fill_statfs(st, RVVM_GUEST_HOSTFS_BYTES, 16384);
        answered = true;
    } else if (!owner.mount) {
        synthetic_fill_statfs(st, RVVM_GUEST_ROOT_BYTES, 65536);
        answered = true;
    }
    return answered;
}

/* Is @path already where the guest's cwd should be? Called with the host's
 * getcwd() output, so this is a HOST path being asked about: one under the prefix
 * is already the guest's root, and one that no row maps is a cwd the guest named
 * as a row's own tree - the host's /sys for the /sys row - which moving into the
 * prefix would take away from it. */
PUBLIC rvvm_memfs_t* rvvm_user_root_memfs(rvvm_machine_t* machine)
{
    rvvm_userland_t* ctx = rvvm_userland_ctx(machine);
    rvvm_memfs_t*    fs  = NULL;

    if (!ctx || !ctx->mountns) {
        return NULL;
    }
    spin_lock(&ctx->mountns->lock);
    {
        unsigned i;
        for (i = 0; i < ctx->mountns->count; ++i) {
            const rvvm_mount_t* m = &ctx->mountns->mounts[i];
            /* Only the root row, and only when it is memory: a host-backed root is
             * the prefix directory, and that is not something a caller writes
             * through a filesystem API. */
            if (mount_row_is_root(m) && m->provider == RVVM_MOUNT_MEMFS && m->memfs) {
                fs = rvvm_memfs_ref(m->memfs);
                break;
            }
        }
    }
    spin_unlock(&ctx->mountns->lock);
    return fs;
}

/* The host-facing half of `mount -t hostfs`: the same row, built before the run
 * rather than by the guest. A host that wants one of its own directories visible
 * mounts it here; a guest that mounts one goes through rvvm_user_mount(). Both end
 * in mount_row_add(), which is what keeps the two spellings from drifting apart. */
PUBLIC int rvvm_user_mount_hostfs(rvvm_machine_t* machine, const char* guest_path,
                                  const char* host_path)
{
    rvvm_userland_t*  ctx = rvvm_userland_ctx(machine);
    rvvm_mount_spec_t spec;
    const char*       resolved;
    char              host_abs[RVVM_MOUNT_HOST_MAX];
    char              abs[UAPI_PATH_MAX];
    rvvm_addr_t       rc;

    if (!ctx || !ctx->mountns) {
        return -UAPI_EINVAL;
    }
    if (!guest_path || !guest_path[0] || !host_path || !host_path[0]) {
        return -UAPI_EINVAL;
    }
    if (!guest_path_absolutize(abs, sizeof(abs), guest_path)) {
        return -UAPI_ENAMETOOLONG;
    }
    if (abs[0] == '/' && abs[1] == '\0') {
        /* The root is where the run's filesystem is, and
         * rvvm_user_set_prefix() is what decides it: a host directory mounted over
         * "/" would be a rootfs the rest of the core has never heard of. mount(2)
         * refuses the same target for the same reason. */
        return -UAPI_EINVAL;
    }
    if (strlen(host_path) >= sizeof(host_abs)) {
        /* Refused rather than truncated: a row pointing at a prefix of the
         * directory the host named would serve the wrong files, quietly. */
        return -UAPI_ENAMETOOLONG;
    }
    resolved = host_path_absolute(host_abs, sizeof(host_abs), host_path);
    if (!resolved) {
        return -UAPI_EINVAL;
    }
    spec.fstype    = "hostfs";
    spec.provider  = RVVM_MOUNT_HOSTFS;
    spec.host_path = resolved;
    spec.memfs     = NULL;
    spec.read_only = false;
    rc = mount_row_add(ctx, abs, &spec);
    if (rc == 0) {
        rvvm_info("mount_hostfs(%s -> %s): mounted", resolved, abs);
    }
    return (int)rc;
}

static bool path_wrapped(const char* path)
{
    rvvm_userland_t* ctx = uctx();
    const char*      dir       = NULL;
    const char*      rest      = path;
    bool             with_root = false;
    bool             wrapped;

    if (!ctx->prefix_path) {
        return true;
    }
    if (rvvm_strfind(path, ctx->prefix_path) == path) {
        return true;
    }
    spin_lock(&ctx->mountns->lock);
    path_host_mapping(ctx, path, &dir, &rest, &with_root);
    spin_unlock(&ctx->mountns->lock);
    wrapped = (dir == NULL);
    return wrapped;
}

/* ============================================================
 * Guest rootfs shadow
 *
 * A host that runs the guest on an Alpine archive materializes the regular
 * files into `prefix_path` and hands the archive's *shape* over with
 * rvvm_user_set_shadow(). Everything the host directory cannot express is
 * answered from the index here, so the guest sees one coherent namespace:
 *
 *   - a path that is an archive symlink resolves to its target in the *guest*
 *     namespace, before the prefix is concatenated: /bin/sh -> /bin/busybox has
 *     to land in the guest's own /bin, never on the host's root;
 *   - lstat()/readlink() report the link itself, with the archive's mode, size
 *     and mtime and a synthetic inode that stays the same across lookups;
 *   - getdents64() of a real host directory also lists the archive's links,
 *     which a host directory cannot have;
 *   - unlinking an archive-only entry records it as hidden - there was never a
 *     host file to remove.
 *
 * Regular files and directories stay *host* answers: they were materialized, so
 * the host is authoritative for their mode, size and mtime, and a guest that
 * deletes one deletes the run's own copy.
 * ============================================================ */

/* How many symlinks one lookup follows before giving up (ELOOP). */
#define RVVM_SHADOW_MAX_FOLLOW 8

/* The st_dev every shadow entry reports. Synthetic on purpose: the archive is
 * one device in the guest's view, while the host's own device numbers differ
 * between Linux, Windows and Android. */
#define RVVM_SHADOW_DEV 0x52565348u

/* MinGW's sys/stat.h leaves S_IFLNK out (S_IFDIR/S_IFREG it does define). The
 * guest sees Linux bit values either way, since the stat is converted by
 * uapi_stat_convert() - this is only the internal mode word. */
#ifndef S_IFLNK
#define S_IFLNK 0120000
#endif

/* Resolve @target of a symlink at @link_path in the guest namespace: an
 * absolute target replaces the path, a relative one is resolved against the
 * link's own directory. */
static bool shadow_link_target(char* out, size_t size, const char* link_path, const char* target)
{
    char joined[UAPI_PATH_MAX];
    size_t len = rvvm_strlen(link_path);
    size_t dir_len = 0;
    size_t target_len = rvvm_strlen(target);

    if (target[0] == '/') {
        return vp_shadow_normalize(out, size, target);
    }
    if (len >= sizeof(joined) || target_len >= sizeof(joined)) {
        return false;
    }
    memcpy(joined, link_path, len + 1);
    /* Drop the last component: "/bin/sh" -> "/bin", "/sh" -> "" */
    for (size_t i = len; i > 0; --i) {
        if (joined[i - 1] == '/') {
            dir_len = i - 1;
            break;
        }
    }
    joined[dir_len] = 0;
    if (dir_len + 1 + target_len + 1 > sizeof(joined)) {
        return false;
    }
    joined[dir_len] = '/';
    memcpy(joined + dir_len + 1, target, target_len + 1);
    return vp_shadow_normalize(out, size, joined);
}

/* Follow the archive's symlinks along @abs (an absolute guest path, already
 * normalized) until it names something else. Returns true and fills @out when
 * the path was rewritten, false when the index has nothing to say about it -
 * which is the common case, and the signal to leave the path alone. */
static bool shadow_follow_path(char* out, size_t size, const char* abs)
{
    vp_shadow_view_t* view = &uctx()->shadow_view;
    char current[UAPI_PATH_MAX];
    size_t len = rvvm_strlen(abs);
    bool touched = false;

    if (!view->shadow || len >= sizeof(current)) {
        return false;
    }
    memcpy(current, abs, len + 1);

for (int hop = 0; hop < RVVM_SHADOW_MAX_FOLLOW; ++hop) {
        const vp_shadow_entry_t* entry = vp_shadow_view_lookup(view, current);
        if (!entry || entry->kind != VP_SHADOW_LINK || !entry->target || !*entry->target) {
            break;
        }
        /* shadow_link_target() keeps @current in the GUEST's namespace, and so
         * does the next hop's lookup - the view prepends the root, not this
         * string. That is why an absolute target needs no help here: a link
         * recorded as "/bin/busybox" becomes the view's "<root>/bin/busybox",
         * which is exactly what "an absolute symlink, read from inside the root"
         * means. Prepending the root to @current as well would apply it twice
         * and send the guest to <root>/<root>/bin/busybox.
         *
         * @out is likewise in the guest's namespace, because it goes on to
         * map_abs_path_ex(), which prepends the root for the host half. Each of
         * the two halves wants the guest's spelling - which is the whole reason
         * the root lives in the view rather than in the path strings. */
        if (!shadow_link_target(current, sizeof(current), current, entry->target)) {
            break; // too long to resolve: let the host syscall report it
        }
        touched = true;
    }

    len = rvvm_strlen(current);
    if (!touched || len + 1 > size) {
        return false;
    }
    memcpy(out, current, len + 1);
    return true;
}

/* Resolve @abs *without* dereferencing a final symlink: the directory part goes
 * through the shadow, the last component is left as it stands. That is what
 * unlink()/rmdir()/lstat()/rename() need - Linux does not follow the last
 * component for them, and following it here would delete or rename the *target*
 * of a symlink instead of the link. */
static bool shadow_resolve_parent(char* out, size_t size, const char* abs)
{
    char dir[UAPI_PATH_MAX];
    const char* slash = NULL;
    const char* name;
    size_t len = rvvm_strlen(abs);
    size_t dir_len = 0;
    size_t name_len;

    for (size_t i = 0; i < len; ++i) {
        if (abs[i] == '/') {
            slash = abs + i;
        }
    }
    if (!slash || !slash[1]) {
        return false; // "/" or "/name": the parent is the root, which holds no link
    }
    name = slash + 1;
    dir_len = (size_t)(slash - abs);
    if (!dir_len || dir_len + 1 > sizeof(dir)) {
        return false;
    }
    memcpy(dir, abs, dir_len);
    dir[dir_len] = 0;
    if (!shadow_follow_path(dir, sizeof(dir), dir)) {
        return false;
    }
    dir_len = rvvm_strlen(dir);
    name_len = rvvm_strlen(name);
    if (dir_len + 1 + name_len + 1 > size) {
        return false;
    }
    memcpy(out, dir, dir_len);
    out[dir_len] = '/';
    memcpy(out + dir_len + 1, name, name_len + 1);
    return true;
}

/* What an archive entry looks like to stat(): its own mode, size and mtime, the
 * synthetic device and inode, and the guest's fake credentials. */
static void shadow_fill_stat(struct stat* st, const vp_shadow_entry_t* entry)
{
    rvvm_userland_t* ctx = uctx();
    mode_t type = S_IFREG;
    if (entry->kind == VP_SHADOW_DIR) {
        type = S_IFDIR;
    } else if (entry->kind == VP_SHADOW_LINK) {
        type = S_IFLNK;
    }
    memset(st, 0, sizeof(*st));
    st->st_mode  = type | (mode_t)(entry->mode & 07777);
    st->st_nlink = (entry->kind == VP_SHADOW_DIR) ? 2 : 1;
    st->st_size  = (off_t)entry->size;
    st->st_atime = st->st_mtime = st->st_ctime = (time_t)entry->mtime;
    st->st_uid   = (unsigned)ctx->fake_uid;
    st->st_gid   = (unsigned)ctx->fake_gid;
    st->st_ino   = (ino_t)entry->ino;
    st->st_dev   = (dev_t)RVVM_SHADOW_DEV;
}

/* The same archive mode, laid over a stat the host answered for a *real* file.
 *
 * A packed entry carries its own permission bits (vp_rootfs.c reads them out of
 * the tar header and keeps them in the shadow entry), but Windows has nowhere
 * to put them, so the host's own answer for the extracted file is a flat
 * 0666/0777 plus whatever the content synthesis guessed. This is the
 * authoritative layer: the archive's mode wins over the guess, and a chmod the
 * guest made (stat_apply_mode_override()) wins over both. Only the mode word is
 * taken - size and timestamps stay the host's, which is the truth for a file a
 * package overwrote since the archive was unpacked. */
static bool stat_apply_shadow_mode(const char* abs, struct stat* st)
{
    const vp_shadow_entry_t* entry;

    if (!uctx()->shadow || !abs) {
        return false;
    }
    entry = vp_shadow_view_lookup(&uctx()->shadow_view, abs);
    if (!entry || entry->hidden) {
        return false;
    }
    if (entry->kind != VP_SHADOW_FILE && entry->kind != VP_SHADOW_DIR) {
        /* A link is described by lstat(), which has its own branch */
        return false;
    }
    st->st_mode = (st->st_mode & S_IFMT) | (mode_t)(entry->mode & 07777);
    return true;
}

/* Hide @index and, when it is an archive directory, everything under it: the host
 * rmdir removed a real (empty) directory, and the index must stop reporting the
 * names it held.
 *
 * Takes an index rather than a path, which is what makes the recursion below
 * honest: a child's index is a child of its parent's index, so the walk never
 * builds a path string and never has to know which namespace a path would be in.
 * That matters because the caller got here from a guest path, root= may have
 * translated it, and the two spellings differ - a walk that rebuilt paths from
 * vp_shadow_entry()->path and fed them back through a root= view would apply the
 * root twice. */
static void shadow_hide_tree(uint32_t index)
{
    vp_shadow_t* shadow = uctx()->shadow;

    if (!shadow || index == VP_SHADOW_NONE || !vp_shadow_hide_index(shadow, index)) {
        return;
    }
    for (uint32_t child = vp_shadow_first_child(shadow, index); child != VP_SHADOW_NONE;
         child = vp_shadow_entry(shadow, child)->next) {
        /* Recursing through the public API keeps this a tree walk of the index
         * rather than of a path string. */
        shadow_hide_tree(child);
    }
}

/* Map an already-absolute guest path into the host namespace: the directory the
 * covering row names, in front of the path - the prefix for the run's own root, a
 * row's own host_path for a host directory mounted at a guest path, and nothing at
 * all for a path the core answers itself.
 *
 * A relative path is returned untouched. This is the entry point for paths that
 * do NOT come from a syscall argument - the guest ELF named on the command
 * line, a symlink target - so the guest cwd has nothing to do with them. Guest
 * syscalls must go through wrap_guest_path().
 *
 * @follow_final is the difference between open("/bin/sh") and rm("/bin/sh"):
 * the first resolves the archive's symlink in the guest namespace before the
 * prefix is concatenated (otherwise "/bin/sh -> /bin/busybox" would name the
 * host's /bin), the second must NOT - dereferencing there would delete the
 * target instead of the link. */
typedef enum {
    RVVM_PROC_NONE = 0,
    RVVM_PROC_ROOT_DIR,    // /proc
    RVVM_PROC_ROOT_FILE,   // /proc/uptime, /proc/stat, ...
    RVVM_PROC_SELF_LINK,   // /proc/self (open follows it to /proc/<pid>)
    RVVM_PROC_THREAD_SELF_LINK, // /proc/thread-self: the *thread* asking, not the
                           // process - a link to <tgid>/task/<tid>
    RVVM_PROC_PID_DIR,     // /proc/<pid>
    RVVM_PROC_PID_FILE,    // /proc/<pid>/stat, status, ... (@tid set under /task)
    RVVM_PROC_PID_LINK,    // /proc/<pid>/cwd, exe, root
    RVVM_PROC_PID_FD_DIR,  // /proc/<pid>/fd
    RVVM_PROC_PID_FD_LINK, // /proc/<pid>/fd/<n>
    RVVM_PROC_PID_TASK_DIR,// /proc/<pid>/task
    RVVM_PROC_PID_TASK,    // /proc/<pid>/task/<tid>
} rvvm_proc_kind_t;

typedef struct {
    rvvm_proc_kind_t kind;
    uint32_t         pid;
    uint32_t         fd;      // RVVM_PROC_PID_FD_LINK: which descriptor
    // The thread a /proc/<pid>/task/<tid>/... path names, or 0 for a process-
    // level path. Only /stat answers differently for the two; everything else
    // the task tree serves belongs to the process (see userland_proc_parse).
    uint32_t         tid;
    char             leaf[RVVM_PROC_NAME_MAX];
} rvvm_proc_path_t;

static const char* userland_proc_fd_path_target(char* buffer, size_t size, const char* path);
static bool guest_path_absolutize(char* out, size_t size, const char* path);
/* For mount(2)/umount2(2), which sit above the definition: a mount point is a
 * guest path and has to be made absolute and normalized before it can be looked
 * up in the table, exactly as chdir()'s own check does it. The alternative -
 * moving those two below here - would put the namespace they edit on the far
 * side of the path code from the namespace they belong to. */
static const char* userland_proc_fd_link_target(uint32_t pid, uint32_t fd,
                                                char* buf, size_t size);
static bool userland_proc_parse(const char* abs, uint32_t self_pid, rvvm_proc_path_t* out);

/* /dev/fd, /dev/stdin, /dev/stdout and /dev/stderr are the same magic link as
 * /proc/self/fd: Linux makes /dev/fd a symlink to that directory and the three
 * std names a symlink to the descriptor at 0/1/2. This rewrites such a path into
 * the /proc spelling, so the one layer that already answers a descriptor link
 * answers this one too - a second implementation would be a second answer to
 * "what does this descriptor point at", which is the kind of drift the
 * /proc/mounts work exists to stop.
 *
 * The three answers are not the same, and a caller has to tell them apart:
 *
 *   DEV_FD_LINK     "/dev/fd" or "/dev/std*" - the link *name* itself. @out is
 *                   what readlink(2) reports ("/proc/self/fd", ".../0"), and an
 *                   lstat of it is a symlink.
 *   DEV_FD_THROUGH  "/dev/fd/N...": a path that goes *through* the directory the
 *                   link points at, so it equals "/proc/self/fd/N..." and every
 *                   question about it - readlink, stat, open - is the question
 *                   about descriptor N. @out is that /proc spelling.
 *   DEV_FD_NONE     not one of these; @out is untouched.
 *
 * Only the exact /dev names are matched: /dev/fdfoo is a name this core never
 * gave, and the guest's own /dev/fdX is left to whatever answers /dev. */
typedef enum {
    DEV_FD_NONE = 0,
    DEV_FD_LINK,
    DEV_FD_THROUGH,
} dev_fd_alias_t;

static dev_fd_alias_t dev_fd_alias(char* out, size_t size, const char* path)
{
    static const struct { const char* name; const char* fd; } std[3] = {
        { "/dev/stdin",  "0" },
        { "/dev/stdout", "1" },
        { "/dev/stderr", "2" },
    };
    size_t i;

    if (!path) {
        return DEV_FD_NONE;
    }
    for (i = 0; i < STATIC_ARRAY_SIZE(std); ++i) {
        if (!strcmp(path, std[i].name)) {
            snprintf(out, size, "/proc/self/fd/%s", std[i].fd);
            return DEV_FD_LINK;
        }
    }
    if (!strcmp(path, "/dev/fd")) {
        rvvm_strlcpy(out, "/proc/self/fd", size);
        return DEV_FD_LINK;
    }
    /* Everything under it goes through: /dev/fd/N == /proc/self/fd/N. The tail is
     * passed on verbatim - the /proc parser is the one that decides whether it is
     * a descriptor number, and it already refuses a name that is not. */
    if (!strncmp(path, "/dev/fd/", 8) && path[8]) {
        int n = snprintf(out, size, "/proc/self/fd/%s", path + 8);
        if (n < 0 || (size_t)n >= size) {
            return DEV_FD_NONE;
        }
        return DEV_FD_THROUGH;
    }
    return DEV_FD_NONE;
}

/* What open("/dev/fd/...") means. Returns the descriptor number for the cases
 * that are dup(2) under another name, DEV_FD_OPEN_DIR for the bare /dev/fd (the
 * link to the directory itself, which opens as the /proc fd listing rather than
 * as a descriptor), and DEV_FD_OPEN_NONE when @abs is not a /dev/fd name.
 *
 * A non-numeric or absurd tail is NONE rather than a number: the /proc parser
 * refuses the same names, and the two must decline identically or the same path
 * would be one thing through readlink and another through open. */
#define DEV_FD_OPEN_DIR  (-1)
#define DEV_FD_OPEN_NONE (-2)
static int dev_fd_open_fd(const char* abs)
{
    uint64_t    n = 0;
    const char* p;

    if (!abs) {
        return DEV_FD_OPEN_NONE;
    }
    if (!strcmp(abs, "/dev/fd"))     return DEV_FD_OPEN_DIR;
    if (!strcmp(abs, "/dev/stdin"))  return 0;
    if (!strcmp(abs, "/dev/stdout")) return 1;
    if (!strcmp(abs, "/dev/stderr")) return 2;
    if (strncmp(abs, "/dev/fd/", 8) || !abs[8]) {
        return DEV_FD_OPEN_NONE;
    }
    for (p = abs + 8; *p; ++p) {
        if (*p < '0' || *p > '9') {
            return DEV_FD_OPEN_NONE;
        }
        n = n * 10 + (uint64_t)(*p - '0');
        if (n > 0xFFFFFFFFull) {
            return DEV_FD_OPEN_NONE;
        }
    }
    return (int)n;
}

static const char* map_abs_path_ex(char* buffer, const char* path, bool follow_final)
{
    rvvm_userland_t* ctx = uctx();
    const char*      dir  = NULL;
    const char*      rest = path;
    bool             with_guest_root = false;

    if (!path || path[0] != '/') {
        return path;
    }
    /* Which host directory this path hangs under is the table's answer, and NULL
     * means there is none - a core subtree or a memory filesystem, which the
     * syscall layer answers itself. Taken and released rather than held across the
     * rewrites below, because those walk the shadow and a lock held there would be
     * held across a lookup that has nothing to do with the mount table. */
    spin_lock(&ctx->mountns->lock);
    path_host_mapping(ctx, path, &dir, &rest, &with_guest_root);
    spin_unlock(&ctx->mountns->lock);
    if (!dir) {
        return path;
    }
    {
        char followed[UAPI_PATH_MAX];
        size_t dir_len;
        /* The two rewrites below are guest-namespace questions about the rootfs:
         * a descriptor link, and a name the archive says is a link. Both mean "the
         * same file under another name inside the root", so they belong where the
         * directory IS the root. A host directory mounted at /mnt/c is not part of
         * that index, and a name under it means whatever the host's directory says
         * it means. */
        if (with_guest_root) {
            /* A /proc/<pid>/fd/<n> path names a descriptor, not a place. Acting
             * through one has to act on what it points at, because the directory
             * below would otherwise produce <prefix>/proc/self/fd/7 - a directory
             * that is not there - and the operation fails with ENOENT against a
             * path the caller never wrote.
             *
             * /dev/fd/... is the same link under another name (see dev_fd_alias),
             * so it is asked in the /proc spelling and reaches this one place. */
            char        alias[UAPI_PATH_MAX];
            const char* fd_name =
                dev_fd_alias(alias, sizeof(alias), path) != DEV_FD_NONE ? alias : path;
            const char* fd_target =
                userland_proc_fd_path_target(followed, sizeof(followed), fd_name);
            if (fd_target) {
                path = fd_target;
                rest = path;
            } else if (follow_final ? shadow_follow_path(followed, sizeof(followed), path)
                                    : shadow_resolve_parent(followed, sizeof(followed), path)) {
                path = followed;
                rest = path;
            }
        }
        dir_len = rvvm_strlcpy(buffer, dir, UAPI_PATH_MAX);
        /* root= composes with the prefix rather than replacing it: this is
         * "<prefix><guest_root><path>", which is chroot(2)'s arithmetic. The
         * prefix keeps meaning one thing - where the rootfs is on the host - and
         * root= says which part of it this run calls "/", so root=/data/app/foo
         * means the same thing on a phone and on a PC.
         *
         * The same root the shadow view applies to its half, and reached through
         * ctx->guest_root_path rather than through the view: this buffer is a HOST
         * path and the view's value is an index-namespace guest path, which happen
         * to be the same string today and must not be assumed to be - a view could
         * be given a root the host half has never heard of, and the other way
         * round.
         *
         * Only where the table said the directory is the run's own root, which is
         * the only place root= is defined: a host tree mounted at /mnt/c is not a
         * rootfs and has no part that the guest calls "/". */
        if (with_guest_root && ctx->guest_root_path) {
            size_t root_len = rvvm_strlcpy(buffer + dir_len, ctx->guest_root_path,
                                           UAPI_PATH_MAX - dir_len);
            dir_len += root_len;
        }
        /* The directory itself, in either shape: the guest's "/" under the prefix,
         * or the mount point of a host directory mounted at its own name. Appending
         * anything would leave a trailing separator, which the host's stat()/open()
         * may refuse (MinGW is strict about this, and "cd .." lands exactly here).
         * "" is that case for a mount, "/" for the prefix. */
        if (rest[0] == '\0' || (rest[0] == '/' && rest[1] == '\0')) {
            return buffer;
        }
        rvvm_strlcpy(buffer + dir_len, rest, UAPI_PATH_MAX - dir_len);
        return buffer;
    }
}

/* The common case: everything that names a file to act *on* follows links. */
static const char* map_abs_path(char* buffer, const char* path)
{
    return map_abs_path_ex(buffer, path, true);
}

// Deepest path guest_path_absolutize() will normalize. A deeper one is refused
// (ENAMETOOLONG) instead of being silently truncated.
#define GUEST_PATH_MAX_SEGS 64

/* Resolve a path against the guest's virtual cwd and normalize it into an
 * absolute guest path. "." drops out and ".." pops a component, so the result
 * can never walk above "/". Returns false when it would not fit in @size. */
/* Join @base and @path and fold the result: duplicate slashes collapse, "." and
 * ".." go, and the answer is always absolute. An absolute @path ignores @base.
 * A NULL @base means the virtual cwd, which is what every caller that is not
 * resolving against a descriptor wants. */
static bool guest_path_resolve_from(char* out, size_t size, const char* base, const char* path)
{
    char full[UAPI_PATH_MAX];
    const char* segs[GUEST_PATH_MAX_SEGS];
    size_t lens[GUEST_PATH_MAX_SEGS];
    size_t nsegs = 0;
    size_t o = 0;
    const char* p;

    if (path[0] == '/') {
        rvvm_strlcpy(full, path, sizeof(full));
    } else {
        // The base is absolute by the time it is used, so a plain join is enough
        const char* b = base ? base : uctx()->cwd;
        size_t n = rvvm_strlen(b);
        if (n + 1 >= sizeof(full)) {
            return false;
        }
        memcpy(full, b, n);
        full[n] = '/';
        rvvm_strlcpy(full + n + 1, path, sizeof(full) - n - 1);
    }

    p = full;
    while (*p) {
        const char* seg;
        size_t len;

        while (*p == '/') {
            p++;
        }
        if (!*p) {
            break;
        }

        seg = p;
        while (*p && *p != '/') {
            p++;
        }
        len = (size_t)(p - seg);

        if (len == 1 && seg[0] == '.') {
            continue;
        }
        if (len == 2 && seg[0] == '.' && seg[1] == '.') {
            if (nsegs) {
                nsegs--;
            }
            continue;
        }
        if (nsegs == GUEST_PATH_MAX_SEGS) {
            return false;
        }
        segs[nsegs] = seg;
        lens[nsegs] = len;
        nsegs++;
    }

    if (size < 2) {
        return false;
    }
    out[o++] = '/';
    for (size_t i = 0; i < nsegs; i++) {
        if (i) {
            if (o + 1 >= size) {
                return false;
            }
            out[o++] = '/';
        }
        for (size_t j = 0; j < lens[i]; j++) {
            if (o + 1 >= size) {
                return false;
            }
            out[o++] = segs[i][j];
        }
    }
    out[o] = 0;
    return true;
}

static bool guest_path_absolutize(char* out, size_t size, const char* path)
{
    return guest_path_resolve_from(out, size, NULL, path);
}

/* The file a "/proc/<pid>/fd/<n>" path names, or NULL when @path is not one.
 * Declared this far up because the path mapper needs it, and the reason is not
 * cosmetic: a caller that acts *through* such a path has to be given what the
 * descriptor points at, not a prefixed path to a directory that does not exist.
 * rename("/proc/self/fd/7", dirfd, "name", 0) is how a process renames a file it
 * holds open but cannot name - the kernel resolves the magic link - and apk
 * fetches an index exactly that way. */
static const char* userland_proc_fd_path_target(char* buffer, size_t size, const char* path)
{
    rvvm_proc_path_t pp;

    if (!path) {
        return NULL;
    }
    /* The same parse the readlink side uses, so "self", "thread-self" and a
     * numeric pid all mean here what they mean there - and so that the pid
     * handed to the registry is the one it is keyed by. That is the *host
     * thread's* pid, not the context's: a process with threads has more than
     * one, and /proc/self is per thread. */
    if (!userland_proc_parse(path, userland_current_pid(), &pp) ||
        pp.kind != RVVM_PROC_PID_FD_LINK) {
        return NULL;
    }
    /* A link this layer cannot name has no honest target, and inventing one here
     * would turn a "cannot describe" into a wrong place. */
    return userland_proc_fd_link_target(pp.pid, pp.fd, buffer, size);
}

/* The syscall number of the ecall currently being dispatched on this thread
 * (set by the trap handler before the switch over a7). The path trace below
 * names it, so a "Syscall N failed" warning can be matched with the exact
 * path access that produced it. -1 outside syscall dispatch (image loading,
 * early boot). */
static THREAD_LOCAL rvvm_addr_t tls_cur_syscall = (rvvm_addr_t)-1;


/* The entry point every guest path syscall argument goes through.
 *
 * A relative path resolves against the guest's cwd when dirfd is AT_FDCWD. With
 * a real dirfd it is passed on untouched and the host resolves it: that dirfd
 * is a host fd which already refers to the right directory, and resolving it
 * against the guest cwd instead would be exactly wrong.
 *
 * A path that will not normalize (absurdly deep) is passed on as-is, so the
 * host syscall reports the failure itself. */
static const char* wrap_guest_path_ex(char* buffer, int dirfd, const char* path, bool follow_final)
{
    if (!path) {
        return NULL;
    }
    if (path[0] == '/' || dirfd == UAPI_AT_FDCWD) {
        char abs[UAPI_PATH_MAX];
        if (guest_path_absolutize(abs, sizeof(abs), path)) {
            const char* mapped = map_abs_path_ex(buffer, abs, follow_final);
                RVVM_TRC(RVVM_TRC_PATH, "path: syscall %ld dirfd=%d follow=%d \"%s\" -> \"%s\"",
                          (long)tls_cur_syscall, dirfd, follow_final, path, mapped ? mapped : "(null)");
            return mapped;
        }
    }
        RVVM_TRC(RVVM_TRC_PATH, "path: syscall %ld dirfd=%d follow=%d \"%s\" (passthrough)",
                  (long)tls_cur_syscall, dirfd, follow_final, path);
    return path;
}

/* Everything that acts *on* the named file follows links (open, stat, chdir,
 * exec, truncate, ...). The few syscalls that must not - unlink, rmdir,
 * readlink, lstat, rename, mkdir - go through wrap_guest_path_ex() directly. */
static const char* wrap_guest_path(char* buffer, int dirfd, const char* path)
{
    return wrap_guest_path_ex(buffer, dirfd, path, true);
}

/* The asset name of a guest-absolute path under VP_ASSET_MOUNT, or NULL when the
 * path is not in the host's asset tree. Component-aware like path_has_prefix():
 * "/assetsfoo" is not under "/assets". The mount root itself yields "" - a
 * directory, which openat() cannot serve until directory fds exist. */
static const char* asset_mount_name(const char* abs_path)
{
    if (!path_has_prefix(abs_path, VP_ASSET_MOUNT)) {
        return NULL;
    }
    return abs_path[sizeof(VP_ASSET_MOUNT) - 1] == '/' ? abs_path + sizeof(VP_ASSET_MOUNT) : "";
}

/* Remember a descriptor the mount handed out, so userland_destroy() can reap it
 * if the guest never closes it. False when the table is full - an untracked fd is
 * exactly the leak the sweep exists to prevent, so the caller refuses it. */
static bool asset_fd_track(int fd)
{
    rvvm_userland_t* ctx = uctx();
    for (size_t i = 0; i < RVVM_ASSET_FD_MAX; i++) {
        if (ctx->asset_fds[i] == 0) {
            ctx->asset_fds[i] = fd;
            return true;
        }
    }
    return false;
}

/* The guest closed @fd itself, so the sweep must not touch that number again - it
 * may already have been handed to something else. */
static void asset_fd_forget(int fd)
{
    rvvm_userland_t* ctx = uctx();
    for (size_t i = 0; i < RVVM_ASSET_FD_MAX; i++) {
        if (ctx->asset_fds[i] == fd) {
            ctx->asset_fds[i] = 0;
            return;
        }
    }
}

/* Pop @fd from the table and say whether the mount had handed it out. Only an
 * asset fd closes by its bare number: it is a host descriptor the slot table
 * never saw. Every other untracked number is one the guest already closed -
 * answering EBADF for it is what keeps a close(2) of a dead number from
 * landing on the descriptor that number has since become. */
static bool asset_fd_take(int fd)
{
    rvvm_userland_t* ctx = uctx();
    for (size_t i = 0; i < RVVM_ASSET_FD_MAX; i++) {
        if (ctx->asset_fds[i] == fd) {
            ctx->asset_fds[i] = 0;
            return true;
        }
    }
    return false;
}

/* openat() inside the asset mount.
 *
 * The tree is packaged with the app, so it is read-only: a mutating access mode
 * or flag is refused here rather than by the host, which then never has to
 * consider writes at all. What is left is the one question the host answers - a
 * readable fd for this name - and everything about that fd (seekable or not,
 * buffered or piped) stays its business.
 *
 * Note the path reached here is already absolutized and normalized, so ".." can
 * not climb out of the mount: "/assets/../etc/passwd" normalizes to "/etc/passwd"
 * and never matches. */
static rvvm_addr_t rvvm_sys_asset_open(const char* name, int flags)
{
    rvvm_userland_t* ctx = uctx();
    int fd;

    /* O_ACCMODE != O_RDONLY, or a flag that would create / truncate / append.
     * Guest-space numbers, and checked as such: `flags` is still the guest's
     * word here, the host numbering only comes into play in uapi_open_flags(). */
    if ((flags & 3) != 0 || (flags & (0x40 | 0x80 | 0x200 | 0x400))) {
        return -UAPI_EROFS;
    }
    if (!*name) {
        /* The mount root is the directory the opendir() path serves, not a file;
         * openat() on it is routed there before it gets here. */
        return -UAPI_EISDIR;
    }
    if (!ctx->asset_ops || !ctx->asset_ops->open_fd) {
        return -UAPI_ENOENT;
    }
    /* A host fd, or the host's own negative errno passed straight through. */
    fd = ctx->asset_ops->open_fd(ctx->asset_user, name);
    if (fd >= 0 && !asset_fd_track(fd)) {
        /* Untracked means unreapable, which is the leak the table exists to
         * prevent - so refuse one instead of handing it out. Closing it here is
         * also what tells a streaming host that its back end is no longer
         * wanted. */
        close(fd);
        return -UAPI_EMFILE;
    }
    return fd;
}

/* What a directory inside the mount looks like to stat(): read-only, same owner
 * as everything else there, no size. Defined up here because stat() needs it
 * before the enumeration helpers below exist. */
static void asset_dir_fill_stat(struct stat* st)
{
    rvvm_userland_t* ctx = uctx();
    memset(st, 0, sizeof(*st));
    st->st_mode  = S_IFDIR | 0555;
    st->st_nlink = 2;
    st->st_uid   = (unsigned)ctx->fake_uid;
    st->st_gid   = (unsigned)ctx->fake_gid;
}

/* stat() inside the asset mount: a read-only regular file, with the size the
 * host's size op reports - or a read-only directory, which is what the mount
 * root and any subdirectory of the tree are. Nothing is opened to measure a
 * file: the tree is not a directory that can be stat()ed, and opening the asset
 * just to learn its size would copy the whole thing. */
static int rvvm_sys_asset_stat(const char* name, struct stat* st)
{
    rvvm_userland_t* ctx = uctx();
    int64_t len;

    if (!ctx->asset_ops || !ctx->asset_ops->size) {
        return -UAPI_ENOENT;
    }
    len = ctx->asset_ops->size(ctx->asset_user, name);
    if (len < 0) {
        /* Not a file. It may be a directory - the mount root, or a subdirectory -
         * which the host can tell by being able to open it for enumeration. */
        if (ctx->asset_ops->open_dir && ctx->asset_ops->dir_close) {
            void* dir = ctx->asset_ops->open_dir(ctx->asset_user, name);
            if (dir) {
                ctx->asset_ops->dir_close(ctx->asset_user, dir);
                asset_dir_fill_stat(st);
                return 0;
            }
        }
        return (int)len;
    }

    memset(st, 0, sizeof(*st));
    st->st_mode  = S_IFREG | 0444;  /* packaged with the app: read-only */
    st->st_nlink = 1;
    st->st_size  = (off_t)len;
    st->st_uid   = (unsigned)ctx->fake_uid;
    st->st_gid   = (unsigned)ctx->fake_gid;
    return 0;
}

/* access() inside the asset mount. Only existence and read permission can be
 * granted: the tree is read-only, so a write request is refused here instead of
 * being left to the host. There are no symlinks and no per-process credentials
 * in it, so the at-flags make no difference. */
static rvvm_addr_t rvvm_sys_asset_access(const char* name, int mode)
{
    struct stat st;

    int ret = rvvm_sys_asset_stat(name, &st);
    if (ret) {
        return ret;
    }
    if (mode & 2) {         /* W_OK */
        return -UAPI_EACCESS;
    }
    return 0;               /* F_OK / R_OK / X_OK and friends */
}

/* faccessat()/faccessat2() with the asset mount handled. */
static rvvm_addr_t rvvm_sys_faccessat(int dirfd, const char* path, int mode, int flags)
{
    char pbuf[UAPI_PATH_MAX];
    char abs[UAPI_PATH_MAX];

    if (path && (path[0] == '/' || dirfd == UAPI_AT_FDCWD) &&
        guest_path_absolutize(abs, sizeof(abs), path)) {
        const char* asset = asset_mount_name(abs);
        if (asset) {
            return rvvm_sys_asset_access(asset, mode);
        }
        /* A procfs path exists, and is read-only: a write probe is refused the
         * way the mount refuses one. */
        struct stat pst;
        if (userland_proc_path_stat(abs, userland_current_pid(), true, &pst)) {
            return (mode & 2) ? -UAPI_EACCESS : 0;
        }
    }
    return errno_ret(faccessat(dirfd, wrap_guest_path(pbuf, dirfd, path), mode, flags));
}

/* The synthetic directory fd -> handle mapping, or NULL when @fd is a host fd. */
static rvvm_asset_dir_t* asset_dir_lookup(int fd)
{
    rvvm_userland_t* ctx = uctx();
    for (size_t i = 0; i < RVVM_ASSET_DIR_MAX; i++) {
        if (fd != 0 && ctx->asset_dirs[i].fd == fd) {
            return &ctx->asset_dirs[i];
        }
    }
    return NULL;
}

/* openat() of a directory inside the mount: a synthetic fd for the enumeration
 * path below. Only reached for O_DIRECTORY or the mount root - see the openat()
 * case. */
static rvvm_addr_t rvvm_sys_asset_opendir(const char* name, int flags)
{
    rvvm_userland_t* ctx = uctx();
    rvvm_asset_dir_t* slot = NULL;
    void* dir;

    /* Same read-only rule as a file: enumerating never implies writing. */
    if ((flags & 3) != 0 || (flags & (0x40 | 0x80 | 0x200 | 0x400))) {
        return -UAPI_EROFS;
    }
    if (!ctx->asset_ops || !ctx->asset_ops->open_dir || !ctx->asset_ops->dir_next ||
        !ctx->asset_ops->dir_close) {
        return -UAPI_ENOENT;
    }

    /* The slot first, so the host handle is only opened once one is guaranteed. */
    for (size_t i = 0; i < RVVM_ASSET_DIR_MAX; i++) {
        if (ctx->asset_dirs[i].fd == 0) {
            slot = &ctx->asset_dirs[i];
            break;
        }
    }
    if (!slot) {
        return -UAPI_EMFILE;
    }

    dir = ctx->asset_ops->open_dir(ctx->asset_user, name);
    if (!dir) {
        return -UAPI_ENOENT;
    }

    memset(slot, 0, sizeof(*slot));
    slot->fd  = RVVM_ASSET_DIR_FD_BASE + (int)(slot - ctx->asset_dirs);
    slot->dir = dir;
    return slot->fd;
}

static rvvm_addr_t rvvm_sys_asset_closedir(int fd)
{
    rvvm_userland_t* ctx = uctx();
    rvvm_asset_dir_t* d = asset_dir_lookup(fd);
    if (!d) {
        return -UAPI_EBADF;
    }
    ctx->asset_ops->dir_close(ctx->asset_user, d->dir);
    memset(d, 0, sizeof(*d));
    return 0;
}

/* getdents64() on a synthetic directory: one record per call, so the guest's
 * readdir loop drives it. The position lives in the host handle plus the phase
 * counter, and one entry is buffered so that a destination buffer too small for
 * it does not consume the entry. */
static int64_t rvvm_sys_asset_getdents(rvvm_asset_dir_t* d, void* out, size_t size)
{
    rvvm_userland_t* ctx = uctx();
    struct uapi_linux_dirent64* de;
    size_t name_len;
    size_t reclen;

    if (!d->has_pending) {
        const char* name;
        uint8_t type = RVVM_DT_UNKNOWN;

        if (d->phase == 0) {
            name = ".";
            type = RVVM_DT_DIR;
        } else if (d->phase == 1) {
            name = "..";
            type = RVVM_DT_DIR;
        } else {
            /* "." and ".." are the core's (above), so a host whose own readdir()
             * reports them must not produce them twice. */
            do {
                name = ctx->asset_ops->dir_next(ctx->asset_user, d->dir);
                if (!name || !*name) {
                    return 0;           /* end of the directory */
                }
            } while (!strcmp(name, ".") || !strcmp(name, ".."));
        }
        rvvm_strlcpy(d->pending, name, sizeof(d->pending));
        d->pending_type = type;
        d->has_pending = true;
    }

    name_len = rvvm_strlen(d->pending);
    reclen = (sizeof(*de) + name_len + 1 + 7) & ~(size_t)7;

    /* A record has to fit in one call: the answer a real getdents64 gives when the
     * caller's buffer cannot hold even one entry. */
    if (reclen > size) {
        return -UAPI_EINVAL;
    }

    de = out;
    memset(de, 0, reclen);
    de->d_ino    = ++d->ino;
    de->d_off    = (int64_t)d->ino;
    de->d_reclen = (uint16_t)reclen;
    de->d_type   = d->pending_type;
    memcpy(de->d_name, d->pending, name_len + 1);

    d->has_pending = false;
    d->phase++;
    return (int64_t)reclen;
}

/* The replay slot for a host directory fd, or NULL when the directory has no
 * archive links to add. */
static rvvm_shadow_dir_t* shadow_dir_lookup(int fd)
{
    rvvm_userland_t* ctx = uctx();
    for (size_t i = 0; i < RVVM_SHADOW_DIR_MAX; i++) {
        if (fd != 0 && ctx->shadow_dirs[i].fd == fd) {
            return &ctx->shadow_dirs[i];
        }
    }
    return NULL;
}

/* A directory has something to add only when one of its archive children is a
 * link: a materialized file or directory is already in the host's own listing. */
static bool shadow_dir_has_links(uint32_t index)
{
    vp_shadow_t* shadow = uctx()->shadow;
    for (uint32_t child = vp_shadow_first_child(shadow, index); child != VP_SHADOW_NONE;
         child = vp_shadow_entry(shadow, child)->next) {
        const vp_shadow_entry_t* entry = vp_shadow_entry(shadow, child);
        if (entry->kind == VP_SHADOW_LINK && !entry->hidden) {
            return true;
        }
    }
    return false;
}

/* Remember that @fd - a real host directory fd the guest just opened - also has
 * to list the archive's links for @abs. A full table only costs the extra names,
 * so it is not worth failing the open over. */
static void shadow_dir_track(int fd, const char* abs)
{
    rvvm_userland_t* ctx = uctx();
    uint32_t index;

    if (fd <= 0 || !ctx->shadow || !abs || abs[0] != '/') {
        return;
    }
    index = vp_shadow_view_index(&ctx->shadow_view, abs);
    if (index == VP_SHADOW_NONE || !shadow_dir_has_links(index)) {
        return;
    }
    for (size_t i = 0; i < RVVM_SHADOW_DIR_MAX; i++) {
        if (ctx->shadow_dirs[i].fd == 0) {
            memset(&ctx->shadow_dirs[i], 0, sizeof(ctx->shadow_dirs[i]));
            ctx->shadow_dirs[i].fd = fd;
            ctx->shadow_dirs[i].dir_index = index;
            ctx->shadow_dirs[i].next_child = vp_shadow_first_child(ctx->shadow, index);
            return;
        }
    }
}

/* Register a directory whose names the core supplies itself. /dev is the one
 * today: its nodes are synthesized (see the /dev section), so the host tree has
 * nothing to list and a guest would otherwise see an empty directory next to a
 * working /dev/null. */
static void shadow_dir_track_names(int fd, const char* const* names, uint32_t count)
{
    rvvm_userland_t* ctx = uctx();
    if (fd <= 0 || !ctx->shadow || !names || !count) {
        return;
    }
    for (size_t i = 0; i < RVVM_SHADOW_DIR_MAX; i++) {
        if (ctx->shadow_dirs[i].fd == 0) {
            memset(&ctx->shadow_dirs[i], 0, sizeof(ctx->shadow_dirs[i]));
            ctx->shadow_dirs[i].fd         = fd;
            ctx->shadow_dirs[i].dir_index  = VP_SHADOW_NONE;
            ctx->shadow_dirs[i].names      = names;
            ctx->shadow_dirs[i].name_count = count;
            return;
        }
    }
}

static void shadow_dir_forget(int fd)
{
    rvvm_shadow_dir_t* d = shadow_dir_lookup(fd);
    if (d) {
        memset(d, 0, sizeof(*d));
    }
}

/* A rewind (lseek 0) has to replay the shadow's part as well; the caller rewinds
 * the host fd itself. */
static void shadow_dir_rewind(int fd)
{
    rvvm_shadow_dir_t* d = shadow_dir_lookup(fd);
    if (d) {
        d->next_child  = vp_shadow_first_child(uctx()->shadow, d->dir_index);
        d->name_next   = 0;
        d->links_done  = false;
        d->has_pending = false;
    }
}

/* One record from the shadow's part of a directory listing: >0 the record length,
 * 0 when the shadow has nothing left (the host's own walk owns the rest), or a
 * negative guest errno. One entry per call, like the asset mount's, so a
 * destination buffer too small for the entry does not consume it. */
static int64_t shadow_dir_getdents(rvvm_shadow_dir_t* d, void* out, size_t size)
{
    vp_shadow_t* shadow = uctx()->shadow;
    struct uapi_linux_dirent64* de;
    size_t name_len;
    size_t reclen;

    if (!d->has_pending) {
        const char* name = NULL;
        uint8_t type = RVVM_DT_LNK;

        if (d->names) {
            /* A directory the core supplies itself: every name in it is one of
             * the synthesized /dev nodes, so a character device. */
            while (d->name_next < d->name_count) {
                const char* candidate = d->names[d->name_next++];
                if (candidate && *candidate) {
                    name = candidate;
                    break;
                }
            }
            type = RVVM_DT_CHR;
        } else {
            while (d->next_child != VP_SHADOW_NONE) {
                const vp_shadow_entry_t* candidate = vp_shadow_entry(shadow, d->next_child);
                d->next_child = candidate->next;
                if (candidate->kind == VP_SHADOW_LINK && !candidate->hidden) {
                    /* An entry's name is the last component of its path. */
                    for (const char* p = candidate->path; *p; ++p) {
                        if (*p == '/') {
                            name = p + 1;
                        }
                    }
                    break;
                }
            }
        }
        if (!name) {
            d->links_done = true;
            return 0;
        }
        rvvm_strlcpy(d->pending, name, sizeof(d->pending));
        d->pending_type = type;
        d->has_pending = true;
    }

    name_len = rvvm_strlen(d->pending);
    reclen = (sizeof(*de) + name_len + 1 + 7) & ~(size_t)7;
    if (reclen > size) {
        return -UAPI_EINVAL;
    }

    de = out;
    memset(de, 0, reclen);
    de->d_ino    = ++d->ino;
    de->d_off    = (int64_t)d->ino;
    de->d_reclen = (uint16_t)reclen;
    de->d_type   = d->pending_type;
    memcpy(de->d_name, d->pending, name_len + 1);

    d->has_pending = false;
    return (int64_t)reclen;
}

static size_t unwrap_path(char* buffer, const char* path, size_t size)
{
    const char* prefix = uctx()->prefix_path;
    if (prefix && rvvm_strfind(path, prefix) == path) {
        size_t len = rvvm_strlen(prefix) + 1;
        size_t off = rvvm_strlcpy(buffer, "/", size);
        return rvvm_strlcpy(buffer + off, path + len, size - off);
    }

    return rvvm_strlcpy(buffer, path, size);
}

/* ============================================================
 * AF_UNIX addresses and the guest namespace
 *
 * A pathname AF_UNIX address carries a *guest* path - vpsessiond binds
 * /run/vpsessiond/7900.sock, and the host mounts a directory of its own there - and
 * that path is a filesystem name like any other, so it has to go through the same
 * guest->host mapping as every other syscall path. Without it the host would
 * create the socket next to its drive root. Abstract sockets (sun_path[0] == '\0')
 * have no filesystem name and are passed through untouched.
 * ============================================================ */

#define UAPI_UNIX_PATH_MAX 108

struct uapi_sockaddr_un {
    unsigned short sun_family;
    char           sun_path[UAPI_UNIX_PATH_MAX];
};

/* Linux and WinSock agree on struct sockaddr_in field for field, including
 * network byte order; only the family *number* for AF_INET6 differs, which
 * addr_to_win() handles. Named here so syscall traces can read one. */
struct uapi_sockaddr_in {
    unsigned short sin_family;
    unsigned short sin_port;
    unsigned int   sin_addr;
    char           sin_zero[8];
};

/* bind()/connect(): rewrite a guest AF_UNIX pathname for the host. Returns
 * @scratch when it was rewritten (and updates @len), the original address when
 * there is nothing to map (not AF_UNIX, abstract, no prefix, or too long). */
static const void* wrap_guest_sockaddr(char* path_buf,
                                       struct uapi_sockaddr_un* scratch,
                                       const void* addr, unsigned int* len)
{
    const struct uapi_sockaddr_un* un = addr;
    const char* mapped;
    size_t      mapped_len;

    if (!addr || *len < sizeof(un->sun_family) || un->sun_family != AF_UNIX) {
        return addr;
    }
    if (un->sun_path[0] == '\0') {
        return addr; /* abstract or unnamed: not a filesystem name */
    }
    mapped = wrap_guest_path(path_buf, UAPI_AT_FDCWD, un->sun_path);
    mapped_len = rvvm_strlen(mapped);
    if (mapped == un->sun_path || mapped_len >= sizeof(scratch->sun_path)) {
        return addr; /* nothing to map, or it will not fit the ABI struct */
    }
    memset(scratch, 0, sizeof(*scratch));
    scratch->sun_family = AF_UNIX;
    memcpy(scratch->sun_path, mapped, mapped_len + 1);
    *len = (unsigned int)sizeof(*scratch);
    return scratch;
}

/* getsockname()/getpeername()/accept(): hand the path back in the guest
 * namespace, so the host layout never leaks into the guest's own name for it. */
static void unwrap_guest_sockaddr(void* addr, unsigned int* len)
{
    struct uapi_sockaddr_un* un = addr;
    char guest[UAPI_UNIX_PATH_MAX * 2];

    if (!addr || !len || *len < sizeof(un->sun_family) || un->sun_family != AF_UNIX) {
        return;
    }
    if (un->sun_path[0] == '\0') {
        return;
    }
    unwrap_path(guest, un->sun_path, sizeof(guest));
    memset(un->sun_path, 0, sizeof(un->sun_path));
    rvvm_strlcpy(un->sun_path, guest, sizeof(un->sun_path));
    *len = (unsigned int)sizeof(*un);
}

#define UAPI_O_CREAT     0x0040
#define UAPI_O_EXCL      0x0080
#define UAPI_O_TRUNC     0x0200
#define UAPI_O_APPEND    0x0400
/* The three flags a Linux host does NOT number the way the guest does, so
 * uapi_open_flags() has to move them by hand. Measured, not remembered:
 * `zig cc -target riscv64-linux-musl` against the NDK's <fcntl.h> for arm32 and
 * arm64 (both identical, so this is not a 32-bit problem):
 *
 *   flag         guest    host    the guest's bit is the host's...
 *   O_DIRECTORY  0x10000  0x4000  O_DIRECT
 *   O_NOFOLLOW   0x20000  0x8000  O_LARGEFILE
 *   O_DIRECT     0x04000  0x10000 O_DIRECTORY
 *
 * Everything else the guest can set - the accmode, O_CREAT/EXCL/TRUNC/APPEND,
 * O_NONBLOCK, O_DSYNC, O_ASYNC, O_CLOEXEC, O_NOATIME, O_PATH - is numbered
 * identically on both sides and passes through untouched. */
#define UAPI_O_DIRECTORY 0x10000
#define UAPI_O_NOFOLLOW  0x20000
#define UAPI_O_DIRECT    0x04000
#define UAPI_O_MOVED     (UAPI_O_DIRECTORY | UAPI_O_NOFOLLOW | UAPI_O_DIRECT)

/* Guest open(2) flags -> host open() flags.
 *
 * A Linux host agrees with the guest on every flag except the three above, so
 * those are translated and the rest passes through. That used to be a bare
 * `return flags`, which quietly assumed the whole namespace matched - and a
 * guest opendir() then arrived on the host as O_RDONLY|O_DIRECT and failed with
 * EINVAL. That is what made `ls <dir>` report "can't open '/bin': Invalid
 * argument" and apk report "Unable to open root: Invalid argument" on Android,
 * while every file operation (no O_DIRECTORY) worked: the only thing broken was
 * the flags a directory open is the sole user of.
 *
 * The win32 CRT is a different story and gets the full table: it renumbers
 * O_CREAT/O_EXCL/O_APPEND, has no equivalent for O_DIRECTORY / O_CLOEXEC /
 * O_NONBLOCK / O_NOFOLLOW / O_PATH, and some guest bits would even alias a
 * *different* CRT flag (the guest's O_NOCTTY 0x100 would be read as _O_CREAT,
 * silently creating files). Everything without an equivalent is dropped; the
 * CRT layer adds _O_BINARY itself. */
static int uapi_open_flags(int flags)
{
#if defined(_WIN32)
    int host = flags & 3;                   /* O_RDONLY / O_WRONLY / O_RDWR agree */
    if (flags & UAPI_O_CREAT) host |= _O_CREAT;
    if (flags & UAPI_O_EXCL)  host |= _O_EXCL;
    if (flags & UAPI_O_TRUNC) host |= _O_TRUNC;
    if (flags & UAPI_O_APPEND) host |= _O_APPEND;
    if ((flags & 0x410000) == 0x410000) {
        /* Guest O_TMPFILE (__O_TMPFILE|O_DIRECTORY): the CRT has no
         * equivalent, and dropping the bit left a bare O_RDWR that made the
         * shim open the *directory* itself - writes then failed with EBADF
         * (apk's index fetch). Kept as a marker word: the shim's openat()
         * recognizes it and emulates the unnamed temp file. */
        host |= 0x410000;
    }
    return host;
#else
    int host = flags & ~UAPI_O_MOVED;
    /* The host's own <fcntl.h> decides what these become, so this is right on
     * Linux, Android and the BSDs without a table to keep in step. */
    if (flags & UAPI_O_DIRECTORY) host |= O_DIRECTORY;
    if (flags & UAPI_O_NOFOLLOW)  host |= O_NOFOLLOW;
    if (flags & UAPI_O_DIRECT)    host |= O_DIRECT;
    return host;
#endif
}

void sig_handler(int signal)
{
    rvvm_info("Received signal %d", signal);
}

// Debug: current running hart, for host fault diagnostics
// Hart running on the calling thread, for the fault handler (guest threads are
// 1:1 with host threads). Same THREAD_LOCAL guard as fpu_lib.c.
#ifndef THREAD_LOCAL
#define THREAD_LOCAL
#endif
static THREAD_LOCAL rvvm_hart_t* current_user_hart = NULL;

/* The guest thread running on this host thread (1:1, like the hart). Blocking
 * helpers that park inside a host wait - a pty read, the console - need it: a
 * thread ended while it was parked (SIGINT's default disposition, exec cutting
 * the siblings down) has to notice and stop serving, or a killed process keeps
 * reading the terminal after the shell thinks it is gone. */
static THREAD_LOCAL rvvm_user_thread_t* current_user_thread = NULL;

/*
 * Trace identity for this thread: the guest process and thread ids as
 * "[pid:tid]". Registered with the trace core by rvvm_user_thread_wrap() so
 * interleaved lines from two in-process fork()ed processes - a socketpair
 * close on one side, a recv on the other - can be told apart even when
 * they share a millisecond timestamp.
 *
 * An empty buffer outside a guest thread means "one of the host's own" - the
 * stdin pump, a flusher thread, the launcher's window proc, the Android
 * bridge's binder and GL threads. The logger labels those "[host:N]" with a
 * per-thread number; this used to answer a flat "[host]" instead, which made
 * every one of those threads indistinguishable the moment the lines were no
 * longer on a terminal that labelled them.
 */
static void userland_trace_ids(char* buf, size_t size)
{
    rvvm_user_thread_t* self = current_user_thread;
    if (!self) {
        buf[0] = '\0';
        return;
    }
    rvvm_snprintf(buf, size, "[%u:%u]", self->proc ? self->proc->pid : 0, self->tid);
}

/* Has the thread on this host thread been ended? See current_user_thread. */
static bool userland_thread_finished(void)
{
    rvvm_user_thread_t* self = current_user_thread;
    return self && atomic_load_uint32(&self->finished);
}

/* Name of the marshalled GL/EGL call currently being serviced, or NULL when
 * the guest is running its own code. The win32 GL dispatch writes it (see
 * win32_gl_dispatch.c) and the fault dump below reads it, so that a host
 * fault can be attributed to the guest call that triggered it. Storage lives
 * here rather than in the dispatch so host binaries that do not link the GL
 * dispatch still resolve this symbol. */
const char* g_gl_inflight = NULL;

PUBLIC rvvm_machine_t* rvvm_user_current_machine(void)
{
    rvvm_hart_t* hart = current_user_hart;
    return hart ? hart->machine : NULL;
}

static void user_fault_hex(char** p, uint64_t val)
{
    char tmp[17];
    uint32_t i = 0;
    do {
        uint32_t d = val & 0xF;
        tmp[i++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
        val >>= 4;
    } while (val);
    while (i) {
        *(*p)++ = tmp[--i];
    }
    *(*p)++ = '\n';
}

/* The host instruction that faulted.
 *
 * The block below otherwise reports the *guest* PC and the guest registers,
 * which say what the guest was doing and nothing about the emulator line that
 * was servicing it - and the emulator line is where the fault was, every time
 * this block has been read. A host PC alone is not quite enough on Win32: the
 * PE's load base is randomised, so the address is reported next to its RVA,
 * which is what a symbolizer can be handed.
 *
 * Linux carries the instruction pointer in the signal context; Win32 has no
 * such context, so winposix's signal layer passes its Vectored Exception
 * Handler's EXCEPTION_POINTERS in the same argument (see wp_fault_host_pc). */
static void* fault_host_pc(void* ucontext, unsigned long long* rva)
{
    *rva = 0;
#if defined(_WIN32)
    return wp_fault_host_pc(ucontext, rva);
#elif defined(REG_RIP)
    ucontext_t* uc = (ucontext_t*)ucontext;
    return uc ? (void*)(uintptr_t)uc->uc_mcontext.gregs[REG_RIP] : NULL;
#else
    UNUSED(ucontext);
    return NULL;
#endif
}

static void user_fault_handler(int sig, siginfo_t* info, void* ucontext)
{
    /* A fault raised while this handler is already running: whatever it was
     * about to touch is what faulted, so reading it again would just recurse -
     * and a recursion inside an exception handler unwinds into the filter
     * machinery until the thread wedges instead of ending the run. Say what
     * happened once and leave. */
    static THREAD_LOCAL bool in_handler = false;
    if (unlikely(in_handler)) {
        (void)!write(2, "=== HOST FAULT inside the fault handler ===\n", 44);
        _Exit(128 + sig);
    }
    in_handler = true;
    /* Static, not on the stack: the thread that faulted may well have run the
     * host stack out (a deep guest call chain recurses through interpreter
     * frames), and an 8 KiB frame here is then the second fault - the handler
     * would die before printing a word about the first. This path ends the
     * process anyway, so sharing one buffer costs nothing. */
    static char buf[8192];
    char* p = buf;
    const char* hdr = "=== HOST FAULT inside guest === sig=";
    while (*hdr) *p++ = *hdr++;
    user_fault_hex(&p, (uint64_t)(size_t)sig);
    const char* addr = "fault addr(si_addr): ";
    while (*addr) *p++ = *addr++;
    user_fault_hex(&p, (uint64_t)(size_t)info->si_addr);
    /* Which host instruction touched that address - the emulator's own line,
     * which nothing else in this block can name. Printed before the guest state
     * on purpose: it is what the reader needs first, and the guest PC below only
     * says what the guest was doing when it got there. */
    {
        const char* hpc = "host pc: ";
        while (*hpc) *p++ = *hpc++;
        unsigned long long rva = 0;
        void* h = fault_host_pc(ucontext, &rva);
        if (h) {
            user_fault_hex(&p, (uint64_t)(size_t)h);
            if (rva) {
                const char* rr = "host pc rva: ";
                while (*rr) *p++ = *rr++;
                user_fault_hex(&p, rva);
            }
        } else {
            const char* none = "(unavailable)\n";
            while (*none) *p++ = *none++;
        }
    }
    /* Which marshalled GL/EGL call (if any) was being serviced. Without this
     * the register dump alone cannot say whether the fault came from the
     * guest's own code or from a host GL call on its behalf. */
    {
        const char* inf = "in-flight host call: ";
        while (*inf) *p++ = *inf++;
        const char* name = g_gl_inflight;
        if (name) {
            while (*name) *p++ = *name++;
        } else {
            /* Says what this field is: it tracks GL/EGL dispatch only, so its
             * absence never meant the fault was the guest's own doing. It did
             * read that way, and sent the last hunt after the guest. */
            const char* none = "(none - no GL/EGL call in flight)\n";
            while (*none) *p++ = *none++;
        }
    }
    rvvm_hart_t* cpu = current_user_hart;
    if (cpu) {
        const char* pch = "guest PC: ";
        while (*pch) *p++ = *pch++;
        user_fault_hex(&p, rvvm_read_cpu_reg(cpu, RVVM_REGID_PC));
        /* Dump the faulting instruction bytes */
        {
            size_t pc = rvvm_read_cpu_reg(cpu, RVVM_REGID_PC);
            uint8_t* ip = (uint8_t*)to_ptr(pc);
            const char* ih = "guest insn bytes: ";
            while (*ih) *p++ = *ih++;
            for (int i = 0; i < 8; ++i) {
                user_fault_hex(&p, ip[i]);
            }
        }
        for (uint32_t i = 0; i < 32; ++i) {
            *p++ = 'x';
            user_fault_hex(&p, i);
            const char* eq = "= ";
            while (*eq) *p++ = *eq++;
            user_fault_hex(&p, rvvm_read_cpu_reg(cpu, RVVM_REGID_X0 + i));
        }
    }
#ifndef ANDROID
    (void)!write(2, buf, (size_t)(p - buf));
    stacktrace_print();
#else
    if (p < buf + sizeof(buf)) *p = '\0';
    __android_log_write(ANDROID_LOG_INFO, "RVVM-HOSTFAULT", buf);
#endif
    rvvm_warn("_Exit due to HOST FAULT inside guest");
    _Exit(128 + sig);
}

static void user_fault_handler_install(void)
{
    struct sigaction sa = {0};
    sa.sa_sigaction = user_fault_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
}

/* ============================================================
 * Guest thread registry & userland shutdown
 *
 * Upstream RVVM assumes "guest == process": exit/exit_group either
 * _Exit()s the host process or (with an exit callback installed, as
 * done by embedded hosts like Android) fires the callback and simply
 * keeps running the vCPU, which turns into a zombie thread faulting
 * on freed guest memory or destroyed host resources.
 *
 * We instead track every guest thread and shut the vCPUs down cleanly
 * once the guest process terminates (sys_exit_group, or sys_exit on
 * the main thread, matching Linux semantics).
 * ============================================================ */

/* ============================================================
 * Guest process registry
 * ============================================================ */

/* Pids and tids come from one counter, like Linux: the numbers never collide, and
 * a tid stays meaningful to the calls that take one. The launched process starts
 * at 100 rather than 1, so that a guest cannot take itself for init (getpid() ==
 * 1 changes a process's signal handling), and reports a parent of 1.
 *
 * The counter is per *run*, not per address space. It used to be a field of the
 * context, seeded in a child as `pid + 1`, which only keeps a parent and its own
 * descendants apart: two sibling branches of the fork tree each ran their own
 * counter and overlapped. sshd shows it - the daemon and the ssh client it is
 * being tested against both came out as pid 105, and everything that resolves a
 * pid to a process (wait4, kill, the process-group search, /proc) then names the
 * wrong one. Sharing one monotonic counter for the whole run is both the Linux
 * rule and the cheap way to be right: a number handed out is never handed out
 * again for the lifetime of the run. */
#define USERLAND_FIRST_TASK_ID  100
#define USERLAND_ROOT_PARENT_ID 1
/* ... unless it *is* an init, which gets the pid it demands. */
#define USERLAND_INIT_TASK_ID   1

/* The run's id space. Refcounted because a child outlives the parent it was
 * forked from (sshd daemonizing out of the session shell that started it), and
 * it still has to hand out ids afterwards. */
typedef struct rvvm_taskid_space {
    spinlock_t lock;
    uint32_t   next_id;
    uint32_t   refs;
} rvvm_taskid_space_t;

static struct rvvm_taskid_space* userland_taskids_new(uint32_t first)
{
    /* SPINLOCK_INIT is a brace initializer, so the whole struct goes down in
     * one shot rather than field by field. */
    struct rvvm_taskid_space* ids = safe_new_obj(rvvm_taskid_space_t);
    *ids = (struct rvvm_taskid_space){
        .lock    = SPINLOCK_INIT,
        .next_id = first,
        .refs    = 1,
    };
    return ids;
}

static void userland_taskids_ref(struct rvvm_taskid_space* ids)
{
    if (ids) {
        atomic_add_uint32(&ids->refs, 1);
    }
}

static void userland_taskids_unref(struct rvvm_taskid_space* ids)
{
    if (ids && atomic_sub_uint32(&ids->refs, 1) == 1) {
        safe_free(ids);
    }
}

/* An image named "init" is an init, the way a container's is: it is launched the
 * same way every init expects to be, and every init refuses to run as anything
 * else - busybox init exits with "init: must be run as PID 1" before it reads
 * /etc/inittab. Ordinary guests are unaffected: they keep starting at
 * USERLAND_FIRST_TASK_ID, which is what stops them taking themselves for one. */
static bool userland_image_is_init(const char* path)
{
    const char* name = path;
    if (!path) {
        return false;
    }
    for (const char* p = path; *p; ++p) {
        if (*p == '/' || *p == '\\') {
            name = p + 1;
        }
    }
    return !strcmp(name, "init") || !strcmp(name, "init.exe");
}

/* How long a blocked wait4() sleeps before it looks at the registry again. The
 * child's exit event wakes it immediately in the common case; this timeout is
 * what keeps the wait from hanging when that wake was consumed by another waiter
 * (the event is one-shot) or raced the scan. */
#define USERLAND_WAIT_POLL_NS (100 * 1000000ULL)

static rvvm_process_t* userland_proc_ref(rvvm_process_t* proc)
{
    if (proc) {
        atomic_add_uint32(&proc->refs, 1);
    }
    return proc;
}

/* Drop a reference; the record goes away with the last one. A record outlives its
 * process: a parent may still be looking at it (that is what a zombie is), and
 * the threads of a process that has just exited are still unwinding. */
static void userland_proc_unref(rvvm_process_t* proc)
{
    if (proc && atomic_sub_uint32(&proc->refs, 1) == 1) {
        safe_free(proc);
    }
}

static uint32_t userland_task_id_alloc(rvvm_userland_t* ctx)
{
    struct rvvm_taskid_space* ids = ctx->taskids;
    if (!ids) {
        return USERLAND_FIRST_TASK_ID;
    }
    spin_lock(&ids->lock);
    uint32_t id = ids->next_id++;
    /* 0 is "no thread" to the guest, and 1 means init; the counter is seeded
     * past them, but a run that has wrapped all the way around would step on
     * one, so it is skipped here rather than handed out. */
    if (id == 0) {
        id = ids->next_id++;
    }
    spin_unlock(&ids->lock);
    return id;
}

/* Create and register a process record. The registry holds one reference and the
 * caller gets another (which it either keeps on a thread, or drops right away -
 * see the fork path in rvvm_sys_clone).
 *
 * @pgid/@sid are the job-control identity the process starts with: a fork()
 * passes its parent's, a freshly launched image leads a group and a session of
 * its own (see rvvm_user_thread_wrap's launch path). */
static rvvm_process_t* userland_proc_create(rvvm_userland_t* ctx, uint32_t pid, uint32_t ppid,
                                            int host_pid, bool run_root,
                                            uint32_t pgid, uint32_t sid)
{
    rvvm_process_t* proc = safe_new_obj(rvvm_process_t);
    proc->pid      = pid;
    proc->ppid     = ppid;
    proc->host_pid = host_pid;
    proc->run_root = run_root;
    proc->pgid     = pgid;
    proc->sid      = sid;
    proc->refs     = 2;   // The registry's, plus the one handed back here
    proc->start_ms = userland_monotonic_ns() / 1000000ULL;   // for /proc/<pid>/stat
    rvvm_event_init(&proc->exit_event);
    spin_lock(&ctx->proc_lock);
    vector_push_back(ctx->procs, proc);
    spin_unlock(&ctx->proc_lock);
    return proc;
}

/* The context a process's threads live in.
 *
 * A record is held by two registries (its parent's and its own - see
 * userland_proc_register), and this is the one whose thread list and vCPUs
 * actually belong to it. For the process the host launched, no child context was
 * ever created, so its threads are the caller's own. */
static rvvm_userland_t* userland_proc_ctx(rvvm_userland_t* ctx, rvvm_process_t* proc)
{
    return proc->child_ctx ? proc->child_ctx : ctx;
}

/* The root of the context family @ctx belongs to.
 *
 * A process group may span address spaces (a shell and every command it forks
 * live in one each), and the terminal that signals the group is not necessarily
 * in any of them - so the group is searched from the family's root, downwards.
 * The walk is bounded by the depth of the fork tree, which is a guest's choice,
 * so it is an iterative walk with a generous cap rather than a recursion. */
#define USERLAND_FAMILY_DEPTH_MAX 256
static rvvm_userland_t* userland_family_root(rvvm_userland_t* ctx)
{
    if (ctx && ctx->family_root_ctx) {
        /* The namespace recorded at fork time: an orphan whose parent_ctx was
         * cleared still belongs to it. */
        return ctx->family_root_ctx;
    }
    rvvm_userland_t* root = ctx;
    for (int i = 0; root && root->parent_ctx && i < USERLAND_FAMILY_DEPTH_MAX; ++i) {
        root = root->parent_ctx;
    }
    return root;
}

/* Look a process up by pid. Returns a caller-owned reference, or NULL. */
static rvvm_process_t* userland_proc_find(rvvm_userland_t* ctx, uint32_t pid)
{
    rvvm_process_t* ret = NULL;
    spin_lock(&ctx->proc_lock);
    vector_foreach(ctx->procs, i) {
        rvvm_process_t* proc = vector_at(ctx->procs, i);
        if (proc->pid == pid) {
            ret = userland_proc_ref(proc);
            break;
        }
    }
    spin_unlock(&ctx->proc_lock);
    return ret;
}

/* Put an existing record into another registry.
 *
 * An in-process fork() hands the child the very record its parent's registry
 * holds, so there is one exit status seen from both sides: the child marks its
 * exit on it, and the parent's wait4() reads it back. Takes the registry's own
 * reference. */
static void userland_proc_register(rvvm_userland_t* ctx, rvvm_process_t* proc)
{
    spin_lock(&ctx->proc_lock);
    userland_proc_ref(proc);
    vector_push_back(ctx->procs, proc);
    spin_unlock(&ctx->proc_lock);
}

/* Take a process out of the registry: it was reaped by its parent (the zombie is
 * consumed), or the run it belonged to is over. Returns whether @proc was found
 * and removed — if not (a concurrent reparent already reaped it), no reference
 * is dropped, so the caller does not double-free. */
static bool userland_proc_forget(rvvm_userland_t* ctx, rvvm_process_t* proc)
{
        RVVM_TRC(RVVM_TRC_JOB, "forget: ctx=%p pid=%u", (void*)ctx, proc->pid);
    bool found = false;
    spin_lock(&ctx->proc_lock);
    vector_foreach_back(ctx->procs, i) {
        if (vector_at(ctx->procs, i) == proc) {
            vector_erase(ctx->procs, i);
            found = true;
            break;
        }
    }
    spin_unlock(&ctx->proc_lock);
    if (found) {
        userland_proc_unref(proc);
    }
    return found;
}

/* Record an exit: the status is what a waiting parent reads, and the event wakes
 * a parent that is already blocked on it. */
static void userland_proc_exit(rvvm_process_t* proc, int status)
{
    proc->exit_status = status;
    atomic_store_uint32(&proc->exited, 1);
    atomic_store_uint32(&proc->vfork_done, 1);
    rvvm_event_wake(&proc->exit_event);
}

/* Auto-reap zombie children of @proc: a process that has just exited can no
 * longer call wait4(), so any child of its that is already dead is an orphan
 * no live parent will ever reap. Forgetting it here recycles its pid now,
 * instead of leaking the record until the address space is torn down.
 *
 * Live children are left alone: they keep running with a dead ppid, and when
 * they exit, userland_parent_alive() fails and they are auto-reaped in turn. */
static void userland_reap_orphan_zombies(rvvm_userland_t* ctx, rvvm_process_t* proc)
{
    rvvm_userland_t* proc_ctx = userland_proc_ctx(ctx, proc);
    spin_lock(&proc_ctx->proc_lock);
    vector_foreach_back(proc_ctx->procs, i) {
        rvvm_process_t* child = vector_at(proc_ctx->procs, i);
        if (child->ppid != proc->pid ||
            !atomic_load_uint32(&child->exited)) {
            continue;
        }
            RVVM_TRC(RVVM_TRC_JOB, "reap orphan zombie: pid=%u ppid=%u", child->pid, proc->pid);
        vector_erase(proc_ctx->procs, i);
        userland_proc_unref(child);
    }
    spin_unlock(&proc_ctx->proc_lock);
}

/* Is @proc's parent still alive and able to call wait4() to reap it? A parent
 * that has already exited is a zombie: its threads are finished, so it will
 * never call wait4(). A parent that has been reaped is gone from the registry
 * entirely. In either case @proc would leak as a zombie, so the caller auto-
 * reaps it instead. */
static bool userland_parent_alive(rvvm_process_t* proc)
{
    if (!proc->parent_ctx) {
        return false;
    }
    bool alive = false;
    spin_lock(&proc->parent_ctx->proc_lock);
    vector_foreach(proc->parent_ctx->procs, i) {
        rvvm_process_t* parent = vector_at(proc->parent_ctx->procs, i);
        if (parent->pid == proc->ppid &&
            !atomic_load_uint32(&parent->exited)) {
            alive = true;
            break;
        }
    }
    spin_unlock(&proc->parent_ctx->proc_lock);
    return alive;
}

/* ============================================================
 * Guest descriptor table
 *
 * A guest fd is a host fd - open(2) hands the host's own number straight through,
 * which is why every fd-taking syscall works without a translation pass. What the
 * host cannot do for us is the per-*process* side of POSIX descriptor semantics,
 * because a guest process is not a host process (see rvvm_process_t):
 *
 *   - close(2) in one process must not take the descriptor away from another that
 *     shares it (fork);
 *   - execve(2) closes the descriptors marked FD_CLOEXEC;
 *   - fork(2) copies the whole table.
 *
 * The state those need lives here, one entry per fd table slot: the guest number
 * is the slot, the host fd is what the slot rides on. The two start out the same
 * (openat() hands the host's number straight through) and part company the
 * moment a fork() gives the child copies of its own, or a dup(2) hands out a
 * number the host chose for a slot the guest asked for - which is why every
 * syscall that consumes a descriptor goes through userland_fd_host().
 * ============================================================ */

/* FD_CLOEXEC, and the flag bits that carry it on the calls creating descriptors
 * (asm-generic values, the guest ABI's; they coincide on the hosts but are
 * spelled out since the guest's view of the flag is authoritative here - the
 * host open flags deliberately do not translate O_CLOEXEC). */
#define UAPI_O_CLOEXEC     0x80000
#define UAPI_EFD_CLOEXEC   0x80000
#define UAPI_EPOLL_CLOEXEC 0x80000
#define UAPI_SOCK_CLOEXEC  0x80000
#define UAPI_MFD_CLOEXEC   0x0001
/* The non-blocking halves of those APIs are O_NONBLOCK - one bit, whatever the
 * call that sets it is called (Linux defines them as the same value). */
#define UAPI_EFD_NONBLOCK  0x800
/* EFD_SEMAPHORE: a read takes one, not the whole counter. The only flag of the
 * three whose value is not shared with another API's. */
#define UAPI_EFD_SEMAPHORE 0x001
#define UAPI_SOCK_NONBLOCK 0x800
/* The type bits the host socket() must not see: they are this ABI's, and the
 * host has no equivalent for either (see the socket/socketpair cases). */
#define UAPI_SOCK_TYPE_MASK (UAPI_SOCK_CLOEXEC | UAPI_SOCK_NONBLOCK)

#define UAPI_F_DUPFD         0
#define UAPI_F_GETFD         1
#define UAPI_F_SETFD         2
#define UAPI_F_GETFL         3
#define UAPI_F_SETFL         4
#define UAPI_F_GETLK         5
#define UAPI_F_SETLK         6
#define UAPI_F_SETLKW        7
#define UAPI_F_RDLCK         0
#define UAPI_F_WRLCK         1
#define UAPI_F_UNLCK         2
#define UAPI_F_DUPFD_CLOEXEC 1030
#define UAPI_FD_CLOEXEC      1

/* The open-file flag word the guest hands out and asks back (asm-generic
 * values). Only O_NONBLOCK is acted on by this emulator - and only for the
 * descriptors it serves itself, since a host descriptor's O_NONBLOCK is the
 * host's to keep (see posix_shim.c's fcntl). */
#define UAPI_O_ACCMODE   0x0003
#define UAPI_O_RDONLY    0x0000
#define UAPI_O_WRONLY    0x0001
#define UAPI_O_RDWR      0x0002
#define UAPI_O_APPEND    0x0400
#define UAPI_O_NONBLOCK  0x0800
#define UAPI_O_ASYNC     0x2000
/* What F_SETFL may change; the access mode and the creation flags in its
 * argument are ignored, as Linux does. */
#define UAPI_SETFL_MASK  (UAPI_O_APPEND | UAPI_O_NONBLOCK | UAPI_O_ASYNC)

/* File a descriptor the guest has just been handed: the guest sees @guest_fd,
 * and every host call on it goes to @host_fd.
 *
 * The two are the same number for the calls where the host picks the number
 * (openat(), pipe2(), socket(), accept(), ...) and differ where the guest picks
 * it (dup2(), dup3(), F_DUPFD) or where the host could not give a copy of its
 * own (a fork() that ran out of descriptors - see userland_fd_table_inherit). */
/* ---- fd table CRUD audit ---------------------------------------------- *
 * userland_fds_write is the ONLY function that mutates ctx->fds[fd].  Every
 * assignment — install, close, inherit, set_flags, set_cloexec, console init —
 * goes through here, so grep "fd_wr" gives the complete mutation log.        */
#define FD_TRACE_LO 0
#define FD_TRACE_HI 12

/* ---- host numbers are private ------------------------------------------- *
 * A fork() is served in-process, so a parent and its child are two address
 * spaces over one host CRT table. A host number belongs to exactly one slot in
 * exactly one address space: fork dups the number for the child, dup2 dups it
 * for the copy, and open() hands out one nothing else names. Closing a slot
 * therefore closes its number, with no question of who else might still need
 * it - there is nobody else.
 *
 * Not every slot owns a number: an anchor keeps its own reference (see
 * win_socket_anchor_ref/unref), and a synthetic number (memfs/pty/proc/dev)
 * names an object this layer serves, never a CRT descriptor. host_fd_owned()
 * is the single test for "this slot is responsible for closing this number". */
#define HOST_FD_MAX 4096

/* Serialises the two CRT operations that read and change the same table slot:
 * _dup() picks a free number, _close() gives one back. Each is thread-safe on
 * its own, but the *pair* is not atomic, so a dup() could be handed a number in
 * the same instant another thread closes it. Holding this around both makes
 * "the number was free" and "the number came back" one step. */
static spinlock_t crt_lock = SPINLOCK_INIT;

/* Whether @host_fd is a number this slot owns and must close. Anchor numbers
 * live outside the CRT range (WSOCK_ANCHOR_BASE), so the range test below
 * already excludes them; a synthetic number is excluded by its backend. */
static bool host_fd_owned(int host_fd, rvvm_fd_backend_t backend)
{
    return backend == FD_BACKEND_HOST && host_fd >= 0 && host_fd < HOST_FD_MAX;
}

/* Whether @host_fd still names an open descriptor. Used to catch a slot being
 * filed on a number that is already gone, which otherwise reads fine until the
 * write through it fails somewhere else. */
static bool host_fd_alive(int host_fd)
{
#if defined(_WIN32)
    return _get_osfhandle(host_fd) != (intptr_t)-1;
#else
    return fcntl(host_fd, F_GETFD) >= 0;
#endif
}

/* A slot stops naming @host_fd: the number is this slot's alone, so it goes. */
static void host_fd_give(int host_fd)
{
    if (host_fd < 0 || host_fd >= HOST_FD_MAX) {
        return;
    }
    /* Under crt_lock, so no dup() can be handed this number between the
     * decision to close it and the close itself. */
    spin_lock(&crt_lock);
    close(host_fd);
    spin_unlock(&crt_lock);
}

static void userland_fds_write(rvvm_userland_t* ctx, int fd,
                               bool used, int host_fd, bool cloexec,
                               rvvm_fd_backend_t backend,
                               uint32_t flags, const char* op)
{
    /* The slot's old number goes and the new one becomes its own, both after
     * the rewrite below. The same number on both sides is a re-filing of one
     * slot, not a hand-over, so neither happens - that is what keeps a
     * set_flags() or a set_cloexec() from closing the descriptor it describes. */
    int  old_host  = ctx->fds[fd].fd;
    bool old_owned = ctx->fds[fd].used &&
                     host_fd_owned(old_host, ctx->fds[fd].backend);
    bool new_owned = used && host_fd_owned(host_fd, backend);

    /* The slot is rewritten wholesale; the anchor reference it holds is *not*
     * adjusted here. This function is also called to re-file a slot that keeps
     * naming the same anchor, and adjusting per call would drop references the
     * slot still holds. Whoever hands a slot an anchor takes the reference
     * (userland_fd_install / userland_fd_dup / the inherit paths), and whoever
     * takes it away gives it back (userland_fd_close). */
    ctx->fds[fd].used    = used;
    ctx->fds[fd].fd      = host_fd;
    ctx->fds[fd].cloexec = cloexec;
    ctx->fds[fd].backend = backend;
    ctx->fds[fd].flags   = flags;
    /* An anchor-backed slot remembers *which* socket its number meant when it
     * was filed; a slot riding on no anchor records 0. Diagnostic only: the
     * fd_wr trace prints it, nothing decides on it. */
    ctx->fds[fd].anchor_gen = used ? win_socket_anchor_gen(host_fd) : 0;
    if (old_owned && (!new_owned || old_host != host_fd)) {
        host_fd_give(old_host);
    }
    if (new_owned && !host_fd_alive(host_fd)) {
        rvvm_warn("pid=%u fd=%d: filed on host %d, which is not open",
                  (unsigned)ctx->pid, fd, host_fd);
    }
    if (fd >= FD_TRACE_LO && fd <= FD_TRACE_HI) {
        RVVM_TRC(RVVM_TRC_FD, "fd_wr[%s] pid=%u fd=%d used=%d host=%d gen=%llu clo=%d be=%d fl=%x",
                  op, (unsigned)ctx->pid, fd, (int)used, host_fd,
                  (unsigned long long)ctx->fds[fd].anchor_gen,
                  (int)cloexec, (int)backend, flags);
    }
}

static void userland_fd_dump(rvvm_userland_t* ctx, const char* tag)
{
    if (!ctx) return;
    RVVM_TRC(RVVM_TRC_FD, "fd_dump[%s] ctx=%p uctx=%p", tag, (void*)ctx, (void*)uctx());
    for (int fd = FD_TRACE_LO; fd <= FD_TRACE_HI; ++fd) {
        if (ctx->fds[fd].used) {
            RVVM_TRC(RVVM_TRC_FD, "fd_dump[%s]: fd=%d host=%d clo=%d",
                      tag, fd, ctx->fds[fd].fd,
                      (int)ctx->fds[fd].cloexec);
        }
    }
}

/* 0/1/2 belong to the console: those are the host numbers the run's own stdin,
 * stdout and stderr ride on, and every console slot in the table names one of
 * them (see userland_fd_table_init).
 *
 * A plain file must not be filed on one of them, and the collision is not
 * cosmetic. The host hands out the lowest free number, so a core started
 * without a usable stdin (a service, a driver, anything launched with its
 * standard handles detached) has the CRT offer 0 for the first file it opens -
 * and dup(2) of that file then copies the console's own handle: `dup2(f, 1)`
 * reports success and the write(2) that follows answers EBADF, because what
 * fd 1 now names is the host's stdin, not the file. The guest's two number
 * spaces are separate on Linux and cannot tangle like this; here they share the
 * host's, so a file is moved off the console numbers before it is filed. */
static int userland_fd_host_off_console(int host_fd)
{
    int moved = host_fd;

    while (moved >= 0 && moved <= 2) {
        int next;
        spin_lock(&crt_lock);
        next = dup(moved);
        spin_unlock(&crt_lock);
        if (next < 0) {
            break;      /* nothing better to offer; the caller decides */
        }
        moved = next;
    }
    return moved;
}

static void userland_fd_install(rvvm_userland_t* ctx, int guest_fd, int host_fd, bool cloexec)
{
    if (!ctx || guest_fd < 0 || guest_fd >= USERLAND_FD_TABLE_MAX) {
        return;
    }
    if (ctx->fds[guest_fd].used) {
        /* The number was reused without the old descriptor going through
         * close(2), which the syscalls do not do - so the host handed out a
         * number we still track for something the guest did not open. Keep the
         * accounting rather than dropping it on the floor. */
        rvvm_warn("fd %d reused while still tracked", guest_fd);
    }
    {
        int filed = userland_fd_host_off_console(host_fd);
        if (filed != host_fd) {
            /* The copy is what the slot names from here on, so the number the
             * host handed out is this table's to give back. */
            if (host_fd >= 0) {
                close(host_fd);
            }
            host_fd = filed;
        }
    }
    /* A real descriptor landed on this number, so it is no longer the console:
     * `cmd < file` reads the file, not the keyboard. Every way of putting an fd
     * in the table (open, dup, pipe, socket, accept) comes through here. */
    /* ...and the flag word is the new descriptor's, never the one the number
     * happened to carry before. A caller that knows the guest's flags sets them
     * right after (see userland_fd_set_flags). */
    /* This slot now holds the anchor, so it holds a reference on it: the number
     * must not go back to the CRT fd table while this slot names it. Only a
     * socket anchor has one to take - an ordinary file's host descriptor *is*
     * the file, open, so nothing can reuse its number, and marking it would
     * only mean the matching close shut a file handle a second time. */
    {
        bool anchored = win_socket_is_fd(host_fd);
        if (anchored) {
            win_socket_anchor_ref(host_fd);
        }
        rvvm_fd_backend_t be = userland_sim_fd(host_fd) ? FD_BACKEND_SIM
                                                       : FD_BACKEND_HOST;
        userland_fds_write(ctx, guest_fd, true, host_fd, cloexec, be, 0, "install");
        ctx->fds[guest_fd].holds_anchor_ref = anchored;
    }
}

static bool userland_fd_tracked(rvvm_userland_t* ctx, int fd)
{
    return ctx && fd >= 0 && fd < USERLAND_FD_TABLE_MAX && ctx->fds[fd].used;
}

/* Whether @fd is still the run's console: a slot that names the screen rather
 * than a descriptor, untouched by any redirect since. Those read from the
 * keyboard and write to the console, not from/to the host process's own
 * descriptors - which are the host's to use (its stdin is what the pump reads).
 *
 * The number does not matter: a console dup()ed onto 7 is a console, and only
 * the redirect that replaces the slot takes it away. That is the whole reason
 * this asks what the slot is rather than whether it is 0/1/2. */
static bool userland_fd_is_console(rvvm_userland_t* ctx, int fd)
{
    return userland_fd_tracked(ctx, fd) && ctx->fds[fd].backend == FD_BACKEND_CONSOLE;
}

/* Read-readiness of the virtual console. Its input lives in the cooked ring -
 * the stdin pump feeds that, not the host's stdin handle - so poll()/select()
 * must answer from here: asked of the host fd, the console reads as a
 * permanently empty pipe (the pump has long consumed whatever was there),
 * which is exactly how a guest waiting on poll for queued bytes starves. */
static bool userland_console_ready(rvvm_userland_t* ctx)
{
    return ctx->tty_cooked_len > 0 || ctx->tty_eof_pending || ctx->tty_in_eof;
}

/* The host fd a guest fd rides on. Every syscall that consumes a descriptor
 * goes through here: a fork() is served in-process, so several guest processes
 * share the host's fd table and cannot all own host fd 1.
 *
 * A negative fd is one of the guest ABI's markers (AT_FDCWD) rather than a
 * descriptor, and passes through untouched. So does an untracked one - the
 * console (0/1/2), a synthetic asset fd, any number past the table - which
 * still means "the host fd of the same number". */
static int userland_fd_host(rvvm_userland_t* ctx, int fd)
{
    if (userland_fd_tracked(ctx, fd)) {
        /* The number is the slot's alone (see "host numbers are private"):
         * while the slot lives, nothing else can release or recycle it, so a
         * plain lookup is the whole answer. */
        return ctx->fds[fd].fd;
    }
    return fd;
}

/* Is @fd served by this userland rather than by a host descriptor: a pty end, a
 * /dev entry, or the run's console (which is the virtual TTY, not the host's own
 * stdin/stdout)? Those are the descriptors F_GETFL is answered for here, and
 * O_NONBLOCK is honoured for - the host is not the one that would block. */
static bool userland_fd_serves_own(rvvm_userland_t* ctx, int fd)
{
    struct userland_pty* pty = NULL;
    bool                 master = false;
    int                  dev = -1;
    int                  hfd = userland_fd_host(ctx, fd);

    if (userland_pty_by_fd(hfd, &pty, &master) || userland_dev_by_fd(hfd, &dev) ||
        userland_proc_is_fd(hfd) || userland_eventfd_is_fd(hfd) ||
        win_socket_is_fd(hfd)) {
        /* A Windows socket anchor is a host socket, but its number lives far
         * above the CRT's fd range: handing F_SETFL to host fcntl() answers
         * EBADF (see userland_connect_interruptible), which is what c-ares saw
         * when it tried to make its UDP resolver socket non-blocking - it gave
         * up with "Could not contact DNS servers". The guest flag word is the
         * one that matters here; the host side is steered separately. */
        return true;
    }
    /* A console is served here whatever number it is on. */
    return userland_fd_is_console(ctx, fd);
}

/* Apply O_NONBLOCK to the host socket behind @host_fd.
 *
 * A socket anchor's number lives far above the CRT's fd range, so host fcntl()
 * answers EBADF and the socket keeps the blocking default it was created with -
 * while the guest's own flag word says O_NONBLOCK, which is what the read path
 * consults. The guest then expects EAGAIN and the host call parks instead: curl
 * creates its sockets with SOCK_NONBLOCK, so its cleanup read() on a finished
 * connection could never come back. */
static void userland_socket_set_nonblock(int host_fd, bool on)
{
    if (win_socket_is_fd(host_fd)) {
        win_socket_set_nonblock(host_fd, on ? 1 : 0);
        return;
    }
    int flags = fcntl(host_fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(host_fd, F_SETFL, on ? (flags | UAPI_O_NONBLOCK)
                                   : (flags & ~UAPI_O_NONBLOCK));
    }
}

/* The guest's open-file flag word for a descriptor (see rvvm_fd_entry_t::flags):
 * what F_GETFL answers, and where the read path reads O_NONBLOCK from for the
 * descriptors this userland serves itself. */
static uint32_t userland_fd_flags(rvvm_userland_t* ctx, int fd)
{
    return userland_fd_tracked(ctx, fd) ? ctx->fds[fd].flags : 0;
}

static void userland_fd_set_flags(rvvm_userland_t* ctx, int fd, uint32_t flags)
{
    if (userland_fd_tracked(ctx, fd)) {
        userland_fds_write(ctx, fd, true, ctx->fds[fd].fd, ctx->fds[fd].cloexec,
                           ctx->fds[fd].backend, flags, "setfl");
    }
}

/* May a read on @fd wait for data? False when the guest asked for O_NONBLOCK on
 * a descriptor this userland serves: the read is served here, so the host's own
 * per-fd flag could not answer it (and on win32 it cannot be set at all). */
static bool userland_fd_read_blocks(rvvm_userland_t* ctx, int fd)
{
    return (userland_fd_flags(ctx, fd) & UAPI_O_NONBLOCK) == 0;
}

/* May a write on @fd wait for room? The same question, and the same answer: the
 * rings behind a pty are the descriptors this userland serves that can be full,
 * and the guest's O_NONBLOCK is what decides whether the write parks. */
static bool userland_fd_write_blocks(rvvm_userland_t* ctx, int fd)
{
    return (userland_fd_flags(ctx, fd) & UAPI_O_NONBLOCK) == 0;
}

/* Wait for a blocking read on the host descriptor behind guest @fd to become
 * ready, in short slices, and give up with EINTR when a signal is pending.
 *
 * Why this exists: a host recv() on a win32 socket anchor blocks inside the
 * emulator, and the emulator's own signal delivery only sets ctx->sig_pending
 * and wakes the *console* read (user_tty_read). Nothing would ever bring a
 * guest parked there back to the delivery boundary, so ^C - or a kill(2) from
 * another session - could not end it: the shell never regained the terminal.
 * A TLS handshake against a peer that stops answering is exactly that state
 * (observed with apk fetching over a dead proxy).
 *
 * Slicing rather than an event: it needs nothing from the descriptor that a
 * readiness probe does not already give, and 50 ms of latency on ^C is not
 * worth a second wake-up path to maintain. Every other host descriptor answers
 * its readiness immediately, so the callers only pay for this on a socket.
 *
 * Returns 0 when the read may proceed, -EINTR when the guest has a signal to
 * deliver (or its thread was ended). */
/* Is the host descriptor behind a guest fd a socket? On win32 every guest socket
 * is an anchor (win_socket_is_fd); elsewhere it is an ordinary host socket, which
 * fstat() names. */
static bool userland_host_fd_is_socket(int host_fd)
{
    if (host_fd < 0) {
        return false;
    }
#if defined(_WIN32)
    return win_socket_is_fd(host_fd) != 0;
#else
    struct stat st;
    return fstat(host_fd, &st) == 0 && S_ISSOCK(st.st_mode);
#endif
}

/* Wait for @host_fd to be ready for @events in 50 ms slices, so that the guest
 * thread parked on it can leave when it is asked to.
 *
 * This is the shared half of every host call that can park a thread inside the
 * emulator: read(2)/recv(2)/accept(2) (POLLIN), write(2)/send(2) (POLLOUT) and
 * connect(2) (POLLOUT - completion). Two reasons to slice:
 *
 *   - a signal must end the wait (ctx->sig_pending), so ^C and kill(2) reach a
 *     thread parked on a socket - the shell that started the process has to get
 *     its terminal back;
 *   - a torn-down address space must not be kept alive by a parked thread. The
 *     teardown marks every thread finished and destroys the space only once they
 *     are all gone (userland_threads_gone()); a thread inside a host call cannot
 *     be reached by riscv_hart_queue_pause(), and the space would be leaked with
 *     "fork: child threads linger".
 *
 * Returns 1 ready, 0 timeout, -1 the thread is ending (caller answers -EINTR),
 * -2 the probe failed (caller lets the real call report it). */
#define USERLAND_HOST_WAIT_SLICE_MS 50

static void userland_wait_note(const char* note)
{
    if (current_user_thread) {
        current_user_thread->wait_note = note;
    }
}

static int userland_wait_host_fd(rvvm_userland_t* ctx, int host_fd, short events, int timeout_ms)
{
    /* Escape hatch for bisecting a guest that a sliced wait upsets: the same
     * shape as RVVM_USER_NO_THREADS. */
    static int disabled = -1;
    if (disabled < 0) {
        disabled = getenv("RVVM_NO_SOCK_WAIT") != NULL;
    }
    if (disabled || host_fd < 0) {
        return 0;
    }

    int waited = 0;
    for (;;) {
        if (atomic_load_uint32(&ctx->sig_pending) || userland_thread_finished()) {
            return -1;
        }
        int rc;
#if defined(_WIN32)
        rc = win_socket_is_fd(host_fd)
           ? win_socket_wait(host_fd, events, USERLAND_HOST_WAIT_SLICE_MS)
           : 0;
#else
        struct pollfd pfd;
        pfd.fd      = host_fd;
        pfd.events  = events;
        pfd.revents = 0;
        rc = poll(&pfd, 1, USERLAND_HOST_WAIT_SLICE_MS);
        if (rc > 0 && !(pfd.revents & events)) {
            rc = 1;   /* ready in some way: let the call report the details */
        }
#endif
        if (rc > 0) {
            return 1;
        }
        if (rc < 0) {
            return -2;
        }
        waited += USERLAND_HOST_WAIT_SLICE_MS;
        if (timeout_ms > 0 && waited >= timeout_ms) {
            return 0;
        }
    }
}

static int userland_wait_socket_readable(rvvm_userland_t* ctx, int fd, int host_fd)
{
    if (!userland_fd_read_blocks(ctx, fd) || !userland_host_fd_is_socket(host_fd)) {
        /* Non-blocking guest descriptor, or not a socket: the host call either
         * does not block or returns at once, so there is nothing to slice. */
        return 0;
    }
    userland_wait_note("socket read/accept");
    int rc = userland_wait_host_fd(ctx, host_fd, POLLIN, 0);
    userland_wait_note(NULL);
    if (rc < 0) {
        /* The thread is going away: EINTR. A probe failure (-2) is left to the
         * read itself, which reports the real errno. */
        return rc == -1 ? -UAPI_EINTR : 0;
    }
    return 0;
}

/* connect(2) with a sliced wait.
 *
 * A blocking host connect() parks for the host's TCP timeout - tens of seconds
 * on win32 - and, like a parked recv(), cannot be interrupted by a teardown or a
 * signal. Do the connect in non-blocking mode and wait for writability in
 * slices; SO_ERROR says how it went. The guest's own blocking mode is restored
 * on the way out. */
static int userland_connect_interruptible(rvvm_userland_t* ctx, int host_fd,
                                          const void* sa, socklen_t len,
                                          bool may_block, const char* note)
{
    int  old_flags = 0, rc;
    bool restore_winsock = false, restore_fcntl = false;

    if (!may_block || !userland_host_fd_is_socket(host_fd)) {
        return connect(host_fd, sa, len);
    }

    /* Two ways to make the socket non-blocking for the duration: a win32 anchor
     * is not a descriptor the shim's fcntl() can steer (anchor numbers start at
     * WSOCK_ANCHOR_BASE, far above SHIM_FD_MAX, so F_GETFL answers EBADF), while
     * everywhere else the host fd is a real one and fcntl() is the way.
     *
     * A failed attempt at either means "ask for nothing": the plain blocking
     * connect() is what the guest had before. What must never happen is leaving
     * the attempt's errno behind - the caller reports it, and a connect() that
     * failed with ENOENT was reported as EBADF because the F_GETFL probe set it,
     * which is how an ssh session came to be refused. */
#if defined(_WIN32)
    if (win_socket_is_fd(host_fd)) {
        if (win_socket_set_nonblock(host_fd, 1) < 0) {
            return connect(host_fd, sa, len);
        }
        restore_winsock = true;
    }
#endif
    if (!restore_winsock) {
        old_flags = fcntl(host_fd, F_GETFL, 0);
        if (old_flags < 0 || fcntl(host_fd, F_SETFL, old_flags | UAPI_O_NONBLOCK) < 0) {
            return connect(host_fd, sa, len);
        }
        restore_fcntl = true;
    }
    userland_wait_note(note);

    rc = connect(host_fd, sa, len);
    if (rc < 0 && (errno == EINPROGRESS || errno == EWOULDBLOCK || errno == EALREADY)) {
        for (;;) {
            int w = userland_wait_host_fd(ctx, host_fd, POLLOUT, 0);
            if (w == 0) {
                errno = ETIMEDOUT;
                rc = -1;
                break;
            }
            if (w == -1) {
                errno = EINTR;
                rc = -1;
                break;
            }
            if (w == -2) {
                /* Let the socket report its own state. */
                rc = 0;
                break;
            }
            {
                int so_err = 0;
                socklen_t so_len = sizeof so_err;
                if (getsockopt(host_fd, SOL_SOCKET, SO_ERROR, &so_err, &so_len) < 0) {
                    rc = -1;
                    break;
                }
                if (so_err) {
                    errno = so_err;
                    rc = -1;
                } else {
                    rc = 0;
                }
                break;
            }
        }
    }

    userland_wait_note(NULL);
    /* Restoring the mode must not rewrite the verdict: these calls set errno on
     * the way, and the caller reports whatever errno says when rc < 0. */
    {
        int saved = errno;
#if defined(_WIN32)
        if (restore_winsock) {
            win_socket_set_nonblock(host_fd, 0);
        }
#endif
        if (restore_fcntl) {
            fcntl(host_fd, F_SETFL, old_flags);
        }
        errno = saved;
    }
    return rc;
}

/* close(2) for a tracked descriptor. Returns false when it is not one of ours,
 * so the caller falls back to the host close (and its error reporting).
 *
 * A slot riding on an emulator object rather than a host descriptor (a pty end)
 * is released here instead of being closed - there is no host fd behind it.
 *
 * A slot inherited without a copy of its own (see userland_fd_table_inherit) is
 * dropped without the host close: the host fd is the parent's as well. */
/* Name a slot free; see userland_fd_set_path below. */
static char* userland_fd_path_copy(const char* path);

/* The name a descriptor opened as openat(@dirfd, @path) should be recorded
 * under.
 *
 * /proc/<pid>/fd/<n> has to answer with a path the reader can open, so a
 * relative name is not an answer at all: apk holds the root descriptor and
 * opens everything under it, and recorded the way this first was, its own files
 * came back named "var/cache/apk" rather than "/var/cache/apk" - which it then
 * used to build a destination that does not exist, and reported the failure
 * against that.
 *
 * The dirfd's own name is absolute, because it was resolved the same way when it
 * was recorded, so one join settles it. A dirfd whose name is not absolute (an
 * emulator-owned object, a descriptor from before this layer named it) falls back
 * to the cwd: still absolute, which is what matters. */
static void userland_fd_name_for(char* out, size_t size, int dirfd, const char* path)
{
    const char* base = NULL;

    if (path && path[0] == '/') {
        rvvm_strlcpy(out, path, size);
        return;
    }
    if (dirfd != UAPI_AT_FDCWD && dirfd >= 0 && dirfd < USERLAND_FD_TABLE_MAX &&
        uctx()->fds[dirfd].used && uctx()->fds[dirfd].path &&
        uctx()->fds[dirfd].path[0] == '/') {
        base = uctx()->fds[dirfd].path;
    }
    if (!guest_path_resolve_from(out, size, base, path ? path : "")) {
        /* Too long to fold, or too many segments. The relative name is worse than
         * useless here, so there is no good answer; keeping the input at least
         * says what was asked for. */
        rvvm_strlcpy(out, path ? path : "", size);
    }
}

/* A slot's own copy of a path. NULL in, NULL out: a descriptor that names no
 * file keeps saying so rather than being given an empty name, which
 * /proc/<pid>/fd/<n> would then have to report as a real one. */
static char* userland_fd_path_copy(const char* path)
{
    size_t len;
    char*  copy;

    if (!path) {
        return NULL;
    }
    len  = strlen(path) + 1;
    copy = safe_malloc(len);
    memcpy(copy, path, len);
    return copy;
}

/* Name the file behind @fd, replacing any name it had. The slot owns the copy. */
static void userland_fd_set_path(rvvm_userland_t* ctx, int fd, const char* path)
{
    char* copy;

    if (!userland_fd_tracked(ctx, fd)) {
        return;
    }
    copy                = userland_fd_path_copy(path);
    RVVM_TRC(RVVM_TRC_FD, "fd_name pid=%u fd=%d path=%s",
             (unsigned)ctx->pid, fd, path ? path : "(none)");
    safe_free(ctx->fds[fd].path);
    ctx->fds[fd].path    = copy;
}

/* ============================================================
 * Memory filesystem descriptors, the table itself
 *
 * Lookup and allocation are by the synthetic number, the way the asset and
 * procfs tables are, because a number is all a syscall is handed back. The
 * difference is what an entry holds: a pin on its inode and a reference on the
 * storage, both given back exactly once, here.
 * ============================================================ */

/* Whether @fd is one of ours by its number alone - the range check the install
 * path needs, before there is a slot to look up. */
static bool memfs_fd_number(int fd)
{
    return fd >= RVVM_MEMFS_FD_BASE &&
           (uint32_t)(fd - RVVM_MEMFS_FD_BASE) < RVVM_MEMFS_FD_MAX;
}

static rvvm_memfs_fd_t* memfs_fd_lookup(rvvm_userland_t* ctx, int fd)
{
    size_t i;
    if (!ctx || !memfs_fd_number(fd)) {
        return NULL;
    }
    for (i = 0; i < RVVM_MEMFS_FD_MAX; i++) {
        if (ctx->memfs_fds[i].fd == fd) {
            return &ctx->memfs_fds[i];
        }
    }
    return NULL;
}

/* A free slot with its number filled in; the caller fills the rest and installs
 * it. NULL when every RVVM_MEMFS_FD_MAX slot is taken. */
static rvvm_memfs_fd_t* memfs_fd_alloc(rvvm_userland_t* ctx)
{
    size_t i;
    if (!ctx) {
        return NULL;
    }
    for (i = 0; i < RVVM_MEMFS_FD_MAX; i++) {
        if (ctx->memfs_fds[i].fd == 0) {
            memset(&ctx->memfs_fds[i], 0, sizeof(ctx->memfs_fds[i]));
            ctx->memfs_fds[i].fd = RVVM_MEMFS_FD_BASE + (int)i;
            return &ctx->memfs_fds[i];
        }
    }
    return NULL;
}

/* Give back what a slot holds: the pin on the inode, then the reference on the
 * storage, then the slot. Called from close(), from the run-end sweep, and
 * wherever a half-built descriptor has to be undone. */
static void memfs_fd_release(rvvm_memfs_fd_t* d)
{
    if (!d || d->fd == 0) {
        return;
    }
    rvvm_memfs_unpin(d->fs, d->ino);
    rvvm_memfs_free(d->fs);   /* drops this descriptor's reference */
    memset(d, 0, sizeof(*d));
}

/* The memfs descriptor a guest fd names, or NULL when it is not one of ours. */
static rvvm_memfs_fd_t* memfs_fd_for_guest(rvvm_userland_t* ctx, int guest_fd)
{
    return memfs_fd_lookup(ctx, userland_fd_host(ctx, guest_fd));
}

/* ------------------------------------------------------------------ *
 * POSIX record locks (fcntl F_SETLK/F_SETLKW/F_GETLK)                *
 *                                                                    *
 * SQLite's unix VFS takes byte-range locks on the database file.      *
 * Passing the guest's struct flock to the host is not an option: the  *
 * pointer is a guest address, and on Windows there is no fcntl at     *
 * all. More importantly, POSIX locks are owned by the *process*, not  *
 * by the host fd; every guest process here shares one host process,   *
 * so host locks would make all guests look like the same owner.       *
 *                                                                    *
 * The table is therefore emulator-owned: (owner context, file        *
 * identity, byte range, type). It is global because fork()ed address  *
 * spaces and their threads must contend with each other; the owner is *
 * the address-space pointer, not the host pid. A lock is released by  *
 * closing *any* descriptor for that file (POSIX), by process exit, or *
 * by an explicit F_UNLCK.                                            *
 * ------------------------------------------------------------------ */
#define RVVM_FD_LOCK_MAX 512

typedef struct {
    bool           used;
    const void*    owner;   /* rvvm_userland_t*: a process, not an fd */
    uint32_t       pid;     /* reported by F_GETLK                      */
    uint64_t       dev;
    uint64_t       ino;
    int64_t        start;   /* inclusive */
    int64_t        end;     /* exclusive; len 0 is INT64_MAX           */
    int16_t        type;    /* UAPI_F_RDLCK / UAPI_F_WRLCK             */
} fd_lock_t;

static fd_lock_t  fd_locks[RVVM_FD_LOCK_MAX];
static spinlock_t fd_lock_lock = RVVM_LOCK_INIT;

/* The file a lock belongs to. A host file uses its host (dev, ino); a tmpfs
 * file uses the memory filesystem's synthetic dev plus the inode, with the
 * top bit set so the two ranges cannot collide. @size and @cur are for
 * SEEK_END / SEEK_CUR. */
static bool fd_lock_file_info(rvvm_userland_t* ctx, int host_fd,
                              uint64_t* dev, uint64_t* ino,
                              uint64_t* size, uint64_t* cur)
{
    rvvm_memfs_fd_t* md = memfs_fd_lookup(ctx, host_fd);
    if (md) {
        rvvm_memfs_info_t info;
        if (rvvm_memfs_stat_ino(md->fs, md->ino, &info) != RVVM_MEMFS_OK ||
            info.kind != RVVM_MEMFS_REG) {
            return false;
        }
        *dev = 0x8000000000000000ULL | (uint64_t)rvvm_memfs_dev(md->fs);
        *ino = (uint64_t)md->ino;
        *size = info.size;
        *cur = md->off;
        return true;
    }
    if (host_fd < 0) {
        return false;
    }
#if defined(_WIN32)
    /* Only a disk file can carry a record lock, and the CRT is not a safe way
     * to ask what a handle is: _fstat64() answers a pipe's size through
     * PeekNamedPipe(), which can wait on a synchronous pipe. This runs on every
     * close and every fcntl, so a close() that happened to pick a pipe would
     * never return - the sshd session path closes inherited pipes while it
     * sets a child up, and that is exactly where a whole session wedged.
     * GetFileType() is the cheap, non-blocking question; NUL, pty and socket
     * numbers are not CRT descriptors and fail it too. */
    {
        intptr_t handle = _get_osfhandle(host_fd);
        if (handle == (intptr_t)-1 ||
            GetFileType((HANDLE)handle) != FILE_TYPE_DISK) {
            return false;
        }
    }
#endif
    {
        struct stat st;
        off_t       pos;
        if (fstat(host_fd, &st) != 0 || !S_ISREG(st.st_mode)) {
            return false;
        }
        *dev = (uint64_t)st.st_dev;
        *ino = (uint64_t)st.st_ino;
        *size = (uint64_t)st.st_size;
        pos = lseek(host_fd, 0, SEEK_CUR);
        *cur = pos >= 0 ? (uint64_t)pos : 0;
        return true;
    }
}

static bool fd_lock_range(const struct uapi_flock* fl, uint64_t size,
                          uint64_t cur, int64_t* out_start, int64_t* out_end)
{
    int64_t start = fl->l_start;
    int64_t len = fl->l_len;

    if (size > (uint64_t)INT64_MAX) {
        size = (uint64_t)INT64_MAX;
    }
    if (cur > (uint64_t)INT64_MAX) {
        cur = (uint64_t)INT64_MAX;
    }
    if (fl->l_whence == SEEK_CUR) {
        if (start > INT64_MAX - (int64_t)cur) {
            return false;
        }
        start += (int64_t)cur;
    } else if (fl->l_whence == SEEK_END) {
        if (start > INT64_MAX - (int64_t)size) {
            return false;
        }
        start += (int64_t)size;
    } else if (fl->l_whence != SEEK_SET) {
        return false;
    }
    if (len < 0) {
        if (len == INT64_MIN || start < INT64_MIN - len) {
            return false;   /* -INT64_MIN has no positive int64_t */
        }
        start += len;
        len = -len;
    }
    if (start < 0) {
        return false;
    }
    *out_start = start;
    if (len == 0 || len > INT64_MAX - start) {
        *out_end = INT64_MAX;
    } else {
        *out_end = start + len;
    }
    return *out_end > *out_start;
}

/* Caller holds fd_lock_lock. */
static bool fd_lock_conflict_locked(const void* owner, uint64_t dev,
                                    uint64_t ino, int64_t start, int64_t end,
                                    int16_t type, fd_lock_t* out)
{
    for (int i = 0; i < RVVM_FD_LOCK_MAX; i++) {
        const fd_lock_t* l = &fd_locks[i];
        if (!l->used || l->owner == owner || l->dev != dev || l->ino != ino) {
            continue;
        }
        if (l->end <= start || end <= l->start) {
            continue;
        }
        /* Read locks do not conflict with each other; everything else does. */
        if (type == UAPI_F_RDLCK && l->type == UAPI_F_RDLCK) {
            continue;
        }
        if (out) {
            *out = *l;
        }
        return true;
    }
    return false;
}

/* Caller holds fd_lock_lock. */
static fd_lock_t* fd_lock_free_slot(void)
{
    for (int i = 0; i < RVVM_FD_LOCK_MAX; i++) {
        if (!fd_locks[i].used) {
            return &fd_locks[i];
        }
    }
    return NULL;
}

/* Replace @owner's locks over [start,end) with @type. F_UNLCK only trims.
 * Caller holds fd_lock_lock; the free-slot count was checked by the caller. */
static void fd_lock_apply_locked(rvvm_userland_t* ctx, uint64_t dev,
                                 uint64_t ino, int64_t start, int64_t end,
                                 int16_t type)
{
    for (int i = 0; i < RVVM_FD_LOCK_MAX; i++) {
        fd_lock_t* l = &fd_locks[i];
        if (!l->used || l->owner != ctx || l->dev != dev || l->ino != ino) {
            continue;
        }
        if (l->end <= start || end <= l->start) {
            continue;
        }
        if (l->start < start && l->end > end) {
            /* The new range is in the middle: keep the left part, move the
             * right part to a free slot. The caller guaranteed one. */
            fd_lock_t* right = fd_lock_free_slot();
            if (right) {
                *right = *l;
                right->start = end;
                l->end = start;
            }
        } else if (l->start < start) {
            l->end = start;
        } else if (l->end > end) {
            l->start = end;
        } else {
            l->used = false;
        }
    }
    if (type != UAPI_F_UNLCK) {
        fd_lock_t* l = fd_lock_free_slot();
        if (l) {
            memset(l, 0, sizeof(*l));
            l->used = true;
            l->owner = ctx;
            l->pid = ctx->pid;
            l->dev = dev;
            l->ino = ino;
            l->start = start;
            l->end = end;
            l->type = type;
        }
    }
}

/* Four-lock table entry count check before fd_lock_apply_locked() modifies
 * anything: a split needs one slot and a new lock needs another. */
static int fd_lock_slots_needed_locked(rvvm_userland_t* ctx, uint64_t dev,
                                       uint64_t ino, int64_t start, int64_t end,
                                       int16_t type)
{
    int need = type != UAPI_F_UNLCK;
    for (int i = 0; i < RVVM_FD_LOCK_MAX; i++) {
        const fd_lock_t* l = &fd_locks[i];
        if (l->used && l->owner == ctx && l->dev == dev && l->ino == ino &&
            l->start < end && start < l->end &&
            l->start < start && l->end > end) {
            need++;
        }
    }
    return need;
}

static void fd_lock_release_file(rvvm_userland_t* ctx, int host_fd)
{
    uint64_t dev, ino, size, cur;
    int      released = 0;

    if (!ctx || !fd_lock_file_info(ctx, host_fd, &dev, &ino, &size, &cur)) {
        return;
    }
    spin_lock(&fd_lock_lock);
    for (int i = 0; i < RVVM_FD_LOCK_MAX; i++) {
        fd_lock_t* l = &fd_locks[i];
        if (l->used && l->owner == ctx && l->dev == dev && l->ino == ino) {
            l->used = false;
            released++;
        }
    }
    spin_unlock(&fd_lock_lock);
    RVVM_TRC(RVVM_TRC_FD, "fcntl_lock release_file pid=%u dev=%llx ino=%llx n=%d",
             (unsigned)ctx->pid, (unsigned long long)dev,
             (unsigned long long)ino, released);
}

static void fd_lock_release_owner(rvvm_userland_t* ctx)
{
    int released = 0;

    if (!ctx) {
        return;
    }
    spin_lock(&fd_lock_lock);
    for (int i = 0; i < RVVM_FD_LOCK_MAX; i++) {
        if (fd_locks[i].used && fd_locks[i].owner == ctx) {
            fd_locks[i].used = false;
            released++;
        }
    }
    spin_unlock(&fd_lock_lock);
    if (released) {
        RVVM_TRC(RVVM_TRC_FD, "fcntl_lock release_owner pid=%u n=%d",
                 (unsigned)ctx->pid, released);
    }
}

/* The fcntl(2) record-lock commands. @guest_ptr is the guest's struct flock. */
static rvvm_addr_t rvvm_sys_fcntl_lock(rvvm_userland_t* ctx, int guest_fd,
                                       unsigned long cmd, rvvm_addr_t guest_ptr)
{
    struct uapi_flock fl;
    uint64_t          dev, ino, size, cur;
    int64_t           start, end;
    int               host_fd;
    int               acc;

    if (!userland_fd_tracked(ctx, guest_fd)) {
        return -UAPI_EBADF;
    }
    host_fd = userland_fd_host(ctx, guest_fd);
    if (!fd_lock_file_info(ctx, host_fd, &dev, &ino, &size, &cur)) {
        return -UAPI_EINVAL;
    }

    if (cmd == UAPI_F_GETLK) {
        struct uapi_flock* out = to_ptr_sz_wr(guest_ptr, sizeof(*out));
        if (!out) {
            return -UAPI_EFAULT;
        }
        fl = *out;
        if (fl.l_type != UAPI_F_RDLCK && fl.l_type != UAPI_F_WRLCK) {
            return -UAPI_EINVAL;
        }
        if (!fd_lock_range(&fl, size, cur, &start, &end)) {
            return -UAPI_EINVAL;
        }
        RVVM_TRC(RVVM_TRC_FD, "fcntl_lock getlk pid=%u fd=%d type=%d "
                 "start=%lld end=%lld", (unsigned)ctx->pid, guest_fd,
                 (int)fl.l_type, (long long)start, (long long)end);
        spin_lock(&fd_lock_lock);
        {
            fd_lock_t conflict;
            if (fd_lock_conflict_locked(ctx, dev, ino, start, end, fl.l_type,
                                        &conflict)) {
                fl.l_type   = conflict.type;
                fl.l_whence = SEEK_SET;
                fl.l_start  = conflict.start;
                fl.l_len    = conflict.end == INT64_MAX
                            ? 0 : conflict.end - conflict.start;
                fl.l_pid    = (int32_t)conflict.pid;
            } else {
                fl.l_type   = UAPI_F_UNLCK;
                fl.l_whence = SEEK_SET;
                fl.l_start  = 0;
                fl.l_len    = 0;
                fl.l_pid    = 0;
            }
        }
        spin_unlock(&fd_lock_lock);
        RVVM_TRC(RVVM_TRC_FD, "fcntl_lock getlk -> type=%d pid=%d "
                 "start=%lld len=%lld", (int)fl.l_type, (int)fl.l_pid,
                 (long long)fl.l_start, (long long)fl.l_len);
        *out = fl;
        return 0;
    }

    if (cmd != UAPI_F_SETLK && cmd != UAPI_F_SETLKW) {
        return -UAPI_EINVAL;
    }
    {
        const struct uapi_flock* in = to_ptr_sz(guest_ptr, sizeof(*in));
        if (!in) {
            return -UAPI_EFAULT;
        }
        fl = *in;
    }
    if (fl.l_type != UAPI_F_RDLCK && fl.l_type != UAPI_F_WRLCK &&
        fl.l_type != UAPI_F_UNLCK) {
        return -UAPI_EINVAL;
    }
    acc = (int)(userland_fd_flags(ctx, guest_fd) & UAPI_O_ACCMODE);
    if (fl.l_type == UAPI_F_RDLCK && acc == UAPI_O_WRONLY) {
        return -UAPI_EBADF;
    }
    if (fl.l_type == UAPI_F_WRLCK && acc == UAPI_O_RDONLY) {
        return -UAPI_EBADF;
    }
    if (!fd_lock_range(&fl, size, cur, &start, &end)) {
        return -UAPI_EINVAL;
    }
    RVVM_TRC(RVVM_TRC_FD, "fcntl_lock %s pid=%u fd=%d type=%d "
             "start=%lld end=%lld",
             cmd == UAPI_F_SETLKW ? "setlkw" : "setlk", (unsigned)ctx->pid,
             guest_fd, (int)fl.l_type, (long long)start, (long long)end);

    for (;;) {
        fd_lock_t conflict;
        int       need;
        spin_lock(&fd_lock_lock);
        if (!fd_lock_conflict_locked(ctx, dev, ino, start, end, fl.l_type,
                                     &conflict)) {
            need = fd_lock_slots_needed_locked(ctx, dev, ino, start, end,
                                               fl.l_type);
            if (need > 0) {
                int free_slots = 0;
                for (int i = 0; i < RVVM_FD_LOCK_MAX; i++) {
                    if (!fd_locks[i].used) {
                        free_slots++;
                    }
                }
                if (free_slots < need) {
                    spin_unlock(&fd_lock_lock);
                    return -UAPI_ENOLCK;
                }
            }
            fd_lock_apply_locked(ctx, dev, ino, start, end, fl.l_type);
            spin_unlock(&fd_lock_lock);
            RVVM_TRC(RVVM_TRC_FD, "fcntl_lock %s -> ok",
                     cmd == UAPI_F_SETLKW ? "setlkw" : "setlk");
            return 0;
        }
        spin_unlock(&fd_lock_lock);
        if (cmd == UAPI_F_SETLK) {
            RVVM_TRC(RVVM_TRC_FD, "fcntl_lock setlk -> busy (owner pid %u)",
                     (unsigned)conflict.pid);
            return -UAPI_EAGAIN;
        }
        if (atomic_load_uint32(&ctx->sig_pending) ||
            userland_thread_finished()) {
            RVVM_TRC(RVVM_TRC_FD, "fcntl_lock setlkw -> EINTR");
            return -UAPI_EINTR;
        }
        RVVM_TRC(RVVM_TRC_FD, "fcntl_lock setlkw waiting (owner pid %u)",
                 (unsigned)conflict.pid);
        sleep_ms(10);
    }
}

/* @abs - a guest-absolute path - turned into the mount-relative key the memory
 * filesystem uses, whose root is the mount point. @mount->path is a prefix of
 * @abs by construction (the caller resolved it), and the mount's own root is
 * spelled "/" and not "". */
static void memfs_rel_path(char* out, size_t size, const rvvm_mount_t* mount, const char* abs)
{
    size_t plen = rvvm_strlen(mount->path);
    if (mount->path[0] == '/' && mount->path[1] == '\0') {
        rvvm_strlcpy(out, abs, size);
    } else if (abs[plen] == '\0') {
        rvvm_strlcpy(out, "/", size);
    } else {
        rvvm_strlcpy(out, abs + plen, size);
    }
}

/* What stat() reports for an inode of a memory filesystem, in the host form the
 * rest of the stat path converts from. The device is the filesystem's own
 * number: a df matches a mount by device, and two filesystems sharing one would
 * have every tool name the first row in the table rather than the right one. */
static void memfs_info_to_stat(rvvm_memfs_t* fs, const rvvm_memfs_info_t* info, struct stat* st)
{
    memset(st, 0, sizeof(*st));
    st->st_mode  = (info->kind == RVVM_MEMFS_DIR) ? S_IFDIR
                 : (info->kind == RVVM_MEMFS_LNK) ? S_IFLNK : S_IFREG;
    st->st_mode |= (mode_t)(info->mode & 07777);
    st->st_nlink = (unsigned)info->nlink;
    st->st_size  = (off_t)info->size;
    st->st_ino   = (ino_t)info->ino;
    st->st_dev   = (dev_t)rvvm_memfs_dev(fs);
    st->st_atime = st->st_mtime = st->st_ctime = (time_t)info->mtime;
    st->st_uid   = (unsigned)uctx()->fake_uid;
    st->st_gid   = (unsigned)uctx()->fake_gid;
}

/* ============================================================
 * eventfd: one counter a guest writes to and reads from
 *
 * eventfd(2) is the shape a library uses when it needs one descriptor that a
 * writer can poke and a reader can sleep on - c-ares (libcurl's resolver) does
 * exactly that. On a Linux host the syscall is passed straight through (see the
 * dispatch), so this exists for the hosts that have no eventfd of their own:
 * the object is a counter plus a wake event, and read()/write()/poll()/fstat()
 * dispatch on its reserved number range like a pty end or a tmpfs file does.
 *
 * The two semantics worth spelling out, because they are what a caller relies
 * on: a read returns the whole counter and zeroes it (or takes one and
 * decrements, with EFD_SEMAPHORE), and a write adds to it. Both are 8-byte
 * little-endian words and any other size is EINVAL - a guest that writes 4
 * bytes to an eventfd gets an error, not half a poke.
 * ============================================================ */
#define RVVM_EVENTFD_BASE 0x7F000000   /* far above any host fd */
#define RVVM_EVENTFD_MAX  64

typedef struct {
    int          fd;         /* RVVM_EVENTFD_BASE + slot; 0 = free             */
    uint32_t     refs;       /* slots reaching it: the fd table's, one per dup */
    uint64_t     counter;
    bool         semaphore;  /* EFD_SEMAPHORE: a read takes 1, not everything  */
    bool         nonblock;   /* EFD_NONBLOCK, as the guest last set it         */
    spinlock_t   lock;
    rvvm_event_t wake;       /* a reader parked with an empty counter          */
} rvvm_eventfd_t;

static rvvm_eventfd_t userland_eventfds[RVVM_EVENTFD_MAX];
static spinlock_t     userland_eventfd_lock = RVVM_LOCK_INIT;

/* Allocated further down; dup(2) and this file's own object kinds share it. */
static int userland_fd_slot_alloc(rvvm_userland_t* ctx, int min_fd);

static bool userland_eventfd_is_fd(int fd)
{
    return fd >= RVVM_EVENTFD_BASE &&
           (uint32_t)(fd - RVVM_EVENTFD_BASE) < RVVM_EVENTFD_MAX;
}

static rvvm_eventfd_t* userland_eventfd_lookup(int fd)
{
    rvvm_eventfd_t* e;
    if (!userland_eventfd_is_fd(fd)) {
        return NULL;
    }
    e = &userland_eventfds[fd - RVVM_EVENTFD_BASE];
    /* The slot is a number, not a promise: a closed one is free again. */
    return e->fd ? e : NULL;
}

static void userland_eventfd_ref(int fd)
{
    rvvm_eventfd_t* e = userland_eventfd_lookup(fd);
    if (!e) {
        return;
    }
    spin_lock(&userland_eventfd_lock);
    e->refs++;
    spin_unlock(&userland_eventfd_lock);
}

static void userland_eventfd_release(int fd)
{
    rvvm_eventfd_t* e = userland_eventfd_lookup(fd);
    if (!e) {
        return;
    }
    spin_lock(&userland_eventfd_lock);
    if (e->refs) {
        e->refs--;
    }
    if (!e->refs) {
        /* Last slot gone: the counter goes with it, like the inode of a file
         * nobody holds. The wake event is not torn down - a waiter that was
         * parked on it is already about to see the counter it came for. */
        spin_lock(&e->lock);
        e->counter = 0;
        e->fd      = 0;
        spin_unlock(&e->lock);
    }
    spin_unlock(&userland_eventfd_lock);
}

/* Ready right now: readable once the counter is nonzero, always writable. */
static bool userland_eventfd_ready(int fd, bool write)
{
    rvvm_eventfd_t* e = userland_eventfd_lookup(fd);
    bool            ready;

    if (!e) {
        return false;
    }
    if (write) {
        return true;
    }
    spin_lock(&e->lock);
    ready = e->counter != 0;
    spin_unlock(&e->lock);
    return ready;
}

/* F_SETFL lands here: the table keeps the guest's flag word, and the read path
 * is this object's own, so the two have to be told the same thing. */
static void userland_eventfd_set_nonblock(int fd, bool nonblock)
{
    rvvm_eventfd_t* e = userland_eventfd_lookup(fd);
    if (!e) {
        return;
    }
    spin_lock(&e->lock);
    e->nonblock = nonblock;
    spin_unlock(&e->lock);
    if (!nonblock) {
        /* A reader parked while the descriptor was blocking has to look again. */
        rvvm_event_wake(&e->wake);
    }
}

static int64_t userland_eventfd_read(int fd, void* buf, size_t count, bool block)
{
    rvvm_eventfd_t* e = userland_eventfd_lookup(fd);

    if (!e) {
        return -UAPI_EBADF;
    }
    if (!buf) {
        return -UAPI_EFAULT;
    }
    if (count < sizeof(uint64_t)) {
        return -UAPI_EINVAL;
    }
    for (;;) {
        uint64_t value;
        bool     nonblock;

        spin_lock(&e->lock);
        if (e->counter) {
            if (e->semaphore) {
                value = 1;
                e->counter--;
            } else {
                value = e->counter;
                e->counter = 0;
            }
            spin_unlock(&e->lock);
            memcpy(buf, &value, sizeof(value));
            return (int64_t)sizeof(value);
        }
        nonblock = e->nonblock;
        spin_unlock(&e->lock);

        if (!block || nonblock) {
            return -UAPI_EAGAIN;
        }
        /* A signal or an ended thread has to be able to take this read back:
         * the same rule the pty's parked read follows. */
        if (atomic_load_uint32(&uctx()->sig_pending) || userland_thread_finished()) {
            return -UAPI_EINTR;
        }
        rvvm_event_wait(&e->wake, 5000000ULL);
    }
}

static int64_t userland_eventfd_write(int fd, const void* buf, size_t count)
{
    rvvm_eventfd_t* e = userland_eventfd_lookup(fd);
    uint64_t        value;

    if (!e) {
        return -UAPI_EBADF;
    }
    if (!buf) {
        return -UAPI_EFAULT;
    }
    if (count != sizeof(value)) {
        return -UAPI_EINVAL;
    }
    memcpy(&value, buf, sizeof(value));
    spin_lock(&e->lock);
    /* The counter saturates one short of its type's maximum; a poke that would
     * overflow is refused rather than wrapped, which is what a kernel does. */
    if (value == UINT64_MAX || e->counter > UINT64_MAX - 1 - value) {
        spin_unlock(&e->lock);
        return -UAPI_EINVAL;
    }
    e->counter += value;
    spin_unlock(&e->lock);
    rvvm_event_wake(&e->wake);
    return (int64_t)sizeof(value);
}

/* The synthetic eventfd of @initval with @flags, or a negative UAPI errno. The
 * guest number is an ordinary fd-table slot whose payload is the reserved
 * number above, so read()/write()/poll()/close() dispatch on it like any other
 * object this layer serves. */
static rvvm_addr_t rvvm_sys_eventfd2(uint32_t initval, int32_t flags)
{
    rvvm_userland_t* ctx   = uctx();
    const int32_t    known = UAPI_EFD_SEMAPHORE | UAPI_EFD_NONBLOCK |
                             UAPI_EFD_CLOEXEC;
    rvvm_eventfd_t*  e     = NULL;
    int              slot  = -1;

    if (flags & ~known) {
        return -UAPI_EINVAL;
    }
    spin_lock(&userland_eventfd_lock);
    for (int i = 0; i < RVVM_EVENTFD_MAX; i++) {
        if (!userland_eventfds[i].fd) {
            e    = &userland_eventfds[i];
            slot = i;
            break;
        }
    }
    if (e) {
        e->fd        = RVVM_EVENTFD_BASE + slot;
        e->refs      = 1;   /* the slot filed below */
        e->counter   = initval;
        e->semaphore = (flags & UAPI_EFD_SEMAPHORE) != 0;
        e->nonblock  = (flags & UAPI_EFD_NONBLOCK) != 0;
    }
    spin_unlock(&userland_eventfd_lock);
    if (!e) {
        return -UAPI_ENFILE;
    }

    int guest_fd = userland_fd_slot_alloc(ctx, 0);
    if (guest_fd < 0) {
        userland_eventfd_release(e->fd);
        return -UAPI_EMFILE;
    }
    userland_fds_write(ctx, guest_fd, true, e->fd,
                       (flags & UAPI_EFD_CLOEXEC) != 0, FD_BACKEND_SIM,
                       e->nonblock ? UAPI_O_NONBLOCK : 0, "eventfd");
    ctx->fds[guest_fd].holds_anchor_ref = false;
    return (rvvm_addr_t)guest_fd;
}

static bool userland_fd_close(rvvm_userland_t* ctx, int fd)
{
    if (!userland_fd_tracked(ctx, fd)) {
        return false;
    }
    /* POSIX record locks are per process and released by closing *any*
     * descriptor for that file, not just the descriptor that took the lock.
     * Do this while the host fd is still open and still names the file. A
     * console is an attach, not a guest descriptor over the file behind host
     * stdin/stdout, so closing it does not close such a file. */
    if (ctx->fds[fd].backend != FD_BACKEND_CONSOLE) {
        fd_lock_release_file(ctx, ctx->fds[fd].fd);
    }
    /* Say what is going away, and whose it was, before it goes. A socket's
     * peer is the one thing that survives a fork and an address-recycling
     * allocator, so it is what tells you *which connection* just died - and
     * "the parent dropped the connection it had just accepted" is a bug
     * visible in a single line, where the bare fd_wr[close] below is not. */
    RVVM_TRC(RVVM_TRC_FD, "fd_drop pid=%u fd=%d host=%d", (unsigned)ctx->pid,
             fd, ctx->fds[fd].fd);
    /* The name goes with the slot. The child that inherited a copy of this
     * descriptor holds its own string, and nothing outlives the slot. */
    safe_free(ctx->fds[fd].path);
    ctx->fds[fd].path = NULL;
    if (win_socket_is_fd(ctx->fds[fd].fd)) {
        RVVM_TRC(RVVM_TRC_FD, "fd_drop pid=%u fd=%d host=%d socket peer %s",
                 (unsigned)ctx->pid, fd, ctx->fds[fd].fd,
                 win_socket_peer_str(ctx->fds[fd].fd));
    }
    struct userland_pty* pty = NULL;
    bool master = false;
    if (userland_fd_is_console(ctx, fd)) {
        /* A console is an attach, not a handle: there is nothing of ours behind
         * the number to release, and the host's own stdout is the host's to
         * close. The slot goes; the screen it named keeps being the screen for
         * every other descriptor that is still attached to it. */
    } else if (memfs_fd_number(ctx->fds[fd].fd)) {
        /* A tmpfs descriptor: the pin on its inode and the reference on the
         * storage are given back here, and the slot is freed. The storage can
         * outlive the mount point - another descriptor may still hold it. */
        memfs_fd_release(memfs_fd_lookup(ctx, ctx->fds[fd].fd));
    } else if (userland_pty_by_fd(ctx->fds[fd].fd, &pty, &master)) {
        userland_pty_release(pty, master);
    } else if (userland_proc_is_fd(ctx->fds[fd].fd)) {
        /* A procfs descriptor rides on a generated object, not a host fd: the
         * object is released here rather than closed. */
        userland_proc_fd_release(ctx->fds[fd].fd);
    } else if (userland_eventfd_is_fd(ctx->fds[fd].fd)) {
        /* An eventfd is a counter this layer owns: the slot drops its reference,
         * and the object goes when the last one does. */
        userland_eventfd_release(ctx->fds[fd].fd);
    } else if (!userland_dev_by_fd(ctx->fds[fd].fd, NULL)) {
        /* A device descriptor is just a number: nothing was opened for it. */
        /* Anchor numbers live in their own range (WSOCK_ANCHOR_BASE), so
         * win_socket_is_fd() is a range test now, not the digit-guess it used
         * to be: a plain file's descriptor can no longer be mistaken for an
         * anchor. */
        if (win_socket_is_fd(ctx->fds[fd].fd)) {
            /* A socket anchor: the socket goes now, and the anchor reference
             * this slot holds goes with it. */
            win_socket_close(ctx->fds[fd].fd);
            ctx->fds[fd].holds_anchor_ref = false;
        } else {
            /* The CRT number is closed through the write below, which gives the
             * slot's number back (host_fd_give). It is this slot's own number:
             * no other slot in any address space names it, because a fork dups
             * the number for the child rather than sharing it. */
            if (ctx->fds[fd].holds_anchor_ref) {
                win_socket_anchor_unref(ctx->fds[fd].fd);
                ctx->fds[fd].holds_anchor_ref = false;
            }
        }
    }
    userland_fds_write(ctx, fd, false, ctx->fds[fd].fd, ctx->fds[fd].cloexec,
                       ctx->fds[fd].backend, ctx->fds[fd].flags,
                       "close");
    return true;
}

/* The lowest free slot at or above @min_fd: what dup(2) and F_DUPFD hand out.
 * -1 when the table is full, which the caller answers by handing the host's own
 * number straight through - the same as an untracked descriptor. */
static int userland_fd_slot_alloc(rvvm_userland_t* ctx, int min_fd)
{
    if (!ctx || min_fd < 0 || min_fd >= USERLAND_FD_TABLE_MAX) {
        return -1;
    }
    for (int fd = min_fd; fd < USERLAND_FD_TABLE_MAX; ++fd) {
        if (!ctx->fds[fd].used) {
            return fd;
        }
    }
    return -1;
}

/* Track a descriptor the host just handed out, and answer the number the *guest*
 * will see.
 *
 * The two number spaces are deliberately not the same. The host recycles its
 * descriptors on its own - an anchor allocated for a dup'd socket, a table reset
 * at execve() - and a guest slot that still names one object must never be
 * silently re-pointed at another, which is exactly what filing the host's number
 * as the guest's does: a session server's accepted socket went dead the moment a
 * fork() recycled its host number (the table's only trace was
 * "fd N reused while still tracked"). So the table picks the guest's number, the
 * way it already does for dup(2), and the host descriptor is the payload.
 *
 * Returns the guest fd, or -1 with the host descriptor closed when the table is
 * full (EMFILE, which is what a kernel would report). */
static int userland_fd_add(rvvm_userland_t* ctx, int host_fd, bool cloexec)
{
    int guest_fd = userland_fd_slot_alloc(ctx, 0);
    if (guest_fd < 0) {
        close(host_fd);
        errno = EMFILE;
        return -1;
    }
    userland_fd_install(ctx, guest_fd, host_fd, cloexec);
    return guest_fd;
}

/* The guest errno a memory filesystem result becomes. The module numbers its own
 * codes (see rvvm_memfs_result_t) precisely so that the mapping lives here and
 * not there. */
static int memfs_errno(rvvm_memfs_result_t rc)
{
    switch (rc) {
        case RVVM_MEMFS_OK:        return 0;
        case RVVM_MEMFS_ENOENT:    return UAPI_ENOENT;
        case RVVM_MEMFS_EEXIST:    return UAPI_EEXIST;
        case RVVM_MEMFS_ENOTDIR:   return UAPI_ENOTDIR;
        case RVVM_MEMFS_EISDIR:    return UAPI_EISDIR;
        case RVVM_MEMFS_EINVAL:    return UAPI_EINVAL;
        case RVVM_MEMFS_ENOSPC:    return UAPI_ENOSPC;
        case RVVM_MEMFS_EROFS:     return UAPI_EROFS;
        case RVVM_MEMFS_EMFILE:    return UAPI_EMFILE;
        case RVVM_MEMFS_EXDEV:     return UAPI_EXDEV;
        case RVVM_MEMFS_ENOTEMPTY: return UAPI_ENOTEMPTY;
        case RVVM_MEMFS_ELOOP:     return UAPI_ELOOP;
        case RVVM_MEMFS_ENOMEM:    return UAPI_ENOMEM;
        case RVVM_MEMFS_EPERM:     return UAPI_EPERM;
    }
    return UAPI_EIO;
}

/* The same, for an answer that came through rvvm_fs rather than from a provider
 * directly. One converter and not one per provider, which is the point of the
 * table: a caller cannot tell which filesystem answered, so it must not have to
 * know which errno table to use either.
 *
 * ENOTSUP is the one code memfs never produces - it is how hostfs says a host
 * cannot do something at all - and it becomes EOPNOTSUPP rather than being folded
 * into EPERM, because the two tell a guest different things: "you may not" versus
 * "this is not a thing here". */
static int rvvm_fs_errno(rvvm_fs_result_t rc)
{
    switch (rc) {
        case RVVM_FS_OK:        return 0;
        case RVVM_FS_ENOENT:    return UAPI_ENOENT;
        case RVVM_FS_EEXIST:    return UAPI_EEXIST;
        case RVVM_FS_ENOTDIR:   return UAPI_ENOTDIR;
        case RVVM_FS_EISDIR:    return UAPI_EISDIR;
        case RVVM_FS_EINVAL:    return UAPI_EINVAL;
        case RVVM_FS_ENOSPC:    return UAPI_ENOSPC;
        case RVVM_FS_EROFS:     return UAPI_EROFS;
        case RVVM_FS_EMFILE:    return UAPI_EMFILE;
        case RVVM_FS_EXDEV:     return UAPI_EXDEV;
        case RVVM_FS_ENOTEMPTY: return UAPI_ENOTEMPTY;
        case RVVM_FS_ELOOP:     return UAPI_ELOOP;
        case RVVM_FS_ENOMEM:    return UAPI_ENOMEM;
        case RVVM_FS_EPERM:     return UAPI_EPERM;
        case RVVM_FS_ENOTSUP:   return UAPI_EOPNOTSUPP;
    }
    return UAPI_EIO;
}

/* The d_type a memfs kind becomes, for a getdents64 record. */
static uint8_t memfs_dt(uint8_t kind)
{
    return (kind == RVVM_MEMFS_DIR) ? RVVM_DT_DIR
         : (kind == RVVM_MEMFS_LNK) ? RVVM_DT_LNK : RVVM_DT_REG;
}

/* The guest's AT_REMOVEDIR, spelled here rather than taken from a host header:
 * it is a value the *guest* passes in and this file interprets, so it must not
 * change meaning with the host's libc. Linux's number. */
#define RVVM_UAPI_AT_REMOVEDIR 0x200

/* The guest-absolute form of an at-syscall's path, for the handlers that have to
 * ask the mount table before the host. False when there is no absolute path to
 * ask about - a NULL name, or a relative one with a real dirfd - which is the
 * caller's cue to go straight to the host, exactly as it would have. */
static bool guest_path_abs_of(int dirfd, const char* path, char* out, size_t size)
{
    if (!path || !(path[0] == '/' || dirfd == UAPI_AT_FDCWD)) {
        return false;
    }
    return guest_path_absolutize(out, size, path);
}

/* Whether a memory filesystem owns @abs, and if so its storage - with one
 * reference taken, for the caller to release - and the mount-relative path.
 *
 * The row is read under the namespace lock and the storage is used after it, so
 * the caller never holds that lock across a filesystem operation, and an unmount
 * on another thread can free the row while this call is still working: the
 * reference is what keeps the bytes alive. */
static bool memfs_mount_for(rvvm_memfs_t** fs_out, char* rel, size_t rel_size, const char* abs)
{
    rvvm_userland_t*  ctx = uctx();
    rvvm_path_owner_t owner;
    bool              ours = false;

    *fs_out = NULL;
    spin_lock(&ctx->mountns->lock);
    owner = rvvm_path_owner(ctx->mountns, abs);
    if (owner.provider == RVVM_MOUNT_MEMFS && owner.mount && owner.mount->memfs) {
        *fs_out = rvvm_memfs_ref(owner.mount->memfs);
        memfs_rel_path(rel, rel_size, owner.mount, abs);
        ours = true;
    }
    spin_unlock(&ctx->mountns->lock);
    return ours;
}

/* The name operations of the filesystem that owns @abs: the covering row's own
 * ops table rather than a provider guessed from the provider column.
 *
 * This is the question the name syscalls dispatch on - "does the row answer
 * names itself" - and the row's ops field is where the answer lives. For a
 * memfs-backed row a reference on the storage is taken and returned through
 * @ref_out for the caller to release (rvvm_memfs_free(), which takes NULL);
 * a row whose operations need no release hands back NULL.
 *
 * The row is read under the namespace lock and the operations are used after
 * it, for the same reason memfs_mount_for() keeps that shape: an unmount on
 * another thread can free the row while this call is still working. */
static bool mount_fs_for(rvvm_fs_t* fs_out, rvvm_memfs_t** ref_out,
                         char* rel, size_t rel_size, const char* abs)
{
    rvvm_userland_t*  ctx = uctx();
    rvvm_path_owner_t owner;
    bool              ours = false;

    fs_out->ops  = NULL;
    fs_out->priv = NULL;
    if (ref_out) {
        *ref_out = NULL;
    }
    spin_lock(&ctx->mountns->lock);
    owner = rvvm_path_owner(ctx->mountns, abs);
    if (owner.mount && owner.mount->ops) {
        fs_out->ops  = owner.mount->ops;
        fs_out->priv = owner.mount->priv;
        memfs_rel_path(rel, rel_size, owner.mount, abs);
        if (ref_out && owner.mount->memfs) {
            *ref_out = rvvm_memfs_ref(owner.mount->memfs);
        }
        ours = true;
    }
    spin_unlock(&ctx->mountns->lock);
    return ours;
}

/* openat() on a memory filesystem, the whole of it: resolve, create or truncate
 * as the flags ask, pin the inode and file the descriptor. Takes ownership of the
 * @fs reference from memfs_mount_for(). Returns a guest fd or a negative errno. */
static rvvm_addr_t rvvm_sys_memfs_open(rvvm_memfs_t* fs, const char* abs, const char* rel,
                                       int flags, int mode)
{
    rvvm_userland_t*    ctx = uctx();
    rvvm_memfs_info_t   info;
    rvvm_memfs_fd_t*    d;
    rvvm_memfs_result_t rc;
    int                 acc = flags & 3;   /* O_RDONLY / O_WRONLY / O_RDWR */
    int                 guest_fd;

    rc = rvvm_memfs_stat(fs, rel, true, &info);
    if (rc == RVVM_MEMFS_OK && (flags & UAPI_O_CREAT) && (flags & UAPI_O_EXCL)) {
        /* O_CREAT|O_EXCL is the "must not exist" case, and it does. */
        rvvm_memfs_free(fs);
        return -UAPI_EEXIST;
    }
    if (rc == RVVM_MEMFS_ENOENT && (flags & UAPI_O_CREAT)) {
        rc = rvvm_memfs_create_file(fs, rel, (uint32_t)mode);
        if (rc == RVVM_MEMFS_OK) {
            rc = rvvm_memfs_stat(fs, rel, true, &info);
        }
    }
    if (rc != RVVM_MEMFS_OK) {
        rvvm_memfs_free(fs);
        return -(rvvm_addr_t)memfs_errno(rc);
    }
    if (flags & UAPI_O_TRUNC) {
        /* Truncating a directory is EISDIR, and the storage says so itself. */
        rc = rvvm_memfs_truncate(fs, rel, 0);
        if (rc != RVVM_MEMFS_OK) {
            rvvm_memfs_free(fs);
            return -(rvvm_addr_t)memfs_errno(rc);
        }
    }
    if ((flags & UAPI_O_DIRECTORY) && info.kind != RVVM_MEMFS_DIR) {
        rvvm_memfs_free(fs);
        return -UAPI_ENOTDIR;
    }
    if (info.kind == RVVM_MEMFS_DIR && acc != 0) {
        /* A directory opened for writing: EISDIR, which is what Linux says. */
        rvvm_memfs_free(fs);
        return -UAPI_EISDIR;
    }

    d = memfs_fd_alloc(ctx);
    if (!d) {
        rvvm_memfs_free(fs);
        return -UAPI_EMFILE;
    }
    if (rvvm_memfs_pin(fs, info.index) != RVVM_MEMFS_OK) {
        memset(d, 0, sizeof(*d));
        rvvm_memfs_free(fs);
        return -UAPI_ENOENT;
    }
    d->fs    = fs;                 /* the reference is transferred to the slot */
    d->ino   = info.index;
    d->kind  = info.kind;
    d->off   = (flags & UAPI_O_APPEND) ? (uint64_t)info.size : 0;
    d->pos   = 0;

    guest_fd = userland_fd_slot_alloc(ctx, 0);
    if (guest_fd < 0) {
        memfs_fd_release(d);       /* unpins and drops the reference */
        return -UAPI_EMFILE;
    }
    userland_fd_install(ctx, guest_fd, d->fd, (flags & UAPI_O_CLOEXEC) != 0);
    userland_fd_set_flags(ctx, guest_fd, (uint32_t)flags & (UAPI_O_ACCMODE | UAPI_SETFL_MASK));
    /* Name it, so /proc/<pid>/fd/<n> can answer for it. The guest-absolute path,
     * not the mount-relative one: a reader of that link has to be able to open
     * what it names. */
    {
        char fdname[UAPI_PATH_MAX];
        userland_fd_name_for(fdname, sizeof(fdname), UAPI_AT_FDCWD, abs);
        userland_fd_set_path(ctx, guest_fd, fdname);
    }
    return (rvvm_addr_t)guest_fd;
}

/* stat() of a guest-absolute path on a memory filesystem. True when @abs is
 * owned by one (and then @rc is 0 or a negative errno, with @st filled on 0);
 * false when it is not, and the caller continues with the host. */
static bool rvvm_sys_memfs_stat_abs(const char* abs, bool follow, struct stat* st, int* rc)
{
    rvvm_memfs_t*      fs = NULL;
    rvvm_memfs_info_t  info;
    char               rel[RVVM_MEMFS_PATH_MAX];

    if (!memfs_mount_for(&fs, rel, sizeof(rel), abs)) {
        return false;
    }
    /* Negative, the way a syscall reports an error: @rc is handed straight back
     * as the syscall's return value, and a positive errno would be read by the
     * guest as a *successful* return - stat() of a file that does not exist
     * answering 2 instead of -ENOENT, which its libc takes as "it is there" and
     * a caller like mv then acts on a stat buffer nothing wrote. */
    *rc = -memfs_errno(rvvm_memfs_stat(fs, rel, follow, &info));
    if (*rc == 0) {
        memfs_info_to_stat(fs, &info, st);
    }
    rvvm_memfs_free(fs);
    return true;
}

/* getdents64() on a memory-filesystem directory: one record per call, the same
 * contract the asset and procfs listings keep. "." and ".." are synthesized (a
 * memfs directory holds no such entries), and the cursor only moves once the
 * record is known to fit, so a buffer too small for one entry consumes nothing. */
static int64_t rvvm_sys_memfs_getdents(rvvm_memfs_fd_t* d, void* out, size_t size)
{
    struct uapi_linux_dirent64* de = out;
    char        name[RVVM_MEMFS_NAME_MAX];
    uint8_t     kind = RVVM_DT_UNKNOWN;
    uint64_t    ino  = 0;
    uint32_t    next;
    size_t      name_len;
    size_t      reclen;

    if (d->kind != RVVM_MEMFS_DIR) {
        return -UAPI_ENOTDIR;
    }
    if (d->pos == 0) {
        rvvm_strlcpy(name, ".", sizeof(name));
        kind = RVVM_DT_DIR;
        next = 1;
    } else if (d->pos == 1) {
        rvvm_strlcpy(name, "..", sizeof(name));
        kind = RVVM_DT_DIR;
        next = 2;
    } else {
        uint32_t cur = d->pos - 2;
        rvvm_memfs_result_t rc = rvvm_memfs_getdents_ino(d->fs, d->ino, &cur, name,
                                                         sizeof(name), &kind, &ino);
        if (rc == RVVM_MEMFS_EOF) {
            return 0;              /* the end of the directory */
        }
        if (rc != RVVM_MEMFS_OK) {
            return -memfs_errno(rc);
        }
        kind = memfs_dt(kind);
        next = cur + 2;
    }
    name_len = rvvm_strlen(name);
    reclen   = (sizeof(*de) + name_len + 1 + 7) & ~(size_t)7;
    if (reclen > size) {
        /* One record has to fit in one call, which is what a real getdents64
         * answers when the caller buffer cannot hold even one entry. */
        return -UAPI_EINVAL;
    }
    memset(de, 0, reclen);
    de->d_ino    = ino ? ino : (uint64_t)d->ino;  /* "."/".." borrow the directory */
    de->d_off    = (int64_t)de->d_ino;
    de->d_reclen = (uint16_t)reclen;
    de->d_type   = kind;
    memcpy(de->d_name, name, name_len + 1);
    d->pos = next;                 /* committed only now that the record is out */
    return (int64_t)reclen;
}

/* dup(2) family and F_DUPFD: the host has already made the copy, so this only
 * files it - and it is filed at a guest number of this table's choosing, which
 * is the whole point, since the host's number for the copy has nothing to do
 * with the number the guest sees. Returns the guest fd, or -1 when the table is
 * full (the caller then passes the host's number through untracked).
 *
 * Its FD_CLOEXEC starts clear for dup(2)/dup2(2) and as asked for dup3(2) and
 * F_DUPFD_CLOEXEC. */
/* The name a dup hands on. Split out because userland_fd_dup() has one exit per
 * kind of thing the copy can be, and a path that was attached at only some of
 * them would be a name that appears and disappears with which kind was duped. */
static int userland_fd_dup_named(rvvm_userland_t* ctx, int source_fd, int host_fd,
                                 int min_fd, bool cloexec)
{
    int guest_fd = userland_fd_slot_alloc(ctx, min_fd);
    if (guest_fd < 0) {
        return -1;
    }
    userland_fd_install(ctx, guest_fd, host_fd, cloexec);
    /* The copy reaches the same open file description, so it reports the same
     * flags - the host dup carries its own copy of them, and the table's has to
     * follow (see rvvm_fd_entry_t::flags). */
    userland_fd_set_flags(ctx, guest_fd, userland_fd_flags(ctx, source_fd));
    return guest_fd;
}

/* A copy of a descriptor this userland owns (a console, a pty end, a /dev
 * entry): the same object with one more reference, at a guest slot of this
 * table's choosing. There is no host fd to dup, which is why dup(2)/dup3(2)/
 * F_DUPFD cannot simply call the host for it - and a console is the sharp case:
 * the number behind it is the host's own stdout, and a dup of that would be a
 * second name for it, closing one and taking the other's console away. Returns
 * the guest fd, -1 when the table is full, or -2 when @host_fd is an ordinary
 * host descriptor and the caller should dup it itself. */
static int userland_own_fd_dup(rvvm_userland_t* ctx, int source_fd, int host_fd, int min_fd, bool cloexec)
{
    struct userland_pty* pty = NULL;
    bool master = false;
    int  dev = -1;

    if (userland_fd_is_console(ctx, source_fd)) {
        int guest_fd = userland_fd_slot_alloc(ctx, min_fd);
        if (guest_fd < 0) {
            return -1;
        }
        userland_fds_write(ctx, guest_fd, true, host_fd, cloexec,
                           FD_BACKEND_CONSOLE, ctx->fds[source_fd].flags, "own_dup_console");
        return guest_fd;
    }
    if (userland_pty_by_fd(host_fd, &pty, &master)) {
        int guest_fd = userland_fd_slot_alloc(ctx, min_fd);
        if (guest_fd < 0) {
            return -1;
        }
        userland_pty_ref(pty, master);
        userland_fd_install(ctx, guest_fd, host_fd, cloexec);
        /* The copy reaches the same object, so it keeps the flags the guest put
         * on it (and the two may then be told apart, as dup(2) allows). */
        userland_fd_set_flags(ctx, guest_fd, userland_fd_flags(ctx, source_fd));
        return guest_fd;
    }
    if (userland_dev_by_fd(host_fd, &dev)) {
        int guest_fd = userland_fd_slot_alloc(ctx, min_fd);
        if (guest_fd < 0) {
            return -1;
        }
        userland_fd_install(ctx, guest_fd, host_fd, cloexec);
        userland_fd_set_flags(ctx, guest_fd, userland_fd_flags(ctx, source_fd));
        return guest_fd;
    }
    if (userland_proc_is_fd(host_fd)) {
        int guest_fd = userland_fd_slot_alloc(ctx, min_fd);
        if (guest_fd < 0) {
            return -1;
        }
        userland_proc_fd_ref(host_fd);
        userland_fd_install(ctx, guest_fd, host_fd, cloexec);
        userland_fd_set_flags(ctx, guest_fd, userland_fd_flags(ctx, source_fd));
        return guest_fd;
    }
    if (userland_eventfd_is_fd(host_fd)) {
        /* The same counter behind a second guest number: dup(2) of an eventfd
         * gives a second name for one object, not a second object. */
        int guest_fd = userland_fd_slot_alloc(ctx, min_fd);
        if (guest_fd < 0) {
            return -1;
        }
        userland_eventfd_ref(host_fd);
        userland_fd_install(ctx, guest_fd, host_fd, cloexec);
        userland_fd_set_flags(ctx, guest_fd, userland_fd_flags(ctx, source_fd));
        return guest_fd;
    }
    if (memfs_fd_number(host_fd)) {
        /* Same inode, another guest number: one more pin and one more reference
         * on the storage, and the copy carries its own cursor. (dup(2) shares the
         * file offset on Linux; this models one cursor per guest number, the way
         * the procfs table already does.) */
        rvvm_memfs_fd_t* sd = memfs_fd_lookup(ctx, host_fd);
        rvvm_memfs_fd_t* nd;
        rvvm_memfs_t*    fs;
        int              num;
        int              guest_fd = userland_fd_slot_alloc(ctx, min_fd);
        if (guest_fd < 0 || !sd) {
            return -1;
        }
        nd = memfs_fd_alloc(ctx);
        if (!nd) {
            return -1;
        }
        num = nd->fd;
        fs  = rvvm_memfs_ref(sd->fs);
        if (rvvm_memfs_pin(fs, sd->ino) != RVVM_MEMFS_OK) {
            rvvm_memfs_free(fs);
            memset(nd, 0, sizeof(*nd));
            return -1;
        }
        memset(nd, 0, sizeof(*nd));
        nd->fd    = num;
        nd->fs    = fs;
        nd->ino   = sd->ino;
        nd->off   = sd->off;
        nd->pos   = sd->pos;
        nd->flags = sd->flags;
        nd->kind  = sd->kind;
        userland_fd_install(ctx, guest_fd, nd->fd, cloexec);
        userland_fd_set_flags(ctx, guest_fd, userland_fd_flags(ctx, source_fd));
        return guest_fd;
    }
    return -2;
}

/* A dup reaches the same file, so the copy is named for the same file: the two
 * numbers are different descriptors of one object and /proc/<pid>/fd/<n> has to
 * say so for each. The name is copied rather than shared, so closing one number
 * cannot pull the name out from under the other. */
static int userland_fd_dup(rvvm_userland_t* ctx, int source_fd, int host_fd,
                           int min_fd, bool cloexec)
{
    int guest_fd = userland_fd_dup_named(ctx, source_fd, host_fd, min_fd, cloexec);

    if (guest_fd >= 0) {
        userland_fd_set_path(ctx, guest_fd, ctx->fds[source_fd].path);
    }
    return guest_fd;
}

/* open("/dev/fd/N") and open("/dev/std*"), which are dup(2) under another name
 * (see dev_fd_alias and dev_fd_open_fd). The copy is made exactly as dup(2)
 * makes it - the own-fd path for a descriptor this userland serves, the host's
 * own dup(2) otherwise - with the one difference that is why it is not simply
 * dup(2): FD_CLOEXEC comes from the open() flags, where dup(2) clears it.
 *
 * The access mode is not re-asked: the copy reaches the same open file
 * description and keeps the mode the original was opened with, which is what
 * Linux's /dev/fd does too. Returns a guest fd or a negative UAPI errno. */
static rvvm_addr_t userland_dev_fd_dup_open(int source_fd, int flags)
{
    rvvm_userland_t* ctx     = uctx();
    bool             cloexec = (flags & UAPI_O_CLOEXEC) != 0;
    int              own;
    int              host_new;
    int              guest_new;

    /* Only a live slot of this table can be copied. An untracked number is not a
     * descriptor the guest holds, and passing it to the host's dup(2) would let
     * the emulator's own descriptor of that number answer instead - the very
     * crossing this whole layer exists to prevent. */
    if (source_fd < 0 || source_fd >= USERLAND_FD_TABLE_MAX ||
        !userland_fd_tracked(ctx, source_fd)) {
        return -UAPI_EBADF;
    }
    own = userland_own_fd_dup(ctx, source_fd, userland_fd_host(ctx, source_fd), 0, cloexec);
    if (own != -2) {
        return own >= 0 ? (rvvm_addr_t)own : -UAPI_EMFILE;
    }
    spin_lock(&crt_lock);
    host_new = dup(userland_fd_host(ctx, source_fd));
    spin_unlock(&crt_lock);
    if (host_new < 0) {
        return errno_ret(-1);
    }
    guest_new = userland_fd_dup(ctx, source_fd, host_new, 0, cloexec);
    return (rvvm_addr_t)(guest_new >= 0 ? guest_new : host_new);
}

/* F_GETFD / F_SETFD: the guest's FD_CLOEXEC, which the host fd does not carry. */
static bool userland_fd_get_cloexec(rvvm_userland_t* ctx, int fd)
{
    return userland_fd_tracked(ctx, fd) && ctx->fds[fd].cloexec;
}

static void userland_fd_set_cloexec(rvvm_userland_t* ctx, int fd, bool cloexec)
{
    if (userland_fd_tracked(ctx, fd)) {
        userland_fds_write(ctx, fd, true, ctx->fds[fd].fd, cloexec,
                           ctx->fds[fd].backend, ctx->fds[fd].flags,
                           "setclo");
    }
}

/* execve(2): the descriptors marked FD_CLOEXEC are gone. This table is what
 * carries the flag (the host open flags do not translate O_CLOEXEC), so the sweep
 * is done here rather than left to the host. */
static void userland_fd_exec_close(rvvm_userland_t* ctx)
{
    if (!ctx) {
        return;
    }
    for (int fd = 0; fd < USERLAND_FD_TABLE_MAX; ++fd) {
        if (ctx->fds[fd].used && ctx->fds[fd].cloexec) {
            /* Through close(2)'s own path: what the slot rides on may be a host
             * descriptor, or one of this userland's own objects (a pty end),
             * and only that path knows which. */
            userland_fd_close(ctx, fd);
        }
    }
}

/* Release everything the address space still holds: the run is over, or a new
 * one is starting on this machine. */
static void userland_fd_table_free(rvvm_userland_t* ctx)
{
    if (!ctx) {
        return;
    }
    for (int fd = 0; fd < USERLAND_FD_TABLE_MAX; ++fd) {
        if (ctx->fds[fd].used) {
            /* Through close(2)'s own path: a slot may ride on a host descriptor
             * or on one of this userland's own objects. */
            userland_fd_close(ctx, fd);
        }
    }
    /* The close hooks normally release these; the sweep is the backstop for a
     * lock whose descriptor was lost to an error path before the table went. */
    fd_lock_release_owner(ctx);
}

/* Mark the table empty, save for the console: a fresh run on this machine, or a
 * fork()ed child that inherits descriptors it cannot account for (see
 * userland_fd_table_free).
 *
 * 0/1/2 are the guest's console and are not this table's to open or close - they
 * ride on the emulator's own stdio - but they are descriptors all the same, and
 * a table that does not know they are taken hands out 0 to the next dup(2).
 * Reserving them (as console attaches, so nothing here closes them) is what makes
 * dup(2) start at 3 the way the guest expects; close(2) still releases the
 * number, which is all a guest closing its stdin is asking for. */
static void userland_fd_table_init(rvvm_userland_t* ctx)
{
    for (int fd = 0; fd < USERLAND_FD_TABLE_MAX; ++fd) {
        userland_fds_write(ctx, fd, false, 0, false, FD_BACKEND_HOST, 0, "init");
    }
    for (int fd = 0; fd <= 2; ++fd) {
        /* 0/1/2 start out as the run's console - the one place in the table where
         * the number names the screen rather than a descriptor. fd 0 is the one
         * that matters: it is served by the virtual TTY (user_tty_read), so the
         * host's own stdin is the host's to read - the stdin pump feeds those
         * bytes in through rvvm_user_tty_input() instead of racing the guest for
         * the same handle, which is what made an interactive shell see EOF at
         * once.
         *
         * ...and their access mode, which F_GETFL has to answer: stdin is read
         * and stdout/stderr are written. The fd field is the host handle the
         * attach falls back to for the bytes a host with no sink still wants to
         * see (see userland_fd_console_host); it is not a descriptor the guest
         * can dup, which is what FD_BACKEND_CONSOLE says. */
        userland_fds_write(ctx, fd, true, fd, false, FD_BACKEND_CONSOLE,
                           fd ? UAPI_O_WRONLY : UAPI_O_RDONLY, "console");
    }
}

/* The descriptors a fork()ed child inherits.
 *
 * A fork shares the *open file descriptions* with the parent - file offsets stay
 * shared, a pipe end stays the other end of the same pipe - which is exactly
 * what dup(2) gives us: the child gets its own host fds on the same
 * descriptions, so both sides can close their own number without taking the
 * descriptor away from the other.
 *
 * The guest numbers stay the parent's: fork(2) copies the table, and a shell
 * that redirects fd 1 counts on the child seeing the redirect at fd 1.
 *
 * When the host cannot make a copy (descriptors exhausted) the child does not
 * get that descriptor at all: a slot either owns its number or is absent, and
 * two address spaces never name one number. */
static void userland_fd_table_inherit(rvvm_userland_t* child, rvvm_userland_t* parent)
{
    struct userland_pty* child_pty = NULL;
    bool                 child_master = false;

    for (int fd = 0; fd < USERLAND_FD_TABLE_MAX; ++fd) {
        if (!parent->fds[fd].used) {
            userland_fds_write(child, fd, false, 0, false, FD_BACKEND_HOST, 0, "inherit");
            continue;
        }
        /* A console is an attach, not a descriptor: the child is handed the same
         * one outright. There is no host handle to copy and none to close. */
        if (parent->fds[fd].backend == FD_BACKEND_CONSOLE) {
            userland_fds_write(child, fd, true, parent->fds[fd].fd,
                               parent->fds[fd].cloexec, FD_BACKEND_CONSOLE,
                               parent->fds[fd].flags, "inherit_console");
            continue;
        }
        if (win_socket_is_fd(parent->fds[fd].fd)) {
            /* A socket is dup'd, never shared by number: WSADuplicateSocket()
             * makes a second handle on the same connection, so one side closing
             * leaves the other named. Sharing the anchor number instead is what
             * took a session down - the child's close() of its copy closed the
             * socket the server was still using, and the number came back round
             * on the next dup(), landing a pipe where a socket was expected. */
            int sock_fd = win_socket_dup(parent->fds[fd].fd);
            if (sock_fd >= 0) {
                win_socket_anchor_ref(sock_fd);
                userland_fds_write(child, fd, true, sock_fd, parent->fds[fd].cloexec,
                                   parent->fds[fd].backend,
                                   parent->fds[fd].flags, "inherit_socket");
                child->fds[fd].holds_anchor_ref = true;
            } else {
                /* Out of anchors: the child does not get this descriptor. Handing
                 * it the parent's number would leave two address spaces naming one
                 * anchor - the case this design removes. A slot either owns its
                 * number or is absent. */
                userland_fds_write(child, fd, false, 0, false, FD_BACKEND_HOST, 0,
                                   "inherit_socket_dropped");
            }
            continue;
        }
        /* No slot is copied wholesale here. Every kind of descriptor below files
         * the child's slot itself, because copying the parent's number - even
         * when it is overwritten immediately after - leaves two address spaces
         * naming one number for a moment, and a close on either side inside
         * that moment takes the descriptor away from the other. A slot either
         * owns its number or is absent. */
        if (memfs_fd_number(parent->fds[fd].fd)) {
            /* A tmpfs descriptor: the child gets a slot on the same inode, one
             * pin and one storage reference of its own, so its close releases
             * its own and the parent keeps reading. The child slot is filed at
             * the parent's index, because the number is what names the slot. */
            userland_fds_write(child, fd, true, parent->fds[fd].fd,
                               parent->fds[fd].cloexec, parent->fds[fd].backend,
                               parent->fds[fd].flags, "inherit_memfs");
            child->fds[fd].holds_anchor_ref = false;
            uint32_t         idx = (uint32_t)(parent->fds[fd].fd - RVVM_MEMFS_FD_BASE);
            rvvm_memfs_fd_t* pd  = memfs_fd_lookup(parent, parent->fds[fd].fd);
            rvvm_memfs_fd_t* cd  = &child->memfs_fds[idx];
            memset(cd, 0, sizeof(*cd));
            if (pd) {
                rvvm_memfs_t* fs = rvvm_memfs_ref(pd->fs);
                if (rvvm_memfs_pin(fs, pd->ino) == RVVM_MEMFS_OK) {
                    cd->fd    = RVVM_MEMFS_FD_BASE + (int)idx;
                    cd->fs    = fs;
                    cd->ino   = pd->ino;
                    cd->off   = pd->off;
                    cd->pos   = pd->pos;
                    cd->flags = pd->flags;
                    cd->kind  = pd->kind;
                } else {
                    /* The inode is gone (it cannot be, while the parent pins it),
                     * so the child is not handed a number naming storage it does
                     * not hold. */
                    rvvm_memfs_free(fs);
                    userland_fds_write(child, fd, false, 0, false,
                                       FD_BACKEND_HOST, 0, "inherit_memfs_fail");
                }
            }
            continue;
        }
        if (userland_pty_by_fd(parent->fds[fd].fd, &child_pty, &child_master)) {
            /* An emulator object, not a host descriptor: there is nothing to
             * dup, and the child shares the pair (its reference is counted, so
             * the pair outlives both of them). */
            userland_pty_ref(child_pty, child_master);
            userland_fds_write(child, fd, true, parent->fds[fd].fd,
                               parent->fds[fd].cloexec,
                               FD_BACKEND_SIM, parent->fds[fd].flags,
                               "inherit_pty");
            continue;
        }
        if (userland_proc_is_fd(parent->fds[fd].fd)) {
            /* A generated /proc object: no host fd to dup, so the child gets an
             * own reference to the same slot (its close releases that reference,
             * not the parent's). */
            userland_proc_fd_ref(parent->fds[fd].fd);
            userland_fds_write(child, fd, true, parent->fds[fd].fd,
                               parent->fds[fd].cloexec, parent->fds[fd].backend,
                               parent->fds[fd].flags, "inherit_proc");
            child->fds[fd].holds_anchor_ref = false;
            continue;
        }
        if (userland_dev_by_fd(parent->fds[fd].fd, NULL)) {
            /* A /dev entry is a number this layer answers for, not a host
             * handle: there is nothing to duplicate or to hold, and closing the
             * number on one side closes nothing on the other. */
            userland_fds_write(child, fd, true, parent->fds[fd].fd,
                               parent->fds[fd].cloexec, parent->fds[fd].backend,
                               parent->fds[fd].flags, "inherit_dev");
            child->fds[fd].holds_anchor_ref = false;
            continue;
        }
        int host_fd;
        spin_lock(&crt_lock);
        host_fd = dup(parent->fds[fd].fd);
        spin_unlock(&crt_lock);
        if (host_fd >= 0) {
            /* A socket anchor is dup'd by the socket layer, which files the copy
             * under a fresh anchor; take the child's reference on it (this slot
             * will close it on its own). */
            bool dup_anchored = win_socket_is_fd(host_fd);
            if (dup_anchored) {
                win_socket_anchor_ref(host_fd);
            }
            userland_fds_write(child, fd, true, host_fd, parent->fds[fd].cloexec,
                               FD_BACKEND_HOST, parent->fds[fd].flags,
                               "inherit_dup");
            child->fds[fd].holds_anchor_ref = dup_anchored;
        } else {
            /* No copy: the child does not get this descriptor. Handing it the
             * parent's host number would leave two address spaces naming one
             * number - the case this design removes. A slot either owns its
             * number or is absent, so the child's open() can take the number. */
            userland_fds_write(child, fd, false, 0, false, FD_BACKEND_HOST, 0,
                               "inherit_dropped");
        }
        /* The name travels with the descriptor: a child's /proc/<pid>/fd/<n> has
         * to answer for the file its parent opened. Each slot owns its own copy,
         * so parent and child may be closed independently. */
        if (child->fds[fd].used) {
            userland_fd_set_path(child, fd, parent->fds[fd].path);
        }
    }

}

/* Drop every record and restart the id space: a new run on this machine must not
 * inherit the previous one's process tree, and the child of a host fork() is a
 * tree of its own (see rvvm_sys_clone). */
static void userland_procs_reset(rvvm_userland_t* ctx)
{
        RVVM_TRC(RVVM_TRC_JOB, "procs_reset: ctx=%p n=%u", (void*)ctx, (unsigned)vector_size(ctx->procs));
    spin_lock(&ctx->proc_lock);
    vector_foreach(ctx->procs, i) {
        userland_proc_unref(vector_at(ctx->procs, i));
    }
    vector_clear(ctx->procs);
    /* A new run restarts the numbering - but only where this context is the one
     * that owns the space. A forked child shares its parent's (see
     * userland_taskids_ref), and must not rewind the counter the rest of the
     * family is still drawing from. */
    if (ctx->taskids && ctx->taskids->refs == 1) {
        spin_lock(&ctx->taskids->lock);
        ctx->taskids->next_id = ctx->init_pid1 ? USERLAND_INIT_TASK_ID : USERLAND_FIRST_TASK_ID;
        spin_unlock(&ctx->taskids->lock);
    }
    spin_unlock(&ctx->proc_lock);
}

/* wait(2) status word of a process that exited with @code: the code in the high
 * byte and no signal, which is what WIFEXITED()/WEXITSTATUS() decode. */
static int userland_exit_status(int code)
{
    return (code & 0xFF) << 8;
}

/* A process ended by @sig must be reported as signalled, not as one that
 * happened to exit with 128+@sig. The two have the same shell $? but not the
 * same wait(2) word: WIFEXITED() is false here, WIFSIGNALED()/WTERMSIG() true.
 * An interactive shell uses that difference to abandon the command list a ^C
 * interrupted; reporting a plain exit made it continue the loop after ^C,
 * which is why a bounded `for ...; do ... yes ...; done` kept burning CPU. */
static int userland_signal_status(int sig)
{
    return sig & 0x7F;
}

/* wait(2) status word of a process stopped by @sig: WIFSTOPPED() reads 0x7F in
 * the low byte, and WSTOPSIG() the signal in the high one. */
static int userland_stop_status(int sig)
{
    return ((sig & 0xFF) << 8) | 0x7F;
}

/* ...and of one continued by SIGCONT: the whole word, which is what
 * WIFCONTINUED() tests for. */
static int userland_cont_status(void)
{
    return 0xFFFF;
}

/* ============================================================
 * fork(2), served in-process
 *
 * The child is a new machine in this host process: a fresh guest address space
 * with the parent's mapped ranges copied into it, a context carrying what a fork
 * inherits, and one vCPU thread continuing where the calling thread was.
 *
 * What carries over, because a fork inherits it: the filesystem view (prefix,
 * cwd, the asset mount), the credentials, the signal dispositions, the console
 * output sink, the descriptors (see the fd table), and the allocator/heap state.
 *
 * What deliberately does not: the host's run (there is no exit callback on the
 * child - its status goes to its parent through the registry, which is the same
 * object both sides hold), the window/audio bridge (a child gets no display), the
 * console session (its output reaches the console through the io callback only),
 * and any pending signal.
 * ============================================================ */

/* Copy one guest address range from the parent's machine to the child's. Both
 * address spaces are private buffers with the same layout, so this is memcpy
 * over the two windows. */
static void userland_fork_copy(rvvm_userland_t* child, rvvm_userland_t* parent, rvvm_addr_t addr, rvvm_addr_t end)
{
    rvvm_machine_t* src = parent->machine;
    rvvm_machine_t* dst = child->machine;

    addr = align_size_down(addr, GUEST_PAGE_SIZE);
    end  = align_size_up(end, GUEST_PAGE_SIZE);
    if (end <= addr) {
        return;
    }
    if (addr < src->mem.addr) {
        addr = src->mem.addr;
    }
    if (end > src->mem.addr + src->mem.size) {
        end = src->mem.addr + src->mem.size;
    }
    if (end <= addr) {
        return;
    }
    memcpy((uint8_t*)dst->mem.data + (addr - dst->mem.addr),
           (const uint8_t*)src->mem.data + (addr - src->mem.addr),
           (size_t)(end - addr));
}

static void userland_fork_zero(rvvm_userland_t* child, rvvm_addr_t addr, rvvm_addr_t end)
{
    rvvm_machine_t* dst = child->machine;
    addr = align_size_down(addr, GUEST_PAGE_SIZE);
    end  = align_size_up(end, GUEST_PAGE_SIZE);
    if (end <= addr || addr < dst->mem.addr) {
        return;
    }
    if (end > dst->mem.addr + dst->mem.size) {
        end = dst->mem.addr + dst->mem.size;
    }
    memset((uint8_t*)dst->mem.data + (addr - dst->mem.addr), 0, (size_t)(end - addr));
}

/* The regions a child inherits, and how they are found.
 *
 * The child's memory cannot be shared with the parent's (the JIT caches host
 * pointers into the buffer, and a forked child must not see the parent's writes),
 * so this copies rather than maps. The allocator knows its bump pointer and its
 * free holes, the image and the brk heap are one span, and the calling thread's
 * stack is another, so the copy is:
 *
 *   - the image and the brk heap: [image base, brk)
 *   - the mmap area: [GUEST_MMAP_BASE, bump), with the free holes zeroed back
 *     (a hole is a range the guest munmap()ed, and the child reads it as a fresh
 *     mapping, which is what Linux would hand it)
 *   - the stack: [sp, stack top), initial process stack included
 *
 * A few MiB for a guest like busybox, not the whole GiB. What falls outside -
 * a mapping made by a hint above the bump pointer - reads as zero in the child,
 * the same as a fresh page on Linux. */
static void userland_fork_memory(rvvm_userland_t* child, rvvm_userland_t* parent, rvvm_addr_t sp)
{
    // elf.guest_base, not a pointer subtraction: elf.base is a host pointer that
    // names three different things depending on which branch elf_load_file()
    // took, and two of those are not guest memory at all. Deriving a guest
    // address by subtracting mem.data was only ever right for the window case,
    // and it silently produced a meaningless range otherwise. guest_base is
    // nonzero exactly when the image is in the window.
    rvvm_addr_t img = parent->elf.guest_base ? parent->elf.guest_base : GUEST_DYN_BASE;

    userland_fork_copy(child, parent, img, parent->guest_brk_ptr);
    userland_fork_copy(child, parent, GUEST_MMAP_BASE, parent->guest_bump);
    for (size_t i = 0; i < parent->guest_free_num; ++i) {
        userland_fork_zero(child, parent->guest_free[i].addr,
                           parent->guest_free[i].addr + parent->guest_free[i].size);
    }
    userland_fork_copy(child, parent, sp, parent->guest_stack_top);
}

/*
 * Host-side suspend/resume (rvvm_user_suspend()/rvvm_user_resume()).
 *
 * ctx->userland_suspend is both the requested state and the futex word the
 * parked vCPUs wait on: while it reads 1 a parked vCPU sits in
 * rvvm_futex_wait(&ctx->userland_suspend, 1, ...), so clearing it wakes them
 * all. ctx->userland_parked counts the vCPUs that are actually parked, which
 * lets rvvm_user_suspend() be a barrier instead of a fire-and-forget request.
 *
 * Bounded wait for the parked vCPUs, so a missed wakeup costs latency but can
 * never turn into a stuck vCPU. The futex wake does the real work.
 */
#define USERLAND_SUSPEND_POLL_NS (100 * 1000000ULL)

/*
 * How long rvvm_user_suspend() waits for the vCPUs to reach the park point. A
 * guest blocked in a host syscall (e.g. a read() waiting on input) cannot park
 * until that returns, so the barrier gives up instead of hanging the caller.
 */
#define USERLAND_SUSPEND_BARRIER_MS 200

/*
 * Park the calling guest thread while the process is suspended. Returns
 * immediately (one relaxed load) when the guest is not suspended, so it costs
 * nothing on the hot path.
 */
static void userland_park_if_suspended(rvvm_user_thread_t* thread)
{
    rvvm_userland_t* ctx = uctx();
    if (likely(atomic_load_uint32(&ctx->userland_suspend) == 0)) {
        return;
    }

    atomic_add_uint32(&ctx->userland_parked, 1);
#ifdef RVVM_USER_PARK_TRACE
    // Low-frequency (once per park/unpark) but still a debug aid, not
    // production logging - opt in when chasing suspend/resume races.
    RVVM_TRC(RVVM_TRC_JOB, "DBG park: guest thread parking (suspend=%u)", atomic_load_uint32(&ctx->userland_suspend));
#endif
    while (atomic_load_uint32(&ctx->userland_suspend) && !atomic_load_uint32(&thread->finished)) {
        rvvm_futex_wait(&ctx->userland_suspend, 1, USERLAND_SUSPEND_POLL_NS);
    }
#ifdef RVVM_USER_PARK_TRACE
    RVVM_TRC(RVVM_TRC_JOB, "DBG park: guest thread resumed");
#endif
    atomic_sub_uint32(&ctx->userland_parked, 1);
}

/* ============================================================
 * Job control: stopping and continuing an address space
 *
 * What a ^Z does to a job is park it - nothing is torn down, and SIGCONT
 * resumes it exactly where it stood. The mechanism is the same one a host
 * suspend uses (a word every vCPU parks on at its wrap-loop boundary), on a
 * word of its own: a host suspend must not read as a stopped job, and stopping
 * one session must not look like the launcher suspended the whole run.
 *
 * The granularity is the address space, which is the process: an in-process
 * fork() gives each process its own context (its threads are the only ones
 * registered in it), so "park this context" and "stop this process" are the
 * same act.
 * ============================================================ */

/* Park every vCPU of @ctx until userland_ctx_continue(). */
static void userland_ctx_stop(rvvm_userland_t* ctx)
{
    if (!ctx || atomic_load_uint32(&ctx->userland_stop_req)) {
        return;
    }
    atomic_store_uint32(&ctx->userland_stop_req, 1);
    spin_lock(&ctx->userland_threads_lock);
    vector_foreach(ctx->userland_threads, i) {
        rvvm_user_thread_t* thread = vector_at(ctx->userland_threads, i);
        if (thread->cpu) {
            // Break out of the interpreter at the next instruction boundary;
            // the wrap loop then parks on the word set above.
            riscv_hart_queue_pause(thread->cpu);
        }
    }
    spin_unlock(&ctx->userland_threads_lock);
    rvvm_futex_wake(&ctx->userland_stop_req, UINT32_MAX);
}

/* Resume an address space stopped by userland_ctx_stop(). */
static void userland_ctx_continue(rvvm_userland_t* ctx)
{
    if (!ctx || !atomic_load_uint32(&ctx->userland_stop_req)) {
        return;
    }
    atomic_store_uint32(&ctx->userland_stop_req, 0);
    rvvm_futex_wake(&ctx->userland_stop_req, UINT32_MAX);
}

/* Park the calling guest thread while its process is stopped. Like the suspend
 * counterpart this is one relaxed load on the hot path. */
static void userland_park_if_stopped(rvvm_user_thread_t* thread)
{
    rvvm_userland_t* ctx = uctx();
    if (likely(atomic_load_uint32(&ctx->userland_stop_req) == 0)) {
        return;
    }

    atomic_add_uint32(&ctx->userland_parked, 1);
    while (atomic_load_uint32(&ctx->userland_stop_req) && !atomic_load_uint32(&thread->finished)) {
        rvvm_futex_wait(&ctx->userland_stop_req, 1, USERLAND_SUSPEND_POLL_NS);
    }
    atomic_sub_uint32(&ctx->userland_parked, 1);
}

/*
 * Host-initiated suspend: stop every guest vCPU at an instruction boundary and
 * keep it stopped until rvvm_user_resume().
 *
 * Unlike rvvm_user_stop() this is fully reversible - nothing is marked
 * finished and no state is torn down. Each vCPU is kicked out of the
 * interpreter with a hart pause (which also wakes WFI sleepers), then parks in
 * its wrap loop; on resume it re-enters exactly where it left off.
 *
 * Safe to call from any thread while rvvm_user_linux() is running, and a no-op
 * when the guest is already suspended. Returns true if every registered vCPU
 * parked within USERLAND_SUSPEND_BARRIER_MS; false means at least one thread
 * is stuck in a blocking host syscall and will park once that returns.
 */
PUBLIC bool rvvm_user_suspend(rvvm_machine_t* machine)
{
    rvvm_userland_t* ctx = rvvm_userland_ctx(machine);
    if (!ctx) {
        return true; // No guest instance running
    }
    if (atomic_swap_uint32(&ctx->userland_suspend, 1)) {
        return true; // Already suspended
    }

    spin_lock(&ctx->userland_threads_lock);
    vector_foreach(ctx->userland_threads, i) {
        rvvm_user_thread_t* thread = vector_at(ctx->userland_threads, i);
        if (thread->cpu) {
            // Break out of the interpreter at the next instruction boundary
            riscv_hart_queue_pause(thread->cpu);
        }
    }
    spin_unlock(&ctx->userland_threads_lock);

    // Barrier: wait for the vCPUs to actually park. Recomputed every round so a
    // vCPU that registers (clone) or deregisters (exit) concurrently does not
    // make the count impossible to reach.
    for (uint32_t i = 0; i < USERLAND_SUSPEND_BARRIER_MS; ++i) {
        uint32_t total = 0;
        uint32_t parked = atomic_load_uint32(&ctx->userland_parked);
        spin_lock(&ctx->userland_threads_lock);
        total = vector_size(ctx->userland_threads);
        spin_unlock(&ctx->userland_threads_lock);
        if (parked >= total) {
            return true;
        }
        sleep_ms(1);
    }
    return false;
}

/*
 * Resume a guest suspended with rvvm_user_suspend(). Wakes every parked vCPU;
 * no-op when the guest is not suspended.
 */
PUBLIC void rvvm_user_resume(rvvm_machine_t* machine)
{
    rvvm_userland_t* ctx = rvvm_userland_ctx(machine);
    if (!ctx) {
        return; // No guest instance running
    }
    if (atomic_swap_uint32(&ctx->userland_suspend, 0) == 0) {
        return; // Was not suspended
    }
    rvvm_futex_wake(&ctx->userland_suspend, UINT32_MAX);
}

// True while the guest is suspended (requested; see rvvm_user_suspend())
PUBLIC bool rvvm_user_is_suspended(rvvm_machine_t* machine)
{
    rvvm_userland_t* ctx = rvvm_userland_ctx(machine);
    return ctx && atomic_load_uint32(&ctx->userland_suspend) != 0;
}

// True when every registered guest vCPU has reached the park point. Unlike
// rvvm_user_is_suspended() (which reports the request), this is the ground
// truth: it reads userland_parked - the counter each vCPU increments when it
// sits in rvvm_futex_wait() inside userland_park_if_suspended() - and
// compares it to the live thread count. A vCPU still inside a blocking host
// syscall has not parked; it will once the syscall returns and the main loop
// calls userland_park_if_suspended() on the next round. The same
// parked >= total test rvvm_user_suspend()'s barrier uses, just sampled once
// instead of polled.
PUBLIC bool rvvm_user_is_parked(rvvm_machine_t* machine)
{
    rvvm_userland_t* ctx = rvvm_userland_ctx(machine);
    if (!ctx) {
        return false;
    }
    if (atomic_load_uint32(&ctx->userland_suspend) == 0) {
        return false;
    }
    uint32_t parked = atomic_load_uint32(&ctx->userland_parked);
    spin_lock(&ctx->userland_threads_lock);
    uint32_t total = vector_size(ctx->userland_threads);
    spin_unlock(&ctx->userland_threads_lock);
    return parked >= total;
}

// True once the guest is past jump_start()'s console reset, i.e. actually
// running its own code. A host that feeds this guest's console from a thread of
// its own (the Win32 stdin pump) waits for it before delivering anything: that
// reset deliberately wipes the console state, type-ahead in the ring included,
// so bytes handed over earlier are discarded rather than queued.
PUBLIC bool rvvm_user_is_started(rvvm_machine_t* machine)
{
    rvvm_userland_t* ctx = rvvm_userland_ctx(machine);
    return ctx && atomic_load_uint32(&ctx->userland_started) != 0;
}

// Push/pop the calling guest thread onto its instance's registry. Called from
// the guest threads themselves, so the context comes from the TLS binding.
static void userland_thread_register(rvvm_user_thread_t* thread)
{
    rvvm_userland_t* ctx = uctx();
    spin_lock(&ctx->userland_threads_lock);
    vector_push_back(ctx->userland_threads, thread);
    spin_unlock(&ctx->userland_threads_lock);
}

static void userland_thread_unregister(rvvm_user_thread_t* thread)
{
    rvvm_userland_t* ctx = uctx();
    spin_lock(&ctx->userland_threads_lock);
    vector_foreach_back(ctx->userland_threads, i) {
        if (vector_at(ctx->userland_threads, i) == thread) {
            vector_erase(ctx->userland_threads, i);
            break;
        }
    }
    spin_unlock(&ctx->userland_threads_lock);
}

/*
 * Stop the guest threads of @proc: each is marked finished and, except for
 * @self (which unwinds through its own syscall path), kicked out of the
 * interpreter. @proc == NULL means every thread in the address space.
 */
static void userland_finish_threads(rvvm_userland_t* ctx, rvvm_process_t* proc, rvvm_user_thread_t* self)
{
    spin_lock(&ctx->userland_threads_lock);
    vector_foreach(ctx->userland_threads, i) {
        rvvm_user_thread_t* thread = vector_at(ctx->userland_threads, i);
        if (proc && thread->proc != proc) {
            continue;
        }
        atomic_store_uint32(&thread->finished, 1);
        if (thread != self && thread->cpu) {
            // Make the vCPU return from the interpreter loop promptly
            riscv_hart_queue_pause(thread->cpu);
        }
    }
    spin_unlock(&ctx->userland_threads_lock);
}

/*
 * Process-wide guest termination: fire the exit callback once, then stop every
 * guest vCPU in this address space. Threads other than @self get kicked out of
 * the interpreter loop via a hart pause and unwind in their own wrap loop; @self
 * unwinds via its syscall handling path.
 *
 * This is the *host's* run ending, not a guest process exiting: rvvm_user_stop()
 * comes through here too, and any process of the address space may still have
 * threads - a host stop takes them all down.
 */
/*
 * Every address space this run forked, taken down with it.
 *
 * A fork() gets a machine of its own, so nothing the run root does reaches it:
 * userland_finish_threads() below walks this ctx's registry, and a child keeps
 * its threads registered in its own. When the run ended, those machines were
 * simply left running and went when the host process did - no signal, no chance
 * to clean up, and userland_destroy() never called for any of them.
 *
 * SIGKILL and no waiting, which is the shape this stands in for: a cgroup being
 * torn down, not init exiting. It also keeps this non-blocking, which matters
 * because it runs on the very address space that is on its way out.
 *
 * Finishing the threads is what lets each child machine finish with itself:
 * rvvm_user_child_main() waits for its own registry to empty and calls
 * userland_destroy() when it does, so from here on the teardown is theirs and
 * this does not have to wait for it.
 *
 * The records are marked under the registry lock but the threads are finished
 * after that lock is dropped: userland_finish_threads() takes the child address
 * space's own thread lock, and telling the parent from under the registry lock
 * would come back around into it. No SIGCHLD either - the parent is the one
 * leaving, and there is nobody left to tell.
 */
#define USERLAND_FAMILY_KILL_BATCH 16
static void userland_kill_family(rvvm_userland_t* ctx)
{
    RVVM_TRC(RVVM_TRC_JOB, "family: run root %u taking down %u record(s)", ctx->pid,
             (unsigned)vector_size(ctx->procs));
    for (;;) {
        rvvm_userland_t* kids[USERLAND_FAMILY_KILL_BATCH];
        size_t           n    = 0;
        bool             more;

        spin_lock(&ctx->proc_lock);
        vector_foreach(ctx->procs, i) {
            rvvm_process_t* proc = vector_at(ctx->procs, i);
            if (n >= USERLAND_FAMILY_KILL_BATCH) {
                break;
            }
            /* child_ctx is what makes this a machine of its own; a process
             * without one is a thread of ours, and the caller already handles
             * those. An already-exited record is left for the next pass - the
             * mark is what the pass counts, so this terminates. */
            if (!proc->child_ctx || atomic_load_uint32(&proc->exited)) {
                continue;
            }
            userland_proc_exit(proc, userland_exit_status(128 + UAPI_SIGKILL));
            RVVM_TRC(RVVM_TRC_JOB, "family: pid=%u machine torn down with the run", proc->pid);
            kids[n++] = proc->child_ctx;
        }
        more = n == USERLAND_FAMILY_KILL_BATCH;
        spin_unlock(&ctx->proc_lock);

        for (size_t i = 0; i < n; i++) {
            userland_finish_threads(kids[i], NULL, NULL);
        }
        if (!more) {
            break;
        }
    }
}

static void userland_process_exit(rvvm_userland_t* ctx, int code, rvvm_user_thread_t* self)
{
    /* First, so nothing is still running by the time the host is told the run
     * ended. */
    userland_kill_family(ctx);

    if (atomic_swap_uint32(&ctx->userland_exit_reported, 1) == 0 && ctx->exit_callback) {
        // The machine goes with the code: rvvm_user_stop() may fire this on
        // the calling host thread, where no TLS hart exists to identify the
        // run from.
        ctx->exit_callback(ctx->machine, code);
    }

    userland_finish_threads(ctx, NULL, self);

    // Release vCPUs parked by rvvm_user_suspend(): they were told to finish
    // above but cannot see it while suspended, and must unwind like the rest.
    if (atomic_swap_uint32(&ctx->userland_suspend, 0)) {
        rvvm_futex_wake(&ctx->userland_suspend, UINT32_MAX);
    }

    // Unblock any thread parked in read(0) on the virtual TTY. Its wait is on a
    // host event, not on the interpreter, so the hart pause above cannot reach
    // it; it returns EOF and unwinds like every other guest thread.
    spin_lock(&ctx->tty_in_lock);
    ctx->tty_in_eof = true;
    spin_unlock(&ctx->tty_in_lock);
    rvvm_event_wake(&ctx->tty_in_event);
}

/*
 * exit(2) / exit_group(2): leave @self's process with @status.
 *
 * The status is recorded first, in the registry, because a parent blocked in
 * wait4() may be woken by it the moment it lands.
 *
 * Whether the host's run ends here is what run_root says, and that is not the
 * same question as "is this the main thread": the process the host launched is
 * the run (its exit fires the host's callback, or - without one - is the host
 * process's own exit status, which is how a fork()ed child's status reaches its
 * parent's wait4()). A process living inside this address space is a child of
 * the run, and its exit must leave the run alone.
 */
static void userland_exit_process(rvvm_userland_t* ctx, int code, rvvm_user_thread_t* self)
{
    rvvm_process_t* proc = self ? self->proc : NULL;

    if (proc) {
        userland_proc_exit(proc, userland_exit_status(code));
        /* The parent may run in an address space of its own (an in-process
         * fork() gives the child one), so this is where a shell blocked in a
         * wait for its job, or sitting at the prompt, learns it finished. */
        userland_notify_parent(ctx, proc, UAPI_SIGCHLD);
        /* Reparent: a process that just exited can no longer wait4(), so its
         * dead children are orphans — reap them now. And if its own parent is
         * already gone or a zombie, it too will never be reaped — reap it
         * eagerly so it does not leak in the registry. */
        userland_reap_orphan_zombies(ctx, proc);
        if (!proc->run_root && !userland_parent_alive(proc)) {
                RVVM_TRC(RVVM_TRC_JOB, "reap orphan: pid=%u ppid=%u (parent gone)",
                          proc->pid, proc->ppid);
            /* A parent address space that is gone left this record with a NULL
             * parent_ctx (see userland_detach_procs), so there is no registry
             * of its own to drop it from - this one filed it too, and is where
             * it goes. */
            userland_proc_forget(proc->parent_ctx ? proc->parent_ctx : ctx, proc);
        }
    }

    if (!proc || proc->run_root) {
        RVVM_TRC(RVVM_TRC_JOB, "exit_early: ctx=%p proc=%p run_root=%d", (void*)ctx, (void*)proc, proc ? (int)proc->run_root : -1);
        if (ctx->exit_callback) {
            /* An embedded host owns the run: tell it and let it tear down. */
            userland_process_exit(ctx, code, self);
        } else {
            /* No host: this process *is* the program the host started, so its
             * exit status is the host process's. */
            _Exit(code);
        }
        return;
    }

    /* A process inside this address space: only its own threads unwind.
     * Linux closes every file descriptor when a process exits — a dup'd
     * socket the child inherited but never closed would otherwise keep the
     * ref count on the underlying SOCKET above zero, so closesocket() in
     * the parent never sends a FIN.  Sweep the table here. */
    userland_fd_dump(ctx, "exit");
    int n_closed = 0;
    for (int fd = 0; fd < USERLAND_FD_TABLE_MAX; ++fd) {
        if (ctx->fds[fd].used) {
            userland_fd_close(ctx, fd);
            n_closed++;
        }
    }
    userland_finish_threads(ctx, proc, self);
}

/*
 * Host-initiated stop: the win32 launcher's Stop falls back to this when a
 * guest ignores the Android lifecycle teardown (a guest that never polls
 * APP_CMD_DESTROY, or one wedged in its own loop).
 *
 * It goes through the guest-exit path with self == NULL. The caller is not a
 * guest thread, so no thread is exempt: every guest thread - the guest main
 * thread included - is paused and marked finished, then breaks out of its wrap
 * loop and unwinds through the normal cleanup. That makes this a clean stop
 * rather than a TerminateThread() on live interpreter state.
 */
PUBLIC void rvvm_user_stop(rvvm_machine_t* machine, int exit_code)
{
    rvvm_userland_t* ctx = rvvm_userland_ctx(machine);
    if (!ctx) {
        return; // No guest instance running
    }
    userland_process_exit(ctx, exit_code, NULL);
}

/*
 * Wait (bounded) for all guest threads to deregister themselves.
 * Returns true once the registry is empty.
 */
static bool userland_threads_gone(rvvm_userland_t* ctx, uint32_t timeout_ms)
{
    while (timeout_ms--) {
        bool empty = false;
        spin_lock(&ctx->userland_threads_lock);
        empty = vector_size(ctx->userland_threads) == 0;
        spin_unlock(&ctx->userland_threads_lock);
        if (empty) return true;
        sleep_ms(1);
    }
    return false;
}

/* ============================================================
 * Memory read/write helpers for Guest↔Host data transfer
 * ============================================================ */

/*
 * Read data from Guest memory into Host buffer.
 * @param cpu      Hart context (for guest memory access)
 * @param guest_addr  Guest virtual address to read from
 * @param host_buf Host buffer to write into
 * @param size     Number of bytes to read
 * @return         0 on success, -1 on failure
 */
static int guest_read_mem(rvvm_hart_t* cpu, uint64_t guest_addr, void* host_buf, size_t size)
{
    (void)cpu;
    // Try the single-pointer path first: for a range that is still contiguous in
    // the shared base this is a bounds check and a memcpy, with no per-page work
    // and no copying beyond the one the caller asked for. Only a range that
    // straddles the shared/private boundary pays the page walk, which is what
    // keeps a large guest read() in a freshly forked process free.
    const void* src = to_ptr_sz(guest_addr, size);
    if (likely(src != NULL)) {
        memcpy(host_buf, src, size);
        return 0;
    }
    // Not contiguous. Distinguish "not contiguous" from "bad address": re-check
    // the bounds, because only the second is an error the guest should see.
    rvvm_machine_t* machine = cur_machine();
    if (machine && (guest_addr >= machine->mem.addr) &&
        ((size_t)(guest_addr - machine->mem.addr) < machine->mem.size) &&
        (size <= machine->mem.size - (size_t)(guest_addr - machine->mem.addr))) {
        guest_copy_read((rvvm_addr_t)guest_addr, host_buf, size);
        return 0;
    }
    return -1;
}

/*
 * Write data from Host buffer into Guest memory.
 * @param cpu      Hart context (for guest memory access)
 * @param guest_addr  Guest virtual address to write to
 * @param host_buf Host buffer to read from
 * @param size     Number of bytes to write
 * @return         0 on success, -1 on failure
 */
static int guest_write_mem(rvvm_hart_t* cpu, uint64_t guest_addr, const void* host_buf, size_t size)
{
    (void)cpu;
    if (likely(size == 0)) {
        return 0;
    }
    // Unsharing is idempotent, so the single-pointer path is safe to take for a
    // write too: it hands back one pointer when the range can be made contiguous,
    // and the page walk below is what unshares the rest anyway.
    void* dst = to_ptr_sz_wr(guest_addr, size);
    if (likely(dst != NULL)) {
        memcpy(dst, host_buf, size);
        return 0;
    }
    if (guest_copy_write((rvvm_addr_t)guest_addr, host_buf, size)) {
        return 0;
    }
    return -1;
}

/*
 * Read a NUL-terminated string from Guest memory.
 * @param cpu      Hart context
 * @param guest_addr  Guest virtual address of string
 * @param host_buf Host buffer to store string
 * @param max_len  Maximum length of string (including NUL)
 * @return         Number of bytes copied, or -1 on failure
 */
static int guest_read_str(rvvm_hart_t* cpu, uint64_t guest_addr, char* host_buf, size_t max_len)
{
    (void)cpu;
    if (max_len == 0) {
        return -1;
    }
    const char* src = (const char*)to_ptr_sz(guest_addr, max_len);
    if (!src) {
        return -1;
    }
    size_t i;
    for (i = 0; i < max_len - 1; i++) {
        host_buf[i] = src[i];
        if (src[i] == 0) break;
    }
    host_buf[i] = 0;
    return (int)i;
}

/* Main execution loop (Run the user CPU, handle syscalls) */
static void* rvvm_user_thread_wrap(void* arg);

/* execve() is handled inside that loop, while the process-image helpers it needs
 * are defined further down (they build on the stack builder at the end of this
 * file). Declared here rather than moving the whole block up: the loop is what
 * calls them, so this is where the dependency really points.
 *
 * GUEST_EXEC_ARGV_MAX caps an argv/envp vector from the guest: past it an
 * execve() fails with EFAULT instead of being silently truncated. */
#define GUEST_EXEC_ARGV_MAX 256
static bool rvvm_sys_execve(rvvm_hart_t* cpu, rvvm_user_thread_t* thread, char* path_buf,
                            rvvm_addr_t path, rvvm_addr_t uargv, rvvm_addr_t uenvp);

// We can't touch the native brk heap since it would likely blow up the process
static rvvm_addr_t rvvm_sys_brk(rvvm_addr_t brk_new)
{
    rvvm_userland_t* ctx = uctx();
    spin_lock(&ctx->brk_lock);
    if (ctx->guest_brk_start && brk_new >= ctx->guest_brk_start && brk_new <= ctx->guest_brk_end) {
        if (brk_new > ctx->guest_brk_ptr) {
            // Newly allocated brk memory should be zeroed
            memset(to_ptr_wr(ctx->guest_brk_ptr), 0, brk_new - ctx->guest_brk_ptr);
        }
        ctx->guest_brk_ptr = brk_new;
    } else if (brk_new) {
        rvvm_warn("invalid brk %llx, heap %llx..%llx!", (unsigned long long)brk_new,
                  (unsigned long long)ctx->guest_brk_start, (unsigned long long)ctx->guest_brk_end);
    }
    rvvm_addr_t brk_ret = ctx->guest_brk_ptr;
    spin_unlock(&ctx->brk_lock);
    return brk_ret;
}

#define UAPI_CLONE_VM             0x00000100
#define UAPI_CLONE_VFORK          0x00004000
#define UAPI_CLONE_SETTLS         0x00080000
#define UAPI_CLONE_PARENT_SETTID  0x00100000
#define UAPI_CLONE_CHILD_CLEARTID 0x00200000
#define UAPI_CLONE_CHILD_SETTID   0x01000000

#define UAPI_CLONE_INVALID_THREAD_FLAGS 0x7E02F000

/* The child of a host fork() has exactly one thread - the one that called fork -
 * and the locks it inherited are copies that may have been held by threads which
 * do not exist here. Both are reset, or the child would wait forever on a lock
 * nobody can release, and would try to pause the harts of threads it never had.
 *
 * This is the same reason the process tree is reset separately (see
 * userland_procs_reset): everything the copy describes belongs to the parent. */
/* The context of a fork()ed child: what a fork inherits, and nothing else. */
static rvvm_userland_t* userland_child_create(rvvm_userland_t* parent, uint32_t pid)
{
    rvvm_machine_t* machine = rvvm_create_userland(parent->machine->rv64 ? "rv64" : "rv32");
    if (!machine) {
        return NULL;
    }
    rvvm_userland_t* ctx = safe_new_obj(rvvm_userland_t);
    ctx->machine      = machine;
    ctx->pid          = pid;   // the owner its traces and /proc entry name
    /* The id space is the run's, not this address space's: the child keeps
     * drawing from the same counter its parent does, which is what makes a pid
     * unique across the whole fork tree instead of only down one branch. */
    ctx->taskids      = parent->taskids;
    userland_taskids_ref(ctx->taskids);
    vector_init(ctx->children);

    /* Filesystem view and credentials: to the guest's files this is the same
     * process. The prefix is copied, since the parent's string may be its own. */
    ctx->run_start_ns = parent->run_start_ns;
    ctx->fake_root    = parent->fake_root;
    ctx->fake_uid     = parent->fake_uid;
    ctx->fake_euid    = parent->fake_euid;
    ctx->fake_gid     = parent->fake_gid;
    ctx->fake_egid    = parent->fake_egid;
    ctx->umask        = parent->umask;
    /* A grant of the hostfs capability is part of the run, not of one process:
     * a mount(2) is normally issued by a forked child (busybox mount is one),
     * and a child that did not inherit the grant would see every hostfs mount
     * refused even though its parent's host allowed it. */
    ctx->guest_hostfs_allowed = parent->guest_hostfs_allowed;
    memcpy(ctx->rlim_cur, parent->rlim_cur, sizeof(ctx->rlim_cur));
    memcpy(ctx->rlim_max, parent->rlim_max, sizeof(ctx->rlim_max));
    if (parent->prefix_path) {
        size_t len = rvvm_strlen(parent->prefix_path) + 1;
        ctx->prefix_owned = safe_new_arr(char, len);
        memcpy(ctx->prefix_owned, parent->prefix_path, len);
        ctx->prefix_path = ctx->prefix_owned;
    }
    /* root= is copied for the same reason and because it has to be: a session's
     * shell forks, and a fork that lost the chroot would be a program running
     * outside the root its run was given - which for a per-app root= is the whole
     * isolation, gone in the child. Copied through the setter so the child's view
     * is rebuilt from the same normalized string this one holds. */
    if (parent->guest_root_path) {
        rvvm_user_set_guest_root(machine, parent->guest_root_path);
    }
    rvvm_strlcpy(ctx->cwd, parent->cwd, sizeof(ctx->cwd));
    /* The UTS name is the namespace's, so a fork()ed process sees the same
     * hostname - and a sethostname() in either one stays visible to both. */
    ctx->utsns = parent->utsns;
    userland_utsns_ref(ctx->utsns);

    /* The same asset mount: the ops are the host's and outlive any run. The
     * descriptors this context hands out are its own to sweep. */
    ctx->asset_ops  = parent->asset_ops;
    ctx->asset_user = parent->asset_user;

    /* The same rootfs archive. The index and its hidden set are shared with the
     * parent for now: the emulator's fork copies the address space, and the two
     * keep seeing one namespace. */
    ctx->shadow = parent->shadow;
    /* The view too, and unconditionally. Copying only the index pointer leaves
     * the child's shadow_view.shadow NULL, and shadow_follow_path() reads the
     * view - so every forked child stopped resolving symlinks and /bin/sh came
     * back ENOENT from execve() while the parent, still whole, was fine. It
     * looked like a root= problem because that is where the view is otherwise
     * rebuilt, and it only showed up in a run whose guest forks: vpsessiond's
     * system() is the first thing in the tree that does.
     *
     * Rebuilt from the parent's ROOT rather than copied, so there is one place
     * that decides what a view is - and the root is copied just after, which is
     * why the order here is view first. */
    vp_shadow_view_init(&ctx->shadow_view, ctx->shadow, parent->guest_root_path);
    /* The mount namespace too, by reference and not by copy - see
     * rvvm_mount_ns_t. A child shares the namespace it was forked into, which is
     * the whole point: busybox's mount is a child that mounts and exits, and the
     * mount has to outlive it to be a mount at all. */
    userland_mountns_ref(parent->mountns);
    ctx->mountns = parent->mountns;

    /* Console output goes through the same sink, so a child's writes reach the
     * console its parent was started on. Its bytes are not parsed into the
     * parent's console session: that session belongs to the run, and the child
     * is not the run. */
    ctx->console_sink = parent->console_sink;

    /* Signal dispositions are inherited; a pending signal is not. */
    memcpy(ctx->siga, parent->siga, sizeof(ctx->siga));

    /* Job control: the family link the process-group search walks (a ^C on the
     * terminal has to reach groups that live in address spaces other than the
     * one that reads the keyboard), and the console's foreground group - the
     * child answers to the same terminal the parent does. */
    ctx->parent_ctx  = parent;
    /* The pid namespace is wider than the immediate parent: reparenting to init
     * on Linux keeps an orphan in it, and this is what lets one still reach its
     * former relatives (`timeout`'s watchdog killing the command it wraps after
     * the process in between has exited). Cached here so detaching the parent
     * does not shrink the family to the orphan itself. */
    ctx->family_root_ctx = parent->family_root_ctx
                         ? parent->family_root_ctx : parent;
    /* ...and the other half of that link, filed on the parent: it is the only
     * record of this address space that outlives the parent (see the children
     * field, and userland_detach_family). */
    spin_lock(&parent->children_lock);
    vector_push_back(parent->children, ctx);
    spin_unlock(&parent->children_lock);
    ctx->tty_fg_pgid = parent->tty_fg_pgid;

    /* The controlling terminal is inherited like the terminal itself: a command
     * the shell runs keeps the session's terminal as its own, which is why
     * open("/dev/tty") in a job reaches the pty its session was started on. A
     * child that means to lead a session of its own drops it with setsid(). */
    ctx->ctty = parent->ctty;
    if (ctx->ctty) {
        userland_pty_ref(ctx->ctty, false);
    }

    /* Allocator and heap: the child continues where the parent was. */
    ctx->guest_bump       = parent->guest_bump;
    ctx->guest_mmap_end   = parent->guest_mmap_end;
    ctx->guest_stack_base = parent->guest_stack_base;
    ctx->guest_stack_top  = parent->guest_stack_top;
    ctx->guest_brk_start  = parent->guest_brk_start;
    ctx->guest_brk_end    = parent->guest_brk_end;
    ctx->guest_brk_ptr    = parent->guest_brk_ptr;
    ctx->guest_free_num   = parent->guest_free_num;
    for (size_t i = 0; i < parent->guest_free_num; ++i) {
        ctx->guest_free[i] = parent->guest_free[i];
    }
    userland_fd_table_init(ctx);

    /* The images are the parent's: their host pointers belong to the parent's
     * buffer, so they are not carried over - an execve() in the child reloads
     * them against the child's own window. */
    rvvm_strlcpy(ctx->main_elf_path, parent->main_elf_path, sizeof(ctx->main_elf_path));
    rvvm_strlcpy(ctx->interp_elf_path, parent->interp_elf_path, sizeof(ctx->interp_elf_path));
    rvvm_strlcpy(ctx->main_guest_path, parent->main_guest_path, sizeof(ctx->main_guest_path));

    /* The child is running from the moment it is spawned. */
    atomic_store_uint32(&ctx->userland_started, 1);

    machine->userdata = ctx;
    return ctx;
}

/* The child of an in-process fork(), as its host thread sees it: run the vCPU
 * until the process exits, then tear the machine down.
 *
 * There is no exit callback on this side - the status went to the parent through
 * the registry - and no share of the host's window/audio bridge to hand back. */
static void userland_destroy(rvvm_machine_t* machine);
static void* rvvm_user_child_main(void* arg)
{
    rvvm_user_thread_t* thread = arg;
    rvvm_machine_t* machine = thread->cpu->machine;

    rvvm_user_thread_wrap(thread);

    rvvm_userland_t* ctx = rvvm_userland_ctx(machine);
    if (ctx && userland_threads_gone(ctx, 1000)) {
        tls_userland = NULL;
        userland_destroy(machine);
    } else {
        rvvm_warn("fork: child threads linger, leaking the machine");
        /* Name what they are parked in - that is the only clue the leak leaves,
         * and it is what decides whether a wait still needs slicing. */
        if (ctx) {
            spin_lock(&ctx->userland_threads_lock);
            vector_foreach (ctx->userland_threads, i) {
                rvvm_user_thread_t* t = vector_at(ctx->userland_threads, i);
                rvvm_warn("  tid=%u pid=%u parked in %s", t->tid,
                          t->proc ? t->proc->pid : 0,
                          t->wait_note ? t->wait_note : "(guest code)");
            }
            spin_unlock(&ctx->userland_threads_lock);
        }
    }
    return NULL;
}

// long sys_clone(unsigned long flags, void *stack, int *parent_tid, unsigned long tls, int *child_tid);
static int rvvm_sys_clone(rvvm_user_thread_t* self, rvvm_hart_t* cpu, uint32_t flags, size_t stack,
                          uint32_t* parent_tid, size_t tls, uint32_t* child_tid)
{
    rvvm_userland_t* ctx = uctx();

    if ((flags & UAPI_CLONE_VM) && !(flags & UAPI_CLONE_VFORK)) {
        if (flags & UAPI_CLONE_INVALID_THREAD_FLAGS) {
            rvvm_warn("sys_clone(): Invalid flags %x", flags);
            return -UAPI_EINVAL;
        }

        rvvm_user_thread_t* thread = safe_new_obj(rvvm_user_thread_t);
        thread->cpu = rvvm_create_user_thread(cpu->machine);

        // Clone all CPU state
        for (size_t i=1; i<32; ++i) {
            rvvm_write_cpu_reg(thread->cpu, RVVM_REGID_X0 + i, rvvm_read_cpu_reg(cpu, RVVM_REGID_X0 + i));
        }
        for (size_t i=0; i<32; ++i) {
            rvvm_write_cpu_reg(thread->cpu, RVVM_REGID_F0 + i, rvvm_read_cpu_reg(cpu, RVVM_REGID_F0 + i));
        }

        // Land after syscall entry
        rvvm_write_cpu_reg(thread->cpu, RVVM_REGID_PC, rvvm_read_cpu_reg(cpu, RVVM_REGID_PC) + 4);

        // Set guest stack pointer
        rvvm_write_cpu_reg(thread->cpu, RVVM_REGID_X0 + 2, stack);

        if (flags & UAPI_CLONE_SETTLS) {
            // Set guest TLS register
            rvvm_write_cpu_reg(thread->cpu, RVVM_REGID_X0 + 4, tls);
        }

        // Return 0 in cloned thread
        rvvm_write_cpu_reg(thread->cpu, RVVM_REGID_X0 + 10, 0); // a0

        // A thread of the calling process, and it lives as long as the process does
        thread->proc = userland_proc_ref(self->proc);
        /* Its guest-visible id is handed out here: the id is what clone() returns
         * and what the new thread reports as its own tid. */
        thread->tid  = userland_task_id_alloc(ctx);

        /* Both tid words are written before the thread runs. CLONE_CHILD_SETTID
         * used to be written by the child itself, from a field the parent set
         * right after spawning it - a race the child could lose, leaving the
         * guest's tid word untouched. */
        if ((flags & UAPI_CLONE_PARENT_SETTID) && parent_tid) {
            atomic_store_uint32(parent_tid, thread->tid);
        }
        if ((flags & UAPI_CLONE_CHILD_SETTID) && child_tid) {
            atomic_store_uint32(child_tid, thread->tid);
        }
        if (flags & UAPI_CLONE_CHILD_CLEARTID) {
            thread->child_cleartid = child_tid;
        }

        // Spawn the thread using portable RVVM thread facilities
        thread_detach(rvvm_thread_create_ex(rvvm_user_thread_wrap, thread, 0));
        return (int)thread->tid;
    }

    /* Process creation (fork(), and vfork() with the same memory semantics).
     *
     * The child is a new machine in this host process: a fresh guest address
     * space carrying the parent's mapped ranges, one vCPU continuing at the
     * instruction after the ecall, and its own context (see userland_child_create
     * for what a fork carries over and what it does not). The host process is not
     * touched at all, which is the point: it is what makes fork work on the hosts
     * that have no fork() of their own, and what stops a guest fork from
     * duplicating a window, an audio stream or an entire Android app. */
    uint32_t child_pid  = userland_task_id_alloc(ctx);
    uint32_t parent_pid = self->proc ? self->proc->pid : USERLAND_ROOT_PARENT_ID;
    bool     vfork      = (flags & UAPI_CLONE_VFORK) != 0;
    /* Job control is inherited like the terminal itself: a command the shell
     * runs belongs to the shell's session, and starts in the shell's group (the
     * shell then moves it into a group of its own with setpgid). */
    uint32_t child_pgid = self->proc ? self->proc->pgid : child_pid;
    uint32_t child_sid  = self->proc ? self->proc->sid  : child_pid;

    /* One record, held by both registries: the parent's wait4() finds it here,
     * and the child marks its own exit on the very same object. */
    rvvm_process_t* record = userland_proc_create(ctx, child_pid, parent_pid, 0, false,
                                                  child_pgid, child_sid);
    /* Where SIGCHLD and the wait-status wakeups have to go: the parent runs in
     * the context that just called clone(), not in the child's new one. */
    record->parent_ctx = ctx;
    /* The child starts as a copy of the parent's image (it execve()s to change
     * it), so /proc reports the same command until then. */
    if (self->proc) {
        memcpy(record->comm, self->proc->comm, sizeof(record->comm));
        memcpy(record->cmdline, self->proc->cmdline, sizeof(record->cmdline));
        record->cmdline_len = self->proc->cmdline_len;
    }

    rvvm_userland_t* child = userland_child_create(ctx, child_pid);
    if (!child) {
        userland_proc_forget(ctx, record);
        userland_proc_unref(record);
        return -UAPI_ENOMEM;
    }
    userland_proc_register(child, record);
    record->child_ctx = child;
        RVVM_TRC(RVVM_TRC_JOB, "fork: parent=%u child=%u", parent_pid, child_pid);

    /* The child's descriptors: the parent's slots, never host-closed by the
     * child (see userland_fd_close). */
    userland_fd_table_inherit(child, ctx);

    /* The child's console is the run's console, not a new one: the session
     * belongs to the host and outlives every process of the run (a shell's
     * children - `stty`, `vi`, a pipeline - ask it for isatty(), the window
     * size and the terminal modes, and each would otherwise get a private
     * screen of its own, or an ENOTTY that makes them think there is no
     * terminal at all). Never owned: freeing it is the host's. */
    child->tty       = ctx->tty;
    child->tty_owned = false;

    /* One vCPU, continuing right after the ecall, wearing the child's pid as its
     * tid (the surviving thread leads the new process, as on Linux). */
    rvvm_user_thread_t* thread = safe_new_obj(rvvm_user_thread_t);
    thread->cpu = rvvm_create_user_thread(child->machine);
    thread->proc = userland_proc_ref(record);
    thread->tid  = child_pid;

    for (size_t i = 1; i < 32; ++i) {
        rvvm_write_cpu_reg(thread->cpu, RVVM_REGID_X0 + i, rvvm_read_cpu_reg(cpu, RVVM_REGID_X0 + i));
    }
    for (size_t i = 0; i < 32; ++i) {
        rvvm_write_cpu_reg(thread->cpu, RVVM_REGID_F0 + i, rvvm_read_cpu_reg(cpu, RVVM_REGID_F0 + i));
    }
    /* Land after the syscall entry, and report 0 as fork() does in the child. */
    rvvm_write_cpu_reg(thread->cpu, RVVM_REGID_PC, rvvm_read_cpu_reg(cpu, RVVM_REGID_PC) + 4);
    rvvm_write_cpu_reg(thread->cpu, RVVM_REGID_X0 + 10, 0);

    /* The child's stack pointer is the one clone() was handed, whenever it was
     * handed one - the thread path above has always done this, and a caller that
     * builds a child stack depends on it. musl's __clone (riscv64/clone.s) is
     * the case that matters: it aligns the stack it was given, stores the entry
     * function and its argument in the top 16 bytes, and the child reads them
     * straight back off sp. Left on the parent's sp, the child reads whatever the
     * parent's frame happens to hold there - for a posix_spawn()/system() stack,
     * which the parent has just written and which nothing else has touched, that
     * is two zero words, and the child calls address 0.
     *
     * fork() passes no stack and expects the child to keep the parent's, so this
     * only moves sp when there is one to move to. */
    rvvm_addr_t parent_sp = rvvm_read_cpu_reg(cpu, RVVM_REGID_X0 + 2);
    if (stack) {
        rvvm_write_cpu_reg(thread->cpu, RVVM_REGID_X0 + 2, stack);
    }

    /* A child stack below the parent's sp is outside the range the copy walks
     * (which starts at the parent's sp), and the child is about to read the top
     * of it. Start the copy at whichever of the two is lower. */
    userland_fork_memory(child, ctx, (stack && stack < parent_sp) ? stack : parent_sp);

    child->userland_main_thread = thread;
    thread_detach(rvvm_thread_create_ex(rvvm_user_child_main, thread, 0));

    if (vfork) {
        /* The parent stops until the child execs or exits: the contract vfork()
         * callers write against. Here the child has its own copy of the memory,
         * so the park is about ordering rather than about memory safety - but it
         * is what makes `vfork(); execve();` behave the way its author expects. */
        while (!atomic_load_uint32(&record->vfork_done) && !atomic_load_uint32(&self->finished)) {
            rvvm_event_wait(&record->exit_event, USERLAND_WAIT_POLL_NS);
        }
    }

    /* Our own reference goes: the two registries hold the record now. */
    userland_proc_unref(record);
    return (int)child_pid;
}

/* wait4(2) options the emulator acts on; the rest are forwarded to the host for
 * a host-backed child. WUNTRACED/WCONTINUED are what job control is built on:
 * the first is how a shell learns a job stopped (^Z), the second that one was
 * continued. */
#define UAPI_WNOHANG    1
#define UAPI_WUNTRACED  2
#define UAPI_WCONTINUED 8

/* Does @proc match the wait4(2) selector? A pid of 0 or -1 names any child of
 * the caller, and one below -1 names a process group. */
static bool userland_wait_matches(rvvm_process_t* proc, int32_t upid)
{
    if (upid > 0) {
        return (int32_t)proc->pid == upid;
    }
    if (upid < -1) {
        return proc->pgid == (uint32_t)(-upid);
    }
    return true;
}

/* Is there something to report about @proc right now? A stopped child is only
 * reported to a WUNTRACED wait and only once per stop; a continue only to a
 * WCONTINUED one. */
static bool userland_wait_reportable(rvvm_process_t* proc, bool want_stop, bool want_cont)
{
    if (atomic_load_uint32(&proc->exited)) {
        return true;
    }
    if (want_stop && atomic_load_uint32(&proc->stopped) &&
        !atomic_load_uint32(&proc->stop_reported)) {
        return true;
    }
    return want_cont && atomic_load_uint32(&proc->continued);
}

/* wait4(2), served from the process registry.
 *
 * A guest pid is never handed to the host: the filter is resolved against our own
 * processes, and a host wait is only ever asked about a host process this
 * instance forked itself (the host_pid a host-backed child carries). That is what
 * keeps wait4(-1, ...) from reaping some host child of the emulator which the
 * guest knows nothing about.
 *
 * @status and @rusage point into guest memory (already validated by the caller).
 */
static rvvm_addr_t rvvm_sys_wait4(rvvm_userland_t* ctx, rvvm_user_thread_t* self, int32_t upid,
                                  int* status, int options, void* rusage)
{
    rvvm_process_t* self_proc  = self->proc;
    bool            nohang     = (options & UAPI_WNOHANG) != 0;
    bool            want_stop  = (options & UAPI_WUNTRACED) != 0;
    bool            want_cont  = (options & UAPI_WCONTINUED) != 0;

        DO_ONCE(RVVM_TRC(RVVM_TRC_JOB, "job: wait4(pid=%d opt=%x) from pid=%u",
                  upid, options, self_proc ? self_proc->pid : 0));
    if (!self_proc) {
        return -UAPI_ECHILD;
    }

    for (;;) {
        rvvm_process_t* child = NULL;   // One with something to report now
        rvvm_process_t* spare = NULL;   // A live one, to block on
        int             report = 0;     // The status word to hand back

        spin_lock(&ctx->proc_lock);
        vector_foreach(ctx->procs, i) {
            rvvm_process_t* proc = vector_at(ctx->procs, i);
            if (proc->ppid != self_proc->pid || !userland_wait_matches(proc, upid)) {
                continue;
            }
            if (atomic_load_uint32(&proc->exited)) {
                child  = userland_proc_ref(proc);
                report = proc->exit_status;
                break;
            }
            /* A stop is reported once per stop, and a continue once per resume:
             * consuming them here is what makes a second wait4() on the same
             * event block, as it does on Linux. */
            if (want_stop && atomic_load_uint32(&proc->stopped) &&
                !atomic_load_uint32(&proc->stop_reported)) {
                child  = userland_proc_ref(proc);
                report = userland_stop_status(proc->stop_signal);
                atomic_store_uint32(&proc->stop_reported, 1);
                break;
            }
            if (want_cont && atomic_load_uint32(&proc->continued)) {
                child  = userland_proc_ref(proc);
                report = userland_cont_status();
                atomic_store_uint32(&proc->continued, 0);
                break;
            }
            if (!spare) {
                spare = userland_proc_ref(proc);
            }
        }
        spin_unlock(&ctx->proc_lock);

        if (!child && !spare) {
            /* Nothing of ours matches: what Linux reports for a pid that is not
             * one of our children, and for one that was already reaped. */
                RVVM_TRC(RVVM_TRC_JOB, "wait4: ECHILD self=%u upid=%d procs=%u",
                          self_proc->pid, upid, (unsigned)vector_size(ctx->procs));
                spin_lock(&ctx->proc_lock);
                vector_foreach(ctx->procs, i) {
                    rvvm_process_t* proc = vector_at(ctx->procs, i);
                    RVVM_TRC(RVVM_TRC_JOB, "  proc pid=%u ppid=%u exited=%u host_pid=%d",
                              proc->pid, proc->ppid,
                              atomic_load_uint32(&proc->exited), proc->host_pid);
                }
                spin_unlock(&ctx->proc_lock);
            return -UAPI_ECHILD;
        }
        if (child) {
            /* Something to report without blocking: an exit, which reaps, or a
             * stop/continue the caller asked to hear about, which does not - the
             * child is still there and will be waited for again. */
            userland_proc_unref(spare);
            if (!atomic_load_uint32(&child->exited)) {
                uint32_t cpid = child->pid;
                userland_proc_unref(child);
                if (status) {
                    *status = report;
                }
                return cpid;
            }
        } else {
            child = spare;
        }

        if (atomic_load_uint32(&child->exited)) {
            /* Reap: the zombie is consumed here, so the id may be handed out
             * again - and not before, or a guest could see two children under
             * one pid. */
            int      code = child->exit_status;
            uint32_t cpid = child->pid;
            userland_proc_forget(ctx, child);   // Drops the reference we hold
            if (status) {
                *status = code;
            }
            return cpid;
        }

        if (nohang) {
            userland_proc_unref(child);
            return 0;
        }

        /* A wait is a blocking syscall: the guest's own interrupts have to be
         * able to cut it short, or a shell waiting for a child would be deaf to
         * a ^C, and a stop request would leave this vCPU parked in it. */
        if (atomic_load_uint32(&self->finished) || atomic_load_uint32(&ctx->sig_pending)) {
            userland_proc_unref(child);
            return -UAPI_EINTR;
        }

        if (child->host_pid) {
            /* A host process of its own (the hosts that can fork()): let the host
             * block, then translate both ways - the record carries the id the
             * guest knows and the one the host knows. */
            pid_t    hpid    = (pid_t)child->host_pid;
            uint32_t gpid    = child->pid;
            int      hstatus = 0;
            userland_proc_unref(child);

            pid_t ret = wait4(hpid, &hstatus, options, rusage);
            if (ret < 0) {
                return errno_ret(-1);
            }
            if (ret == 0) {
                return 0;   // WNOHANG, and the child has not exited
            }
            if (status) {
                *status = hstatus;
            }
            rvvm_process_t* dead = userland_proc_find(ctx, gpid);
            if (dead) {
                userland_proc_forget(ctx, dead);
            }
            return gpid;
        }

        /* A process living in this address space: wait for its exit, holding our
         * reference so the record cannot go away under the wait.
         *
         * A bounded poll rather than a sleep on the exit event: the event wait
         * is what a wake must interrupt, and this loop is where a missed one
         * would hang a shell's wait(2) forever - which is exactly what happened
         * on win32, where the emulated futex behind rvvm_event_wait() did not
         * return on either the wake or its own timeout. The re-scan is the
         * design anyway (a wake another waiter took costs one interval), so the
         * poll costs nothing but the 100 ms granularity of USERLAND_WAIT_POLL_NS,
         * and the interrupt checks below stay live. */
        while (!userland_wait_reportable(child, want_stop, want_cont) &&
               !atomic_load_uint32(&self->finished) &&
               !atomic_load_uint32(&ctx->sig_pending)) {
            sleep_ns(USERLAND_WAIT_POLL_NS);
        }
        userland_proc_unref(child);
        /* ...and scan again: what woke this may be reportable now. */
    }
}

#define UAPI_FUTEX_CMD_MASK       0x3F
#define UAPI_FUTEX_WAIT           0x0
#define UAPI_FUTEX_WAKE           0x1
#define UAPI_FUTEX_WAIT_BITSET    0x9
#define UAPI_FUTEX_WAKE_BITSET    0xA
#define UAPI_FUTEX_CLOCK_REALTIME 0x100

static int uapi_ts_to_host(struct timespec* dst, const struct uapi_timespec* src);

// futex(uaddr, op, val, timeout, uaddr2, val3): the timeout is a guest struct
// timespec sitting in guest memory, so it must be converted into a host-side
// temporary before the host kernel dereferences it (FUTEX_WAIT treats it as a
// relative duration, FUTEX_WAIT_BITSET / the PI ops as an absolute instant -
// both are the same two 64-bit fields, only the interpretation differs).
static int rvvm_sys_futex(uint32_t* addr, int futex_op, uint32_t val,
                          const struct uapi_timespec* timeout, uint32_t* uaddr2, uint32_t val3)
{
    if (!addr) {
        return -UAPI_EFAULT;
    }
#if defined(__linux__)
    struct timespec ts;
    const struct timespec* hts = NULL;
    if (uapi_ts_to_host(&ts, timeout)) {
        /* WAIT_BITSET's timeout is an absolute instant on the guest's
         * monotonic clock (or realtime with FUTEX_CLOCK_REALTIME). The host
         * syscall expects its own monotonic clock, so add the run's start. */
        if ((futex_op & UAPI_FUTEX_CMD_MASK) == UAPI_FUTEX_WAIT_BITSET &&
            !(futex_op & UAPI_FUTEX_CLOCK_REALTIME)) {
            uint64_t ns = (uint64_t)ts.tv_sec * 1000000000ULL +
                          (uint64_t)ts.tv_nsec + uctx()->run_start_ns;
            ts.tv_sec  = (time_t)(ns / 1000000000ULL);
            ts.tv_nsec = (long)(ns % 1000000000ULL);
        }
        hts = &ts;
    }
    return errno_ret(syscall(SYS_futex, addr, futex_op, val, hts, uaddr2, val3));
#else
    UNUSED(uaddr2); UNUSED(val3);
    // No host futex: poll the guest word and honour the timeout ourselves.
    bool absolute = (futex_op & UAPI_FUTEX_CMD_MASK) == UAPI_FUTEX_WAIT_BITSET;
    uint64_t wait_ms = (uint64_t)-1; // No timeout: wait forever
    if (timeout) {
        uint64_t deadline_ms = timeout->tv_sec * 1000 + (timeout->tv_nsec + 999999) / 1000000;
        if (absolute) {
            uint64_t now_ms;
            if (futex_op & UAPI_FUTEX_CLOCK_REALTIME) {
                struct timespec now;
                if (clock_gettime(CLOCK_REALTIME, &now)) {
                    return -UAPI_EINVAL;
                }
                now_ms = (uint64_t)now.tv_sec * 1000 +
                         (uint64_t)now.tv_nsec / 1000000;
            } else {
                /* The guest's absolute monotonic deadline is uptime from the
                 * run start, not the host's uptime. */
                now_ms = guest_uptime_ns() / 1000000ULL;
            }
            wait_ms = deadline_ms > now_ms ? deadline_ms - now_ms : 0;
        } else {
            wait_ms = deadline_ms;
        }
    }
    switch (futex_op & UAPI_FUTEX_CMD_MASK) {
        case UAPI_FUTEX_WAIT:
        case UAPI_FUTEX_WAIT_BITSET: {
            /*
             * Linux fails a mismatching wait on the spot instead of sleeping:
             * the caller relies on that answer to tell "the word is still what
             * I expect, I really have to be woken" from "somebody changed it
             * under me, retry". The polling loop below can only ever produce
             * the first outcome, so a wait that never matched would be reported
             * as a success.
             */
            if (atomic_load_uint32(addr) != val) {
                return -UAPI_EAGAIN;
            }
            uint64_t waited = 0;
            while (atomic_load_uint32(addr) == val) {
                if (waited >= wait_ms) {
                    return -UAPI_ETIMEDOUT;
                }
                sleep_ms(1);
                waited++;
            }
            return 0;
        }
        case UAPI_FUTEX_WAKE:
        case UAPI_FUTEX_WAKE_BITSET:
            return 0;
    }
    rvvm_warn("Unimplemented futex op %x", futex_op);
    return -UAPI_EINVAL;
#endif
}

static struct timeval* uapi_ts32_to_timeval(struct timeval* tv, const struct uapi_timespec32* ts32)
{
    if (ts32) {
        tv->tv_sec = ts32->tv_sec;
        tv->tv_usec = ts32->tv_nsec / 1000;
        return tv;
    }
    return NULL;
}

// Guest <-> host time structure conversion. Guest memory is only ever
// interpreted as a struct uapi_*, the host libc only ever writes into a
// host-side temporary: the two layouts are not the same type (the guest's
// fields are 8 bytes wide whatever the host's long is), so passing to_ptr()
// straight to the host would leave half of the guest's tv_nsec untouched.
static int uapi_ts_to_host(struct timespec* dst, const struct uapi_timespec* src)
{
    if (!src) {
        return 0; // Absent structure: the syscall decides what that means
    }
    dst->tv_sec = (long long)src->tv_sec;
    dst->tv_nsec = (long)src->tv_nsec; // 0 <= tv_nsec < 1e9, fits any long
    return 1;
}

static void uapi_ts_from_host(struct uapi_timespec* dst, const struct timespec* src)
{
    dst->tv_sec = (uint64_t)src->tv_sec;
    dst->tv_nsec = (uint64_t)src->tv_nsec;
}

static int uapi_timeval_to_host(struct timeval* dst, const struct uapi_timeval* src)
{
    if (!src) {
        return 0;
    }
    dst->tv_sec = (long long)src->tv_sec;
    dst->tv_usec = (long)src->tv_usec;
    return 1;
}

static void uapi_timeval_from_host(struct uapi_timeval* dst, const struct timeval* src)
{
    dst->tv_sec = (uint64_t)src->tv_sec;
    dst->tv_usec = (uint64_t)src->tv_usec;
}

// The host gettimeofday() is not usable as-is here: MinGW's struct timeval has
// a 32-bit tv_sec (LLP64), so routing the guest clock through it would truncate
// the wall clock. clock_gettime() keeps full 64-bit seconds on every host we
// build for, and the vDSO makes it just as cheap on Linux.
static rvvm_addr_t rvvm_sys_gettimeofday(struct uapi_timeval* tv)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts)) {
        return last_errno();
    }
    tv->tv_sec  = (uint64_t)ts.tv_sec;
    tv->tv_usec = (uint64_t)(ts.tv_nsec / 1000);
    return 0;
}

static void uapi_itimerval_to_host(struct itimerval* dst, const struct uapi_itimerval* src)
{
    memset(dst, 0, sizeof(*dst));
    uapi_timeval_to_host(&dst->it_interval, src ? &src->it_interval : NULL);
    uapi_timeval_to_host(&dst->it_value, src ? &src->it_value : NULL);
}

static void uapi_itimerval_from_host(struct uapi_itimerval* dst, const struct itimerval* src)
{
    uapi_timeval_from_host(&dst->it_interval, &src->it_interval);
    uapi_timeval_from_host(&dst->it_value, &src->it_value);
}

/* sendfile(2): move bytes from one descriptor to the other.
 *
 * The kernel does it without a trip through user space; here there is nothing
 * cheaper than reading and writing them, which is also the only way to serve
 * the pairs a host sendfile() refuses (a pipe, or anything on win32). What the
 * caller can observe is what is kept: at most @count bytes, taken from @offset
 * when one is given (the input's own position stays where it was), and the
 * number of bytes that reached the output. A short copy is a count, not an
 * error - an empty one is whatever the input reported.
 *
 * Both descriptors go through the read(2)/write(2) dispatch, not straight to
 * the host: a session's `cat file > /dev/tty` names a pty owner, not a CRT fd
 * (see userland_read_fd/userland_write_fd), and writing the pty's synthetic
 * number to the host loses the bytes after the input has already advanced. */
#define SENDFILE_CHUNK 32768

static int64_t rvvm_sys_sendfile(rvvm_userland_t* ctx, int out_fd, int in_fd, int64_t* offset, size_t count)
{
    /* A tmpfs end is an inode, not a host descriptor: userland_read_fd() and
     * userland_write_fd() below only know how to reach the host, and would ask
     * the host about a synthetic number (EBADF) *after* consuming a chunk from
     * the other side. That is how `cat /bin/busybox > /tmp/x` used to lose its
     * first 32K and still report success: sendfile failed halfway, the caller
     * fell back to read/write from the advanced position. Refuse before any
     * byte moves - ENOSYS is what a kernel without sendfile answers, and every
     * copy loop falls back to read/write on it. */
    if (memfs_fd_for_guest(ctx, in_fd) || memfs_fd_for_guest(ctx, out_fd)) {
        RVVM_TRC(RVVM_TRC_FD, "sendfile: in=%d out=%d on a tmpfs -> ENOSYS (caller reads/writes)",
                  in_fd, out_fd);
        return -UAPI_ENOSYS;
    }
    uint8_t* buf   = safe_new_arr(uint8_t, SENDFILE_CHUNK);
    int64_t  off   = offset ? *offset : 0;
    int64_t  total = 0;

    while (total < (int64_t)count) {
        size_t want = ((size_t)count - (size_t)total < SENDFILE_CHUNK)
                      ? ((size_t)count - (size_t)total) : SENDFILE_CHUNK;
        int64_t rd;
        if (offset) {
            /* A positioned copy needs a host file: a pty end or a /dev entry
             * has no offset to name. */
            int host_in = userland_fd_host(ctx, in_fd);
            if (userland_own_fd(host_in)) {
                if (!total) {
                    total = -UAPI_ESPIPE;
                }
                break;
            }
            ssize_t r = pread(host_in, buf, want, off);
            rd = r < 0 ? errno_ret(-1) : (int64_t)r;
        } else {
            rd = userland_read_fd(ctx, in_fd, buf, want, true);
        }
        if (rd < 0) {
            /* Nothing delivered yet: the caller gets the error. Anything
             * already written is reported as the short copy it is. */
            if (!total) {
                total = rd;
            }
            break;
        }
        if (!rd) {
            break; // EOF: the input is at its end
        }
        size_t done = 0;
        while (done < (size_t)rd) {
            int64_t wr = userland_write_fd(ctx, out_fd, buf + done, (size_t)rd - done, true);
            if (wr <= 0) {
                if (wr < 0 && !total && !done) {
                    total = wr;
                }
                break;
            }
            done += (size_t)wr;
        }
        if (done < (size_t)rd) {
            break;
        }
        total += (int64_t)done;
        if (offset) {
            off += (int64_t)done;
        }
    }
    if (offset) {
        *offset = off;
    }
    free(buf);
    return total;
}

/* ============================================================
 * select(2) / poll(2): the sets belong to the guest
 *
 * Both hand the host an array of descriptors, so both have to be rebuilt rather
 * than passed through - a guest fd is not a host fd any more, and on win32 the
 * host's fd_set is not even the same shape as the guest's (a list of numbers
 * where the guest has a bit mask).
 * ============================================================ */

#define UAPI_FD_SETSIZE 1024

/* The guest's fd_set: asm-generic's bit mask of NFDBITS-bit words. */
typedef struct {
    uint64_t bits[UAPI_FD_SETSIZE / 64];
} uapi_fd_set;

/* Build the host set from the guest's mask: bit @i of the guest's set is the
 * descriptor the host knows as userland_fd_host(i). A descriptor past the host's
 * own FD_SETSIZE cannot be watched at all - the bit is dropped rather than
 * reported ready for something that was never polled. */
/* Is this a descriptor the host cannot watch - one of ours (a pty end, a /dev
 * entry), or the console? The console is a host fd, so only the first kind
 * needs handling here. */
/* An object this userland serves itself, as opposed to a host descriptor. A
 * socket anchor is *not* one of these for the purpose of the slot's backend: the
 * slot records HOST so close() dispatches to win_socket_close(), which is what
 * actually tears the socket down. Readiness is a different question - see
 * userland_own_fd() below. */
static bool userland_sim_fd(int host_fd)
{
    struct userland_pty* pty = NULL;
    bool master = false;
    int dev = -1;
    return userland_pty_by_fd(host_fd, &pty, &master) || userland_dev_by_fd(host_fd, &dev) ||
           userland_proc_is_fd(host_fd) || memfs_fd_number(host_fd) ||
           userland_eventfd_is_fd(host_fd);
}

static bool userland_own_fd(int host_fd)
{
    /* "The host cannot watch this number": true for our own objects and for a
     * socket anchor, whose number now lives outside the CRT range and would
     * simply fail if it reached poll()/select(). */
    return userland_sim_fd(host_fd) || win_socket_is_fd(host_fd) != 0;
}

/* Ready right now, for the direction being watched. A /dev entry never blocks
 * either way; a pty is ready when the ring has data (or the far end is gone); a
 * generated /proc file can always be read (its text, or its end). */
static bool userland_own_ready(int host_fd, bool write)
{
    struct userland_pty* pty = NULL;
    bool master = false;
    int dev = -1;
    if (userland_eventfd_is_fd(host_fd)) {
        /* The counter is the readiness. Without this an eventfd is "ours" (the
         * host cannot watch it) but never ready, so a thread parked in poll(2)
         * on it waits forever: that is exactly the wake fd c-ares hands its
         * resolver thread, and curl_easy_cleanup() joins that thread. */
        return userland_eventfd_ready(host_fd, write);
    }
    if (userland_pty_by_fd(host_fd, &pty, &master)) {
        return write || userland_pty_readable(pty, master);
    }
    if (userland_proc_is_fd(host_fd)) {
        return !write;
    }
    /* A tmpfs file is memory: a read is always ready (its bytes, or its end) and
     * so is a write. */
    if (memfs_fd_number(host_fd)) {
        return true;
    }
    if (win_socket_is_fd(host_fd)) {
        /* Windows has no readiness query that does not wait, so this is a
         * zero-timeout select() per socket. It runs once per poll() iteration,
         * which is why the caller's slice stays at 1 ms when every descriptor
         * is ours. */
        return win_socket_wait(host_fd, write ? POLLOUT : POLLIN, 0) > 0;
    }
    return userland_dev_by_fd(host_fd, &dev);
}

/* Build the host set from the guest's mask: bit @i of the guest's set is the
 * descriptor the host knows as userland_fd_host(i). A descriptor past the host's
 * own FD_SETSIZE cannot be watched at all - the bit is dropped rather than
 * reported ready for something that was never polled.
 *
 * @max_host_fd is set to the highest host number put in the set (0 if none), which
 * is what the caller has to hand select() as its nfds: a guest fd number and a
 * host fd number are unrelated, and select() ignores everything at or above the
 * nfds it is given. Passing the guest's own nfds - the obvious thing, and what
 * this used to do - silently drops any host descriptor numbered higher, which on
 * a host whose numbers are sparse and high (an Android app process, where a
 * socket is routinely fd 20+ while the guest's nfds is single digits) means the
 * guest waits forever for a socket that is already readable. */
static bool uapi_fdset_to_host(rvvm_userland_t* ctx, int nfds, rvvm_addr_t guest_set,
                               fd_set* host_set, int* max_host_fd)
{
    if (max_host_fd) {
        *max_host_fd = 0;
    }
    if (!guest_set) {
        return true;
    }
    const uapi_fd_set* gset = to_ptr_sz_wr(guest_set, sizeof(*gset));
    if (!gset) {
        return false;
    }
    FD_ZERO(host_set);
    for (int fd = 0; fd < nfds && fd < UAPI_FD_SETSIZE; ++fd) {
        if (!(gset->bits[fd >> 6] & (1ULL << (fd & 63)))) {
            continue;
        }
        /* The console is answered from the ring (see userland_console_ready):
         * the host's stdin handle must stay out of the set, or the host would
         * watch a pipe the pump has already drained. */
        if (userland_fd_is_console(ctx, fd)) {
            continue;
        }
        int host_fd = userland_fd_host(ctx, fd);
        /* A descriptor of ours is not a host descriptor: it cannot go into the
         * set the host watches, and is answered from its own state instead. */
        if (host_fd >= 0 && host_fd < FD_SETSIZE && !userland_own_fd(host_fd)) {
            FD_SET(host_fd, host_set);
            if (max_host_fd && host_fd > *max_host_fd) {
                *max_host_fd = host_fd;
            }
        }
    }
    return true;
}

/* The other way: the mask the same guest fds get back. */
static bool uapi_fdset_from_host(rvvm_userland_t* ctx, int nfds, rvvm_addr_t guest_set, const fd_set* host_set)
{
    if (!guest_set) {
        return true;
    }
    uapi_fd_set* gset = to_ptr_sz_wr(guest_set, sizeof(*gset));
    if (!gset) {
        return false;
    }
    memset(gset, 0, sizeof(*gset));
    for (int fd = 0; fd < nfds && fd < UAPI_FD_SETSIZE; ++fd) {
        int host_fd = userland_fd_host(ctx, fd);
        if (host_fd < 0) {
            continue;
        }
        if (userland_own_fd(host_fd)) {
            continue;   // handled by the caller, which knows the direction
        }
        if (host_fd < FD_SETSIZE && FD_ISSET(host_fd, host_set)) {
            gset->bits[fd >> 6] |= 1ULL << (fd & 63);
        }
    }
    return true;
}

/* Mark in the guest's set every one of our own descriptors that is ready in the
 * given direction, and return how many there were. */
static int uapi_own_set_ready(rvvm_userland_t* ctx, int nfds, rvvm_addr_t guest_set, bool write)
{
    if (!guest_set) {
        return 0;
    }
    uapi_fd_set* gset = to_ptr_sz_wr(guest_set, sizeof(*gset));
    if (!gset) {
        return 0;
    }
    int ready = 0;
    for (int fd = 0; fd < nfds && fd < UAPI_FD_SETSIZE; ++fd) {
        if (!(gset->bits[fd >> 6] & (1ULL << (fd & 63)))) {
            continue;
        }
        if (userland_fd_is_console(ctx, fd)) {
            /* The console is always writable and readable when the ring is. */
            if (write || userland_console_ready(ctx)) {
                gset->bits[fd >> 6] |= 1ULL << (fd & 63);
                ready++;
            }
            continue;
        }
        int host_fd = userland_fd_host(ctx, fd);
        if (host_fd >= 0 && userland_own_fd(host_fd) && userland_own_ready(host_fd, write)) {
            /* The bit is already the guest's fd: it stays set, and counts. */
            ready++;
        }
    }
    return ready;
}

static int rvvm_sys_select_time32(int nfds, rvvm_addr_t rfds, rvvm_addr_t wfds, rvvm_addr_t efds,
                                  const struct uapi_timespec32* ts32)
{
    rvvm_userland_t* ctx = uctx();
    struct timeval tv = {0};
    int ret;

    /* A host fd_set is up to FD_SETSIZE numbers wide, so three of them do not
     * go on the stack: a vCPU thread's is not that generous. */
    fd_set* hrfds = rfds ? safe_new_obj(fd_set) : NULL;
    fd_set* hwfds = wfds ? safe_new_obj(fd_set) : NULL;
    fd_set* hefds = efds ? safe_new_obj(fd_set) : NULL;

    if (nfds < 0) {
        free(hrfds); free(hwfds); free(hefds);
        return -UAPI_EINVAL;
    }
    /* select()'s first argument counts *host* descriptors: everything at or above
     * it is ignored, so it has to reach past the highest host fd actually put in
     * the sets. The guest's nfds is a different number space and is only the
     * right floor. */
    int hnfds = 0;
    int mr = 0, mw = 0, me = 0;
    if (!uapi_fdset_to_host(ctx, nfds, rfds, hrfds, &mr) ||
        !uapi_fdset_to_host(ctx, nfds, wfds, hwfds, &mw) ||
        !uapi_fdset_to_host(ctx, nfds, efds, hefds, &me)) {
        free(hrfds); free(hwfds); free(hefds);
        return -UAPI_EFAULT;
    }
    hnfds = (mr > mw ? mr : mw);
    hnfds = (hnfds > me ? hnfds : me) + 1;
    if (hnfds < nfds) {
        hnfds = nfds;
    }

    int timeout_ms = -1;
    if (ts32) {
        struct timeval* t = uapi_ts32_to_timeval(&tv, ts32);
        timeout_ms = t ? (int)(t->tv_sec * 1000 + t->tv_usec / 1000) : 0;
    }

    for (;;) {
        /* Same rule as poll() below: a pending signal ends the wait with EINTR,
         * or a guest parked in select() could never be interrupted. */
        if (!getenv("RVVM_NO_SOCK_WAIT") &&
            (atomic_load_uint32(&ctx->sig_pending) || userland_thread_finished())) {
            ret = -UAPI_EINTR;
            break;
        }
        struct timeval wait = {0};
        int own = uapi_own_set_ready(ctx, nfds, rfds, false) +
                  uapi_own_set_ready(ctx, nfds, wfds, true) +
                  uapi_own_set_ready(ctx, nfds, efds, false);
        /* Our own descriptors are answered here, so the host is only ever asked
         * with a short timeout - the loop comes back to re-check them. */
        int slice = own ? 0 : (timeout_ms < 0 ? 20 : (timeout_ms > 20 ? 20 : timeout_ms));
        wait.tv_sec  = slice / 1000;
        wait.tv_usec = (slice % 1000) * 1000;

        ret = errno_ret(select(hnfds, hrfds, hwfds, hefds, &wait));
        if (ret < 0) {
            break;
        }
        /* The host's answer first (which clears the sets and re-marks what it
         * watched), then ours on top. */
        uapi_fdset_from_host(ctx, nfds, rfds, hrfds);
        uapi_fdset_from_host(ctx, nfds, wfds, hwfds);
        uapi_fdset_from_host(ctx, nfds, efds, hefds);
        ret += uapi_own_set_ready(ctx, nfds, rfds, false) +
               uapi_own_set_ready(ctx, nfds, wfds, true) +
               uapi_own_set_ready(ctx, nfds, efds, false);
        if (ret > 0 || timeout_ms == 0) {
            break;
        }
        if (timeout_ms > 0) {
            timeout_ms -= slice;
            if (timeout_ms <= 0) {
                ret = 0;
                break;
            }
        } else if (!slice) {
            /* Nothing of ours was ready and the host had nothing to wait on
             * either: do not spin. */
            sleep_ms(1);
        }
    }

    free(hrfds);
    free(hwfds);
    free(hefds);
    return ret;
}

static int rvvm_sys_poll_time32(rvvm_addr_t pfds, size_t npfds, const struct uapi_timespec32* ts32)
{
    rvvm_userland_t* ctx = uctx();
    int timeout = -1;
    if (ts32) {
        timeout = (int)((ts32->tv_sec * 1000) + (ts32->tv_nsec / 1000000));
    }
    if (!pfds) {
        return npfds ? -UAPI_EFAULT : 0;
    }
    struct uapi_pollfd* gfds = to_ptr_sz(pfds, npfds * sizeof(*gfds));
    if (!gfds) {
        return -UAPI_EFAULT;
    }

    /* The layout matches the host's (int + two shorts), but the fd inside does
     * not: poll() is fed a copy carrying the host's numbers - and only the
     * descriptors the host can watch go in at all, since a pty end or a /dev
     * entry is answered from its own state. */
    struct pollfd* hfds  = safe_new_arr(struct pollfd, npfds ? npfds : 1);
    size_t*        hmap  = safe_new_arr(size_t, npfds ? npfds : 1);
    int            ret   = 0;

    for (;;) {
        /* A signal pending means the wait is over: poll(2)/select(2) return
         * EINTR on Linux, and without this a guest parked here (nc, sshd, apk
         * between two reads) could never be interrupted - the emulator's
         * delivery only sets sig_pending, which nothing else in this loop
         * looks at. */
        if (!getenv("RVVM_NO_SOCK_WAIT") &&
            (atomic_load_uint32(&ctx->sig_pending) || userland_thread_finished())) {
            RVVM_TRC(RVVM_TRC_SIGNAL, "sig: poll -> EINTR (pending %u, handler on stack %u)",
                      atomic_load_uint32(&ctx->sig_pending),
                      atomic_load_uint32(&ctx->sig_inflight_sig));
            ret = -UAPI_EINTR;
            break;
        }
        size_t hn = 0;
        int    own = 0;

        for (size_t i = 0; i < npfds; ++i) {
            short want = gfds[i].events;
            gfds[i].revents = 0;
            if (userland_fd_is_console(ctx, (int)gfds[i].fd)) {
                /* A virtual tty: readiness is the ring's, never the host
                 * stdin's. Output is always accepted, as a terminal's is. */
                short got = 0;
                if ((want & POLLIN) && userland_console_ready(ctx)) got |= POLLIN;
                if (want & POLLOUT) got |= POLLOUT;
                gfds[i].revents = got;
                if (got) {
                    own++;
                }
                continue;
            }
            int hfd = userland_fd_host(ctx, gfds[i].fd);
            if (userland_own_fd(hfd)) {
                short got = 0;
                if ((want & POLLIN) && userland_own_ready(hfd, false))  got |= POLLIN;
                if ((want & POLLOUT) && userland_own_ready(hfd, true))  got |= POLLOUT;
                gfds[i].revents = got;
                if (got) {
                    own++;
                }
                continue;
            }
            hfds[hn].fd      = hfd;
            hfds[hn].events  = want;
            hfds[hn].revents = 0;
            hmap[hn]         = i;
            hn++;
        }

        /* With no host descriptor to wait on there is nothing to hand poll():
         * the slice is what this loop sleeps, so it has to be one millisecond -
         * otherwise the timeout would be consumed at CPU speed and the call
         * would return long before anything had a chance to arrive. */
        int slice = own ? 0 : (hn ? (timeout < 0 ? 20 : (timeout > 20 ? 20 : timeout)) : 1);
        int hret  = hn ? errno_ret(poll(hfds, hn, slice)) : 0;
        if (hret < 0) {
            ret = hret;
            break;
        }
        int ready = own;
        if (hret > 0) {
            for (size_t k = 0; k < hn; ++k) {
                if (hfds[k].revents) {
                    gfds[hmap[k]].revents = hfds[k].revents;
                    ready++;
                }
            }
        }
        if (ready > 0 || timeout == 0) {
            ret = ready;
            break;
        }
        if (timeout > 0) {
            timeout -= slice;
            if (timeout <= 0) {
                ret = 0;
                break;
            }
        }
        if (!hn) {
            /* Every descriptor is ours and none is ready: hand the CPU over
             * for the slice instead of spinning through the timeout. */
            sleep_ms(slice);
        }
    }

    free(hfds);
    free(hmap);
    return ret;
}

static int64_t rvvm_sys_getdents64(int fd, void* dirp, size_t size)
{
    /* A procfs directory: the entries come from the generated listing. */
    if (userland_proc_is_fd(fd)) {
        return userland_proc_getdents(fd, dirp, size);
    }

    rvvm_asset_dir_t* asset_dir = asset_dir_lookup(fd);

    /* A directory inside the asset mount: the entries come from the host's
     * enumeration handle, not from a file system. */
    if (asset_dir) {
        if (!dirp) {
            return -UAPI_EFAULT;
        }
        return rvvm_sys_asset_getdents(asset_dir, dirp, size);
    }

    /* A real host directory that also carries the archive's links: the links go
     * out first, then the host's own walk continues where it stood. A zero here
     * means the shadow is spent, not end-of-directory. */
    {
        rvvm_shadow_dir_t* shadow_dir = shadow_dir_lookup(fd);
        if (shadow_dir) {
            int64_t sret;
            if (!dirp) {
                return -UAPI_EFAULT;
            }
            sret = shadow_dir_getdents(shadow_dir, dirp, size);
            if (sret != 0) {
                return sret;
            }
        }
    }

    /* SYS_getdents64 is served by the host layer: the native syscall on Linux,
     * the Win32 directory walk in winposix_fs.c elsewhere. The guest structure
     * (struct uapi_linux_dirent64 above) is filled by that layer. */
    int64_t ret = errno_ret(syscall(SYS_getdents64, fd, dirp, size));
    /* A host directory's d_ino is the host's file id (NTFS on Windows), and
     * stat(2) of the same entry gets the same host value before conversion.
     * Hash both sides here and in uapi_stat_convert() so `ls -i` and `stat`
     * agree on the guest's opaque inode, and the host id never reaches the
     * guest. d_off stays the host's cursor cookie: it is not an inode. */
    if (ret > 0 && dirp) {
        size_t off = 0;
        while (off + sizeof(struct uapi_linux_dirent64) <= (size_t)ret) {
            struct uapi_linux_dirent64* de =
                (struct uapi_linux_dirent64*)((char*)dirp + off);
            if (de->d_reclen == 0) {
                break;
            }
            de->d_ino = guest_ino_hash(de->d_ino);
            off += de->d_reclen;
        }
    }
    //rvvm_warn("getdents64(%d, %p, %ld) -> %ld (%s)", fd, dirp, size, ret, (ret < 0) ? strerror(errno) : "Success");
    return ret;
}

#define UAPI_PROT_READ  0x1
#define UAPI_PROT_WRITE 0x2
#define UAPI_PROT_EXEC  0x4

#define UAPI_MAP_SHARED          0x000001
#define UAPI_MAP_PRIVATE         0x000002
#define UAPI_MAP_FIXED           0x000010
#define UAPI_MAP_ANON            0x000020
#define UAPI_MAP_FIXED_NOREPLACE 0x100000

#define UAPI_MAP_ILLEGAL         0xE00000

#ifndef MAP_ANON
#define MAP_ANON MAP_ANONYMOUS
#endif

/* Guest structs that embed pointers need conversion before being handed to the
 * host libc: writev() dereferences iov_base, and it holds a guest address.
 * This used to work because guest memory was identity-mapped onto the host. */

#define IOV_STACK_MAX 16
#define IOV_HARD_MAX  1024

// Translate a guest iovec array into a host one; may return @stack_buf
static struct iovec* rvvm_iovec_from_guest(const struct uapi_iovec* giov, size_t count, struct iovec* stack_buf)
{
    struct iovec* hiov = stack_buf;
    if (count > IOV_STACK_MAX) {
        hiov = safe_new_arr(struct iovec, count);
    }
    for (size_t i = 0; i < count; ++i) {
        hiov[i].iov_base = to_ptr_sz(giov[i].base, giov[i].len);
        hiov[i].iov_len  = giov[i].len;
        if (giov[i].len && !hiov[i].iov_base) {
            // A segment outside guest RAM: fail the whole call instead of
            // letting the host (or the host kernel) touch a wild pointer.
            if (hiov != stack_buf) {
                free(hiov);
            }
            return NULL;
        }
    }
    return hiov;
}

static void rvvm_iovec_release(struct iovec* hiov, struct iovec* stack_buf)
{
    if (hiov != stack_buf) {
        free(hiov);
    }
}

// Translate a guest msghdr (and the iovec array it points to) into host form
static void rvvm_msghdr_from_guest(struct msghdr* host, const struct uapi_msghdr* guest,
                                   struct iovec* iov_buf, size_t iov_count)
{
    memset(host, 0, sizeof(*host));
    host->msg_name       = guest->name ? to_ptr_sz_wr(guest->name, guest->namelen) : NULL;
    host->msg_namelen    = guest->namelen;
    host->msg_iov        = iov_buf;
    host->msg_iovlen     = EVAL_MIN(guest->iovlen, iov_count);
    host->msg_control    = guest->control ? to_ptr_sz_wr(guest->control, guest->controllen) : NULL;
    host->msg_controllen = guest->controllen;
    host->msg_flags      = guest->flags;
}

#define UAPI_MREMAP_MAYMOVE 1

static rvvm_addr_t rvvm_sys_mmap(rvvm_addr_t addr, size_t size, int prot, int flags, int fd, uint64_t offset)
{
    /* NOTE: %llx, not %lx - on Windows host `long` is 32-bit, so %lx silently
     * prints only the low half of a 64-bit address and makes hints look bogus. */
    rvvm_info("sys_mmap(addr=%llx size=%llx prot=%x flags=%x fd=%d off=%llx)",
              (long long)addr, (long long)size, prot, flags, fd, (long long)offset);
    if (flags & UAPI_MAP_ILLEGAL) {
        return -UAPI_EINVAL;
    }
    if (!size) {
        return -UAPI_EINVAL;
    }
    if ((flags & UAPI_MAP_SHARED) && !(flags & UAPI_MAP_ANON) && (prot & UAPI_PROT_WRITE)) {
        /* A writable shared file mapping is not emulated, and answering success
         * with a private copy is worse than answering no: every guest process
         * has its own RAM, so the bytes written here would be visible to nobody
         * else that maps the same file. SQLite's WAL wal-index (-shm) is exactly
         * this mapping, and a silent private copy is how it ends up reporting
         * "disk I/O error" over a database two processes were both writing.
         *
         * ENODEV is what a kernel answers for a filesystem that cannot do mmap,
         * so the caller takes its documented fallback (SQLite: rollback journal,
         * or exclusive locking when WAL is asked for) instead of believing it
         * shares something. Read-only shared mappings are still a snapshot, which
         * is wrong only about later changes and corrupts nothing.
         *
         * The real fix is a page table with a shared page kind - not a write-back
         * at unmap - see docs/task-mmap-shared-wal.md. */
        return -UAPI_ENODEV;
    }

    spin_lock(&uctx()->guest_lock);
    rvvm_addr_t ret = 0;
    if (!guest_range_alloc(&ret, addr, size, !!(flags & (UAPI_MAP_FIXED | UAPI_MAP_FIXED_NOREPLACE)))) {
        spin_unlock(&uctx()->guest_lock);
        /* Surface the exact parameters of a failed mapping: a guest-side
         * malloc() failure only reports ENOMEM, the interesting part (hint
         * address / size / flags) lives here. */
        rvvm_warn("sys_mmap: guest map failed -> ENOMEM (addr=%llx size=%llx prot=%x flags=%x fixed=%d)",
                  (long long)addr, (long long)size, prot, flags,
                  !!(flags & UAPI_MAP_FIXED));
        return -UAPI_ENOMEM;
    }
    spin_unlock(&uctx()->guest_lock);

    if (!(flags & UAPI_MAP_ANON) && fd >= 0) {
        /* File-backed mapping: the guest can only see its own buffer, so read
         * the requested window in. Write-back to the file is not emulated. */
        if (size >= (1u << 20)) {
            RVVM_TRC(RVVM_TRC_MMAP, "DBG mmap: pread %llx bytes fd=%d off=%llx -> guest %llx",
                      (long long)size, fd, (long long)offset, (long long)ret);
        }
        ssize_t rd = pread(fd, to_ptr(ret), size, (off_t)offset);
        if (size >= (1u << 20)) {
            RVVM_TRC(RVVM_TRC_MMAP, "DBG mmap: pread returned %lld (short read = past EOF)", (long long)rd);
        }
        if (rd < 0) {
            rvvm_warn("sys_mmap: pread failed (fd=%d off=%llx size=%llx)",
                      fd, (long long)offset, (long long)size);
            int err = last_errno();
            spin_lock(&uctx()->guest_lock);
            guest_range_free(ret, size);
            spin_unlock(&uctx()->guest_lock);
            return err;
        }
    }

    rvvm_info("sys_mmap: -> %llx (hint=%llx size=%llx prot=%x flags=%x fixed=%d)",
              (long long)ret, (long long)addr, (long long)size, prot, flags,
              !!(flags & UAPI_MAP_FIXED));
    return ret;
}

static int rvvm_sys_munmap(rvvm_addr_t addr, size_t size)
{
    spin_lock(&uctx()->guest_lock);
    guest_range_free(addr, size);
    spin_unlock(&uctx()->guest_lock);
    return 0;
}

static int rvvm_sys_getuid(void)
{
    rvvm_userland_t* ctx = uctx();
    if (ctx->fake_root) return ctx->fake_uid;
    return errno_ret(getuid());
}

static int rvvm_sys_geteuid(void)
{
    rvvm_userland_t* ctx = uctx();
    if (ctx->fake_root) return ctx->fake_euid;
    return errno_ret(geteuid());
}

static int rvvm_sys_getgid(void)
{
    rvvm_userland_t* ctx = uctx();
    if (ctx->fake_root) return ctx->fake_gid;
    return errno_ret(getgid());
}

static int rvvm_sys_getegid(void)
{
    rvvm_userland_t* ctx = uctx();
    if (ctx->fake_root) return ctx->fake_egid;
    return errno_ret(getegid());
}

/* setuid(2)/setgid(2) with a fake root. A process holding euid 0 may set all
 * three ids, exactly as a privileged one does; once the effective id is not 0
 * the only ids still reachable are the ones it already holds, so anything else
 * - setuid(0) above all - is EPERM. That irreversibility is the whole point of
 * dropping privileges, and a guest is entitled to test for it. */
static int rvvm_sys_setuid(int uid)
{
    rvvm_userland_t* ctx = uctx();
    if (ctx->fake_root) {
        if (ctx->fake_euid == 0 || uid == ctx->fake_uid || uid == ctx->fake_euid) {
            if (ctx->fake_euid == 0) {
                ctx->fake_uid = uid;
            }
            ctx->fake_euid = uid;
            return 0;
        }
        return -UAPI_EPERM;
    }
    return errno_ret(setuid(uid));
}

static int rvvm_sys_setgid(int gid)
{
    rvvm_userland_t* ctx = uctx();
    if (ctx->fake_root) {
        if (ctx->fake_egid == 0 || gid == ctx->fake_gid || gid == ctx->fake_egid) {
            if (ctx->fake_egid == 0) {
                ctx->fake_gid = gid;
            }
            ctx->fake_egid = gid;
            return 0;
        }
        return -UAPI_EPERM;
    }
    return errno_ret(setgid(gid));
}

static int rvvm_sys_getresuid(int* ruid, int* euid, int* suid)
{
    *ruid = rvvm_sys_getuid();
    *euid = rvvm_sys_geteuid();
    *suid = rvvm_sys_getuid();   /* saved set-user-ID tracks the real id */
    return 0;
}

static int rvvm_sys_getresgid(int* rgid, int* egid, int* sgid)
{
    *rgid = rvvm_sys_getgid();
    *egid = rvvm_sys_getegid();
    *sgid = rvvm_sys_getgid();
    return 0;
}

/* setresuid(2)/setresgid(2): -1 means "leave this one alone". Privileged (euid
 * 0) callers may set all three independently; an unprivileged one may only pick
 * from the ids it already holds, which is the same restriction setuid(2) has
 * and for the same reason. */
static int rvvm_sys_setresuid(int ruid, int euid, int suid)
{
    rvvm_userland_t* ctx = uctx();
    if (!ctx->fake_root) {
#ifdef __linux__
        return errno_ret(setresuid(ruid, euid, suid));
#else
        /* No host syscall to defer to: WinSock hosts always run with a fake
         * root, so this arm is unreachable there. */
        (void)ruid; (void)euid; (void)suid;
        return -UAPI_ENOSYS;
#endif
    }
    if (ctx->fake_euid == 0) {
        if (ruid != -1) ctx->fake_uid = ruid;
        if (suid != -1) ctx->fake_uid = suid;
        if (euid != -1) ctx->fake_euid = euid;
        return 0;
    }
    if (ruid != -1 && ruid != ctx->fake_uid) return -UAPI_EPERM;
    if (suid != -1 && suid != ctx->fake_uid) return -UAPI_EPERM;
    if (euid != -1 && euid != ctx->fake_uid && euid != ctx->fake_euid) {
        return -UAPI_EPERM;
    }
    if (euid != -1) ctx->fake_euid = euid;
    return 0;
}

static int rvvm_sys_setresgid(int rgid, int egid, int sgid)
{
    rvvm_userland_t* ctx = uctx();
    if (!ctx->fake_root) {
#ifdef __linux__
        return errno_ret(setresgid(rgid, egid, sgid));
#else
        (void)rgid; (void)egid; (void)sgid;
        return -UAPI_ENOSYS;
#endif
    }
    if (ctx->fake_egid == 0) {
        if (rgid != -1) ctx->fake_gid = rgid;
        if (sgid != -1) ctx->fake_gid = sgid;
        if (egid != -1) ctx->fake_egid = egid;
        return 0;
    }
    if (rgid != -1 && rgid != ctx->fake_gid) return -UAPI_EPERM;
    if (sgid != -1 && sgid != ctx->fake_gid) return -UAPI_EPERM;
    if (egid != -1 && egid != ctx->fake_gid && egid != ctx->fake_egid) {
        return -UAPI_EPERM;
    }
    if (egid != -1) ctx->fake_egid = egid;
    return 0;
}

/* getcwd(2): answered from the guest's own cwd. The host cwd is deliberately
 * not consulted - it is the emulator's, and turning it into a guest path only
 * worked while it happened to lie inside the prefix. */
static rvvm_addr_t rvvm_sys_getcwd(char* buffer, size_t size)
{
    size_t len = rvvm_strlen(uctx()->cwd);

    if (len + 1 > size) {
        return -UAPI_ERANGE;
    }
    /* The kernel returns the length without the NUL, and libc getcwd() reads a
     * 0 as ENOENT, so the length is reported explicitly. */
    rvvm_strlcpy(buffer, uctx()->cwd, size);
    return len;
}

/* The mode a file or directory is actually created with: the caller's bits
 * minus the process umask, which is what the kernel does and what every
 * program that cares about permissions relies on. ssh-keygen is the canonical
 * user - it sets umask(0177), opens at 0644, and gets a 0600 private key. */
static uint32_t guest_create_mode(rvvm_addr_t mode)
{
    return ((uint32_t)mode & 0777) & ~uctx()->umask;
}

/* chdir(2): moves the guest's cwd, not the host's. The target decides success
 * by really existing as a directory in the host namespace - the same thing the
 * guest then sees through the prefix mapping. */
static rvvm_addr_t rvvm_sys_chdir(const char* path)
{
    char abs[UAPI_PATH_MAX];
    char host[UAPI_PATH_MAX];
    struct stat st;

    if (!path) {
        return -UAPI_EFAULT;
    }
    if (!guest_path_absolutize(abs, sizeof(abs), path)) {
        return -UAPI_ENAMETOOLONG;
    }
        RVVM_TRC(RVVM_TRC_PATH, "path: syscall %ld dirfd=AT_FDCWD follow=true \"%s\" -> \"%s\"",
                  (long)tls_cur_syscall, path, map_abs_path(host, abs));
    if (stat(map_abs_path(host, abs), &st) != 0) {
        return last_errno();
    }
    if (!S_ISDIR(st.st_mode)) {
        return -UAPI_ENOTDIR;
    }
    rvvm_strlcpy(uctx()->cwd, abs, sizeof(uctx()->cwd));
    return 0;
}

/* chroot(2): real, and it moves ctx->guest_root_path - the same sub-root the
 * command line's root= names, so a guest that chroots and a guest that boots
 * with root= land in the same place and are read the same way (see
 * rvvm_user_set_guest_root()).
 *
 * It used to check the path and then do nothing, on the grounds that "there is
 * nothing left for a chroot to withhold" - true only while the hostfs prefix is
 * absent, since prefix == NULL hands the guest the emulator's whole filesystem.
 * With a prefix there was something to withhold and the syscall still declined
 * to, which is the half of this that was wrong.
 *
 * Not enforced against the caller's credentials, as Linux does with
 * CAP_SYS_CHROOT. That is a real omission and it is left visible rather than
 * quietly added: a guest here is one address space run for its own sake, and a
 * privilege check would turn every unprivileged chroot into EPERM - which is
 * what sshd's pre-auth privsep child does after it has dropped, and it treats
 * that as fatal. Add it with the mount table, where "who may mount" has to be
 * answered anyway.
 *
 * The path checks are unchanged and still load-bearing: OpenSSH's pre-auth child
 * chroots to ChrootDirectory/var/empty and treats ENOSYS as fatal, which is why
 * sshd used to die with "chroot(\"/var/empty\"): Function not implemented" and
 * every connection ended in a RST. It needs a truthful ENOENT/ENOTDIR, which is
 * what it gets.
/* The guest's struct rlimit: two 64-bit fields, which is also the host's. */
typedef struct rvvm_rlimit {
    uint64_t rlim_cur;
    uint64_t rlim_max;
} rvvm_rlimit_t;

/* prlimit64(2) - musl routes both getrlimit() and setrlimit() through it.
 *
 * Limits are recorded per address space and reported back faithfully, but
 * nothing is enforced: the emulator already hands a guest the host's entire
 * filesystem, so capping file size withholds no access that was not already
 * there. What a guest does get is a truthful answer - a program that lowers a
 * limit and reads it back sees its own value, and "the hard limit cannot be
 * raised above what you already have" is enforced, because a guest is entitled
 * to rely on privilege returning only to a privileged process.
 *
 * It has to work at all: OpenSSH's pre-auth sandbox child treats a failing
 * setrlimit(RLIMIT_FSIZE) as fatal, so with this stubbed out to EINVAL every
 * sshd connection died a few syscalls after the privsep fork.
 */
static rvvm_addr_t rvvm_sys_prlimit(rvvm_addr_t pid, int resource,
                                    const rvvm_rlimit_t* new_limit,
                                    rvvm_rlimit_t* old_limit)
{
    rvvm_userland_t* ctx = uctx();
    rvvm_rlimit_t cur;

    if (resource < 0 || resource >= 16) {
        return -UAPI_EINVAL;
    }
    if (pid != 0) {
        /* Limits live on the address space and there is no lookup by pid here,
         * so a request naming another process is refused rather than answered
         * with this process's numbers. */
        return -UAPI_ESRCH;
    }
    if (!new_limit && !old_limit) {
        return -UAPI_EFAULT;
    }
    cur.rlim_cur = ctx->rlim_cur[resource];
    cur.rlim_max = ctx->rlim_max[resource];
    if (old_limit) {
        *old_limit = cur;
    }
    if (new_limit) {
        uint64_t want_max = new_limit->rlim_max;
        uint64_t want_cur = new_limit->rlim_cur;
        if (want_max > cur.rlim_max) {
            return -UAPI_EPERM;
        }
        if (want_max < cur.rlim_cur) {
            want_cur = want_max;   /* lowering the hard limit lowers the soft */
        }
        ctx->rlim_cur[resource] = want_cur;
        ctx->rlim_max[resource] = want_max;
    }
    return 0;
}

static rvvm_addr_t rvvm_sys_chroot(const char* path)
{
    char abs[UAPI_PATH_MAX];
    char host[UAPI_PATH_MAX];
    struct stat st;

    if (!path) {
        return -UAPI_EFAULT;
    }
    if (!guest_path_absolutize(abs, sizeof(abs), path)) {
        return -UAPI_ENAMETOOLONG;
    }
    RVVM_TRC(RVVM_TRC_PATH, "path: syscall %ld chroot \"%s\" -> \"%s\"",
              (long)tls_cur_syscall, path, map_abs_path(host, abs));
    /* Stat'd against the CURRENT root, before it moves: that is what makes the
     * new root necessarily inside the old one, which is the property chroot(2)
     * is for. */
    if (stat(map_abs_path(host, abs), &st) != 0) {
        return last_errno();
    }
    if (!S_ISDIR(st.st_mode)) {
        return -UAPI_ENOTDIR;
    }
    /* "/" names the caller's CURRENT root, not the top of the filesystem, so a
     * second chroot("/") leaves a chrooted process exactly where it was. Without
     * this, "/" would mean rvvm_user_set_guest_root()'s "no chroot" and a
     * process could walk out of its own jail with one call - which is precisely
     * the escape chroot is supposed to prevent, and the reason this is safe here
     * at all is that every guest path is already relative to the root.
     *
     * The reverse does not need a check: any other path resolves through the
     * current root, so it cannot name what is outside it. */
    if (abs[0] == '/' && abs[1] == '\0' && uctx()->guest_root_path) {
        return 0;
    }
    rvvm_user_set_guest_root(uctx()->machine, abs);
    return 0;
}

/* fchdir(2): the fd is a host fd, and there is no portable way to ask where it
 * points. The host fchdir() is done first, so dirfd-relative syscalls keep
 * working, and then the host cwd is mapped back into the guest namespace. On a
 * host that reports a path outside the prefix - Windows and its drive letters,
 * typically - nothing maps back and the guest cwd is reset to "/": a
 * valid-but-wrong state instead of a path that no longer exists. Guests must
 * not expect fchdir to preserve the cwd exactly here. */
static rvvm_addr_t rvvm_sys_fchdir(int fd)
{
    char host[UAPI_PATH_MAX];

    if (fchdir(fd) != 0) {
        return last_errno();
    }
    if (getcwd(host, sizeof(host)) && host[0] == '/') {
        char virt[UAPI_PATH_MAX] = {0};
        unwrap_path(virt, host, sizeof(virt));
        if (virt[0] == '/') {
            rvvm_strlcpy(uctx()->cwd, virt, sizeof(uctx()->cwd));
            return 0;
        }
    }
    rvvm_strlcpy(uctx()->cwd, "/", sizeof(uctx()->cwd));
    return 0;
}

static rvvm_addr_t rvvm_sys_readlinkat(int dirfd, const char* pathname, char* buffer, size_t size)
{
    char host[UAPI_PATH_MAX] = {0};
    char tmp[UAPI_PATH_MAX] = {0};
    char abs[UAPI_PATH_MAX] = {0};

    /* An archive symlink exists only in the index - the host has no file to read
     * a target out of (that is the whole point of the shadow layer). */
    if (buffer && uctx()->shadow && pathname &&
        (pathname[0] == '/' || dirfd == UAPI_AT_FDCWD) &&
        guest_path_absolutize(abs, sizeof(abs), pathname)) {
        const vp_shadow_entry_t* entry = vp_shadow_view_lookup(&uctx()->shadow_view, abs);
        if (entry) {
            size_t len;
            if (entry->kind != VP_SHADOW_LINK || !entry->target) {
                return -UAPI_EINVAL; // not a symlink: Linux says EINVAL
            }
            len = rvvm_strlen(entry->target);
            if (len > size) {
                len = size; // readlink() truncates, it does not fail
            }
            memcpy(buffer, entry->target, len);
            return (rvvm_addr_t)len;
        }
    }

    /* A procfs link (/proc/self, /proc/<pid>/cwd|exe|root) is synthesized: the
     * host has no file to read a target out of. */
    if (pathname && (pathname[0] == '/' || dirfd == UAPI_AT_FDCWD) &&
        guest_path_absolutize(abs, sizeof(abs), pathname)) {
        rvvm_addr_t out = 0;
        int rc = userland_proc_readlink(abs, userland_current_pid(), buffer, size, &out);
        if (rc == 1) {
            return out;
        }
        if (rc == 0) {
            return -UAPI_EINVAL;   // ours, but not a symlink
        }
        if (rc == 2) {
            // ours, and there is no name to give. Falling through would let the
            // host answer with its own descriptor of the same number.
            return -UAPI_ENOENT;
        }
    }

    /* Separate buffers: the mapped host path and the link target are both
     * strings, and reading one into the other's storage is asking for it. */
    if (readlinkat(dirfd, wrap_guest_path_ex(host, dirfd, pathname, false), tmp, size) < 0) {
        return last_errno();
    }
    return unwrap_path(buffer, tmp, size);
}

/* Syscall traces below use rvvm_info(), which is hidden at the default
 * LOG_WARN level and shown only when verbose logging is enabled. */

/* ============================================================
 * Guest signal delivery
 *
 * The guest subscribes with rt_sigaction (the handler address lands in
 * ctx->siga[signum]); the host side delivers by parking a signal number in
 * ctx->sig_pending. The first vCPU thread that reaches its wrap-loop
 * boundary consumes it: a signal frame goes on the guest stack, and the
 * registered handler runs with SP on the frame and the signal number in a0.
 *
 * The frame layout is internal to this userland - it carries only what the
 * delivery needs (the interrupted register file, the interrupted PC, the
 * signal number) plus a two-instruction return trampoline (li a7, 139;
 * ecall). The guest libc's rt_sigreturn wrapper is not involved: the
 * trampoline issues the raw syscall with SP still on the frame, and the
 * rt_sigreturn handler below flags the wrap loop, which restores the saved
 * context at a clean instruction boundary.
 *
 * The process-wide single pending slot follows the kernel's blocked-signal
 * rule for the common case: while a handler for the same signal is on the
 * stack, further arrivals queue (one deep) instead of re-entering.
 * ============================================================ */
#define VP_SIGFRAME_MAGIC 0x4D49464753555356ULL

/* Stop signals park the target until SIGCONT; the job-control ones can be
 * caught, SIGSTOP cannot. */
static bool userland_sig_stops(uint32_t sig)
{
    return sig == UAPI_SIGSTOP || sig == UAPI_SIGTSTP ||
           sig == UAPI_SIGTTIN || sig == UAPI_SIGTTOU;
}

static bool userland_sig_uncatchable(uint32_t sig)
{
    return sig == UAPI_SIGKILL || sig == UAPI_SIGSTOP;
}

/* Signals POSIX gives the disposition "ignore" (Linux's table marks them
 * SIG_IGN, they are not the default-terminate ones). It matters because the
 * emulator applies the default disposition itself: without this list a
 * `kill -WINCH` - the standard way to make a session re-layout itself, and what
 * a resize sends - would *end* every process that has no handler for it. */
static bool userland_sig_ignored_by_default(uint32_t sig)
{
    return sig == UAPI_SIGCHLD || sig == UAPI_SIGURG || sig == UAPI_SIGWINCH;
}

struct vp_sigframe {
    uint64_t magic;
    uint64_t regs[31];    // x1..x31 at the interruption point
    uint64_t pc;          // interrupted PC
    uint64_t sig;         // signal being delivered
    uint32_t retcode[2];  // li a7, 139; ecall
};

// Queue a signal for delivery to the guest. Returns true when the guest can
// receive it (a handler is registered, or the signal is ignored and there is
// nothing to do); false when the default disposition applies and the caller
// must act on it itself (SIGINT: terminate the run).
static bool userland_deliver_signal(rvvm_userland_t* ctx, uint32_t sig)
{
    if (sig == 0 || sig >= STATIC_ARRAY_SIZE(ctx->siga)) {
        return false;
    }
    uint64_t handler = ctx->siga[sig].handler;
    /* Job control is a notification, not a delivery: a parent parked in
     * sigsuspend() waiting for a job - which is how a shell collects `cmd &` -
     * has to be woken by the child's exit whether or not it catches SIGCHLD,
     * exactly as the kernel wakes waiters. Without this, a shell whose SIGCHLD
     * is at its default disposition waits for a signal this emulator decided
     * not to raise, and the whole session hangs.
     *
     * Posting is free when nothing wants it: the delivery boundary consumes
     * the slot and runs no handler for SIG_DFL/SIG_IGN (userland_siginject),
     * so this costs a wakeup and nothing else. */
    bool notify_only = (sig == UAPI_SIGCHLD || sig == UAPI_SIGCONT);
    if (handler == (uint64_t)SIG_IGN && !notify_only) {
        return true;   // ignored: consumed, nothing to deliver
    }
    if (handler != (uint64_t)SIG_DFL || notify_only) {
        atomic_store_uint32(&ctx->sig_pending, sig);
        // Unblock a read(0) parked on the input event - it returns -EINTR
        // and its vCPU walks into the delivery boundary, where the handler
        // runs before the guest ever sees the EINTR.
        rvvm_event_wake(&ctx->tty_in_event);
        return true;
    }
    return false;  // default disposition
}

/* End one process of this address space, the way a signal with the default
 * disposition does: its threads unwind, its parent sees the status through the
 * registry, and - when it is the process the host started - the run ends.
 *
 * A signal aimed at a *child* must end that child: this is what makes
 * `kill(child, SIGKILL)` a cleanup rather than suicide. */
static void userland_kill_process(rvvm_userland_t* ctx, rvvm_process_t* proc, int sig)
{
    int status = 128 + sig;

    if (proc->run_root) {
        userland_exit_process(ctx, status, NULL);
        return;
    }
    userland_proc_exit(proc, userland_signal_status(sig));
    /* The threads of an in-process fork()ed child are registered in the child's
     * own address space, not the caller's - the parent's registry only shares
     * the record. Stopping them through the caller's ctx would miss the vCPU
     * and leave it running. */
    userland_finish_threads(proc->child_ctx ? proc->child_ctx : ctx, proc, NULL);
    userland_notify_parent(ctx, proc, UAPI_SIGCHLD);
    /* A kill bypasses exit(2), so the auto-reap in userland_exit_process() never
     * runs for the killed process. When nobody is left to wait for it (a
     * reparented orphan, or a parent that already exited) the record would sit
     * in the registry as a permanent zombie - /proc/<pid> stays, state Z, and
     * the address space never goes away. Drop it here for the same reason. */
    if (!proc->run_root && !userland_parent_alive(proc)) {
        RVVM_TRC(RVVM_TRC_JOB, "reap killed orphan: pid=%u ppid=%u",
                 proc->pid, proc->ppid);
        userland_proc_forget(proc->parent_ctx ? proc->parent_ctx : ctx, proc);
    }
}

/* ============================================================
 * Job control: process groups
 *
 * A signal a terminal produces (^C, ^Z) is not addressed to a process: it goes
 * to the foreground *process group*, whose members need not even share an
 * address space (each fork() gets one of its own). Groups are therefore
 * searched in the *family* - the context tree - rather than in one registry.
 *
 * A record is filed in two registries (its parent's and its own), so the walk
 * counts a process only in the context that owns its address space, and
 * descends into the contexts of the processes that were filed here by their
 * parent. That visits every process exactly once.
 * ============================================================ */
#define USERLAND_GROUP_MAX 64

struct userland_group {
    rvvm_process_t* proc[USERLAND_GROUP_MAX];
    size_t          count;
};

/* Collect the live members of process group @pgid in @ctx and below. */
static void userland_group_collect(rvvm_userland_t* ctx, uint32_t pgid,
                                   struct userland_group* out, unsigned depth)
{
    rvvm_userland_t* children[USERLAND_GROUP_MAX];
    size_t           nchildren = 0;

    if (!ctx || depth >= USERLAND_FAMILY_DEPTH_MAX) {
        return;
    }

    spin_lock(&ctx->proc_lock);
    vector_foreach(ctx->procs, i) {
        rvvm_process_t* proc = vector_at(ctx->procs, i);
        if (atomic_load_uint32(&proc->exited) || proc->host_pid) {
            continue;   // Gone, or executed by a host process of its own
        }
        if (userland_proc_ctx(ctx, proc) != ctx) {
            /* Filed here by its parent: its threads live in the child context,
             * which is walked below. */
            if (proc->child_ctx && nchildren < STATIC_ARRAY_SIZE(children)) {
                children[nchildren++] = proc->child_ctx;
            }
            continue;
        }
        if (proc->pgid == pgid && out->count < USERLAND_GROUP_MAX) {
            out->proc[out->count++] = userland_proc_ref(proc);
        }
    }
    spin_unlock(&ctx->proc_lock);

    for (size_t i = 0; i < nchildren; ++i) {
        userland_group_collect(children[i], pgid, out, depth + 1);
    }
}

/* Is any member of process group @pgid alive in @ctx's family? The liveness
 * probe behind kill(-pgid, 0). */
static bool userland_group_alive(rvvm_userland_t* ctx, uint32_t pgid)
{
    struct userland_group group = {0};
    userland_group_collect(ctx, pgid, &group, 0);
    for (size_t i = 0; i < group.count; ++i) {
        userland_proc_unref(group.proc[i]);
    }
    return group.count != 0;
}

/* Does @proc have a guest handler for @sig? A stop signal with a handler runs
 * the handler instead of stopping (SIGSTOP/SIGKILL, which cannot be caught,
 * never get here). */
static bool userland_proc_handles(rvvm_userland_t* ctx, rvvm_process_t* proc, uint32_t sig)
{
    rvvm_userland_t* own = userland_proc_ctx(ctx, proc);
    if (sig >= STATIC_ARRAY_SIZE(own->siga)) {
        return false;
    }
    uint64_t handler = own->siga[sig].handler;
    return handler != (uint64_t)SIG_DFL && handler != (uint64_t)SIG_IGN;
}

/* Raise SIGCHLD in the parent's context.
 *
 * The parent usually runs in an address space of its own, so this is a
 * cross-context delivery: it is what makes `cmd &` notice a job finishing (the
 * shell's handler runs, or its rt_sigsuspend returns) without polling.
 *
 * It is delivered even when the parent is the one that asked for the state
 * change, which is not an optimization but the contract: a shell stops its own
 * background job (`kill -STOP %1`) and *then* has to be told it stopped - that
 * is how `jobs` learns to print "Stopped" instead of "Running", and Linux
 * notifies the parent for stop and continue exactly the same way. */
static void userland_notify_parent(rvvm_userland_t* actor, rvvm_process_t* proc, uint32_t sig)
{
    (void)actor;
    if (!proc->parent_ctx) {
        return;   // The run's root has no parent to tell
    }
    userland_deliver_signal(proc->parent_ctx, sig);
}

/* Stop @proc: park its address space and remember the signal that did it, so a
 * wait4(WUNTRACED) can report WIFSTOPPED. Nothing is torn down - SIGCONT
 * resumes it in place. */
static void userland_proc_stop(rvvm_userland_t* ctx, rvvm_process_t* proc, int sig)
{
    if (atomic_load_uint32(&proc->exited) || atomic_load_uint32(&proc->stopped)) {
        return;
    }
        RVVM_TRC(RVVM_TRC_JOB, "job: pid=%u pgid=%u STOP sig=%d", proc->pid, proc->pgid, sig);
    proc->stop_signal   = sig;
    proc->stop_reported = 0;
    atomic_store_uint32(&proc->stopped, 1);
    userland_ctx_stop(userland_proc_ctx(ctx, proc));
    /* Wakes a parent blocked in wait4(WUNTRACED). */
    rvvm_event_wake(&proc->exit_event);
    userland_notify_parent(ctx, proc, UAPI_SIGCHLD);
}

/* SIGCONT: resume a stopped process, and flag the event so a
 * wait4(WCONTINUED) can consume it. A process that was not stopped is left
 * alone - Linux reports a continue only for one that had stopped. */
static void userland_proc_cont(rvvm_userland_t* ctx, rvvm_process_t* proc)
{
    if (atomic_load_uint32(&proc->exited)) {
        return;
    }
    if (atomic_swap_uint32(&proc->stopped, 0)) {
            RVVM_TRC(RVVM_TRC_JOB, "job: pid=%u pgid=%u CONT", proc->pid, proc->pgid);
        proc->stop_signal = 0;
        userland_ctx_continue(userland_proc_ctx(ctx, proc));
        atomic_store_uint32(&proc->continued, 1);
        rvvm_event_wake(&proc->exit_event);
        userland_notify_parent(ctx, proc, UAPI_SIGCHLD);
    }
}

/* Apply @sig to one process, with the default disposition on the emulator's
 * side (it cannot run a host-installed handler).
 *
 * A stop signal parks its target, SIGCONT resumes it, a catchable signal with a
 * registered handler runs in that process, and everything else ends it - its
 * parent reaps it through the registry, exactly as if it had been signalled on
 * Linux. */
static void userland_proc_signal(rvvm_userland_t* ctx, rvvm_process_t* proc, uint32_t sig)
{
    if (sig == UAPI_SIGCONT) {
        userland_proc_cont(ctx, proc);
    } else if (userland_sig_stops(sig) &&
               (userland_sig_uncatchable(sig) || !userland_proc_handles(ctx, proc, sig))) {
        userland_proc_stop(ctx, proc, (int)sig);
    } else if (userland_sig_ignored_by_default(sig)) {
        /* Default disposition: ignored. A registered handler runs, and with
         * none the signal is dropped - it must not end the process. */
        (void)userland_deliver_signal(userland_proc_ctx(ctx, proc), sig);
    } else if (!userland_deliver_signal(userland_proc_ctx(ctx, proc), sig)) {
        userland_kill_process(ctx, proc, (int)sig);
    }
}

/* Deliver @sig to every member of process group @pgid in @ctx's family.
 *
 * This is what the terminal's line discipline calls: ^C and ^Z go to the
 * foreground group, not to whichever process happens to be reading.
 *
 * Returns the number of processes the signal reached. Zero is not an error: the
 * foreground group is often the reader's own, and the caller delivers to itself
 * then. */
static size_t userland_signal_group(rvvm_userland_t* ctx, uint32_t pgid, uint32_t sig)
{
    struct userland_group group = {0};

    if (!pgid || !sig) {
        return 0;   // No group, or a liveness probe rather than a signal
    }
    userland_group_collect(userland_family_root(ctx), pgid, &group, 0);
        RVVM_TRC(RVVM_TRC_JOB, "job: group %u <- sig %u, %u member(s)", pgid, sig, (unsigned)group.count);

    for (size_t i = 0; i < group.count; ++i) {
        userland_proc_signal(ctx, group.proc[i], sig);
        userland_proc_unref(group.proc[i]);
    }
    return group.count;
}

/* Defined with /proc, far below; kill(2) above it needs the family-wide lookup. */
static rvvm_process_t* userland_proc_find_family(rvvm_userland_t* ctx, uint32_t pid,
                                                 rvvm_userland_t** home);

/* Route a signal at @pid and return the guest errno to hand back, 0 on success.
 *
 * The pid selects what is signalled, as on Linux:
 *   pid > 0   that process
 *   pid == 0  every process of the caller's own group
 *   pid < -1  every process of group -pid
 *   pid == -1 "every process it may signal", which is not modelled - reported
 *             as ESRCH rather than quietly signalling the whole family
 *
 * A pid is validated against the registry, never handed to the host - it names a
 * guest process, and a host pid belongs to something else entirely. A host-backed
 * child - a guest process that a host process of its own is executing - can only
 * be reached through that host process, so the signal goes there; the guest's own
 * handler does not run in it, an approximation the in-process fork() removes.
 */
static rvvm_addr_t userland_signal_pid(rvvm_userland_t* ctx, rvvm_user_thread_t* self, int32_t pid, uint32_t sig)
{
    if (sig >= STATIC_ARRAY_SIZE(ctx->siga)) {
        return -UAPI_EINVAL;
    }

    if (pid <= 0) {
        uint32_t own_pgid = self && self->proc ? self->proc->pgid : 0;
        uint32_t pgid     = (pid == 0) ? own_pgid : (uint32_t)(-pid);
        if (pid == -1) {
            /* "Every process the caller may signal". Not modelled: reporting
             * ESRCH is honest, quietly signalling the whole family is not. */
            return -UAPI_ESRCH;
        }
            RVVM_TRC(RVVM_TRC_JOB, "job: kill(%d, %u) from pgid=%u", pid, sig, own_pgid);
        if (sig == 0) {
            // kill(-pgid, 0): a liveness probe for the group, not a signal
            if (pgid && pgid == own_pgid) {
                return 0;   // The caller is a member, so the group exists
            }
            return userland_group_alive(userland_family_root(ctx), pgid) ? 0 : -UAPI_ESRCH;
        }
        if (!userland_signal_group(ctx, pgid, sig)) {
            /* Nothing of the group is alive. The caller's own group still
             * counts as signalled: the caller is one of its members, which is
             * what makes `kill(0, SIGCONT)` from a shell meaningful. */
            return pgid == own_pgid ? 0 : -UAPI_ESRCH;
        }
        return 0;
    }

    /* A pid names a process in the whole family, not only in the caller's own
     * registry: a shell's `kill $PPID`, `timeout`'s watchdog killing the
     * command it wraps, and `kill -0 <ancestor>` are all cross-address-space
     * here, because every fork() is. Looking only in ctx->procs made all of
     * them ESRCH. */
    rvvm_userland_t* home = NULL;
    rvvm_process_t*  target = userland_proc_find_family(ctx, (uint32_t)pid, &home);
    if (!target) {
        return -UAPI_ESRCH;
    }
    if (target->host_pid) {
        int host_pid = target->host_pid;
        userland_proc_unref(target);
        return errno_ret(kill((pid_t)host_pid, (int)sig));
    }

    if (sig == 0) {
        // kill(pid, 0) is a liveness probe, not a signal
        userland_proc_unref(target);
        return 0;
    }

    userland_proc_signal(home ? home : ctx, target, sig);
    userland_proc_unref(target);
    return 0;
}

/* tkill(tid, sig): route through the process that owns @tid. A tid is meaningful
 * to this call, so a thread that is gone is ESRCH, like Linux. */
static rvvm_addr_t userland_signal_tid(rvvm_userland_t* ctx, rvvm_user_thread_t* self, int32_t tid, uint32_t sig)
{
    uint32_t pid = 0;

    if (tid > 0) {
        spin_lock(&ctx->userland_threads_lock);
        vector_foreach(ctx->userland_threads, i) {
            rvvm_user_thread_t* thread = vector_at(ctx->userland_threads, i);
            if ((int32_t)thread->tid == tid) {
                pid = thread->proc ? thread->proc->pid : 0;
                break;
            }
        }
        spin_unlock(&ctx->userland_threads_lock);
        if (!pid) {
            return -UAPI_ESRCH;
        }
    }
    return userland_signal_pid(ctx, self, (int32_t)pid, sig);
}

/* ============================================================
 * Job control: process groups and sessions
 *
 * A group is identified by the pid of its leader, and a session by the pid of
 * the process that created it, so neither needs a table - the identity lives on
 * the process record (rvvm_process_t::pgid/sid). What the calls below have to
 * get right is the handful of failures a shell's job-control setup probes for,
 * because getting those wrong is what makes a shell decide the terminal is not
 * its own and turn job control off ("can't access tty").
 * ============================================================ */

/* setpgid(2): move process @pid into group @pgid. 0 for either means "me" and
 * "a group I lead".
 *
 * EPERM on a session leader is not an arbitrary check: a session leader's group
 * *is* its session, and moving it would split the two apart. ESRCH on an
 * unknown pid, and on a pid in another session (a shell must not be able to
 * move somebody else's process). */
static rvvm_addr_t userland_setpgid(rvvm_userland_t* ctx, rvvm_user_thread_t* self,
                                   int32_t pid, int32_t pgid)
{
    rvvm_process_t* target;
    uint32_t        self_pid = self && self->proc ? self->proc->pid : 0;
    uint32_t        self_sid = self && self->proc ? self->proc->sid : 0;

    if (pid == 0) {
        target = userland_proc_ref(self ? self->proc : NULL);
    } else if (pid > 0) {
        target = userland_proc_find(ctx, (uint32_t)pid);
    } else {
        return -UAPI_EINVAL;
    }
    if (!target) {
        return -UAPI_ESRCH;
    }
    if (pgid < 0) {
        userland_proc_unref(target);
        return -UAPI_EINVAL;
    }
    if (pgid == 0) {
        pgid = (int32_t)target->pid;
    }
    if (target->pgid == (uint32_t)pgid) {
        /* Already there: nothing to change, so nothing to refuse. This is the
         * call a shell makes to give itself a group of its own, and a shell that
         * checks the result must not be told its own group is off limits. */
        userland_proc_unref(target);
        return 0;
    }
    if (target->pid == target->sid) {
        userland_proc_unref(target);   // A session leader: EPERM, see above
        return -UAPI_EPERM;
    }
    if (target->sid != self_sid) {
        userland_proc_unref(target);   // Another session's process
        return -UAPI_ESRCH;
    }
    /* Only the process itself or its parent may move it. */
    if (self_pid != target->pid && self_pid != target->ppid) {
        userland_proc_unref(target);
        return -UAPI_EPERM;
    }
    target->pgid = (uint32_t)pgid;
    userland_proc_unref(target);
    return 0;
}

/* getpgid(2) / getpgrp(2) / getsid(2): all three are "look @pid up and answer
 * one of its ids", with pid 0 meaning the caller. */
static rvvm_addr_t userland_proc_id_query(rvvm_userland_t* ctx, rvvm_user_thread_t* self,
                                         int32_t pid, bool want_sid)
{
    rvvm_process_t* target;
    uint32_t        ret;

    if (pid == 0) {
        target = userland_proc_ref(self ? self->proc : NULL);
    } else if (pid > 0) {
        target = userland_proc_find(ctx, (uint32_t)pid);
    } else {
        return -UAPI_EINVAL;
    }
    if (!target) {
        return -UAPI_ESRCH;
    }
    ret = want_sid ? target->sid : target->pgid;
    userland_proc_unref(target);
    return ret;
}

/* setsid(2): start a new session, led by the caller's own new group.
 *
 * A process that already leads a group cannot start one (EPERM) - which is
 * exactly the test a shell uses to learn it is already a session leader, so
 * answering 0 unconditionally here would tell it the opposite of the truth. */
static rvvm_addr_t userland_setsid(rvvm_userland_t* ctx, rvvm_process_t* proc)
{
    if (!proc) {
        return -UAPI_ESRCH;
    }
    if (proc->pgid == proc->pid) {
        return -UAPI_EPERM;
    }
    proc->sid  = proc->pid;
    proc->pgid = proc->pid;
    /* A new session has no controlling terminal - that is the point of starting
     * one, and it is what a session server relies on: it drops whatever terminal
     * it inherited, so /dev/tty answers the pty it is about to claim and not the
     * one its parent was started on. */
    userland_clear_ctty(ctx);
    return proc->pid;
}

/* ============================================================
 * setitimer(2) and the SIGALRM it feeds
 *
 * The interval is not the host's to keep. A host setitimer() would expire as a
 * SIGALRM on *this* process, where rt_sigaction() installed a shim that does
 * nothing but log - the guest's handler only ever runs because the emulator
 * queues the signal and the vCPU injects it at an instruction boundary (see
 * userland_deliver_signal). Serving ITIMER_REAL from a thread of our own is
 * therefore both the only way on win32 (no setitimer() there at all: the shim's
 * is an ENOSYS stub), and the only way the guest's handler ever runs on the
 * others.
 *
 * Only ITIMER_REAL is served: the CPU-time timers (ITIMER_VIRTUAL/PROF) need
 * per-thread CPU accounting this userland does not keep, so they report EINVAL
 * rather than pretending to run.
 *
 * The state is per address space, which is what it has to be: an in-process
 * fork() gives the child its own context and therefore its own timer.
 * ============================================================ */
#define UAPI_ITIMER_REAL 0
#define UAPI_SIGALRM     14

/* Monotonic nanoseconds. Every wait this file does is measured with it, so it
 * is defined for every host, not only the one without setitimer(). */
static uint64_t userland_monotonic_ns(void)
{
    struct timespec ts = {0};
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* Sleep until @deadline. Returns 0 when the sleep completed, or the nanoseconds
 * still left when a signal ended it - which is what nanosleep(2) reports in
 * @rem, and what its callers restart with.
 *
 * The emulator's own blocking calls have to be interruptible: a signal is
 * injected at the vCPU's next instruction boundary, and a guest parked inside
 * one of these never reaches one. Delivering only after the sleep returned on
 * its own is how an alarm half a second late - or never - happens.
 *
 * The remainder has to be honest: a libc that retries on EINTR (musl's
 * nanosleep loop) would otherwise restart the *full* interval every time and
 * never make progress against a repeating signal. */
static uint64_t userland_sleep_until(uint64_t deadline_ns)
{
    rvvm_userland_t* ctx = uctx();

    for (;;) {
        uint64_t now = userland_monotonic_ns();
        if (atomic_load_uint32(&ctx->sig_pending)) {
            return now < deadline_ns ? (deadline_ns - now) : 1;
        }
        if (now >= deadline_ns) {
            return 0;
        }
        /* userland_deliver_signal() wakes this event, which is what makes the
         * wait end the moment a signal is queued rather than at the next
         * poll boundary. Any other wake just re-loops. */
        rvvm_event_wait(&ctx->tty_in_event, deadline_ns - now);
    }
}

typedef struct userland_itimer {
    rvvm_userland_t* ctx;
    rvvm_thread_t*   thread;
    spinlock_t       lock;
    rvvm_event_t     wake;       // armed / disarmed / stopped
    uint64_t         deadline_ns;// 0 = disarmed
    uint64_t         interval_ns;// 0 = one-shot
    uint32_t         stopped;
    bool             started;
} userland_itimer_t;

static void* userland_itimer_thread(void* arg)
{
    userland_itimer_t* it = arg;

    while (!atomic_load_uint32(&it->stopped)) {
        uint64_t deadline, interval;

        spin_lock(&it->lock);
        deadline = it->deadline_ns;
        interval = it->interval_ns;
        spin_unlock(&it->lock);

        if (!deadline) {
            /* Disarmed: sleep until something arms us again. */
            rvvm_event_wait(&it->wake, RVVM_EVENT_INFINITE);
            continue;
        }

        uint64_t now = userland_monotonic_ns();
        if (now < deadline) {
            rvvm_event_wait(&it->wake, deadline - now);
            continue;
        }

        spin_lock(&it->lock);
        /* Rearm before delivering, so a handler that sets a new timer is not
         * overwritten by the expiry it is running in. */
        it->deadline_ns = interval ? (now + interval) : 0;
        spin_unlock(&it->lock);

        /* pid 0: the signal is for whoever is running here, which is the only
         * process a timer can mean. Undeliverable (no handler) means the
         * default disposition, exactly as kill(2) reports it. */
        RVVM_TRC(RVVM_TRC_SIGNAL, "itimer: pid %u expired, SIGALRM to the main thread",
                  it->ctx->pid);
        userland_signal_pid(it->ctx, it->ctx->userland_main_thread, 0, UAPI_SIGALRM);
    }
    return NULL;
}

/* setitimer(ITIMER_REAL, @newval, @oldval) in guest errno terms. */
static rvvm_addr_t userland_setitimer_real(rvvm_userland_t* ctx,
                                           const struct uapi_itimerval* newval,
                                           struct uapi_itimerval* oldval)
{
    if (!ctx->itimer) {
        ctx->itimer = safe_new_obj(userland_itimer_t);
        if (!ctx->itimer) {
            return -UAPI_ENOMEM;
        }
        ctx->itimer->ctx = ctx;
        rvvm_lock_init(&ctx->itimer->lock);
        rvvm_event_init(&ctx->itimer->wake);
    }

    userland_itimer_t* it = ctx->itimer;
    uint64_t now = userland_monotonic_ns();
    bool     start = false;

    spin_lock(&it->lock);
    if (oldval) {
        memset(oldval, 0, sizeof(*oldval));
        if (it->deadline_ns > now) {
            uint64_t left = it->deadline_ns - now;
            oldval->it_value.tv_sec  = left / 1000000000ULL;
            oldval->it_value.tv_usec = (left / 1000ULL) % 1000000ULL;
        }
        oldval->it_interval.tv_sec  = it->interval_ns / 1000000000ULL;
        oldval->it_interval.tv_usec = (it->interval_ns / 1000ULL) % 1000000ULL;
    }
    uint64_t value_ns = 0, interval_ns = 0;
    if (newval) {
        value_ns    = (uint64_t)newval->it_value.tv_sec * 1000000000ULL +
                      (uint64_t)newval->it_value.tv_usec * 1000ULL;
        interval_ns = (uint64_t)newval->it_interval.tv_sec * 1000000000ULL +
                      (uint64_t)newval->it_interval.tv_usec * 1000ULL;
    }
    it->interval_ns = value_ns ? interval_ns : 0;
    it->deadline_ns = value_ns ? (now + value_ns) : 0;
    RVVM_TRC(RVVM_TRC_SIGNAL, "itimer: pid %u arms value=%llu ns interval=%llu ns (now %llu)",
              ctx->pid, (unsigned long long)value_ns, (unsigned long long)interval_ns,
              (unsigned long long)now);
    if (value_ns && !it->started) {
        it->started = true;
        start = true;
    }
    spin_unlock(&it->lock);

    rvvm_event_wake(&it->wake);

    if (start) {
        it->thread = rvvm_thread_create(userland_itimer_thread, it);
        if (!it->thread) {
            it->started = false;
            return -UAPI_EAGAIN;
        }
    }
    return 0;
}

/* The run is over: the timer thread holds a pointer to this context, so it has
 * to be gone before the context is. */
static void userland_itimer_stop(rvvm_userland_t* ctx)
{
    userland_itimer_t* it = ctx->itimer;
    if (!it) {
        return;
    }
    atomic_store_uint32(&it->stopped, 1);
    rvvm_event_wake(&it->wake);
    if (it->thread) {
        rvvm_thread_join(it->thread);
    }
    free(it);
    ctx->itimer = NULL;
}

/* ============================================================
 * Pseudo-terminals
 *
 * A pty is a pair of descriptors with a line discipline between them: what the
 * master writes is what the slave reads (through the input rules - ICRNL,
 * canonical line assembly, echo), and what the slave writes is what the master
 * reads (through the output rules - ONLCR). It is what makes a login session
 * possible at all: the shell a server execs is given the *slave* as its stdin,
 * stdout and stderr, and the server ships bytes between the master and its
 * client. Without one, an interactive session over a socket has nothing to run
 * on.
 *
 * On a Linux or Android host a guest open of /dev/ptmx reaches the real kernel
 * one: /dev is one of the paths that bypass the prefix mapping entirely (see
 * path_bypass()), and the ioctls on its fd are forwarded to the host. Windows
 * has no /dev at all, so the pair is made here instead - two fds from a
 * reserved range, no host descriptor behind either, with the discipline the
 * console input path already implements (which is why the two share its termios
 * handling).
 * ============================================================ */
#define USERLAND_PTY_MAX   16
#define USERLAND_PTY_RING  4096

/* Where a pty's two fds live: far above any host fd, and clear of the asset
 * mount's synthetic ones. Even index is a master, odd its slave. */
#define RVVM_PTY_FD_BASE   0x7B000000

/* c_oflag / c_cflag bit the output side acts on (asm-generic values). */
#define UAPI_TTY_OPOST 0x1
#define UAPI_TTY_ONLCR 0x4

typedef struct {
    uint8_t buf[USERLAND_PTY_RING];
    size_t  head;
    size_t  len;
} userland_pty_ring;

struct userland_pty {
    uint32_t     index;            // N of /dev/pts/N
    spinlock_t   lock;
    rvvm_event_t event;            // wakes a reader parked on an empty ring
    userland_pty_ring to_slave;    // written by the master, read by the slave
    userland_pty_ring to_master;   // written by the slave, read by the master
    uint8_t      slave_line[TTY_IN_LINE];
    size_t       slave_line_len;   // canonical line under construction
    uint32_t     lflag;            // c_lflag: ICANON, ECHO
    uint32_t     iflag;            // c_iflag: ICRNL
    uint32_t     oflag;            // c_oflag: ONLCR
    uint8_t      cc[TTY_CC_NCCS];  // c_cc: VINTR, VERASE, VEOF, VSUSP, VMIN
    uint32_t     rows;
    uint32_t     cols;
    bool         locked;           // TIOCSPTLCK: a slave may not be opened yet
    bool         slave_eof;        // master wrote VEOF on an empty line
    /* At most one process group reads, like a real terminal: the master's side
     * sets it with tcsetpgrp(3) (TIOCSPGRP) and ^C / ^Z are delivered to it.
     * 0 = nobody claimed one, and TIOCGPGRP then answers the caller. */
    uint32_t     fg_pgid;
    /* How many descriptors hold each end: an in-process fork() hands the child
     * a copy of the same fd, and the pair outlives the last of them. */
    uint32_t     refs[2];          // [0] master, [1] slave
};

static bool userland_pty_end_open(struct userland_pty* pty, bool master)
{
    return pty->refs[master ? 0 : 1] != 0;
}

/* The pairs are emulator-wide, not per address space: an in-process fork()
 * hands the child the same pty fd, and both sides have to reach the same pair -
 * that is what inheriting one from a real kernel means. Their lifetime is the
 * two descriptors', not any one machine's. */
static spinlock_t           userland_pty_lock = RVVM_LOCK_INIT;
static struct userland_pty* userland_ptys[USERLAND_PTY_MAX];

static int userland_pty_master_fd(uint32_t index)
{
    return (int)(RVVM_PTY_FD_BASE + index * 2);
}

static int userland_pty_slave_fd(uint32_t index)
{
    return (int)(RVVM_PTY_FD_BASE + index * 2 + 1);
}

/* Decode a descriptor the fd table is carrying: a pty fd is a number from the
 * reserved range, and the low bit says which end it is. */
static bool userland_pty_by_fd(int fd, struct userland_pty** out_pty, bool* out_master)
{
    if (fd < 0 || (uint32_t)fd < RVVM_PTY_FD_BASE) {
        return false;
    }
    uint32_t slot = ((uint32_t)fd - RVVM_PTY_FD_BASE);
    uint32_t index = slot / 2;
    if (index >= USERLAND_PTY_MAX) {
        return false;
    }
    spin_lock(&userland_pty_lock);
    struct userland_pty* pty = userland_ptys[index];
    spin_unlock(&userland_pty_lock);
    if (!pty) {
        return false;
    }
    if (out_pty) {
        *out_pty = pty;
    }
    if (out_master) {
        *out_master = (slot & 1) == 0;
    }
    return true;
}

/* A new pair, with its master open. -1 when they are all taken. */
static int userland_pty_alloc(void)
{
    spin_lock(&userland_pty_lock);
    int index = -1;
    for (uint32_t i = 0; i < USERLAND_PTY_MAX; ++i) {
        if (!userland_ptys[i]) {
            index = (int)i;
            break;
        }
    }
    /* Claim the slot under the lock so two threads cannot both get it. */
    if (index >= 0) {
        userland_ptys[index] = (struct userland_pty*)(size_t)-1;
    }
    spin_unlock(&userland_pty_lock);
    if (index < 0) {
        return -1;
    }

    struct userland_pty* pty = safe_new_obj(struct userland_pty);
    if (!pty) {
        spin_lock(&userland_pty_lock);
        userland_ptys[index] = NULL;
        spin_unlock(&userland_pty_lock);
        return -1;
    }
    pty->index       = (uint32_t)index;
    pty->lflag       = TTY_LFLAG_DEFAULT;
    pty->iflag       = TTY_IFLAG_DEFAULT;
    pty->oflag       = UAPI_TTY_OPOST | UAPI_TTY_ONLCR;
    tty_cc_init(pty->cc);
    pty->rows        = 24;
    pty->cols        = 80;
    pty->locked      = true;   // a slave is opened only after TIOCSPTLCK
    pty->refs[0]     = 1;      // the master this allocation is for
    rvvm_lock_init(&pty->lock);
    rvvm_event_init(&pty->event);

    spin_lock(&userland_pty_lock);
    userland_ptys[index] = pty;
    spin_unlock(&userland_pty_lock);
    return index;
}

/* Another descriptor for an end that already exists: opening /dev/pts/N a
 * second time, or a fork()ed child inheriting one. */
static void userland_pty_ref(struct userland_pty* pty, bool master)
{
    spin_lock(&pty->lock);
    pty->refs[master ? 0 : 1]++;
    spin_unlock(&pty->lock);
}

/* One descriptor for an end is gone. The pair itself goes with the last of
 * them - and only then, since a fork()ed child still reading the slave has to
 * keep seeing it. */
static void userland_pty_release(struct userland_pty* pty, bool master)
{
    uint32_t left;

    spin_lock(&pty->lock);
    if (pty->refs[master ? 0 : 1]) {
        pty->refs[master ? 0 : 1]--;
    }
    left = pty->refs[0] + pty->refs[1];
    spin_unlock(&pty->lock);

    if (!left) {
        spin_lock(&userland_pty_lock);
        if (userland_ptys[pty->index] == pty) {
            userland_ptys[pty->index] = NULL;
        }
        spin_unlock(&userland_pty_lock);
        /* The hangup is told to whoever is parked on the other end *before* the
         * pair goes: the event lives in the object being freed here. */
        rvvm_event_wake(&pty->event);
        free(pty);
        return;
    }
    /* A reader parked on the other end has to notice the hangup. */
    rvvm_event_wake(&pty->event);
}

/* Make @pty (its slave end) @ctx's controlling terminal, NULL to drop whatever
 * it had.
 *
 * This is the whole of the terminal's *ownership*: the pair is referenced while
 * a session holds it, so it cannot be freed and its slot cannot be recycled
 * under the session's feet - and open("/dev/tty") can then answer it instead of
 * the run's console. What it is *not* is access control: no signal here checks
 * that a process belongs to the terminal's session. */
static void userland_set_ctty(rvvm_userland_t* ctx, struct userland_pty* pty)
{
    if (ctx->ctty == pty) {
        return;
    }
    userland_clear_ctty(ctx);
    ctx->ctty = pty;
    if (pty) {
        userland_pty_ref(pty, false);
    }
}

/* Drop it. A session leaves its terminal with setsid(2) (a new session has no
 * controlling terminal), with TIOCNOTTY, or by going away entirely. */
static void userland_clear_ctty(struct rvvm_userland* ctx)
{
    if (!ctx || !ctx->ctty) {
        return;
    }
    struct userland_pty* pty = ctx->ctty;
    ctx->ctty = NULL;
    userland_pty_release(pty, false);   // The reference the claim held
}

static size_t pty_ring_put(userland_pty_ring* ring, const uint8_t* src, size_t len)
{
    size_t room = USERLAND_PTY_RING - ring->len;
    size_t n = len > room ? room : len;
    for (size_t i = 0; i < n; ++i) {
        ring->buf[(ring->head + ring->len + i) % USERLAND_PTY_RING] = src[i];
    }
    ring->len += n;
    return n;
}

static size_t pty_ring_get(userland_pty_ring* ring, uint8_t* dst, size_t len)
{
    size_t n = len > ring->len ? ring->len : len;
    for (size_t i = 0; i < n; ++i) {
        dst[i] = ring->buf[(ring->head + i) % USERLAND_PTY_RING];
    }
    ring->head = (ring->head + n) % USERLAND_PTY_RING;
    ring->len -= n;
    return n;
}

/* The slave wrote: ONLCR turns its bare LF into the CRLF a terminal expects, and
 * the result is what the master reads.
 *
 * Returns how many bytes of @src were consumed - not how many reached the
 * master, which ONLCR makes a larger number. A write(2) that answered with the
 * emitted count is a write(2) that hands back more than it was given, and musl's
 * stdio advances its buffer by that answer: one LF in a buffered write made it
 * subtract more than it had, wrap round to SIZE_MAX, and send the next write
 * with a length of 0xffffffff (which the emulator, correctly, called EFAULT).
 * A shell in a pty is exactly the program that writes lines through stdio. */
static size_t userland_pty_slave_put(struct userland_pty* pty, const uint8_t* src, size_t len)
{
    spin_lock(&pty->lock);
    size_t done = 0;
    if (pty->oflag & UAPI_TTY_ONLCR) {
        for (size_t i = 0; i < len; ++i) {
            if (src[i] == '\n') {
                const uint8_t crlf[2] = {'\r', '\n'};
                if (pty->to_master.len + 2 > USERLAND_PTY_RING) {
                    break;   // No room for the pair: the LF is not consumed yet
                }
                pty_ring_put(&pty->to_master, crlf, 2);
            } else if (pty->to_master.len < USERLAND_PTY_RING) {
                pty_ring_put(&pty->to_master, src + i, 1);
            } else {
                break;
            }
            ++done;
        }
    } else {
        done = pty_ring_put(&pty->to_master, src, len);
    }
    spin_unlock(&pty->lock);
    rvvm_event_wake(&pty->event);
    return done;
}

/* The master wrote: these are the bytes a terminal would have typed, so they go
 * through the input discipline - ICRNL, canonical line assembly with erase, and
 * echo back at whoever is on the other end.
 *
 * ISIG is the job-control half: ^C and ^Z are not data, they signal the
 * session's foreground group. @ctx is the context the write came from, which is
 * where the group is looked up from (the group may live in another address
 * space - a server holding the master and a shell in a child of it is the
 * ordinary shape of an ssh-like session).
 *
 * Returns how many bytes of @src were consumed, which is the whole of @len
 * unless the input ring filled up: the rest is the caller's to write again, and
 * *not* something to drop - these are the user's keystrokes. A byte the line
 * discipline acts on itself (^C, ^Z, erase) needs no room and is always
 * consumed, so a ^C still works while a shell is not reading. */
static size_t userland_pty_master_put(struct userland_pty* pty, const uint8_t* src, size_t len,
                                      rvvm_userland_t* ctx)
{
    uint8_t echo[USERLAND_PTY_RING];
    size_t  echo_len = 0;
    size_t  done     = 0;
    uint32_t sig = 0;

    spin_lock(&pty->lock);
    bool canon = (pty->lflag & TTY_LFLAG_ICANON) != 0;
    bool icrnl = (pty->iflag & TTY_IFLAG_ICRNL) != 0;
    bool echo_on = (pty->lflag & TTY_LFLAG_ECHO) != 0;
    bool isig = (pty->lflag & TTY_LFLAG_ISIG) != 0;
    const uint8_t vintr = pty->cc[TTY_CC_VINTR];
    const uint8_t vsusp = pty->cc[TTY_CC_VSUSP];
    const uint8_t verase = pty->cc[TTY_CC_VERASE];
    const uint8_t veof = pty->cc[TTY_CC_VEOF];

    for (size_t i = 0; i < len; ++i) {
        uint8_t c = src[i];
        if (icrnl && c == '\r') {
            c = '\n';
        }
        if ((vintr && c == vintr) || (vsusp && c == vsusp)) {
            RVVM_TRC(RVVM_TRC_PTY, "pty: %s from the master (lflag %lx isig %d fg_pgid %u)",
                      (vintr && c == vintr) ? "INTR" : "SUSP", (unsigned long)pty->lflag, (int)isig,
                      pty->fg_pgid);
        }
        if (isig && ((vintr && c == vintr) || (vsusp && c == vsusp))) {
            /* ^C / ^Z: the byte is consumed by the line discipline, the pending
             * line is dropped, and the notation is echoed the way ECHOCTL makes
             * a real tty do it - independent of the guest's ECHO, which is off
             * in exactly the raw-mode editors that care. */
            const bool  ctrl_c = (vintr && c == vintr);
            char        note[4];
            tty_caret_note(c, note);
            sig = ctrl_c ? UAPI_SIGINT : UAPI_SIGTSTP;
            pty->slave_line_len = 0;
            if (echo_len + 4 <= sizeof(echo)) {
                memcpy(echo + echo_len, note, 4);
                echo_len += 4;
            }
            ++done;
            continue;
        }
        if (!canon) {
            if (pty->to_slave.len >= USERLAND_PTY_RING) {
                break;   // No room: the caller writes the rest later
            }
            pty_ring_put(&pty->to_slave, &c, 1);
            if (echo_on && echo_len < sizeof(echo)) {
                echo[echo_len++] = c;
            }
            ++done;
            continue;
        }
        if (verase && c == verase) {
            /* One Backspace takes one character out of the line under
             * construction, however many bytes of UTF-8 it took to type. */
            if (pty->slave_line_len) {
                size_t n = pty->slave_line_len;
                while (n > 1 && (pty->slave_line[n - 1] & 0xC0) == 0x80) {
                    n--;
                }
                pty->slave_line_len = n - 1;
                if (echo_on && echo_len + 3 < sizeof(echo)) {
                    echo[echo_len++] = '\b';
                    echo[echo_len++] = ' ';
                    echo[echo_len++] = '\b';
                }
            }
            ++done;
            continue;
        }
        if (veof && c == veof) {
            /* Ctrl-D: the pending line goes as it stands; on an empty line it
             * is end-of-file, which read() reports as 0. */
            if (pty->slave_line_len) {
                if (pty->to_slave.len + pty->slave_line_len > USERLAND_PTY_RING) {
                    break;   // The line waits for room, the byte is not consumed
                }
                pty_ring_put(&pty->to_slave, pty->slave_line, pty->slave_line_len);
                pty->slave_line_len = 0;
            } else {
                pty->slave_eof = true;
            }
            ++done;
            continue;
        }
        if (c == '\n') {
            /* The line and its newline go together: a half-flushed line would
             * reach the shell as a command nobody typed. */
            if (pty->to_slave.len + pty->slave_line_len + 1 > USERLAND_PTY_RING) {
                break;
            }
            if (pty->slave_line_len) {
                pty_ring_put(&pty->to_slave, pty->slave_line, pty->slave_line_len);
                pty->slave_line_len = 0;
            }
            pty_ring_put(&pty->to_slave, &c, 1);
            if (echo_on && echo_len + 2 <= sizeof(echo)) {
                echo[echo_len++] = '\r';
                echo[echo_len++] = '\n';
            }
            ++done;
            continue;
        }
        if (pty->slave_line_len < sizeof(pty->slave_line)) {
            pty->slave_line[pty->slave_line_len++] = c;
            if (echo_on && echo_len < sizeof(echo)) {
                echo[echo_len++] = c;
            }
        }
        /* A line longer than the buffer: the excess is dropped, as a real tty's
         * canonical buffer drops it (MAX_CANON), rather than stalling the writer
         * on a line the shell will never be handed. */
        ++done;
    }
    spin_unlock(&pty->lock);

    /* Echo lands in the master's read side, which is where a terminal would
     * have shown it - and it is what lets the far end of an ssh session see
     * what it typed. */
    if (echo_len) {
        spin_lock(&pty->lock);
        pty_ring_put(&pty->to_master, echo, echo_len);
        spin_unlock(&pty->lock);
    }
    rvvm_event_wake(&pty->event);

    if (sig) {
        /* The foreground group first; with none of it alive the signal belongs
         * to whoever wrote to the master - the session's own process - and
         * takes its disposition there, exactly as on the console. */
        if (!userland_signal_group(ctx, pty->fg_pgid, sig)) {
            if (!userland_deliver_signal(ctx, sig)) {
                rvvm_user_stop(ctx->machine, 128 + (int)sig);
            }
        }
    }
    return done;
}

/* Readable: data waiting, or a hangup / EOF the read has to report. */
static bool userland_pty_readable(struct userland_pty* pty, bool master)
{
    bool ready;
    spin_lock(&pty->lock);
    if (master) {
        ready = pty->to_master.len || !pty->refs[1];
    } else {
        ready = pty->to_slave.len || pty->slave_eof || !pty->refs[0];
    }
    spin_unlock(&pty->lock);
    return ready;
}

/* ============================================================
 * /dev entries the userland serves itself
 *
 * /dev bypasses the prefix mapping (see path_bypass()), which is what lets a
 * guest reach a real /dev/ptmx on a Linux or Android host. Windows has no /dev
 * at all, so the few devices a session cannot start without are answered here
 * with descriptors of the same kind the pty pair uses: numbers from a reserved
 * range, no host fd behind them.
 * ============================================================ */
#define RVVM_DEV_FD_BASE  0x7C000000

#define DEV_NULL          0
#define DEV_ZERO          1
#define DEV_RANDOM        2
/* The run's own console. A userland guest has exactly one terminal - the
 * session its host attached - so /dev/console and every /dev/ttyN name it. That
 * is what init, getty and a login shell need, and there is no second terminal
 * for them to reach anyway. */
#define DEV_CONSOLE       3
/* /dev/full: reads as zeros, and every write is ENOSPC - the device a program
 * that wants to know how its error path reports "no room" asks for. */
#define DEV_FULL          4

static bool userland_dev_by_fd(int fd, int* out_dev)
{
    if (fd < 0 || (uint32_t)fd < RVVM_DEV_FD_BASE) {
        return false;
    }
    uint32_t dev = (uint32_t)fd - RVVM_DEV_FD_BASE;
    if (dev > DEV_FULL) {
        return false;
    }
    if (out_dev) {
        *out_dev = (int)dev;
    }
    return true;
}

static int userland_dev_fd(int dev)
{
    return (int)(RVVM_DEV_FD_BASE + (uint32_t)dev);
}

static int64_t userland_dev_read(int dev, void* buf, size_t count, bool block)
{
    if (!buf) {
        return -UAPI_EFAULT;
    }
    switch (dev) {
        case DEV_NULL:  return 0;                       // EOF, always
        case DEV_ZERO:  memset(buf, 0, count); return (int64_t)count;
        case DEV_FULL:  memset(buf, 0, count); return (int64_t)count;
        case DEV_RANDOM: rvvm_randombytes(buf, count); return (int64_t)count;
        /* The console's input half is the same ring fd 0 reads: the host pushes
         * keyboard bytes into it with rvvm_user_tty_input(). A guest that asked
         * for O_NONBLOCK gets EAGAIN rather than a park - and not the 0 a
         * non-blocking empty read would be mistaken for. */
        case DEV_CONSOLE:
            if (!block && !user_tty_readable(uctx())) {
                return -UAPI_EAGAIN;
            }
            return user_tty_read(uctx(), buf, count, block);
    }
    return -UAPI_EINVAL;
}

static int64_t userland_dev_write(int dev, const void* buf, size_t count)
{
    /* The same empty-write rule as the pty writer: no bytes, no work, and the
     * base pointer is not looked at. */
    if (!count) {
        return 0;
    }
    if (!buf) {
        return -UAPI_EFAULT;
    }
    if (dev == DEV_CONSOLE) {
        /* The console's output half is what fd 1 does: parse the bytes into the
         * virtual TTY (so CR / ANSI escapes render) and then let them reach the
         * sink the host installed - logcat plus the Java console on Android,
         * stdout on win32. */
        rvvm_userland_t* ctx = uctx();
        user_tty_write(ctx, 1, buf, count);
        if (ctx->console_sink) {
            return errno_ret(ctx->console_sink(1, buf, count));
        }
        return errno_ret(write(1, buf, count));
    }
    if (dev == DEV_FULL) {
        /* The one thing /dev/full is for: every write is out of space, however
         * much room anything else has. */
        return -UAPI_ENOSPC;
    }
    (void)dev;   // /dev/null and /dev/zero both swallow everything
    return (int64_t)count;
}

/* The guest path names one of the devices above. */
static bool guest_dev_device(char* abs, size_t size, const char* path)
{
    if (!guest_path_absolutize(abs, size, path)) {
        return false;
    }
    if (!strcmp(abs, "/dev/ptmx") || !strcmp(abs, "/dev/pts/ptmx")) {
        return true;
    }
    if (!strncmp(abs, "/dev/pts/", 9)) {
        const char* num = abs + 9;
        if (!*num) {
            return false;   // "/dev/pts" itself is a directory, not a device
        }
        for (const char* p = num; *p; ++p) {
            if (*p < '0' || *p > '9') {
                return false;
            }
        }
        return true;
    }
    /* The run's terminal: /dev/console, /dev/tty, and the /dev/ttyN an inittab
     * respawns getty on. They all name the one session the host attached. */
    if (!strcmp(abs, "/dev/console") || !strcmp(abs, "/dev/tty")) {
        return true;
    }
    if (!strncmp(abs, "/dev/tty", 8)) {
        const char* num = abs + 8;
        if (!*num) {
            return false;   // "/dev/tty" is handled above
        }
        for (const char* p = num; *p; ++p) {
            if (*p < '0' || *p > '9') {
                return false;   // /dev/ttyS0 and friends are not the console
            }
        }
        return true;
    }
    return !strcmp(abs, "/dev/urandom") || !strcmp(abs, "/dev/random") ||
           !strcmp(abs, "/dev/null")    || !strcmp(abs, "/dev/zero")  ||
           !strcmp(abs, "/dev/full");
}

/* A host-made terminal pair: the host drives one end, a guest process is given
 * the other.
 *
 * Defined up here rather than with the pair-making code below, because the
 * device table below is answered earlier and has to hand back one of these'
 * slave ends - which needs the whole struct, not a pointer to a forward
 * declaration.
 *
 * `master` and `slave` are what they are on the host: a real descriptor pair
 * where there is a kernel pty, and numbers in the machine's own table on Windows,
 * which has no /dev at all. A session means the same thing either way - a
 * terminal a host can drive and a guest can claim - which is why one set of entry
 * points covers both and a host need not know which kind it got. */
struct rvvm_host_pty {
    int  master;                    /* the host's end: write to type, read for output */
    int  slave;                     /* what a guest is handed */
    int  rows;
    int  cols;
    /* The pid of the process the slave was given to, or 0. Kept so a resize can
     * find it again, and so the pair can be recognised as spent. */
    int32_t pid;
#if defined(_WIN32)
    /* Which pair, and the context that owns the table.
     *
     * The simulated table is the machine's, not the host's, and reading a pair
     * resolves the calling process through that machine's context - which a host
     * thread has none of. Both are therefore kept here, so the entry points need
     * not be handed a machine to work out what they already know. */
    uint32_t              index;
    struct userland_pty*  pty;
    rvvm_userland_t*      ctx;
#endif
};

/* Where a session's own terminals are looked up when a guest opens /dev/pts/N.
 * Defined with the pair-making code further down; declared here because the
 * device table is answered long before that. */
static struct rvvm_host_pty* vps_lookup(uint32_t index);

/* openat() on one of them, in host errno terms (the dispatch converts). */
static int userland_dev_open(const char* abs, int flags)
{
    (void)flags;   // every device here answers reads and writes alike

    if (!strcmp(abs, "/dev/ptmx") || !strcmp(abs, "/dev/pts/ptmx")) {
        return userland_pty_open_master();
    }
    if (!strncmp(abs, "/dev/pts/", 9)) {
        unsigned long index = 0;
        for (const char* p = abs + 9; *p; ++p) {
            index = index * 10 + (unsigned long)(*p - '0');
            if (index > 0xFFFFFF) {
                break;
            }
        }
#if !defined(_WIN32)
        /* A number this host handed out for a session answers with that
         * session's own terminal, not with the core's simulated pair.
         *
         * The two are different objects, and on a host with a kernel pty the
         * simulated one is nothing anybody holds: it exists so a *guest* can make
         * a terminal, which is a different job from the host making one. So the
         * number a host gave a guest, and the number the guest opens, have to
         * mean the same terminal - otherwise the guest is told to open a
         * /dev/pts/N that is not there, and reports ENOENT for a terminal that
         * plainly exists.
         *
         * The slave end is returned as it is, and the caller's fd table files it
         * as an ordinary host descriptor: read, write and ioctl then reach the
         * real pty through the existing routing (see userland_read_fd, where a
         * descriptor that is neither a /proc record nor a simulated pair nor the
         * console falls through to the host's own read). Nothing else has to
         * change, and the guest's TIOCSCTTY, its line discipline and its ^C are
         * the kernel's rather than a reimplementation of them.
         *
         * A number nobody registered falls through to the simulated pair below,
         * which is what a guest making its own terminal gets - unchanged. */
        struct rvvm_host_pty* hp = vps_lookup((uint32_t)index);
        if (hp) {
#if defined(_WIN32)
            /* The pair is this machine's own simulated one - there is no other on
             * a host with no /dev - and its ends are numbers in the machine's
             * table, not host descriptors. So the number is handed over as it is,
             * which is exactly what a guest opening /dev/pts/N gets anyway: a
             * second descriptor on the same pair, which is what
             * userland_pty_open_slave() is for. close(2) on it releases that
             * reference and nothing else, so the host's own end is untouched.
             *
             * dup() would be wrong here: it would hand the CRT a number out of a
             * range it never allocated. */
            return userland_pty_open_slave((uint32_t)index);
#else
            /* A *new* descriptor every time, as open(2) promises: two opens of
             * the same /dev/pts/N are two descriptors onto one terminal, and
             * closing one must not take the terminal away from the other. That is
             * also what keeps the host's own end out of the guest's hands - the
             * guest gets a duplicate and the host keeps the original, so a guest
             * that closes or dup2s cannot reach the master behind it.
             *
             * The duplicate is what lands in the guest's fd table as an ordinary
             * host descriptor, so read, write and ioctl reach the real pty
             * through the existing routing (userland_read_fd, where a descriptor
             * that is no /proc record, no simulated pair and not the console
             * falls through to the host's own read). Nothing else changes, and the
             * guest's TIOCSCTTY, its line discipline and its ^C are the kernel's
             * rather than a reimplementation of them. */
            int dup_fd = dup(hp->slave);
            if (dup_fd < 0) {
                rvvm_info("session: dup of /dev/pts/%lu failed: %s",
                          index, strerror(errno));
                return -1;
            }
            return dup_fd;
#endif
        }
#endif
        return userland_pty_open_slave((uint32_t)index);
    }
    if (!strcmp(abs, "/dev/urandom") || !strcmp(abs, "/dev/random")) {
        return userland_dev_fd(DEV_RANDOM);
    }
    if (!strcmp(abs, "/dev/tty")) {
        /* The caller's *own* terminal: the pty its session claimed, or the run's
         * console when it has none. It is how vi, less and login reach "my
         * terminal" - including after they rearranged their standard
         * descriptors, which is exactly when an answer of "somebody else's
         * console" is indistinguishable from a broken terminal. Opening it opens
         * the slave again (a second descriptor on the same pair, as on Linux). */
        struct userland_pty* ctty = uctx()->ctty;
        if (ctty) {
            return userland_pty_open_slave(ctty->index);
        }
        return userland_dev_fd(DEV_CONSOLE);
    }
    if (!strcmp(abs, "/dev/console") || !strncmp(abs, "/dev/tty", 8)) {
        return userland_dev_fd(DEV_CONSOLE);
    }
    if (!strcmp(abs, "/dev/null")) {
        return userland_dev_fd(DEV_NULL);
    }
    if (!strcmp(abs, "/dev/zero")) {
        return userland_dev_fd(DEV_ZERO);
    }
    if (!strcmp(abs, "/dev/full")) {
        return userland_dev_fd(DEV_FULL);
    }
    errno = ENOENT;
    return -1;
}

/* read(2) on either end: the byte count, 0 for EOF, or a negative errno. */
static int64_t userland_pty_read(struct userland_pty* pty, bool master, void* buf, size_t count, bool block)
{
    rvvm_userland_t* ctx = uctx();
    if (!buf) {
        return -UAPI_EFAULT;
    }
    if (!count) {
        return 0;
    }

    for (;;) {
        if (atomic_load_uint32(&ctx->sig_pending) || userland_thread_finished()) {
            /* A signal arrived while the guest was parked here - or the thread
             * was ended (a SIGINT with the default disposition): -EINTR gets the
             * vCPU to the delivery boundary / unwinds it, instead of the dead
             * process staying parked and stealing the next reader's input. */
            return -UAPI_EINTR;
        }

        spin_lock(&pty->lock);
        userland_pty_ring* ring = master ? &pty->to_master : &pty->to_slave;
        if (ring->len) {
            size_t n = pty_ring_get(ring, buf, count);
            spin_unlock(&pty->lock);
            if (master) {
                RVVM_TRC(RVVM_TRC_PTY, "pty master read: %zu byte(s)", n);
            }
            /* Room appeared: a writer parked because the ring was full has to
             * hear about it (a session's output outrunning its client is the
             * ordinary case, not an exotic one). */
            rvvm_event_wake(&pty->event);
            return (int64_t)n;
        }
        if (master) {
            if (!pty->refs[1]) {
                spin_unlock(&pty->lock);
                /* EIO is what a real master reports once its slave is gone, and
                 * it is how a server learns the session ended. */
                return -UAPI_EIO;
            }
        } else {
            if (pty->slave_eof) {
                pty->slave_eof = false;
                spin_unlock(&pty->lock);
                return 0;
            }
            if (!pty->refs[0]) {
                spin_unlock(&pty->lock);
                return 0;   // the terminal hung up: EOF for the session
            }
        }
        spin_unlock(&pty->lock);

        if (!block) {
            return 0;
        }
            RVVM_TRC(RVVM_TRC_PTY_VERBOSE, "pty %s read: nothing yet, parking", master ? "master" : "slave");
        /* Wake on new bytes or a hangup; the timeout is only so a signal
         * arriving while we wait is noticed. */
        rvvm_event_wait(&pty->event, 5000000ULL);
    }
}

static int64_t userland_pty_write(struct userland_pty* pty, bool master, const void* buf, size_t count,
                                  rvvm_userland_t* ctx, bool block)
{
    /* An empty write is the no-op POSIX says it is, whatever the base pointer
     * holds: a zero-length iovec may carry a NULL base (musl's stdio builds
     * them), and rejecting it would fail an otherwise valid writev. */
    if (!count) {
        return 0;
    }
    if (!buf) {
        return -UAPI_EFAULT;
    }

    /* Both rings can be full, so a write can come up short - and a short write
     * is not a detail a session server may ignore: the bytes that did not fit
     * are the user's keystrokes on the way in, or the session's output on the
     * way out. A blocking write parks until there is room, a non-blocking one
     * reports EAGAIN, and a pty whose far end is gone reports EIO - all three
     * the way a real terminal answers. */
    for (;;) {
            RVVM_TRC(RVVM_TRC_PTY, "pty %s write: %zu byte(s) from %02x", master ? "master" : "slave", count,
                      (unsigned)((const uint8_t*)buf)[0]);
        size_t done = master ? userland_pty_master_put(pty, buf, count, ctx)
                             : userland_pty_slave_put(pty, buf, count);
        if (done) {
            if (done != count) {
                RVVM_TRC(RVVM_TRC_PTY, "pty %s write: %zu of %zu (ring full)", master ? "master" : "slave", done,
                          count);
            }
            return (int64_t)done;
        }
            RVVM_TRC(RVVM_TRC_PTY, "pty %s write: no room for %zu (%s)", master ? "master" : "slave", count,
                      block ? "parking" : "EAGAIN");
        if (!block) {
            return -UAPI_EAGAIN;
        }
        bool hangup;
        spin_lock(&pty->lock);
        hangup = pty->refs[master ? 1 : 0] == 0;
        spin_unlock(&pty->lock);
        if (hangup) {
            return -UAPI_EIO;
        }
        if (atomic_load_uint32(&ctx->sig_pending) || userland_thread_finished()) {
            return -UAPI_EINTR;
        }
        rvvm_event_wait(&pty->event, 5000000ULL);
    }
}

/* ==================================================================
 * Host-driven sessions: one pty per client, in one machine
 * ==================================================================
 *
 * A host that serves several clients out of one machine needs a terminal per
 * client, not one shared console. The pieces for that are all here already -
 * a process claims a terminal with setsid() + TIOCSCTTY, and the line
 * discipline, foreground group, ^C and window size all hang off that terminal.
 * What was missing is a way for a *host thread* to hand a process a terminal of
 * its own, because the console is a single keyboard: rvvm_user_tty_input()
 * feeds one foreground process and there is no second.
 *
 * So these make a real pty and give its slave end to a guest process, which is
 * the whole of what a terminal login does. Two shapes, because the host decides:
 *
 *   - A session process (one per client) is forked from the core and handed the
 *     slave as its 0/1/2. The host keeps the master and moves bytes. This is
 *     what several clients at once means, and it is also why they can see each
 *     other: one machine, one process table, one /proc.
 *
 * The terminal itself is the *host's* pty, not a simulated one. That is not a
 * detail: on a host with a /dev (Linux, Android) a guest opening /dev/ptmx
 * already reaches the real kernel, and the simulated pair below exists only
 * because Windows has no /dev at all (see the pty section above). A host
 * building a pty for its own use wants the real thing, or the two would not
 * agree about line discipline, ^C and window size - and a session whose
 * terminal the host cannot faithfully reproduce is a session whose ^C goes
 * somewhere else.
 */

/* A host-side pty pair, and the guest process holding its slave.
 *
 * One type for both hosts, and the difference between them is what `master` and
 * `slave` *are*: on a host with a kernel pty they are real descriptors, and on
 * Windows they are numbers in the machine's own table. What a session is does
 * not change with that - it is a terminal a host can drive and a guest can
 * claim - and one API for it is what keeps a host from having to know which kind
 * it got. Defined above, next to the device table that hands one out. */

/* Why the last rvvm_session_pty_new() failed, as an errno. Read by the host
 * straight after a NULL: the core cannot log, and a host that cannot open
 * /dev/ptmx and one that is merely not allowed to are the same symptom from out
 * here while being fixed in entirely different places. */
static int g_session_pty_errno = 0;

/* The pairs this host has made for its sessions, by the N of /dev/pts/N.
 *
 * This is what makes a session's terminal reachable *by name* from inside the
 * guest. The guest's open() is answered from the core's own device table, where
 * /dev/pts/N would otherwise be the simulated pair - a different object entirely,
 * and on a host with a kernel pty a pair nothing else holds. So the number a
 * guest is told to open is recorded here, and that open is answered with the
 * slave end we already hold.
 *
 * The alternative - handing the guest a descriptor - needs the fd injected into
 * a process that does not exist yet at the time the core is booted, and it would
 * mean the guest had to be told a number rather than a name. Naming it is both
 * simpler and closer to what a terminal actually is.
 *
 * Small and fixed because it is only ever as large as the number of sessions a
 * host is willing to hold at once, which is the host's choice and not the
 * guest's. Not a pool: an entry belongs to a live session and goes when it does. */
#define VPS_MAX_HOST_PTY 16
static struct {
    spinlock_t            lock;
    uint32_t              index[VPS_MAX_HOST_PTY];   /* the N of /dev/pts/N */
    struct rvvm_host_pty* pty[VPS_MAX_HOST_PTY];
    int                   count;
} g_host_pty = { SPINLOCK_INIT, { 0 }, { NULL }, 0 };

static void vps_register(struct rvvm_host_pty* p, uint32_t index)
{
    spin_lock(&g_host_pty.lock);
    /* First come, first served, and a slot that is already this pair's is
     * simply refreshed - a re-registration must not make two entries for one
     * terminal, or closing it would leave the second behind as a live number
     * that nothing holds. */
    for (int i = 0; i < VPS_MAX_HOST_PTY; i++) {
        if (g_host_pty.pty[i] == NULL || g_host_pty.pty[i] == p) {
            g_host_pty.index[i] = index;
            g_host_pty.pty[i]   = p;
            break;
        }
    }
    spin_unlock(&g_host_pty.lock);
}

static void vps_unregister(struct rvvm_host_pty* p)
{
    spin_lock(&g_host_pty.lock);
    for (int i = 0; i < VPS_MAX_HOST_PTY; i++) {
        if (g_host_pty.pty[i] == p) {
            g_host_pty.index[i] = 0;
            g_host_pty.pty[i]   = NULL;
            break;
        }
    }
    spin_unlock(&g_host_pty.lock);
}

/* The pair a guest is asking for by number, or NULL. NULL is the answer on
 * Windows for every number, because there the guest's own /dev/pts/N is already
 * the same simulated table this host's sessions come from - so the two agree
 * without any lookup here. */
static struct rvvm_host_pty* vps_lookup(uint32_t index)
{
    struct rvvm_host_pty* found = NULL;
    spin_lock(&g_host_pty.lock);
    for (int i = 0; i < VPS_MAX_HOST_PTY; i++) {
        if (g_host_pty.pty[i] && g_host_pty.index[i] == index) {
            found = g_host_pty.pty[i];
            break;
        }
    }
    spin_unlock(&g_host_pty.lock);
    return found;
}

/* The pair is made the same way on both hosts; only what a pair *is* differs, so
 * the flags it is made with are spelled per host rather than at the call site.
 *
 * O_NOCTTY because the host is not the session: if the host claimed the terminal
 * the guest opening the slave would be a second controller of it. It has no
 * Windows equivalent, and needs none - the table does not let a process claim a
 * terminal just by opening a number. */
#if defined(_WIN32)
#define VPS_OPEN_FLAGS 0
#else
#define VPS_OPEN_FLAGS (O_RDWR | O_NOCTTY)
#endif
#define VPS_SLAVE_FLAGS VPS_OPEN_FLAGS
#if defined(_WIN32)
/* A new pair with the master open, as a descriptor number in the machine's
 * table. userland_pty_open_master() already allocates and does the grantpt and
 * unlockpt that posix_openpt() would, so there is nothing to add on top of it.
 *
 * This is the whole point of the shim rather than a parallel implementation: on
 * Windows a session's terminal and a guest program's terminal are then the same
 * kind of object, reached the same way, instead of two pty systems that disagree
 * about line discipline, ^C and window size. */
/* The pair's index, which is the N of /dev/pts/N. Recovered from the number
 * rather than kept alongside it, because the number is the only thing
 * userland_pty_open_master() hands back. Declared first: unlockpt() below needs
 * it, and it is the one piece every other helper is built on. */
static uint32_t vps_index(int master)
{
    if (master < RVVM_PTY_FD_BASE) {
        return 0;
    }
    return (uint32_t)(((size_t)master - RVVM_PTY_FD_BASE) / 2);
}
static int vps_openpt(int flags)
{
    (void)flags;   /* O_NOCTTY has no meaning here: no process claims it */
    return userland_pty_open_master();
}
static int vps_grantpt(int master)
{
    (void)master;
    return 0;     /* the pair is granted when it is allocated */
}
static int vps_unlockpt(int master)
{
    /* unlockpt(), in the table the guest's own TIOCSPTLCK writes: a slave may
     * not be opened before it (see userland_pty_open_slave), and
     * userland_pty_open_master() deliberately leaves the pair locked. A real
     * pty's unlockpt() *is* that ioctl; this is the shim's, and leaving it a
     * no-op is what made every host-side session fail to open its slave. */
    uint32_t index = vps_index(master);
    struct userland_pty* pty;

    spin_lock(&userland_pty_lock);
    pty = (index < USERLAND_PTY_MAX) ? userland_ptys[index] : NULL;
    spin_unlock(&userland_pty_lock);
    if (!pty) {
        errno = ENOENT;
        return -1;
    }
    spin_lock(&pty->lock);
    pty->locked = false;
    spin_unlock(&pty->lock);
    return 0;
}
static int vps_slave(int master)
{
    return userland_pty_open_slave(vps_index(master));
}static int vps_name(int master, char* buf, size_t cap)
{
    int n = snprintf(buf, cap, "/dev/pts/%u", vps_index(master));
    return (n > 0 && (size_t)n < cap) ? 0 : -1;
}
/* The table's numbers are not host descriptors, so closing one is not close(2):
 * it is releasing the reference that number stands for, which is the pair's own
 * accounting rather than the CRT's. */
static void vps_close_master(int master)
{
    if (master < RVVM_PTY_FD_BASE) {
        return;
    }
    uint32_t index = vps_index(master);
    spin_lock(&userland_pty_lock);
    struct userland_pty* pty = (index < USERLAND_PTY_MAX) ? userland_ptys[index] : NULL;
    spin_unlock(&userland_pty_lock);
    if (pty) {
        userland_pty_release(pty, true);
    }
}
static void vps_close_slave(int slave)
{
    if (slave < RVVM_PTY_FD_BASE) {
        return;
    }
    uint32_t index = (uint32_t)(((size_t)slave - RVVM_PTY_FD_BASE - 1) / 2);
    spin_lock(&userland_pty_lock);
    struct userland_pty* pty = (index < USERLAND_PTY_MAX) ? userland_ptys[index] : NULL;
    spin_unlock(&userland_pty_lock);
    if (pty) {
        userland_pty_release(pty, false);
    }
}
#else   /* a host with a kernel pty */
static int vps_openpt(int flags)          { return posix_openpt(flags); }
static int vps_grantpt(int master)        { return grantpt(master); }
static int vps_unlockpt(int master)       { return unlockpt(master); }
static int vps_slave(int master)
{
    const char* name = ptsname(master);
    return name ? open(name, VPS_SLAVE_FLAGS) : -1;
}
static int vps_name(int master, char* buf, size_t cap)
{
    const char* name = ptsname(master);
    if (!name) {
        buf[0] = '\0';
        return -1;
    }
    snprintf(buf, cap, "%s", name);
    return 0;
}
static void vps_close_master(int master)  { if (master >= 0) { close(master); } }
static void vps_close_slave(int slave)    { if (slave >= 0) { close(slave); } }
#endif

/* A pty pair for a host thread to drive, or NULL when the host cannot make one
 * (no /dev/ptmx, or the process is not allowed to open one).
 *
 * On failure rvvm_session_pty_errno() says why as an errno. The core is a plain
 * C library with nowhere to log, and "no terminal" is a symptom: a host without
 * /dev/ptmx and a host whose app context may not open one look identical from
 * the outside, and they are fixed in completely different places.
 *
 * The body is the same on both hosts; only what a pair is differs. */
PUBLIC struct rvvm_host_pty* rvvm_session_pty_new(rvvm_machine_t* machine)
{
    /* Not safe_new_obj: it is a macro that pastes the type into `type*`, which a
     * struct tag does not survive. calloc, checked - a NULL here is a real
     * out-of-memory and must not turn into a session that silently has no
     * terminal. */
    struct rvvm_host_pty* p = (struct rvvm_host_pty*)calloc(1, sizeof(*p));
    if (!p) {
        g_session_pty_errno = ENOMEM;
        return NULL;
    }
    p->master = -1;
    p->slave  = -1;
    p->rows   = 24;
    p->cols   = 80;

    /* O_NOCTTY because the host is not the session: if the host claimed the
     * terminal, the guest that opens the slave would be a second controller of
     * it. It has no meaning on the Windows shim, which cannot claim one. */
    p->master = vps_openpt(VPS_OPEN_FLAGS);
    if (p->master < 0) {
        g_session_pty_errno = errno ? errno : ENODEV;
        rvvm_info("session: openpt failed: %s", strerror(g_session_pty_errno));
        free(p);
        return NULL;
    }
    if (vps_grantpt(p->master) || vps_unlockpt(p->master)) {
        g_session_pty_errno = errno ? errno : EIO;
        rvvm_info("session: grantpt/unlockpt failed: %s", strerror(g_session_pty_errno));
        vps_close_master(p->master);
        free(p);
        return NULL;
    }
    p->slave = vps_slave(p->master);
    if (p->slave < 0) {
        g_session_pty_errno = errno ? errno : EIO;
        rvvm_info("session: open(slave) failed: %s", strerror(g_session_pty_errno));
        vps_close_master(p->master);
        free(p);
        return NULL;
    }
#if defined(_WIN32)
    /* The simulated table is the machine's, so the pair is meaningless without
     * it and both go together - which is why the machine is taken here rather
     * than at every call. */
    p->ctx   = rvvm_userland_ctx(machine);
    p->index = vps_index(p->master);
    spin_lock(&userland_pty_lock);
    p->pty   = (p->index < USERLAND_PTY_MAX) ? userland_ptys[p->index] : NULL;
    spin_unlock(&userland_pty_lock);
    if (!p->pty) {
        g_session_pty_errno = ENOENT;
        vps_close_slave(p->slave);
        vps_close_master(p->master);
        free(p);
        return NULL;
    }
    /* The host has no use for the slave here: the guest opens it by name, and
     * rvvm_session_pty_attach - which is what injects the number into a guest
     * fd table - is not built on this host. Holding it would keep the pair's
     * slave reference above zero for the life of the session, and that count
     * is exactly how a session learns its shell is gone (userland_pty_read's
     * master path answers EIO when refs[1] reaches zero), so every session
     * would wait forever for output that can no longer come. */
    vps_close_slave(p->slave);
    p->slave = -1;
#else
    (void)machine;
#endif
    g_session_pty_errno = 0;
    /* The size before anyone can ask: a session's first prompt is laid out
     * against this, and TIOCSWINSZ afterwards would only produce a redraw. */
    rvvm_session_pty_resize(p, p->rows, p->cols);
    /* Recorded by its number, so a guest that opens /dev/pts/N gets *this* pair
     * rather than the core's own. See g_host_pty. */
    char name[64] = { 0 };
    if (vps_name(p->master, name, sizeof(name)) == 0) {
        const char* slash = strrchr(name, '/');
        if (slash && slash[1]) {
            vps_register(p, (uint32_t)strtoul(slash + 1, NULL, 10));
        }
    }
    return p;
}

/* Why the last rvvm_session_pty_new() failed, as an errno; 0 if it did not. */
PUBLIC int rvvm_session_pty_errno(void)
{
    return g_session_pty_errno;
}

/* The host's end, for write(2)/read(2). -1 when there is no pair. */
PUBLIC int rvvm_session_pty_master(struct rvvm_host_pty* p)
{
    return p ? p->master : -1;
}

/* The guest descriptor for the slave, for a caller that would rather hand the
 * number over itself (execve's fds) than have it injected. Negative on error. */
PUBLIC int rvvm_session_pty_slave(struct rvvm_host_pty* p)
{
    return p ? p->slave : -1;
}

/* The N of /dev/pts/N, for a guest that opens the slave by name. 0 when unknown.
 * Kept because a guest told its terminal's path can open it itself, which is
 * what lets a process that has not been forked yet be given one. */
PUBLIC int rvvm_session_pty_name(struct rvvm_host_pty* p, char* buf, size_t cap)
{
    if (!p || !buf || !cap) {
        return -1;
    }
    return vps_name(p->master, buf, cap);
}

/* A resize, as TIOCSWINSZ on the master.
 *
 * On a host with a kernel pty the kernel delivers SIGWINCH to the slave's
 * foreground group itself, which is why this does not have to find the guest
 * process to signal it, and why a full-screen program re-lays out when a client
 * drags its window. On Windows the size is the table's own, which the slave
 * answers from on its next TIOCGWINSZ. */
PUBLIC int rvvm_session_pty_resize(struct rvvm_host_pty* p, int rows, int cols)
{
    if (!p || p->master < 0 || rows <= 0 || cols <= 0) {
        return -1;
    }
    p->rows = rows;
    p->cols = cols;
#if defined(_WIN32)
    if (!p->pty) {
        return -1;
    }
    spin_lock(&p->pty->lock);
    p->pty->rows = (uint32_t)rows;
    p->pty->cols = (uint32_t)cols;
    spin_unlock(&p->pty->lock);
    return 0;
#else
    struct winsize ws;
    memset(&ws, 0, sizeof(ws));
    ws.ws_row = (unsigned short)rows;
    ws.ws_col = (unsigned short)cols;
    return ioctl(p->master, TIOCSWINSZ, &ws) == 0 ? 0 : -1;
#endif
}

PUBLIC int rvvm_session_pty_winsize(struct rvvm_host_pty* p, int* rows, int* cols)
{
    if (!p) {
        return -1;
    }
    if (rows) {
        *rows = p->rows;
    }
    if (cols) {
        *cols = p->cols;
    }
    return 0;
}

/* The pty the guest is told to use for its control channel, by name. A host
 * that keeps one terminal for the lifetime of a machine does not have to hand
 * over the descriptor: a guest that opens the path gets the same terminal, and
 * the host keeps the master. */
PUBLIC int rvvm_session_pty_unlock(struct rvvm_host_pty* p)
{
    /* Nothing to unlock for a real pty - grantpt/unlockpt happened at
     * construction. Kept because the Windows-shaped API had one, and a caller
     * written against that should not have to know which host it is on. */
    return p ? 0 : -1;
}

PUBLIC void rvvm_session_pty_free(struct rvvm_host_pty* p)
{
    if (!p) {
        return;
    }
    /* Out of the registry first, so a guest that opens the old number in the
     * window between here and the close is refused rather than handed a pair
     * whose master is on its way out. */
    vps_unregister(p);
    /* Closing the master is the hangup: a guest still reading the slave sees
     * EIO, which is how a session's shell learns its client is gone. That is the
     * same thing closing a terminal window does, and it is why the slave is not
     * closed first - the guest owns that end now, and closing it here would pull
     * the terminal out from under a running shell. */
    vps_close_master(p->master);
    vps_close_slave(p->slave);
    free(p);
}

/* Host -> guest: the bytes a terminal would deliver to the slave's foreground
 * group.
 *
 * They cross the pty's own line discipline, so ICANON, ECHO, ICRNL and the ^C /
 * ^Z in ISIG belong to this session and no other - which is the entire point of a
 * session being a terminal rather than a pipe. Returns the byte count, or
 * negative; a partial write is reported as such rather than hidden, because the
 * bytes that did not fit are somebody's keystrokes. */
PUBLIC int64_t rvvm_session_pty_input(struct rvvm_host_pty* p, const void* buf, size_t len)
{
    if (!p || p->master < 0 || !buf || !len) {
        return 0;
    }
#if defined(_WIN32)
    /* The table's numbers are not host descriptors, so read(2)/write(2) cannot
     * carry these bytes - they would reach the CRT with a number that means
     * nothing there. The pair's own path is the simulated one, exactly as a guest
     * program's read and write on that terminal take. */
    if (!p->pty || !p->ctx) {
        return -EIO;
    }
    return userland_pty_write(p->pty, true, buf, len, p->ctx, true);
#else
    const uint8_t* src = (const uint8_t*)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(p->master, src + done, len - done);
        if (n > 0) {
            done += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        /* EAGAIN is the master being non-blocking and its input queue full,
         * which is a client typing faster than a shell can read. Waiting is the
         * honest answer: dropping the bytes would lose keystrokes, and a session
         * is exactly where they are least acceptable to lose. */
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct timespec ts = { 0, 1000000 };    /* 1ms */
            nanosleep(&ts, NULL);
            continue;
        }
        return done ? (int64_t)done : -errno;
    }
    return (int64_t)done;
#endif
}

/* Guest -> host: what this session's shell has written. Non-blocking - 0 means
 * nothing yet, -EIO is the hangup that says the shell is gone. */
PUBLIC int64_t rvvm_session_pty_output(struct rvvm_host_pty* p, void* buf, size_t len)
{
    if (!p || p->master < 0 || !buf || !len) {
        return 0;
    }
#if defined(_WIN32)
    if (!p->pty || !p->ctx) {
        return -EIO;
    }
    /* The read side resolves the calling process through the thread-local guest
     * context, which a host thread has none of, so it is entered with the
     * machine's own installed for the duration and taken back out after. */
    rvvm_userland_t* saved = tls_userland;
    tls_userland = p->ctx;
    int64_t n = userland_pty_read(p->pty, true, buf, len, false);
    tls_userland = saved;
    return n;
#else
    for (;;) {
        ssize_t n = read(p->master, buf, len);
        if (n >= 0) {
            return (int64_t)n;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0;
        }
        return -errno;
    }
#endif
}

/* Make @p's slave end a guest process's 0/1/2, and its controlling terminal.
 *
 * This is the whole of what a session is, and it is the ordinary login sequence
 * rather than anything new: a session leader claiming the terminal is what makes
 * open("/dev/tty") inside it answer *this* pty instead of the run's console, and
 * putting it in the foreground group is what makes a ^C written to the master
 * reach the job rather than the process that relayed the byte.
 *
 * The process is not forked here. It is @pid, a guest process in @machine, and
 * the caller has already made it a session leader (a process that has not called
 * setsid() is not allowed to claim a terminal, which is Linux's rule and the one
 * a shell's own job-control probe depends on).
 *
 * Returns 0, or a negative errno. */
PUBLIC int rvvm_session_pty_attach(rvvm_machine_t* machine, int pid,
                                   struct rvvm_host_pty* p)
{
#if defined(__linux__)
    if (!machine || !p || p->slave < 0) {
        return -UAPI_EINVAL;
    }
    /* The process table is the machine's *family* root, not any one context: a
     * session is a process the core forked, and a fork's children are registered
     * in the root's table, so asking any other context would not find it. */
    rvvm_userland_t* root = userland_family_root(rvvm_userland_ctx(machine));
    if (!root) {
        return -UAPI_ESRCH;
    }
    rvvm_process_t* proc = userland_proc_find(root, (uint32_t)pid);
    if (!proc) {
        return -UAPI_ESRCH;
    }
    rvvm_userland_t* ctx = userland_proc_ctx(root, proc);
    userland_proc_unref(proc);
    if (!ctx) {
        return -UAPI_ESRCH;
    }
    /* Three slots, and the numbers are fixed rather than "the next free ones":
     * a session's standard descriptors are 0/1/2 by definition, and a guest that
     * opened something else must not find its terminal moved out from under it.
     * The backend is HOST because the number names a real descriptor on this
     * host - the pty slave - and the guest's read/write go straight to it. */
    for (int fd = 0; fd <= 2; fd++) {
        userland_fds_write(ctx, fd, true, p->slave, false,
                           FD_BACKEND_HOST, 0, "session");
    }
    p->pid = pid;
    return 0;
#else
    (void)machine; (void)pid; (void)p;
    return -UAPI_ENOSYS;
#endif
}

/* Whether a session's guest end is still there. A hangup closes the master and
 * the slave reads EIO, which is how a host stops pumping a session whose client
 * is the only thing that was holding it. */
PUBLIC int rvvm_session_pty_alive(struct rvvm_host_pty* p)
{
    if (!p || p->master < 0) {
        return 0;
    }
#if defined(_WIN32)
    /* No POLLHUP to ask for: the table has no kernel behind it, so "the guest
     * end is gone" is the pair's own reference count having dropped to the host's
     * alone. */
    if (!p->pty) {
        return 0;
    }
    spin_lock(&p->pty->lock);
    bool slave_gone = (p->pty->refs[1] == 0);
    spin_unlock(&p->pty->lock);
    return slave_gone ? 0 : 1;
#else
    /* POLLHUP without POLLIN: the far end is gone. Readable *and* hung up is the
     * normal end of a session's output, which is why the readable case is not
     * what this asks. */
    struct pollfd pfd;
    memset(&pfd, 0, sizeof(pfd));
    pfd.fd     = p->master;
    pfd.events = 0;
    int r = poll(&pfd, 1, 0);
    return (r > 0 && (pfd.revents & POLLHUP)) ? 0 : 1;
#endif
}


/* The same read/write dispatch the read(2)/write(2) cases perform, factored out
 * for callers that move bytes between two ordinary guest descriptors (sendfile).
 * Reading or writing `userland_fd_host(fd)` directly would send a pty's bytes to
 * the host's CRT layer, where the pty's synthetic number means nothing. */
static int64_t userland_read_fd(struct rvvm_userland* ctx, int fd, void* buf,
                                size_t count, bool block){
    int host_fd = userland_fd_host(ctx, fd);
    struct userland_pty* pty = NULL;
    bool master = false;
    int  dev = -1;

    if (userland_proc_is_fd(host_fd)) {
        return userland_proc_read(host_fd, buf, count);
    }
    if (userland_eventfd_is_fd(host_fd)) {
        return userland_eventfd_read(host_fd, buf, count, block);
    }
    if (userland_pty_by_fd(host_fd, &pty, &master)) {
        return userland_pty_read(pty, master, buf, count, block);
    }
    if (userland_dev_by_fd(host_fd, &dev)) {
        return userland_dev_read(dev, buf, count, block);
    }
    if (userland_fd_is_console(ctx, fd)) {
        if (!block && !user_tty_readable(ctx)) {
            return -UAPI_EAGAIN;
        }
        return user_tty_read(ctx, buf, count, block);
    }
    ssize_t rd = read(host_fd, buf, count);
    return rd < 0 ? errno_ret(-1) : (int64_t)rd;
}

static int64_t userland_write_fd(struct rvvm_userland* ctx, int fd, const void* buf,
                                 size_t count, bool block)
{
    int host_fd = userland_fd_host(ctx, fd);
    struct userland_pty* pty = NULL;
    bool master = false;
    int  dev = -1;

    if (userland_proc_is_fd(host_fd)) {
        return -UAPI_EACCESS;   /* /proc is read-only */
    }
    if (userland_eventfd_is_fd(host_fd)) {
        return userland_eventfd_write(host_fd, buf, count);
    }
    if (userland_pty_by_fd(host_fd, &pty, &master)) {
        return userland_pty_write(pty, master, buf, count, ctx, block);
    }
    if (userland_dev_by_fd(host_fd, &dev)) {
        return userland_dev_write(dev, buf, count);
    }
    if (userland_fd_is_console(ctx, fd)) {
        user_tty_write(ctx, fd, buf, count);
    }
    if (ctx->console_sink) {
        /* The sink recognizes the host's 1/2 and writes every other fd through
         * to the host itself, so it is handed the host number (see write(2)). */
        return errno_ret(ctx->console_sink(host_fd, buf, count));
    }
    ssize_t wr = write(host_fd, buf, count);
    return wr < 0 ? errno_ret(-1) : (int64_t)wr;
}

/* The ioctls a pty exists for. Everything else is ENOTTY, which is what a
 * non-terminal descriptor answers - and what tells isatty() that this is one. */
static int64_t userland_pty_ioctl(struct userland_pty* pty, bool master, uint64_t cmd, void* arg,
                                  rvvm_user_thread_t* self)
{
    /* The caller: its address space (where a controlling terminal would be
     * recorded) and its process id (which TIOCGPGRP answers with when nobody
     * claimed a foreground group). */
    rvvm_userland_t* ctx        = uctx();
    int32_t          caller_pid = self && self->proc ? (int32_t)self->proc->pid : 0;

    switch (cmd) {
        case UAPI_TIOCGPTN: {   // the N of /dev/pts/N, for ptsname()
            if (!master || !arg) {
                return -UAPI_EINVAL;
            }
            int n = (int)pty->index;
            memcpy(arg, &n, sizeof(n));
            return 0;
        }
        case UAPI_TIOCSPTLCK: { // grantpt()/unlockpt(): the slave may be opened
            if (!master) {
                return -UAPI_ENOTTY;
            }
            int lock = 0;
            if (arg) {
                memcpy(&lock, arg, sizeof(lock));
            }
            spin_lock(&pty->lock);
            pty->locked = lock != 0;
            spin_unlock(&pty->lock);
            return 0;
        }
        case UAPI_TCGETS: {
            if (!arg) {
                return -UAPI_EINVAL;
            }
            uapi_termios_t t;
            memset(&t, 0, sizeof(t));
            spin_lock(&pty->lock);
            t.c_iflag = pty->iflag;
            t.c_oflag = pty->oflag;
            t.c_lflag = pty->lflag;
            memcpy(t.c_cc, pty->cc, TTY_CC_NCCS);
            spin_unlock(&pty->lock);
            t.c_cflag = 0x30 | 0x80 | 0xF;  // CS8 | CREAD | B38400, as the console reports
            t.c_ispeed = t.c_ospeed = 0xF;  // B38400
            memcpy(arg, &t, sizeof(t));
            return 0;
        }
        case UAPI_TCSETS:
        case UAPI_TCSETSW:
        case UAPI_TCSETSF:
            /* The guest's modes are honoured for the flags that shape both
             * directions (ICANON / ECHO / ECHOE / ISIG on input, ONLCR on
             * output) and for the c_cc characters the line discipline acts on.
             * The rest is fixed, matching TCGETS above. */
            if (arg) {
                const uapi_termios_t* t = arg;
                spin_lock(&pty->lock);
                pty->lflag = t->c_lflag;
                pty->iflag = t->c_iflag;
                pty->oflag = t->c_oflag;
                memcpy(pty->cc, t->c_cc, TTY_CC_NCCS);
                spin_unlock(&pty->lock);
            }
            return 0;
        case UAPI_TIOCGWINSZ: {
            if (!arg) {
                return -UAPI_EINVAL;
            }
            uapi_winsize_t ws = {0};
            spin_lock(&pty->lock);
            ws.ws_row = (uint16_t)pty->rows;
            ws.ws_col = (uint16_t)pty->cols;
            spin_unlock(&pty->lock);
            memcpy(arg, &ws, sizeof(ws));
            return 0;
        }
        case UAPI_TIOCSWINSZ: {
            /* Here the grid is the *session's*, not the host's: there is no
             * viewport behind a pty, so what the server sets is what the guest
             * inside it gets. A resize is also what SIGWINCH is for: a
             * full-screen program only re-lays itself out when it receives it,
             * and a session server that resizes the terminal without telling
             * its jobs (vim, top, less) leaves them drawn for the old size. */
            bool resized = false;
            if (arg) {
                const uapi_winsize_t* ws = arg;
                spin_lock(&pty->lock);
                if (ws->ws_row && ws->ws_row != pty->rows) {
                    pty->rows = ws->ws_row;
                    resized   = true;
                }
                if (ws->ws_col && ws->ws_col != pty->cols) {
                    pty->cols = ws->ws_col;
                    resized   = true;
                }
                spin_unlock(&pty->lock);
            }
            if (resized) {
                /* The foreground group of this terminal, the same set ^C and
                 * ^Z reach (SIGWINCH's default disposition is "ignore", so
                 * members without a handler are simply left alone). */
                userland_signal_group(ctx, pty->fg_pgid, UAPI_SIGWINCH);
            }
            return 0;
        }
        case UAPI_TIOCGPGRP: {
            /* The group tcsetpgrp(3) last named, or the caller when nobody has:
             * a shell compares this answer with getpgrp() and moves into the
             * foreground when the two agree, and with two different answers it
             * would signal itself round and round instead. */
            uint32_t fg = pty->fg_pgid ? pty->fg_pgid : (uint32_t)caller_pid;
            if (!arg) {
                return -UAPI_EINVAL;
            }
            memcpy(arg, &fg, sizeof(fg));
            return 0;
        }
        case UAPI_TIOCSPGRP: {
            /* tcsetpgrp(3): who ^C and ^Z are delivered to (see
             * userland_pty_master_put). A group whose last member is gone is
             * still accepted, as Linux does - the check is the session. */
            uint32_t pgid = 0;
            if (!arg) {
                return -UAPI_EINVAL;
            }
            memcpy(&pgid, arg, sizeof(pgid));
            spin_lock(&pty->lock);
            pty->fg_pgid = pgid;
            spin_unlock(&pty->lock);
            return 0;
        }
        case UAPI_TIOCSCTTY: {
            /* TIOCSCTTY: name this pty (its slave end) as *my* controlling
             * terminal. This is the one place a terminal gets an owner, and it
             * is what makes open("/dev/tty") in the session's jobs answer this
             * pty instead of the run's console - the difference between a
             * session and a program that merely has a terminal's descriptors.
             *
             * The conditions are Linux's, because they are what a getty/login
             * pair probes for: the caller must be a session leader that has no
             * controlling terminal yet (EPERM otherwise), and only the slave end
             * can be one - the master is a terminal, not a terminal's *user*. */
            if (master) {
                return -UAPI_EPERM;
            }
            if (!self || !self->proc || self->proc->pid != self->proc->sid) {
                return -UAPI_EPERM;   // Not a session leader
            }
            if (ctx->ctty && ctx->ctty != pty) {
                return -UAPI_EPERM;   // It already has one
            }
            userland_set_ctty(ctx, pty);
            return 0;
        }
        case UAPI_TIOCNOTTY:
            /* Let the terminal go (a daemon that never meant to keep one, a
             * shell on its way out). Linux also drops the *foreground* group
             * with it, which matters here because the next reader of an
             * unowned pty would otherwise still be answering to a gone job. */
            userland_clear_ctty(ctx);
            spin_lock(&pty->lock);
            pty->fg_pgid = 0;
            spin_unlock(&pty->lock);
            return 0;
        case UAPI_FIONREAD: {
            if (!arg) {
                return -UAPI_EINVAL;
            }
            int count = 0;
            spin_lock(&pty->lock);
            count = (int)(master ? pty->to_master.len : pty->to_slave.len);
            spin_unlock(&pty->lock);
            memcpy(arg, &count, sizeof(count));
            return 0;
        }
    }
    return -UAPI_ENOTTY;
}

/* fstat(2) and stat() on either end: a character device, which is what makes
 * S_ISCHR() - and therefore isatty()-style checks in a guest libc - true.
 *
 * (st_dev, st_ino) answer the same values a stat() of the fd's *name* does:
 * musl's ttyname() reads /proc/self/fd/N and then compares the two stats, so a
 * pair that disagrees makes a perfectly good terminal read as "not this one"
 * (ENODEV inside channel_openpty, tinysshd's pty-req rejected). The master's
 * name is /dev/ptmx, the slave's is /dev/pts/N - the same names the device
 * table's path stat answers (see userland_dev_stat_path). */
static uint32_t userland_dev_ino(const char* path);   // defined with the device table below
static void userland_pty_fill_stat(struct userland_pty* pty, bool master, struct stat* st)
{
    char name[24];
    memset(st, 0, sizeof(*st));
    st->st_mode    = S_IFCHR | (master ? 0620 : 0666);
    st->st_rdev    = (136ULL << 8) | (pty ? (pty->index & 0xFF) : 0);  // Linux's /dev/pts major
    st->st_nlink   = 1;
    st->st_blksize = 4096;
    snprintf(name, sizeof(name), master || !pty ? "/dev/ptmx" : "/dev/pts/%u",
             pty ? (unsigned)pty->index : 0u);
    st->st_dev = (dev_t)RVVM_SHADOW_DEV;
    st->st_ino = (ino_t)userland_dev_ino(name);
}

/* The same shape for /dev/null, /dev/zero and /dev/urandom: character devices
 * with no pair behind them. The console is a character device too, but reports
 * Linux's console major so a guest that reads st_rdev sees something sensible. */
static void userland_dev_fill_stat(int dev, struct stat* st)
{
    if (dev == DEV_CONSOLE) {
        memset(st, 0, sizeof(*st));
        st->st_mode    = S_IFCHR | 0620;
        st->st_rdev    = (5ULL << 8);
        st->st_nlink   = 1;
        st->st_blksize = 4096;
        return;
    }
    userland_pty_fill_stat(NULL, true, st);
}

/* The nodes a listing of /dev shows. The archive ships /dev as an empty
 * directory and none of these exist on the host, so without this "ls /dev" would
 * show nothing next to a working /dev/null. */
static const char* const userland_dev_names[] = {
    "console", "tty", "tty1", "tty2", "tty3", "tty4", "tty5", "tty6",
    "null", "zero", "random", "urandom", "ptmx",
    /* The /dev/fd family. On Linux these are symlinks into /proc/self/fd, and a
     * tool reaches for /dev/stdin or /dev/fd/N without a /proc in sight, so they
     * are listed for the same reason the rest are: a name a guest can use is a
     * name it can see. They are answered by devfs_fs_readlink and the fstatat
     * branch above, not by a storage. */
    "fd", "stdin", "stdout", "stderr",
    /* "pts" is deliberately absent: the host materializes that directory (it is
     * a mount point), so it is already in the host's own listing and naming it
     * here would list it twice. Directories are the host's, nodes are ours. */
};
static const char* const userland_devpts_names[] = { "ptmx" };

/* Whether @abs is a directory whose listing the core supplies itself. */
static bool userland_dev_dir(const char* abs, const char* const** names, uint32_t* count)
{
    if (!strcmp(abs, "/dev")) {
        *names = userland_dev_names;
        *count = (uint32_t)(sizeof(userland_dev_names) / sizeof(userland_dev_names[0]));
        return true;
    }
    if (!strcmp(abs, "/dev/pts")) {
        *names = userland_devpts_names;
        *count = (uint32_t)(sizeof(userland_devpts_names) / sizeof(userland_devpts_names[0]));
        return true;
    }
    return false;
}

/* A stable synthetic inode for a path the core answers itself. (st_dev, st_ino)
 * is what find and tar use for loop detection, so two different synthesized
 * names must not share one. */
static uint32_t userland_dev_ino(const char* path)
{
    uint32_t hash = 2166136261u;
    while (*path) {
        hash ^= (uint8_t)*path++;
        hash *= 16777619u;
    }
    return hash ? hash : 1;
}

/* The N of "/dev/ttyN", or NULL when @abs is not one (a bare /dev/tty, or a
 * serial port like /dev/ttyS0, which is not this run's console). */
static const char* userland_dev_tty_number(const char* abs)
{
    if (strncmp(abs, "/dev/tty", 8) || !abs[8]) {
        return NULL;
    }
    for (const char* p = abs + 8; *p; ++p) {
        if (*p < '0' || *p > '9') {
            return NULL;
        }
    }
    return abs + 8;
}

/* stat()/lstat() of a synthesized /dev path. The archive's /dev is an empty
 * directory and these nodes are answered by the core, so without this a guest
 * could open /dev/tty1 but not stat() it - and getty, and every shell's tty
 * check, do both. The two synthesized directories are here for the same reason:
 * a listing that can show a name it cannot stat is worse than no listing. */
static bool userland_dev_stat_path(const char* abs, struct stat* st)
{
    bool known = true;

    if (!strcmp(abs, "/dev") || !strcmp(abs, "/dev/pts")) {
        memset(st, 0, sizeof(*st));
        st->st_mode  = S_IFDIR | 0755;
        st->st_nlink = 2;
    } else if (!strcmp(abs, "/dev/null") || !strcmp(abs, "/dev/zero") ||
               !strcmp(abs, "/dev/full")) {
        userland_dev_fill_stat(DEV_NULL, st);
    } else if (!strcmp(abs, "/dev/urandom") || !strcmp(abs, "/dev/random")) {
        userland_dev_fill_stat(DEV_RANDOM, st);
    } else if (!strcmp(abs, "/dev/tty") && uctx()->ctty) {
        /* It names the caller's own pty, so it has to look like one (open() of
         * it hands out a pty slave descriptor, and a guest that stats what it
         * opened compares the two). */
        userland_pty_fill_stat(uctx()->ctty, false, st);
    } else if (!strcmp(abs, "/dev/console") || !strcmp(abs, "/dev/tty") ||
               userland_dev_tty_number(abs)) {
        userland_dev_fill_stat(DEV_CONSOLE, st);
    } else if (!strcmp(abs, "/dev/ptmx") || !strcmp(abs, "/dev/pts/ptmx") ||
               !strncmp(abs, "/dev/pts/", 9)) {
        /* A pty pair is allocated on open, so a stat can only report the shape
         * of one - which is all a guest learns from it anyway. */
        userland_pty_fill_stat(NULL, true, st);
    } else {
        known = false;
    }

    if (known) {
        rvvm_userland_t* ctx = uctx();
        st->st_dev = (dev_t)RVVM_SHADOW_DEV;
        st->st_ino = (ino_t)userland_dev_ino(abs);
        st->st_uid = (unsigned)ctx->fake_uid;
        st->st_gid = (unsigned)ctx->fake_gid;
    }
    return known;
}

/* ============================================================
 * procfs (/proc) the userland serves itself
 *
 * A userland guest runs on a directory tree the host materializes, which has no
 * kernel behind it: /proc exists as a plain directory, so `ps`, `top` and every
 * tool that walks it would see nothing. The process registry (see rvvm_process_t)
 * already knows every process of the run, so the files are generated here from
 * that registry instead of from a host file system.
 *
 * The files ride on descriptors of a reserved number range, exactly like the
 * /dev nodes: the guest's number is an ordinary fd-table slot, the payload is a
 * record in userland_proc_fds, and read()/lseek()/fstat()/close() dispatch on it.
 * A directory carries a snapshot of the pid list taken when it was opened (a
 * listing that changed under the reader mid-walk would be worse than a slightly
 * stale one); a file carries its generated text and a read cursor.
 * ============================================================ */



static const char* const userland_proc_root_names[] = {
    "self", "thread-self", "mounts", "mountinfo", "uptime", "stat", "meminfo",
    "version", "cpuinfo", "loadavg", "filesystems", "cmdline",
};
static const char* const userland_proc_root_files[] = {
    "uptime", "stat", "meminfo", "version", "cpuinfo", "loadavg", "filesystems", "cmdline",
    "mounts", "mountinfo",
};
static const char* const userland_proc_pid_names[] = {
    "stat", "status", "statm", "cmdline", "comm", "fd", "cwd", "exe", "root",
    "mounts", "mountinfo", "task",
};
static const char* const userland_proc_pid_files[] = {
    "stat", "status", "statm", "cmdline", "comm", "mounts", "mountinfo",
};
static const char* const userland_proc_pid_links[] = {
    "cwd", "exe", "root",
};

/* The pid of the process running on this host thread: what "/proc/self" means
 * to the syscall that is asking. 0 outside guest dispatch. */
static uint32_t userland_current_pid(void)
{
    rvvm_user_thread_t* self = current_user_thread;
    return (self && self->proc) ? self->proc->pid : 0;
}

/* The guest-visible tid of the thread on this host thread: what "/proc/thread-self"
 * means to the syscall that is asking, and the identity /proc/<tid> reports. 0
 * outside guest dispatch. */
static uint32_t userland_current_tid(void)
{
    rvvm_user_thread_t* self = current_user_thread;
    return self ? self->tid : 0;
}

static uint8_t userland_proc_name_type(bool is_root, const char* name)
{
    if (is_root) {
        if (!strcmp(name, "self") || !strcmp(name, "thread-self")) {
            return RVVM_DT_LNK;
        }
        return RVVM_DT_REG;
    }
    if (!strcmp(name, "fd") || !strcmp(name, "task")) {
        return RVVM_DT_DIR;
    }
    if (!strcmp(name, "cwd") || !strcmp(name, "exe") || !strcmp(name, "root")) {
        return RVVM_DT_LNK;
    }
    return RVVM_DT_REG;
}

/* Parse a guest-absolute path into what the procfs serves for it. False when it
 * is not ours (including /proc/mounts, which the bundle materializes as a real
 * file and which therefore stays with the host). */
static bool userland_proc_parse(const char* abs, uint32_t self_pid, rvvm_proc_path_t* out)
{
    memset(out, 0, sizeof(*out));
    out->kind = RVVM_PROC_NONE;

    if (!abs || !path_has_prefix(abs, "/proc")) {
        return false;
    }
    /* A path through /proc/thread-self names the calling thread's task. Linux
     * makes it a link to <tgid>/task/<tid>, so the same spelling answers it -
     * one grammar for the task tree, not a second. The bare link (no tail) is
     * left to the first-component pass below, because readlink(2) has to report
     * the link itself and not what it resolves to. */
    {
        static const char tself[] = "/proc/thread-self";
        if (!strncmp(abs, tself, sizeof(tself) - 1) && abs[sizeof(tself) - 1] == '/') {
            char     rewritten[UAPI_PATH_MAX];
            uint32_t tgid = self_pid;
            uint32_t tid  = userland_current_tid();
            int      n    = snprintf(rewritten, sizeof(rewritten), "/proc/%u/task/%u%s",
                                     (unsigned)tgid, (unsigned)tid, abs + sizeof(tself) - 1);
            if (n < 0 || (size_t)n >= sizeof(rewritten)) {
                return false;
            }
            return userland_proc_parse(rewritten, self_pid, out);
        }
    }
    const char* rest = abs + 5;   /* past "/proc" */
    if (*rest == 0) {
        out->kind = RVVM_PROC_ROOT_DIR;
        return true;
    }
    if (*rest != '/') {
        return false;
    }
    rest++;

    /* The first component, and whatever follows it. */
    const char* slash = strchr(rest, '/');
    size_t flen = slash ? (size_t)(slash - rest) : rvvm_strlen(rest);
    if (flen == 0 || flen >= RVVM_PROC_NAME_MAX) {
        return false;
    }
    char first[RVVM_PROC_NAME_MAX];
    memcpy(first, rest, flen);
    first[flen] = 0;
    const char* tail = slash ? slash + 1 : NULL;
    if (tail && *tail == 0) {
        tail = NULL;
    }

    bool self  = !strcmp(first, "self");
    bool tself = !strcmp(first, "thread-self");
    bool numeric = first[0] != 0;
    uint32_t pid = 0;
    for (const char* p = first; *p; ++p) {
        if (*p < '0' || *p > '9') {
            numeric = false;
            break;
        }
        pid = pid * 10 + (uint32_t)(*p - '0');
    }

    if (self || tself || numeric) {
        if (numeric && pid == 0) {
            return false;   /* pid 0 is not a process */
        }
        if (self || tself) {
            pid = self_pid;
        }
        if (!tail) {
            if (tself) {
                out->kind = RVVM_PROC_THREAD_SELF_LINK;
                out->pid  = pid;
                out->tid  = userland_current_tid();
                return true;
            }
            out->kind = self ? RVVM_PROC_SELF_LINK : RVVM_PROC_PID_DIR;
            out->pid  = pid;
            return true;
        }
        /* /proc/<pid>/task and everything under it. The task tree is the thread
         * view of the same process: only /stat answers differently (field 1 is
         * the tid), so the leaves below parse into the pid kinds with @tid
         * carried, and the fd tree is the process's own - threads share it. */
        if (!strcmp(tail, "task")) {
            out->kind = RVVM_PROC_PID_TASK_DIR;
            out->pid  = pid;
            return true;
        }
        if (!strncmp(tail, "task/", 5)) {
            const char* t    = tail + 5;
            const char* tsl  = strchr(t, '/');
            size_t      tlen = tsl ? (size_t)(tsl - t) : rvvm_strlen(t);
            uint32_t    tid  = 0;
            const char* sub;
            if (tlen == 0 || tlen >= RVVM_PROC_NAME_MAX) {
                return false;
            }
            for (const char* p = t; p < t + tlen; ++p) {
                if (*p < '0' || *p > '9') {
                    return false;
                }
                tid = tid * 10 + (uint32_t)(*p - '0');
            }
            if (tid == 0) {
                return false;   /* tid 0 is not a thread */
            }
            sub = tsl ? tsl + 1 : NULL;
            if (sub && *sub == 0) {
                sub = NULL;
            }
            if (!sub) {
                out->kind = RVVM_PROC_PID_TASK;
                out->pid  = pid;
                out->tid  = tid;
                return true;
            }
            /* A task directory mirrors the process one, so it carries a task
             * entry of its own - the same threads again, which is what Linux
             * shows and what keeps "a name that can be listed is a name that can
             * be stat'd" true. Deeper levels are the same question asked again,
             * so they are folded back into this parser rather than spelled out. */
            if (!strcmp(sub, "task")) {
                out->kind = RVVM_PROC_PID_TASK_DIR;
                out->pid  = pid;
                return true;
            }
            if (!strncmp(sub, "task/", 5)) {
                char rewritten[UAPI_PATH_MAX];
                int  n = snprintf(rewritten, sizeof(rewritten), "/proc/%u/%s",
                                  (unsigned)pid, sub);
                if (n < 0 || (size_t)n >= sizeof(rewritten)) {
                    return false;
                }
                return userland_proc_parse(rewritten, self_pid, out);
            }
            if (!strcmp(sub, "fd")) {
                out->kind = RVVM_PROC_PID_FD_DIR;
                out->pid  = pid;
                return true;
            }
            if (!strncmp(sub, "fd/", 3)) {
                const char* num = sub + 3;
                uint32_t    n   = 0;
                if (!*num) {
                    return false;
                }
                for (const char* p = num; *p; ++p) {
                    if (*p < '0' || *p > '9') {
                        return false;
                    }
                    n = n * 10 + (uint32_t)(*p - '0');
                }
                out->kind = RVVM_PROC_PID_FD_LINK;
                out->pid  = pid;
                out->fd   = n;
                out->tid  = tid;
                return true;
            }
            if (strchr(sub, '/') || rvvm_strlen(sub) >= RVVM_PROC_NAME_MAX) {
                return false;
            }
            for (size_t i = 0; i < STATIC_ARRAY_SIZE(userland_proc_pid_files); i++) {
                if (!strcmp(sub, userland_proc_pid_files[i])) {
                    out->kind = RVVM_PROC_PID_FILE;
                    out->pid  = pid;
                    out->tid  = tid;
                    rvvm_strlcpy(out->leaf, sub, sizeof(out->leaf));
                    return true;
                }
            }
            for (size_t i = 0; i < STATIC_ARRAY_SIZE(userland_proc_pid_links); i++) {
                if (!strcmp(sub, userland_proc_pid_links[i])) {
                    out->kind = RVVM_PROC_PID_LINK;
                    out->pid  = pid;
                    out->tid  = tid;
                    rvvm_strlcpy(out->leaf, sub, sizeof(out->leaf));
                    return true;
                }
            }
            return false;
        }
        if (!strcmp(tail, "fd")) {
            out->kind = RVVM_PROC_PID_FD_DIR;
            out->pid  = pid;
            return true;
        }
        /* /proc/<pid>/fd/<n> names one descriptor. */
        if (!strncmp(tail, "fd/", 3)) {
            const char* num = tail + 3;
            if (!*num) {
                return false;
            }
            uint32_t n = 0;
            for (const char* p = num; *p; ++p) {
                if (*p < '0' || *p > '9') {
                    return false;
                }
                n = n * 10 + (uint32_t)(*p - '0');
            }
            out->kind = RVVM_PROC_PID_FD_LINK;
            out->pid  = pid;
            out->fd   = n;
            return true;
        }
        if (strchr(tail, '/') || rvvm_strlen(tail) >= RVVM_PROC_NAME_MAX) {
            return false;   /* no other nested /proc/<pid>/x/y paths are served */
        }
        for (size_t i = 0; i < STATIC_ARRAY_SIZE(userland_proc_pid_files); i++) {
            if (!strcmp(tail, userland_proc_pid_files[i])) {
                out->kind = RVVM_PROC_PID_FILE;
                out->pid  = pid;
                rvvm_strlcpy(out->leaf, tail, sizeof(out->leaf));
                return true;
            }
        }
        for (size_t i = 0; i < STATIC_ARRAY_SIZE(userland_proc_pid_links); i++) {
            if (!strcmp(tail, userland_proc_pid_links[i])) {
                out->kind = RVVM_PROC_PID_LINK;
                out->pid  = pid;
                rvvm_strlcpy(out->leaf, tail, sizeof(out->leaf));
                return true;
            }
        }
        return false;
    }

    /* A pid-less file at the root of /proc. */
    if (!tail) {
        for (size_t i = 0; i < STATIC_ARRAY_SIZE(userland_proc_root_files); i++) {
            if (!strcmp(first, userland_proc_root_files[i])) {
                out->kind = RVVM_PROC_ROOT_FILE;
                rvvm_strlcpy(out->leaf, first, sizeof(out->leaf));
                return true;
            }
        }
    }
    return false;
}

/* ---------------------------------------------------------------- *
 * Slots and the fd table
 *
 * The table is emulator-wide rather than per address space, like the pty pairs
 * and for the same reason: an in-process fork() hands the child a copy of the
 * descriptor, and both address spaces then reach the same object. A generated
 * /proc file is self-contained (its text and pid snapshot were taken when it
 * was opened), so there is nothing per-context about it once it exists.
 * ---------------------------------------------------------------- */

static spinlock_t     userland_proc_lock = RVVM_LOCK_INIT;
static rvvm_proc_fd_t userland_proc_fds[RVVM_PROC_FD_MAX];

static rvvm_proc_fd_t* userland_proc_slot_by_fd(int fd)
{
    if (fd < RVVM_PROC_FD_BASE) {
        return NULL;
    }
    uint32_t idx = (uint32_t)fd - RVVM_PROC_FD_BASE;
    if (idx >= RVVM_PROC_FD_MAX || userland_proc_fds[idx].fd != fd) {
        return NULL;
    }
    return &userland_proc_fds[idx];
}

static bool userland_proc_is_fd(int fd)
{
    return userland_proc_slot_by_fd(fd) != NULL;
}

static void userland_proc_fd_ref(int fd)
{
    spin_lock(&userland_proc_lock);
    rvvm_proc_fd_t* s = userland_proc_slot_by_fd(fd);
    if (s) {
        s->refs++;
    }
    spin_unlock(&userland_proc_lock);
}

static void userland_proc_fd_release(int fd)
{
    spin_lock(&userland_proc_lock);
    rvvm_proc_fd_t* s = userland_proc_slot_by_fd(fd);
    if (!s) {
        spin_unlock(&userland_proc_lock);
        return;
    }
    if (s->refs > 1) {
        s->refs--;
        spin_unlock(&userland_proc_lock);
        return;
    }
    char* data = s->data;
    memset(s, 0, sizeof(*s));
    spin_unlock(&userland_proc_lock);
    safe_free(data);
}

/* Reserve a free slot. The caller fills it and hands out its number; nothing
 * else can grab it meanwhile because the fd is set under the lock. */
static rvvm_proc_fd_t* userland_proc_slot_alloc(void)
{
    spin_lock(&userland_proc_lock);
    for (size_t i = 0; i < RVVM_PROC_FD_MAX; i++) {
        if (userland_proc_fds[i].fd == 0) {
            rvvm_proc_fd_t* s = &userland_proc_fds[i];
            memset(s, 0, sizeof(*s));
            s->refs = 1;
            s->fd   = RVVM_PROC_FD_BASE + (int)i;
            spin_unlock(&userland_proc_lock);
            return s;
        }
    }
    spin_unlock(&userland_proc_lock);
    return NULL;
}

/* ---------------------------------------------------------------- *
 * Walking the process family
 *
 * A process record lives in two registries (its own context's and its parent's);
 * a fork()ed child's address space is a context of its own, linked by
 * child_ctx/parent_ctx. Enumerating "every process of this run" therefore means
 * walking the context tree from the family root, not just the current ctx - `ps`
 * itself runs in a child context and would otherwise only see itself.
 * ---------------------------------------------------------------- */

static void userland_proc_snapshot_walk(rvvm_userland_t* ctx, uint32_t* pids, uint32_t* count,
                                        uint32_t max, int depth)
{
    if (!ctx || depth > USERLAND_FAMILY_DEPTH_MAX) {
        return;
    }
    rvvm_userland_t* kids[RVVM_PROC_PID_MAX];
    uint32_t nkids = 0;

    spin_lock(&ctx->proc_lock);
    vector_foreach(ctx->procs, i) {
        rvvm_process_t* p = vector_at(ctx->procs, i);
        bool dup = false;
        for (uint32_t k = 0; k < *count; k++) {
            if (pids[k] == p->pid) {
                dup = true;
                break;
            }
        }
        if (!dup && *count < max) {
            pids[(*count)++] = p->pid;
        }
        if (p->child_ctx && nkids < RVVM_PROC_PID_MAX) {
            kids[nkids++] = p->child_ctx;
        }
    }
    spin_unlock(&ctx->proc_lock);

    for (uint32_t i = 0; i < nkids; i++) {
        userland_proc_snapshot_walk(kids[i], pids, count, max, depth + 1);
    }
}

/* Find one process by pid anywhere in the family. Returns a reference, and the
 * context whose descriptors are its own.
 *
 * This is where the core died under an sshd session, and it was worth being
 * wrong twice about, because the first wrong answer was in this comment.
 *
 * A symbolized stack (make bin USE_DEBUG=1 USE_LTO=0, then run the core under
 * gdb so the fault stops with its stack - see project.mk's debug-deps) puts it
 * at the spin_lock below, reached from the recursion:
 *
 *     strlen                 <- rvvm_warn("...held at %s", lock->location)
 *     rvvm_vsnprintf
 *     lock_debug_report      src/util/locking.c:33
 *     rvvm_lock_wait_raw     src/util/locking.c:170
 *     this function, at the spin_lock below
 *     userland_proc_opendir_fd <- userland_proc_open_path("/proc/<pid>/fd")
 *
 * The deadlock report firing at all says the CAS below could not succeed, and it
 * says what @ctx is: its fields are the freed-block poison (0xfeeefeee...), and
 * lock->location with them. @ctx is not NULL and is not a context - it is
 * memory that has been released, so the wait can never end and the report that
 * says so faults in strlen. Both symptoms - the "10 second lock hold" and the
 * segfault - are one thing, and the crash lands in a different frame each run
 * (the lock word, the report's %s, procs.data) purely by what the recycled
 * block happens to hold.
 *
 * The freed block is a child address space, and the record that named it is the
 * one for an exited process (refs=1, exited=1) filed in its parent's registry.
 * userland_destroy() frees the space as soon as the child's last thread ends
 * (rvvm_user_child_main), and used to do the detach in the wrong order: it
 * cleared ctx->parent_ctx before calling userland_detach_family(), whose upward
 * walk *is* that pointer, so for a leaf child nothing was detached and every
 * ancestor registry kept a child_ctx naming the block about to go. Fixed there.
 *
 * Two explanations tried on the way, both wrong, recorded so they are not:
 *
 *   - "a record in ctx->procs is freed under the walk". It is not: a record is
 *     filed in two registries and each holds a reference, and every erase takes
 *     proc_lock.
 *   - "the child contexts are freed under the walk, so the reference would be
 *     inert". This was the load-bearing wrong one. It claimed a forked child's
 *     context is only released at whole-machine teardown and that there is no
 *     per-process free of it anywhere - which is false, rvvm_user_child_main
 *     does exactly that, and had done so all along. Believing it is what kept
 *     the detach ordering from being looked at.
 *
 * Holding proc_lock across the recursion instead does close a window, and
 * deadlocks the run: rvvm_user.c:6625 takes a lock that proc_lock is held above
 * ("Possible deadlock at 6625, last held at this spin_lock"). Reverted.
 *
 * What is left unexamined is the collection step's own race: kids[] is read out
 * of p->child_ctx, and record->child_ctx is written *without* the lock on the
 * fork path (userland_child_create's caller, after the record is already filed in
 * two registries). On x86-64 that write cannot tear, so a reader sees NULL or a
 * real context - but it is still the one write to the field that is not
 * serialised against this read. */
static rvvm_process_t* userland_proc_find_family_walk(rvvm_userland_t* ctx, uint32_t pid,
                                                      rvvm_userland_t** home, int depth,
                                                      rvvm_userland_t** path, int path_len)
{
    if (!ctx || depth > USERLAND_FAMILY_DEPTH_MAX) {
        return NULL;
    }
    /* Already on this path: the graph has a loop, and nothing below it can hold a
     * pid that has not been looked for already. Returning here is what makes
     * acyclicity an optimisation rather than a precondition - the depth cap alone
     * did not, and 256 frames of a 2KB frame is 512KB of host stack. */
    for (int k = 0; k < path_len; k++) {
        if (path[k] == ctx) {
            return NULL;
        }
    }
    path[path_len] = ctx;
    path_len++;

    rvvm_process_t* found = NULL;
    rvvm_userland_t* kids[RVVM_PROC_PID_MAX];
    uint32_t nkids = 0;

    spin_lock(&ctx->proc_lock);
    vector_foreach(ctx->procs, i) {
        rvvm_process_t* p = vector_at(ctx->procs, i);
        if (p->pid == pid) {
            found = userland_proc_ref(p);
            if (home) {
                *home = userland_proc_ctx(ctx, p);
            }
        } else if (p->child_ctx && p->child_ctx != ctx && nkids < RVVM_PROC_PID_MAX) {
            /* Not `p->child_ctx != ctx`. Every forked process's record is
             * registered into the procs vector of the context it forked (see
             * userland_proc_register(child, record)) *and* names that same
             * context as its own child_ctx, so the naive graph has a self-loop at
             * every fork: walking ctx finds the record, collects ctx back out of
             * it, and recurses into itself.
             *
             * Nothing noticed, because the only bound on the walk is depth, and a
             * self-loop is 256 levels of it - which is what finally did it. Each
             * frame carries two RVVM_PROC_PID_MAX arrays (2KB here), so 256 of
             * them is 512KB of host stack, and the core faults in this function's
             * spin_lock with si_addr 0 in the middle of an sshd session: a guest
             * doing nothing more than looking up its own /proc entry. A stack
             * overflow is reported at whatever frame happens to touch memory
             * first, so the fault lands in the lock, not in the recursion.
             *
             * A self-loop cannot hold the pid being looked for - ctx's own procs
             * were just scanned - so skipping it loses nothing. Longer cycles
             * would need a record naming a context other than its own, and
             * child_ctx is written in exactly one place, so the depth cap still
             * bounds the walk. */
            kids[nkids++] = p->child_ctx;
        }
    }
    spin_unlock(&ctx->proc_lock);

    if (found) {
        return found;
    }
    for (uint32_t i = 0; i < nkids; i++) {
        found = userland_proc_find_family_walk(kids[i], pid, home, depth + 1, path, path_len);
        if (found) {
            return found;
        }
    }
    return NULL;
}

static rvvm_process_t* userland_proc_find_family(rvvm_userland_t* ctx, uint32_t pid,
                                                 rvvm_userland_t** home)
{
    /* One path array for the whole walk, rather than one per frame: the loop
     * check is O(depth) and the depth is a guest's choice, but the array itself
     * is only this one frame's worth. */
    rvvm_userland_t* path[USERLAND_FAMILY_DEPTH_MAX + 1];
    return userland_proc_find_family_walk(userland_family_root(ctx), pid, home, 0,
                                          path, 0);
}

static uint32_t userland_proc_thread_count(rvvm_userland_t* home)
{
    uint32_t n = 0;
    if (!home) {
        return 0;
    }
    spin_lock(&home->userland_threads_lock);
    n = (uint32_t)vector_size(home->userland_threads);
    spin_unlock(&home->userland_threads_lock);
    return n;
}

/* ---------------------------------------------------------------- *
 * Content generators
 * ---------------------------------------------------------------- */

/* Bounded append: writes as much of @fmt as fits and reports the new offset.
 * Once the buffer is full the offset pins at @size and further calls are no-ops
 * (the file is simply truncated, which is what a small /proc read would show). */
static size_t userland_proc_appendf(char* buf, size_t size, size_t off, const char* fmt, ...)
{
    if (off >= size) {
        return size;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + off, size - off, fmt, ap);
    va_end(ap);
    if (n < 0) {
        return off;
    }
    if ((size_t)n >= size - off) {
        return size;
    }
    return off + (size_t)n;
}

/* /proc/<pid>/stat. Linux layout (fields 1..52); the ones this emulator does
 * not model are reported as zero, which is what a reader that asks for them
 * would see for a freshly started process anyway. busybox `ps` reads comm,
 * state, ppid, pgrp, session, tty, utime/stime and the thread count. */
/* The virtual size of @home's address space: the image plus the brk heap it
 * grew. Enough for readers that want a non-zero number (busybox marks a
 * process with vsz == rss == 0 as swapped). */
static unsigned long long userland_proc_vsize(rvvm_userland_t* home)
{
    if (!home) {
        return 0;
    }
    rvvm_addr_t base = home->elf.base ? to_addr(home->elf.base) : 0;
    if (base && home->guest_brk_ptr > base) {
        return (unsigned long long)(home->guest_brk_ptr - base);
    }
    /* The brk heap has not grown: the image's own extent is the size. */
    return (unsigned long long)home->elf.buf_size;
}

static size_t userland_proc_gen_stat(rvvm_process_t* proc, rvvm_userland_t* home,
                                     uint32_t tid, char* buf, size_t size)
{
    char  state      = proc->exited ? 'Z' : (proc->stopped ? 'T' : 'S');
    unsigned long long tty = 0;
    if (home && home->ctty) {
        tty = (136ULL << 8) | (home->ctty->index & 0xFF);   /* Linux pts major */
    }
    unsigned long long nthreads  = userland_proc_thread_count(home);
    /* starttime is on the guest's clock, so subtract the run's host start; a
     * process that started before it (impossible for a forked child, but not
     * for a stale record) reports 0 rather than a host uptime. */
    unsigned long long starttime;
    {
        rvvm_userland_t*  uptime_ctx = home ? home : uctx();
        uint64_t          run_ms = uptime_ctx ? uptime_ctx->run_start_ns / 1000000ULL : 0;
        uint64_t          proc_ms = proc->start_ms > run_ms ? proc->start_ms - run_ms : 0;
        starttime = proc_ms * 100ULL / 1000ULL;   /* USER_HZ */
    }
    unsigned long long vsize     = userland_proc_vsize(home);
    unsigned long long rss       = vsize ? (vsize / 4096ULL) : 0;   /* pretend resident */

    return userland_proc_appendf(buf, size, 0,
        "%u (%s) %c"
        " %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu"     /* 4..13  */
        " %llu %llu %llu %llu"                                    /* 14..17 */
        " %llu %llu %llu %llu"                                    /* 18..21 */
        " %llu %llu %llu"                                         /* 22..24 */
        " %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu"     /* 25..34 */
        " %llu %llu %llu %llu %llu %llu %llu %llu"               /* 35..42 */
        " %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu\n", /* 43..52 */
        /* Field 1 is the tid a /task/<tid> view is asked about, or the pid for
         * the process view. Everything after it is the process's: this core does
         * not track per-thread CPU time, and inventing one would be the kind of
         * lie the procfs work exists to stop telling. */
        (unsigned)(tid ? tid : proc->pid), proc->comm[0] ? proc->comm : "?", (int)state,
        /*  4 ppid     */ (unsigned long long)proc->ppid,
        /*  5 pgrp     */ (unsigned long long)proc->pgid,
        /*  6 session  */ (unsigned long long)proc->sid,
        /*  7 tty_nr   */ tty,
        /*  8 tpgid    */ 0ULL,
        /*  9 flags    */ 0ULL,
        /* 10 minflt   */ 0ULL,
        /* 11 cminflt  */ 0ULL,
        /* 12 majflt   */ 0ULL,
        /* 13 cmajflt  */ 0ULL,
        /* 14 utime    */ 0ULL,
        /* 15 stime    */ 0ULL,
        /* 16 cutime   */ 0ULL,
        /* 17 cstime   */ 0ULL,
        /* 18 priority */ 20ULL,
        /* 19 nice     */ 0ULL,
        /* 20 threads  */ nthreads,
        /* 21 itreal   */ 0ULL,
        /* 22 start    */ starttime,
        /* 23 vsize    */ vsize,
        /* 24 rss      */ rss,
        /* 25..52      */ 0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL,
                           0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL,
                           0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL);
}

/* /proc/<pid>/status. busybox reads Name, State, Uid and Gid out of it. */
static size_t userland_proc_gen_status(rvvm_process_t* proc, rvvm_userland_t* home,
                                       char* buf, size_t size)
{
    int uid = uctx()->fake_uid;
    int gid = uctx()->fake_gid;
    char st = proc->exited ? 'Z' : (proc->stopped ? 'T' : 'S');
    const char* statename = proc->exited ? "zombie" : (proc->stopped ? "stopped" : "sleeping");
    size_t len = 0;

    len = userland_proc_appendf(buf, size, len, "Name:\t%s\n", proc->comm[0] ? proc->comm : "?");
    len = userland_proc_appendf(buf, size, len, "State:\t%c (%s)\n", st, statename);
    len = userland_proc_appendf(buf, size, len, "Tgid:\t%u\nPid:\t%u\nPPid:\t%u\n",
                                (unsigned)proc->pid, (unsigned)proc->pid, (unsigned)proc->ppid);
    len = userland_proc_appendf(buf, size, len, "Uid:\t%d\t%d\t%d\t%d\n", uid, uid, uid, uid);
    len = userland_proc_appendf(buf, size, len, "Gid:\t%d\t%d\t%d\t%d\n", gid, gid, gid, gid);
    len = userland_proc_appendf(buf, size, len, "FDSize:\t64\n");
    len = userland_proc_appendf(buf, size, len, "Threads:\t%u\n", userland_proc_thread_count(home));
    unsigned long long vsize_kb = userland_proc_vsize(home) / 1024ULL;
    len = userland_proc_appendf(buf, size, len, "VmSize:\t%llu kB\nVmRSS:\t%llu kB\n",
                                vsize_kb, vsize_kb);
    return len;
}

static size_t userland_proc_gen_uptime(char* buf, size_t size)
{
    unsigned long long secs = guest_uptime_ns() / 1000000000ULL;
    return userland_proc_appendf(buf, size, 0, "%llu.00 %llu.00\n", secs, secs);
}

/* The guest RAM this address space was given (the private buffer the userland
 * machine owns - see rvvm_create_userland). */
static unsigned long long userland_proc_total_bytes(rvvm_userland_t* ctx)
{
    return (ctx && ctx->machine) ? (unsigned long long)ctx->machine->mem.size : 0;
}

/* The guest address space not handed out yet. The allocator carves mappings out
 * of one buffer (see the guest virtual memory allocator), so this is what is
 * left of it: the unexplored tail of the mmap area, the recycled holes, and the
 * headroom between the brk heap and where mmap()s start. */
static unsigned long long userland_proc_free_bytes(rvvm_userland_t* ctx)
{
    if (!ctx) {
        return 0;
    }
    unsigned long long free_b = 0;
    if (ctx->guest_bump < ctx->guest_mmap_end) {
        free_b += (unsigned long long)(ctx->guest_mmap_end - ctx->guest_bump);
    }
    for (size_t i = 0; i < ctx->guest_free_num; i++) {
        free_b += (unsigned long long)ctx->guest_free[i].size;
    }
    if (ctx->guest_brk_ptr && ctx->guest_brk_ptr < GUEST_MMAP_BASE) {
        free_b += (unsigned long long)(GUEST_MMAP_BASE - ctx->guest_brk_ptr);
    }
    return free_b;
}

/* /proc/meminfo. Memory is per address space here (each fork is a machine of its
 * own), so the numbers describe the caller's own: total is the buffer it was
 * given, free is what its allocator has not handed out, and the page-cache and
 * swap fields are honestly zero - there is neither. */
static size_t userland_proc_gen_meminfo(char* buf, size_t size)
{
    rvvm_userland_t* ctx     = uctx();
    unsigned long long total = userland_proc_total_bytes(ctx);
    unsigned long long free_b = userland_proc_free_bytes(ctx);
    if (free_b > total) {
        free_b = total;
    }
    unsigned long long total_kb = total / 1024ULL;
    unsigned long long free_kb  = free_b / 1024ULL;

    return userland_proc_appendf(buf, size, 0,
        "MemTotal:       %llu kB\n"
        "MemFree:        %llu kB\n"
        "MemAvailable:   %llu kB\n"
        "Buffers:               0 kB\n"
        "Cached:                0 kB\n"
        "SwapCached:            0 kB\n"
        "Active:                0 kB\n"
        "Inactive:              0 kB\n"
        "SwapTotal:             0 kB\n"
        "SwapFree:              0 kB\n"
        "Shmem:                 0 kB\n"
        "SReclaimable:          0 kB\n"
        "SUnreclaim:            0 kB\n"
        "VmallocTotal:          0 kB\n"
        "VmallocUsed:           0 kB\n"
        "HugePages_Total:       0\n"
        "HugePages_Free:        0\n"
        "Hugepagesize:       2048 kB\n",
        total_kb, free_kb, free_kb);
}

static size_t userland_proc_gen_version(char* buf, size_t size)
{
    return userland_proc_appendf(buf, size, 0,
        "Linux version 6.1.0-virtpass (rvvm@userland) #1 SMP riscv64\n");
}

static size_t userland_proc_gen_cpuinfo(char* buf, size_t size)
{
    return userland_proc_appendf(buf, size, 0,
        "processor\t: 0\n"
        "hart\t\t: 0\n"
        "isa\t\t: rv64imafdc\n"
        "mmu\t\t: sv39\n");
}

static size_t userland_proc_gen_loadavg(char* buf, size_t size)
{
    uint32_t pids[RVVM_PROC_PID_MAX];
    uint32_t n = 0;
    userland_proc_snapshot_walk(userland_family_root(uctx()), pids, &n, RVVM_PROC_PID_MAX, 0);
    return userland_proc_appendf(buf, size, 0, "0.00 0.00 0.00 1/%u %u\n",
                                 n ? n : 1, userland_current_pid());
}

static size_t userland_proc_gen_filesystems(char* buf, size_t size)
{
    return userland_proc_appendf(buf, size, 0,
        "nodev\tsysfs\n"
        "nodev\tproc\n"
        "nodev\ttmpfs\n"
        "nodev\tdevtmpfs\n"
        "\text4\n");
}

/*
 * /proc/cmdline: the command line the machine was booted with.
 *
 * This used to answer "\n" unconditionally, which was true of nothing: not of a
 * machine rvvm_set_cmdline() had been called on, and not of a Linux guest either,
 * whose arguments live in /chosen/bootargs rather than here. It answered a
 * constant, so a program reading it learned that the machine it is running on
 * has no remembered boot arguments - which for a guest that was booted with some
 * is a lie, and a quiet one.
 *
 * The string is machine->cmdline, which rvvm_set_cmdline() and
 * rvvm_append_cmdline() fill from the same place they write /chosen/bootargs
 * from. So the kernel that reads bootargs and the userspace that reads this are
 * looking at one set of arguments, and neither can be right about the other
 * being wrong.
 *
 * Answered without the trailing newline a real /proc/cmdline does not have -
 * that is what a `cat` of the real file looks like, and a reader that trims one
 * newline should not have to know which file it was reading. The empty machine
 * gets "\n" and nothing else, which is what an argument-less boot looks like.
 */
static size_t userland_proc_gen_root_cmdline(char* buf, size_t size)
{
    rvvm_machine_t* machine = cur_machine();
    if (machine && machine->cmdline[0]) {
        return userland_proc_appendf(buf, size, 0, "%s\n", machine->cmdline);
    }
    return userland_proc_appendf(buf, size, 0, "\n");
}

static size_t userland_proc_gen_root_stat(char* buf, size_t size)
{
    uint32_t pids[RVVM_PROC_PID_MAX];
    uint32_t n = 0;
    userland_proc_snapshot_walk(userland_family_root(uctx()), pids, &n, RVVM_PROC_PID_MAX, 0);

    size_t len = 0;
    len = userland_proc_appendf(buf, size, len, "cpu  0 0 0 0 0 0 0 0 0 0\n");
    len = userland_proc_appendf(buf, size, len, "cpu0 0 0 0 0 0 0 0 0 0 0\n");
    len = userland_proc_appendf(buf, size, len, "intr 0\nctxt 0\n");
    len = userland_proc_appendf(buf, size, len, "btime %llu\n", guest_btime());
    len = userland_proc_appendf(buf, size, len, "processes %u\n", n);
    len = userland_proc_appendf(buf, size, len, "procs_running 1\nprocs_blocked 0\n");
    len = userland_proc_appendf(buf, size, len, "softirq 0 0 0 0 0 0 0 0 0 0\n");
    return len;
}

/* sysinfo(2) as the guest should see it: uptime from the monotonic clock, the
 * process count from the registry, and a fixed memory shape. (Linux keeps its
 * own host call; this is what the hosts without one answer.) */
static void userland_fill_sysinfo(struct uapi_sysinfo* si)
{
    if (!si) {
        return;
    }
    memset(si, 0, sizeof(*si));
    uint32_t pids[RVVM_PROC_PID_MAX];
    uint32_t n = 0;
    userland_proc_snapshot_walk(userland_family_root(uctx()), pids, &n, RVVM_PROC_PID_MAX, 0);
    si->uptime   = (uapi_long_t)(guest_uptime_ns() / 1000000000ULL);
    si->procs    = (uint16_t)n;
    /* Memory as /proc/meminfo reports it (same source, so `free` - which reads
     * sysinfo - and `top` - which reads meminfo - agree). */
    si->mem_unit = 1024;
    si->totalram = userland_proc_total_bytes(uctx()) / si->mem_unit;
    si->freeram  = userland_proc_free_bytes(uctx()) / si->mem_unit;
}

/*
 * /proc/mounts, written out of the mount table.
 *
 * This file used to be a real file in the archive - a string constant in
 * vp_bundle.c, installed into the rootfs at mount time - which is why
 * userland_proc_parse() declined the name and let the host answer it. The
 * problem was never that it was a file; it was that it was a *transcription* of
 * a namespace, kept in a different place from the one that namespace is defined
 * by, and therefore free to disagree with it. It did: it listed a devpts mount on
 * /dev/pts that nothing implements, so a guest's mount(8), df(1) and every
 * library that reads /proc/mounts were told about a filesystem that was not
 * there.
 *
 * Generated here, it cannot disagree - and when mount(2) starts editing the
 * table, the file follows for free rather than needing a second edit.
 *
 * The source column is always /dev/root and the fstype for the root line "auto",
 * because there is one filesystem and it is the run's own; a guest asking where
 * "/" came from gets an answer, and not a confusing one.
 */
static size_t userland_proc_gen_mounts(char* buf, size_t size)
{
    rvvm_userland_t* ctx = uctx();
    size_t len = 0;
    unsigned i;

    /* userland_proc_appendf() returns the absolute new offset, not the number of
     * bytes it added, so this is an assignment and not `+=`. Accumulating instead
     * reports a length past the end of what was written, and the reader is told
     * to copy that many bytes out of the buffer - which is how a correct
     * /proc/mounts came back followed by whatever was on the stack. */
    len = userland_proc_appendf(buf, size, len,
                                "# Generated by the guest kernel: the namespace it"
                                " is given.\n");
    /* Under the namespace lock, and formatted with a bounded stack buffer rather
     * than straight into @buf: a guest reading /proc/mounts can race a mount(2)
     * from another thread, and the lock must not be held across a vsnprintf
     * into the caller's buffer when it does not have to be. The length is
     * reported from the shadow buffer, so a table that grew mid-read is a short
     * answer rather than a wrong one. */
    {
        char line[RVVM_MOUNT_PATH_MAX + 96];
        spin_lock(&ctx->mountns->lock);
        for (i = 0; i < ctx->mountns->count; ++i) {
            const rvvm_mount_t* m = &ctx->mountns->mounts[i];
            /* The root is named /dev/root and its type is what it is really backed
             * by - rootfs for a host directory, tmpfs for memory - so a guest that
             * reads this can tell a run with a rootfs from one without. */
            int n = snprintf(line, sizeof(line), "%s %s %s %s 0 0\n",
                             mount_row_is_root(m) ? "/dev/root" : m->fstype,
                             m->path, m->fstype, m->options);
            if (n > 0) {
                size_t room = (len < size) ? (size - len) : 0;
                size_t take = ((size_t)n < room) ? (size_t)n : room;
                memcpy(buf + len, line, take);
                len += take;
            }
        }
        spin_unlock(&ctx->mountns->lock);
    }
    return len;
}

/*
 * /proc/self/mountinfo: the same table in the format mount(8) and libmount
 * actually parse - mount id, parent, device numbers, and the fstype/source pair
 * after the separator - because a table with two spellings would be two tables
 * to keep honest. The ids are the row's place in the table, stable within a run
 * the way a mount id is; the device numbers are the filesystem's own where it
 * has one, and 0:0 for a row the core synthesizes, which is what Linux reports
 * for a filesystem without a backing device too.
 */
static size_t userland_proc_gen_mountinfo(char* buf, size_t size)
{
    rvvm_userland_t* ctx = uctx();
    size_t len = 0;
    unsigned i;

    {
        char line[RVVM_MOUNT_PATH_MAX + 128];
        spin_lock(&ctx->mountns->lock);
        for (i = 0; i < ctx->mountns->count; ++i) {
            const rvvm_mount_t* m = &ctx->mountns->mounts[i];
            /* One filesystem, one number (see rvvm_memfs_dev): a major:minor
             * shared by every row would tell a reader that /tmp and /var/tmp
             * are the same filesystem, which is the kind of lie this file is
             * here to not tell. */
            unsigned maj = 0, min = 0;
            if (m->memfs) {
                /* No backing device, like every filesystem the core carries:
                 * major 0, and the filesystem's own sequence as the minor, so
                 * two memory filesystems are still told apart. */
                min = rvvm_memfs_dev(m->memfs) & 0xFF;
            }
            int n = snprintf(line, sizeof(line),
                             "%u %u %u:%u / %s %s - %s %s %s\n",
                             i + 1, mount_row_is_root(m) ? i + 1 : 1,
                             maj, min, m->path, m->options,
                             m->fstype,
                             mount_row_is_root(m) ? "/dev/root" : m->fstype,
                             m->options);
            if (n > 0) {
                size_t room = (len < size) ? (size - len) : 0;
                size_t take = ((size_t)n < room) ? (size_t)n : room;
                memcpy(buf + len, line, take);
                len += take;
            }
        }
        spin_unlock(&ctx->mountns->lock);
    }
    return len;
}

static size_t userland_proc_gen_root_file(const char* leaf, char* buf, size_t size)
{
    if (!strcmp(leaf, "uptime"))    return userland_proc_gen_uptime(buf, size);
    if (!strcmp(leaf, "stat"))      return userland_proc_gen_root_stat(buf, size);
    if (!strcmp(leaf, "meminfo"))   return userland_proc_gen_meminfo(buf, size);
    if (!strcmp(leaf, "version"))   return userland_proc_gen_version(buf, size);
    if (!strcmp(leaf, "cpuinfo"))   return userland_proc_gen_cpuinfo(buf, size);
    if (!strcmp(leaf, "loadavg"))   return userland_proc_gen_loadavg(buf, size);
    if (!strcmp(leaf, "filesystems")) return userland_proc_gen_filesystems(buf, size);
    if (!strcmp(leaf, "mounts"))     return userland_proc_gen_mounts(buf, size);
    if (!strcmp(leaf, "mountinfo"))  return userland_proc_gen_mountinfo(buf, size);
    if (!strcmp(leaf, "cmdline"))   return userland_proc_gen_root_cmdline(buf, size);
    return 0;
}

static size_t userland_proc_gen_pid_file(const char* leaf, rvvm_process_t* proc,
                                         rvvm_userland_t* home, uint32_t tid,
                                         char* buf, size_t size)
{
    /* The namespace files hang off every pid dir as well as the root - that is
     * where a guest actually reads them from, /proc/self being the spelling
     * tools use. They are answers about the mount table, not about @proc. */
    if (!strcmp(leaf, "mounts"))     return userland_proc_gen_mounts(buf, size);
    if (!strcmp(leaf, "mountinfo"))  return userland_proc_gen_mountinfo(buf, size);
    if (!strcmp(leaf, "stat"))    return userland_proc_gen_stat(proc, home, tid, buf, size);
    if (!strcmp(leaf, "status"))  return userland_proc_gen_status(proc, home, buf, size);
    if (!strcmp(leaf, "statm")) {
        unsigned long long vsize = userland_proc_vsize(home);
        return userland_proc_appendf(buf, size, 0, "%llu %llu 0 0 0 0 0\n",
                                     vsize / 4096ULL, vsize / 4096ULL);
    }
    if (!strcmp(leaf, "cmdline")) {
        size_t n = proc->cmdline_len;
        if (n > size) {
            n = size;
        }
        memcpy(buf, proc->cmdline, n);
        return n;
    }
    if (!strcmp(leaf, "comm"))    return userland_proc_appendf(buf, size, 0, "%s\n",
                                                                proc->comm[0] ? proc->comm : "?");
    return 0;
}

/* ---------------------------------------------------------------- *
 * Opening, reading and listing
 * ---------------------------------------------------------------- */

static rvvm_addr_t userland_proc_install(rvvm_proc_fd_t* s, bool cloexec)
{
    rvvm_userland_t* ctx = uctx();
    int guest_fd = userland_fd_slot_alloc(ctx, 0);
    if (guest_fd < 0) {
        return -UAPI_EMFILE;
    }
    userland_fd_install(ctx, guest_fd, s->fd, cloexec);
    userland_fd_set_flags(ctx, guest_fd, UAPI_O_RDONLY);
    return (rvvm_addr_t)guest_fd;
}

/* A directory the procfs serves. @root picks the pid-less listing; otherwise it
 * is a /proc/<pid> listing (pid_count stays 0). */
static rvvm_addr_t userland_proc_opendir(bool root, int flags, bool cloexec)
{
    rvvm_userland_t* ctx = uctx();

    if ((flags & 3) != 0) {
        return -UAPI_EACCESS;   /* /proc is read-only */
    }
    rvvm_proc_fd_t* s = userland_proc_slot_alloc();
    if (!s) {
        return -UAPI_EMFILE;
    }
    s->is_dir = true;
    s->is_root = root;
    s->names  = root ? userland_proc_root_names : userland_proc_pid_names;
    s->name_count = (uint32_t)(root ? STATIC_ARRAY_SIZE(userland_proc_root_names)
                                    : STATIC_ARRAY_SIZE(userland_proc_pid_names));
    if (root) {
        userland_proc_snapshot_walk(userland_family_root(ctx), s->pids, &s->pid_count,
                                    RVVM_PROC_PID_MAX, 0);
    }

    rvvm_addr_t fd = userland_proc_install(s, cloexec);
    if ((int64_t)fd < 0) {
        userland_proc_fd_release(s->fd);
    }
    return fd;
}

/* /proc/<pid>/fd: a listing of the descriptors that process holds. The records
 * reuse the pid array - a fd number renders exactly like a pid, only with the
 * link type (fds_as_links) instead of the directory type. */
static rvvm_addr_t userland_proc_opendir_fd(uint32_t pid, int flags, bool cloexec)
{
    if ((flags & 3) != 0) {
        return -UAPI_EACCESS;
    }
    rvvm_userland_t* home = NULL;
    rvvm_process_t*  proc = userland_proc_find_family(uctx(), pid, &home);
    if (!proc) {
        return -UAPI_ENOENT;
    }
    rvvm_proc_fd_t* s = userland_proc_slot_alloc();
    if (!s) {
        userland_proc_unref(proc);
        return -UAPI_EMFILE;
    }
    s->is_dir       = true;
    s->fds_as_links = true;
    s->names        = NULL;
    s->name_count   = 0;
    if (home) {
        for (int fd = 0; fd < USERLAND_FD_TABLE_MAX && s->pid_count < RVVM_PROC_PID_MAX; fd++) {
            if (home->fds[fd].used) {
                s->pids[s->pid_count++] = (uint32_t)fd;
            }
        }
    }
    userland_proc_unref(proc);

    rvvm_addr_t gfd = userland_proc_install(s, cloexec);
    if ((int64_t)gfd < 0) {
        userland_proc_fd_release(s->fd);
    }
    return gfd;
}

/* /proc/<pid>/task: the threads of @pid, by tid. A process's threads are
 * registered in the same context its descriptors live in - which is what
 * find_family() hands back as @home - so the listing is that context's thread
 * registry filtered by process, taken under its lock and copied out. The copy is
 * the same discipline the fd listing uses: a tid that goes away between two
 * getdents calls is simply not visited, which is the answer a directory that
 * changed underneath the reader is allowed to give.
 *
 * The numbers are rendered with the directory type (fds_as_links stays false),
 * because each is a /proc/<pid>/task/<tid> directory and not a link. */
static rvvm_addr_t userland_proc_opendir_task(uint32_t pid, int flags, bool cloexec)
{
    if ((flags & 3) != 0) {
        return -UAPI_EACCESS;
    }
    rvvm_userland_t* home = NULL;
    rvvm_process_t*  proc = userland_proc_find_family(uctx(), pid, &home);
    if (!proc) {
        return -UAPI_ENOENT;
    }
    rvvm_proc_fd_t* s = userland_proc_slot_alloc();
    if (!s) {
        userland_proc_unref(proc);
        return -UAPI_EMFILE;
    }
    s->is_dir     = true;
    s->names      = NULL;
    s->name_count = 0;
    if (home) {
        spin_lock(&home->userland_threads_lock);
        vector_foreach(home->userland_threads, i) {
            rvvm_user_thread_t* t = vector_at(home->userland_threads, i);
            if (t->proc == proc && s->pid_count < RVVM_PROC_PID_MAX) {
                s->pids[s->pid_count++] = t->tid;
            }
        }
        spin_unlock(&home->userland_threads_lock);
    }
    userland_proc_unref(proc);

    rvvm_addr_t gfd = userland_proc_install(s, cloexec);
    if ((int64_t)gfd < 0) {
        userland_proc_fd_release(s->fd);
    }
    return gfd;
}

static rvvm_addr_t userland_proc_open_file(const rvvm_proc_path_t* pp, uint32_t self_pid,
                                           int flags, bool cloexec)
{
    rvvm_userland_t* ctx = uctx();

    if ((flags & 3) != 0) {
        return -UAPI_EACCESS;
    }
/* A link (cwd/exe/root, /proc/self, /proc/<pid>/fd/<n>): served by
     * readlink(2), not by open. */
    if (pp->kind == RVVM_PROC_PID_LINK || pp->kind == RVVM_PROC_SELF_LINK ||
        pp->kind == RVVM_PROC_THREAD_SELF_LINK || pp->kind == RVVM_PROC_PID_FD_LINK) {
        return -UAPI_EACCESS;
    }

    rvvm_proc_fd_t* s = userland_proc_slot_alloc();
    if (!s) {
        return -UAPI_EMFILE;
    }
    s->ino_stable = userland_dev_ino(pp->leaf);   /* stable across reopens */

    char*  buf = safe_new_arr(char, RVVM_PROC_BUF_MAX);
    size_t len = 0;
    if (pp->kind == RVVM_PROC_ROOT_FILE) {
        len = userland_proc_gen_root_file(pp->leaf, buf, RVVM_PROC_BUF_MAX);
    } else {
        rvvm_userland_t* home = NULL;
        rvvm_process_t*  proc = userland_proc_find_family(ctx, pp->pid, &home);
        if (!proc) {
            safe_free(buf);
            return -UAPI_ENOENT;
        }
        len = userland_proc_gen_pid_file(pp->leaf, proc, home, pp->tid, buf, RVVM_PROC_BUF_MAX);
        userland_proc_unref(proc);
    }
    s->data = buf;
    s->size = len;
    s->pos  = 0;
    (void)self_pid;

    rvvm_addr_t fd = userland_proc_install(s, cloexec);
    if ((int64_t)fd < 0) {
        userland_proc_fd_release(s->fd);
    }
    return fd;
}

static rvvm_addr_t userland_proc_open_path(const char* abs, uint32_t self_pid,
                                           int flags, bool cloexec)
{
    rvvm_proc_path_t pp;
    if (!userland_proc_parse(abs, self_pid, &pp) || pp.kind == RVVM_PROC_NONE) {
        return -UAPI_ENOENT;
    }
    if (pp.kind == RVVM_PROC_ROOT_DIR || pp.kind == RVVM_PROC_PID_DIR ||
        pp.kind == RVVM_PROC_PID_TASK) {
        return userland_proc_opendir(pp.kind == RVVM_PROC_ROOT_DIR, flags, cloexec);
    }
    /* /proc/self and /proc/thread-self open as a directory (the link is
     * followed); for the latter it is the calling thread's own task directory. */
    if (pp.kind == RVVM_PROC_SELF_LINK || pp.kind == RVVM_PROC_THREAD_SELF_LINK) {
        return userland_proc_opendir(false, flags, cloexec);
    }
    if (pp.kind == RVVM_PROC_PID_TASK_DIR) {
        return userland_proc_opendir_task(pp.pid, flags, cloexec);
    }
    if (pp.kind == RVVM_PROC_PID_FD_DIR) {
        return userland_proc_opendir_fd(pp.pid, flags, cloexec);
    }
    return userland_proc_open_file(&pp, self_pid, flags, cloexec);
}

/* One directory record per call, so the guest's readdir loop drives it. */
static int64_t userland_proc_getdents(int fd, void* out, size_t size)
{
    if (!out) {
        return -UAPI_EFAULT;
    }
    spin_lock(&userland_proc_lock);
    rvvm_proc_fd_t* d = userland_proc_slot_by_fd(fd);
    if (!d || !d->is_dir) {
        spin_unlock(&userland_proc_lock);
        return -UAPI_ENOTDIR;
    }

    const char* name = NULL;
    uint8_t type = RVVM_DT_UNKNOWN;
    char numbuf[16];

    if (d->phase == 0) {
        name = ".";
        type = RVVM_DT_DIR;
    } else if (d->phase == 1) {
        name = "..";
        type = RVVM_DT_DIR;
    } else {
        uint32_t idx = d->phase - 2;
        if (idx < d->name_count) {
            name = d->names[idx];
            type = userland_proc_name_type(d->is_root, name);
        } else {
            uint32_t pidx = idx - d->name_count;
            if (pidx >= d->pid_count) {
                spin_unlock(&userland_proc_lock);
                return 0;   /* end of directory */
            }
            snprintf(numbuf, sizeof(numbuf), "%u", d->pids[pidx]);
            name = numbuf;
            type = d->fds_as_links ? RVVM_DT_LNK : RVVM_DT_DIR;
        }
    }

    size_t name_len = rvvm_strlen(name);
    size_t reclen = (sizeof(struct uapi_linux_dirent64) + name_len + 1 + 7) & ~(size_t)7;
    if (reclen > size) {
        spin_unlock(&userland_proc_lock);
        return -UAPI_EINVAL;
    }
    struct uapi_linux_dirent64* de = out;
    memset(de, 0, reclen);
    d->ino++;
    de->d_ino     = d->ino;
    de->d_off     = (int64_t)d->ino;
    de->d_reclen  = (uint16_t)reclen;
    de->d_type    = type;
    memcpy(de->d_name, name, name_len + 1);
    d->phase++;
    spin_unlock(&userland_proc_lock);
    return (int64_t)reclen;
}

static int64_t userland_proc_read(int fd, void* buf, size_t count)
{
    if (!buf) {
        return -UAPI_EFAULT;
    }
    spin_lock(&userland_proc_lock);
    rvvm_proc_fd_t* s = userland_proc_slot_by_fd(fd);
    if (!s) {
        spin_unlock(&userland_proc_lock);
        return -UAPI_EBADF;
    }
    if (s->is_dir) {
        spin_unlock(&userland_proc_lock);
        return -UAPI_EISDIR;
    }
    if (s->pos >= s->size) {
        spin_unlock(&userland_proc_lock);
        return 0;
    }
    size_t left = s->size - s->pos;
    if (count > left) {
        count = left;
    }
    memcpy(buf, s->data + s->pos, count);
    s->pos += count;
    spin_unlock(&userland_proc_lock);
    return (int64_t)count;
}

static int64_t userland_proc_lseek(int fd, int64_t off, int whence)
{
    spin_lock(&userland_proc_lock);
    rvvm_proc_fd_t* s = userland_proc_slot_by_fd(fd);
    if (!s) {
        spin_unlock(&userland_proc_lock);
        return -UAPI_EBADF;
    }
    if (s->is_dir) {
        int64_t ret = -UAPI_EINVAL;
        if (whence == SEEK_SET && off == 0) {
            s->phase = 0;
            s->ino   = 0;
            ret = 0;
        }
        spin_unlock(&userland_proc_lock);
        return ret;
    }
    int64_t base;
    switch (whence) {
        case SEEK_SET: base = 0;               break;
        case SEEK_CUR: base = (int64_t)s->pos; break;
        case SEEK_END: base = (int64_t)s->size; break;
        default:
            spin_unlock(&userland_proc_lock);
            return -UAPI_EINVAL;
    }
    int64_t np = base + off;
    if (np < 0) {
        spin_unlock(&userland_proc_lock);
        return -UAPI_EINVAL;
    }
    s->pos = (size_t)np;
    spin_unlock(&userland_proc_lock);
    return np;
}

static bool userland_proc_fd_fill_stat(int fd, struct stat* st)
{
    spin_lock(&userland_proc_lock);
    rvvm_proc_fd_t* s = userland_proc_slot_by_fd(fd);
    if (!s) {
        spin_unlock(&userland_proc_lock);
        return false;
    }
    uint32_t ino_stable = s->ino_stable;
    bool     is_dir     = s->is_dir;
    size_t   size       = s->size;
    spin_unlock(&userland_proc_lock);

    memset(st, 0, sizeof(*st));
    st->st_dev = (dev_t)RVVM_SHADOW_DEV;
    st->st_uid = (unsigned)uctx()->fake_uid;
    st->st_gid = (unsigned)uctx()->fake_gid;
    st->st_ino = (ino_t)(ino_stable ? ino_stable : 1);
    if (is_dir) {
        st->st_mode  = S_IFDIR | 0555;
        st->st_nlink = 2;
    } else {
        st->st_mode  = S_IFREG | 0444;
        st->st_nlink = 1;
        st->st_size  = (off_t)size;
    }
    return true;
}

/* Whether @abs names something the procfs serves (as opposed to a path that
 * merely starts with /proc, like /proc/mounts). */
static bool userland_proc_has(const char* abs)
{
    rvvm_proc_path_t pp;
    return userland_proc_parse(abs, userland_current_pid(), &pp);
}

/* --- procfs through the shared operations shape --------------------------- */

/* What the /proc row answers through rvvm_fs_ops_t: the refusals.
 *
 * procfs is a filesystem with no storage behind any of its names and no
 * descriptor this shape can model - an open there generates a descriptor of
 * the core's own, which is the openat note's reason the ops table has no open
 * slot at all. What the shared shape can carry is exactly what a name question
 * deserves when the name has nothing behind it: "no".
 *
 * EPERM is what Linux says for a mutating operation on a procfs name, and it
 * is better than what these paths got before the row carried ops: the name
 * syscalls fell through to the host, which answered for a path that does not
 * exist there - ENOENT for a mkdir /proc never named - or a quiet success
 * where the rootfs happens to ship the name, as touch /proc/mounts had. A
 * refusal that names the truth - nothing under here can be changed - is the
 * one a guest can act on.
 *
 * The slots this shape cannot carry faithfully stay ENOTSUP rather than
 * growing a plausible wrong answer: a stat through here would lose the dev
 * and uid words userland_proc_path_stat() fills (which is why newfstatat
 * keeps its own branch), and a readlink through here would duplicate the one
 * rvvm_sys_readlinkat() already reaches. ENOTSUP is the explicit "not this
 * shape", which is the answer the header's note on slots asks for. */

static bool procfs_fs_read_only(void* priv)
{
    (void)priv;
    return true; /* there is no storage, so nothing is writable */
}

static rvvm_fs_result_t procfs_fs_mkdir(void* priv, const char* rel, uint32_t mode)
{
    (void)priv; (void)rel; (void)mode;
    return RVVM_FS_EPERM;
}

static rvvm_fs_result_t procfs_fs_create_file(void* priv, const char* rel, uint32_t mode)
{
    (void)priv; (void)rel; (void)mode;
    return RVVM_FS_EPERM;
}

static rvvm_fs_result_t procfs_fs_unlink(void* priv, const char* rel, bool dir)
{
    (void)priv; (void)rel; (void)dir;
    return RVVM_FS_EPERM;
}

static rvvm_fs_result_t procfs_fs_rename(void* priv, const char* from, const char* to)
{
    (void)priv; (void)from; (void)to;
    return RVVM_FS_EPERM;
}

static rvvm_fs_result_t procfs_fs_link(void* priv, const char* from, const char* to)
{
    (void)priv; (void)from; (void)to;
    return RVVM_FS_EPERM;
}

static rvvm_fs_result_t procfs_fs_symlink(void* priv, const char* target, const char* rel)
{
    (void)priv; (void)target; (void)rel;
    return RVVM_FS_EPERM;
}

static rvvm_fs_result_t procfs_fs_truncate(void* priv, const char* rel, uint64_t size)
{
    (void)priv; (void)rel; (void)size;
    return RVVM_FS_EPERM;
}

static rvvm_fs_result_t procfs_fs_chmod(void* priv, const char* rel, uint32_t mode)
{
    (void)priv; (void)rel; (void)mode;
    return RVVM_FS_EPERM;
}

static rvvm_fs_result_t procfs_fs_touch(void* priv, const char* rel)
{
    (void)priv; (void)rel;
    return RVVM_FS_EPERM;
}

/* The one question besides "may I change this" the shape can carry: what does
 * this link say. userland_proc_readlink() answers in its own three words -
 * not ours, ours-but-not-a-link, ours-with-no-name - and the map to the shared
 * codes is the one rvvm_sys_readlinkat() already makes: a length, EINVAL for
 * a name the row covers that is no link, ENOENT for one with nothing behind
 * it. Not-ours cannot happen for a path the row answers - every /proc name is
 * either a proc name or a name the row covers that the parser leaves alone
 * (/proc/mounts) - and that second kind is not a link, which is EINVAL. */
static rvvm_fs_result_t procfs_fs_readlink(void* priv, const char* rel,
                                           char* buf, size_t size)
{
    char        abs[UAPI_PATH_MAX];
    rvvm_addr_t out = 0;
    int         n;
    int         rc;

    (void)priv;
    if (size == 0) {
        return RVVM_FS_EINVAL;
    }
    /* @rel is mount-relative and starts with '/' (or is "/" itself), so the
     * guest-absolute name is the mount point followed by it. */
    n = snprintf(abs, sizeof(abs), "%s%s", RVVM_PROC_MOUNT_POINT, rel);
    if (n < 0 || (size_t)n >= sizeof(abs)) {
        return RVVM_FS_EINVAL;
    }
    rc = userland_proc_readlink(abs, userland_current_pid(), buf, size, &out);
    if (rc == 1) {
        /* The parser reports the length rather than writing a terminator -
         * readlink(2) semantics, which is what rvvm_sys_readlinkat() consumes.
         * This shape's readlink hands back a name, so put the terminator where
         * the length says and let the caller strlen it. */
        size_t len = (size_t)out;
        if (len >= size) {
            len = size - 1;
        }
        buf[len] = '\0';
        return RVVM_FS_OK;
    }
    if (rc == 0) {
        return RVVM_FS_EINVAL; /* ours, but not a link */
    }
    if (rc == 2) {
        return RVVM_FS_ENOENT; /* ours, and there is no name to give */
    }
    return RVVM_FS_EINVAL; /* the row covers it, and it is no link */
}

static const rvvm_fs_ops_t rvvm_fs_ops_procfs = {
    .name      = "procfs",
    .read_only = procfs_fs_read_only,
    .stat      = NULL, /* see the block comment: userland_proc_path_stat() */
    .mkdir     = procfs_fs_mkdir,
    .create_file = procfs_fs_create_file,
    .unlink    = procfs_fs_unlink,
    .rename    = procfs_fs_rename,
    .link      = procfs_fs_link,
    .symlink   = procfs_fs_symlink,
    .readlink  = procfs_fs_readlink,
    .truncate  = procfs_fs_truncate,
    .chmod     = procfs_fs_chmod,
    .touch     = procfs_fs_touch,
    /* Descriptor and listing slots: procfs descriptors are generated objects
     * with their own read/lseek/getdents dispatch (userland_proc_by_fd), not
     * name-pinned views of a storage. NULL rather than a stub, so a caller
     * that ever reaches for one through here fails loudly in review instead
     * of quietly at runtime. */
};

static const rvvm_fs_ops_t* procfs_fs_ops(void)
{
    return &rvvm_fs_ops_procfs;
}

/* --- devfs through the shared operations shape ---------------------------- */

/* The /dev row's name operations, the same refusals procfs's are and for the
 * same reason: the devices are generated objects (a pty pair above all), not
 * names a guest creates or destroys. Before the row had ops, a mkdir /dev/x
 * fell through to the host, which answered ENOENT for a name that - the guest
 * could see the directory - plainly existed; EPERM is what Linux's devtmpfs
 * says, and it names the truth.
 *
 * readlink says EINVAL for everything: no /dev name is a link yet, and a name
 * the row covers that is no link is exactly what Linux answers EINVAL to.
 * The descriptor and listing slots stay NULL for the reason the procfs table
 * gives - an open here generates or hands out a descriptor (guest_dev_device's
 * branch in openat), a stat needs the device numbers userland_dev_stat_path()
 * fills, and neither is a question this shape models. */

static bool devfs_fs_read_only(void* priv)
{
    (void)priv;
    return true;
}

static rvvm_fs_result_t devfs_fs_mkdir(void* priv, const char* rel, uint32_t mode)
{
    (void)priv; (void)rel; (void)mode;
    return RVVM_FS_EPERM;
}

static rvvm_fs_result_t devfs_fs_create_file(void* priv, const char* rel, uint32_t mode)
{
    (void)priv; (void)rel; (void)mode;
    return RVVM_FS_EPERM;
}

static rvvm_fs_result_t devfs_fs_unlink(void* priv, const char* rel, bool dir)
{
    (void)priv; (void)rel; (void)dir;
    return RVVM_FS_EPERM;
}

static rvvm_fs_result_t devfs_fs_rename(void* priv, const char* from, const char* to)
{
    (void)priv; (void)from; (void)to;
    return RVVM_FS_EPERM;
}

static rvvm_fs_result_t devfs_fs_link(void* priv, const char* from, const char* to)
{
    (void)priv; (void)from; (void)to;
    return RVVM_FS_EPERM;
}

static rvvm_fs_result_t devfs_fs_symlink(void* priv, const char* target, const char* rel)
{
    (void)priv; (void)target; (void)rel;
    return RVVM_FS_EPERM;
}

static rvvm_fs_result_t devfs_fs_truncate(void* priv, const char* rel, uint64_t size)
{
    (void)priv; (void)rel; (void)size;
    return RVVM_FS_EPERM;
}

static rvvm_fs_result_t devfs_fs_chmod(void* priv, const char* rel, uint32_t mode)
{
    (void)priv; (void)rel; (void)mode;
    return RVVM_FS_EPERM;
}

static rvvm_fs_result_t devfs_fs_touch(void* priv, const char* rel)
{
    (void)priv; (void)rel;
    return RVVM_FS_EPERM;
}

/* The /dev row's links are the /dev/fd family: /dev/fd itself, the three std
 * names, and the /dev/fd/N that go through the directory the first one points
 * at. They are the same magic link as /proc/self/fd (see dev_fd_alias), and the
 * descriptor questions behind them are answered by the proc layer - so this is a
 * translator and not a second implementation, and a second answer to "what does
 * this descriptor point at" is exactly what it avoids.
 *
 * Everything else under /dev is no link, which is EINVAL - what Linux answers
 * for a name that is not one. */
static rvvm_fs_result_t devfs_fs_readlink(void* priv, const char* rel,
                                          char* buf, size_t size)
{
    char           abs[UAPI_PATH_MAX];
    char           alias[UAPI_PATH_MAX];
    dev_fd_alias_t a;
    int            n;

    (void)priv;
    if (size == 0) {
        return RVVM_FS_EINVAL;
    }
    n = snprintf(abs, sizeof(abs), "%s%s", RVVM_DEV_MOUNT_POINT, rel);
    if (n < 0 || (size_t)n >= sizeof(abs)) {
        return RVVM_FS_EINVAL;
    }
    a = dev_fd_alias(alias, sizeof(alias), abs);
    if (a == DEV_FD_LINK) {
        /* The link name's own target, which is the /proc spelling verbatim. */
        size_t len = rvvm_strlen(alias);
        if (len > size - 1) {
            len = size - 1;
        }
        memcpy(buf, alias, len);
        buf[len] = '\0';
        return RVVM_FS_OK;
    }
    if (a == DEV_FD_THROUGH) {
        /* Same three words the proc link answers in, mapped the same way (see
         * procfs_fs_readlink): a length, EINVAL for a name that is no link,
         * ENOENT for one with no name to give. */
        rvvm_addr_t out = 0;
        int         rc  = userland_proc_readlink(alias, userland_current_pid(), buf, size, &out);
        if (rc == 1) {
            size_t len = (size_t)out;
            if (len >= size) {
                len = size - 1;
            }
            buf[len] = '\0';
            return RVVM_FS_OK;
        }
        if (rc == 2) {
            return RVVM_FS_ENOENT;
        }
        return RVVM_FS_EINVAL;
    }
    return RVVM_FS_EINVAL; /* no other /dev name is a link */
}

static const rvvm_fs_ops_t rvvm_fs_ops_devfs = {
    .name      = "devfs",
    .read_only = devfs_fs_read_only,
    .stat      = NULL, /* see userland_dev_stat_path() */
    .mkdir     = devfs_fs_mkdir,
    .create_file = devfs_fs_create_file,
    .unlink    = devfs_fs_unlink,
    .rename    = devfs_fs_rename,
    .link      = devfs_fs_link,
    .symlink   = devfs_fs_symlink,
    .readlink  = devfs_fs_readlink,
    .truncate  = devfs_fs_truncate,
    .chmod     = devfs_fs_chmod,
    .touch     = devfs_fs_touch,
};

static const rvvm_fs_ops_t* devfs_fs_ops(void)
{
    return &rvvm_fs_ops_devfs;
}

/* stat(2)/lstat(2) of a procfs path. False when @abs is not ours. */
static bool userland_proc_path_stat(const char* abs, uint32_t self_pid, bool follow,
                                    struct stat* st)
{
    rvvm_proc_path_t pp;
    if (!userland_proc_parse(abs, self_pid, &pp) || pp.kind == RVVM_PROC_NONE) {
        return false;
    }
    /* A pid that is not in the registry has no /proc entry: let the caller fall
     * through to the host, which reports the usual ENOENT. */
    if (pp.kind != RVVM_PROC_ROOT_DIR && pp.kind != RVVM_PROC_ROOT_FILE &&
        pp.kind != RVVM_PROC_SELF_LINK && pp.kind != RVVM_PROC_THREAD_SELF_LINK) {
        rvvm_process_t* p = userland_proc_find_family(uctx(), pp.pid, NULL);
        if (!p) {
            return false;
        }
        userland_proc_unref(p);
    }
    memset(st, 0, sizeof(*st));
    st->st_dev = (dev_t)RVVM_SHADOW_DEV;
    st->st_uid = (unsigned)uctx()->fake_uid;
    st->st_gid = (unsigned)uctx()->fake_gid;
    st->st_ino = (ino_t)userland_dev_ino(abs);

    switch (pp.kind) {
        case RVVM_PROC_ROOT_DIR:
        case RVVM_PROC_PID_DIR:
        case RVVM_PROC_PID_TASK_DIR:
        case RVVM_PROC_PID_TASK:
        case RVVM_PROC_PID_FD_DIR:
            st->st_mode  = S_IFDIR | 0555;
            st->st_nlink = 2;
            return true;
        case RVVM_PROC_PID_FD_LINK:
            if (!follow) {
                st->st_mode  = S_IFLNK | 0777;
                st->st_nlink = 1;
            } else {
                /* The target is a terminal or another device in every case this
                 * userland can name; a character device is the honest shape. */
                st->st_mode  = S_IFCHR | 0600;
                st->st_nlink = 1;
            }
            return true;
        case RVVM_PROC_SELF_LINK:
            if (!follow) {
                char num[16];
                st->st_mode  = S_IFLNK | 0777;
                st->st_nlink = 1;
                st->st_size  = (off_t)snprintf(num, sizeof(num), "%u", pp.pid);
            } else {
                st->st_mode  = S_IFDIR | 0555;
                st->st_nlink = 2;
            }
            return true;
        case RVVM_PROC_THREAD_SELF_LINK:
            if (!follow) {
                char num[32];
                /* Its target is "<tgid>/task/<tid>", the same spelling readlink
                 * reports, so the size a reader sees is that name's length. */
                st->st_mode  = S_IFLNK | 0777;
                st->st_nlink = 1;
                st->st_size  = (off_t)snprintf(num, sizeof(num), "%u/task/%u",
                                               pp.pid, pp.tid);
            } else {
                st->st_mode  = S_IFDIR | 0555;
                st->st_nlink = 2;
            }
            return true;
        case RVVM_PROC_ROOT_FILE:
        case RVVM_PROC_PID_FILE:
            st->st_mode  = S_IFREG | 0444;
            st->st_nlink = 1;
            return true;
        case RVVM_PROC_PID_LINK:
            if (!follow) {
                st->st_mode  = S_IFLNK | 0777;
                st->st_nlink = 1;
            } else if (!strcmp(pp.leaf, "exe")) {
                st->st_mode  = S_IFREG | 0555;
                st->st_nlink = 1;
            } else {
                st->st_mode  = S_IFDIR | 0555;
                st->st_nlink = 2;
            }
            return true;
        default:
            return false;
    }
}

/* The target of a /proc/<pid>/fd/<n> link: the terminal the descriptor answers,
 * or the device it rides on. A descriptor this userland serves itself can be
 * named exactly; something else gets the honest-enough /dev fallback. */
static const char* userland_proc_fd_link_target(uint32_t pid, uint32_t fd,
                                                char* buf, size_t size)
{
    rvvm_userland_t* home = NULL;
    rvvm_process_t*  proc = userland_proc_find_family(uctx(), pid, &home);
    int  hfd = (int)fd;
    bool console = false;
    if (proc && home && (int)fd < USERLAND_FD_TABLE_MAX && home->fds[fd].used) {
        hfd = home->fds[fd].fd;
        /* A console is an attach, not a descriptor: it is the same object
         * whatever number a dup() moved it to (see userland_fd_is_console), so
         * that - and not the slot number - is what its name is derived from. */
        console = home->fds[fd].backend == FD_BACKEND_CONSOLE;
    }
    /* A descriptor opened from a path knows its own name, and that is the answer
     * this link exists to give. Read it before the registry reference goes. */
    if (proc && home && (int)fd < USERLAND_FD_TABLE_MAX && home->fds[fd].used &&
        home->fds[fd].path) {
        RVVM_TRC(RVVM_TRC_FD, "fd_link pid=%u fd=%d -> %s", (unsigned)pid, fd,
                 home->fds[fd].path);
        size_t len = strlen(home->fds[fd].path);
        if (len >= size) {
            len = size - 1;   /* readlink() truncates, it does not fail */
        }
        memcpy(buf, home->fds[fd].path, len);
        buf[len] = '\0';
        if (proc) {
            userland_proc_unref(proc);
        }
        return buf;
    }
    if (proc) {
        userland_proc_unref(proc);
    }

    struct userland_pty* pty = NULL;
    bool master = false;
    int  dev = -1;
    if (userland_pty_by_fd(hfd, &pty, &master)) {
        snprintf(buf, size, "/dev/pts/%u", pty->index);
        return buf;
    }
    if (userland_dev_by_fd(hfd, &dev)) {
        return dev == DEV_CONSOLE ? "/dev/console" : "/dev/null";
    }
    if (userland_proc_is_fd(hfd)) {
        return "/proc";
    }
    /* A host descriptor carries no name in the table - only a number - so there
     * is nothing honest to answer with, and the old answer of "/dev/null" was
     * worse than none. This link exists to tell a process the name of a
     * descriptor it holds; apk reads it to learn where the file it just wrote
     * went, builds a destination from the answer, and then reports the failure
     * against that invented path rather than against the link that could not
     * answer. A caller handed ENOENT fails at the question.
     *
     * The console is the one object named here that is not a descriptor: it is
     * asked of the backend, so a console dup()ed onto 7 is the same terminal as
     * fd 1 and answers the same name. A nameless *host* descriptor that happens
     * to sit at 0/1/2 (a pipe a redirection left there) is now honestly
     * nameless rather than dressed up as the console. */
    if (console) {
        return "/dev/tty";
    }
    return NULL;
}

/* readlink(2) of a procfs link. See the header for the return convention. */
static int userland_proc_readlink(const char* abs, uint32_t self_pid, char* buffer,
                                  size_t size, rvvm_addr_t* out)
{
    rvvm_proc_path_t pp;
    if (!userland_proc_parse(abs, self_pid, &pp)) {
        return -1;
    }
    /* A pid that is not in the registry has no link to read. */
    if (pp.kind == RVVM_PROC_PID_LINK || pp.kind == RVVM_PROC_PID_FD_LINK) {
        rvvm_process_t* p = userland_proc_find_family(uctx(), pp.pid, NULL);
        if (!p) {
            return -1;
        }
        userland_proc_unref(p);
    }
    const char* target = NULL;
    char pidstr[16];
    char fdbuf[32];
    char taskbuf[40];

    if (pp.kind == RVVM_PROC_SELF_LINK) {
        snprintf(pidstr, sizeof(pidstr), "%u", pp.pid);
        target = pidstr;
    } else if (pp.kind == RVVM_PROC_THREAD_SELF_LINK) {
        /* Not the process: the *thread* asking. Linux spells the link
         * "<tgid>/task/<tid>", and that is what a reader has to be able to
         * follow - /proc/thread-self is a link into the task tree. */
        snprintf(taskbuf, sizeof(taskbuf), "%u/task/%u", pp.pid, pp.tid);
        target = taskbuf;
    } else if (pp.kind == RVVM_PROC_PID_FD_LINK) {
        target = userland_proc_fd_link_target(pp.pid, pp.fd, fdbuf, sizeof(fdbuf));
        if (!target) {
            /* Ours, and there is no name to give: either the number is not a
             * live descriptor or it is one this layer does not track by name.
             * Both are ENOENT to a caller, and neither may fall through to the
             * host - a host descriptor of the same number would answer, and
             * that answer describes the emulator, not the guest process. */
            return 2;
        }
    } else if (pp.kind == RVVM_PROC_PID_LINK) {
        if (!strcmp(pp.leaf, "cwd")) {
            target = uctx()->cwd;
        } else if (!strcmp(pp.leaf, "root")) {
            /* The root as this process sees it, which after a chroot(2) or a
             * root= is not "/" - and a program that reads /proc/self/root to
             * find out whether it has been jailed is asking exactly this. The
             * guest spelling, not the index's: the caller is inside the jail and
             * has no way to spell what is outside it. */
            target = uctx()->guest_root_path ? uctx()->guest_root_path : "/";
        } else if (!strcmp(pp.leaf, "exe")) {
            /* The guest's spelling of its own image. A host path here would be
             * a file the guest cannot open - zig derives its installation
             * directory from this link - so main_elf_path (the host path, kept
             * for the symbolizer) is only the fallback for a run that never had
             * a guest spelling to begin with. */
            target = uctx()->main_guest_path[0] ? uctx()->main_guest_path
                     : (uctx()->main_elf_path[0] ? uctx()->main_elf_path : "unknown");
        }
    }
    if (!target) {
        return 0;   /* ours, but not a symlink */
    }
    if (!buffer) {
        return 0;
    }
    size_t len = rvvm_strlen(target);
    if (len > size) {
        len = size;
    }
    memcpy(buffer, target, len);
    *out = (rvvm_addr_t)len;
    return 1;
}

/* Record what /proc/<pid>/{stat,status,cmdline} report about @proc: the image's
 * short name (the executable's basename, as Linux's TASK_COMM_LEN field), the
 * argv strings joined by NULs, and the process's start time. Called at launch
 * and at every successful execve(). @host_path is the host file the image came
 * from, @argv/@argc the guest's arguments - either may be used for the name. */
static void userland_proc_set_image(rvvm_process_t* proc, const char* host_path,
                                    int argc, char** argv)
{
    if (!proc) {
        return;
    }
    const char* name = (argc > 0 && argv && argv[0] && argv[0][0]) ? argv[0] : host_path;
    const char* base = name ? name : "?";
    for (const char* p = name; p && *p; ++p) {
        if (*p == '/' || *p == '\\') {
            base = p + 1;
        }
    }
    /* The comm field lives in parens with no escaping, so a space or ')' in the
     * name would break the stat line: replace both. */
    size_t ci = 0;
    for (; base[ci] && ci + 1 < sizeof(proc->comm); ci++) {
        char c = base[ci];
        proc->comm[ci] = (c == ')' || c == ' ' || c == '\t' || c == '\n') ? '_' : c;
    }
    proc->comm[ci] = 0;

    size_t off = 0;
    for (int i = 0; i < argc && argv && argv[i]; ++i) {
        size_t l = rvvm_strlen(argv[i]);
        if (off + l + 1 >= sizeof(proc->cmdline)) {
            break;
        }
        memcpy(proc->cmdline + off, argv[i], l);
        off += l;
        proc->cmdline[off++] = 0;
    }
    if (off == 0) {
        proc->cmdline[0] = 0;
        off = 1;
    }
    proc->cmdline_len = (uint16_t)off;
}

/* openat() on /dev/ptmx: a new pair, with the master as the descriptor the
 * guest gets back. -1 (with errno) when there is no pair left. */
static int userland_pty_open_master(void)
{
    int index = userland_pty_alloc();
    if (index < 0) {
        errno = EMFILE;
        return -1;
    }
    return userland_pty_master_fd((uint32_t)index);
}

/* openat() on /dev/pts/N: the slave of pair N. */
static int userland_pty_open_slave(uint32_t index)
{
    if (index >= USERLAND_PTY_MAX) {
        errno = ENOENT;
        return -1;
    }
    spin_lock(&userland_pty_lock);
    struct userland_pty* pty = userland_ptys[index];
    /* Refd while the table is held: the pair is freed the moment its last
     * descriptor goes, which cannot happen in between. */
    if (pty) {
        userland_pty_ref(pty, false);
    }
    spin_unlock(&userland_pty_lock);
    if (!pty) {
        errno = ENOENT;
        return -1;
    }
    if (pty->locked) {
        /* Still locked: Linux answers EIO here, which is what tells a caller it
         * forgot unlockpt(). */
        userland_pty_release(pty, true);
        errno = EIO;
        return -1;
    }
    return userland_pty_slave_fd(index);
}

/* Resize the guest's console and tell it so.
 *
 * The geometry belongs to the host (its own window or terminal), so it is the
 * host that calls this when its viewport changes. The grid the guest reads
 * through TIOCGWINSZ moves first, then SIGWINCH is delivered - a full-screen
 * program only re-lays itself out when it receives that signal.
 *
 * The signal goes to the terminal's foreground group, the same set ^C and ^Z
 * reach: a full-screen program is the child the shell put in the foreground,
 * and it is the one that has to re-lay itself out. The run root would hear it
 * and do nothing - which is what a resize used to do here, so `vi` never moved
 * until it happened to ask again. With no member of that group left the signal
 * is the caller's own, at its default disposition - "ignore" for SIGWINCH.
 *
 * A size the session already has is a no-op, signal included, which is what
 * makes this safe to call from a polling thread. So is a machine with no
 * session: there is no terminal to resize. */
PUBLIC void rvvm_user_tty_resize(rvvm_machine_t* machine, int rows, int cols)
{
    rvvm_userland_t* ctx = rvvm_userland_ctx(machine);
    int cur_rows = 0, cur_cols = 0;

    if (!ctx || !ctx->tty || rows < 1 || cols < 1) {
        return;
    }
    rvvm_tty_lock(ctx->tty);
    rvvm_tty_get_size(ctx->tty, &cur_rows, &cur_cols);
    rvvm_tty_unlock(ctx->tty);
    if (cur_rows == rows && cur_cols == cols) {
        return;
    }
    rvvm_tty_resize(ctx->tty, rows, cols);
    /* SIGWINCH's default disposition is "ignore", so a member with no handler is
     * simply left alone - which is why the result is not acted on here (unlike
     * SIGINT's, which terminates the run). */
    if (!userland_signal_group(ctx, userland_family_root(ctx)->tty_fg_pgid, UAPI_SIGWINCH)) {
        (void)userland_deliver_signal(ctx, UAPI_SIGWINCH);
    }
}

// Run the pending signal's handler on this vCPU: build the frame below the
// interrupted SP, point the context at the handler through the trampoline.
static void userland_siginject(rvvm_hart_t* cpu, rvvm_userland_t* ctx)
{
    // A handler already on the stack blocks the same signal: leave the
    // pending slot queued, it delivers when the handler returns.
    if (atomic_load_uint32(&ctx->sig_inflight)) {
        RVVM_TRC(RVVM_TRC_SIGNAL, "sig: %u stays queued, handler %u still on the stack",
                  atomic_load_uint32(&ctx->sig_pending),
                  atomic_load_uint32(&ctx->sig_inflight_sig));
        return;
    }
    uint32_t sig = atomic_swap_uint32(&ctx->sig_pending, 0);
    if (!sig || sig >= STATIC_ARRAY_SIZE(ctx->siga)) {
        return;
    }
    uint64_t handler = ctx->siga[sig].handler;
    if (handler == (uint64_t)SIG_DFL || handler == (uint64_t)SIG_IGN) {
        return;   // disposition changed behind our back; nothing to run
    }
    atomic_store_uint32(&ctx->sig_inflight, 1);
    atomic_store_uint32(&ctx->sig_inflight_sig, sig);

    struct vp_sigframe frame;
    frame.magic = VP_SIGFRAME_MAGIC;
    for (uint32_t r = 0; r < 31; ++r) {
        frame.regs[r] = rvvm_read_cpu_reg(cpu, RVVM_REGID_X0 + 1 + r);
    }
    frame.pc  = rvvm_read_cpu_reg(cpu, RVVM_REGID_PC);
    frame.sig = sig;
    frame.retcode[0] = 0x08B00893;  // li a7, 139
    frame.retcode[1] = 0x00000073;  // ecall

    uint64_t sp = rvvm_read_cpu_reg(cpu, RVVM_REGID_X0 + 2);
    uint64_t frame_addr = (sp - sizeof(frame)) & ~(uint64_t)0xF;
    /* SA_ONSTACK asks for the frame on the alternate stack. This is what makes
     * a handler for a broken stack runnable at all, and CPython's faulthandler
     * relies on it. Falling back to the interrupted stack when the registered
     * range is unusable is safer than refusing delivery. */
    if ((ctx->siga[sig].flags & UAPI_SA_ONSTACK) && ctx->altstack_sp &&
        ctx->altstack_size && !ctx->altstack_on &&
        !(ctx->altstack_flags & UAPI_SS_DISABLE)) {
        uint64_t alt_frame = (ctx->altstack_sp + ctx->altstack_size -
                              sizeof(frame)) & ~(uint64_t)0xF;
        if (alt_frame >= ctx->altstack_sp &&
            alt_frame + sizeof(frame) <= ctx->altstack_sp + ctx->altstack_size) {
            frame_addr    = alt_frame;
            ctx->altstack_on = true;
        }
    }
    struct vp_sigframe* host_frame = to_ptr_sz_wr(frame_addr, sizeof(frame));
    if (!host_frame) {
        // The stack is not in guest RAM (should not happen): drop the signal
        // rather than corrupting anything.
        rvvm_warn("Signal %u dropped: stack frame %llx outside guest RAM", sig, (long long)frame_addr);
        atomic_store_uint32(&ctx->sig_inflight, 0);
        atomic_store_uint32(&ctx->sig_inflight_sig, 0);
        return;
    }
    memcpy(host_frame, &frame, sizeof(frame));
    atomic_store_uint64(&ctx->sig_frame, frame_addr);

    /* SA_SIGINFO handlers take (sig, siginfo_t*, ucontext_t*). CPython's
     * faulthandler is one: handing it a stale a1/a2 from the interrupted code
     * made it dereference garbage and jump into an unmapped page. The block is
     * zeroed (si_code etc. read as SI_USER) and carries only si_signo; enough
     * for a handler that wants to know which signal fired. */
    uint64_t siginfo_addr = 0;
    uint64_t ucontext_addr = 0;
    if (ctx->siga[sig].flags & UAPI_SA_SIGINFO) {
        const uint64_t aux_size = 256;
        uint64_t aux_addr = (frame_addr - aux_size) & ~(uint64_t)0xF;
        uint8_t* aux = to_ptr_sz_wr(aux_addr, aux_size);
        if (aux) {
            memset(aux, 0, aux_size);
            write_uint32_le(aux, sig);   // si_signo
            siginfo_addr  = aux_addr;
            ucontext_addr = aux_addr + 128;
        }
    }
    RVVM_TRC(RVVM_TRC_SIGNAL, "sig: inject %u, handler %llx, frame %llx siginfo %llx",
              sig, (unsigned long long)handler, (unsigned long long)frame_addr,
              (unsigned long long)siginfo_addr);

    // Handler context: SP on the frame, the signal number as its first
    // argument, RA on the return trampoline.
    rvvm_write_cpu_reg(cpu, RVVM_REGID_X0 + 2,  frame_addr);
    rvvm_write_cpu_reg(cpu, RVVM_REGID_X0 + 10, sig);
    if (siginfo_addr) {
        rvvm_write_cpu_reg(cpu, RVVM_REGID_X0 + 11, siginfo_addr);
        rvvm_write_cpu_reg(cpu, RVVM_REGID_X0 + 12, ucontext_addr);
    }
    rvvm_write_cpu_reg(cpu, RVVM_REGID_X0 + 1,  frame_addr + sizeof(frame) - sizeof(frame.retcode));
    rvvm_write_cpu_reg(cpu, RVVM_REGID_PC,      handler);
}

// Pop the signal frame: restore the interrupted register file and PC. Called
// at the wrap-loop boundary, after rt_sigreturn flagged the return - the
// syscall's own a0/PC writeback has already happened and is overwritten here.
static void userland_sigrestore(rvvm_hart_t* cpu, rvvm_userland_t* ctx)
{
    uint64_t frame_addr = atomic_load_uint64(&ctx->sig_frame);
    struct vp_sigframe* frame = to_ptr_sz(frame_addr, sizeof(struct vp_sigframe));
    if (!frame || frame->magic != VP_SIGFRAME_MAGIC) {
        rvvm_warn("sigreturn: no signal frame at %llx", (long long)frame_addr);
        return;
    }
    for (uint32_t r = 0; r < 31; ++r) {
        rvvm_write_cpu_reg(cpu, RVVM_REGID_X0 + 1 + r, frame->regs[r]);
    }
    rvvm_write_cpu_reg(cpu, RVVM_REGID_PC, frame->pc);
    ctx->altstack_on = false;   // no frame on the alternate stack any more
    atomic_store_uint32(&ctx->sig_inflight, 0);
    atomic_store_uint32(&ctx->sig_inflight_sig, 0);
}

/*
 * TABLE 1 - which syscall arguments the kernel fills.
 *
 * This table lives here, next to the switch it describes, on purpose. The
 * classification it exists for cannot be done by reading the call sites: thirteen
 * of them are textually identical,
 *
 *     void* buf = a2 ? to_ptr_sz(a1, a2) : NULL;   // read()  -> the kernel fills it
 *     void* wbuf = a2 ? to_ptr_sz(a1, a2) : NULL;  // write() -> it is the source
 *
 * and a fourth differs only by a const (pwrite64). Whether one is a writer depends
 * on which syscall's argument it is, and that is not in the code. So the mapping
 * has to be derived from the kernel's calling convention, which means the ABI
 * knowledge has to sit where the dispatch is - otherwise it drifts, and it drifts
 * invisibly, because a checker reading a stale copy keeps reporting success.
 *
 * Format, so tools/axis_a_by_abi.ps1 can read it and a diff shows what changed:
 * name, then a TAB, then the 0-based argument indices the kernel fills. An empty
 * list means the syscall fills no buffer, which is most of them. A name ABSENT from
 * the table is unclassified, not clean: the completeness direction is the other
 * half of the check, and it is the half that finds a hole in this table rather than
 * a mistake in the code.
 *
 * Derived from the Linux syscall ABI, not from scanning this file. That
 * distinction is not pedantic: an earlier version of this table listed sendmmsg as
 * filling its msghdr array, because a scan of the call sites cannot tell
 * sendmsg(fd, msg*, flags) from sendmmsg(fd, msgvec*, vlen, flags) - and every
 * field of a sendmmsg msghdr is an input.
 *
 * The names here are the ones the dispatch's own case labels carry, not the
 * generic Linux spellings - it says statfs64 where the kernel header says
 * statfs, pselect6_time32 where the header says pselect6, newuname where the
 * header says uname. That is not cosmetic. An earlier version of this table used
 * the header spellings, and the completeness check below immediately showed every
 * dispatched syscall as unclassified, which in turn meant the soundness check was
 * comparing against nothing and reporting success. A checker that cannot fail is
 * worse than no checker, so the names have to be the dispatch's.
 *
 * Two entries are not a plain index list, and both are called out again where they
 * are implemented:
 *
 *   ioctl       index 2, but only for the request codes that fill it - a second
 *               closed set inside this one. See to_ptr_ioctl().
 *   sendmsg     index 1 is a guest msghdr that is READ. The buffers that get
 *   recvmsg     filled are the ones its name and control fields point at, and
 *               those are translated in rvvm_msghdr_from_guest(). The msghdr
 *               itself is never written back.
 *
 * Confirmed readers, listed so their empty entry is deliberate rather than an
 * omission: write, pwrite64, setsockopt, sendmmsg, setgroups, shmctl, shmat (its
 * second argument is a key value, not a buffer), shmdt, memfd_create, prctl, futex
 * (its uaddr is read and compared, and the waiter list is host-side), and every
 * timespec used as an input.
 */
static const char* const syscalls_filling_guest_memory[] = {
    /* fills a buffer */
    "read\t1", "pread64\t1", "readv\t1", "recvfrom\t1,4,5",
    "recvmsg\t1", "sendmsg\t1", "epoll_pwait\t1", "ppoll_time32\t0",
    "pselect6_time32\t0", "sendfile64\t2", "getdents64\t1", "readlinkat\t2",
    "getcwd\t0", "clock_gettime\t1", "clock_getres\t1", "gettimeofday\t0,1",
    "times\t0", "sysinfo\t0", "newuname\t0", "statfs64\t1", "fstatfs64\t1",
    "newfstatat\t2", "newfstat\t1", "getrusage\t1", "getgroups\t1",
    "sched_getaffinity\t2", "sched_getparam\t1", "setitimer\t2",
    "rt_sigaction\t2", "rt_sigprocmask\t2", "rt_sigtimedwait_time32\t1",
    "getsockopt\t3,4", "getsockname\t1,2", "getpeername\t1,2", "accept\t1,2",
    "accept4\t1,2", "prlimit64\t3", "wait4\t1,3", "getrandom\t0", "statx\t4",
    "ioctl\t2", "capget\t1", "pipe2\t0", "socketpair\t3",
    "getresuid\t0,1,2", "getresgid\t0,1,2", "clone\t2,4",
    /*
     * Fills nothing - present so the check can tell "classified" from "absent".
     * The ones that do touch guest pointers are named here with the reason,
     * because "unclassified" in the check's output is only actionable if the
     * reader knows which of the 90 it has to think about: the other ~70 have no
     * to_ptr*() at all and are settled by construction.
     *
     *   epoll_ctl      a1 is the event being registered: a source
     *   sendto         buf and dest_addr are both sources
     *   bind           the sockaddr is a source
     *   connect        the sockaddr is a source
     *   shmat          the second argument is a key value, not a buffer
     *   memfd_create   the name is a source
     *   set_tid_address  returns the tid in a0, writes nothing
     *   riscv_flush_icache  addr and len are values, not a buffer
     *   mknodat, mkdirat, unlinkat, symlinkat, linkat, renameat2, fchmodat,
     *   fchownat, faccessat, faccessat2, chdir, chroot, truncate64, mount,
     *   umount2, openat   paths are sources
     *   write, writev, pwrite64   the buffer is the source
     *   nanosleep, clock_nanosleep   the timespec is an input
     */
    "getpid\t", "gettid\t", "sched_getscheduler\t", "setgroups\t",
    "setsockopt\t", "sendmmsg\t", "shmctl\t", "shmdt\t", "fcntl64\t",
    "capset\t", "prctl\t", "futex\t", "brk\t", "mremap\t", "riscv_hwprobe\t",
    "epoll_ctl\t", "sendto\t", "bind\t", "connect\t", "shmat\t", "memfd_create\t",
    "set_tid_address\t", "riscv_flush_icache\t", "mknodat\t", "mkdirat\t",
    "unlinkat\t", "symlinkat\t", "linkat\t", "renameat2\t", "fchmodat\t",
    "fchownat\t", "faccessat\t", "faccessat2\t", "chdir\t", "chroot\t",
    "truncate64\t", "mount\t", "umount2\t", "openat\t", "write\t", "writev\t",
    "pwrite64\t", "nanosleep\t", "clock_nanosleep\t",
    NULL
};

static void* rvvm_user_thread_wrap(void* arg)
{
    rvvm_user_thread_t* thread = arg;
    rvvm_hart_t* cpu = thread->cpu;
    bool running = true;

    current_user_hart = cpu;
    current_user_thread = thread;
    // Bind this guest thread to its instance context (see uctx())
    tls_userland = rvvm_userland_ctx(cpu->machine);
    /* Trace lines from here on carry this thread's [pid:tid] (see utils.h) */
    rvvm_trace_set_id_fn(userland_trace_ids);

    userland_thread_register(thread);

    char path_buf[UAPI_PATH_MAX] = {0};
    char path_buf1[UAPI_PATH_MAX] = {0};

    /* The tid and the pointer to the process this thread belongs to are set where
     * the thread is created (jump_start, clone, fork): the id is guest-visible
     * (gettid, and the value clone returns), so whoever creates a thread has to
     * know it before the thread can run. */

    while (running) {
        if (atomic_load_uint32(&thread->finished)) {
            // Userland is shutting down - leave the run loop cleanly
            break;
        }
        // Suspended by the host (rvvm_user_suspend): park here until resume
        userland_park_if_suspended(thread);
        if (atomic_load_uint32(&thread->finished)) {
            // Shutdown raced the suspend - do not re-enter the guest to unwind
            break;
        }
        // Stopped by job control (^Z, SIGTSTP/SIGSTOP): park here until SIGCONT
        userland_park_if_stopped(thread);
        if (atomic_load_uint32(&thread->finished)) {
            // Shutdown raced the stop - do not re-enter the guest to unwind
            break;
        }
        // Signal delivery, at a clean instruction boundary: the register file
        // is committed to the hart between interpreter rounds, so building a
        // frame and pointing PC at the handler is safe here.
        if (atomic_load_uint32(&uctx()->sig_pending)) {
            userland_siginject(cpu, uctx());
        }
        if (atomic_load_uint32(&uctx()->sig_return)) {
            atomic_store_uint32(&uctx()->sig_return, 0);
            userland_sigrestore(cpu, uctx());
        }
        rvvm_addr_t cause = rvvm_run_user_thread(cpu);
        if (atomic_load_uint32(&thread->finished)) {
            /*
             * A stop/exit request kicked this vCPU out of the interpreter (see
             * userland_process_exit(): every thread is marked finished and
             * queued for a hart pause). As with the suspend case below, the
             * cause we got back describes whatever state the hart was in when
             * it was interrupted, not a fresh trap - and the guest registers
             * (a0 in particular, which SYS_ANDROID_CALL aliases as both its
             * sub-command input and its return value) may hold leftovers from
             * the previous dispatch. Dispatching that would execute a phantom
             * syscall with a garbage number. Nothing observable is lost by
             * dropping it: the process is being torn down, so no guest can
             * read the result. Unwind instead of handling the trap.
             */
            break;
        }
        if (atomic_load_uint32(&uctx()->userland_suspend)) {
            /*
             * A suspend request kicked this vCPU out of the interpreter. The
             * value we got back describes whatever trapped last, not a fresh
             * trap, so it must not be interpreted as a syscall. Dropping it
             * loses nothing: the vCPU was not advanced, so on resume it
             * re-enters at the same PC and the trap (if any) reoccurs.
             */
            continue;
        }
        if (atomic_load_uint32(&uctx()->userland_stop_req)) {
            /* A job-control stop kicked it out, for the same reason and with the
             * same conclusion: drop the stale trap description and park above.
             * SIGCONT clears the word and the vCPU re-enters at the same PC. */
            continue;
        }
        if (cause == 8) {
            // Handle syscall trap
            rvvm_addr_t a0 = rvvm_read_cpu_reg(cpu, RVVM_REGID_X0 + 10);
            rvvm_addr_t a1 = rvvm_read_cpu_reg(cpu, RVVM_REGID_X0 + 11);
            rvvm_addr_t a2 = rvvm_read_cpu_reg(cpu, RVVM_REGID_X0 + 12);
            rvvm_addr_t a3 = rvvm_read_cpu_reg(cpu, RVVM_REGID_X0 + 13);
            rvvm_addr_t a4 = rvvm_read_cpu_reg(cpu, RVVM_REGID_X0 + 14);
            rvvm_addr_t a5 = rvvm_read_cpu_reg(cpu, RVVM_REGID_X0 + 15);
            rvvm_addr_t a7 = rvvm_read_cpu_reg(cpu, RVVM_REGID_X0 + 17);
            /* Set by execve() when it replaced the process image: the hart is
             * already at the new entry point then, so the generic return path
             * below (write a0, advance PC past the ecall) must be skipped. */
            bool exec_retarget = false;
            tls_cur_syscall = a7;
            switch (a7) {
                case 17: { // getcwd
                    rvvm_info("sys_getcwd(%lx, %lx)", a0, a1);
                    char* buf = to_ptr_sz_wr(a0, a1);
                    a0 = buf ? rvvm_sys_getcwd(buf, a1) : (rvvm_addr_t)-UAPI_EFAULT;
                    break;
                }
#ifdef __linux__
                case 19: // eventfd2
                    rvvm_info("sys_eventfd2(%lx, %lx)", a0, a1);
                    a0 = errno_ret(eventfd(a0, a1));
                    if ((int64_t)a0 >= 0) {
                        int gfd = userland_fd_add(uctx(), (int)a0, (a1 & UAPI_EFD_CLOEXEC) != 0);
                        if (gfd < 0) {
                            a0 = -UAPI_EMFILE;
                        } else {
                            a0 = (rvvm_addr_t)gfd;
                            userland_fd_set_flags(uctx(), gfd,
                                                  UAPI_O_RDWR | ((a1 & UAPI_EFD_NONBLOCK)
                                                                 ? UAPI_O_NONBLOCK : 0));
                        }
                    }
                    break;
#else
                case 19: // eventfd2
                    /* No eventfd on this host, so the counter is ours (see the
                     * eventfd section): same syscall, same semantics, a number
                     * range this layer answers for. */
                    rvvm_info("sys_eventfd2(%lx, %lx)", a0, a1);
                    a0 = rvvm_sys_eventfd2((uint32_t)a0, (int32_t)a1);
                    break;
#endif
#if defined(__linux__) || defined(_WIN32)
                case 20: { // epoll_create1
                    rvvm_info("sys_epoll_create1(%lx)", a0);
                    int flags = (int)a0;
                    a0 = errno_ret(epoll_create1(flags));
                    if ((int64_t)a0 >= 0) {
                        int gfd = userland_fd_add(uctx(), (int)a0, (flags & UAPI_EPOLL_CLOEXEC) != 0);
                        if (gfd < 0) {
                            a0 = -UAPI_EMFILE;
                        } else {
                            a0 = (rvvm_addr_t)gfd;
                            /* An epoll instance is read and written alike, and has
                             * no non-blocking mode of its own. */
                            userland_fd_set_flags(uctx(), gfd, UAPI_O_RDWR);
                        }
                    }
                    break;
                }
                case 21: { // epoll_ctl
                    // Host (x86-64) epoll_event is packed (12 bytes) while
                    // RISC-V UAPI one is naturally aligned (16 bytes) - convert
                    rvvm_info("sys_epoll_ctl(%lx, %lx, %lx, %lx)", a0, a1, a2, a3);
                    struct epoll_event host_ev;
                    struct epoll_event* host_ev_ptr = NULL;
                    if (a3) {
                        const struct uapi_epoll_event* guest_ev = to_ptr_sz(a3, sizeof(*guest_ev));
                        if (!guest_ev) {
                            a0 = -UAPI_EFAULT;
                            break;
                        }
                        host_ev.events = guest_ev->event;
                        host_ev.data.u64 = guest_ev->data.u64;
                        host_ev_ptr = &host_ev;
                    }
                    /* Both descriptors are the guest's numbers: the epoll fd and
                     * the one being added to it. */
                    a0 = errno_ret(epoll_ctl(userland_fd_host(uctx(), (int)a0), a1,
                                             userland_fd_host(uctx(), (int)a2), host_ev_ptr));
                    break;
                }
                case 22: { // epoll_pwait (sigmask ignored)
                    rvvm_info("sys_epoll_pwait(%lx, %lx, %lx, %lx, %lx, %lx)", a0, a1, a2, a3, a4, a5);
                    if (!a1 && a2) {
                        // A NULL event buffer is refused up front, like the kernel
                        a0 = -UAPI_EFAULT;
                        break;
                    }
                    struct epoll_event stack_evs[128];
                    struct epoll_event* host_evs = stack_evs;
                    size_t maxev = a2 > 128 ? 128 : a2;
                    if (a2 > 128) {
                        host_evs = malloc(a2 * sizeof(struct epoll_event));
                        if (!host_evs) {
                            a0 = -UAPI_ENOMEM;
                            break;
                        }
                        maxev = a2;
                    }
                    a0 = errno_ret(epoll_wait(userland_fd_host(uctx(), (int)a0), host_evs, maxev, a3));
                    if ((ssize_t)a0 > 0 && a1) {
                        struct uapi_epoll_event* guest_evs =
                            to_ptr_sz_wr(a1, (size_t)a0 * sizeof(struct uapi_epoll_event));
                        if (guest_evs) {
                            for (size_t i = 0; i < (size_t)a0; i++) {
                                guest_evs[i].event = host_evs[i].events;
                                guest_evs[i].data.u64 = host_evs[i].data.u64;
                            }
                        } else {
                            a0 = -UAPI_EFAULT;
                        }
                    }
                    if (host_evs != stack_evs) free(host_evs);
                    break;
                }
#endif
                case 23: { // dup
                    rvvm_info("sys_dup(%ld)", a0);
                    /* What the slot says, and what the descriptor resolves to,
                     * are two different questions and dup() acts on the second
                     * while the trace above reports the first. When they
                     * disagree the copy reaches the wrong object entirely, and
                     * the symptom is a program dup()ing a descriptor and getting
                     * back a pty - so say both, every time. */
                    {
                        int      src = (int)a0;
                        bool     tracked = userland_fd_tracked(uctx(), src);
                        unsigned backend  = tracked ? (unsigned)uctx()->fds[src].backend : 0xffffffffu;
                        int      slot_fd  = tracked ? uctx()->fds[src].fd : -1;
                        RVVM_TRC(RVVM_TRC_FD,
                                  "dup: fd=%d tracked=%d backend=%u slot_fd=%d "
                                  "resolved=%d gen=%llu",
                                  src, (int)tracked, backend, slot_fd,
                                  userland_fd_host(uctx(), src),
                                  tracked ? (unsigned long long)uctx()->fds[src].anchor_gen : 0ull);
                    }
                    /* A descriptor of ours (a console, a pty end) has no host fd to
                     * copy: the copy is another reference to the same object. A
                     * console is the case that matters - its host number is the
                     * host's own stdout, and a dup() of that would hand the guest
                     * a second name for it instead of a second console. */
                    int own = userland_own_fd_dup(uctx(), (int)a0,
                                                  userland_fd_host(uctx(), (int)a0), 0, false);
                    RVVM_TRC(RVVM_TRC_FD, "dup: own_fd_dup -> %d", own);
                    if (own != -2) {
                        a0 = own >= 0 ? (rvvm_addr_t)own : (rvvm_addr_t)-UAPI_EMFILE;
                        break;
                    }
                    /* The copy is the host's to make; the number the guest sees
                     * is this table's, because the host's number for the copy
                     * means nothing here - it may already be one of the guest's
                     * own descriptors, or another guest process's. */
                    int host_new;
                    spin_lock(&crt_lock);
                    host_new = dup(userland_fd_host(uctx(), (int)a0));
                    spin_unlock(&crt_lock);
                    if (host_new < 0) {
                        a0 = errno_ret(-1);
                        break;
                    }
                    int guest_new = userland_fd_dup(uctx(), (int)a0, host_new, 0, false);
                    /* No slot left (the table is full): the host's number goes
                     * through untracked, which is what an untracked fd means. */
                    a0 = (rvvm_addr_t)(guest_new >= 0 ? guest_new : host_new);
                    break;
                }
                case 24: { // dup3
                    rvvm_info("sys_dup3(%ld, %ld, %lx)", a0, a1, a2);
                    int oldfd = (int)a0;
                    int newfd = (int)a1;
                    if (oldfd < 0 || newfd < 0 || newfd >= USERLAND_FD_TABLE_MAX) {
                        a0 = -UAPI_EBADF;
                        break;
                    }
                    if (oldfd == newfd) {
                        /* dup2(2) with oldfd == newfd validates oldfd and hands
                         * it back - it is not a close-then-copy. */
                        if (userland_fd_tracked(uctx(), oldfd)) {
                            a0 = newfd;
                        } else {
                            a0 = errno_ret(fcntl(oldfd, F_GETFD)) >= 0
                                 ? (rvvm_addr_t)newfd : (rvvm_addr_t)errno_ret(-1);
                        }
                        break;
                    }
                    int host_old = userland_fd_host(uctx(), oldfd);

                    if (memfs_fd_number(host_old)) {
                        /* A tmpfs descriptor: the copy is a slot of its own on the
                         * same inode, one more pin and one more storage reference,
                         * so closing either number cannot free the other. Copying
                         * the number, as the generic own-fd path below does, would
                         * put two guest fds on one slot and a close of one would
                         * leave the other naming nothing. */
                        rvvm_memfs_fd_t* sd = memfs_fd_lookup(uctx(), host_old);
                        uint32_t         keep_flags = uctx()->fds[oldfd].flags;
                        userland_fd_close(uctx(), newfd);
                        if (sd) {
                            rvvm_memfs_fd_t* nd = memfs_fd_alloc(uctx());
                            if (nd) {
                                int           num = nd->fd;
                                rvvm_memfs_t* fs  = rvvm_memfs_ref(sd->fs);
                                if (rvvm_memfs_pin(fs, sd->ino) == RVVM_MEMFS_OK) {
                                    memset(nd, 0, sizeof(*nd));
                                    nd->fd    = num;
                                    nd->fs    = fs;
                                    nd->ino   = sd->ino;
                                    nd->off   = sd->off;
                                    nd->pos   = sd->pos;
                                    nd->kind  = sd->kind;
                                    userland_fds_write(uctx(), newfd, true, nd->fd,
                                                       (a2 & UAPI_O_CLOEXEC) != 0,
                                                       FD_BACKEND_SIM, keep_flags, "dup3_memfs");
                                    userland_fd_set_path(uctx(), newfd, uctx()->fds[oldfd].path);
                                    a0 = newfd;
                                    break;
                                }
                                rvvm_memfs_free(fs);
                                memset(nd, 0, sizeof(*nd));
                            }
                        }
                        a0 = -UAPI_EMFILE;
                        break;
                    }

                    /* A descriptor this userland owns - a console attach above all,
                     * whose number behind it is the host's own stdout - has no host
                     * fd to duplicate: the copy is another reference to the same
                     * object. The reference is taken before whatever sat on @newfd is
                     * released, so the object cannot go away in between.
                     *
                     * The console answers to what the slot is, not to the number
                     * behind it: dup2(1, 7) hands back a console, and dup2(file, 1)
                     * replaces the console with the file. That is the whole
                     * distinction, and reading it off the host number - which is
                     * what dup()ing it would do - is what used to copy the host's
                     * own stdout instead of the guest's descriptor. */
                    if (userland_fd_is_console(uctx(), oldfd) ||
                        userland_sim_fd(host_old)) {
                        struct userland_pty* pty = NULL;
                        bool master = false;
                        int  dev = -1;
                        if (userland_pty_by_fd(host_old, &pty, &master)) {
                            userland_pty_ref(pty, master);
                        }
                        (void)dev;   // a /dev entry is the number itself
                        int keep_flags = uctx()->fds[oldfd].flags;
                        rvvm_fd_backend_t keep_be = uctx()->fds[oldfd].backend;
                        userland_fd_close(uctx(), newfd);
                        userland_fds_write(uctx(), newfd, true, host_old,
                                           (a2 & UAPI_O_CLOEXEC) != 0,
                                           keep_be, keep_flags, "dup3_own");
                        userland_fd_set_path(uctx(), newfd, uctx()->fds[oldfd].path);
                        a0 = newfd;
                        break;
                    }
                    /* The copy is made first: a failing dup2(2) must leave
                     * whatever sits on @newfd alone. A socket is duplicated by
                     * the socket layer, which makes a second handle on the same
                     * connection at a fresh anchor - a plain dup() here would
                     * copy the "NUL" device the anchor rides on and leave the
                     * new number pointing at nothing. */
                    int host_new = win_socket_is_fd(host_old) ? win_socket_dup(host_old)
                                                              : dup(host_old);
                    if (host_new < 0) {
                        a0 = errno_ret(-1);
                        break;
                    }
                    /* Whatever sat on @newfd is gone: the table owns its host
                     * fd and closes it, the host fd it did not know about (the
                     * console, say) stays behind - the guest gave up its
                     * number, and the copy takes the slot. */
                    userland_fd_close(uctx(), newfd);
                    userland_fd_install(uctx(), newfd, host_new, (a2 & UAPI_O_CLOEXEC) != 0);
                    userland_fd_set_flags(uctx(), newfd, userland_fd_flags(uctx(), oldfd));
                    /* The copy reaches the same file, so it carries the same name.
                     * dup2 is how a shell puts a redirect on a number it was given
                     * - `exec 9<file` - so a name that stopped here would be
                     * missing from exactly the descriptor a process most wants to
                     * ask /proc/self/fd about. */
                    userland_fd_set_path(uctx(), newfd, uctx()->fds[oldfd].path);
                    a0 = newfd;
                    break;
                }
                case 25: { // fcntl64
                    rvvm_info("sys_fcntl64(%ld, %lx, %lx)", a0, a1, a2);
                    int      guest_fd    = (int)a0;
                    uint32_t guest_flags = userland_fd_flags(uctx(), guest_fd);
                    int      fcntl_host  = userland_fd_host(uctx(), guest_fd);
                    /* FD_CLOEXEC lives in the table, so the F_GETFD/F_SETFD
                     * commands are answered from it; F_DUPFD and
                     * F_DUPFD_CLOEXEC make the host hand out another fd, which
                     * is filed as a slot of its own.
                     *
                     * Only a tracked descriptor is answered here: an untracked
                     * one (never opened through the table, or already gone) has
                     * to reach the host, which is what reports EBADF for a
                     * descriptor this execve() just closed. */
                    if (a1 == UAPI_F_GETFD && userland_fd_tracked(uctx(), guest_fd)) {
                        a0 = userland_fd_get_cloexec(uctx(), guest_fd) ? UAPI_FD_CLOEXEC : 0;
                        break;
                    }
                    if (a1 == UAPI_F_SETFD && userland_fd_tracked(uctx(), guest_fd)) {
                        userland_fd_set_cloexec(uctx(), guest_fd, (a2 & UAPI_FD_CLOEXEC) != 0);
                        a0 = 0;
                        break;
                    }
                    /* F_GETFL / F_SETFL: the guest's own flag word, which the
                     * table keeps - that is what survives a dup(), a fork() and
                     * the descriptors this userland serves itself, and it is
                     * where the read path reads O_NONBLOCK from for those. */
                    if (a1 == UAPI_F_GETFL && userland_fd_tracked(uctx(), guest_fd)) {
                        a0 = guest_flags;
                        break;
                    }
                    if (a1 == UAPI_F_SETFL && userland_fd_tracked(uctx(), guest_fd)) {
                        userland_fd_set_flags(uctx(), guest_fd,
                                              (guest_flags & ~UAPI_SETFL_MASK) |
                                              ((uint32_t)a2 & UAPI_SETFL_MASK));
                        if (userland_eventfd_is_fd(uctx()->fds[guest_fd].fd)) {
                            /* An eventfd's blocking behaviour is decided by this
                             * layer, so the object is told as well as the slot. */
                            userland_eventfd_set_nonblock(uctx()->fds[guest_fd].fd,
                                                          (a2 & UAPI_O_NONBLOCK) != 0);
                        }
                        if (userland_fd_serves_own(uctx(), guest_fd)) {
                            /* A pty end, a /dev entry, the console, an eventfd,
                             * or a socket anchor: this side is the one that
                             * reads it, so the table has just said everything
                             * there is to say about the guest's flags. */
                            if (win_socket_is_fd(uctx()->fds[guest_fd].fd)) {
                                /* An anchor cannot be steered by host fcntl(),
                                 * so its non-blocking state has its own call. */
                                win_socket_set_nonblock(uctx()->fds[guest_fd].fd,
                                                        (a2 & UAPI_O_NONBLOCK) != 0);
                            }
                            a0 = 0;
                            break;
                        }
                        /* A host descriptor is also told, because its reads are
                         * the host's and only the host can make them refuse to
                         * park on an empty pipe (see posix_shim.c). */
                    }
                    if (a1 == UAPI_F_DUPFD || a1 == UAPI_F_DUPFD_CLOEXEC) {
                        /* A descriptor of ours again: the copy is a reference,
                         * not a host dup. */
                        int own = userland_own_fd_dup(uctx(), guest_fd, fcntl_host, (int)a2,
                                                      a1 == UAPI_F_DUPFD_CLOEXEC);
                        if (own != -2) {
                            a0 = own >= 0 ? (rvvm_addr_t)own : (rvvm_addr_t)-UAPI_EMFILE;
                            break;
                        }
                    }
                    if (a1 == UAPI_F_GETLK || a1 == UAPI_F_SETLK ||
                        a1 == UAPI_F_SETLKW) {
                        /* Emulator-owned record locks (SQLite). The guest
                         * pointer is not a host pointer, and host locks would
                         * be per host process, not per guest process. */
                        a0 = rvvm_sys_fcntl_lock(uctx(), guest_fd,
                                                 (unsigned long)a1, a2);
                        break;
                    }
                    a0 = errno_ret(fcntl(fcntl_host, a1, a2));
                    if ((int64_t)a0 >= 0 && (a1 == UAPI_F_DUPFD || a1 == UAPI_F_DUPFD_CLOEXEC)) {
                        /* The host picked a number at or above @a2 of its own;
                         * the guest gets a slot of its own, also at or above
                         * @a2, which is what F_DUPFD asks for. */
                        int guest_new = userland_fd_dup(uctx(), guest_fd, (int)a0, (int)a2,
                                                        a1 == UAPI_F_DUPFD_CLOEXEC);
                        if (guest_new >= 0) {
                            a0 = guest_new;
                        }
                    }
                    break;
                }
                case 29: { // ioctl
                    // TODO: I sure hope not many ioctl() interfaces need struct conversion...
                    /* The kernel takes the request as unsigned int: a guest libc
                     * passes it as int, so a request with the high bit set
                     * (musl's TIOCGPTN, 0x80045430) arrives sign-extended in a1
                     * and would never match its case label. Truncate first. */
                    uint32_t req = (uint32_t)a1;
                    rvvm_info("sys_ioctl(%ld, %x, %lx)", (long)a0, req, (unsigned long)a2);
                    /* The console is answered by the core, on whatever number it
                     * is: a dup2() onto that number put a real descriptor there
                     * and the termios probes are not for it. Only while it is
                     * served as a terminal, though - an unserved console is a
                     * plain pipe and answers ENOTTY like any other pipe. */
                    if (userland_console_is_terminal(uctx()) &&
                        userland_fd_is_console(uctx(), (int)a0)) {
                        // Served as a terminal: answer the termios probes guest
                        // libc makes for isatty() itself rather than forwarding
                        // them to the host fd. fd 0 is included because it is
                        // the same console, only the input half.
                        a0 = user_tty_ioctl(req, a2 ? to_ptr_ioctl(a2, a1) : NULL,
                                            (int32_t)(thread->proc ? thread->proc->pid : 0));
                        break;
                    }
                    {
                        int hfd = userland_fd_host(uctx(), (int)a0);
                        struct userland_pty* pty = NULL;
                        bool master = false;
                        int idev = -1;
                        if (userland_pty_by_fd(hfd, &pty, &master)) {
                            a0 = (rvvm_addr_t)userland_pty_ioctl(pty, master, req, a2 ? to_ptr_ioctl(a2, a1) : NULL,
                                                                 thread);
                        } else if (userland_dev_by_fd(hfd, &idev) && idev == DEV_CONSOLE) {
                            /* /dev/console or /dev/ttyN: the termios and window
                             * size of the run's session, exactly as for an
                             * untracked fd 0/1/2 above. getty asks for both
                             * before it reads a login name. */
                            a0 = user_tty_ioctl(req, a2 ? to_ptr_ioctl(a2, a1) : NULL,
                                                (int32_t)(thread->proc ? thread->proc->pid : 0));
                        } else {
                            a0 = errno_ret(ioctl(hfd, req, a2));
                        }
                    }
                    break;
                }
                case 32: // flock
                    rvvm_info("sys_flock(%ld, %lx)", a0, a1);
                    a0 = errno_ret(flock(userland_fd_host(uctx(), (int)a0), a1));
                    break;
                case 33: // mknodat
                    rvvm_info("sys_mknodat(%ld, %s, %lx, %lx)", a0, to_str(a1), a2, a3);
                    /* A dirfd is a descriptor like any other: the guest's number
                     * goes to the table before the host sees it. Creating a node
                     * does not follow the path's last component. */
                    a0 = errno_ret(mknodat(userland_fd_host(uctx(), (int)a0),
                                           wrap_guest_path_ex(path_buf, (int)a0, to_str(a1), false),
                                           guest_create_mode(a2), a3));
                    break;
                case 34: { // mkdirat
                    char          mk_abs[UAPI_PATH_MAX];
                    rvvm_fs_t     mk_view;
                    rvvm_memfs_t* mk_ref = NULL;
                    char          mk_rel[RVVM_MEMFS_PATH_MAX];
                    const char*   mpath;
                    uint32_t      mmode;
                    rvvm_info("sys_mkdirat(%ld, %s, %lx)", a0, to_str(a1), a2);
                    if (guest_path_abs_of((int)a0, to_str(a1), mk_abs, sizeof(mk_abs)) &&
                        mount_fs_for(&mk_view, &mk_ref, mk_rel, sizeof(mk_rel), mk_abs)) {
                        /* A tmpfs: the directory is made in the storage the mount
                         * owns, which is the only place it can be seen. */
                        a0 = -(rvvm_addr_t)rvvm_fs_errno(
                                 rvvm_fs_mkdir(&mk_view, mk_rel, guest_create_mode(a2)));
                        rvvm_memfs_free(mk_ref);
                        break;
                    }
                    mpath = wrap_guest_path_ex(path_buf, (int)a0, to_str(a1), false);
                    mmode = guest_create_mode(a2);
                    a0 = errno_ret(mkdirat(userland_fd_host(uctx(), (int)a0), mpath, mmode));
                    if ((int64_t)a0 >= 0) {
                        /* Same reason as openat: the host keeps no mode, so the
                         * one the guest asked for is remembered against the
                         * path. */
                        mode_override_record_path(mpath, mmode, true);
                    }
                    break;
                }
                case 35: { // unlinkat (guest rmdir is the same call with AT_REMOVEDIR)
                    char          unlink_abs[UAPI_PATH_MAX];
                    rvvm_fs_t     rm_view;
                    rvvm_memfs_t* rm_ref = NULL;
                    char          rm_rel[RVVM_MEMFS_PATH_MAX];
                    bool          have_unlink_abs = false;
                    int           unlink_ret;
                    rvvm_info("sys_unlinkat(%ld, %s, %lx)", a0, to_str(a1), a2);
                    if (to_str(a1) && (to_str(a1)[0] == '/' || (int)a0 == UAPI_AT_FDCWD)) {
                        have_unlink_abs = guest_path_absolutize(unlink_abs, sizeof(unlink_abs), to_str(a1));
                    }
                    if (have_unlink_abs &&
                        mount_fs_for(&rm_view, &rm_ref, rm_rel, sizeof(rm_rel), unlink_abs)) {
                        /* A tmpfs: one name goes, and the inode with it only if
                         * that was the last name. AT_REMOVEDIR is the guest's
                         * rmdir, and the module refuses it for a file. */
                        a0 = -(rvvm_addr_t)rvvm_fs_errno(
                                 rvvm_fs_unlink(&rm_view, rm_rel,
                                                (a2 & RVVM_UAPI_AT_REMOVEDIR) != 0));
                        rvvm_memfs_free(rm_ref);
                        break;
                    }
                    unlink_ret = unlinkat(userland_fd_host(uctx(), (int)a0),
                                          wrap_guest_path_ex(path_buf, (int)a0, to_str(a1), false), a2);
                    a0 = errno_ret(unlink_ret);
                    if (have_unlink_abs && uctx()->shadow) {
                        uint32_t unlink_index =
                            vp_shadow_view_index(&uctx()->shadow_view, unlink_abs);
                        if (a0 == -UAPI_ENOENT && unlink_index != VP_SHADOW_NONE) {
                            /* The index knows this name but the host has no file
                             * for it: the guest just unlinked an archive-only
                             * entry, a symlink above all. The host seeing
                             * nothing to remove is expected - recording the
                             * hidden flag *is* the unlink, and it succeeds. */
                            shadow_hide_tree(unlink_index);
                            a0 = 0;
                        } else if (unlink_ret == 0) {
                            /* A materialized entry was removed from this run's
                             * own copy; the index must stop reporting it too. */
                            shadow_hide_tree(unlink_index);
                        }
                    }
                    break;
                }
                case 36: { // symlinkat
                    char          sl_abs[UAPI_PATH_MAX];
                    rvvm_fs_t     sl_view;
                    rvvm_memfs_t* sl_ref = NULL;
                    char          sl_rel[RVVM_MEMFS_PATH_MAX];
                    rvvm_info("sys_symlinkat(%s, %ld, %s)", to_str(a0), a1, to_str(a2));
                    if (guest_path_abs_of((int)a1, to_str(a2), sl_abs, sizeof(sl_abs)) &&
                        mount_fs_for(&sl_view, &sl_ref, sl_rel, sizeof(sl_rel), sl_abs)) {
                        /* A tmpfs: the target is stored verbatim, which is what a
                         * symlink is - not resolved now, not resolved against a
                         * cwd. This is also the reason a memfs root needs no
                         * shadow: the storage holds the link itself, where a host
                         * directory cannot. */
                        a0 = -(rvvm_addr_t)rvvm_fs_errno(
                                 rvvm_fs_symlink(&sl_view, to_str(a0), sl_rel));
                        rvvm_memfs_free(sl_ref);
                        break;
                    }
                    /* The target is stored verbatim by the kernel, so it is not
                     * resolved against a cwd - only mapped as an absolute path.
                     * The link path is an ordinary guest path. */
                    a0 = errno_ret(symlinkat(map_abs_path(path_buf, to_str(a0)),
                                             userland_fd_host(uctx(), (int)a1),
                                             wrap_guest_path_ex(path_buf1, (int)a1, to_str(a2), false)));
                    break;
                }
                case 37: { // linkat
                    char          lk_src[UAPI_PATH_MAX];
                    char          lk_dst[UAPI_PATH_MAX];
                    rvvm_fs_t     lk_sview;
                    rvvm_fs_t     lk_dview;
                    rvvm_memfs_t* lk_sref = NULL;
                    rvvm_memfs_t* lk_dref = NULL;
                    char          lk_srel[RVVM_MEMFS_PATH_MAX];
                    char          lk_drel[RVVM_MEMFS_PATH_MAX];
                    rvvm_info("sys_linkat(%ld, %s, %ld, %s, %lx)", a0, to_str(a1), a2, to_str(a3), a4);
                    if (guest_path_abs_of((int)a0, to_str(a1), lk_src, sizeof(lk_src)) &&
                        guest_path_abs_of((int)a2, to_str(a3), lk_dst, sizeof(lk_dst))) {
                        bool s_on = mount_fs_for(&lk_sview, &lk_sref, lk_srel, sizeof(lk_srel), lk_src);
                        bool d_on = mount_fs_for(&lk_dview, &lk_dref, lk_drel, sizeof(lk_drel), lk_dst);
                        if (s_on || d_on) {
                            if (s_on && d_on && lk_sref == lk_dref) {
                                /* Neither name is dereferenced: the new one is
                                 * created, and a link to a symlink is legal. */
                                a0 = -(rvvm_addr_t)rvvm_fs_errno(
                                         rvvm_fs_link(&lk_sview, lk_srel, lk_drel));
                            } else {
                                /* A link cannot cross a mount, which is Linux's
                                 * EXDEV and the reason both sides are asked of
                                 * the table before either is asked of the host. */
                                a0 = -UAPI_EXDEV;
                            }
                            rvvm_memfs_free(lk_sref);
                            rvvm_memfs_free(lk_dref);
                            break;
                        }
                    }
                    a0 = errno_ret(linkat(userland_fd_host(uctx(), (int)a0),
                                          wrap_guest_path_ex(path_buf, (int)a0, to_str(a1), false),
                                          userland_fd_host(uctx(), (int)a2),
                                          wrap_guest_path_ex(path_buf1, (int)a2, to_str(a3), false), a4));
                    break;
                }
                case 39: // umount2
                    /* Consults the table now, so an unmount that happened is an
                     * unmount, and one that did not is EINVAL rather than a
                     * success that lies. See rvvm_user_umount(). */
                    a0 = (rvvm_addr_t)(int64_t)rvvm_user_umount(to_str(a0), (int)a1);
                    break;
                case 40: { // mount
                    const char* fstype = to_str(a2);
                    rvvm_info("sys_mount(%s, %s, %s, %lx, %s)", to_str(a0), to_str(a1), fstype,
                              a3, to_str(a4) ? to_str(a4) : "(none)");
                    a0 = (rvvm_addr_t)(int64_t)rvvm_user_mount(to_str(a0), to_str(a1), fstype,
                                                               (unsigned long)a3, to_str(a4));
                    break;
                }
                case 43: { // statfs64
                    struct statfs stfs = {0};
                    struct uapi_statfs64* out = to_ptr_sz_wr(a1, sizeof(*out));
                    char abs[UAPI_PATH_MAX];
                    rvvm_info("sys_statfs64(%s, %lx, %lx)", to_str(a0), a1, a2);
                    if (!out) {
                        a0 = -UAPI_EFAULT;
                        break;
                    }
                    /* The row covering the path answers; a path the table
                     * cannot place still gets the guest's fixed budget rather
                     * than the host's volume numbers. Nothing here asks the
                     * host's statfs. */
                    if (guest_path_abs_of(UAPI_AT_FDCWD, to_str(a0), abs,
                                          sizeof(abs))) {
                        if (!rvvm_sys_statfs_abs(abs, &stfs)) {
                            synthetic_fill_statfs(&stfs,
                                                  RVVM_GUEST_ROOT_BYTES, 65536);
                        }
                        a0 = 0;
                    } else {
                        a0 = -UAPI_ENOENT;
                    }
                    uapi_statfs64_convert(out, &stfs);
                    break;
                }
                case 44: { // fstatfs64
                    struct statfs stfs = {0};
                    struct uapi_statfs64* out = to_ptr_sz_wr(a1, sizeof(*out));
                    rvvm_memfs_fd_t* mfd;
                    int hfd;
                    int dev = -1;
                    rvvm_info("sys_fstatfs64(%ld, %lx, %lx)", a0, a1, a2);
                    if (!out) {
                        a0 = -UAPI_EFAULT;
                        break;
                    }
                    /* The descriptor's own filesystem answers, by the same
                     * dispatch its read() and stat() use: a df on a descriptor
                     * from /tmp is a question about the tmpfs. */
                    hfd = userland_fd_host(uctx(), (int)a0);
                    mfd = memfs_fd_for_guest(uctx(), (int)a0);
                    if (mfd) {
                        memfs_fill_statfs(&stfs, mfd->fs);
                        a0 = 0;
                    } else if (userland_proc_is_fd(hfd) || userland_dev_by_fd(hfd, &dev)) {
                        core_fill_statfs(&stfs, userland_proc_is_fd(hfd) ? "proc" : "devtmpfs");
                        a0 = 0;
                    } else {
                        /* A host-backed descriptor. Its filesystem is the
                         * run's root or a hostfs row; either way the host
                         * volume's numbers are not the guest's to read. */
                        synthetic_fill_statfs(&stfs, RVVM_GUEST_ROOT_BYTES,
                                              65536);
                        a0 = 0;
                    }
                    uapi_statfs64_convert(out, &stfs);
                    break;
                }
                case 45: { // truncate64
                    char          tr_abs[UAPI_PATH_MAX];
                    rvvm_fs_t     tr_view;
                    rvvm_memfs_t* tr_ref = NULL;
                    char          tr_rel[RVVM_MEMFS_PATH_MAX];
                    rvvm_info("sys_truncate64(%s, %lx)", to_str(a0), a1);
                    if (guest_path_abs_of(UAPI_AT_FDCWD, to_str(a0), tr_abs, sizeof(tr_abs)) &&
                        mount_fs_for(&tr_view, &tr_ref, tr_rel, sizeof(tr_rel), tr_abs)) {
                        a0 = -(rvvm_addr_t)rvvm_fs_errno(
                                 rvvm_fs_truncate(&tr_view, tr_rel, a1));
                        rvvm_memfs_free(tr_ref);
                        break;
                    }
                    a0 = errno_ret(truncate(wrap_guest_path(path_buf, UAPI_AT_FDCWD, to_str(a0)), a1));
                    break;
                }
                case 46: // ftruncate64
                    rvvm_info("sys_ftruncate64(%ld, %lx)", a0, a1);
                    {
                        rvvm_memfs_fd_t* md = memfs_fd_for_guest(uctx(), (int)a0);
                        if (md) {
                            /* The inode the descriptor pins, resized: a name that
                             * has since been renamed or unlinked does not matter. */
                            a0 = -(rvvm_addr_t)memfs_errno(
                                     rvvm_memfs_truncate_ino(md->fs, md->ino, a1));
                            break;
                        }
                    }
                    a0 = errno_ret(ftruncate(userland_fd_host(uctx(), (int)a0), a1));
                    break;
#ifdef __linux__
                case 47: // fallocate
                    rvvm_info("sys_fallocate(%ld, %lx, %lx, %lx)", a0, a1, a2, a3);
                    a0 = errno_ret(fallocate(userland_fd_host(uctx(), (int)a0), a1, a2, a3));
                    break;
#endif
                case 48: { // faccessat
                    char          ac_abs[UAPI_PATH_MAX];
                    char          dev_probe[UAPI_PATH_MAX];
                    rvvm_fs_t     ac_view;
                    rvvm_memfs_t* ac_ref = NULL;
                    char          ac_rel[RVVM_MEMFS_PATH_MAX];
                    rvvm_info("sys_faccessat(%ld, %s, %lx)", a0, to_str(a1), a2);
                    if (guest_path_abs_of((int)a0, to_str(a1), ac_abs, sizeof(ac_abs)) &&
                        userland_proc_has(ac_abs)) {
                        /* A procfs path answers inside rvvm_sys_faccessat, not
                         * through the row's ops: the EACCES a mode-0444 proc
                         * file says for a write probe is not the EROFS of a
                         * read-only mount, and that distinction is the
                         * filesystem's, not the caller's. */
                        a0 = rvvm_sys_faccessat(userland_fd_host(uctx(), (int)a0),
                                                to_str(a1), a2, 0);
                        break;
                    }
                    if (guest_path_abs_of((int)a0, to_str(a1), ac_abs, sizeof(ac_abs)) &&
                        guest_dev_device(dev_probe, sizeof(dev_probe), to_str(a1))) {
                        /* A /dev name for the same reason: whether a device is
                         * writable is the device's answer, not the row's. */
                        a0 = rvvm_sys_faccessat(userland_fd_host(uctx(), (int)a0),
                                                to_str(a1), a2, 0);
                        break;
                    }
                    if (guest_path_abs_of((int)a0, to_str(a1), ac_abs, sizeof(ac_abs)) &&
                        mount_fs_for(&ac_view, &ac_ref, ac_rel, sizeof(ac_rel), ac_abs)) {
                        /* Permissions are recorded and reported but not enforced
                         * (see the module header), so the only two questions with
                         * an answer here are "is it there" and "could a write
                         * land" - and the second is the mount's read-only flag
                         * rather than the inode's mode. */
                        rvvm_fs_result_t  ac_rc   = RVVM_FS_OK;
                        if (a2 & 2 /* W_OK */) {
                            ac_rc = rvvm_fs_read_only(&ac_view) ? RVVM_FS_EROFS
                                                                : RVVM_FS_OK;
                        }
                        if (ac_rc == RVVM_FS_OK) {
                            rvvm_fs_info_t ac_info;
                            ac_rc = rvvm_fs_stat(&ac_view, ac_rel, true, &ac_info);
                        }
                        a0 = -(rvvm_addr_t)rvvm_fs_errno(ac_rc);
                        rvvm_memfs_free(ac_ref);
                        break;
                    }
                    a0 = rvvm_sys_faccessat(userland_fd_host(uctx(), (int)a0), to_str(a1), a2, 0);
                    break;
                }
                case 49: // chdir
                    rvvm_info("sys_chdir(%s)", to_str(a0));
                    a0 = rvvm_sys_chdir(to_str(a0));
                    break;
                case 50: // fchdir
                    rvvm_info("sys_fchdir(%ld)", a0);
                    a0 = rvvm_sys_fchdir(userland_fd_host(uctx(), (int)a0));
                    break;
                case 51: // chroot
                    rvvm_info("sys_chroot(%s)", to_str(a0));
                    a0 = rvvm_sys_chroot(to_str(a0));
                    break;
                case 52: { // fchmod
                    int hfd = userland_fd_host(uctx(), (int)a0);
                    rvvm_info("sys_fchmod(%ld, %lx)", a0, a1);
                    a0 = errno_ret(fchmod(hfd, a1));
                    if ((int64_t)a0 >= 0) {
                        /* No path here, but the identity is what the store
                         * flushes by (mode_override_lookup), so a path entry
                         * recorded when the file was created still carries
                         * this mode across runs. */
                        mode_override_capture_fstat(hfd, (uint32_t)a1);
                    }
                    break;
                }
                case 53: { // fchmodat
                    char          cm_abs[UAPI_PATH_MAX];
                    rvvm_fs_t     cm_view;
                    rvvm_memfs_t* cm_ref = NULL;
                    char          cm_rel[RVVM_MEMFS_PATH_MAX];
                    int           hdir = userland_fd_host(uctx(), (int)a0);
                    const char*   hpath = wrap_guest_path(path_buf, (int)a0, to_str(a1));
                    rvvm_info("sys_fchmodat(%ld, %s, %lx)", a0, to_str(a1), a2);
                    if (guest_path_abs_of((int)a0, to_str(a1), cm_abs, sizeof(cm_abs)) &&
                        mount_fs_for(&cm_view, &cm_ref, cm_rel, sizeof(cm_rel), cm_abs)) {
                        /* The inode's mode, which is where a tmpfs keeps the only
                         * copy there is. AT_SYMLINK_NOFOLLOW is not honoured:
                         * the module's chmod follows, which is the ordinary
                         * operation and the one this core has always served. */
                        a0 = -(rvvm_addr_t)rvvm_fs_errno(
                                 rvvm_fs_chmod(&cm_view, cm_rel, (uint32_t)a2));
                        rvvm_memfs_free(cm_ref);
                        break;
                    }
                    a0 = errno_ret(fchmodat(hdir, hpath, a2, 0));
                    if ((int64_t)a0 >= 0) {
                        mode_override_record_path(hpath, (uint32_t)a2, true);
                    }
                    break;
                }
                case 54: // fchownat
                    if (uctx()->fake_root) {
                        a0 = 0;
                    } else {
                        rvvm_info("sys_fchownat(%ld, %s, %lx, %lx, %lx)", a0, to_str(a1), a2, a3, a4);
                        a0 = errno_ret(fchownat(userland_fd_host(uctx(), (int)a0),
                                                wrap_guest_path(path_buf, (int)a0, to_str(a1)), a2, a3, a4));
                    }
                    break;
                case 55: // fchown
                    if (uctx()->fake_root) {
                        a0 = 0;
                    } else {
                        rvvm_info("sys_fchownat(%ld, %lx, %lx)", a0, a1, a2);
                        a0 = errno_ret(fchown(userland_fd_host(uctx(), (int)a0), a1, a2));
                    }
                    break;
                case 56: { // openat
                    const char* path = to_str(a1);
                    rvvm_info("sys_openat(%ld, %s, %lx, %lx)", a0, path, a2, a3);
                    if (!path && !(a2 & AT_EMPTY_PATH)) {
                        /* openat would dereference the NULL path */
                        a0 = -EFAULT;
                    } else {
                        char abs[UAPI_PATH_MAX];
                        const char* asset = NULL;
                        bool have_abs = false;
                        rvvm_memfs_t* mfs = NULL;
                        char mrel[RVVM_MEMFS_PATH_MAX];
                        int  dev_fd = DEV_FD_OPEN_NONE;
                        /* The asset mount is matched on the guest's own absolute
                         * path, before the prefix mapping - the host's asset tree
                         * is not a path in any file system, so there is nothing
                         * to translate it to. */
                        if (path && (path[0] == '/' || (int)a0 == UAPI_AT_FDCWD) &&
                            guest_path_absolutize(abs, sizeof(abs), path)) {
                            have_abs = true;
                            asset = asset_mount_name(abs);
                            dev_fd = dev_fd_open_fd(abs);
                        }
                        if (asset) {
                            /* O_DIRECTORY, or the mount root itself, is a
                             * listing: it gets a synthetic fd the getdents64
                             * path knows. Everything else is a file. */
                            if ((a2 & UAPI_O_DIRECTORY) || !*asset) {
                                a0 = rvvm_sys_asset_opendir(asset, a2);
                            } else {
                                a0 = rvvm_sys_asset_open(asset, a2);
                            }
                            /* Not tracked: the mount sweeps its own descriptors
                             * when the run ends (see the note on
                             * rvvm_asset_ops_t). */
                        } else if (dev_fd != DEV_FD_OPEN_NONE) {
                            /* /dev/fd/N and /dev/std* open as a dup(2) of the
                             * descriptor they name, and the bare /dev/fd as the
                             * fd directory it links to. Both are answered here
                             * because both GENERATE a descriptor - the same
                             * reason the device and procfs opens below keep their
                             * own branches rather than an ops slot. */
                            if (dev_fd == DEV_FD_OPEN_DIR) {
                                a0 = userland_proc_open_path("/proc/self/fd",
                                                             userland_current_pid(),
                                                             (int)a2, (a2 & UAPI_O_CLOEXEC) != 0);
                            } else {
                                a0 = userland_dev_fd_dup_open(dev_fd, (int)a2);
                            }
                        } else if (path && guest_dev_device(abs, sizeof(abs), path)) {
                            /* /dev is one of the paths that bypass the prefix
                             * mapping entirely, so on a host with no /dev of its
                             * own the devices a session cannot do without are
                             * answered here - a pty pair above all.
                             *
                             * The object's own number lives far above any host
                             * fd, so the *guest* number is an ordinary slot of
                             * the table, which is what makes close(2), fork(2)
                             * and the reference counting work on it at all.
                             *
                             * This stays an open of its own rather than an ops
                             * slot, for the procfs open's reason: a device open
                             * GENERATES or hands out a descriptor, and the
                             * shared shape deliberately has no open for it. */
                            int obj = userland_dev_open(abs, (int)a2);
                            if (obj >= 0) {
                                int guest_fd = userland_fd_slot_alloc(uctx(), 0);
                                if (guest_fd >= 0) {
                                    userland_fd_install(uctx(), guest_fd, obj,
                                                        (a2 & UAPI_O_CLOEXEC) != 0);
                                    /* The guest's own flag word: this descriptor
                                     * is read here, so F_GETFL and a later
                                     * F_SETFL(O_NONBLOCK) are answered from it
                                     * (see userland_fd_flags). */
                                    userland_fd_set_flags(uctx(), guest_fd,
                                                          (uint32_t)a2 & (UAPI_O_ACCMODE | UAPI_SETFL_MASK));
                                    a0 = guest_fd;
                                } else {
                                    /* No slot: the descriptor cannot be handed
                                     * over, so whatever was opened goes back.
                                     *
                                     * Both kinds have to be undone, and they are
                                     * undone differently: a simulated pair gives
                                     * back the reference it was holding, while a
                                     * session's terminal is a real descriptor and
                                     * is simply closed. Checking only for the
                                     * former - as this did before a session's
                                     * terminal could be opened here - leaked a
                                     * descriptor on every open that ran out of
                                     * slots, and slots run out exactly when a
                                     * driver opens many. */
                                    struct userland_pty* pty = NULL;
                                    bool master = false;
                                    if (userland_pty_by_fd(obj, &pty, &master)) {
                                        userland_pty_release(pty, master);
                                    } else {
                                        int dev = -1;
                                        if (!userland_dev_by_fd(obj, &dev) &&
                                            !userland_proc_is_fd(obj)) {
                                            close(obj);
                                        }
                                    }
                                    a0 = -UAPI_EMFILE;
                                }
                            } else {
                                a0 = errno_ret(-1);
                            }
                        } else if (have_abs && userland_proc_has(abs)) {
                            /* /proc is synthesized from the process registry:
                             * the host tree has an empty directory (and a real
                             * /proc/mounts, which userland_proc_parse() leaves
                             * to the host). A directory gets a snapshot fd the
                             * getdents64 path walks; a file its generated text.
                             *
                             * This stays an open of its own rather than an ops
                             * slot: a procfs open GENERATES a descriptor of the
                             * core's own, and the shared shape deliberately has
                             * no open to model that with. */
                            a0 = userland_proc_open_path(abs, userland_current_pid(),
                                                         (int)a2, (a2 & UAPI_O_CLOEXEC) != 0);
                        } else if (have_abs && memfs_mount_for(&mfs, mrel, sizeof(mrel), abs)) {
                            /* A tmpfs mount: open it against the storage the row
                             * owns. This takes the reference memfs_mount_for()
                             * just took. */
                            a0 = rvvm_sys_memfs_open(mfs, abs, mrel, (int)a2, (int)a3);
                        } else {
                            /* NULL path with AT_EMPTY_PATH refers to the dirfd */
                            const char* host_path = wrap_guest_path(path_buf, (int)a0, path);
                            /* A create carries the permission bits in its mode
                             * argument, and the host has nowhere to keep them
                             * (see mode_override_record()): apk never chmods
                             * what it installs, it opens it with O_CREAT and a
                             * mode, so this is where an installed program's
                             * 0755 - or an installed key's 0600 - arrives. */
                            bool created = (a2 & UAPI_O_CREAT) != 0;
                            if (created) {
                                struct stat probe = {0};
                                if (fstatat(userland_fd_host(uctx(), (int)a0), host_path,
                                            &probe, 0) == 0) {
                                    /* Already there: O_CREAT leaves its mode be */
                                    created = false;
                                }
                            }
                            a0 = errno_ret(openat(userland_fd_host(uctx(), (int)a0),
                                                  host_path, uapi_open_flags(a2),
                                                  guest_create_mode(a3)));
                            if ((int64_t)a0 >= 0) {
                                int host_fd  = (int)a0;
                                int guest_fd = userland_fd_add(uctx(), host_fd,
                                                               (a2 & UAPI_O_CLOEXEC) != 0);
                                if (guest_fd >= 0) {
                                    /* Name the file, so /proc/<pid>/fd/<n> can
                                     * answer for it later - read by a process
                                     * that has to find where a write landed. The
                                     * name is resolved against the dirfd, not
                                     * copied as given: a reader of that link has
                                     * to be able to open what it names. */
                                    char fdname[UAPI_PATH_MAX];
                                    userland_fd_name_for(fdname, sizeof(fdname),
                                                         (int)a0, path);
                                    userland_fd_set_path(uctx(), guest_fd, fdname);
                                }
                                if (created) {
                                    mode_override_record_path(host_path, guest_create_mode(a3), true);
                                }
                                if (guest_fd < 0) {
                                    /* The table is full: userland_fd_add() has
                                     * already closed the host descriptor. */
                                    a0 = -UAPI_EMFILE;
                                    break;
                                }
                                a0 = (rvvm_addr_t)guest_fd;
                                /* A rootfs directory may also have to list the
                                 * archive's links (see rvvm_sys_getdents64). */
                                shadow_dir_track(host_fd, have_abs ? abs : NULL);
                                /* /dev holds synthesized nodes: the host tree
                                 * has none of them, so the core supplies the
                                 * names of that listing itself. */
                                if (have_abs && uctx()->shadow) {
                                    const char* const* dev_names = NULL;
                                    uint32_t dev_count = 0;
                                    if (userland_dev_dir(abs, &dev_names, &dev_count)) {
                                        shadow_dir_track_names(host_fd, dev_names, dev_count);
                                    }
                                }

                                /* F_GETFL reports the access mode and the status
                                 * flags the guest opened with, not the host
                                 * bits behind them. */
                                userland_fd_set_flags(uctx(), guest_fd,
                                                      (uint32_t)a2 & (UAPI_O_ACCMODE | UAPI_SETFL_MASK));
                                /* ...and O_NONBLOCK has to reach the host too:
                                 * the shim dropped it on the way in (there is no
                                 * CRT equivalent), so it is asked for now, where
                                 * the host fd is the one that would park. */
                                if (a2 & UAPI_O_NONBLOCK) {
                                    fcntl(host_fd, F_SETFL, UAPI_O_NONBLOCK);
                                }
                            }
                        }
                    }
                    break;
                }
                case 57: // close
                    /* Before the host fd can be reused: drop any replay state
                     * this directory carried. */
                    shadow_dir_forget(userland_fd_host(uctx(), (int)a0));
                    if (asset_dir_lookup((int)a0)) {
                        a0 = rvvm_sys_asset_closedir((int)a0);
                    } else if (userland_fd_close(uctx(), (int)a0)) {
                        /* The table owns the host close: the descriptor may be
                         * one of several slots sharing the same host fd (a dup,
                         * or a fork that could not make a copy), and the last
                         * one out closes it. */
                        asset_fd_forget((int)a0);
                        a0 = 0;
                    } else if (asset_fd_take((int)a0)) {
                        /* The guest closed a mount fd itself: it is a host
                         * descriptor the slot table never saw, so it closes
                         * by its bare number - and drops from the run-end
                         * sweep before the number can be reused. */
                        a0 = errno_ret(close(a0));
                    } else {
                        /* An untracked number that is not an asset fd is one
                         * the guest already closed: POSIX answers EBADF and
                         * touches nothing. Closing it raw would hand the
                         * sweep of p_closefrom() the descriptor that number
                         * has since become - a slot-private dup() result was
                         * killed this way right after install (see
                         * docs/task-fd-ownership.md). */
                        a0 = -UAPI_EBADF;
                    }
                    break;
                case 59: { // pipe2
                    rvvm_info("sys_pipe2(%lx, %lx)", a0, a1);
                    int* fds = to_ptr_sz_wr(a0, sizeof(int) * 2);
                    int flags = (int)a1;
                    a0 = fds ? errno_ret(pipe(fds)) : (rvvm_addr_t)-UAPI_EFAULT;
                    if ((int64_t)a0 >= 0 && fds) {
                        /* Both ends. O_CLOEXEC is the guest's own view of it: the
                         * host pipe(2) is not told (no flag translation), so the
                         * table carries the flag and execve() acts on it. */
                        bool cloexec = (flags & UAPI_O_CLOEXEC) != 0;
                        int  host0   = fds[0];
                        int  host1   = fds[1];
                        int  guest0  = userland_fd_add(uctx(), host0, cloexec);
                        if (guest0 < 0) {
                            /* userland_fd_add() has already closed host0; the
                             * other end is this call's to close. */
                            close(host1);
                            a0 = -UAPI_EMFILE;
                            break;
                        }
                        int guest1 = userland_fd_add(uctx(), host1, cloexec);
                        if (guest1 < 0) {
                            userland_fd_close(uctx(), guest0);
                            a0 = -UAPI_EMFILE;
                            break;
                        }
                        fds[0] = guest0;
                        fds[1] = guest1;
                        /* A pipe end reads or writes, always: that is its
                         * access mode, and O_NONBLOCK is the status flag the
                         * guest may have asked for (the host pipe is told about
                         * it below, since the host is the one that parks). */
                        uint32_t status = (uint32_t)flags & UAPI_SETFL_MASK;
                        userland_fd_set_flags(uctx(), guest0, UAPI_O_RDONLY | status);
                        userland_fd_set_flags(uctx(), guest1, UAPI_O_WRONLY | status);
                        if (flags & UAPI_O_NONBLOCK) {
                            fcntl(host0, F_SETFL, UAPI_O_NONBLOCK);
                            fcntl(host1, F_SETFL, UAPI_O_NONBLOCK);
                        }
                    }
                    break;
                }
                case 61: { // getdents64
                    void* dirp = a2 ? to_ptr_sz_wr(a1, a2) : NULL;
                    rvvm_memfs_fd_t* mdir = memfs_fd_for_guest(uctx(), (int)a0);
                    if (a2 && !dirp) {
                        a0 = -UAPI_EFAULT;
                    } else if (mdir) {
                        a0 = (rvvm_addr_t)rvvm_sys_memfs_getdents(mdir, dirp, a2);
                    } else {
                        a0 = (rvvm_addr_t)rvvm_sys_getdents64(userland_fd_host(uctx(), (int)a0), dirp, a2);
                    }
                    break;
                }
                case 62: { // lseek
                    rvvm_memfs_fd_t* md = memfs_fd_for_guest(uctx(), (int)a0);
                    int lfd = userland_fd_host(uctx(), (int)a0);
                    if (md) {
                        /* The cursor is ours, and SEEK_END asks the inode for its
                         * size rather than trusting a copy: the descriptor keeps
                         * none. */
                        int64_t base = 0;
                        int64_t want;
                        if (a2 == SEEK_CUR) {
                            base = (int64_t)md->off;
                        } else if (a2 == SEEK_END) {
                            rvvm_memfs_info_t minfo;
                            if (rvvm_memfs_stat_ino(md->fs, md->ino, &minfo) != RVVM_MEMFS_OK) {
                                a0 = -UAPI_EBADF;
                                break;
                            }
                            base = (int64_t)minfo.size;
                        } else if (a2 != SEEK_SET) {
                            a0 = -UAPI_EINVAL;
                            break;
                        }
                        want = base + (int64_t)a1;
                        if (want < 0) {
                            a0 = -UAPI_EINVAL;
                            break;
                        }
                        md->off = (uint64_t)want;
                        a0 = (rvvm_addr_t)want;
                        break;
                    }
                    if (userland_proc_is_fd(lfd)) {
                        /* A procfs file: the cursor is ours. A directory rewind
                         * replays its listing from the start. */
                        a0 = (rvvm_addr_t)userland_proc_lseek(lfd, (int64_t)a1, (int)a2);
                        break;
                    }
                    if (userland_eventfd_is_fd(lfd)) {
                        /* A counter has no offset: seeking one is ESPIPE, the
                         * same answer a pipe gives. */
                        a0 = -UAPI_ESPIPE;
                        break;
                    }
                    a0 = errno_ret(lseek(lfd, a1, a2));
                    /* Rewinding a directory restarts its listing, which has to
                     * replay the archive's links as well. */
                    if (a0 == 0 && a1 == 0 && a2 == SEEK_SET) {
                        shadow_dir_rewind(lfd);
                    }
                    break;
                }
                case 63: { // read
                    void* buf = a2 ? to_ptr_sz_wr(a1, a2) : NULL;
                    if (a2 && !buf) {
                        a0 = -UAPI_EFAULT;
                        break;
                    }
                    /* A console read is the keyboard: `cmd < file` puts a real
                     * descriptor on that number (dup2), and reading it has to
                     * reach the file, not the keys. */
                    if (uctx()->tty && userland_fd_is_console(uctx(), (int)a0)) {
                        // fd 0 is the virtual TTY: the guest's stdin comes from
                        // the host keyboard (rvvm_user_tty_input), not from the
                        // host process's own stdin. Blocks until a line has been
                        // assembled by the line discipline - unless the guest set
                        // O_NONBLOCK on it, which an empty console answers with
                        // EAGAIN (a 0 here would say "end of file").
                        bool block = userland_fd_read_blocks(uctx(), (int)a0);
                        a0 = (block || user_tty_readable(uctx()))
                           ? (rvvm_addr_t)user_tty_read(uctx(), buf, a2, block)
                           : (rvvm_addr_t)-UAPI_EAGAIN;
                        break;
                    }
                    {
                        rvvm_memfs_fd_t* md = memfs_fd_for_guest(uctx(), (int)a0);
                        if (md) {
                            /* A tmpfs file: read the inode, not the name - the two
                             * may have parted company since the open. */
                            size_t              got = 0;
                            rvvm_memfs_result_t mrc = rvvm_memfs_read_at(md->fs, md->ino, md->off,
                                                                         buf, a2, &got);
                            if (mrc != RVVM_MEMFS_OK) {
                                a0 = -(rvvm_addr_t)memfs_errno(mrc);
                            } else {
                                md->off += got;
                                a0 = (rvvm_addr_t)got;
                            }
                            break;
                        }
                    }
                    if (userland_proc_is_fd(userland_fd_host(uctx(), (int)a0))) {
                        /* A generated /proc file: copy from its text (a
                         * directory answers EISDIR, like a real one). */
                        a0 = (rvvm_addr_t)userland_proc_read(userland_fd_host(uctx(), (int)a0),
                                                             buf, a2);
                        break;
                    }
                    if (asset_dir_lookup((int)a0)) {
                        /* A directory fd: reading it directly is EISDIR, exactly
                         * like a real one - the entries come from getdents64. */
                        a0 = -UAPI_EISDIR;
                        break;
                    }
                    {
                        int hfd = userland_fd_host(uctx(), (int)a0);
                        struct userland_pty* pty = NULL;
                        bool master = false;
                        int dev = -1;
                        bool block = userland_fd_read_blocks(uctx(), (int)a0);
                        if (userland_pty_by_fd(hfd, &pty, &master)) {
                            /* Nothing to read and not waiting: EAGAIN, not the
                             * EOF a 0 would report. */
                            a0 = (block || userland_pty_readable(pty, master))
                               ? (rvvm_addr_t)userland_pty_read(pty, master, buf, a2, block)
                               : (rvvm_addr_t)-UAPI_EAGAIN;
                        } else if (userland_dev_by_fd(hfd, &dev)) {
                            a0 = (rvvm_addr_t)userland_dev_read(dev, buf, a2, block);
                        } else if (userland_eventfd_is_fd(hfd)) {
                            /* A synthetic counter: its bytes are this layer's,
                             * not the host's. The reserved number has no host
                             * descriptor behind it, so read() on it here would
                             * only ever answer EBADF. */
                            a0 = (rvvm_addr_t)userland_eventfd_read(hfd, buf, a2, block);
                        } else {
                            /* A host descriptor: its O_NONBLOCK is the host's,
                             * set through fcntl(2) like any Linux guest expects
                             * (see posix_shim.c's fcntl/read). A socket is
                             * waited for here, in slices, so a signal can end
                             * the wait - see userland_wait_socket_readable(). */
                            int wr = a2 ? userland_wait_socket_readable(uctx(), (int)a0, hfd) : 0;
                            if (wr < 0) {
                                a0 = (rvvm_addr_t)wr;
                                break;
                            }
                            a0 = errno_ret(read(hfd, buf, a2));
                        }
                    }
                    break;
                }
                case 64: { // write
                    void* wbuf = a2 ? to_ptr_sz(a1, a2) : NULL;
                    if (a2 && !wbuf) {
                            RVVM_TRC(RVVM_TRC_SYS, "write: fd=%ld EFAULT (ptr %lx len %lx)", a0, a1, a2);
                        a0 = -UAPI_EFAULT;
                        break;
                    }
                    /* A console write is the screen: a `cmd > file` put a real
                     * descriptor on that number, and the bytes belong to it,
                     * not to the host's console sink. */
                    bool console_out = userland_fd_is_console(uctx(), (int)a0);
                    int  host_fd     = userland_fd_host(uctx(), (int)a0);
                    int  wfd         = (int)a0;   // a0 is the result from here on
                    {
                        rvvm_memfs_fd_t* md = memfs_fd_for_guest(uctx(), (int)a0);
                        if (md) {
                            /* A tmpfs file: write the inode the descriptor names.
                             * O_APPEND is re-asked of the inode here rather than
                             * trusted from open time, which is what makes two
                             * appended writes land end to end. */
                            size_t              put = 0;
                            uint64_t            woff = md->off;
                            rvvm_memfs_result_t mrc;
                            if (md->flags & UAPI_O_APPEND) {
                                rvvm_memfs_info_t minfo;
                                if (rvvm_memfs_stat_ino(md->fs, md->ino, &minfo) != RVVM_MEMFS_OK) {
                                    a0 = -UAPI_EBADF;
                                    break;
                                }
                                woff = minfo.size;
                            }
                            mrc = rvvm_memfs_write_at(md->fs, md->ino, woff, wbuf, a2, &put);
                            if (mrc != RVVM_MEMFS_OK) {
                                a0 = -(rvvm_addr_t)memfs_errno(mrc);
                            } else {
                                md->off = woff + put;
                                a0 = (rvvm_addr_t)put;
                            }
                            break;
                        }
                    }
                    if (userland_proc_is_fd(host_fd)) {
                        a0 = -UAPI_EACCESS;   /* /proc is read-only */
                        break;
                    }
                    if (console_out) {
                        // fd 1/2: feed the virtual TTY parser first (no-op unless a
                        // host injected a VTerm or registered a tty callback). The
                        // bytes then continue to the host's console_sink / the host
                        // fd as usual, so the guest console also reaches whatever
                        // sink the host installed - logcat + the Java console on
                        // Android, stdout on win32. A host that wants the virtual
                        // TTY to be the only sink consumes the bytes in its own
                        // console_sink instead of leaning on this path.
                        user_tty_write(uctx(), a0, wbuf, a2);
                    }
                    {
                        struct userland_pty* pty = NULL;
                        bool master = false;
                        int dev = -1;
                            RVVM_TRC(RVVM_TRC_SYS, "sys_write(guest fd=%ld host=%d) = %lu byte(s) from %02x",
                                      a0, host_fd, (unsigned long)a2,
                                      a2 ? (unsigned)((const uint8_t*)wbuf)[0] : 0);
                        if (userland_pty_by_fd(host_fd, &pty, &master)) {
                            a0 = (rvvm_addr_t)userland_pty_write(pty, master, wbuf, a2, uctx(),
                                                                 userland_fd_write_blocks(uctx(), (int)a0));
                        } else if (userland_dev_by_fd(host_fd, &dev)) {
                            a0 = (rvvm_addr_t)userland_dev_write(dev, wbuf, a2);
                        } else if (userland_eventfd_is_fd(host_fd)) {
                            /* A synthetic counter: the value goes into this
                             * layer's own state and wakes a parked reader. The
                             * reserved number is not a host descriptor, so the
                             * host write() below would answer EBADF. */
                            a0 = (rvvm_addr_t)userland_eventfd_write(host_fd, wbuf, a2);
                        } else if (uctx()->console_sink) {
                            /* The sink recognizes the host's 1/2 and writes
                             * every other fd through to the host itself, so it
                             * is handed the host number, not the guest's. */
                            ssize_t ret = uctx()->console_sink(host_fd, wbuf, a2);
                            a0 = errno_ret(ret);
                        } else {
                            /* A blocking socket write parks while the send
                             * buffer is full; wait for room in slices so a
                             * signal or a teardown can end it. */
                            if (userland_fd_write_blocks(uctx(), wfd) &&
                                userland_host_fd_is_socket(host_fd)) {
                                userland_wait_note("socket write");
                                int ww = userland_wait_host_fd(uctx(), host_fd, POLLOUT, 0);
                                userland_wait_note(NULL);
                                if (ww == -1) {
                                    a0 = (rvvm_addr_t)-UAPI_EINTR;
                                    break;
                                }
                            }
                            a0 = errno_ret(write(host_fd, wbuf, a2));
                        }
                            RVVM_TRC(RVVM_TRC_SYS, "sys_write(guest fd=%d host=%d) = %ld (errno %d)",
                                      wfd, host_fd, (long)a0, (long)a0 < 0 ? errno : 0);
                    }
                    break;
                }
                case 65: // readv
                case 66: { // writev
                    // The iovec array is converted: iov_base is a guest address
                    if (a2 > IOV_HARD_MAX) {
                        a0 = -UAPI_EINVAL;
                        break;
                    }
                    struct iovec  stack_iov[IOV_STACK_MAX] = {0};
                    const struct uapi_iovec* giov = to_ptr_sz(a1, a2 * sizeof(*giov));
                    struct iovec* hiov = giov ? rvvm_iovec_from_guest(giov, a2, stack_iov) : NULL;
                    if (!hiov) {
                            RVVM_TRC(RVVM_TRC_SYS, "sys_writev(guest fd=%ld) EFAULT: array=%p iovs=%lu "
                                      "(iov_base=%lx iov_len=%lx)",
                                      a0, (void*)giov, (unsigned long)a2,
                                      giov ? (unsigned long)giov[0].base : 0ul,
                                      giov ? (unsigned long)giov[0].len : 0ul);
                        a0 = -UAPI_EFAULT;
                        break;
                    }
                    /* Same rule as read()/write(): an untracked 0/1/2 is the
                     * console, anything else - including a redirected one - is
                     * a descriptor the host reads or writes by its own number. */
                    int  iov_fd      = userland_fd_host(uctx(), (int)a0);
                    bool iov_console = userland_fd_is_console(uctx(), (int)a0);
                    /* A pty end or a /dev device is served here too: the host
                     * has no descriptor behind either. */
                    struct userland_pty* iov_pty = NULL;
                    bool iov_master = false;
                    int  iov_dev    = -1;
                    bool iov_own    = userland_pty_by_fd(iov_fd, &iov_pty, &iov_master) ||
                                      userland_dev_by_fd(iov_fd, &iov_dev);
                    rvvm_memfs_fd_t* iov_memfs = memfs_fd_for_guest(uctx(), (int)a0);

                    if (iov_memfs) {
                        /* A tmpfs file, segment by segment - the same iovec loop
                         * the console and /dev take, over the inode the descriptor
                         * names. A read that drains returns rather than blocking
                         * again on the next segment. */
                        ssize_t total = 0;
                        for (int i = 0; i < (int)a2; i++) {
                            size_t              got = 0;
                            rvvm_memfs_result_t mrc;
                            if (!hiov[i].iov_len) {
                                continue;
                            }
                            if (a7 == 65) {
                                mrc = rvvm_memfs_read_at(iov_memfs->fs, iov_memfs->ino,
                                                         iov_memfs->off, hiov[i].iov_base,
                                                         hiov[i].iov_len, &got);
                            } else {
                                mrc = rvvm_memfs_write_at(iov_memfs->fs, iov_memfs->ino,
                                                          iov_memfs->off, hiov[i].iov_base,
                                                          hiov[i].iov_len, &got);
                            }
                            if (mrc != RVVM_MEMFS_OK) {
                                total = total ? total : -(ssize_t)memfs_errno(mrc);
                                break;
                            }
                            iov_memfs->off += got;
                            total += (ssize_t)got;
                            if (got == 0) {
                                break;
                            }
                        }
                        a0 = errno_ret(total);
                    } else if (a7 == 65 && iov_own) {
                        /* The first non-empty segment blocks, the rest drain
                         * what is already there - the console's rule, so a
                         * multi-segment read returns as soon as it drained
                         * instead of blocking again. */
                        bool    block = userland_fd_read_blocks(uctx(), (int)a0);
                        ssize_t total = 0;
                        for (int i = 0; i < (int)a2; i++) {
                            if (!hiov[i].iov_len) {
                                continue;
                            }
                            bool    first = (total == 0);
                            bool    seg_block = first && block;
                            ssize_t r;
                            if (iov_pty) {
                                /* Nothing to read and not waiting: EAGAIN on the
                                 * first segment (a 0 would say end of file). */
                                r = (!seg_block && !userland_pty_readable(iov_pty, iov_master))
                                  ? (first ? -(ssize_t)UAPI_EAGAIN : 0)
                                  : (ssize_t)userland_pty_read(iov_pty, iov_master,
                                                               hiov[i].iov_base, hiov[i].iov_len,
                                                               seg_block);
                            } else {
                                r = (ssize_t)userland_dev_read(iov_dev, hiov[i].iov_base,
                                                               hiov[i].iov_len, seg_block);
                            }
                            if (r < 0) {
                                total = total ? total : r;
                                break;
                            }
                            if (r == 0) {
                                break;
                            }
                            total += r;
                        }
                        a0 = errno_ret(total);
                    } else if (a7 == 66 && iov_own) {
                        ssize_t total = 0;
                        bool block = userland_fd_write_blocks(uctx(), (int)a0);
                        /* The byte the first *non-empty* segment starts with, for
                         * the trace - and the guard is the loop's, not decoration:
                         * a zero-length segment may carry a NULL base (see below),
                         * so reading hiov[0].iov_base[0] unconditionally is a NULL
                         * dereference in the emulator. It only fires when RVVM_TRACE
                         * includes "sys", which every e2e driver sets, so it read as
                         * "the core dies under an sshd session" and not as a fault
                         * in the trace: exit 139, si_addr 0, the faulting host PC
                         * inside the argument evaluation above this line. */
                        unsigned first = 0;
                        for (int i = 0; i < (int)a2; i++) {
                            if (hiov[i].iov_len) {
                                first = ((const uint8_t*)hiov[i].iov_base)[0];
                                break;
                            }
                        }
                            RVVM_TRC(RVVM_TRC_SYS, "sys_writev(guest fd=%ld host=%d) iovs=%lu first from %02x",
                                      a0, iov_fd, (unsigned long)a2, first);
                        for (int i = 0; i < (int)a2; i++) {
                            /* A zero-length segment is the no-op POSIX says it is,
                             * and its base may legitimately be NULL: handing it to
                             * the writer would fail the whole writev with EFAULT.
                             * musl's stdio builds segments like that (the "Overwrite
                             * (y/n)? " prompt is one), which is how a shell's sshd
                             * dies writing its banner. */
                            if (!hiov[i].iov_len) {
                                continue;
                            }
                            ssize_t r = iov_pty
                                ? (ssize_t)userland_pty_write(iov_pty, iov_master,
                                                              hiov[i].iov_base, hiov[i].iov_len,
                                                              uctx(), block)
                                : (ssize_t)userland_dev_write(iov_dev, hiov[i].iov_base, hiov[i].iov_len);
                            if (r < 0) { total = r; break; }
                            total += r;
                        }
                        a0 = errno_ret(total);
                    } else if (a7 == 65 && userland_proc_is_fd(iov_fd)) {
                        /* A generated /proc file, read segment by segment. */
                        ssize_t total = 0;
                        for (int i = 0; i < (int)a2; i++) {
                            if (!hiov[i].iov_len) {
                                continue;
                            }
                            ssize_t r = (ssize_t)userland_proc_read(iov_fd, hiov[i].iov_base,
                                                                    hiov[i].iov_len);
                            if (r < 0) {
                                total = total ? total : r;
                                break;
                            }
                            if (r == 0) {
                                break;
                            }
                            total += r;
                        }
                        a0 = errno_ret(total);
                    } else if (a7 == 65) {
                        if (a0 == 0 && uctx()->tty && iov_console) {
                            // fd 0 is the virtual TTY: serve readv() from the
                            // keyboard queue. The first non-empty segment blocks
                            // until input arrives, the rest drain what is
                            // already queued so the call returns as soon as the
                            // console is empty instead of blocking twice.
                            ssize_t total = 0;
                            for (int i = 0; i < (int)a2; i++) {
                                if (!hiov[i].iov_len) {
                                    continue;
                                }
                                ssize_t r = user_tty_read(uctx(), hiov[i].iov_base,
                                                          hiov[i].iov_len, total == 0);
                                if (r < 0) {
                                    total = total ? total : r;
                                    break;
                                }
                                if (r == 0) {
                                    break; // EOF, or the console drained
                                }
                                total += r;
                                if (!user_tty_readable(uctx())) {
                                    break;
                                }
                            }
                            a0 = errno_ret(total);
                        } else {
                            a0 = errno_ret(readv(iov_fd, hiov, a2));
                        }
                    } else if ((a0 == 1 || a0 == 2) && iov_console) {
                        /* stdout/stderr: mirror every segment into the virtual
                         * TTY parser (when one exists) and forward the same
                         * bytes to the host's console_sink / host fd, exactly
                         * like the write() path above - the TTY must not
                         * swallow the guest console. */
                        ssize_t total = 0;
                        for (int i = 0; i < (int)a2; i++) {
                            user_tty_write(uctx(), a0, hiov[i].iov_base, hiov[i].iov_len);
                            ssize_t r = uctx()->console_sink
                                        ? uctx()->console_sink(iov_fd, hiov[i].iov_base, hiov[i].iov_len)
                                        : writev(iov_fd, &hiov[i], 1);
                            if (r < 0) { total = r; break; }
                            total += r;
                        }
                        a0 = errno_ret(total);
                    } else {
                        a0 = errno_ret(writev(iov_fd, hiov, a2));
                    }
                    rvvm_iovec_release(hiov, stack_iov);
                    break;
                }
                case 67: { // pread64
                    void* buf = a2 ? to_ptr_sz_wr(a1, a2) : NULL;
                    int   pfd = userland_fd_host(uctx(), (int)a0);
                    if (a2 && !buf) {
                        a0 = -UAPI_EFAULT;
                        break;
                    }
                    if (userland_proc_is_fd(pfd)) {
                        /* Positioned read on a generated file: save the cursor,
                         * read from @off, restore. */
                        int64_t saved = userland_proc_lseek(pfd, 0, SEEK_CUR);
                        userland_proc_lseek(pfd, (int64_t)a3, SEEK_SET);
                        int64_t rd = userland_proc_read(pfd, buf, a2);
                        if (saved >= 0) {
                            userland_proc_lseek(pfd, saved, SEEK_SET);
                        }
                        a0 = (rvvm_addr_t)rd;
                        break;
                    }
                    a0 = errno_ret(pread(pfd, buf, a2, a3));
                    break;
                }
                case 68: { // pwrite64
                    const void* buf = a2 ? to_ptr_sz(a1, a2) : NULL;
                    int   pwfd = userland_fd_host(uctx(), (int)a0);
                    if (a2 && !buf) {
                        a0 = -UAPI_EFAULT;
                        break;
                    }
                    if (userland_proc_is_fd(pwfd)) {
                        a0 = -UAPI_EACCESS;   /* /proc is read-only */
                        break;
                    }
                    a0 = errno_ret(pwrite(pwfd, buf, a2, a3));
                    break;
                }
                case 71: { // sendfile64
                    rvvm_info("sys_sendfile(%ld, %ld, %lx, %lx)", a0, a1, a2, a3);
                    /* The offset is an in/out parameter: NULL means "take the
                     * input's own position" - and advance it. */
                    int64_t* off = a2 ? to_ptr_sz_wr(a2, sizeof(*off)) : NULL;
                    if (a2 && !off) {
                        a0 = -UAPI_EFAULT;
                        break;
                    }
                    a0 = (rvvm_addr_t)rvvm_sys_sendfile(uctx(), (int)a0, (int)a1, off, a3);
                    break;
                }
                case 72: // pselect6_time32
                    a0 = rvvm_sys_select_time32(a0, a1, a2, a3, to_ptr(a4));
                    break;
                case 73: // ppoll_time32
                    a0 = rvvm_sys_poll_time32(a0, a1, to_ptr(a2));
                    break;
                case 78: { // readlinkat
                    char          rl_abs[UAPI_PATH_MAX];
                    rvvm_fs_t     rl_view;
                    rvvm_memfs_t* rl_ref = NULL;
                    char          rl_rel[RVVM_MEMFS_PATH_MAX];
                    char*         rl_out = to_ptr_wr(a2);
                    rvvm_info("sys_readlinkat(%ld, %s, %lx, %lx)", a0, to_str(a1), a2, a3);
                    if (rl_out && guest_path_abs_of((int)a0, to_str(a1), rl_abs, sizeof(rl_abs)) &&
                        mount_fs_for(&rl_view, &rl_ref, rl_rel, sizeof(rl_rel), rl_abs)) {
                        /* The link itself, never its target - which is the whole
                         * difference between readlink() and open(), and what the
                         * storage holds verbatim. */
                        char               rl_buf[RVVM_MEMFS_PATH_MAX];
                        rvvm_fs_result_t   rl_rc =
                            rvvm_fs_readlink(&rl_view, rl_rel, rl_buf, sizeof(rl_buf));
                        if (rl_rc == RVVM_FS_OK) {
                            /* Truncated rather than refused when the caller's
                             * buffer is small, and no terminator: readlink(2)
                             * reports a length, not a string. */
                            size_t rl_len = rvvm_strlen(rl_buf);
                            if (rl_len > (size_t)a3) {
                                rl_len = (size_t)a3;
                            }
                            memcpy(rl_out, rl_buf, rl_len);
                            a0 = (rvvm_addr_t)rl_len;
                        } else {
                            a0 = -(rvvm_addr_t)rvvm_fs_errno(rl_rc);
                        }
                        rvvm_memfs_free(rl_ref);
                        break;
                    }
                    a0 = rvvm_sys_readlinkat(userland_fd_host(uctx(), (int)a0), to_str(a1), to_ptr_wr(a2), a3);
                    break;
                }
                case 79: { // newfstatat
                    struct stat st = {0};
                    const int   dirfd = (int)a0;   /* a0 holds the result below */
                    const char* path = to_str(a1);
                    struct uapi_stat* out = to_ptr_sz_wr(a2, sizeof(*out));
                    char abs[UAPI_PATH_MAX];
                    const char* asset = NULL;
                    int ret;
                    rvvm_info("sys_newfstatat(%ld, %s, %lx, %lx)", a0, path, a2, a3);
                    if (!out) {
                        a0 = -UAPI_EFAULT;
                        break;
                    }
                    if (path && (path[0] == '/' || (int)a0 == UAPI_AT_FDCWD) &&
                        guest_path_absolutize(abs, sizeof(abs), path)) {
                        asset = asset_mount_name(abs);
                    }
                    if (asset) {
                        /* Inside the asset mount: answered from the host's size
                         * op, with no fd involved. */
                        int rc = rvvm_sys_asset_stat(asset, &st);
                        if (rc) {
                            a0 = rc;
                            break;
                        }
                        a0 = 0;
                        uapi_stat_convert(out, &st, false);
                        break;
                    }
                    /* A procfs path: a directory, a generated file, or a link
                     * (its target when followed, the link itself for lstat).
                     * This keeps its own branch rather than going through the
                     * row's ops: the guest's stat needs the dev and uid words
                     * the shared info_t does not carry, and userland_proc_path_
                     * stat() fills them.
                     *
                     * /dev/fd and the std names are the same magic link under
                     * another name (see dev_fd_alias), and this is the branch
                     * that knows @a3 - so they are answered here, in the /proc
                     * spelling, rather than in the /dev branch below. */
                    if (path && (path[0] == '/' || (int)a0 == UAPI_AT_FDCWD)) {
                        char        proc_abs[UAPI_PATH_MAX];
                        char        alias[UAPI_PATH_MAX];
                        struct stat proc_st = {0};
                        bool        follow  = (a3 & AT_SYMLINK_NOFOLLOW) == 0;
                        if (guest_path_absolutize(proc_abs, sizeof(proc_abs), path)) {
                            dev_fd_alias_t a = dev_fd_alias(alias, sizeof(alias), proc_abs);
                            if (a == DEV_FD_LINK && !follow) {
                                /* The link itself. The proc layer has no name for
                                 * "the /dev/fd link", only for what it points at,
                                 * so lstat() of it is filled here. */
                                proc_st.st_dev   = (dev_t)RVVM_SHADOW_DEV;
                                proc_st.st_ino   = (ino_t)userland_dev_ino(proc_abs);
                                proc_st.st_uid   = (unsigned)uctx()->fake_uid;
                                proc_st.st_gid   = (unsigned)uctx()->fake_gid;
                                proc_st.st_mode  = S_IFLNK | 0777;
                                proc_st.st_nlink = 1;
                                proc_st.st_size  = (off_t)rvvm_strlen(alias);
                                a0 = 0;
                                uapi_stat_convert(out, &proc_st, false);
                                break;
                            }
                            if (userland_proc_path_stat(a == DEV_FD_NONE ? proc_abs : alias,
                                                        userland_current_pid(),
                                                        follow, &proc_st)) {
                                a0 = 0;
                                uapi_stat_convert(out, &proc_st, false);
                                break;
                            }
                        }
                    }
                    /* A synthesized /dev node or directory: the guest can open
                     * it (and list it), so it must be able to stat() it too -
                     * getty and every shell's tty check do. This keeps its own
                     * branch rather than going through the row's ops, for the
                     * procfs stat's reason: the device numbers the shared
                     * info_t does not carry are the point of a device stat. */
                    if (path && (path[0] == '/' || (int)a0 == UAPI_AT_FDCWD)) {
                        char dev_abs[UAPI_PATH_MAX];
                        struct stat dev_st = {0};
                        if (guest_path_absolutize(dev_abs, sizeof(dev_abs), path) &&
                            userland_dev_stat_path(dev_abs, &dev_st)) {
                            a0 = 0;
                            uapi_stat_convert(out, &dev_st, false);
                            break;
                        }
                    }
                    /* A path on a memory filesystem: the shape comes from the
                     * storage, which is where the bytes are. */
                    if (path && (path[0] == '/' || (int)a0 == UAPI_AT_FDCWD)) {
                        char        mem_abs[UAPI_PATH_MAX];
                        struct stat mem_st = {0};
                        int         mem_rc = 0;
                        if (guest_path_absolutize(mem_abs, sizeof(mem_abs), path) &&
                            rvvm_sys_memfs_stat_abs(mem_abs, (a3 & AT_SYMLINK_NOFOLLOW) == 0,
                                                    &mem_st, &mem_rc)) {
                            if (mem_rc) {
                                a0 = (rvvm_addr_t)mem_rc;
                                break;
                            }
                            a0 = 0;
                            uapi_stat_convert(out, &mem_st, false);
                            break;
                        }
                    }
                    /* An archive symlink with AT_SYMLINK_NOFOLLOW: lstat() asks
                     * about the link itself, and the host has no file for it. */
                    if (uctx()->shadow && (a3 & AT_SYMLINK_NOFOLLOW) && path &&
                        (path[0] == '/' || (int)a0 == UAPI_AT_FDCWD) &&
                        guest_path_absolutize(abs, sizeof(abs), path)) {
                        const vp_shadow_entry_t* entry = vp_shadow_view_lookup(&uctx()->shadow_view, abs);
                        if (entry && entry->kind == VP_SHADOW_LINK) {
                            shadow_fill_stat(&st, entry);
                            a0 = 0;
                            uapi_stat_convert(out, &st, false);
                            break;
                        }
                    }
                    /* fstatat(fd, NULL, AT_EMPTY_PATH) on a synthetic asset
                     * directory fd - there is no host fd to hand to fstatat. */
                    if (!path && (a3 & AT_EMPTY_PATH) && asset_dir_lookup((int)a0)) {
                        asset_dir_fill_stat(&st);
                        a0 = 0;
                        uapi_stat_convert(out, &st, false);
                        break;
                    }
                    /* fstatat(fd, NULL, AT_EMPTY_PATH) on a procfs descriptor. */
                    if (!path && (a3 & AT_EMPTY_PATH)) {
                        int phfd = userland_fd_host(uctx(), (int)a0);
                        if (userland_proc_is_fd(phfd) && userland_proc_fd_fill_stat(phfd, &st)) {
                            a0 = 0;
                            uapi_stat_convert(out, &st, false);
                            break;
                        }
                    }
                    if (!path && !(a3 & AT_EMPTY_PATH)) {
                        /* fstatat would dereference the NULL path */
                        ret = -1;
                        errno = EFAULT;
                    } else {
                        /* NULL path with AT_EMPTY_PATH means "fstat the fd";
                         * fstatat() accepts it, and wrap_guest_path() passes
                         * NULL straight through. */
                        ret = fstatat(userland_fd_host(uctx(), (int)a0),
                                      wrap_guest_path_ex(path_buf, (int)a0, path,
                                                         (a3 & AT_SYMLINK_NOFOLLOW) == 0), &st, a3);
                    }
                    a0 = errno_ret(ret);
                    if (a0 == 0) {
                        mode_store_ensure_loaded();
                        /* A follow (the default) resolves the link: the archive
                         * only describes the link itself, so an un-followed
                         * answer has nothing to take from it. */
                        if (path && (path[0] == '/' || dirfd == UAPI_AT_FDCWD) &&
                            !(a3 & AT_SYMLINK_NOFOLLOW)) {
                            stat_apply_shadow_mode(abs, &st);
                        }
                        /* ...and a chmod the guest performed beats both */
                        stat_apply_mode_override(&st);
                    }
                    uapi_stat_convert(out, &st, true);
                    break;
                }
                case 80: { // newfstat
                    struct stat st = {0};
                    struct uapi_stat* out = to_ptr_sz_wr(a1, sizeof(*out));
                    const long fd = (long)a0;
                    bool host_backed = false;
                    rvvm_info("sys_newfstat(%ld, %lx)", a0, a1);
                    if (!out) {
                        a0 = -UAPI_EFAULT;
                        break;
                    }
                    if (asset_dir_lookup((int)fd)) {
                        /* A synthetic asset directory: there is no host fd to
                         * fstat. fdopendir() does exactly this to validate its
                         * argument, so it has to answer S_IFDIR. */
                        asset_dir_fill_stat(&st);
                        a0 = 0;
                    } else if (userland_proc_is_fd(userland_fd_host(uctx(), (int)fd))) {
                        /* A generated /proc file or directory: no host fd to
                         * fstat, so the shape is answered here. */
                        userland_proc_fd_fill_stat(userland_fd_host(uctx(), (int)fd), &st);
                        a0 = 0;
                    } else if (memfs_fd_for_guest(uctx(), (int)fd)) {
                        /* A tmpfs descriptor: the shape is the inode the
                         * descriptor pins, so it stays right across a rename. */
                        rvvm_memfs_fd_t*  md = memfs_fd_for_guest(uctx(), (int)fd);
                        rvvm_memfs_info_t minfo;
                        if (rvvm_memfs_stat_ino(md->fs, md->ino, &minfo) == RVVM_MEMFS_OK) {
                            memfs_info_to_stat(md->fs, &minfo, &st);
                            a0 = 0;
                        } else {
                            a0 = -UAPI_EBADF;
                        }
                    } else if (userland_eventfd_is_fd(userland_fd_host(uctx(), (int)fd))) {
                        /* anon_inode, as a kernel reports it: a regular file with
                         * mode 0600 and no size. A guest that validates its
                         * descriptors with fstat() has to see something sane. */
                        memset(&st, 0, sizeof(st));
                        st.st_mode  = S_IFREG | 0600;
                        st.st_nlink = 1;
                        st.st_uid   = (unsigned)uctx()->fake_uid;
                        st.st_gid   = (unsigned)uctx()->fake_gid;
                        a0 = 0;
                    } else if (userland_fd_is_console(uctx(), (int)fd) && uctx()->tty) {
                        /* The run's console: a character device, exactly what
                         * /dev/tty1 and /dev/console report, and with the same
                         * st_rdev. That is what lets ttyname() name it - it
                         * matches the descriptor against the nodes in /dev -
                         * instead of answering "not a tty" for a terminal that
                         * plainly is one. */
                        userland_dev_fill_stat(DEV_CONSOLE, &st);
                        a0 = 0;
                    } else {
                        int hfd = userland_fd_host(uctx(), (int)fd);
                        struct userland_pty* pty = NULL;
                        bool master = false;
                        int dev = -1;
                        if (userland_pty_by_fd(hfd, &pty, &master)) {
                            /* A character device, which is what makes a guest
                             * libc's isatty()-style check true for it. */
                            userland_pty_fill_stat(pty, master, &st);
                            a0 = 0;
                        } else if (userland_dev_by_fd(hfd, &dev)) {
                            userland_dev_fill_stat(dev, &st);
                            a0 = 0;
#if defined(_WIN32)
                        } else if (win_socket_is_fd((int)hfd)) {
                            /* A socket, and on this host the descriptor is a CRT
                             * anchor opened on "NUL" - so the host stat answers a
                             * character device for a perfectly good socket. A
                             * guest that checks the shape walks away from it:
                             * OpenSSH's privilege-separation monitor refuses to
                             * continue unless its monitor socket is S_ISSOCK. */
                            memset(&st, 0, sizeof(st));
#ifndef S_IFSOCK
#define S_IFSOCK 0140000   /* Linux's bit value; the host headers may omit it */
#endif
                            st.st_mode = S_IFSOCK | 0777;
                            st.st_nlink = 1;
                            a0 = 0;
#endif
                        } else {
                            a0 = errno_ret(fstat(hfd, &st));
                            if (a0 == 0) {
                                host_backed = true;
                                mode_store_ensure_loaded();
                                stat_apply_mode_override(&st);
                                rvvm_info("fstat fd=%ld mode=%o dev=%llx ino=%llx",
                                          fd, st.st_mode & 07777u,
                                          (unsigned long long)st.st_dev,
                                          (unsigned long long)st.st_ino);
                            }
                        }
                    }
                    RVVM_TRC(RVVM_TRC_FD, "DBG newfstat fd=%ld ret=%ld host_size=%lld", fd, (long)a0, (long long)st.st_size);
                    uapi_stat_convert(out, &st, host_backed);
                    break;
                }
                case 82: // fsync
                    a0 = errno_ret(fsync(userland_fd_host(uctx(), (int)a0)));
                    break;
                case 83: // fdatasync
                    a0 = errno_ret(fsync(userland_fd_host(uctx(), (int)a0)));
                    break;
                case 88: { // utimensat
                    /* No longer "ignore", because an unconditional success here is
                     * a lie the caller acts on: touch(1) calls utimensat() first
                     * and creates the file only when it answers ENOENT, so a stub
                     * that always succeeded left touch reporting success with
                     * nothing behind it - and every build system that tests a
                     * timestamp believed it. The question this really has to answer
                     * is whether the name is there. */
                    const char* ut_path = to_str(a1);
                    char        ut_abs[UAPI_PATH_MAX];
                    if (ut_path && (ut_path[0] == '/' || (int)a0 == UAPI_AT_FDCWD) &&
                        guest_path_absolutize(ut_abs, sizeof(ut_abs), ut_path)) {
                        rvvm_fs_t     ut_view;
                        rvvm_memfs_t* ut_ref = NULL;
                        char          ut_rel[RVVM_MEMFS_PATH_MAX];
                        if (mount_fs_for(&ut_view, &ut_ref, ut_rel, sizeof(ut_rel), ut_abs)) {
                            /* A tmpfs keeps one time per inode, so a touch there is
                             * ENOENT for a name that is not present - which is what
                             * sends touch on to create it - and a fresh mtime for one
                             * that is. */
                            a0 = -(rvvm_addr_t)rvvm_fs_errno(rvvm_fs_touch(&ut_view, ut_rel));
                            rvvm_memfs_free(ut_ref);
                            break;
                        }
                        /* A host file keeps its own timestamps, and there is no shim
                         * here that sets one on Windows. So this answers the part
                         * that decides what happens next - is the name there - and a
                         * file that is there keeps the time the host gave it. */
                        {
                            struct stat ut_probe;
                            if (stat(wrap_guest_path(path_buf, (int)a0, ut_path), &ut_probe)) {
                                a0 = errno_ret(-1);
                                break;
                            }
                        }
                    }
                    a0 = 0;
                    break;
                }
                case 90: // capget - stub
                    if (a1) {
                        struct uapi_cap_data_struct* cap = to_ptr_wr(a1);
                        memset(cap, 0, sizeof(*cap));
                    }
                    a0 = 0;
                    break;
                case 91: // capset - ignore
                    a0 = 0;
                    break;
                case 93: // exit
                    RVVM_TRC(RVVM_TRC_SYS, "sys_exit(%ld) ctx=%p thread=%p main=%p match=%d",
                              (long)a0, (void*)uctx(), (void*)thread,
                              (void*)uctx()->userland_main_thread,
                              (int)(thread == uctx()->userland_main_thread));
                    if (thread == uctx()->userland_main_thread) {
                        // Linux semantics: main thread exit terminates the process
                        userland_exit_process(uctx(), (int)a0, thread);
                    } else {
                        // Secondary thread exit: stop this vCPU only
                        atomic_store_uint32(&thread->finished, 1);
                    }
                    break;
                case 94: // exit_group
                    RVVM_TRC(RVVM_TRC_SYS, "sys_exit_group(%ld) ctx=%p", (long)a0, (void*)uctx());
                    userland_exit_process(uctx(), (int)a0, thread);
                    break;
                case 96: // set_tid_address
                    thread->child_cleartid = to_ptr(a0);
                    a0 = atomic_load_uint32(&thread->tid);
                    break;
                case 98: // futex
                {
                    uint32_t* faddr = to_ptr_wr(a0);
                    RVVM_TRC(RVVM_TRC_SYS, "DBG futex: uaddr=%llx op=%llx val=%llx timeout=%llx uaddr2=%llx val3=%llx word=%x ra=%llx sp=%llx",
                              (long long)a0, (long long)a1, (long long)a2, (long long)a3, (long long)a4, (long long)a5,
                              faddr ? *faddr : 0xdeadbeef,
                              (long long)rvvm_read_cpu_reg(cpu, RVVM_REGID_X0 + 1),
                              (long long)rvvm_read_cpu_reg(cpu, RVVM_REGID_X0 + 2));
                    a0 = rvvm_sys_futex(faddr, a1, a2, (const struct uapi_timespec*)to_ptr(a3), to_ptr(a4), a5);
                    break;
                }
                case 99: // set_robust_list
                    // TODO: Implement this
                    rvvm_info("sys_set_robust_list(%lx, %lx)", a0, a1);
                    a0 = 0;
                    break;
                case 101: // nanosleep
                {
                    struct timespec req, rem = { 0, 0 };
                    struct uapi_timespec* grem = to_ptr(a1);
                    if (!uapi_ts_to_host(&req, to_ptr(a0))) {
                        a0 = -UAPI_EFAULT;
                        break;
                    }
                    /* The sleep is the emulator's, not the host's: a guest
                     * parked here has to be reachable by a signal (see
                     * userland_sleep_until), and only an emulator-side sleep
                     * can be. */
                    uint64_t left = userland_sleep_until(userland_monotonic_ns() +
                                                         (uint64_t)req.tv_sec * 1000000000ULL +
                                                         (uint64_t)req.tv_nsec);
                    if (left) {
                        rem.tv_sec  = (time_t)(left / 1000000000ULL);
                        rem.tv_nsec = (long)(left % 1000000000ULL);
                        a0 = -UAPI_EINTR;
                    } else {
                        a0 = 0;
                    }
                    // rem is only filled in when the sleep is interrupted, but
                    // the guest gets it either way
                    if (grem) {
                        uapi_ts_from_host(grem, &rem);
                    }
                    break;
                }
                case 103: // setitimer
                {
                    struct itimerval newval = { 0 }, oldval = { 0 };
                    struct uapi_itimerval* gnew = to_ptr(a1);
                    struct uapi_itimerval* gold = to_ptr_wr(a2);
                    rvvm_info("sys_setitimer(%lx, %lx, %lx)", a0, a1, a2);
                    /* ITIMER_REAL is ours (see userland_setitimer_real). The
                     * CPU-time timers would need per-thread accounting this
                     * userland does not keep, and an EINVAL is what a guest can
                     * act on - an ENOSYS (what the host's stub answers on win32)
                     * it cannot. */
                    if (a0 == UAPI_ITIMER_REAL) {
                        a0 = userland_setitimer_real(uctx(), gnew, gold);
                        break;
                    }
                    a0 = -UAPI_EINVAL;
                    break;
                }
                case 113: // clock_gettime
                {
                    struct timespec ts;
                    rvvm_info("sys_clock_gettime(%lx, %lx)", a0, a1);
                    int ret = clock_gettime(a0, &ts);
                    if (ret == 0) {
                        /* The guest's monotonic clocks start at its own run,
                         * not when the host booted. Rebase only the clocks
                         * measured from boot; REALTIME and the CPU-time clocks
                         * keep their host answers. */
                        switch ((int)a0) {
                        case RVVM_CLOCK_MONOTONIC:
                        case RVVM_CLOCK_MONOTONIC_RAW:
                        case RVVM_CLOCK_MONOTONIC_COARSE:
                        case RVVM_CLOCK_BOOTTIME: {
                            uint64_t ns = (uint64_t)ts.tv_sec * 1000000000ULL +
                                          (uint64_t)ts.tv_nsec;
                            uint64_t base = uctx()->run_start_ns;
                            ns = ns > base ? ns - base : 0;
                            ts.tv_sec  = (time_t)(ns / 1000000000ULL);
                            ts.tv_nsec = (long)(ns % 1000000000ULL);
                            break;
                        }
                        default:
                            break;
                        }
                        // A NULL target has nothing to write back to; that is
                        // not worth faulting on, POSIX allows it for getres/clock_gettime alike
                        struct uapi_timespec* out = to_ptr_wr(a1);
                        if (out) {
                            uapi_ts_from_host(out, &ts);
                        }
                    }
                    a0 = errno_ret(ret);
                    break;
                }
                case 114: // clock_getres
                {
                    struct timespec ts;
                    int ret;
                    rvvm_info("sys_clock_getres(%lx, %lx)", a0, a1);
                    ret = clock_getres(a0, &ts);
                    if (ret == 0) {
                        struct uapi_timespec* out = to_ptr_wr(a1);
                        if (out) {
                            uapi_ts_from_host(out, &ts);
                        }
                    }
                    a0 = errno_ret(ret);
                    break;
                }
#ifdef __linux__
                case 115: // clock_nanosleep
                {
                    struct timespec req, rem = { 0, 0 };
                    struct uapi_timespec* grem = to_ptr(a3);
                    rvvm_info("sys_clock_nanosleep(%lx, %lx, %lx, %lx)", a0, a1, a2, a3);
                    if (!uapi_ts_to_host(&req, to_ptr(a2))) {
                        a0 = -UAPI_EFAULT;
                        break;
                    }
                    /* Same reason as nanosleep: the wait has to be reachable by
                     * a signal, so it is the emulator's own. */
                    uint64_t ns = (uint64_t)req.tv_sec * 1000000000ULL + (uint64_t)req.tv_nsec;
                    uint64_t deadline = userland_monotonic_ns() + ns;
                    if (a1 & 0x1) {
                        /* TIMER_ABSTIME: the target is on the guest's clock,
                         * which is not the one the wait is measured with. A
                         * monotonic target is guest uptime, so add the run's
                         * host start; a realtime target needs the host's
                         * realtime-to-monotonic offset. */
                        switch ((int)a0) {
                        case RVVM_CLOCK_MONOTONIC:
                        case RVVM_CLOCK_MONOTONIC_RAW:
                        case RVVM_CLOCK_MONOTONIC_COARSE:
                        case RVVM_CLOCK_BOOTTIME:
                            deadline = ns + uctx()->run_start_ns;
                            break;
                        default: {
                            struct timespec rt = {0}, mo = {0};
                            clock_gettime(CLOCK_REALTIME, &rt);
                            clock_gettime(CLOCK_MONOTONIC, &mo);
                            int64_t offset = (int64_t)((uint64_t)mo.tv_sec * 1000000000ULL + mo.tv_nsec) -
                                             (int64_t)((uint64_t)rt.tv_sec * 1000000000ULL + rt.tv_nsec);
                            deadline = (uint64_t)((int64_t)ns + offset);
                            break;
                        }
                        }
                    }
                    uint64_t left = userland_sleep_until(deadline);
                    if (left) {
                        if (!(a1 & 0x1)) {
                            /* Only the relative form reports what is left - an
                             * absolute one is asked for a deadline, not for a
                             * duration. */
                            rem.tv_sec  = (time_t)(left / 1000000000ULL);
                            rem.tv_nsec = (long)(left % 1000000000ULL);
                        }
                        a0 = -UAPI_EINTR;
                    } else {
                        a0 = 0;
                    }
                    if (grem) {
                        uapi_ts_from_host(grem, &rem);
                    }
                    break;
                }
#endif
                case 118: // sched_setparam - ignore
                case 119: // sched_setscheduler - ignore
                case 120: // sched_getscheduler - ignore
                    a0 = 0;
                    break;
                case 121: { // sched_getparam - stub
                    if (a1) {
                        struct uapi_sched_param* param = to_ptr_sz_wr(a1, sizeof(*param));
                        if (!param) {
                            a0 = -UAPI_EFAULT;
                            break;
                        }
                        memset(param, 0, sizeof(*param));
                    }
                    a0 = 0;
                    break;
                }
                case 122: // sched_setaffinity - ignore
                    a0 = 0;
                    break;
                case 123: { // sched_getaffinity - pass through the host affinity mask,
                    // guest allocators (f.e. Zig SmpAllocator) size per-CPU arenas by it
                    // A mask shorter than one word cannot hold a single CPU; the
                    // kernel rejects the size before it ever looks at the pointer
                    if (a1 < sizeof(unsigned long)) {
                        a0 = -UAPI_EINVAL;
                        break;
                    }
                    // The mask is not optional (there is nothing to report into
                    // and no way to answer the question without writing it)
                    void* mask = to_ptr_sz_wr(a2, a1);
                    if (!mask) {
                        a0 = -UAPI_EFAULT;
                        break;
                    }
                    memset(mask, 0, a1);
                    cpu_set_t host_mask;
                    CPU_ZERO(&host_mask);
                    if (!sched_getaffinity(0, sizeof(host_mask), &host_mask)) {
                        size_t copy_len = sizeof(host_mask) < a1 ? sizeof(host_mask) : a1;
                        memcpy(mask, &host_mask, copy_len);
                    } else {
                        *(uint8_t*)mask = 1;
                    }
                    // Syscall ABI: return the amount of bytes written into the mask
                    a0 = sizeof(unsigned long);
                    break;
                }
                case 124: // sched_yield
                    sleep_ms(0);
                    a0 = 0;
                    break;
                case 125: // sched_get_priority_max - ignore
                case 126: // sched_get_priority_min - ignore
                    a0 = 0;
                    break;
                case 129: // kill
                    RVVM_TRC(RVVM_TRC_SIGNAL, "sys_kill(%lx, %lx)", a0, a1);
                    a0 = userland_signal_pid(uctx(), thread, (int32_t)a0, (uint32_t)a1);
                    break;
                case 130: // tkill
                    RVVM_TRC(RVVM_TRC_SIGNAL, "sys_tkill(%lx, %lx)", a0, a1);
                    /* Thread-directed: a guest handler cannot be run on one
                     * particular thread, so the signal routes through the process
                     * that owns the tid (see userland_signal_tid). */
                    a0 = userland_signal_tid(uctx(), thread, (int32_t)a0, (uint32_t)a1);
                    break;
                case 131: // tgkill
                    RVVM_TRC(RVVM_TRC_SIGNAL, "sys_tgkill(%lx, %lx, %ld)", a0, a1, a2);
                    a0 = userland_signal_pid(uctx(), thread, (int32_t)a0, (uint32_t)a2);
                    break;
                case 132: { // sigaltstack
                    /* CPython's faulthandler calls this at startup and refuses
                     * to install its SIGSEGV handler when it answers ENOSYS.
                     * The stack is a guest address range: only a frame placement
                     * decision is made here, no host stack is ever switched.
                     *
                     * The arguments are sigaltstack(ss, old_ss) in a0/a1, like
                     * every other syscall. Reading them from a1/a2 made the
                     * faulthandler call site - which passes (stack, NULL) -
                     * store no stack at all, while the "old stack" record went
                     * through a2, a register the caller never set on a 2-argument
                     * call. That wrote sp/flags/size (all zero on the first
                     * call) over whatever stale pointer a2 held; in practice one
                     * 24-byte struct landed in the interpreter's .rodata and
                     * zeroed five sysconf jump-table entries, the page-size one
                     * among them, so the first sysconf(_SC_PAGESIZE) jumped into
                     * the middle of that table. */
                    rvvm_userland_t* ctx = uctx();
                    struct uapi_sigaltstack* ss = a0 ? to_ptr_sz(a0, sizeof(*ss)) : NULL;
                    struct uapi_sigaltstack* old = a1 ? to_ptr_sz_wr(a1, sizeof(*old)) : NULL;
                    rvvm_info("sys_sigaltstack(%lx, %lx)", a0, a1);
                    if ((a0 && !ss) || (a1 && !old)) {
                        a0 = -UAPI_EFAULT;
                        break;
                    }
                    if (old) {
                        old->sp    = ctx->altstack_sp;
                        old->size  = ctx->altstack_size;
                        old->flags = ctx->altstack_flags |
                                     (ctx->altstack_on ? UAPI_SS_ONSTACK : 0);
                    }
                    if (ss) {
                        if (ctx->altstack_on) {
                            a0 = -UAPI_EPERM;
                            break;
                        }
                        if ((ss->flags & UAPI_SS_DISABLE) || !ss->sp || !ss->size) {
                            ctx->altstack_sp    = 0;
                            ctx->altstack_size  = 0;
                            ctx->altstack_flags = UAPI_SS_DISABLE;
                        } else if (ss->size < UAPI_MINSIGSTKSZ ||
                                   !to_ptr_sz(ss->sp, ss->size)) {
                            a0 = -UAPI_ENOMEM;
                            break;
                        } else {
                            ctx->altstack_sp    = ss->sp;
                            ctx->altstack_size  = ss->size;
                            ctx->altstack_flags = ss->flags & ~UAPI_SS_ONSTACK;
                        }
                    }
                    a0 = 0;
                    break;
                }
                case 133: { // rt_sigsuspend
                    /* Wait for a signal, then return -EINTR so the vCPU reaches
                     * its delivery boundary and the handler runs.
                     *
                     * It has to actually block. A shell's job-control wait loop
                     * parks here between unblocking SIGCHLD and the handler, and
                     * returning EINTR immediately turns that into a busy loop
                     * that never notices the signal it is waiting for - which is
                     * how an interactive shell with job control on could hang a
                     * whole session.
                     *
                     * The mask itself is not modelled (the handlers are
                     * emulator-side), so this waits for the one pending slot
                     * userland_deliver_signal() posts - which is what a handler
                     * needs, and what a SIGCHLD from a finished or stopped job
                     * wakes. */
                    rvvm_userland_t* ctx = uctx();
                    rvvm_info("sys_rt_sigsuspend(%lx, %lx)", a0, a1);
                        RVVM_TRC(RVVM_TRC_JOB, "job: rt_sigsuspend(pid=%u) blocking",
                                  thread->proc ? thread->proc->pid : 0);
                    while (!atomic_load_uint32(&ctx->sig_pending) &&
                           !atomic_load_uint32(&thread->finished) &&
                           !atomic_load_uint32(&ctx->userland_suspend) &&
                           !atomic_load_uint32(&ctx->userland_stop_req) &&
                           !atomic_load_uint32(&ctx->tty_in_eof)) {
                        /* The pending slot is only written by another thread
                         * (userland_deliver_signal), so there is nothing to
                         * poll but the event it wakes. */
                        rvvm_event_wait(&ctx->tty_in_event, USERLAND_WAIT_POLL_NS);
                    }
                        RVVM_TRC(RVVM_TRC_JOB, "job: rt_sigsuspend woke (pending=%u sat=%u stop=%u fin=%u)",
                                  atomic_load_uint32(&ctx->sig_pending),
                                  atomic_load_uint32(&ctx->sig_inflight),
                                  atomic_load_uint32(&ctx->userland_stop_req),
                                  atomic_load_uint32(&thread->finished));
                    a0 = -UAPI_EINTR;
                    break;
                }
                case 134: { // rt_sigaction
                    rvvm_userland_t* ctx = uctx();
                    struct sigaction sa = {0};
                    rvvm_info("sys_rt_sigaction(%ld, %lx, %lx, %lx)", a0, a1, a2, a3);
                    if (a0 < STATIC_ARRAY_SIZE(ctx->siga)) {
                        /* a3 is the guest's *sigset* size (8 bytes), not the
                         * size of struct sigaction. Using it as the copy length
                         * used to transfer only the handler and leave flags and
                         * mask zero - which is why SA_ONSTACK, SA_RESTART and
                         * SA_SIGINFO never reached the guest's signal table.
                         * The whole uapi struct is 24 bytes; copy all of it. */
                        size_t copy_len = sizeof(ctx->siga[0]);
                        void* old = a2 ? to_ptr_sz_wr(a2, copy_len) : NULL;
                        const void* act = a1 ? to_ptr_sz(a1, copy_len) : NULL;
                        if (a3 < sizeof(uint64_t)) {
                            a0 = -UAPI_EINVAL;
                            break;
                        }
                        if ((a2 && !old) || (a1 && !act)) {
                            a0 = -UAPI_EFAULT;
                            break;
                        }
                        if (old) memcpy(old, &ctx->siga[a0], copy_len);
                        if (act) {
                            memcpy(&ctx->siga[a0], act, copy_len);
                            rvvm_info("rt_sigaction sig=%ld handler=%llx flags=%lx mask=%lx",
                                      a0, (unsigned long long)ctx->siga[a0].handler,
                                      (unsigned long)ctx->siga[a0].flags,
                                      (unsigned long)ctx->siga[a0].mask);

                            // Register a shim signal handler
                            if (a0 != 11) {
                                memcpy(&sa.sa_mask, &ctx->siga[a0].mask, 8);
                                sa.sa_flags = ctx->siga[a0].flags & ~SA_SIGINFO;
                                sa.sa_handler = to_ptr(ctx->siga[a0].handler);
                                if (sa.sa_handler != SIG_DFL && sa.sa_handler != SIG_IGN) {
                                    sa.sa_handler = sig_handler;
                                }
                                sigaction(a0, &sa, NULL);
                            }
                        }
                        a0 = 0;
                    } else {
                        a0 = -UAPI_EINVAL;
                    }
                    break;
                }
                case 135: { // rt_sigprocmask
                    /* The mask itself is not modelled - except for one thing it
                     * decides: a handler that longjmps out instead of returning
                     * through the frame's rt_sigreturn (busybox ash's SIGINT
                     * handler does exactly that, via raise_interrupt()) leaves
                     * sig_inflight set, and on a real kernel the thread's mask
                     * would stay blocked with it. What clears it there is the
                     * guest unblocking the signal itself - ash's INT_ON, which
                     * wraps every read_line_input(). Without that, the next ^C
                     * would sit in sig_pending forever and turn every poll() in
                     * the session into an instant EINTR: a shell that answers no
                     * more keys, with the whole session spinning. */
                    rvvm_userland_t* ctx = uctx();
                    int how = (int)a0;
                    const uint64_t* set = (a1 && a3 >= sizeof(uint64_t)) ? to_ptr(a1) : NULL;
                    uint64_t*       old = (a2 && a3 >= sizeof(uint64_t)) ? to_ptr_wr(a2) : NULL;
                    rvvm_info("sys_rt_sigprocmask(%ld, %lx, %lx, %lx)", (long)a0, (unsigned long)a1,
                              (unsigned long)a2, (unsigned long)a3);
                    /* Never give the guest's oldset to the host sigprocmask:
                     * this host's sigset_t is 16 bytes (winposix/include/
                     * signal.h) where the guest's is 8, so a sigaction() query
                     * would write eight bytes past a stack buffer. CPython's
                     * PyOS_getsig() did exactly that at startup and died in
                     * __stack_chk_fail with a corrupted canary. The mask is not
                     * modelled anyway (see the comment above), so keep it in
                     * the guest's own shape and answer from here. */
                    if ((a1 && !set) || (a2 && !old)) {
                        a0 = -UAPI_EFAULT;
                        break;
                    }
                    if (old) {
                        *old = ctx->sig_mask;
                    }
                    if (set) {
                        if (how == UAPI_SIG_BLOCK || how == SIG_BLOCK) {
                            ctx->sig_mask |= *set;
                        } else if (how == UAPI_SIG_UNBLOCK || how == SIG_UNBLOCK) {
                            ctx->sig_mask &= ~*set;
                        } else if (how == UAPI_SIG_SETMASK || how == SIG_SETMASK) {
                            ctx->sig_mask = *set;
                        }
                    }
                    if (set && atomic_load_uint32(&ctx->sig_inflight)) {
                        uint32_t inflight = atomic_load_uint32(&ctx->sig_inflight_sig);
                        if (inflight) {
                            bool in_set = (set[(inflight - 1) >> 6] &
                                           (1ULL << ((inflight - 1) & 63))) != 0;
                            bool unblocked = (how == UAPI_SIG_UNBLOCK && in_set) ||
                                             (how == UAPI_SIG_SETMASK && !in_set);
                            if (unblocked) {
                                RVVM_TRC(RVVM_TRC_SIGNAL, "sig: %u unblocked by the guest: handler gate released",
                                          inflight);
                                atomic_store_uint32(&ctx->sig_inflight, 0);
                                atomic_store_uint32(&ctx->sig_inflight_sig, 0);
                            }
                        }
                    }
                    a0 = 0;
                    break;
                }
                case 137: { // rt_sigtimedwait_time32
                    /* The one process-wide pending slot is the whole signal
                     * queue here (see userland_deliver_signal), so this waits
                     * for that slot and hands the signal to the caller instead
                     * of to a handler - which is what a program blocking in
                     * sigwait()/sigtimedwait() is asking for. */
                    rvvm_userland_t* ctx = uctx();
                    const uint64_t* set = to_ptr(a0);
                    void* info = to_ptr_wr(a1);
                    const struct uapi_timespec32* tmo = to_ptr(a2);
                    uint64_t deadline = 0;
                    bool     timed = tmo != NULL;
                    if (timed) {
                        deadline = userland_monotonic_ns() +
                                   (uint64_t)tmo->tv_sec * 1000000000ULL +
                                   (uint64_t)tmo->tv_nsec;
                    }
                    a0 = -UAPI_EAGAIN;
                    for (;;) {
                        uint32_t sig = atomic_load_uint32(&ctx->sig_pending);
                        if (sig && (!set || (set[sig >> 6] & (1ULL << (sig & 63))))) {
                            atomic_store_uint32(&ctx->sig_pending, 0);
                            if (info) {
                                memset(info, 0, 128);
                                *(int32_t*)info = (int32_t)sig;
                            }
                            a0 = sig;
                            break;
                        }
                        uint64_t now = userland_monotonic_ns();
                        if (timed && now >= deadline) {
                            break;   // -EAGAIN, as the timeout reports
                        }
                        rvvm_event_wait(&ctx->tty_in_event,
                                        timed ? (deadline - now) : RVVM_EVENT_INFINITE);
                        if (atomic_load_uint32(&ctx->userland_suspend) ||
                            atomic_load_uint32(&ctx->tty_in_eof)) {
                            break;
                        }
                    }
                    break;
                }
                case 139: { // rt_sigreturn
                    // The trampoline inside the signal frame issues this with
                    // SP on the frame. The restore itself happens at the
                    // wrap-loop boundary (flagged here) - the a0/PC writeback
                    // after this switch would otherwise clobber it.
                    atomic_store_uint32(&uctx()->sig_return, 1);
                    a0 = 0;
                    break;
                }
                case 140: // setpriority - ignore
                    a0 = 0;
                    break;
                case 144: // setgid
                    a0 = rvvm_sys_setgid(a0);
                    break;
                case 146: // setuid
                    a0 = rvvm_sys_setuid(a0);
                    break;
                case 147: // setresuid
                    a0 = rvvm_sys_setresuid((int)a0, (int)a1, (int)a2);
                    break;
                case 148: { // getresuid - semi stub
                    // Linux has no optional out-parameters here - all three must
                    // be writable, a NULL is EFAULT rather than "don't report it"
                    int* ruid = to_ptr_sz_wr(a0, sizeof(int));
                    int* euid = to_ptr_sz_wr(a1, sizeof(int));
                    int* suid = to_ptr_sz_wr(a2, sizeof(int));
                    if (!ruid || !euid || !suid) {
                        a0 = -UAPI_EFAULT;
                    } else {
                        a0 = rvvm_sys_getresuid(ruid, euid, suid);
                    }
                    break;
                }
                case 149: // setresgid
                    a0 = rvvm_sys_setresgid((int)a0, (int)a1, (int)a2);
                    break;
                case 150: { // getresgid - semi stub
                    // Same as getresuid: every pointer is required
                    int* rgid = to_ptr_sz_wr(a0, sizeof(int));
                    int* egid = to_ptr_sz_wr(a1, sizeof(int));
                    int* sgid = to_ptr_sz_wr(a2, sizeof(int));
                    if (!rgid || !egid || !sgid) {
                        a0 = -UAPI_EFAULT;
                    } else {
                        a0 = rvvm_sys_getresgid(rgid, egid, sgid);
                    }
                    break;
                }
                case 151: // setfsuid - ignore
                    a0 = rvvm_sys_getuid();
                    break;
                case 152: // setfsgid - ignore
                    a0 = rvvm_sys_getgid();
                    break;
                case 153: // times
                    rvvm_info("sys_times(%lx)", a0);
                    {
                        /* The CPU times are the host's process accounting; the
                         * return value is "ticks since boot", and the guest's
                         * boot is the run start, not the host's. The buffer is
                         * the guest's 64-bit struct tms, converted field by
                         * field (the host's clock_t may be 32-bit). */
                        struct tms tms;
                        clock_t    host_ticks = times(&tms);
                        if (host_ticks == (clock_t)-1) {
                            a0 = errno_ret(-1);
                            break;
                        }
                        if (a0) {
                            struct uapi_tms* out = to_ptr_sz_wr(a0, sizeof(*out));
                            if (!out) {
                                a0 = -UAPI_EFAULT;
                                break;
                            }
                            out->utime  = (int64_t)tms.tms_utime;
                            out->stime  = (int64_t)tms.tms_stime;
                            out->cutime = (int64_t)tms.tms_cutime;
                            out->cstime = (int64_t)tms.tms_cstime;
                        }
                        /* USER_HZ is 100 on the guest (and in the win32 shim). */
                        a0 = (rvvm_addr_t)(guest_uptime_ns() / 10000000ULL);
                    }
                    break;
                case 154: // setpgid
                    rvvm_info("sys_setpgid(%lx, %lx)", a0, a1);
                    a0 = userland_setpgid(uctx(), thread, (int32_t)a0, (int32_t)a1);
                    break;
                case 155: // getpgid - and getpgrp, which is the same call with pid 0
                    rvvm_info("sys_getpgid(%lx)", a0);
                    a0 = userland_proc_id_query(uctx(), thread, (int32_t)a0, false);
                    break;
                case 156: // getsid
                    rvvm_info("sys_getsid(%lx)", a0);
                    a0 = userland_proc_id_query(uctx(), thread, (int32_t)a0, true);
                    break;
                case 157: // setsid
                    rvvm_info("sys_setsid()");
                    a0 = userland_setsid(uctx(), thread->proc);
                    break;
                case 158: // getgroups
                    RVVM_TRC(RVVM_TRC_SYS, "sys_getgroups(%lx, %lx)", a0, a1);
                    a0 = errno_ret(getgroups(a0, to_ptr_wr(a1)));
                    break;
                case 159: // setgroups
                    if (uctx()->fake_root) {
                        a0 = 0;
                    } else {
                        a0 = errno_ret(setgroups(a0, to_ptr(a1)));
                    }
                    break;
                case 160: { // newuname
                    rvvm_info("sys_newuname(%lx)", a0);
                    if (a0) {
                        struct uapi_new_utsname name = {
                #if defined(_WIN32)
                            .sysname = "RVVM/Userland-NT",
                #else
                            .sysname = "RVVM/Userland",
                #endif
                            .release = RVVM_VERSION " " __DATE__,
                            /* The host build's git describe is host metadata;
                             * the guest only needs a stable identity. */
                            .version = "RVVM userland",
                            .machine = "riscv64",
                        };
                        userland_utsns_name(uctx()->utsns, name.nodename,
                                            name.domainname,
                                            sizeof(name.nodename));
                        struct uapi_new_utsname* out = to_ptr_sz_wr(a0, sizeof(*out));
                        if (!out) {
                            a0 = -UAPI_EFAULT;
                            break;
                        }
                        memcpy(out, &name, sizeof(name));
                        a0 = 0;
                    }
                    break;
                }
                case 161: { // sethostname
                    /* Per UTS namespace, never the host's: the guest owns its
                     * name, and a non-root guest gets the kernel's EPERM. */
                    if (uctx()->fake_euid != 0) {
                        a0 = -UAPI_EPERM;
                        break;
                    }
                    const uint8_t* src = a0 ? to_ptr(a0) : NULL;
                    if (!src || !uctx()->utsns) {
                        a0 = -UAPI_EFAULT;
                        break;
                    }
                    size_t len = a1 < sizeof(uctx()->utsns->hostname) - 1
                               ? (size_t)a1 : sizeof(uctx()->utsns->hostname) - 1;
                    spin_lock(&uctx()->utsns->lock);
                    memcpy(uctx()->utsns->hostname, src, len);
                    uctx()->utsns->hostname[len] = '\0';
                    spin_unlock(&uctx()->utsns->lock);
                    a0 = 0;
                    break;
                }
                case 162: { // setdomainname
                    if (uctx()->fake_euid != 0) {
                        a0 = -UAPI_EPERM;
                        break;
                    }
                    const uint8_t* src = a0 ? to_ptr(a0) : NULL;
                    if (!src || !uctx()->utsns) {
                        a0 = -UAPI_EFAULT;
                        break;
                    }
                    size_t len = a1 < sizeof(uctx()->utsns->domainname) - 1
                               ? (size_t)a1 : sizeof(uctx()->utsns->domainname) - 1;
                    spin_lock(&uctx()->utsns->lock);
                    memcpy(uctx()->utsns->domainname, src, len);
                    uctx()->utsns->domainname[len] = '\0';
                    spin_unlock(&uctx()->utsns->lock);
                    a0 = 0;
                    break;
                }
                case 165: // getrusage
                    rvvm_info("sys_getrusage(%lx, %lx)", a0, a1);
                    a0 = errno_ret(getrusage(a0, to_ptr_wr(a1)));
                    break;
                case 166: { // umask
                    /* Kept per address space rather than handed to the host.
                     * Beyond being per-process on Linux, forwarding it would
                     * reach the CRT's own umask - the one this emulator's file
                     * operations obey - so a guest could loosen the modes of
                     * files the *host* side creates. Nothing consumes the host
                     * value anyway, since the host filesystem carries no POSIX
                     * mode: guest_create_mode() is what makes the mask matter,
                     * and it did not, which is how a private key created as
                     * open(..., 0644) under umask(0177) ended up world-readable
                     * and ssh refused to load it. */
                    rvvm_info("sys_umask(%lx)", a0);
                    uint32_t old = uctx()->umask;
                    uctx()->umask = (uint32_t)a0 & 0777;
                    a0 = old;
                    break;
                }
                    break;
                case 167: // prctl
                    rvvm_info("sys_prctl(%lx, %lx, %lx, %lx, %lx)", a0, a1, a2, a3, a4);
                    //a0 = errno_ret(prctl(a0, a1, a2, a3, a4));
                    a0 = 0;
                    break;
                case 169: { // gettimeofday
                    // a1 is struct timezone* - obsolete: the kernel ignores it
                    // and every libc passes NULL, so accept it and drop it.
                    struct uapi_timeval* tv = a0 ? to_ptr_sz_wr(a0, sizeof(*tv)) : NULL;
                    if (a0 && !tv) {
                        a0 = -UAPI_EFAULT;
                    } else {
                        a0 = tv ? rvvm_sys_gettimeofday(tv) : 0;
                    }
                    break;
                }
                case 172: // getpid
                    /* The guest's own process id, from the registry: a host pid
                     * would be another guest's, or the emulator's own. */
                    a0 = thread->proc ? thread->proc->pid : (rvvm_addr_t)-UAPI_ESRCH;
                    break;
                case 173: // getppid
                    a0 = thread->proc ? thread->proc->ppid : (rvvm_addr_t)-UAPI_ESRCH;
                    break;
                case 174: // getuid
                    a0 = rvvm_sys_getuid();
                    break;
                case 175: // geteuid
                    a0 = rvvm_sys_geteuid();
                    break;
                case 176: // getgid
                    a0 = rvvm_sys_getgid();
                    break;
                case 177: // getegid
                    a0 = rvvm_sys_getegid();
                    break;
                case 178: // gettid
                    a0 = thread->tid;
                    break;
case 179: // sysinfo
                    rvvm_info("sys_sysinfo(%lx)", a0);
                    /* Always synthesized, including on Linux: the host's
                     * sysinfo() would report the host's uptime and RAM. `ps`
                     * (which calls this before walking /proc) gets the run's
                     * own numbers instead. */
                    userland_fill_sysinfo(to_ptr_sz_wr(a0, sizeof(struct uapi_sysinfo)));
                    a0 = 0;
                    break;
                case 194: // shmget
                    rvvm_info("sys_shmget(%lx, %lx, %lx)", a0, a1, a2);
                    a0 = errno_ret(shmget(a0, a1, a2));
                    break;
                case 195: // shmctl
                    // TODO: struct conversion?
                    rvvm_info("sys_shmctl(%ld, %lx, %lx)", a0, a1, a2);
                    a0 = errno_ret(shmctl(a0, a1, to_ptr(a2)));
                    break;
                case 196: // shmat
                    rvvm_info("sys_shmat(%ld, %lx, %lx)", a0, a1, a2);
                    a0 = errno_ret((size_t)shmat(a0, to_ptr(a1), a2));
                    break;
                case 197: // shmdt
                    rvvm_info("sys_shmdt(%lx)", a0);
                    a0 = errno_ret(shmdt(to_ptr(a0)));
                    break;
                case 198: { // socket
                    rvvm_info("sys_socket(%lx, %lx, %lx)", a0, a1, a2);
                    int type = (int)a1;
                    /* SOCK_CLOEXEC / SOCK_NONBLOCK are this ABI's, and the host
                     * socket() would read them as an unknown type: they are
                     * taken off the type and applied on our side. */
                    a0 = errno_ret(socket(a0, a1 & ~UAPI_SOCK_TYPE_MASK, a2));
                    if ((int64_t)a0 >= 0) {
                        int host_fd  = (int)a0;
                        int guest_fd = userland_fd_add(uctx(), host_fd,
                                                       (type & UAPI_SOCK_CLOEXEC) != 0);
                        if (guest_fd < 0) {
                            a0 = -UAPI_EMFILE;
                            break;
                        }
                        a0 = (rvvm_addr_t)guest_fd;
                        userland_fd_set_flags(uctx(), guest_fd,
                                              UAPI_O_RDWR | ((type & UAPI_SOCK_NONBLOCK)
                                                             ? UAPI_O_NONBLOCK : 0));
                        if (type & UAPI_SOCK_NONBLOCK) {
                            userland_socket_set_nonblock(host_fd, true);
                        }
                    }
                    break;
                }
                case 199: { // socketpair
                    rvvm_info("sys_socketpair(%lx, %lx, %lx, %lx)", a0, a1, a2, a3);
                    int type = (int)a1;
                    int* pair = to_ptr_sz_wr(a3, sizeof(int) * 2);
                    a0 = errno_ret(socketpair(a0, a1 & ~UAPI_SOCK_TYPE_MASK, a2, pair));
                    if ((int64_t)a0 >= 0 && pair) {
                        bool cloexec = (type & UAPI_SOCK_CLOEXEC) != 0;
                        uint32_t status = (type & UAPI_SOCK_NONBLOCK) ? UAPI_O_NONBLOCK : 0;
                        int  host0   = pair[0];
                        int  host1   = pair[1];
                        int  guest0  = userland_fd_add(uctx(), host0, cloexec);
                        if (guest0 < 0) {
                            /* userland_fd_add() has already closed host0. */
                            close(host1);
                            a0 = -UAPI_EMFILE;
                            break;
                        }
                        int guest1 = userland_fd_add(uctx(), host1, cloexec);
                        if (guest1 < 0) {
                            userland_fd_close(uctx(), guest0);
                            a0 = -UAPI_EMFILE;
                            break;
                        }
                        pair[0] = guest0;
                        pair[1] = guest1;
                        userland_fd_set_flags(uctx(), guest0, UAPI_O_RDWR | status);
                        userland_fd_set_flags(uctx(), guest1, UAPI_O_RDWR | status);
                        if (status) {
                            /* Both ends get the host's own non-blocking mode: a
                             * guest that asked for it expects read to say EAGAIN
                             * rather than park (see posix_shim.c). */
                            userland_socket_set_nonblock(host0, true);
                            userland_socket_set_nonblock(host1, true);
                        }
                    }
                    break;
                }
                /* The socket calls below all take the guest's number first, and
                 * every one of them goes to the table for the host's. */
                case 200: { // bind
                    /* An AF_UNIX pathname carries a guest path: map it before the
                     * host sees it (see wrap_guest_sockaddr). */
                    char pbuf[UAPI_PATH_MAX];
                    struct uapi_sockaddr_un scratch;
                    unsigned int len = (unsigned int)a2;
                    const void*  sa  = wrap_guest_sockaddr(pbuf, &scratch, to_ptr(a1), &len);
                    rvvm_info("sys_bind(%ld, %lx, %lx)", a0, a1, a2);
                    a0 = errno_ret(bind(userland_fd_host(uctx(), (int)a0), sa, (socklen_t)len));
                    break;
                }
                case 201: // listen
                    rvvm_info("sys_listen(%ld, %lx)", a0, a1);
                    a0 = errno_ret(listen(userland_fd_host(uctx(), (int)a0), a1));
                    break;
                case 202: { // accept
                    int        listen_fd = userland_fd_host(uctx(), (int)a0);
                    void*      sa = to_ptr_wr(a1);
                    socklen_t* lp = to_ptr_wr(a2);
                    rvvm_info("sys_accept(guest %ld, host %d, %lx, %lx)", a0, listen_fd, a1, a2);
                    int wr202 = userland_wait_socket_readable(uctx(), (int)a0, listen_fd);
                    if (wr202 < 0) {
                        a0 = (rvvm_addr_t)wr202;
                        break;
                    }
                    a0 = errno_ret(accept(listen_fd, sa, lp));
                    rvvm_info("  accept -> %ld (errno %d)", (long)a0, (long)a0 < 0 ? errno : 0);
                    if ((int64_t)a0 >= 0) {
                        /* accept(2) has no flag argument: the new descriptor
                         * never carries FD_CLOEXEC, exactly like Linux - and it
                         * is blocking, even when the listener is not. */
                        int host_fd  = (int)a0;
                        int guest_fd = userland_fd_add(uctx(), host_fd, false);
                        if (guest_fd < 0) {
                            a0 = -UAPI_EMFILE;
                            break;
                        }
                        a0 = (rvvm_addr_t)guest_fd;
                        userland_fd_set_flags(uctx(), guest_fd, UAPI_O_RDWR);
                        if (sa && lp) {
                            unsigned int ulen = (unsigned int)*lp;
                            unwrap_guest_sockaddr(sa, &ulen);
                            *lp = (socklen_t)ulen;
                        }
                    }
                    break;
                }
                case 203: { // connect
                    char pbuf[UAPI_PATH_MAX];
                    struct uapi_sockaddr_un scratch;
                    unsigned int len = (unsigned int)a2;
                    const void*  sa  = wrap_guest_sockaddr(pbuf, &scratch, to_ptr(a1), &len);
                    /* Name what was asked for, not just where the bytes live: a
                     * connect() the guest never meant to make is otherwise
                     * indistinguishable from one the host refused. */
                    rvvm_info("sys_connect(%ld, %lx, %lx)",
                              a0, a1, a2);
                    {
                        /* Built as one string and emitted on the traced (not the
                         * INFO) channel on purpose: INFO lines carry no [pid:tid],
                         * and a run interleaves every process's syscalls into the
                         * same stream - a connect belonging to someone else reads
                         * exactly like one belonging to the process you are
                         * chasing. */
                        struct uapi_sockaddr_in probe;
                        unsigned char raw[24];
                        char desc[160];
                        unsigned short fam = 0;
                        unsigned i, n = (len < sizeof(raw)) ? len : sizeof(raw);
                        desc[0] = '\0';
                        memset(&probe, 0, sizeof(probe));
                        memset(raw, 0, sizeof(raw));
                        if (to_ptr_sz(a1, (rvvm_addr_t)n))
                            memcpy(raw, to_ptr(a1), n);
                        memcpy(&probe, raw, sizeof(probe) < n ? sizeof(probe) : n);
                        fam = probe.sin_family;
                        for (i = 0; i < n && i < 16; i += 8) {
                            rvvm_snprintf(desc + strlen(desc), sizeof(desc) - strlen(desc),
                                          "%s%02x %02x %02x %02x %02x %02x %02x %02x",
                                          i ? " " : "", raw[i], raw[i + 1], raw[i + 2],
                                          raw[i + 3], raw[i + 4], raw[i + 5], raw[i + 6],
                                          raw[i + 7]);
                        }
                        if (fam == AF_INET) {
                            unsigned p = ((probe.sin_port & 0xff) << 8) |
                                         ((probe.sin_port >> 8) & 0xff);
                            rvvm_snprintf(desc + strlen(desc), sizeof(desc) - strlen(desc),
                                          " -> inet %u.%u.%u.%u:%u",
                                          probe.sin_addr & 255, (probe.sin_addr >> 8) & 255,
                                          (probe.sin_addr >> 16) & 255,
                                          (probe.sin_addr >> 24) & 255, p);
                        } else if (fam == AF_UNIX) {
                            const struct uapi_sockaddr_un* un = to_ptr(a1);
                            rvvm_snprintf(desc + strlen(desc), sizeof(desc) - strlen(desc),
                                          " -> unix \"%.100s\"", un->sun_path);
                        } else {
                            rvvm_snprintf(desc + strlen(desc), sizeof(desc) - strlen(desc),
                                          " -> family %u", fam);
                        }
                        RVVM_TRC(RVVM_TRC_SYS, "connect fd %ld, %u byte(s): %s",
                                  (long)a0, len, desc);
                    }
                    /* Sliced: a blocking connect() parks for the host's TCP
                     * timeout and cannot be ended by a signal or a teardown. */
                    a0 = errno_ret(userland_connect_interruptible(
                        uctx(), userland_fd_host(uctx(), (int)a0), sa, (socklen_t)len,
                        userland_fd_write_blocks(uctx(), (int)a0), "connect"));
                    break;
                }
                case 204: { // getsockname
                    void*      sa  = to_ptr_wr(a1);
                    socklen_t* lp  = to_ptr_wr(a2);
                    rvvm_info("sys_getsockname(%ld, %lx, %lx)", a0, a1, a2);
                    a0 = errno_ret(getsockname(userland_fd_host(uctx(), (int)a0), sa, lp));
                    if ((int64_t)a0 == 0 && sa && lp) {
                        unsigned int ulen = (unsigned int)*lp;
                        unwrap_guest_sockaddr(sa, &ulen);
                        *lp = (socklen_t)ulen;
                    }
                    break;
                }
                case 205: { // getpeername
                    void*      sa  = to_ptr_wr(a1);
                    socklen_t* lp  = to_ptr_wr(a2);
                    rvvm_info("sys_getpeername(%ld, %lx, %lx)", a0, a1, a2);
                    a0 = errno_ret(getpeername(userland_fd_host(uctx(), (int)a0), sa, lp));
                    if ((int64_t)a0 == 0 && sa && lp) {
                        unsigned int ulen = (unsigned int)*lp;
                        unwrap_guest_sockaddr(sa, &ulen);
                        *lp = (socklen_t)ulen;
                    }
                    break;
                }
                case 206: // sendto
                    // TODO: struct conversion(?)
                    rvvm_info("sys_sendto(%ld, %lx, %lx, %lx, %lx, %lx)", a0, a1, a2, a3, a4, a5);
                    a0 = errno_ret(sendto(userland_fd_host(uctx(), (int)a0),
                                          to_ptr(a1), a2, a3, to_ptr(a4), a5));
                    break;
                case 207: { // recvfrom
                    // TODO: struct conversion(?)
                    rvvm_info("sys_recvfrom(%ld, %lx, %lx, %lx, %lx, %lx)", a0, a1, a2, a3, a4, a5);
                    int hfd207 = userland_fd_host(uctx(), (int)a0);
                    int wr207  = a2 ? userland_wait_socket_readable(uctx(), (int)a0, hfd207) : 0;
                    if (wr207 < 0) {
                        a0 = (rvvm_addr_t)wr207;
                        break;
                    }
                    a0 = errno_ret(recvfrom(hfd207, to_ptr_wr(a1), a2, a3,
                                            to_ptr_wr(a4), to_ptr_wr(a5)));
                    break;
                }
                case 208: // setsockopt
                    rvvm_info("sys_setsockopt(%ld, %lx, %lx, %lx, %lx)", a0, a1, a2, a3, a4);
                    a0 = errno_ret(setsockopt(userland_fd_host(uctx(), (int)a0), a1, a2, to_ptr(a3), a4));
                    break;
                case 209: // getsockopt
                    rvvm_info("sys_getsockopt(%ld, %lx, %lx, %lx, %lx)", a0, a1, a2, a3, a4);
                    a0 = errno_ret(getsockopt(userland_fd_host(uctx(), (int)a0), a1, a2, to_ptr_wr(a3), to_ptr_wr(a4)));
                    break;
                case 210: // shutdown
                    rvvm_info("sys_shutdown(%ld, %lx)", a0, a1);
                    a0 = errno_ret(shutdown(userland_fd_host(uctx(), (int)a0), a1));
                    break;
                case 211: // sendmsg
                case 212: { // recvmsg
                    // struct msghdr embeds three guest pointers plus an iovec array
                    rvvm_info("sys_%smsg(%ld, %lx, %lx)", a7 == 211 ? "send" : "recv", a0, a1, a2);
            const struct uapi_msghdr* gmsg = to_ptr_sz(a1, sizeof(*gmsg));
            if (!gmsg) {
                a0 = -UAPI_EFAULT;
                break;
            }
            /* Recorded gap, deliberately not fixed here. A real recvmsg writes
             * msg_namelen, msg_controllen and msg_flags back into the guest
             * msghdr; there is no reverse translation in this file, so the guest
             * reads whatever it left there. The buffers the *kernel* fills are a
             * different matter and are handled - see rvvm_msghdr_from_guest(),
             * whose name and control translations are writable.
             *
             * The failure direction is fidelity, not corruption: a stale length
             * field, not a wrong address and not a fault. That is a different
             * class from the copy-on-write classification this patch is about, and
             * mixing the two would blur an argument that depends on failures being
             * loud. Left for whoever is chasing recvmsg behaviour, if anyone is. */
                    if (gmsg->iovlen > IOV_HARD_MAX) {
                        a0 = -UAPI_EINVAL;
                        break;
                    }
                    struct iovec  stack_iov[IOV_STACK_MAX] = {0};
                    const struct uapi_iovec* giov = to_ptr_sz(gmsg->iov, gmsg->iovlen * sizeof(*giov));
                    struct iovec* hiov = giov ? rvvm_iovec_from_guest(giov, gmsg->iovlen, stack_iov) : NULL;
                    if (!hiov && gmsg->iovlen) {
                        a0 = -UAPI_EFAULT;
                        break;
                    }
                    struct msghdr hmsg = {0};
                    rvvm_msghdr_from_guest(&hmsg, gmsg, hiov, gmsg->iovlen);
                    if (a7 == 211) {
                        a0 = errno_ret(sendmsg(userland_fd_host(uctx(), (int)a0), &hmsg, a2));
                    } else {
                        int hfd212 = userland_fd_host(uctx(), (int)a0);
                        int wr212  = gmsg->iovlen
                                   ? userland_wait_socket_readable(uctx(), (int)a0, hfd212) : 0;
                        if (wr212 < 0) {
                            rvvm_iovec_release(hiov, stack_iov);
                            a0 = (rvvm_addr_t)wr212;
                            break;
                        }
                        a0 = errno_ret(recvmsg(hfd212, &hmsg, a2));
                    }
                    rvvm_iovec_release(hiov, stack_iov);
                    break;
                }
                case 214: // brk
                    rvvm_info("sys_brk(%lx)", a0);
                    a0 = (size_t)rvvm_sys_brk(a0);
                    break;
                case 215: // munmap
                    rvvm_info("sys_munmap(%lx, %lx)", a0, a1);
                    a0 = rvvm_sys_munmap(a0, a1);
                    break;
                case 216: { // mremap
                    rvvm_info("sys_mremap(%lx, %lx, %lx, %lx, %lx)", a0, a1, a2, a3, a4);
                    /* Growing in place is only valid while nothing is mapped
                     * right after the old range, which this allocator does not
                     * track - only honour the relocating form. */
                    if (!(a3 & UAPI_MREMAP_MAYMOVE)) {
                        a0 = -UAPI_ENOMEM;
                        break;
                    }
                    size_t copy_len = EVAL_MIN(a1, a2);
                    const void* old = to_ptr_sz(a0, copy_len);
                    if (!old) {
                        a0 = -UAPI_EFAULT;
                        break;
                    }
                    rvvm_addr_t new_addr = 0;
                    spin_lock(&uctx()->guest_lock);
                    bool ok = guest_range_alloc(&new_addr, 0, a2, false);
                    spin_unlock(&uctx()->guest_lock);
                    if (!ok) {
                        a0 = -UAPI_ENOMEM;
                        break;
                    }
                    memcpy(to_ptr_wr(new_addr), old, copy_len);
                    if (a2 > a1) {
                        memset(to_ptr_wr(new_addr + a1), 0, a2 - a1);
                    }
                    spin_lock(&uctx()->guest_lock);
                    guest_range_free(a0, a1);
                    spin_unlock(&uctx()->guest_lock);
                    a0 = new_addr;
                    break;
                }
                case 220: // clone
                    rvvm_info("sys_clone(%lx, %lx, %lx, %lx, %lx)", a0, a1, a2, a3, a4);
                    if (getenv("RVVM_USER_NO_THREADS")) {
                        // Experimental knob: force the guest single-threaded
                        a0 = -UAPI_EAGAIN;
                        break;
                    }
                    a0 = rvvm_sys_clone(thread, cpu, a0, a1, to_ptr_wr(a2), a3, to_ptr_wr(a4));
                    break;
                case 221: { // execve
                    /* Replace this process's image in place - see
                     * rvvm_sys_execve(). The emulator host is not re-executed, so
                     * the guest keeps its pid, its descriptors and its run. */
                    if (rvvm_sys_execve(cpu, thread, path_buf, a0, a1, a2)) {
                        /* The image is replaced and the hart already points at its
                         * entry: the normal return path below would write a return
                         * value into a process that no longer exists, and advance
                         * PC past the new program's first instruction. */
                        exec_retarget = true;
                    } else {
                        // Bad pointers, or an image that cannot be loaded
                        a0 = errno_ret(-1);
                    }
                    break;
                }
                case 222: // mmap
                    /* A file-backed mapping names a descriptor, so the guest's
                     * number goes to the table before the host reads it. */
                    a0 = rvvm_sys_mmap(a0, a1, a2, a3, userland_fd_host(uctx(), (int)a4), a5);
                    break;
                case 223: // fadvise64_64 - ignore
                    a0 = 0;
                    break;
                case 226: // mprotect
                    rvvm_info("sys_mprotect(%lx, %lx, %x)", a0, a1, a2);
                    /* Guest code is interpreted rather than executed natively,
                     * so guest page protections are not enforced. Changing the
                     * host protection of the shared guest buffer would only
                     * break the emulator's own access to it. */
                    a0 = 0;
                    break;
#if defined(__linux__) || defined(_WIN32)
                case 233: // madvise
                    rvvm_info("sys_madvise(%lx, %lx, %lx)", a0, a1, a2);
                    a0 = 0;
                    break;
                case 242: { // accept4
                    // TODO: struct conversion(?)
                    rvvm_info("sys_accept4(%ld, %lx, %lx, %lx)", a0, a1, a2, a3);
                    int flags = (int)a3;
                    /* Same as socket(): the ABI's flags are taken off the host
                     * call and applied here. */
                    int lsock242 = userland_fd_host(uctx(), (int)a0);
                    int wr242    = userland_wait_socket_readable(uctx(), (int)a0, lsock242);
                    if (wr242 < 0) {
                        a0 = (rvvm_addr_t)wr242;
                        break;
                    }
                    a0 = errno_ret(accept4(lsock242, to_ptr_wr(a1), to_ptr_wr(a2),
                                           a3 & ~UAPI_SOCK_TYPE_MASK));
                    if ((int64_t)a0 >= 0) {
                        int host_fd  = (int)a0;
                        int guest_fd = userland_fd_add(uctx(), host_fd,
                                                       (flags & UAPI_SOCK_CLOEXEC) != 0);
                        if (guest_fd < 0) {
                            a0 = -UAPI_EMFILE;
                            break;
                        }
                        rvvm_info("accept4: guest_fd=%d -> host_fd=%d (anchor)", guest_fd, host_fd);
                        a0 = (rvvm_addr_t)guest_fd;
                        userland_fd_set_flags(uctx(), guest_fd,
                                              UAPI_O_RDWR | ((flags & UAPI_SOCK_NONBLOCK)
                                                             ? UAPI_O_NONBLOCK : 0));
                        if (flags & UAPI_SOCK_NONBLOCK) {
                            userland_socket_set_nonblock(host_fd, true);
                        }
                    }
                    break;
                }
#endif
                case 258: // riscv_hwprobe
                    a0 = -UAPI_ENOSYS;
                    break;
                case 259: // riscv_flush_icache
                    //rvvm_warn("riscv_flush_icache(%lx, %lx, %lx)", a0, a1, a2);
                    rvvm_flush_icache(cpu->machine, a0, a1 - a0);
                    if (getenv("RVVM_JITDUMP") && a1 > a0) {
                        static int jitdump_seq = 0;
                        char dump_name[128];
                        snprintf(dump_name, sizeof(dump_name), "jitdump_%03d_0x%lx.bin", jitdump_seq++, (unsigned long)a0);
                        int dump_fd = open(dump_name, O_WRONLY | O_CREAT | O_TRUNC, 0644);
                        if (dump_fd >= 0) {
                            const char* dump_src = to_ptr(a0);
                            size_t dump_left = a1 - a0;
                            while (dump_left) {
                                ssize_t dw = write(dump_fd, dump_src, dump_left);
                                if (dw <= 0) break;
                                dump_src += dw; dump_left -= dw;
                            }
                            close(dump_fd);
                        }
                    }
                    a0 = 0;
                    break;
                case 260: { // wait4
                    // TODO: Struct conversion (the rusage argument follows the
                    // guest's 64-bit timeval layout, not the host's)
                    rvvm_info("sys_wait4(%lx, %lx, %lx, %lx)", a0, a1, a2, a3);
                    int* status = a1 ? to_ptr_sz_wr(a1, sizeof(int)) : NULL;
                    if (a1 && !status) {
                        a0 = -UAPI_EFAULT;
                        break;
                    }
                    /* The guest's pids are the emulator's own, so the filter is
                     * resolved in rvvm_sys_wait4() - it is never a host pid. */
                    a0 = rvvm_sys_wait4(uctx(), thread, (int32_t)a0, status, (int)a2, to_ptr_wr(a3));
                    break;
                }
                case 261: { // prlimit64
                    rvvm_info("sys_prlimit64(%lx, %lx, %lx, %lx)", a0, a1, a2, a3);
                    a0 = rvvm_sys_prlimit(a0, (int)a1, to_ptr(a2), to_ptr_wr(a3));
                    break;
                }
#ifdef __linux__
                case 269: // sendmmsg
                    // TODO: Struct conversion
                    rvvm_info("sys_sendmmsg(%ld, %lx, %lx, %lx)", a0, a1, a2, a3);
                    a0 = errno_ret(sendmmsg(userland_fd_host(uctx(), (int)a0), to_ptr(a1), a2, a3));
                    break;
#endif
                case 276: { // renameat2
                    char          rn_src[UAPI_PATH_MAX];
                    char          rn_dst[UAPI_PATH_MAX];
                    rvvm_fs_t     rn_sview;
                    rvvm_fs_t     rn_dview;
                    rvvm_memfs_t* rn_sref = NULL;
                    rvvm_memfs_t* rn_dref = NULL;
                    char          rn_srel[RVVM_MEMFS_PATH_MAX];
                    char          rn_drel[RVVM_MEMFS_PATH_MAX];
                    const char*   from;
                    const char*   to;
                    rvvm_info("sys_renameat2(%ld, %s, %ld, %s, %lx)", a0, to_str(a1), a2, to_str(a3), a4);
                    if (guest_path_abs_of((int)a0, to_str(a1), rn_src, sizeof(rn_src)) &&
                        guest_path_abs_of((int)a2, to_str(a3), rn_dst, sizeof(rn_dst))) {
                        bool s_on = mount_fs_for(&rn_sview, &rn_sref, rn_srel, sizeof(rn_srel), rn_src);
                        bool d_on = mount_fs_for(&rn_dview, &rn_dref, rn_drel, sizeof(rn_drel), rn_dst);
                        if (s_on || d_on) {
                            if (s_on && d_on && rn_sref == rn_dref) {
                                /* The name moves and the inode it names does not:
                                 * one identity, one path rewritten - and the whole
                                 * subtree underneath, which is the O(subtree) the
                                 * module documents. */
                                a0 = -(rvvm_addr_t)rvvm_fs_errno(
                                         rvvm_fs_rename(&rn_sview, rn_srel, rn_drel));
                            } else {
                                /* A rename cannot cross a mount, which is Linux's
                                 * EXDEV - and the reason both sides are asked of
                                 * the table before either is asked of the host. */
                                a0 = -UAPI_EXDEV;
                            }
                            rvvm_memfs_free(rn_sref);
                            rvvm_memfs_free(rn_dref);
                            break;
                        }
                    }
                    from = wrap_guest_path_ex(path_buf, (int)a0, to_str(a1), false);
                    to   = wrap_guest_path_ex(path_buf1, (int)a2, to_str(a3), false);
                    /* rename() moves the link, it never dereferences it. */
                    a0 = errno_ret(renameat(userland_fd_host(uctx(), (int)a0), from,
                                            userland_fd_host(uctx(), (int)a2), to));
                    if (a0 == 0) {
                        /* ...and the mode the old name carried goes with it */
                        mode_path_rename(from, to);
                    }
                    break;
                }
                case 277: // seccomp - stub
                    // Hitler SHOT HIMSELF after seeing this...
                    a0 = 0;
                    break;
                case 278: { // getrandom
                    void* buf = a1 ? to_ptr_sz_wr(a0, a1) : NULL;
                    if (a1 && !buf) {
                        a0 = -UAPI_EFAULT;
                        break;
                    }
                    if (buf) {
                        rvvm_randombytes(buf, a1);
                    }
                    a0 = a1;
                    break;
                }
#ifdef __linux__
                case 279: { // memfd_create
                    rvvm_info("sys_memfd_create(%s, %lx)", to_str(a0), a1);
                    int flags = (int)a1;
                    a0 = errno_ret(memfd_create(to_str(a0), a1));
                    if ((int64_t)a0 >= 0) {
                        int host_fd  = (int)a0;
                        int guest_fd = userland_fd_add(uctx(), host_fd,
                                                       (flags & UAPI_MFD_CLOEXEC) != 0);
                        if (guest_fd < 0) {
                            a0 = -UAPI_EMFILE;
                            break;
                        }
                        a0 = (rvvm_addr_t)guest_fd;
                        userland_fd_set_flags(uctx(), guest_fd, UAPI_O_RDWR);
                    }
                    break;
                }
                case 291: { // statx
                    // No field conversion needed: struct statx is a fixed-width
                    // kernel UAPI type, guest and host layouts are identical
                    // (asserted above), unlike struct stat.
                    rvvm_info("sys_statx(%ld, %s, %lx, %lx, %lx)", a0, to_str(a1), a2, a3, a4);
                    struct statx* stx = to_ptr_sz_wr(a4, sizeof(*stx));
                    const char*   path = to_str(a1);
                    char          abs[UAPI_PATH_MAX];
                    bool          host_backed = true;
                    if (!stx) {
                        a0 = -UAPI_EFAULT;
                    } else {
                        if (path && path[0] &&
                            guest_path_abs_of((int)a0, path, abs, sizeof(abs))) {
                            host_backed = guest_path_is_host_backed(abs);
                        }
                        if (!host_backed) {
                            /* proc/dev/tmpfs are the core's own rows; stat(2)
                             * answers them with synthetic identities, and the
                             * host path here is not theirs to stat. ENOSYS lets
                             * a libc fall back to fstatat. */
                            a0 = -UAPI_ENOSYS;
                        } else {
                            a0 = errno_ret(statx(userland_fd_host(uctx(), (int)a0),
                                                 wrap_guest_path(path_buf, (int)a0, path),
                                                 a2, a3, stx));
                            if (a0 == 0) {
                                /* Same opaque identity as stat(2): hash the
                                 * host inode and use major/minor of the fixed
                                 * guest device, so the two agree on (dev,ino). */
                                stx->stx_ino = guest_ino_hash(stx->stx_ino);
                                stx->stx_dev_major = RVVM_GUEST_DEV_MAJOR;
                                stx->stx_dev_minor = RVVM_GUEST_DEV_MINOR;
                            }
                        }
                    }
                    break;
                }
#endif
                case 425: // io_uring_setup - guest event loop falls back to poll on ENOSYS
                    a0 = -UAPI_ENOSYS;
                    break;
                case 435: // clone3
                    // FUCK THIS FUCKING SYSCALL FOR NOW
                    a0 = -UAPI_ENOSYS;
                    break;
                case 436: // close_range - ignore
                    a0 = -UAPI_ENOSYS;
                    break;
                case 439: // faccessat2
                    rvvm_info("sys_faccessat2(%ld, %s, %lx, %lx)", a0, to_str(a1), a2, a3);
                    a0 = rvvm_sys_faccessat(userland_fd_host(uctx(), (int)a0), to_str(a1), a2, a3);
                    break;
                /*
                 * Android NDK API Proxy syscalls (0x10000+)
                 * These are custom syscalls used by vp_ndk_stub to forward
                 * NDK API calls from the Guest to the Host side.
                 *
                 * Dispatch to vp_cmdpost which handles the actual Android API calls.
                 */
                case SYS_ANDROID_CALL: {
                    rvvm_info("cmdpost_dispatch a0=%lx a1=%lx a2=%lx", a0, a1, a2);
                    /* This thread's machine names the host context the guest
                     * belongs to: NULL when nothing was bound (a host-less run
                     * through rvvm_user_main.c), which vp_cmdpost handles by
                     * falling back to its process-wide default instance. */
                    a0 = cmdpost_dispatch(rvvm_user_host_ctx(cpu->machine),
                                          SYS_ANDROID_CALL, a0, a1, a2, a3, a4, a5, NULL);
                    break;
                }
                case SYS_GL_CALL:
                case SYS_EGL_CALL:
                    rvvm_info("cmdpost_dispatch nr=%lx a0=%lx a1=%lx", a7, a0, a1);
                    a0 = cmdpost_dispatch(rvvm_user_host_ctx(cpu->machine),
                                          a7, a0, a1, a2, a3, a4, a5, NULL);
                    break;
                default:
#ifndef __riscv
                    rvvm_error("Unknown syscall %ld!", a7);
                    a0 = -UAPI_ENOSYS;
#else
                    a0 = errno_ret(syscall(a7, a0, a1, a2, a3, a4, a5));
#endif
                    break;
            }
            if (exec_retarget) {
                /* execve() swapped the image and pointed the hart at it: there is
                 * nothing to return to, so re-enter the interpreter instead. */
                continue;
            }
            if ((int64_t)a0 < 0) {
                RVVM_TRC(RVVM_TRC_SYS, "Syscall %ld failed: %ld", a7, a0);
            }
            rvvm_info("  nr=%ld -> %lx", a7, a0);
            rvvm_write_cpu_reg(cpu, RVVM_REGID_X0 + 10, a0);
            rvvm_write_cpu_reg(cpu, RVVM_REGID_PC, rvvm_read_cpu_reg(cpu, RVVM_REGID_PC) + 4);
        } else if (atomic_load_uint32(&thread->finished)) {
            // Hart was paused by userland shutdown - exit quietly
            break;
        } else {
            // Boom!
            rvvm_warn("Exception %lx (tval %lx) at PC %lx, SP %lx",
                      rvvm_read_cpu_reg(cpu, RVVM_REGID_CAUSE),
                      rvvm_read_cpu_reg(cpu, RVVM_REGID_TVAL),
                      rvvm_read_cpu_reg(cpu, RVVM_REGID_PC),
                      rvvm_read_cpu_reg(cpu, RVVM_REGID_X0 + 2));
            for (uint32_t i=0; i<32; ++i) {
                rvvm_warn("X%d: %016lx", i, rvvm_read_cpu_reg(cpu, RVVM_REGID_X0 + i));
            }

            rvvm_addr_t pc = rvvm_read_cpu_reg(cpu, RVVM_REGID_PC);
            rvvm_addr_t pc_al = EVAL_MAX(pc - 16, pc & ~0xFFF);
            rvvm_addr_t pc_fault = pc; // The backtrace walk below moves pc

            rvvm_warn("Backtrace:");
            void** fp = NULL;
            rvvm_addr_t next_fp = rvvm_read_cpu_reg(cpu, RVVM_REGID_X0 + 8);
            // Guest load addresses: elf->base is a host pointer
            rvvm_addr_t elf_base = uctx()->elf.base ? to_addr(uctx()->elf.base) : 0;
            rvvm_addr_t interp_base = uctx()->interp.base ? to_addr(uctx()->interp.base) : 0;
            // Frames falling into a known image, symbolized below
            rvvm_addr_t elf_frames[64];
            rvvm_addr_t interp_frames[32];
            size_t elf_frames_count = 0;
            size_t interp_frames_count = 0;
            /* The walk below only stops when the frame pointer stops advancing,
             * which a corrupted chain does not promise: a crash inside a deeply
             * stacked call printed the same frame thousands of times and grew
             * the run log to 190 MB, burying the useful part. Bound it by frame
             * count and by repetition - a backtrace that keeps returning to one
             * PC has already told its story. */
            #define USERLAND_BT_MAX_FRAMES 64
            #define USERLAND_BT_MAX_REPEAT 3
            size_t bt_frames = 0;
            int    bt_repeat = 0;
            rvvm_addr_t bt_last_pc = ~(rvvm_addr_t)0;
            do {
                rvvm_warn(" PC %lx", pc);
                if (pc == bt_last_pc) {
                    if (++bt_repeat >= USERLAND_BT_MAX_REPEAT) {
                        rvvm_warn(" * * * Backtrace repeats PC %lx, stopping", pc);
                        break;
                    }
                } else {
                    bt_repeat = 0;
                    bt_last_pc = pc;
                }
                if (++bt_frames >= USERLAND_BT_MAX_FRAMES) {
                    rvvm_warn(" * * * Backtrace truncated at %d frames",
                              USERLAND_BT_MAX_FRAMES);
                    break;
                }
                if (pc >= elf_base && pc < elf_base + uctx()->elf.buf_size) {
                    rvvm_warn("  @ Main binary, reloc: %lx", pc - elf_base);
                    if (elf_frames_count < STATIC_ARRAY_SIZE(elf_frames)) {
                        elf_frames[elf_frames_count++] = pc;
                    }
                }
                if (pc >= interp_base && pc < interp_base + uctx()->interp.buf_size) {
                    rvvm_warn("  @ Interpreter, reloc: %lx", pc - interp_base);
                    if (interp_frames_count < STATIC_ARRAY_SIZE(interp_frames)) {
                        interp_frames[interp_frames_count++] = pc;
                    }
                }
                if (next_fp <= (rvvm_addr_t)(size_t)fp) break;
                void** frame = to_ptr_sz(next_fp, sizeof(void*));
                if (!frame || !proc_mem_readable(frame, sizeof(void*))) {
                    rvvm_warn(" * * * Frame pointer points to inaccessible memory!");
                    break;
                }
                fp = (void**)(size_t)next_fp;
                next_fp = (rvvm_addr_t)(size_t)frame[-2];
                rvvm_warn(" Next FP: %lx", next_fp);
                pc = (rvvm_addr_t)(size_t)frame[-1];
            } while (true);

            uint8_t* pc_host = to_ptr_sz(pc_al, 32);
            if (pc_host && proc_mem_readable(pc_host, 32)) {
                /* Through rvvm_warn like the rest of the dump: these two lines
                 * used printf(), so they went to stdout while every other line
                 * went to the run log, and the transcript read out of order. */
                char hex[32 * 2 + 1];
                char marks[32 * 2 + 1];
                for (size_t i=0; i<32; ++i) {
                    static const char digits[] = "0123456789abcdef";
                    hex[i * 2]     = digits[(pc_host[i] >> 4) & 0xF];
                    hex[i * 2 + 1] = digits[pc_host[i] & 0xF];
                    marks[i * 2]     = (pc_al + i == pc_fault) ? '^' : ' ';
                    marks[i * 2 + 1] = ' ';
                }
                hex[32 * 2] = '\0';
                marks[32 * 2] = '\0';
                rvvm_warn("Instruction bytes around PC: %s", hex);
                rvvm_warn("                            %s", marks);
            } else {
                rvvm_warn(" * * * PC points to inaccessible memory!");
            }

            // Resolve the frames through the ELF images on the host disk
            proc_symbolize("Main binary", uctx()->main_elf_path, elf_frames, elf_frames_count);
            proc_symbolize("Interpreter", uctx()->interp_elf_path, interp_frames, interp_frames_count);

            /* A trap the guest did not ask for is fatal to the *process*, not just
             * to this thread: mark it exited and wake the parent's wait4. Breaking
             * out alone left the record "running" and the shell that started the
             * binary blocked in wait forever - `us exec` looked hung and only
             * timed out, while /proc still listed a process that could never
             * finish. The signal is what a real kernel would deliver. */
            if (thread->proc) {
                rvvm_addr_t cause = rvvm_read_cpu_reg(cpu, RVVM_REGID_CAUSE);
                int fatal_sig = (cause == 2) ? UAPI_SIGILL : UAPI_SIGSEGV;
                uint64_t handler = uctx()->siga[fatal_sig].handler;
                /* A guest handler for this signal gets the first refusals:
                 * faulthandler prints a traceback from its SIGSEGV handler, and
                 * a real kernel does the same before the default disposition
                 * would kill the process. Inject straight onto this hart - the
                 * ordinary delivery boundary is unreachable once the trap has
                 * killed the instruction. A handler that returns lands back at
                 * the faulting PC, which faults again; that is the kernel's
                 * behaviour too, and a crashing handler should terminate. */
                if (handler != (uint64_t)SIG_DFL && handler != (uint64_t)SIG_IGN &&
                    !atomic_load_uint32(&uctx()->sig_inflight)) {
                    rvvm_warn(" * * * guest exception delivered as signal %d to handler %llx",
                              fatal_sig, (unsigned long long)handler);
                    atomic_store_uint32(&uctx()->sig_pending, (uint32_t)fatal_sig);
                    userland_siginject(cpu, uctx());
                    continue;
                }
                rvvm_warn(" * * * guest exception is fatal, ending the process (signal %d)",
                          fatal_sig);
                userland_kill_process(uctx(), thread->proc, fatal_sig);
            }
            break;
        }
    }

    if (thread->child_cleartid) {
        atomic_store_uint32(thread->child_cleartid, 0);
        rvvm_sys_futex(thread->child_cleartid, UAPI_FUTEX_WAKE, 1, 0, NULL, 0);
    }

    RVVM_TRC(RVVM_TRC_JOB, "thread_exit: ctx=%p pid=%u", (void*)uctx(), thread->proc ? thread->proc->pid : 0);
    userland_fd_dump(uctx(), "thread_exit");
    userland_thread_unregister(thread);

    /* This thread's reference to its process. The record itself stays as long as
     * its parent may still be looking at it (a zombie) or another thread of the
     * process is still unwinding. */
    userland_proc_unref(thread->proc);

    rvvm_free_user_thread(cpu);
    free(thread);
    return NULL;
}

// Jump into _start after setting up the context
// Both @entry and @stack_top are guest addresses
static void jump_start(size_t entry, size_t stack_top, const char* image_path,
                       int argc, char** argv)
{
    (void)image_path;
    (void)argc;
    (void)argv;
#ifdef RVVM_USER_TEST_RISCV
    register size_t a0 __asm__("a0") = (size_t) entry;
    register size_t sp __asm__("sp") = (size_t) stack_top;

    __asm__ __volatile__(
        "jr a0;"
        :
        : "r" (a0), "r" (sp)
        :
    );
#elif defined(RVVM_USER_TEST_X86)
    register size_t rax __asm__("rax") = (size_t) entry;
    register size_t rsp __asm__("rsp") = (size_t) stack_top;
    register size_t rdx __asm__("rdx") = (size_t) &exit; // Why do we even need to pass this?

    __asm__ __volatile__(
        "jmp *%0;"
        :
        : "r" (rax), "r" (rsp), "r" (rdx)
        :
    );
#else
    rvvm_userland_t* ctx = uctx();
    atomic_store_uint32(&ctx->userland_exit_reported, 0);
    atomic_store_uint32(&ctx->userland_started, 0);
    // A new guest starts running: the launcher boots several in one process,
    // so a suspend left over from the previous one must not carry over.
    atomic_store_uint32(&ctx->userland_suspend, 0);
    atomic_store_uint32(&ctx->userland_parked, 0);

    // ...and neither must the previous guest's console state: no type-ahead
    // left in the ring, no half-typed line, and the terminal back to the
    // default modes it reports through TCGETS.
    spin_lock(&ctx->tty_in_lock);
    ctx->tty_cooked_head = 0;
    ctx->tty_cooked_len  = 0;
    ctx->tty_line_len    = 0;
    ctx->tty_eof_pending = 0;
    ctx->tty_in_eof      = false;
    ctx->tty_lflag       = TTY_LFLAG_DEFAULT;
    ctx->tty_iflag       = TTY_IFLAG_DEFAULT;
    tty_cc_init(ctx->tty_cc);
    spin_unlock(&ctx->tty_in_lock);

    // Past the reset above, so a host may feed this guest's console from now
    // on (rvvm_user_is_started() is what it waits for).
    atomic_store_uint32(&ctx->userland_started, 1);

    rvvm_user_thread_t* thread = safe_new_obj(rvvm_user_thread_t);
    thread->cpu = rvvm_create_user_thread(ctx->machine);
    ctx->userland_main_thread = thread;

    /* The process the host launched: this run's root, and the owner of the host
     * callback. The main thread wears the same id (Linux: a thread group leader's
     * tid equals the process id), which is also what its gettid() reports. */
    uint32_t root_pid = userland_task_id_alloc(ctx);
    /* An init has no parent at all, and reports it that way (Linux: pid 1's
     * getppid() is 0) - a userland guest that is not an init keeps reporting 1. */
    /* A launched image leads a process group and a session of its own, which is
     * what a login shell or an init expects to find: it is already the
     * foreground group of the console (tcgetpgrp() == getpgrp()), so a shell
     * turns job control on instead of giving up on the terminal. */
    thread->proc = userland_proc_create(ctx, root_pid,
                                        root_pid == USERLAND_INIT_TASK_ID ? 0 : USERLAND_ROOT_PARENT_ID,
                                        0, true, root_pid, root_pid);
    /* What /proc/<pid>/{stat,status,cmdline} will report about it. */
    userland_proc_set_image(thread->proc, image_path, argc, argv);
    thread->tid  = thread->proc->pid;
    /* The address space belongs to this process, so its fd table traces name
     * it - not just whichever thread happens to be running when they fire. */
    ctx->pid     = root_pid;
    /* ...and it is the console's foreground group until somebody says otherwise. */
    ctx->tty_fg_pgid = root_pid;

    rvvm_write_cpu_reg(thread->cpu, RVVM_REGID_X0 + 2, (size_t)stack_top);
    rvvm_write_cpu_reg(thread->cpu, RVVM_REGID_PC,     (size_t)entry);

    rvvm_user_thread_wrap(thread);
    ctx->userland_main_thread = NULL;
#endif
}

// Describes the executable to be ran
typedef struct {
    // Self explanatory
    size_t argc;
    char** argv;
    char** envp;

    size_t base;         // Main ELF base address (relocation)
    size_t entry;        // Main ELF entry point
    size_t interp_base;  // ELF interpreter (aka linker usually) base address
    size_t interp_entry; // ELF interpreter entry point
    size_t phdr;         // Address of ELF PHDR section
    size_t phnum;        // Number of PHDRs
} exec_desc_t;

/*
 * Guest process stack setup routines
 */

static void* stack_put_mem(uint8_t* stack, const void* mem, size_t len)
{
    stack -= len;
    memcpy(stack, mem, len);
    return stack;
}

static void* stack_put_size(void* stack, uapi_size_t val)
{
    return stack_put_mem(stack, &val, sizeof(val));
}

static void* stack_put_str(void* stack, const char* str)
{
    return stack_put_mem(stack, str, rvvm_strlen(str) + 1);
}

#define UAPI_AT_NULL           0
#define UAPI_AT_IGNORE         1
#define UAPI_AT_EXECFD         2
#define UAPI_AT_PHDR           3
#define UAPI_AT_PHENT          4
#define UAPI_AT_PHNUM          5
#define UAPI_AT_PAGESZ         6
#define UAPI_AT_BASE           7
#define UAPI_AT_FLAGS          8
#define UAPI_AT_ENTRY          9
#define UAPI_AT_NOTELF        10
#define UAPI_AT_UID           11
#define UAPI_AT_EUID          12
#define UAPI_AT_GID           13
#define UAPI_AT_EGID          14
#define UAPI_AT_PLATFORM      15
#define UAPI_AT_HWCAP         16
#define UAPI_AT_CLKTCK        17
#define UAPI_AT_SECURE        23
#define UAPI_AT_BASE_PLATFORM 24
#define UAPI_AT_RANDOM        25
#define UAPI_AT_EXECFN        31
#define UAPI_AT_SYSINFO_EHDR  33 // vDSO location; RISC-V specific!

static rvvm_addr_t rvvm_user_init_stack(void* stack, exec_desc_t* desc)
{
    /*
     * Stack layout (upside down):
     * 1. argc (guest size_t)
     * 2. string pointers: argv, 0, envp, 0
     * 3. auxv
     * 4. padding
     * 5. random bytes (16)
     * 6. string data: argv, envp
     * 7. string data: execfn
     * 8. null (guest size_t)
     */

    // 8. null
    stack = stack_put_size(stack, 0);

    // 7. string data: execfn
    stack = stack_put_str(stack, desc->argv[0]);
    char* execfn = stack;

    // 6. string data: argv, envp
    size_t envc = 0;
    while (desc->envp[envc]) envc++;

    size_t string_num = desc->argc + envc + 2;
    uapi_size_t* string_ptrs = safe_new_arr(uapi_size_t, string_num);

    for (size_t i = envc; i--;) {
        stack = stack_put_str(stack, desc->envp[i]);
        string_ptrs[desc->argc + 1 + i] = (uapi_size_t)to_addr(stack);
    }

    for (size_t i = desc->argc; i--;) {
        stack = stack_put_str(stack, desc->argv[i]);
        string_ptrs[i] = (uapi_size_t)to_addr(stack);
    }

    // 5. random bytes
    char rng_buf[16] = {0};
    rvvm_randombytes(rng_buf, sizeof(rng_buf));
    stack = stack_put_mem(stack, rng_buf, sizeof(rng_buf));
    char* random_bytes = stack;

    // 4. align to 16 bytes
    stack = (char*)align_size_down((size_t)stack, 16);

    // 3. auxv, then null
    uapi_size_t auxv[] = {
        // TODO: UAPI_AT_EXECFD
        UAPI_AT_PHDR,          desc->phdr,
        UAPI_AT_PHENT,         56,
        UAPI_AT_PHNUM,         desc->phnum,
        UAPI_AT_PAGESZ,        0x1000,
        UAPI_AT_BASE,          desc->interp_base,
        UAPI_AT_FLAGS,         0,
        UAPI_AT_ENTRY,         desc->entry,
        UAPI_AT_UID,           getuid(),
        UAPI_AT_EUID,          getuid(),
        UAPI_AT_GID,           getgid(),
        UAPI_AT_EGID,          getgid(),
        UAPI_AT_PLATFORM,      0,
        UAPI_AT_HWCAP,         0x112d,
        UAPI_AT_CLKTCK,        100,
        UAPI_AT_SECURE,        0,
        UAPI_AT_BASE_PLATFORM, 0,
        UAPI_AT_RANDOM,        (uapi_size_t)to_addr(random_bytes),
        UAPI_AT_EXECFN,        (uapi_size_t)to_addr(execfn),
        UAPI_AT_NULL,
    };
    stack = stack_put_mem(stack, auxv, sizeof(auxv));

    // 2. string pointers
    stack = stack_put_mem(stack, string_ptrs, sizeof(uapi_size_t) * string_num);
    free(string_ptrs);

    // 1. argc
    stack = stack_put_size(stack, desc->argc);

    return to_addr(stack);
}

extern char** environ;

/* ============================================================
 * Guest process image handling: loading an image, building its stack, and
 * replacing a running process's image in place (execve).
 *
 * The launch path (rvvm_user_linux_ex) and execve() do the same two things -
 * put an image into guest memory, then put a fresh stack behind it - and only
 * differ in what they do with the hart afterwards: one starts a thread on it,
 * the other rewrites the registers of the thread that is already running. The
 * steps are shared below so the second path cannot drift from the first.
 * ============================================================ */

/* Host pointer standing for guest address 0. Deliberately computed with integer
 * math: the result points below the allocation and must never be dereferenced on
 * its own, only as (window + guest_addr).
 *
 * The ELF loader needs it to place an image into guest memory, and it has to be
 * set on every load - elf_unload_file() memsets the descriptor carrying it. */
static uint8_t* guest_window(rvvm_machine_t* machine)
{
    return (uint8_t*)((size_t)machine->mem.data - (size_t)machine->mem.addr);
}

/* Zero the bytes a loaded image occupies in guest memory.
 *
 * The buffer is reused - a host booting guest after guest on one machine, or an
 * execve() replacing an image in place - so an image that is smaller, or linked
 * elsewhere, would otherwise leave the previous process readable where the old
 * one used to be. Zeroing the image extent is cheap (a few MiB); zeroing the
 * whole guest address space to get the same guarantee would be a GiB. */
/* A page of zeroes, for the guest_copy_write() fallbacks. A static buffer rather
 * than a per-call allocation: these paths run while a guest image is being torn
 * down, and the alternative to one shared zero page is a heap allocation per page
 * erased. */
static const uint8_t pgt_zero_page[4096];

static void guest_erase_image(elf_desc_t* elf)
{
    // guest_base, and only when it is set: that is the "the image is in the
    // guest window" case, and it is the only one where there is guest memory to
    // erase. The old test was elf->base, which is non-NULL on the two paths whose
    // buffer is not guest memory at all, where to_ptr() of a derived address was
    // meaningless.
    if (elf->guest_base && elf->buf_size) {
        // Writable, and range-checked: this is a multi-MiB write, so it goes
        // through the range form and falls back to a page walk when the extent is
        // not contiguous in host memory.
        size_t done = 0;
        while (done < elf->buf_size) {
            size_t      chunk = elf->buf_size - done;
            void*       base;
            if (chunk > vma_page_size()) {
                chunk = vma_page_size();
            }
            base = to_ptr_sz_wr((rvvm_addr_t)(elf->guest_base + done), chunk);
            if (!base) {
                // Not contiguous: erase a page at a time.
                if (!guest_copy_write((rvvm_addr_t)(elf->guest_base + done),
                                      pgt_zero_page, chunk)) {
                    return;
                }
            } else {
                memset(base, 0, chunk);
            }
            done += chunk;
        }
    }
}

/* Open the guest program image at @host_path for reading, retrying a few times:
 * drvfs (WSL) sometimes fails opening big files right after host-side writes.
 *
 * The file has to be an ELF. Checking here rather than letting elf_load_file()
 * fail is what lets execve() refuse a non-executable file *before* the image it
 * is replacing has been torn down - and ENOEXEC is what a kernel reports for a
 * file it cannot run. Returns NULL with errno set. */
static rvfile_t* guest_open_image(const char* host_path, const char* guest_path)
{
    /* A memory root has no host path, so an image under it is opened out of the
     * storage instead: the same bytes, reached through the guest's own filesystem
     * rather than the host's. This is what lets a run whose / is memory boot a
     * program at all - /sbin/vpsessiond installed into memory is a file the host
     * has no name for, and rvopen() would answer ENOENT for a path that is really
     * there.
     *
     * @guest_path is the name before the mapping, and it is what the mount table
     * is asked about; @host_path is still needed for everything else. */
    if (guest_path && guest_path[0] == '/') {
        char         img_abs[UAPI_PATH_MAX];
        rvvm_memfs_t* img_fs  = NULL;
        char         img_rel[RVVM_MEMFS_PATH_MAX];

        if (guest_path_absolutize(img_abs, sizeof(img_abs), guest_path) &&
            memfs_mount_for(&img_fs, img_rel, sizeof(img_rel), img_abs)) {
            rvvm_memfs_info_t   img_info;
            rvvm_memfs_result_t img_rc = rvvm_memfs_stat(img_fs, img_rel, true, &img_info);
            rvfile_t*           file   = NULL;

            if (img_rc == RVVM_MEMFS_OK && img_info.kind == RVVM_MEMFS_REG && img_info.size) {
                void*  bytes = safe_malloc(img_info.size);
                size_t done  = 0;
                img_rc = rvvm_memfs_read(img_fs, img_rel, 0, bytes, (size_t)img_info.size, &done);
                if (img_rc == RVVM_MEMFS_OK) {
                    file = rvopen_mem(bytes, (size_t)img_info.size);
                }
                safe_free(bytes); /* rvopen_mem took its own copy */
            }
            rvvm_memfs_free(img_fs);
            if (file) {
                return file;
            }
            /* The storage owns this name, so whatever it says is the answer: a
             * host open of the mapped path would report on a directory that has
             * nothing to do with the file the guest named. */
            errno = ENOENT;
            return NULL;
        }
    }

    rvfile_t* file = rvopen(host_path, 0);
    for (int retry = 0; !file && retry < 10; retry++) {
        sleep_ms(100);
        file = rvopen(host_path, 0);
    }
    if (!file) {
        /* A host layer that fails without setting errno would make execve()
         * report success - errno_ret(-1) of a zero errno is a zero return - and
         * leave the guest running on as if its image had been replaced. */
        if (!errno) {
            errno = ENOENT;
        }
        return NULL;
    }

    uint8_t hdr[64] = {0};
    if (rvread(file, hdr, sizeof(hdr), 0) != sizeof(hdr) || memcmp(hdr, "\x7f" "ELF", 4)) {
        rvclose(file);
        errno = ENOEXEC;
        return NULL;
    }
    return file;
}

/* Load an opened image as this instance's process image: unload and erase
 * whatever is there, load the ELF and its interpreter, and re-derive the brk
 * heap from the new image.
 *
 * This is only the image half of starting a process. The guest address-space
 * allocator is deliberately the caller's business: a fresh launch resets it
 * (guest_vm_init()), while execve() inherits the address space of the process it
 * replaces. Either way the image must be loaded on an address space that is
 * free of the previous one's mmap()s, so callers reset it first.
 *
 * Returns false when the image does not load. The previous image is already
 * erased by then - both callers treat that as fatal for the process. */
static bool guest_load_image_file(rvvm_userland_t* ctx, const char* host_path,
                                  const char* guest_path, rvfile_t* file)
{
    elf_desc_t* elf    = &ctx->elf;
    elf_desc_t* interp = &ctx->interp;

    /* elf_unload_file() resets a descriptor wholesale, so everything it carries
     * (the window, the placement address, the entry symbol) is set here rather
     * than once per run. A stale .base in particular would make elf_load_file()
     * take the objcopy path and produce a wrongly relocated entry. */
    guest_erase_image(interp);
    guest_erase_image(elf);
    elf_unload_file(interp);
    elf_unload_file(elf);

    /* Host paths of the images, for crash symbolization (proc_symbolize()):
     * with the image they describe replaced, they are replaced too. The guest
     * spelling is kept beside them because the two name different things: the
     * host path is for the symbolizer, the guest path is what /proc/self/exe
     * answers (see main_guest_path). */
    rvvm_strlcpy(ctx->main_elf_path, host_path, sizeof(ctx->main_elf_path));
    rvvm_strlcpy(ctx->main_guest_path, guest_path && guest_path[0] ? guest_path : host_path,
                 sizeof(ctx->main_guest_path));
    ctx->interp_elf_path[0] = 0;

    elf->guest_window = guest_window(ctx->machine);
    /* A relocatable (ET_DYN) main image - a PIE executable, or a .so launched as
     * the guest program - has no link-time address, so hand the loader one.
     * Ignored for ET_EXEC, which carries its own. */
    elf->load_addr = GUEST_DYN_BASE;
    /* Shared objects carry no entry point, so name the symbol to start from.
     * RVVM_USER_ENTRY overrides it (android_main, ANativeActivity_onCreate...). */
    const char* entry_sym = getenv("RVVM_USER_ENTRY");
    elf->entry_symbol = (entry_sym && entry_sym[0]) ? entry_sym : "main";

    if (!elf_load_file(file, elf)) {
        rvvm_error("Failed to load ELF %s", host_path);
        return false;
    }
    /* Guest addresses, not host pointers: the window an image is copied into is
     * an emulator detail, while its load address is what a guest (or a symbol
     * lookup) means by "where the program is". */
    rvvm_info("Loaded ELF %s at guest base %llx, entry %llx,\n%llu PHDRs at %llx",
              host_path, (unsigned long long)to_addr(elf->base), (unsigned long long)elf->entry,
              (unsigned long long)elf->phnum, (unsigned long long)elf->phdr);

    /* The brk heap starts right past the image and runs up to where mmap()ed
     * ranges begin - exactly what ELF_USERLAND_HEAP_MARGIN reserved. */
    ctx->guest_brk_start = align_size_up(to_addr(elf->base) + elf->buf_size, GUEST_PAGE_SIZE);
    ctx->guest_brk_ptr   = ctx->guest_brk_start;

    if (!elf->interp_path) {
        return true;
    }

    rvvm_info("ELF interpreter at %s", elf->interp_path);
    char path_buf[UAPI_PATH_MAX] = {0};
    // map_abs_path() may pass the path through untouched - keep its result
    const char* host_interp = map_abs_path(path_buf, elf->interp_path);
    rvvm_strlcpy(ctx->interp_elf_path, host_interp, sizeof(ctx->interp_elf_path));

    /* Opened the way the image itself is, and for the same reason: the interpreter
     * is a guest path the host may have no name for - a memory root holds it and
     * rvopen() would answer ENOENT for a file that is there. */
    rvfile_t* ifile = guest_open_image(host_interp, elf->interp_path);
    if (ifile) {
        /* A relocatable interpreter needs a guest address picked upfront. Reserve
         * its full memory extent, not the file size: .bss counts too, and musl's
         * ldso keeps its internal locks there. An undersized reservation leaves
         * that tail outside the interpreter, so the next guest mmap() (the first
         * shared library) lands on top of it - the loader then blocks forever on
         * a corrupted lock. */
        spin_lock(&ctx->guest_lock);
        bool placed = guest_range_alloc(&interp->load_addr, 0, elf_image_extent(ifile), false);
        spin_unlock(&ctx->guest_lock);
        if (!placed) {
            interp->load_addr = 0;
        }
    }
    /* The interpreter is itself a shared object (musl's ld-musl / glibc's ld.so
     * are linked as .so), so it carries no usable e_entry: the kernel jumps to
     * its loader entry symbol instead. */
    interp->guest_window = guest_window(ctx->machine);
    interp->entry_symbol = "_dlstart";
    bool success = ifile && elf_load_file(ifile, interp);
    rvclose(ifile);
    if (!success) {
        rvvm_error("Failed to load interpreter %s", elf->interp_path);
        return false;
    }
    rvvm_info("Loaded interpreter %s at guest base %llx, entry %llx,\n%llu PHDRs at %llx",
              elf->interp_path, (unsigned long long)to_addr(interp->base), (unsigned long long)interp->entry,
              (unsigned long long)interp->phnum, (unsigned long long)interp->phdr);
    return true;
}

/* Build the initial process stack for the image currently loaded and return the
 * guest SP the process starts with. @argv/@envp are host-side arrays of pointers
 * into guest memory - the stack builder reads the strings through them. */
static rvvm_addr_t guest_setup_stack(rvvm_userland_t* ctx, size_t argc, char** argv, char** envp)
{
    exec_desc_t desc = {
        .argc         = argc,
        .argv         = argv,
        .envp         = envp,
        .base         = ctx->elf.base ? to_addr(ctx->elf.base) : 0,
        .entry        = ctx->elf.entry,
        .interp_base  = ctx->interp.base ? to_addr(ctx->interp.base) : 0,
        .interp_entry = ctx->interp.entry,
        .phdr         = ctx->elf.phdr,
        .phnum        = ctx->elf.phnum,
    };

    // The stack lives in guest memory too, so the guest can name pointers to it.
    // Only the top of the reservation is zeroed (see GUEST_STACK_ZERO): the
    // frame builder writes everything below that point before it is read, and on
    // a reused address space (execve) the fresh pages are demand-zero anyway.
    uint8_t* stack_buffer = to_ptr_wr(ctx->guest_stack_base);
    memset(stack_buffer + GUEST_STACK_SIZE - GUEST_STACK_ZERO, 0, GUEST_STACK_ZERO);
    rvvm_addr_t stack_top = rvvm_user_init_stack(stack_buffer + GUEST_STACK_SIZE, &desc);
    rvvm_info("Stack top at %llx", (unsigned long long)stack_top);
    return stack_top;
}

/* Address a hart starts a process at: the interpreter's own entry when the image
 * is dynamically linked (the loader runs first), else the image's. */
static rvvm_addr_t guest_entry_point(rvvm_userland_t* ctx)
{
    return ctx->elf.interp_path ? ctx->interp.entry : ctx->elf.entry;
}

/* Put @cpu in the state a freshly started process has: every register cleared,
 * PC at @entry, SP at @stack_top.
 *
 * RISC-V hands an entry point nothing in the registers - the ABI reads argc and
 * argv off the stack - so a0 is zeroed like the rest, which is also what a new
 * hart starts with. */
static void guest_reset_hart(rvvm_hart_t* cpu, rvvm_addr_t entry, rvvm_addr_t stack_top)
{
    for (size_t i = 1; i < 32; ++i) {
        rvvm_write_cpu_reg(cpu, RVVM_REGID_X0 + i, 0);
    }
    for (size_t i = 0; i < 32; ++i) {
        rvvm_write_cpu_reg(cpu, RVVM_REGID_F0 + i, 0);
    }
    rvvm_write_cpu_reg(cpu, RVVM_REGID_X0 + 2, stack_top);
    rvvm_write_cpu_reg(cpu, RVVM_REGID_PC, entry);
}

/* Duplicate a NUL-terminated string out of guest memory.
 *
 * Bounded by the end of guest memory rather than by rvvm_strlen(): a string that
 * is not terminated inside the buffer has to fail here instead of sending the
 * host scanning past it. Returns NULL with errno set to EFAULT then (and would
 * only return NULL for an allocation failure otherwise - safe_malloc() does not). */
static char* guest_str_dup(const char* str)
{
    rvvm_machine_t* machine = cur_machine();
    size_t          avail   = 0;

    if (!machine) {
        /* The native test modes run the guest natively: guest == host, so this is
         * an ordinary duplicate over the string's own length. */
        avail = rvvm_strlen(str) + 1;
    } else {
        rvvm_addr_t addr = to_addr(str);
        if (addr < machine->mem.addr) {
            errno = EFAULT;
            return NULL;
        }
        avail = machine->mem.size - (addr - machine->mem.addr);
    }

    const char* end = (const char*)memchr(str, 0, avail);
    if (!end) {
        errno = EFAULT;
        return NULL;
    }
    size_t len  = (size_t)(end - str);
    char*  copy = safe_malloc(len + 1);
    memcpy(copy, str, len + 1);
    return copy;
}

/* Deep-copy a guest argv/envp vector: the vector *and* every string in it.
 *
 * The strings cannot be borrowed from guest memory. A guest keeps its argument
 * strings on its own stack, and execve() replaces that stack - the stack builder
 * zeroes the whole region before writing the new one - so anything still pointing
 * into it would be read back as empty. Each entry is therefore copied into host
 * memory, and released with guest_strvec_free() once the new stack holds its own
 * copy.
 *
 * Returns the number of entries, or -1 when a pointer runs outside guest memory,
 * a string is not terminated inside it, the vector is longer than @max, or an
 * allocation fails. A NULL vector is an empty one, as Linux has it. On failure
 * whatever was copied is released here, so the caller has nothing to free.
 */
static int guest_strvec_dup(rvvm_addr_t gvec, char** out, size_t max)
{
    size_t count = 0;
    if (!gvec) {
        return 0;
    }
    for (; count < max; ++count) {
        const rvvm_addr_t* slot = to_ptr_sz(gvec + (count * sizeof(rvvm_addr_t)), sizeof(rvvm_addr_t));
        if (!slot) {
            break;
        }
        if (!*slot) {
            return (int)count;
        }
        const char* str = to_ptr(*slot);
        out[count] = str ? guest_str_dup(str) : NULL;
        if (!out[count]) {
            errno = EFAULT;
            break;
        }
    }
    // Not terminated, outside guest memory, or past @max: release what we took
    for (size_t i = 0; i < count; ++i) {
        safe_free(out[i]);
        out[i] = NULL;
    }
    return -1;
}

/* Release a vector filled in by guest_strvec_dup(). */
static void guest_strvec_free(char** vec, int count)
{
    for (int i = 0; i < count; ++i) {
        safe_free(vec[i]);
    }
}

/* execve() replaces the whole process, so every thread but the caller is gone.
 * They are marked finished and kicked out of the interpreter; their own wrap
 * loops then unwind through the usual cleanup (the same sweep
 * userland_process_exit() makes, minus the parts that end the run).
 *
 * Deliberately not waited for: a guest thread blocked in a host syscall cannot
 * leave until that syscall returns - possibly never - and the exec must not hang
 * on it. A thread still inside a host call may keep writing into guest memory
 * (a read() it was in the middle of) while the new image is being loaded; that
 * window is accepted rather than traded for a hung process. */
static void userland_finish_other_threads(rvvm_userland_t* ctx, rvvm_user_thread_t* self)
{
    spin_lock(&ctx->userland_threads_lock);
    vector_foreach(ctx->userland_threads, i) {
        rvvm_user_thread_t* thread = vector_at(ctx->userland_threads, i);
        if (thread != self) {
            atomic_store_uint32(&thread->finished, 1);
            if (thread->cpu) {
                riscv_hart_queue_pause(thread->cpu);
            }
        }
    }
    spin_unlock(&ctx->userland_threads_lock);
}

/*
 * execve() for a guest that is already running: replace this process's image in
 * place, on the machine that is already up, instead of re-executing the emulator
 * host as "/proc/self/exe -user" like this used to.
 *
 * Nothing about the host process changes, which is the whole point. A re-exec of
 * the host throws away what the run already owns - and on Windows there is
 * neither a /proc/self/exe nor a working execve() to throw it at, so the guest
 * simply could not exec. Here the process keeps its pid, its fds, its cwd and
 * its host context, because it is still the same guest process; only the image
 * underneath it is swapped.
 *
 * What does not survive an exec, as on Linux: the address space is replaced (the
 * brk heap restarts past the new image, every mmap()ed range is forgotten, every
 * other thread is gone), signal dispositions go back to the default, and the
 * guest's cwd is kept.
 *
 * Runs on the calling vCPU thread. Returns true once the hart has been pointed
 * at the new image - the caller must not return a value to the guest then, since
 * the program that would have received it no longer exists. Returns false with
 * errno set when the image cannot be opened, in which case nothing has been
 * touched and execve() fails like any other syscall.
 */
static bool guest_exec(rvvm_userland_t* ctx, rvvm_hart_t* cpu, rvvm_user_thread_t* thread,
                       const char* host_path, const char* guest_path,
                       size_t argc, char** argv, char** envp)
{
    /* Opened first, so an image the guest cannot run leaves the running process
     * untouched - execve() has to be able to fail. */
    rvfile_t* file = guest_open_image(host_path, guest_path);
    if (!file) {
        return false;
    }

    /* Past this point the old image is gone, so a failure can no longer be
     * reported back as an errno - there is no old program left to return to.
     * End the run the way a shell whose execve() failed would: it exits 127. */
    guest_vm_init();
    if (!guest_load_image_file(ctx, host_path, guest_path, file)) {
        rvclose(file);
        rvvm_error("execve(): cannot load %s", host_path);
        userland_process_exit(ctx, 127, thread);
        return true;
    }
    rvclose(file);

    /* The process image changed in place: /proc/<pid>/{comm,cmdline} follow it.
     * The pid and the start time do not - an execve() keeps its process. */
    userland_proc_set_image(thread->proc, host_path, (int)argc, argv);

    /* A thread still running the old program would run the new image's bytes at
     * whatever address it happened to be, so the process is cut down to this
     * thread before the image starts. */
    userland_finish_other_threads(ctx, thread);

    /* Descriptors marked FD_CLOEXEC go with the old image. This is where the
     * flag is acted on at all: the host open flags never carry O_CLOEXEC, so the
     * host cannot have done it. */
    userland_fd_dump(ctx, "execve_pre");
    userland_fd_exec_close(uctx());
    userland_fd_dump(ctx, "execve_post");

    /* A new image carries no signal dispositions: what the old process installed
     * with rt_sigaction() is back to the default, and a handler frame still on
     * the stack belongs to a program that no longer exists, so the rt_sigreturn
     * trampoline must not restore from it. (ctx->sig_return cannot be set here:
     * the wrap loop consumes it before dispatching any syscall.) */
    memset(ctx->siga, 0, sizeof(ctx->siga));
    atomic_store_uint32(&ctx->sig_inflight, 0);
    atomic_store_uint32(&ctx->sig_inflight_sig, 0);
    ctx->sig_frame = 0;

    rvvm_addr_t sp = guest_setup_stack(ctx, argc, argv, envp);

    /* The image now occupying these guest addresses was compiled from a file the
     * JIT never saw, while its cache is keyed by guest address and still holds
     * the old program's blocks. With RVVM_OPT_JIT_HARVARD (on by default for
     * userland) a write into code memory does not invalidate them, so without
     * this flush the hart would go on executing the previous image. */
    riscv_jit_flush_cache(cpu);

    /* A vfork() parent parked until this moment: its child is on its own now. */
    if (thread->proc) {
        atomic_store_uint32(&thread->proc->vfork_done, 1);
        rvvm_event_wake(&thread->proc->exit_event);
    }

    guest_reset_hart(cpu, guest_entry_point(ctx), sp);
    return true;
}

/*
 * execve(2). Owns the whole conversion of the guest's (path, argv, envp) triple,
 * so the syscall dispatch only has to deal with the outcome:
 *
 *   - the path is resolved through the guest's filesystem view (wrap_guest_path),
 *   - the argument vectors are deep-copied out of guest memory (guest_strvec_dup)
 *     because they live on the stack guest_exec() is about to replace,
 *   - guest_exec() then swaps the image, or reports why it could not,
 *   - and the copies are released either way: they are host memory, which a hart
 *     pointed at a new image has nothing more to do with.
 *
 * Returns true when the process image was replaced - the caller must not return a
 * value to the guest then. False leaves the guest running with errno set, so
 * execve() fails like any other syscall.
 */
static bool rvvm_script_peek(const char* host_path, char* interp, size_t isz,
                             char* iarg, size_t asz)
{
    char    buf[280];
    ssize_t n;
    char*   nl;
    char*   at;
    char*   sp;

    int fd = openat(UAPI_AT_FDCWD, host_path, O_RDONLY);
    if (fd < 0) {
        return false;
    }
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n < 2 || buf[0] != '#' || buf[1] != '!') {
        return false;
    }
    nl = memchr(buf, '\n', (size_t)n);
    if (!nl) {
        return false;
    }
    *nl = 0;
    at = buf + 2;               /* "#! /bin/sh" and "#!/bin/sh" are both legal */
    while (*at == ' ' || *at == '\t') {
        at++;
    }
    sp = strchr(at, ' ');
    if (!sp) {
        sp = strchr(at, '\t');
    }
    if (sp) {
        *sp = 0;
        do {
            sp++;
        } while (*sp == ' ' || *sp == '\t');
    }
    n = (ssize_t)strlen(at);
    if (n && at[n - 1] == '\r') {
        at[n - 1] = 0;
    }
    if (!*at) {
        return false;
    }
    rvvm_strlcpy(interp, at, isz);
    rvvm_strlcpy(iarg, sp ? sp : "", asz);
    return true;
}

/* A host-side string for the new argv, matching guest_str_dup()'s allocator */
static char* exec_host_str(const char* str)
{
    size_t len  = strlen(str) + 1;
    char*  copy = safe_malloc(len);
    memcpy(copy, str, len);
    return copy;
}

static bool rvvm_sys_execve(rvvm_hart_t* cpu, rvvm_user_thread_t* thread, char* path_buf,
                            rvvm_addr_t path, rvvm_addr_t uargv, rvvm_addr_t uenvp)
{
    char* guest_path = to_ptr_wr(path);
    char* argv[GUEST_EXEC_ARGV_MAX];
    char* envv[GUEST_EXEC_ARGV_MAX];
    int   args     = 0;
    int   envs     = 0;
    bool  replaced = false;

    rvvm_info("sys_execve(%s)", guest_path ? guest_path : "(bad pointer)");
    if (!guest_path) {
        errno = EFAULT;
        return false;
    }

    memset(argv, 0, sizeof(argv));
    memset(envv, 0, sizeof(envv));
    args = guest_strvec_dup(uargv, argv, STATIC_ARRAY_SIZE(argv));
    envs = guest_strvec_dup(uenvp, envv, STATIC_ARRAY_SIZE(envv));
    if (args < 0 || envs < 0) {
        /* guest_strvec_dup() released whatever it had taken, so anything below
         * zero means "none of this vector is ours" from here on. */
        errno = EFAULT;
        args  = args > 0 ? args : 0;
        envs  = envs > 0 ? envs : 0;
        goto done;
    }

    if (!args) {
        /* execve(path, NULL, envp) is legal, and the stack builder still needs an
         * argv[0] to name in AT_EXECFN. Duplicated like the rest: the path string
         * is in guest memory too, and the stack under it is about to go. */
        argv[0] = guest_str_dup(guest_path);
        if (!argv[0]) {
            errno = EFAULT;
            goto done;
        }
        args = 1;
    }

    /* binfmt_script: a "#!" file is not an image any loader can take - the
     * kernel re-runs execve() on the interpreter named in the first line with
     * the script prepended to argv. apk runs its trigger *scripts* this way;
     * without this every trigger exec failed with ENOEXEC. The interpreter is
     * itself peeked nothing further: a chained script (#! pointing at #!) is
     * not a thing guests rely on. */
    {
        char        host_path[UAPI_PATH_MAX];
        const char* hp    = wrap_guest_path(host_path, UAPI_AT_FDCWD, guest_path);
        char        interp[UAPI_PATH_MAX] = {0};
        char        iarg[UAPI_PATH_MAX]   = {0};

        if (hp && (args + 2) < (int)GUEST_EXEC_ARGV_MAX &&
            rvvm_script_peek(hp, interp, sizeof(interp), iarg, sizeof(iarg))) {
            char* xargv[GUEST_EXEC_ARGV_MAX];
            int   xargs = 0;
            int   i;
            bool  ok    = true;

            memset(xargv, 0, sizeof(xargv));
            xargv[xargs++] = exec_host_str(interp);    /* argv[0]: interpreter */
            if (iarg[0]) {
                xargv[xargs++] = exec_host_str(iarg);  /* the one script argument */
            }
            xargv[xargs++] = exec_host_str(guest_path);/* the script itself */
            for (i = 1; i < args; i++) {
                xargv[xargs++] = argv[i];              /* ownership moves along */
            }
            for (i = 0; i < xargs && ok; i++) {
                ok = xargv[i] != NULL;
            }
            if (!ok) {
                /* Half a vector is worse than none: release ours, restore the
                 * borrowed range and let the image path report its own error */
                for (i = 0; i < xargs; i++) {
                    safe_free(xargv[i]);
                }
                safe_free(argv[0]); /* replaced below by the shift */
                for (i = 1; i < args; i++) {
                    argv[i - 1] = argv[i];
                }
                argv[args - 1] = NULL;
                args--;
                errno = EFAULT;
                goto done;
            }

            replaced = guest_exec(uctx(), cpu, thread,
                                  wrap_guest_path(host_path, UAPI_AT_FDCWD, interp), interp,
                                  (size_t)xargs, xargv, envv);
            /* guest_exec() has built the new stack (or failed) - the strings
             * are ours to drop, borrowed originals included */
            guest_strvec_free(xargv, xargs);
            safe_free(argv[0]); /* the replaced original argv[0] */
            guest_strvec_free(envv, envs);
            return replaced;
        }
    }

    replaced = guest_exec(uctx(), cpu, thread, wrap_guest_path(path_buf, UAPI_AT_FDCWD, guest_path),
                          guest_path, (size_t)args, argv, envv);

done:
    guest_strvec_free(argv, args);
    guest_strvec_free(envv, envs);
    return replaced;
}

/*
static char* default_envp[] = {
    "LANG=en_US.UTF-8",
    "TERM=xterm-256color",
    "DISPLAY=:0",
    "XDG_RUNTIME_DIR=/run/user/1000",
    NULL,
};
*/

/*
 * Create a userland instance (machine + its per-instance context) without
 * running it, so a host can configure it before the guest starts:
 *
 *     rvvm_machine_t* m = rvvm_user_create();
 *     rvvm_user_set_exit_callback(m, on_exit);
 *     rvvm_user_linux_ex(m, argc, argv, envp);
 *
 * The instance owns its whole state (allocator, image, signal table, thread
 * registry, callbacks), so several instances can run independently in one
 * process. Returns NULL on failure.
 */
PUBLIC rvvm_machine_t* rvvm_user_create(void)
{
    rvvm_machine_t* machine = rvvm_create_userland("rv64");
    if (!machine) {
        rvvm_error("Failed to create the userland machine");
        return NULL;
    }

    rvvm_userland_t* ctx = safe_new_obj(rvvm_userland_t);
    ctx->machine      = machine;
    /* Guest uptime starts here; a host monotonic clock read is allowed to fail
     * into 0, which only makes the guest's uptime start at whatever the next
     * read reports. */
    ctx->run_start_ns = userland_monotonic_ns();
    /* Set per launch below; the fork path overwrites it for a child. */
    ctx->pid          = 0;
    vector_init(ctx->children);
    /* The console is already open on 0/1/2 before the guest runs a single
     * instruction, so the table starts out knowing those numbers are taken. */
    userland_fd_table_init(ctx);
    ctx->fake_root    = USERLAND_DEFAULT_FAKE_ROOT;
    /* Guests run as root until they say otherwise, which is what makes the
     * rootfs writable out of the box; the first setuid/setgid is what makes
     * them unprivileged, and from there on 0 is out of reach. */
    ctx->fake_uid     = 0;
    ctx->fake_euid    = 0;
    ctx->fake_gid     = 0;
    ctx->fake_egid    = 0;
    ctx->umask        = 0;
    for (int i = 0; i < 16; i++) {
        ctx->rlim_cur[i] = UINT64_MAX;
        ctx->rlim_max[i] = UINT64_MAX;
    }
    rvvm_strlcpy(ctx->cwd, "/", sizeof(ctx->cwd));
    ctx->utsns = userland_utsns_new();
    // The process id space starts where every run of this instance starts
    ctx->taskids = userland_taskids_new(USERLAND_FIRST_TASK_ID);
    // Terminal state before the guest changes it - must match the TCGETS
    // answer in user_tty_ioctl(): canonical, echoing, line editing.
    ctx->tty_lflag    = TTY_LFLAG_DEFAULT;
    tty_cc_init(ctx->tty_cc);
    machine->userdata = ctx;

    /* The default prefix, through the setter and here rather than among the field
     * initialisations above: the setter resolves a relative path against the
     * working directory, and it finds the context through machine->userdata,
     * which only exists from the line above. Called earlier it would have found
     * no context, returned without complaint, and left the guest with no prefix
     * at all - a default that is silently absent is worse than a wrong one,
     * because nothing says so.
     *
     * Worth the extra line: rvvm_user_set_prefix() resolves because the chdir()
     * in rvvm_user_linux_ex() and the literal compare in path_wrapped() both
     * need an absolute string, and neither can tell that this one was assigned
     * without ever going through it. */
    rvvm_user_set_prefix(machine, USERLAND_DEFAULT_PREFIX);
    /* And the view, so a machine is never briefly holding an index it will not
     * read through. No root yet - this is the whole filesystem - so this is the
     * same as not having called it, and it exists so there is exactly one place
     * that decides what the view is. */
    vp_shadow_view_init(&ctx->shadow_view, NULL, NULL);
    /* The run's mount namespace, before anything can ask about one. Built from the
     * prefix that was just stored, so the root row starts out agreeing with it:
     * host-backed when the default prefix resolved, an empty memory filesystem when
     * it did not (which is the riscv build, where there is no default). */
    ctx->mountns = userland_mountns_new(ctx->prefix_path);
    return machine;
}

/* ---------------------------------------------------------------- *
 * Detaching a process record from an address space that is going away
 * ---------------------------------------------------------------- *
 *
 * A process record outlives the address space that filed it: a forked
 * child keeps running after its parent process exits - sshd daemonizing
 * out of the session shell that started it is the shape this exists for -
 * and the record it leaves behind (kept alive by the child's own
 * registry, which shares the same object) still points at that address
 * space. The first thing to touch it after the free reads freed memory:
 * the child's own exit delivers SIGCHLD through proc->parent_ctx, and
 * userland_parent_alive() walks the parent's registry through it.
 *
 * So the records are detached before the space goes: every registry in
 * the family - the dying context's own, its ancestors', and every
 * descendant's - is walked and any back-pointer naming the dying
 * context is cleared. A record whose parent is gone then simply reports
 * "no parent" (every userland_parent_alive() and userland_notify_parent()
 * already handles NULL) instead of naming one that is gone.
 *
 * The walk starts at the dying context's parent, since the context tree
 * is only linked upwards; going down from there reaches the dying
 * context's own registry and everything below it. Children are collected
 * before their pointer is cleared, so a record still leads the walk into
 * the space that is going away. */
/* Bounded walk: a runaway fork tree degrades to "some children keep a stale
 * link" instead of a host stack overflow. */
#define USERLAND_DETACH_MAX_KIDS  16
#define USERLAND_DETACH_MAX_DEPTH 32

/* Drop @child from @parent's children list. Done from the child's own
 * teardown, while the link is still known good - a context that goes away
 * must not stay filed under a parent that outlives it, or that parent's own
 * teardown walks into freed memory looking for it. */
static void userland_children_remove(rvvm_userland_t* parent, rvvm_userland_t* child)
{
    if (!parent || !child) {
        return;
    }
    spin_lock(&parent->children_lock);
    for (size_t i = vector_size(parent->children); i > 0; i--) {
        if (vector_at(parent->children, i - 1) == child) {
            vector_erase(parent->children, i - 1);
            break;
        }
    }
    spin_unlock(&parent->children_lock);
}

/* Clear every record in @ctx's registry that names @dying. */
static void userland_detach_records(rvvm_userland_t* dying, rvvm_userland_t* ctx)
{
    if (!ctx) {
        return;
    }
    spin_lock(&ctx->proc_lock);
    vector_foreach (ctx->procs, i) {
        rvvm_process_t* proc = vector_at(ctx->procs, i);
        if (proc->parent_ctx == dying) {
            proc->parent_ctx = NULL;
        }
        if (proc->child_ctx == dying) {
            proc->child_ctx = NULL;
        }
    }
    spin_unlock(&ctx->proc_lock);
    /* The namespace's root is going away: whoever named it becomes its own
     * root rather than keeping a pointer to freed memory. */
    if (ctx->family_root_ctx == dying) {
        ctx->family_root_ctx = NULL;
    }
}

/* Detach @node - which stays alive - and everything forked below it. */
static void userland_detach_below(rvvm_userland_t* dying, rvvm_userland_t* node, int depth)
{
    if (!node || depth > USERLAND_DETACH_MAX_DEPTH) {
        return;
    }
    userland_detach_records(dying, node);

    rvvm_userland_t* kids[USERLAND_DETACH_MAX_KIDS];
    size_t           nkids = 0;
    spin_lock(&node->children_lock);
    while (vector_size(node->children) && nkids < USERLAND_DETACH_MAX_KIDS) {
        kids[nkids++] = vector_at(node->children, 0);
    }
    spin_unlock(&node->children_lock);

    for (size_t i = 0; i < nkids; i++) {
        userland_detach_below(dying, kids[i], depth + 1);
    }
}

/* Cut every link that names @dying, before the caller releases it. */
static void userland_detach_family(rvvm_userland_t* dying)
{
    if (!dying) {
        return;
    }
    /* Upwards: each ancestor still reachable through parent_ctx holds this
     * address space's own process record, and that record names it. (A live
     * context's link is either NULL or a live context - that is what the walk
     * below maintains, so this chain is safe to follow.) */
    rvvm_userland_t* up = dying->parent_ctx;
    for (int depth = 0; up && depth <= USERLAND_DETACH_MAX_DEPTH; depth++) {
        userland_detach_records(dying, up);
        up = up->parent_ctx;
    }

    /* Downwards: the address spaces this one forked, which outlive it. They are
     * unlinked here - a child must never be left naming a parent that is going
     * away - and everything below them is detached from @dying in turn. */
    for (;;) {
        rvvm_userland_t* kids[USERLAND_DETACH_MAX_KIDS];
        size_t           nkids = 0;
        bool             more;

        spin_lock(&dying->children_lock);
        while (vector_size(dying->children) && nkids < USERLAND_DETACH_MAX_KIDS) {
            rvvm_userland_t* kid = vector_at(dying->children, 0);
            vector_erase(dying->children, 0);
            kid->parent_ctx = NULL;
            kids[nkids++] = kid;
        }
        more = vector_size(dying->children) != 0;
        if (!more) {
            vector_free(dying->children);
        }
        spin_unlock(&dying->children_lock);

        for (size_t i = 0; i < nkids; i++) {
            userland_detach_records(dying, kids[i]);
            userland_detach_below(dying, kids[i], 0);
        }
        if (!more) {
            break;
        }
    }
}

// Tear down a userland instance: context, thread registry and machine
static void userland_destroy(rvvm_machine_t* machine)
{
    rvvm_userland_t* ctx = rvvm_userland_ctx(machine);
    if (!ctx) {
        return;
    }
    machine->userdata = NULL;
    safe_free(ctx->prefix_owned);
    /* Last reference to the run's mount namespace frees it. Ordered with the
     * prefix rather than after everything else because the shadow_dirs sweep
     * below reads the table when it closes a descriptor. */
    userland_mountns_unref(ctx->mountns);
    ctx->mountns = NULL;
    userland_utsns_unref(ctx->utsns);
    ctx->utsns = NULL;
    safe_free(ctx->guest_root_path);
    /* The timer thread holds a pointer to this context, so it is joined before
     * anything below is released. */
    userland_itimer_stop(ctx);
    vector_free(ctx->userland_threads);
    /* The terminal this session owned, if any: dropping the claim first means
     * the pair is freed by the descriptor release below when it was the last
     * thing holding it, rather than outliving the address space that claimed
     * it. */
    userland_clear_ctty(ctx);
    /* The descriptors this address space held close with it - including its
     * ends of any pty pair, which release their side here. */
    userland_fd_table_free(ctx);
    /* Records this instance filed can still be alive elsewhere (see
     * userland_detach_family): a child that outlived this address space holds
     * the same object through its own registry, and that record still names
     * this instance as its parent. Detach it before the memory below goes.
     *
     * The detach goes first, and it has to: it finds the ancestors by walking
     * `ctx->parent_ctx`, so clearing that pointer above it left the upward walk
     * with nowhere to go and the whole detach a no-op. A forked child's address
     * space is freed per process, not at machine teardown (rvvm_user_child_main
     * does it as soon as the last thread ends), and for a leaf - a privsep
     * grandchild, the shape sshd churns through - the downward half has no
     * children to unlink either, so *nothing* was detached. Every ancestor
     * registry kept a record naming this address space, and the next /proc
     * lookup in the family followed it into the block freed below: a lock word
     * of poison, so the wait never ended, and the 10s deadlock report then
     * printed a garbage location string and took the core down.
     *
     * Only the parent's side of the family link is dropped here, and it is
     * dropped while it is still known good: a parent that is already gone
     * cleared this pointer when it detached its children, so the branch is
     * simply skipped. */
    /* Reparent still-running forked children to the family root, the way Linux
     * reparents an orphan to init.
     *
     * A process with an address space of its own (setsid sleep &, sshd's
     * workers, a daemon started from a shell that then exits) keeps running
     * after its parent's space goes away, but the only record naming that space
     * lived in this registry: the family walk in userland_proc_snapshot_walk()
     * starts at the root and follows child_ctx, so once this registry is freed
     * the process is still alive and yet neither ps nor /proc/<pid> nor kill can
     * find it. Re-filing the record in the root's registry (and pointing its
     * parent_ctx there) keeps it reachable. ppid is left as the dead parent on
     * purpose: userland_parent_alive() then fails when it exits, which is what
     * makes the exit auto-reap instead of leaking a zombie nobody can wait for.
     *
     * Must run before userland_detach_family(), which clears parent_ctx on the
     * very records being moved here. */
    {
        rvvm_userland_t* root = userland_family_root(ctx);
        if (root && root != ctx) {
            rvvm_process_t* moved[64];
            size_t nmoved = 0;

            spin_lock(&ctx->proc_lock);
            vector_foreach (ctx->procs, i) {
                rvvm_process_t* p = vector_at(ctx->procs, i);
                if (p->parent_ctx == ctx && p->child_ctx &&
                    !atomic_load_uint32(&p->exited) && nmoved < STATIC_ARRAY_SIZE(moved)) {
                    moved[nmoved++] = p;
                }
            }
            spin_unlock(&ctx->proc_lock);

            for (size_t i = 0; i < nmoved; i++) {
                RVVM_TRC(RVVM_TRC_JOB, "reparent orphan: pid=%u child_ctx=%p",
                         moved[i]->pid, (void*)moved[i]->child_ctx);
                userland_proc_register(root, moved[i]);
                moved[i]->parent_ctx = root;
            }
        }
    }

    rvvm_userland_t* parent = ctx->parent_ctx;
    userland_detach_family(ctx);
    ctx->parent_ctx = NULL;
    userland_children_remove(parent, ctx);

    /* Every process record goes: nothing can reference them any more - the
     * threads are gone (see the wait above), so the references they held are not
     * coming back. */
    userland_procs_reset(ctx);
    vector_free(ctx->procs);
    /* The id space goes with the last address space holding it: a forked child
     * that outlived this one keeps handing out ids from it (sshd's children
     * after the shell that started the daemon is gone), so this is a refcount
     * drop, not a free. */
    userland_taskids_unref(ctx->taskids);
    ctx->taskids = NULL;
    /* Only an internally created session is ours to free: a host-attached one
     * outlives the machine by design (see rvvm_tty_detach). */
    if (ctx->tty && ctx->tty_owned) {
        rvvm_tty_close(ctx->tty);
    }
    /* Reap what the asset mount handed out. The emulator runs no process
     * teardown, so a guest that exited (or was stopped) without closing its
     * descriptors would otherwise leave the host resources behind them alive -
     * for a stream, the thread pumping it - and that would accumulate run after
     * run until the descriptor table ran out. Closing the read end is also what
     * hands a streaming host its EPIPE so its thread can unwind. */
    for (size_t i = 0; i < RVVM_ASSET_FD_MAX; i++) {
        if (ctx->asset_fds[i]) {
            close(ctx->asset_fds[i]);
            ctx->asset_fds[i] = 0;
        }
    }
    for (size_t i = 0; i < RVVM_ASSET_DIR_MAX; i++) {
        if (ctx->asset_dirs[i].fd) {
            if (ctx->asset_ops && ctx->asset_ops->dir_close) {
                ctx->asset_ops->dir_close(ctx->asset_user, ctx->asset_dirs[i].dir);
            }
            ctx->asset_dirs[i].fd = 0;
        }
    }
    rvvm_free_machine(machine);
    safe_free(ctx);
}

/*
 * Free an instance created with rvvm_user_create() without running it, or
 * discard one whose rvvm_user_linux_ex() was declined. Safe on NULL; do not
 * call it on an instance that rvvm_user_linux_ex() already returned from.
 */
PUBLIC void rvvm_user_free(rvvm_machine_t* machine)
{
    if (!machine) {
        return;
    }
    /* If the calling thread is the one bound to this instance (the failure
     * paths inside rvvm_user_linux_ex() run on the guest thread), drop the
     * binding with it: the context it points at is about to be freed. A host
     * thread freeing an instance it never ran holds no such binding. */
    if (tls_userland == rvvm_userland_ctx(machine)) {
        tls_userland = NULL;
    }
    userland_destroy(machine);
}

/*
 * Run @machine (from rvvm_user_create()) until the guest exits. Blocks the
 * calling thread. The machine and its context are freed before returning.
 */
PUBLIC int rvvm_user_linux_ex(rvvm_machine_t* machine, int argc, char** argv, char** envp)
{
    char path_buf[UAPI_PATH_MAX] = {0};

    if (!machine || !rvvm_userland_ctx(machine)) {
        rvvm_error("Invalid userland machine, use rvvm_user_create()");
        return -1;
    }

    // Bind the calling (main) thread too, for the native paths that do not go
    // through the wrap loop below. This binding is the whole of "which guest is
    // this thread in": every translation helper reads the machine from it, and a
    // second instance in the process binds its own threads to its own context.
    tls_userland = rvvm_userland_ctx(machine);

    /* Reset this instance's per-launch state (a previous guest may have run on
     * the same machine):
     *  - the image descriptors are unloaded and reloaded by
     *    guest_load_image_file() below (a stale .base makes elf_load_file() take
     *    the objcopy path, and the old image blocks the next fixed VMA mapping);
     *  - siga[] carries the previous guest's signal dispositions;
     *  - the process tree is the previous guest's, and the ids it handed out are
     *    meaningless now;
     *  - so are its descriptors, which close here - that is also what reclaims
     *    them rather than leaving them open in the host for the next guest.
     * The brk heap is reset by guest_vm_init() below. */
    rvvm_userland_t* ctx = uctx();
    memset(ctx->siga, 0, sizeof(ctx->siga));
    /* Before the ids are handed out: an image named "init" runs as pid 1 (it
     * refuses to run at all otherwise), everything else starts at 100. */
    ctx->init_pid1 = userland_image_is_init(argv ? argv[0] : NULL);
    userland_procs_reset(ctx);
    /* Free, then init: the previous guest's descriptors close, and the console
     * this one starts with (0/1/2) is put back, so its first dup(2) does not
     * come out as 0. */
    userland_fd_table_free(ctx);
    userland_fd_table_init(ctx);

    /* Path prefix: what the host set with rvvm_user_set_prefix(), which is also
     * where the root row's backing lives - a host directory when there is one, an
     * empty memory filesystem when there is not (see
     * userland_root_backing_sync()). There is no environment override - the rootfs
     * is the host's to name per machine, not a process-wide env. */

    /* The guest starts at its own root. The host process's cwd is not it, and
     * resolving relative guest paths against that host cwd only looked right
     * while the emulator happened to run from inside the prefix. Reset here
     * rather than in create() for the same reason as the prefix above: one
     * machine may boot several guests in a row.
     *
     * An execve() does NOT come through here: a process keeps its cwd across an
     * exec, so guest_exec() leaves ctx->cwd alone. */
    rvvm_strlcpy(ctx->cwd, "/", sizeof(ctx->cwd));
    userland_utsns_unref(ctx->utsns);
    ctx->utsns = userland_utsns_new();

    /* A fresh process starts on an empty address space: the image, the brk heap
     * and the stack are all placed from scratch below (see guest_vm_init()). */
    guest_vm_init();

    stacktrace_init();
    user_fault_handler_install();
    
#if defined(ANDROID)
    /* Set Android I/O callback before initializing cmdpost */
    extern ssize_t android_console_sink(int fd, const void* buf, size_t count);
    rvvm_user_set_console_sink(machine, android_console_sink);
#endif
    
    /* Initialize Android NDK API proxy. The context is whatever this machine's
     * host bound (NULL for a host-less run: vp_cmdpost then falls back to its
     * process-wide default instance, which is what the old globals were). */
    cmdpost_init(rvvm_user_host_ctx(machine));
    const char* host_elf = map_abs_path(path_buf, argv[0]);

    /* The image is opened before anything is torn down, so a program that cannot
     * be run reports the open's errno (guest_open_image() answers ENOEXEC for a
     * file that is not an ELF) instead of failing halfway through a load. */
    rvfile_t* file = guest_open_image(host_elf, argv ? argv[0] : NULL);
    if (!file) {
        rvvm_error("Failed to open ELF file %s (errno %d)", argv[0], errno);
        rvvm_user_free(machine);
        return -1;
    }
    if (!guest_load_image_file(ctx, host_elf, argv ? argv[0] : host_elf, file)) {
        rvclose(file);
        rvvm_error("Failed to load ELF %s (fixed VMA collision?)", argv[0]);
        // Dump the host memory map to find what occupies the guest region
        int maps_fd = open("/proc/self/maps", O_RDONLY);
        if (maps_fd != -1) {
            char chunk[4096];
            ssize_t rd;
            while ((rd = read(maps_fd, chunk, sizeof(chunk))) > 0) {
                if (write(STDERR_FILENO, chunk, rd) != rd) break;
            }
            close(maps_fd);
        }
        rvvm_user_free(machine);
        return -1;
    }
    rvclose(file);

    if (envp == NULL) {
        envp = environ;
    }

    const char* prefix_path = uctx()->prefix_path;
    if (prefix_path && (!getcwd(path_buf, sizeof(path_buf)) || !path_wrapped(path_buf))) {
        if (chdir(prefix_path)) {
            rvvm_error("Failed to chdir to userland prefix %s", prefix_path);
        }
    }

    //rvvm_set_loglevel(LOG_INFO);

    rvvm_addr_t stack_top = guest_setup_stack(ctx, (size_t)argc, argv, envp);

    jump_start(guest_entry_point(ctx), stack_top, ctx->main_elf_path, argc, argv);

    /* End the Android NDK API proxy's part in this run - not cmdpost_cleanup():
     * that dismantles the bridge the *host* owns, and the host may still want
     * it for another guest (the Android activity reuses the process, the win32
     * launcher boots guest after guest). Tearing it down from here is what left
     * a relaunched guest without window/GL/audio callbacks, since this runs on
     * the exiting guest's thread while the host may already be registering
     * callbacks for the next one. The host calls cmdpost_cleanup() itself, from
     * its own teardown. */
    cmdpost_end_run(rvvm_user_host_ctx(machine));

    /* Guest threads wind down asynchronously: wait for them to leave the
     * machine before freeing it. On timeout, leak the machine instead of
     * leaving a running vCPU on freed memory. */
    if (userland_threads_gone(ctx, 1000)) {
        tls_userland = NULL;
        userland_destroy(machine);
    } else {
        rvvm_warn("Guest threads linger after exit, leaking userland machine");
    }
    return 0;
}

/* Single-instance convenience entry: creates its own userland instance, runs it
 * and frees it. Equivalent to rvvm_user_create() + rvvm_user_linux_ex(). */
int rvvm_user_linux(int argc, char** argv, char** envp)
{
    rvvm_machine_t* machine = rvvm_user_create();
    if (!machine) {
        return -1;
    }
    return rvvm_user_linux_ex(machine, argc, argv, envp);
}

#else

#include "utils.h"

rvvm_machine_t* rvvm_user_create(void)
{
    rvvm_warn("Userland emulation not available, define RVVM_USER_TEST");
    return NULL;
}

int rvvm_user_linux_ex(rvvm_machine_t* machine, int argc, char** argv, char** envp)
{
    UNUSED(machine); UNUSED(argc); UNUSED(argv); UNUSED(envp);
    rvvm_warn("Userland emulation not available, define RVVM_USER_TEST");
    return -1;
}

int rvvm_user_linux(int argc, char** argv, char** envp)
{
    UNUSED(argc); UNUSED(argv); UNUSED(envp);
    rvvm_warn("Userland emulation not available, define RVVM_USER_TEST");
    return -1;
}

void rvvm_user_free(rvvm_machine_t* machine)
{
    UNUSED(machine);
}

void rvvm_user_set_console_sink(rvvm_machine_t* machine, rvvm_user_console_sink sink)
{
    UNUSED(machine); UNUSED(sink);
}

void rvvm_user_set_host_ctx(rvvm_machine_t* machine, void* host_ctx)
{
    UNUSED(machine); UNUSED(host_ctx);
}

void* rvvm_user_host_ctx(rvvm_machine_t* machine)
{
    UNUSED(machine);
    return NULL;
}

rvvm_machine_t* rvvm_user_current_machine(void)
{
    return NULL;
}

void rvvm_user_set_exit_callback(rvvm_machine_t* machine, rvvm_user_exit_callback callback)
{
    UNUSED(machine); UNUSED(callback);
}

void rvvm_user_stop(rvvm_machine_t* machine, int exit_code)
{
    UNUSED(machine); UNUSED(exit_code);
}

bool rvvm_user_suspend(rvvm_machine_t* machine)
{
    UNUSED(machine);
    return true;
}

void rvvm_user_resume(rvvm_machine_t* machine)
{
    UNUSED(machine);
}

bool rvvm_user_is_suspended(rvvm_machine_t* machine)
{
    UNUSED(machine);
    return false;
}

#endif
