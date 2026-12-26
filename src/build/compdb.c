#define _POSIX_C_SOURCE 200809L

#include "build/compdb.h"
#include "core/util.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void write_json_string(FILE *fp, const char *s)
{
    fputc('"', fp);
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
        switch (*p) {
        case '"':
            fputs("\\\"", fp);
            break;
        case '\\':
            fputs("\\\\", fp);
            break;
        case '\b':
            fputs("\\b", fp);
            break;
        case '\f':
            fputs("\\f", fp);
            break;
        case '\n':
            fputs("\\n", fp);
            break;
        case '\r':
            fputs("\\r", fp);
            break;
        case '\t':
            fputs("\\t", fp);
            break;
        default:
            if (*p < 0x20) {
                fprintf(fp, "\\u%04x", *p);
            } else {
                fputc(*p, fp);
            }
            break;
        }
    }
    fputc('"', fp);
}

void ez_compdb_record(EzCompDb *db, const char *directory, const char *file, const char *output,
                      const EzStrVec *cmd)
{
    if (db->count == db->cap) {
        size_t next_cap = db->cap ? db->cap * 2 : 8;
        db->items = ez_xrealloc(db->items, next_cap * sizeof(*db->items));
        db->cap = next_cap;
    }

    EzCompDbEntry *e = &db->items[db->count++];
    e->directory = ez_strdup(directory);
    e->file = ez_strdup(file);
    e->output = ez_strdup(output);
    e->arg_count = cmd->count;
    e->arguments = ez_xmalloc(cmd->count * sizeof(*e->arguments));
    for (size_t i = 0; i < cmd->count; i++) {
        e->arguments[i] = ez_strdup(cmd->items[i]);
    }
}

int ez_compdb_write(const EzCompDb *db, const char *out_dir, int verbose, int dry_run)
{
    if (db->count == 0) {
        return 0;
    }

    char *path = ez_printf_alloc("%s/compile_commands.json", out_dir);
    if (dry_run) {
        fprintf(stdout, "[gen] %s (%zu entries)\n", path, db->count);
        free(path);
        return 0;
    }

    if (ez_mkdir_parent(path) != 0) {
        free(path);
        return -1;
    }

    char *temporary = ez_printf_alloc("%s.XXXXXX", path);
    int fd = mkstemp(temporary);
    if (fd < 0) {
        fprintf(stderr, "eazybuild: cannot create '%s': %s\n", temporary, strerror(errno));
        free(temporary);
        free(path);
        return -1;
    }
    FILE *fp = fdopen(fd, "w");
    if (!fp) {
        fprintf(stderr, "eazybuild: cannot open '%s': %s\n", temporary, strerror(errno));
        close(fd);
        unlink(temporary);
        free(temporary);
        free(path);
        return -1;
    }

    fputs("[\n", fp);
    for (size_t i = 0; i < db->count; i++) {
        const EzCompDbEntry *e = &db->items[i];
        fputs("  {\n    \"directory\": ", fp);
        write_json_string(fp, e->directory);
        fputs(",\n    \"file\": ", fp);
        write_json_string(fp, e->file);
        fputs(",\n    \"output\": ", fp);
        write_json_string(fp, e->output);
        fputs(",\n    \"arguments\": [", fp);
        for (size_t j = 0; j < e->arg_count; j++) {
            if (j > 0) {
                fputs(", ", fp);
            }
            write_json_string(fp, e->arguments[j]);
        }
        fputs("]\n  }", fp);
        if (i + 1 < db->count) {
            fputc(',', fp);
        }
        fputc('\n', fp);
    }
    fputs("]\n", fp);
    int write_failed = ferror(fp);
    if (fclose(fp) != 0 || write_failed) {
        fprintf(stderr, "eazybuild: cannot finish writing '%s'\n", path);
        write_failed = 1;
    } else if (rename(temporary, path) != 0) {
        fprintf(stderr, "eazybuild: cannot replace '%s': %s\n", path, strerror(errno));
        write_failed = 1;
    }
    if (write_failed) {
        unlink(temporary);
    } else if (verbose) {
        fprintf(stdout, "[gen] %s\n", path);
    }
    free(temporary);
    free(path);
    return write_failed ? -1 : 0;
}

void ez_compdb_free(EzCompDb *db)
{
    for (size_t i = 0; i < db->count; i++) {
        EzCompDbEntry *e = &db->items[i];
        free(e->directory);
        free(e->file);
        free(e->output);
        for (size_t j = 0; j < e->arg_count; j++) {
            free(e->arguments[j]);
        }
        free(e->arguments);
    }
    free(db->items);
    db->items = NULL;
    db->count = 0;
    db->cap = 0;
}
