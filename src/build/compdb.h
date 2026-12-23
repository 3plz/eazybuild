#ifndef EAZYBUILD_COMPDB_H
#define EAZYBUILD_COMPDB_H

#include "eazybuild.h"

#include <stddef.h>

typedef struct {
    char *directory;
    char *file;
    char *output;
    char **arguments;
    size_t arg_count;
} EzCompDbEntry;

typedef struct {
    EzCompDbEntry *items;
    size_t count;
    size_t cap;
} EzCompDb;

void ez_compdb_record(EzCompDb *db, const char *directory, const char *file, const char *output,
                      const EzStrVec *cmd);
int ez_compdb_write(const EzCompDb *db, const char *out_dir, int verbose, int dry_run);
void ez_compdb_free(EzCompDb *db);

#endif
