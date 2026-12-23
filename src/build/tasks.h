#ifndef EAZYBUILD_TASKS_H
#define EAZYBUILD_TASKS_H

#include "eazybuild.h"

int ez_has_task(const char *name);
void ez_list_tasks(void);
void ez_tasks_free(void);

#endif
