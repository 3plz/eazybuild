#ifndef EAZYBUILD_UTIL_H
#define EAZYBUILD_UTIL_H

#include "eazybuild.h"

#include <dirent.h>
#include <stddef.h>
#include <sys/types.h>
#include <time.h>

typedef struct {
    time_t sec;
    long nsec;
} EzTime;

typedef struct EzDirAncestor {
    dev_t device;
    ino_t inode;
    const struct EzDirAncestor *parent;
} EzDirAncestor;

#if defined(__GNUC__) || defined(__clang__)
#define EZ_PRINTF_LIKE(fmt_idx, first_arg) __attribute__((format(printf, fmt_idx, first_arg)))
#else
#define EZ_PRINTF_LIKE(fmt_idx, first_arg)
#endif

void *ez_xmalloc(size_t size);
void *ez_xrealloc(void *ptr, size_t size);
char *ez_strdup(const char *s);
char *ez_printf_alloc(const char *fmt, ...) EZ_PRINTF_LIKE(1, 2);

void ez_strvec_push(EzStrVec *vec, const char *value);
void ez_strvec_free(EzStrVec *vec);

int ez_file_exists(const char *path);
int ez_stat_mtime(const char *path, time_t *out_mtime);
int ez_stat_mtime_ts(const char *path, EzTime *out_mtime);
int ez_time_gt(EzTime a, EzTime b);
char *ez_read_file(const char *path, size_t *out_size);
int ez_depfile_needs_rebuild(const char *dep_path, EzTime output_mtime);
int ez_write_file(const char *path, const void *data, size_t size);
int ez_cmd_stamp_matches(const char *stamp_path, const EzStrVec *cmd);
int ez_cmd_stamp_write(const char *stamp_path, const EzStrVec *cmd);
int ez_mkdir_p(const char *path);
int ez_mkdir_parent(const char *file_path);
DIR *ez_open_dir(const char *path, const EzDirAncestor *parent, EzDirAncestor *current);
int ez_is_safe_clean_path(const char *path);
int ez_remove_tree(const char *path);

#endif
