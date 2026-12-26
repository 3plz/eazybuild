#define _XOPEN_SOURCE 700

#include "core/process.h"
#include "core/util.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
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
    double start_s;
} EzActiveProc;

typedef struct {
    int enabled;
    int drawn;
    size_t limit;
    size_t count;
    size_t slot_digits;
    size_t prefix_w;
    size_t name_w;
    size_t left_w;
    size_t bar_w;
    size_t suffix_w;
    double start_s;
    double last_draw_s;
    size_t *done_by_slot;
    char *frame_buf;
    size_t frame_len;
    size_t frame_cap;
} EzProgressUI;

static volatile sig_atomic_t g_tui_cursor_hidden;
static struct sigaction g_old_sigint;
static struct sigaction g_old_sigterm;
static int g_tui_sigs_installed;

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

static void append_cstr(char **buf, size_t *len, size_t *cap, const char *s)
{
    append_buf(buf, len, cap, s, strlen(s));
}

static void append_repeat(char **buf, size_t *len, size_t *cap, char ch, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        append_buf(buf, len, cap, &ch, 1);
    }
}

static double monotonic_seconds(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0.0;
    }
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static size_t count_digits(size_t value)
{
    size_t digits = 1;
    while (value >= 10) {
        value /= 10;
        digits++;
    }
    return digits;
}

static const char *job_display_name(const EzProcessJob *job)
{
    if (job->name && job->name[0] != '\0') {
        return job->name;
    }
    if (job->label && job->label[0] != '\0') {
        return job->label;
    }
    if (job->cmd && job->cmd->count > 0 && job->cmd->items[0]) {
        return job->cmd->items[0];
    }
    return "";
}

static void append_sanitized_name(char **buf, size_t *len, size_t *cap, const char *src,
                                  size_t width)
{
    size_t src_len = strlen(src);
    if (src_len <= width) {
        for (size_t i = 0; i < src_len; i++) {
            unsigned char c = (unsigned char)src[i];
            char out = (c < 0x20 || c == 0x7f) ? ' ' : (char)c;
            append_buf(buf, len, cap, &out, 1);
        }
        append_repeat(buf, len, cap, ' ', width - src_len);
        return;
    }

    if (width <= 3) {
        append_repeat(buf, len, cap, '.', width);
        return;
    }

    size_t tail_max = width - 3;
    size_t start = src_len - tail_max;
    while (start < src_len && (((unsigned char)src[start] & 0xC0) == 0x80)) {
        start++;
    }
    size_t copied = src_len - start;
    append_buf(buf, len, cap, "...", 3);
    for (size_t i = start; i < src_len; i++) {
        unsigned char c = (unsigned char)src[i];
        char out = (c < 0x20 || c == 0x7f) ? ' ' : (char)c;
        append_buf(buf, len, cap, &out, 1);
    }
    if (copied < tail_max) {
        append_repeat(buf, len, cap, ' ', tail_max - copied);
    }
}

static void tui_signal_handler(int sig)
{
    int saved_errno = errno;
    if (g_tui_cursor_hidden) {
        const char seq[] = "\x1b[?25h\n";
        ssize_t written = write(STDOUT_FILENO, seq, sizeof(seq) - 1);
        (void)written;
        g_tui_cursor_hidden = 0;
    }
    const struct sigaction *old = (sig == SIGINT) ? &g_old_sigint : &g_old_sigterm;
    sigaction(sig, old, NULL);
    errno = saved_errno;
    raise(sig);
}

