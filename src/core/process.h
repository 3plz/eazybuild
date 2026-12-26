#ifndef EAZYBUILD_PROCESS_H
#define EAZYBUILD_PROCESS_H

#include "eazybuild.h"

#include <stddef.h>

typedef struct {
    const EzStrVec *cmd;
    const char *label;
    const char *name;
    int ran;
    int exit_code;
} EzProcessJob;

int ez_cpu_count(void);
int ez_run_process(const EzStrVec *cmd, int verbose, int dry_run);
int ez_replace_process(const EzStrVec *cmd, int verbose);
int ez_run_processes(EzProcessJob *jobs, size_t count, int max_jobs, int verbose, int dry_run,
                     int plain);
int ez_run_shell(const char *command, int verbose, int dry_run);

#endif
