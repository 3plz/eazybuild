#define _XOPEN_SOURCE 700

#include "build/sources.h"
#include "core/util.h"

#include <dirent.h>
#include <fnmatch.h>
#include <glob.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static const char *own_copy(EzStrVec *owned, char *s)
{
    ez_strvec_push(owned, s);
    return s;
}

static void glob_recursive_walk(const char *root, const char *rel_prefix, const char *file_pat,
                                EzStrVec *out, EzStrVec *owned, const EzDirAncestor *parent)
{
    char *dir_path = rel_prefix[0] ? ez_printf_alloc("%s/%s", root, rel_prefix) : NULL;
    const char *open_path = dir_path ? dir_path : root;

    EzDirAncestor current;
    DIR *dir = ez_open_dir(open_path, parent, &current);
    if (!dir) {
        free(dir_path);
        return;
    }

    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }

        char *next_rel = rel_prefix[0] ? ez_printf_alloc("%s/%s", rel_prefix, entry->d_name)
                                       : ez_strdup(entry->d_name);
        char *full_path =
            strcmp(root, ".") == 0 ? ez_strdup(next_rel) : ez_printf_alloc("%s/%s", root, next_rel);

        struct stat st;
        if (stat(full_path, &st) == 0) {
            if (S_ISDIR(st.st_mode)) {
                glob_recursive_walk(root, next_rel, file_pat, out, owned, &current);
            } else if (S_ISREG(st.st_mode)) {
                if (fnmatch(file_pat, entry->d_name, 0) == 0 ||
                    fnmatch(file_pat, next_rel, FNM_PATHNAME) == 0) {
                    ez_strvec_push(out, own_copy(owned, ez_strdup(full_path)));
                }
            }
        }

        free(full_path);
        free(next_rel);
    }

    closedir(dir);
    free(dir_path);
}

static int compare_cstr(const void *a, const void *b)
{
    const char *const *sa = a;
    const char *const *sb = b;
    return strcmp(*sa, *sb);
}

static int matches_any_extension(const char *name, EzList extensions)
{
    size_t name_len = strlen(name);
    for (size_t i = 0; i < extensions.count; i++) {
        const char *ext = extensions.items[i];
        if (!ext || ext[0] == '\0') {
            continue;
        }

        size_t ext_len = strlen(ext);
        if (ext[0] == '.') {
            if (name_len >= ext_len && strcmp(name + name_len - ext_len, ext) == 0) {
                return 1;
            }
        } else {
            if (name_len > ext_len && name[name_len - ext_len - 1] == '.' &&
                strcmp(name + name_len - ext_len, ext) == 0) {
                return 1;
            }
        }
    }
    return 0;
}

static void all_in_recursive_walk(const char *root, const char *rel_prefix, EzList extensions,
                                  EzStrVec *out, EzStrVec *owned, const EzDirAncestor *parent)
{
    char *dir_path = rel_prefix[0] ? ez_printf_alloc("%s/%s", root, rel_prefix) : NULL;
    const char *open_path = dir_path ? dir_path : root;

    EzDirAncestor current;
    DIR *dir = ez_open_dir(open_path, parent, &current);
    if (!dir) {
        free(dir_path);
        return;
    }

    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }

        char *next_rel = rel_prefix[0] ? ez_printf_alloc("%s/%s", rel_prefix, entry->d_name)
                                       : ez_strdup(entry->d_name);
        char *full_path = NULL;
        if (strcmp(root, ".") == 0) {
            full_path = ez_strdup(next_rel);
        } else if (strcmp(root, "/") == 0) {
            full_path = ez_printf_alloc("/%s", next_rel);
        } else {
            full_path = ez_printf_alloc("%s/%s", root, next_rel);
        }

        struct stat st;
        if (stat(full_path, &st) == 0) {
            if (S_ISDIR(st.st_mode)) {
                all_in_recursive_walk(root, next_rel, extensions, out, owned, &current);
            } else if (S_ISREG(st.st_mode) && matches_any_extension(entry->d_name, extensions)) {
                ez_strvec_push(out, own_copy(owned, ez_strdup(full_path)));
            }
        }

        free(full_path);
        free(next_rel);
    }

    closedir(dir);
    free(dir_path);
}

int ez_collect_all_in(const char *dir, EzList extensions, EzStrVec *out, EzStrVec *owned_strings)
{
    if (!dir || dir[0] == '\0' || extensions.count == 0) {
        return 0;
    }

    size_t len = strlen(dir);
    while (len > 1 && dir[len - 1] == '/') {
        len--;
    }

    char *root = ez_xmalloc(len + 1);
    memcpy(root, dir, len);
    root[len] = '\0';

    size_t before = out->count;
    all_in_recursive_walk(root, "", extensions, out, owned_strings, NULL);
    free(root);

    if (out->count > before) {
        qsort((void *)(out->items + before), out->count - before, sizeof(*out->items),
              compare_cstr);
    }
    return 0;
}

int ez_expand_source_pattern(const char *pattern, EzStrVec *out, EzStrVec *owned_strings)
{
    const char *starstar = strstr(pattern, "**/");
    if (starstar) {
        size_t base_len = (size_t)(starstar - pattern);
        while (base_len > 0 && pattern[base_len - 1] == '/') {
            base_len--;
        }

        char *root = NULL;
        if (base_len == 0) {
            root = ez_strdup(".");
        } else {
            root = ez_xmalloc(base_len + 1);
            memcpy(root, pattern, base_len);
            root[base_len] = '\0';
        }

        const char *file_pat = starstar + 3;
        size_t before = out->count;
        glob_recursive_walk(root, "", file_pat, out, owned_strings, NULL);
        free(root);

        if (out->count > before) {
            qsort((void *)(out->items + before), out->count - before, sizeof(*out->items),
                  compare_cstr);
        }
        return 0;
    }

    if (!strpbrk(pattern, "*?[")) {
        ez_strvec_push(out, own_copy(owned_strings, ez_strdup(pattern)));
        return 0;
    }

    glob_t g;
    memset(&g, 0, sizeof(g));
    int rc = glob(pattern, 0, NULL, &g);
    if (rc == 0) {
        for (size_t i = 0; i < g.gl_pathc; i++) {
            ez_strvec_push(out, own_copy(owned_strings, ez_strdup(g.gl_pathv[i])));
        }
    } else if (rc != GLOB_NOMATCH) {
        fprintf(stderr, "eazybuild: glob failed for '%s'\n", pattern);
        globfree(&g);
        return -1;
    }
    globfree(&g);
    return 0;
}
