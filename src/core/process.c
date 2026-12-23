#define _XOPEN_SOURCE 700

#include "core/process.h"
#include "core/util.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static void print_cmd(const EzStrVec *cmd)
{
    fprintf(stdout, "[cmd]");
    for (size_t i = 0; i < cmd->count; i++) {
        fprintf(stdout, " %s", cmd->items[i]);
    }
    fprintf(stdout, "\n");
}

int ez_run_process(const EzStrVec *cmd, int verbose, int dry_run)
{
    if (verbose || dry_run) {
        print_cmd(cmd);
    }
    if (dry_run) {
        return 0;
    }

    char **argv = ez_xmalloc((cmd->count + 1) * sizeof(*argv));
    for (size_t i = 0; i < cmd->count; i++) {
        argv[i] = (char *)cmd->items[i];
    }
    argv[cmd->count] = NULL;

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
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            fprintf(stderr, "eazybuild: waitpid failed: %s\n", strerror(errno));
            return -1;
        }
    }

    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    return 1;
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
