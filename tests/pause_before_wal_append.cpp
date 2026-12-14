// Linked only into the fault-injection server. Leave WAL creation and network I/O alone.
#include <csignal>
#include <cstddef>
#include <sys/stat.h>
#include <unistd.h>

extern "C" ssize_t __real_write(int fd, const void* data, std::size_t size);

extern "C" ssize_t __wrap_write(int fd, const void* data, std::size_t size) {
    struct stat status {};
    if (fd > STDERR_FILENO && ::fstat(fd, &status) == 0 &&
        S_ISREG(status.st_mode) && status.st_size > 0) {
        ::raise(SIGSTOP);
    }
    return __real_write(fd, data, size);
}