static void tui_install_signals(void)
{
    if (g_tui_sigs_installed) {
        return;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = tui_signal_handler;
    sigemptyset(&sa.sa_mask);

    sigaction(SIGINT, NULL, &g_old_sigint);
    if (g_old_sigint.sa_handler != SIG_IGN) {
        sigaction(SIGINT, &sa, NULL);
    }
    sigaction(SIGTERM, NULL, &g_old_sigterm);
    if (g_old_sigterm.sa_handler != SIG_IGN) {
        sigaction(SIGTERM, &sa, NULL);
    }
    g_tui_sigs_installed = 1;
}

static void tui_restore_signals(void)
{
    if (!g_tui_sigs_installed) {
        return;
    }
    if (g_old_sigint.sa_handler != SIG_IGN) {
        sigaction(SIGINT, &g_old_sigint, NULL);
    }
    if (g_old_sigterm.sa_handler != SIG_IGN) {
        sigaction(SIGTERM, &g_old_sigterm, NULL);
    }
    g_tui_sigs_installed = 0;
}

static void tui_clear(EzProgressUI *ui)
{
    if (!ui || !ui->enabled || !ui->drawn) {
        return;
    }
    fprintf(stdout, "\x1b[%zuA\r\x1b[J", ui->limit + 1);
    fflush(stdout);
    ui->drawn = 0;
}

static void tui_init(EzProgressUI *ui, size_t count, size_t limit, int plain)
{
    memset(ui, 0, sizeof(*ui));
    if (plain || !isatty(STDOUT_FILENO)) {
        return;
    }

    const char *term = getenv("TERM");
    if (!term || term[0] == '\0' || strcmp(term, "dumb") == 0) {
        return;
    }

    struct winsize ws;
    memset(&ws, 0, sizeof(ws));
    size_t term_cols = 80;
    size_t term_rows = 0;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0) {
        if (ws.ws_col > 0) {
            term_cols = (size_t)ws.ws_col;
        }
        if (ws.ws_row > 0) {
            term_rows = (size_t)ws.ws_row;
        }
    }
    if (term_rows > 0 && limit + 2 > term_rows) {
        return;
    }

    size_t slot_digits = count_digits(limit);
    size_t total_digits = count_digits(count);
    size_t prefix_w = slot_digits + 4;
    size_t suffix_w = total_digits * 2 + 1;
    if (suffix_w < 6) {
        suffix_w = 6;
    }

    size_t min_left = prefix_w + 8;
    if (min_left < 7) {
        min_left = 7;
    }

    size_t bar_w = 21;
    size_t fixed = 2 + suffix_w + 1 + (bar_w + 2);
    while (bar_w > 12 && (term_cols <= fixed + 1 || term_cols - 1 - fixed < min_left)) {
        bar_w--;
        fixed = 2 + suffix_w + 1 + (bar_w + 2);
    }

    if (term_cols <= fixed + 1) {
        return;
    }
    size_t left_w = term_cols - 1 - fixed;
    if (left_w < 7 || left_w < prefix_w + 6) {
        return;
    }

    ui->enabled = 1;
    ui->limit = limit;
    ui->count = count;
    ui->slot_digits = slot_digits;
    ui->prefix_w = prefix_w;
    ui->left_w = left_w;
    ui->name_w = left_w - prefix_w;
    ui->bar_w = bar_w;
    ui->suffix_w = suffix_w;
    ui->start_s = monotonic_seconds();
    ui->last_draw_s = ui->start_s - 1.0;
    ui->done_by_slot = ez_xmalloc(limit * sizeof(*ui->done_by_slot));
    memset(ui->done_by_slot, 0, limit * sizeof(*ui->done_by_slot));
    tui_install_signals();
}

static void tui_append_bar(EzProgressUI *ui, size_t filled)
{
    if (filled > ui->bar_w) {
        filled = ui->bar_w;
    }
    append_buf(&ui->frame_buf, &ui->frame_len, &ui->frame_cap, "[", 1);
    append_repeat(&ui->frame_buf, &ui->frame_len, &ui->frame_cap, '#', filled);
    append_repeat(&ui->frame_buf, &ui->frame_len, &ui->frame_cap, '-', ui->bar_w - filled);
    append_buf(&ui->frame_buf, &ui->frame_len, &ui->frame_cap, "]", 1);
}

