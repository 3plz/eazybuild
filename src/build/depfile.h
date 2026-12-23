#ifndef EAZYBUILD_DEPFILE_H
#define EAZYBUILD_DEPFILE_H

#include "core/util.h"

/* Returns 1 if depfile is missing, malformed, references a missing file, or any dependency is
 * newer than obj_mtime. Returns 0 when all recorded dependencies are up to date. */
int ez_depfile_is_stale(const char *dep_path, EzTime obj_mtime);

#endif
