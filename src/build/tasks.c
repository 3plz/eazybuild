#include "build/tasks.h"
#include "core/util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *name;
    EzTaskFn fn;
    const char *desc;
    int state;
} EzTaskEntry;

typedef struct {
    EzTaskEntry *items;
    size_t count;
    size_t cap;
} EzTaskRegistry;

static EzTaskRegistry g_tasks;

void ez_register_task(const char *name, EzTaskFn fn, const char *desc)
{
    if (!name || name[0] == '\0' || !fn) {
        fprintf(stderr, "eazybuild: invalid task registration\n");
        exit(1);
    }

    for (size_t i = 0; i < g_tasks.count; i++) {
        if (strcmp(g_tasks.items[i].name, name) == 0) {
            fprintf(stderr, "eazybuild: duplicate task '%s'\n", name);
            exit(1);
        }
    }

    if (g_tasks.count == g_tasks.cap) {
        size_t next_cap = g_tasks.cap ? g_tasks.cap * 2 : 8;
        g_tasks.items = ez_xrealloc(g_tasks.items, next_cap * sizeof(*g_tasks.items));
        g_tasks.cap = next_cap;
    }

    g_tasks.items[g_tasks.count].name = name;
    g_tasks.items[g_tasks.count].fn = fn;
    g_tasks.items[g_tasks.count].desc = desc;
    g_tasks.items[g_tasks.count].state = 0;
    g_tasks.count++;
}

static EzTaskEntry *find_task(const char *name)
{
    for (size_t i = 0; i < g_tasks.count; i++) {
        if (strcmp(g_tasks.items[i].name, name) == 0) {
            return &g_tasks.items[i];
        }
    }
    return NULL;
}

int ez_has_task(const char *name)
{
    return find_task(name) != NULL;
}

void ez_list_tasks(void)
{
    if (g_tasks.count == 0) {
        fprintf(stdout, "No tasks registered in build script.\n");
        return;
    }

    size_t max_len = 0;
    for (size_t i = 0; i < g_tasks.count; i++) {
        size_t len = strlen(g_tasks.items[i].name);
        if (len > max_len) {
            max_len = len;
        }
    }

    fprintf(stdout, "Available tasks:\n");
    for (size_t i = 0; i < g_tasks.count; i++) {
        const EzTaskEntry *task = &g_tasks.items[i];
        if (task->desc && task->desc[0] != '\0') {
            fprintf(stdout, "  %-*s  %s\n", (int)max_len, task->name, task->desc);
        } else {
            fprintf(stdout, "  %s\n", task->name);
        }
    }
}

int ez_run_task(const char *name)
{
    EzTaskEntry *task = find_task(name);
    if (!task) {
        fprintf(stderr, "eazybuild: unknown task '%s'\n", name);
        if (g_tasks.count > 0) {
            fprintf(stderr, "Available tasks:");
            for (size_t i = 0; i < g_tasks.count; i++) {
                fprintf(stderr, " %s", g_tasks.items[i].name);
            }
            fprintf(stderr, "\n");
        }
        return -1;
    }

    if (task->state == 2) {
        return 0;
    }
    if (task->state == 1) {
        fprintf(stderr, "eazybuild: task cycle detected at '%s'\n", name);
        return -1;
    }

    task->state = 1;
    fprintf(stdout, "[task] %s\n", task->name);
    int rc = task->fn();
    task->state = (rc == 0) ? 2 : 0;
    return rc == 0 ? 0 : -1;
}

void ez_tasks_free(void)
{
    free(g_tasks.items);
    g_tasks.items = NULL;
    g_tasks.count = 0;
    g_tasks.cap = 0;
}
