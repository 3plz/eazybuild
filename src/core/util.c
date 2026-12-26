#define _XOPEN_SOURCE 700

#include "core/util.h"

#include <errno.h>
#include <ftw.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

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

int ez_stat_mtime_ts(const char *path, EzTime *out_mtime)
{
    struct stat st;
    if (stat(path, &st) != 0) {
        return 0;
    }
    out_mtime->sec = st.st_mtime;
#if defined(__APPLE__)
    out_mtime->nsec = st.st_mtimespec.tv_nsec;
#elif defined(_POSIX_C_SOURCE) && _POSIX_C_SOURCE >= 200809L
    out_mtime->nsec = st.st_mtim.tv_nsec;
#else
    out_mtime->nsec = 0;
#endif
    return 1;
}

int ez_time_gt(EzTime a, EzTime b)
{
    if (a.sec != b.sec) {
        return a.sec > b.sec;
    }
    return a.nsec > b.nsec;
}

char *ez_read_file(const char *path, size_t *out_size)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        return NULL;
    }

    size_t cap = 4096;
    size_t len = 0;
    char *buf = ez_xmalloc(cap);

    while (1) {
        if (len + 1 >= cap) {
            cap *= 2;
            buf = ez_xrealloc(buf, cap);
        }
        size_t n = fread(buf + len, 1, cap - len - 1, fp);
        len += n;
        if (n == 0) {
            if (ferror(fp)) {
                fclose(fp);
                free(buf);
                return NULL;
            }
            break;
        }
    }

    fclose(fp);
    buf[len] = '\0';
    if (out_size) {
        *out_size = len;
    }
    return buf;
}

static int is_rule_space(char ch)
{
    return ch == ' ' || ch == '\t' || ch == '\r';
}

static const char *skip_rule_space(const char *p, const char *end)
{
    while (p < end) {
        if (is_rule_space(*p)) {
            p++;
        } else if (*p == '\\' && end - p >= 2 && p[1] == '\n') {
            p += 2;
        } else if (*p == '\\' && end - p >= 3 && p[1] == '\r' && p[2] == '\n') {
            p += 3;
        } else {
            break;
        }
    }
    return p;
}

static const char *read_rule_path(const char *p, const char *end, char *path)
{
    while (p < end && *p != '\n' && !is_rule_space(*p)) {
        if (*p == '\\') {
            const char *start = p;
            do {
                p++;
            } while (p < end && *p == '\\');
            size_t count = (size_t)(p - start);
            if (p < end && (*p == ' ' || *p == '\t') && count % 2 != 0) {
                memset(path, '\\', count / 2);
                path += count / 2;
                *path++ = *p++;
            } else if (p < end && *p == '#') {
                memset(path, '\\', count - 1);
                path += count - 1;
                *path++ = *p++;
            } else {
                memset(path, '\\', count);
                path += count;
            }
        } else {
            if (*p == '$' && end - p >= 2 && p[1] == '$') {
                p++;
            }
            *path++ = *p++;
        }
    }
    *path = '\0';
    return p;
}

int ez_depfile_needs_rebuild(const char *dep_path, EzTime output_mtime)
{
    size_t size = 0;
    char *data = ez_read_file(dep_path, &size);
    if (!data) {
        return 1;
    }

    const char *end = data + size;
    const char *p = data;
    while (p < end && *p != '\n') {
        if (*p == ':' && (p + 1 == end || p[1] == '\n' || is_rule_space(p[1]))) {
            break;
        }
        p++;
    }
    if (p == end || *p != ':') {
        free(data);
        return 1;
    }

    char *path = ez_xmalloc(size + 1);
    int stale = 1;
    p = skip_rule_space(p + 1, end);
    while (p < end && *p != '\n') {
        p = read_rule_path(p, end, path);
        EzTime mtime = {0};
        stale = !ez_stat_mtime_ts(path, &mtime) || ez_time_gt(mtime, output_mtime);
        if (stale) {
            break;
        }
        p = skip_rule_space(p, end);
    }
    free(path);
    free(data);
    return stale;
}

