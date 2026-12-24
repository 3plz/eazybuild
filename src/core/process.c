#define _XOPEN_SOURCE 700

#include "core/process.h"
#include "core/util.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct {
    int in_use;
    size_t job_idx;
    pid_t pid;
    int stdout_fd;
    int stderr_fd;
    char *out_buf;
    size_t out_len;
    size_t out_cap;
    char *err_buf;
    size_t err_len;
    size_t err_cap;
} EzActiveProc;

static void print_cmd(const EzStrVec *cmd)
{
    fprintf(stdout, "[cmd]");
    for (size_t i = 0; i < cmd->count; i++) {
        fprintf(stdout, " %s", cmd->items[i]);
    }
    fprintf(stdout, "\n");
}

static char **build_argv(const EzStrVec *cmd)
{
    char **argv = ez_xmalloc((cmd->count + 1) * sizeof(*argv));
    for (size_t i = 0; i < cmd->count; i++) {
        argv[i] = (char *)cmd->items[i];
    }
    argv[cmd->count] = NULL;
    return argv;
}

static int wait_for_child(pid_t pid, int *out_status)
{
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            fprintf(stderr, "eazybuild: waitpid failed: %s\n", strerror(errno));
            return -1;
        }
    }
    if (out_status) {
        *out_status = status;
    }
    return 0;
}

static void set_cloexec(int fd)
{
    int flags = fcntl(fd, F_GETFD);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
}

static void close_if_open(int *fd)
{
    if (*fd >= 0) {
        close(*fd);
        *fd = -1;
    }
}

static void append_buf(char **buf, size_t *len, size_t *cap, const char *data, size_t n)
{
    if (*len + n > *cap) {
        size_t next_cap = *cap ? *cap : 4096;
        while (next_cap < *len + n) {
            next_cap *= 2;
        }
        *buf = ez_xrealloc(*buf, next_cap);
        *cap = next_cap;
    }
    memcpy(*buf + *len, data, n);
    *len += n;
}

static void flush_active_output(const EzActiveProc *slot)
{
    if (slot->out_len > 0) {
        fwrite(slot->out_buf, 1, slot->out_len, stdout);
        fflush(stdout);
    }
    if (slot->err_len > 0) {
        fwrite(slot->err_buf, 1, slot->err_len, stderr);
        fflush(stderr);
    }
}

static void release_active_slot(EzActiveProc *slot)
{
    close_if_open(&slot->stdout_fd);
    close_if_open(&slot->stderr_fd);
    free(slot->out_buf);
    free(slot->err_buf);
    memset(slot, 0, sizeof(*slot));
    slot->stdout_fd = -1;
    slot->stderr_fd = -1;
}

static int spawn_buffered_job(EzActiveProc *slot, EzProcessJob *job, size_t job_idx, int verbose)
{
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};

    if (pipe(out_pipe) != 0) {
        fprintf(stderr, "eazybuild: pipe failed: %s\n", strerror(errno));
        return -1;
    }
    if (pipe(err_pipe) != 0) {
        fprintf(stderr, "eazybuild: pipe failed: %s\n", strerror(errno));
        close(out_pipe[0]);
        close(out_pipe[1]);
        return -1;
    }

    set_cloexec(out_pipe[0]);
    set_cloexec(err_pipe[0]);

    char **argv = build_argv(job->cmd);

    if (job->label) {
        fprintf(stdout, "%s\n", job->label);
    }
    if (verbose) {
        print_cmd(job->cmd);
    }
    fflush(stdout);
    fflush(stderr);

    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "eazybuild: fork failed: %s\n", strerror(errno));
        free(argv);
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);
        return -1;
    }

    if (pid == 0) {
        if (dup2(out_pipe[1], STDOUT_FILENO) < 0 || dup2(err_pipe[1], STDERR_FILENO) < 0) {
            _exit(127);
        }
        if (out_pipe[0] != STDOUT_FILENO && out_pipe[0] != STDERR_FILENO) {
            close(out_pipe[0]);
        }
        if (out_pipe[1] != STDOUT_FILENO && out_pipe[1] != STDERR_FILENO) {
            close(out_pipe[1]);
        }
        if (err_pipe[0] != STDOUT_FILENO && err_pipe[0] != STDERR_FILENO) {
            close(err_pipe[0]);
        }
        if (err_pipe[1] != STDOUT_FILENO && err_pipe[1] != STDERR_FILENO) {
            close(err_pipe[1]);
        }
        execvp(argv[0], argv);
        fprintf(stderr, "eazybuild: exec '%s' failed: %s\n", argv[0], strerror(errno));
        _exit(127);
    }

    free(argv);
    close(out_pipe[1]);
    close(err_pipe[1]);

    slot->in_use = 1;
    slot->job_idx = job_idx;
    slot->pid = pid;
    slot->stdout_fd = out_pipe[0];
    slot->stderr_fd = err_pipe[0];
    slot->out_buf = NULL;
    slot->out_len = 0;
    slot->out_cap = 0;
    slot->err_buf = NULL;
    slot->err_len = 0;
    slot->err_cap = 0;

    job->ran = 1;
    return 0;
}

