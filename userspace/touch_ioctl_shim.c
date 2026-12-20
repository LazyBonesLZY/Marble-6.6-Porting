// SPDX-License-Identifier: MIT
/* Experimental service-scoped Android arm64 bridge. No kernel/firmware writes.
 * Export a fixed third register argument: Android ioctl callers may omit it;
 * it is forwarded untouched for commands whose kernel ignores the argument.
 * Only the audited official touch HAL's valid in-process int buffers are read.
 */
typedef unsigned long usize;
extern long syscall(long, ...);
extern long readlink(const char *, char *, usize);
extern int *__errno(void);
#ifndef SHIM_TEST
#define forward_ioctl(fd, cmd, arg) ((int)syscall(29L, (fd), (cmd), (arg)))
#define shim_errno (*__errno())
#else
extern int test_forward(int, unsigned int, void *);
extern int test_errno;
#define forward_ioctl test_forward
#define shim_errno test_errno
#endif

static int fail(int error) { shim_errno = error; return -1; }

static int target_fd(int fd)
{
    char path[40] = "/proc/self/fd/", digits[12], dest[128];
    const char target[] = "/dev/xiaomi-touch";
    unsigned int n; int i = 0, pos = 14; long count;
    if (fd < 0) { shim_errno = 9; return -1; }
    n = (unsigned int)fd;
    do { digits[i++] = (char)('0' + n % 10); n /= 10; } while (n);
    while (i) path[pos++] = digits[--i];
    path[pos] = 0;
    count = readlink(path, dest, sizeof(dest));
    if (count < 0) return -1;
    if (count != (long)(sizeof(target) - 1)) return 0;
    for (i = 0; i < count; i++) if (dest[i] != target[i]) return 0;
    return 1;
}

__attribute__((visibility("default")))
int ioctl(int fd, unsigned int cmd, void *arg)
{
    int matched, *legacy, native[2], result, saved = shim_errno;
    /* Every unsized 'T' request is classified, including unsupported commands. */
    if ((cmd & 0xffffff00U) != 0x5400U)
        return forward_ioctl(fd, cmd, arg);
    matched = target_fd(fd);
    if (matched < 0) {
        if (shim_errno == 13 && cmd != 0x5400U) {
            shim_errno = saved;
            return forward_ioctl(fd, cmd, arg);
        }
        return -1; /* fail closed, preserve readlink errno */
    }
    shim_errno = saved;
    if (!matched) return forward_ioctl(fd, cmd, arg);
    if (cmd != 0x5400U && cmd != 0x5401U) return fail(95);
    if (!arg) return fail(14);
    legacy = (int *)arg;
    if (legacy[0] != 0) return fail(22);
    if (legacy[1] == 14) native[0] = 1;
    else if (legacy[1] == 21) native[0] = 0;
    else return fail(95);
    native[1] = 0;
    if (cmd == 0x5400U) {
        if ((unsigned int)legacy[2] > 1U) return fail(22);
        native[1] = legacy[2];
        return forward_ioctl(fd, 0x40085400U, native);
    }
    result = forward_ioctl(fd, 0x80085401U, native);
    if (result < 0) return result;
    legacy[0] = native[1];
    return result;
}
