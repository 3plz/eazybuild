#ifndef EAZYBUILD_UTIL_H
#define EAZYBUILD_UTIL_H

#include "eazybuild.h"

#include <stddef.h>
#include <time.h>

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
int ez_mkdir_p(const char *path);
int ez_mkdir_parent(const char *file_path);
int ez_is_safe_clean_path(const char *path);
int ez_remove_tree(const char *path);

#endif