static void drain_pipe_fd(EzActiveProc *slot, int is_err, short revents)
{
    int *fd = is_err ? &slot->stderr_fd : &slot->stdout_fd;
    if (*fd < 0) {
        return;
    }
    if (revents & POLLNVAL) {
        close_if_open(fd);
        return;
    }
    if (!(revents & (POLLIN | POLLHUP | POLLERR))) {
        return;
    }

    char buf[4096];
    ssize_t n = read(*fd, buf, sizeof(buf));
    if (n > 0) {
        if (is_err) {
            append_buf(&slot->err_buf, &slot->err_len, &slot->err_cap, buf, (size_t)n);
        } else {
            append_buf(&slot->out_buf, &slot->out_len, &slot->out_cap, buf, (size_t)n);
        }
    } else if (n == 0) {
        close_if_open(fd);
    } else if (errno != EINTR) {
        close_if_open(fd);
    }
}

int ez_cpu_count(void)
{
#ifdef _SC_NPROCESSORS_ONLN
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n > 0) {
        return n > INT_MAX ? INT_MAX : (int)n;
    }
#endif
    return 1;
}

int ez_run_process(const EzStrVec *cmd, int verbose, int dry_run)
{
    if (verbose || dry_run) {
        print_cmd(cmd);
    }
    if (dry_run) {
        return 0;
    }

    char **argv = build_argv(cmd);
    fflush(stdout);
    fflush(stderr);

    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "eazybuild: fork failed: %s\n", strerror(errno));
        free(argv);
        return -1;
    }

    if (pid == 0) {
        execvp(argv[0], argv);
        fprintf(stderr, "eazybuild: exec '%s' failed: %s\n", argv[0], strerror(errno));
        _exit(127);
    }

    free(argv);

    int status = 0;
    if (wait_for_child(pid, &status) != 0) {
        return -1;
    }

    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    return 1;
}