static void tui_render(EzProgressUI *ui, const EzActiveProc *slots, const EzProcessJob *jobs,
                       size_t done_count, int queue_empty, int is_final, int failed)
{
    if (!ui->enabled) {
        return;
    }

    double now = monotonic_seconds();
    ui->frame_len = 0;

    if (!ui->drawn) {
        append_cstr(&ui->frame_buf, &ui->frame_len, &ui->frame_cap, "\x1b[?25l");
        g_tui_cursor_hidden = 1;
    } else {
        char move_up[32];
        snprintf(move_up, sizeof(move_up), "\x1b[%zuA\r", ui->limit + 1);
        append_cstr(&ui->frame_buf, &ui->frame_len, &ui->frame_cap, move_up);
    }

    for (size_t s = 0; s < ui->limit; s++) {
        char prefix[32];
        snprintf(prefix, sizeof(prefix), "[%*zu]: ", (int)ui->slot_digits, s + 1);
        append_cstr(&ui->frame_buf, &ui->frame_len, &ui->frame_cap, prefix);

        size_t filled = 0;
        char suffix[64];
        memset(suffix, ' ', ui->suffix_w);
        suffix[ui->suffix_w] = '\0';

        if (slots[s].in_use) {
            const char *name = job_display_name(&jobs[slots[s].job_idx]);
            append_sanitized_name(&ui->frame_buf, &ui->frame_len, &ui->frame_cap, name, ui->name_w);

            double elapsed = now - slots[s].start_s;
            if (elapsed < 0.0) {
                elapsed = 0.0;
            }
            /* Compiler processes do not report percent completion, so fill smoothly by elapsed time
             * and cap below 100% until the process exits. */
            double frac = elapsed / (elapsed + 0.35);
            filled = (size_t)(frac * (double)ui->bar_w);
            if (filled < 1) {
                filled = 1;
            }
            if (filled >= ui->bar_w) {
                filled = ui->bar_w - 1;
            }

            if (elapsed < 999.95) {
                snprintf(suffix, sizeof(suffix), "%*.1fs", (int)(ui->suffix_w - 1), elapsed);
            } else {
                snprintf(suffix, sizeof(suffix), "%*.0fs", (int)(ui->suffix_w - 1), elapsed);
            }
        } else if ((is_final || queue_empty) && ui->done_by_slot[s] > 0) {
            char done_label[48];
            snprintf(done_label, sizeof(done_label), "done (%zu)", ui->done_by_slot[s]);
            append_sanitized_name(&ui->frame_buf, &ui->frame_len, &ui->frame_cap, done_label,
                                  ui->name_w);
            filled = ui->bar_w;
        } else {
            append_sanitized_name(&ui->frame_buf, &ui->frame_len, &ui->frame_cap, "idle",
                                  ui->name_w);
            filled = 0;
        }

        append_cstr(&ui->frame_buf, &ui->frame_len, &ui->frame_cap, "  ");
        append_cstr(&ui->frame_buf, &ui->frame_len, &ui->frame_cap, suffix);
        append_cstr(&ui->frame_buf, &ui->frame_len, &ui->frame_cap, " ");
        tui_append_bar(ui, filled);
        append_cstr(&ui->frame_buf, &ui->frame_len, &ui->frame_cap, "\x1b[K\n");
    }

    const char *total_label = "[Total]";
    size_t total_label_len = strlen(total_label);
    char total_suffix[96];
    snprintf(total_suffix, sizeof(total_suffix), "%zu/%zu", done_count, ui->count);
    size_t total_suffix_len = strlen(total_suffix);
    size_t total_budget = ui->left_w + 2 + ui->suffix_w;

    if (is_final) {
        char extra[32];
        if (failed) {
            snprintf(extra, sizeof(extra), " fail");
        } else {
            double total_elapsed = now - ui->start_s;
            if (total_elapsed < 0.0) {
                total_elapsed = 0.0;
            }
            snprintf(extra, sizeof(extra), "  %.1fs", total_elapsed);
        }
        size_t extra_len = strlen(extra);
        if (total_label_len + 2 + total_suffix_len + extra_len <= total_budget &&
            total_suffix_len + extra_len < sizeof(total_suffix)) {
            memcpy(total_suffix + total_suffix_len, extra, extra_len + 1);
            total_suffix_len += extra_len;
        }
    }

    append_cstr(&ui->frame_buf, &ui->frame_len, &ui->frame_cap, total_label);
    if (total_budget > total_label_len + total_suffix_len) {
        append_repeat(&ui->frame_buf, &ui->frame_len, &ui->frame_cap, ' ',
                      total_budget - total_label_len - total_suffix_len);
    }
    append_cstr(&ui->frame_buf, &ui->frame_len, &ui->frame_cap, total_suffix);
    append_cstr(&ui->frame_buf, &ui->frame_len, &ui->frame_cap, " ");

    size_t total_filled = ui->count > 0 ? (done_count * ui->bar_w) / ui->count : ui->bar_w;
    tui_append_bar(ui, total_filled);
    append_cstr(&ui->frame_buf, &ui->frame_len, &ui->frame_cap, "\x1b[K\n");

    fwrite(ui->frame_buf, 1, ui->frame_len, stdout);
    fflush(stdout);
    ui->drawn = 1;
    ui->last_draw_s = now;
}

