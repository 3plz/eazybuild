#ifndef EAZYBUILD_PROCESS_H
#define EAZYBUILD_PROCESS_H

#include "eazybuild.h"

int ez_run_process(const EzStrVec *cmd, int verbose, int dry_run);
int ez_run_shell(const char *command, int verbose, int dry_run);

#endif