int ez_write_file(const char *path, const void *data, size_t size)
{
    if (ez_mkdir_parent(path) != 0) {
        return -1;
    }

    FILE *fp = fopen(path, "wb");
    if (!fp) {
        fprintf(stderr, "eazybuild: cannot write '%s': %s\n", path, strerror(errno));
        return -1;
    }

    if (size > 0 && fwrite(data, 1, size, fp) != size) {
        fprintf(stderr, "eazybuild: write failed '%s': %s\n", path, strerror(errno));
        fclose(fp);
        return -1;
    }

    if (fclose(fp) != 0) {
        fprintf(stderr, "eazybuild: close failed '%s': %s\n", path, strerror(errno));
        return -1;
    }
    return 0;
}

static char *serialize_cmd(const EzStrVec *cmd, size_t *out_size)
{
    size_t total = 0;
    for (size_t i = 0; i < cmd->count; i++) {
        total += strlen(cmd->items[i]) + 1;
    }

    char *buf = ez_xmalloc(total ? total : 1);
    size_t pos = 0;
    for (size_t i = 0; i < cmd->count; i++) {
        size_t len = strlen(cmd->items[i]) + 1;
        memcpy(buf + pos, cmd->items[i], len);
        pos += len;
    }

    *out_size = total;
    return buf;
}

int ez_cmd_stamp_matches(const char *stamp_path, const EzStrVec *cmd)
{
    size_t old_size = 0;
    char *old_data = ez_read_file(stamp_path, &old_size);
    if (!old_data) {
        return 0;
    }

    size_t cur_size = 0;
    char *cur_data = serialize_cmd(cmd, &cur_size);
    int matches =
        old_size == cur_size && (cur_size == 0 || memcmp(old_data, cur_data, cur_size) == 0);

    free(cur_data);
    free(old_data);
    return matches;
}

int ez_cmd_stamp_write(const char *stamp_path, const EzStrVec *cmd)
{
    size_t size = 0;
    char *data = serialize_cmd(cmd, &size);
    int rc = ez_write_file(stamp_path, data, size);
    free(data);
    return rc;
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

DIR *ez_open_dir(const char *path, const EzDirAncestor *parent, EzDirAncestor *current)
{
    DIR *dir = opendir(path);
    if (!dir) {
        return NULL;
    }

    struct stat st;
    if (fstat(dirfd(dir), &st) != 0) {
        closedir(dir);
        return NULL;
    }
    for (const EzDirAncestor *ancestor = parent; ancestor; ancestor = ancestor->parent) {
        if (ancestor->device == st.st_dev && ancestor->inode == st.st_ino) {
            closedir(dir);
            return NULL;
        }
    }
    *current = (EzDirAncestor){.device = st.st_dev, .inode = st.st_ino, .parent = parent};
    return dir;
}

int ez_is_safe_clean_path(const char *path)
{
    if (!path || path[0] == '\0') {
        return 0;
    }
    char *resolved = realpath(path, NULL);
    if (!resolved) {
        return errno == ENOENT;
    }
    char *cwd = getcwd(NULL, 0);
    size_t len = strlen(resolved);
    int safe = cwd && strcmp(resolved, "/") != 0 &&
               !(strncmp(cwd, resolved, len) == 0 && (cwd[len] == '\0' || cwd[len] == '/'));
    free(cwd);
    free(resolved);
    return safe;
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
    if (lstat(path, &st) != 0) {
        if (errno == ENOENT) {
            return 0;
        }
        fprintf(stderr, "eazybuild: cannot inspect '%s': %s\n", path, strerror(errno));
        return -1;
    }
    return nftw(path, remove_entry_cb, 32, FTW_DEPTH | FTW_PHYS);
}
