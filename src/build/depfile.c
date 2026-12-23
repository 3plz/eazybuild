#include "build/depfile.h"

#include <stdlib.h>
#include <string.h>

static int is_dep_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r';
}

int ez_depfile_is_stale(const char *dep_path, EzTime obj_mtime)
{
    size_t size = 0;
    char *data = ez_read_file(dep_path, &size);
    if (!data) {
        return 1;
    }

    char *p = data;
    char *end = data + size;

    /* Skip target side up to the first unescaped ':'. */
    char *colon = NULL;
    while (p < end) {
        if (*p == '\\' && p + 1 < end) {
            p += 2;
            continue;
        }
        if (*p == ':') {
            colon = p + 1;
            break;
        }
        if (*p == '\n') {
            free(data);
            return 1;
        }
        p++;
    }

    if (!colon) {
        free(data);
        return 1;
    }

    char *tok = ez_xmalloc(size + 1);
    int stale = 0;
    p = colon;

    while (p < end) {
        while (p < end) {
            if (is_dep_space(*p)) {
                p++;
            } else if (*p == '\\' && p + 1 < end && p[1] == '\n') {
                p += 2;
            } else if (*p == '\\' && p + 2 < end && p[1] == '\r' && p[2] == '\n') {
                p += 3;
            } else {
                break;
            }
        }

        if (p >= end || *p == '\n') {
            break;
        }

        size_t len = 0;
        while (p < end && *p != '\n' && !is_dep_space(*p)) {
            if (*p == '\\' && p + 1 < end) {
                char next = p[1];
                if (next == '\n') {
                    break;
                }
                if (next == '\r' && p + 2 < end && p[2] == '\n') {
                    break;
                }
                tok[len++] = next;
                p += 2;
            } else if (*p == '$' && p + 1 < end && p[1] == '$') {
                tok[len++] = '$';
                p += 2;
            } else {
                tok[len++] = *p++;
            }
        }

        if (len > 0) {
            tok[len] = '\0';
            EzTime dep_mtime = {0};
            if (!ez_stat_mtime_ts(tok, &dep_mtime) || ez_time_gt(dep_mtime, obj_mtime)) {
                stale = 1;
                break;
            }
        }
    }

    free(tok);
    free(data);
    return stale;
}