static void tui_finish(EzProgressUI *ui)
{
    if (ui->enabled) {
        if (g_tui_cursor_hidden) {
            fwrite("\x1b[?25h", 1, 6, stdout);
            fflush(stdout);
            g_tui_cursor_hidden = 0;
        }
        tui_restore_signals();
    }
    free(ui->done_by_slot);
    free(ui->frame_buf);
    memset(ui, 0, sizeof(*ui));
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

static int spawn_buffered_job(EzActiveProc *slot, EzProcessJob *job, size_t job_idx, int verbose,
                              EzProgressUI *ui)
{
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};

    if (pipe(out_pipe) != 0) {
        tui_clear(ui);
        fprintf(stderr, "eazybuild: pipe failed: %s\n", strerror(errno));
        return -1;
    }
    if (pipe(err_pipe) != 0) {
        close(out_pipe[0]);
        close(out_pipe[1]);
        tui_clear(ui);
        fprintf(stderr, "eazybuild: pipe failed: %s\n", strerror(errno));
        return -1;
    }

    set_cloexec(out_pipe[0]);
    set_cloexec(err_pipe[0]);

    char **argv = build_argv(job->cmd);

    if (ui && ui->enabled) {
        if (verbose) {
            tui_clear(ui);
            print_cmd(job->cmd);
        }
    } else {
        if (job->label) {
            fprintf(stdout, "%s\n", job->label);
        }
        if (verbose) {
            print_cmd(job->cmd);
        }
    }
    fflush(stdout);
    fflush(stderr);

    pid_t pid = fork();
    if (pid < 0) {
        free(argv);
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);
        tui_clear(ui);
        fprintf(stderr, "eazybuild: fork failed: %s\n", strerror(errno));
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
    slot->start_s = monotonic_seconds();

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

int ez_replace_process(const EzStrVec *cmd, int verbose)
{
    if (verbose) {
        print_cmd(cmd);
    }
    char **argv = build_argv(cmd);
    fflush(stdout);
    fflush(stderr);
    execvp(argv[0], argv);
    fprintf(stderr, "eazybuild: exec '%s' failed: %s\n", argv[0], strerror(errno));
    free(argv);
    return 127;
}

int ez_run_processes(EzProcessJob *jobs, size_t count, int max_jobs, int verbose, int dry_run,
                     int plain)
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

    EzProgressUI ui;
    tui_init(&ui, count, limit, plain);

    size_t next_idx = 0;
    size_t active = 0;
    size_t done_count = 0;
    int failed = 0;
    int state_changed = 0;

    while ((!failed && next_idx < count) || active > 0) {
        while (!failed && active < limit && next_idx < count) {
            size_t s = 0;
            while (slots[s].in_use) {
                s++;
            }
            if (spawn_buffered_job(&slots[s], &jobs[next_idx], next_idx, verbose, &ui) != 0) {
                jobs[next_idx].exit_code = -1;
                failed = 1;
                state_changed = 1;
                break;
            }
            next_idx++;
            active++;
            state_changed = 1;
        }

        if (active == 0) {
            break;
        }

        if (ui.enabled &&
            (state_changed || !ui.drawn || monotonic_seconds() - ui.last_draw_s >= 0.05)) {
            tui_render(&ui, slots, jobs, done_count, failed || next_idx >= count, 0, failed);
            state_changed = 0;
        }

        size_t nfds = 0;
        int waiting_for_exit = 0;
        for (size_t s = 0; s < limit; s++) {
            if (!slots[s].in_use) {
                continue;
            }
            if (slots[s].stdout_fd < 0 && slots[s].stderr_fd < 0) {
                waiting_for_exit = 1;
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

        if (nfds > 0 || waiting_for_exit) {
            int prc = poll(pfds, (nfds_t)nfds, ui.enabled || waiting_for_exit ? 50 : -1);
            if (prc < 0) {
                if (errno == EINTR) {
                    continue;
                }
                tui_clear(&ui);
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
            pid_t pid = waitpid(slots[s].pid, &status, WNOHANG);
            if (pid == 0 || (pid < 0 && errno == EINTR)) {
                continue;
            }
            if (pid < 0) {
                tui_clear(&ui);
                fprintf(stderr, "eazybuild: waitpid failed: %s\n", strerror(errno));
            }
            int exit_code = pid > 0 && WIFEXITED(status) ? WEXITSTATUS(status) : 1;
            jobs[slots[s].job_idx].exit_code = exit_code;
            if (ui.enabled && (slots[s].out_len > 0 || slots[s].err_len > 0)) {
                tui_clear(&ui);
            }
            flush_active_output(&slots[s]);
            if (exit_code != 0) {
                failed = 1;
            } else {
                done_count++;
                if (ui.enabled) {
                    ui.done_by_slot[s]++;
                }
            }
            release_active_slot(&slots[s]);
            active--;
            state_changed = 1;
        }
    }

    if (ui.enabled && (ui.drawn || done_count > 0 || !failed)) {
        tui_render(&ui, slots, jobs, done_count, 1, 1, failed);
    }
    tui_finish(&ui);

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