int ez_run_processes(EzProcessJob *jobs, size_t count, int max_jobs, int verbose, int dry_run)
{
    for (size_t i = 0; i < count; i++) {
        jobs[i].ran = 0;
        jobs[i].exit_code = 0;
    }
    if (count == 0) {
        return 0;
    }

    if (dry_run) {
        for (size_t i = 0; i < count; i++) {
            jobs[i].ran = 1;
            jobs[i].exit_code = 0;
            if (jobs[i].label) {
                fprintf(stdout, "%s\n", jobs[i].label);
            }
            print_cmd(jobs[i].cmd);
        }
        return 0;
    }

    if (max_jobs <= 1 || count == 1) {
        for (size_t i = 0; i < count; i++) {
            if (jobs[i].label) {
                fprintf(stdout, "%s\n", jobs[i].label);
            }
            jobs[i].ran = 1;
            jobs[i].exit_code = ez_run_process(jobs[i].cmd, verbose, 0);
            if (jobs[i].exit_code != 0) {
                return -1;
            }
        }
        return 0;
    }

    size_t limit = (size_t)max_jobs < count ? (size_t)max_jobs : count;
    EzActiveProc *slots = ez_xmalloc(limit * sizeof(*slots));
    struct pollfd *pfds = ez_xmalloc(limit * 2 * sizeof(*pfds));
    size_t *pfd_slot = ez_xmalloc(limit * 2 * sizeof(*pfd_slot));
    int *pfd_is_err = ez_xmalloc(limit * 2 * sizeof(*pfd_is_err));

    for (size_t i = 0; i < limit; i++) {
        memset(&slots[i], 0, sizeof(slots[i]));
        slots[i].stdout_fd = -1;
        slots[i].stderr_fd = -1;
    }

    size_t next_idx = 0;
    size_t active = 0;
    int failed = 0;

    while ((!failed && next_idx < count) || active > 0) {
        while (!failed && active < limit && next_idx < count) {
            size_t s = 0;
            while (slots[s].in_use) {
                s++;
            }
            if (spawn_buffered_job(&slots[s], &jobs[next_idx], next_idx, verbose) != 0) {
                jobs[next_idx].exit_code = -1;
                failed = 1;
                break;
            }
            next_idx++;
            active++;
        }

        if (active == 0) {
            break;
        }

        size_t nfds = 0;
        for (size_t s = 0; s < limit; s++) {
            if (!slots[s].in_use) {
                continue;
            }
            if (slots[s].stdout_fd >= 0) {
                pfds[nfds].fd = slots[s].stdout_fd;
                pfds[nfds].events = POLLIN;
                pfds[nfds].revents = 0;
                pfd_slot[nfds] = s;
                pfd_is_err[nfds] = 0;
                nfds++;
            }
            if (slots[s].stderr_fd >= 0) {
                pfds[nfds].fd = slots[s].stderr_fd;
                pfds[nfds].events = POLLIN;
                pfds[nfds].revents = 0;
                pfd_slot[nfds] = s;
                pfd_is_err[nfds] = 1;
                nfds++;
            }
        }

        if (nfds > 0) {
            int prc = poll(pfds, (nfds_t)nfds, -1);
            if (prc < 0) {
                if (errno == EINTR) {
                    continue;
                }
                fprintf(stderr, "eazybuild: poll failed: %s\n", strerror(errno));
                failed = 1;
                for (size_t s = 0; s < limit; s++) {
                    if (!slots[s].in_use) {
                        continue;
                    }
                    close_if_open(&slots[s].stdout_fd);
                    close_if_open(&slots[s].stderr_fd);
                }
            } else {
                for (size_t p = 0; p < nfds; p++) {
                    if (pfds[p].revents != 0) {
                        drain_pipe_fd(&slots[pfd_slot[p]], pfd_is_err[p], pfds[p].revents);
                    }
                }
            }
        }

        for (size_t s = 0; s < limit; s++) {
            if (!slots[s].in_use || slots[s].stdout_fd >= 0 || slots[s].stderr_fd >= 0) {
                continue;
            }
            int status = 0;
            int exit_code = 1;
            if (wait_for_child(slots[s].pid, &status) == 0) {
                exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
            }
            jobs[slots[s].job_idx].exit_code = exit_code;
            flush_active_output(&slots[s]);
            if (exit_code != 0) {
                failed = 1;
            }
            release_active_slot(&slots[s]);
            active--;
        }
    }

    free(pfd_is_err);
    free(pfd_slot);
    free(pfds);
    free(slots);
    return failed ? -1 : 0;
}

int ez_run_shell(const char *command, int verbose, int dry_run)
{
    if (verbose || dry_run) {
        fprintf(stdout, "[step] %s\n", command);
    }
    if (dry_run) {
        return 0;
    }

    int status = system(command);
    if (status == -1) {
        fprintf(stderr, "eazybuild: failed to run step '%s': %s\n", command, strerror(errno));
        return -1;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        return 0;
    }
    fprintf(stderr, "eazybuild: step failed: %s\n", command);
    return -1;
}
