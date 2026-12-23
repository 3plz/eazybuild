#define _XOPEN_SOURCE 700

#include "core/util.h"

#include <errno.h>
#include <ftw.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

void *ez_xmalloc(size_t size)
{
    void *ptr = malloc(size ? size : 1);
    if (!ptr) {
        fprintf(stderr, "eazybuild: out of memory\n");
        exit(1);
    }
    return ptr;
}

void *ez_xrealloc(void *ptr, size_t size)
{
    void *next = realloc(ptr, size ? size : 1);
    if (!next) {
        fprintf(stderr, "eazybuild: out of memory\n");
        exit(1);
    }
    return next;
}

char *ez_strdup(const char *s)
{
    size_t len = strlen(s);
    char *copy = ez_xmalloc(len + 1);
    memcpy(copy, s, len + 1);
    return copy;
}

char *ez_printf_alloc(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int needed = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (needed < 0) {
        fprintf(stderr, "eazybuild: formatting error\n");
        exit(1);
    }

    char *buf = ez_xmalloc((size_t)needed + 1);
    va_start(ap, fmt);
    vsnprintf(buf, (size_t)needed + 1, fmt, ap);
    va_end(ap);
    return buf;
}

void ez_strvec_push(EzStrVec *vec, const char *value)
{
    if (vec->count == vec->cap) {
        size_t next_cap = vec->cap ? vec->cap * 2 : 8;
        vec->items = ez_xrealloc(vec->items, next_cap * sizeof(*vec->items));
        vec->cap = next_cap;
    }
    vec->items[vec->count++] = value;
}

void ez_strvec_free(EzStrVec *vec)
{
    free(vec->items);
    vec->items = NULL;
    vec->count = 0;
    vec->cap = 0;
}

int ez_file_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

int ez_stat_mtime(const char *path, time_t *out_mtime)
{
    struct stat st;
    if (stat(path, &st) != 0) {
        return 0;
    }
    *out_mtime = st.st_mtime;
    return 1;
}

int ez_mkdir_p(const char *path)
{
    if (!path || path[0] == '\0') {
        return 0;
    }

    char *buf = ez_strdup(path);
    size_t len = strlen(buf);
    while (len > 1 && buf[len - 1] == '/') {
        buf[len - 1] = '\0';
        len--;
    }

    for (char *p = buf + 1; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(buf, 0755) != 0 && errno != EEXIST) {
                fprintf(stderr, "eazybuild: mkdir '%s': %s\n", buf, strerror(errno));
                free(buf);
                return -1;
            }
            *p = '/';
        }
    }

    if (mkdir(buf, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "eazybuild: mkdir '%s': %s\n", buf, strerror(errno));
        free(buf);
        return -1;
    }

    free(buf);
    return 0;
}

int ez_mkdir_parent(const char *file_path)
{
    const char *slash = strrchr(file_path, '/');
    if (!slash || slash == file_path) {
        return 0;
    }
    size_t dir_len = (size_t)(slash - file_path);
    char *dir = ez_xmalloc(dir_len + 1);
    memcpy(dir, file_path, dir_len);
    dir[dir_len] = '\0';
    int rc = ez_mkdir_p(dir);
    free(dir);
    return rc;
}

int ez_is_safe_clean_path(const char *path)
{
    if (!path || path[0] == '\0') {
        return 0;
    }
    if (strcmp(path, "/") == 0 || strcmp(path, ".") == 0 || strcmp(path, "..") == 0) {
        return 0;
    }
    return 1;
}

static int remove_entry_cb(const char *path, const struct stat *sb, int typeflag, struct FTW *ftw)
{
    (void)sb;
    (void)typeflag;
    (void)ftw;
    if (remove(path) != 0) {
        fprintf(stderr, "eazybuild: remove '%s': %s\n", path, strerror(errno));
        return -1;
    }
    return 0;
}

int ez_remove_tree(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0) {
        return 0;
    }
    return nftw(path, remove_entry_cb, 32, FTW_DEPTH | FTW_PHYS);
}
