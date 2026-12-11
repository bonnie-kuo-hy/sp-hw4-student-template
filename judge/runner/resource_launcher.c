#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

/* A small parent with a fresh resource history waits for the actual target.
   The record pipe belongs only to the Judge; the target never inherits it. */
int main(int argc, char **argv)
{
    if (argc < 3)
        return 125;
    char *end;
    errno = 0;
    long descriptor = strtol(argv[1], &end, 10);
    if (errno || *end || descriptor < 3 || descriptor > 1048576)
        return 125;
    int status_fd = (int)descriptor;
    int error_pipe[2];
    if (pipe(error_pipe) != 0 || fcntl(error_pipe[1], F_SETFD, FD_CLOEXEC) != 0)
        return 125;
    pid_t child = fork();
    if (child < 0)
        return 125;
    if (child == 0) {
        close(status_fd);
        close(error_pipe[0]);
        execvp(argv[2], argv + 2);
        int error = errno;
        ssize_t reported = write(error_pipe[1], &error, sizeof(error));
        (void)reported;
        _exit(127);
    }
    close(error_pipe[1]);
    int status;
    struct rusage usage;
    pid_t waited;
    do {
        waited = wait4(child, &status, 0, &usage);
    } while (waited < 0 && errno == EINTR);
    if (waited != child)
        return 125;
    int exec_error = 0;
    ssize_t count;
    do {
        count = read(error_pipe[0], &exec_error, sizeof(exec_error));
    } while (count < 0 && errno == EINTR);
    close(error_pipe[0]);
    if (count != 0 && count != (ssize_t)sizeof(exec_error))
        return 125;
    char record[160];
    int length = snprintf(record, sizeof(record), "HW4R1 %d %d %lld %lld %ld\n",
                          status, exec_error,
                          (long long)usage.ru_utime.tv_sec * 1000000 + usage.ru_utime.tv_usec,
                          (long long)usage.ru_stime.tv_sec * 1000000 + usage.ru_stime.tv_usec,
                          usage.ru_maxrss);
    if (length <= 0 || (size_t)length >= sizeof(record))
        return 125;
    for (int sent = 0; sent < length;) {
        ssize_t wrote = write(status_fd, record + sent, (size_t)(length - sent));
        if (wrote <= 0 && errno == EINTR)
            continue;
        if (wrote <= 0)
            return 125;
        sent += (int)wrote;
    }
    close(status_fd);
    return 0;
}
