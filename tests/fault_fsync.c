/* Link only into the integration test binary compiled with -Dfsync=test_fsync. */
#undef fsync
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int test_fsync(int fd) {
    struct stat target, store;
    if (fstat(fd, &target) != 0) return -1;
    const char *fault = getenv("TEST_FSYNC");
    if (fault && strcmp(fault, "file") == 0 && S_ISREG(target.st_mode)) {
        errno = EINVAL;
        return -1;
    }
    if (fault && strcmp(fault, "store") == 0 && stat(".tickets", &store) == 0 &&
        target.st_dev == store.st_dev && target.st_ino == store.st_ino) {
        errno = EIO;
        return -1;
    }
    return fsync(fd);
}
