// SPDX-License-Identifier: MIT
/* Private RPC-only bridge for the single C API absent from VNDK 32.
 * DmabufSetName compatibility contract for the retained RPC libraries:
 * null allocator => -EINVAL; copy at most 31 bytes; ioctl 0x40086201;
 * retry exactly -1/EINTR; otherwise preserve ioctl return and errno.
 * The allocator is only validated, never dereferenced (the method is static).
 * All other heap APIs resolve from the unmodified libdmabufheap dependency.
 */
extern int ioctl(int fd, unsigned long request, ...);
extern int *__errno(void);
__attribute__((visibility("default")))
int DmabufSetName(void *allocator, unsigned int fd, const char *name) {
    char truncated[32];
    unsigned int n = 0;
    int result;
    if (!allocator || !name) return -22;
    while (n < 31 && name[n]) {
        truncated[n] = name[n];
        ++n;
    }
    truncated[n] = 0;
    do {
        result = ioctl((int)fd, 0x40086201UL, truncated);
    } while (result == -1 && *__errno() == 4);
    return result;
}
