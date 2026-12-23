#define _XOPEN_SOURCE 700

#include "build/compdb.h"
#include "build/sources.h"
#include "build/tasks.h"
#include "core/process.h"
#include "core/util.h"
#include "eazybuild.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    EzConfig cfg;
    char *cwd;
    EzCompDb compdb;
    EzStrVec owned_strings;
    void **owned_arrays;
    size_t owned_array_count;
    size_t owned_array_cap;
    EzStrVec requested_tasks;
    EzStrVec task_args;
    const char *query_task;
    int list_mode;
    int built_any;
    int profile_changed;
    int initialized;
} EzState;

static EzState g_state;

static const char *own_string(char *s)
{
    ez_strvec_push(&g_state.owned_strings, s);
    return s;
}

static void own_array(void *ptr)
{
    if (!ptr) {
        return;
    }
    if (g_state.owned_array_count == g_state.owned_array_cap) {
        size_t next_cap = g_state.owned_array_cap ? g_state.owned_array_cap * 2 : 8;
        g_state.owned_arrays =
            ez_xrealloc(g_state.owned_arrays, next_cap * sizeof(*g_state.owned_arrays));
        g_state.owned_array_cap = next_cap;
    }
    g_state.owned_arrays[g_state.owned_array_count++] = ptr;
}

static int is_header_file(const char *path)
{
    size_t len = strlen(path);
    return len >= 2 && strcmp(path + len - 2, ".h") == 0;
}

static void stepvec_push(EzStepVec *vec, StepKind kind, const char *command)
{
    if (vec->count == vec->cap) {
        size_t next_cap = vec->cap ? vec->cap * 2 : 4;
        vec->items = ez_xrealloc(vec->items, next_cap * sizeof(*vec->items));
        vec->cap = next_cap;
    }
    vec->items[vec->count].kind = kind;
    vec->items[vec->count].command = command;
    vec->count++;
}

static void ensure_initialized(void)
{
    if (!g_state.initialized) {
        fprintf(stderr, "eazybuild: runtime is not initialized\n");
        exit(1);
    }
}

static int is_link_flag(const char *flag)
{
    return strncmp(flag, "-fsanitize", 10) == 0 || strncmp(flag, "-flto", 5) == 0 ||
           strncmp(flag, "-fprofile", 9) == 0 || strcmp(flag, "-coverage") == 0 ||
           strcmp(flag, "-pthread") == 0 || strncmp(flag, "-Wl,", 4) == 0 ||
           strncmp(flag, "-L", 2) == 0 || strcmp(flag, "-static") == 0 ||
           strcmp(flag, "-rdynamic") == 0 || strncmp(flag, "-m", 2) == 0;
}

static const char *profile_name(BuildProfile profile)
{
    return profile == PROFILE_RELEASE ? "release" : "debug";
}

static char *source_to_object_path(const Target *t, const char *src)
{
    const char *s = src;
    if (strncmp(s, "./", 2) == 0) {
        s += 2;
    }

    size_t len = strlen(s);
    char *mangled = ez_xmalloc(len * 2 + 4);
    size_t j = 0;
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (c == '/' || c == '\\') {
            mangled[j++] = '_';
            mangled[j++] = '_';
        } else {
            mangled[j++] = c;
        }
    }
    mangled[j] = '\0';

    char *dot = strrchr(mangled, '.');
    if (dot && dot > mangled) {
        *dot = '\0';
    }

    char *obj = ez_printf_alloc("%s/obj/%s/%s/%s.o", g_state.cfg.out_dir,
                                profile_name(g_state.cfg.profile), t->name, mangled);
    free(mangled);
    return obj;
}

static const char *resolve_output_path(Target *t)
{
    if (t->resolved_out) {
        return t->resolved_out;
    }
    if (t->out && t->out[0] != '\0') {
        t->resolved_out = t->out;
        return t->resolved_out;
    }

    char *path = NULL;
    switch (t->kind) {
    case TARGET_EXE:
        path = ez_printf_alloc("%s/%s", g_state.cfg.out_dir, t->name);
        break;
    case TARGET_STATIC_LIB:
        path = ez_printf_alloc("%s/lib%s.a", g_state.cfg.out_dir, t->name);
        break;
    case TARGET_SHARED_LIB:
        path = ez_printf_alloc("%s/lib%s.so", g_state.cfg.out_dir, t->name);
        break;
    }
    t->resolved_out = own_string(path);
    return t->resolved_out;
}

static void collect_profile_flags(const Target *t, EzStrVec *out)
{
    const EzList *profile_list =
        g_state.cfg.profile == PROFILE_RELEASE ? &t->release_flags : &t->debug_flags;

    for (size_t i = 0; i < t->flags.count; i++) {
        ez_strvec_push(out, t->flags.items[i]);
    }
    for (size_t i = 0; i < profile_list->count; i++) {
        ez_strvec_push(out, profile_list->items[i]);
    }
    for (size_t i = 0; i < t->extra_flags.count; i++) {
        ez_strvec_push(out, t->extra_flags.items[i]);
    }
}

static int run_target_steps(const Target *t, StepKind kind)
{
    for (size_t i = 0; i < t->steps.count; i++) {
        if (t->steps.items[i].kind == kind) {
            if (ez_run_shell(t->steps.items[i].command, g_state.cfg.verbose, g_state.cfg.dry_run) !=
                0) {
                return -1;
            }
        }
    }
    return 0;
}

static int compile_source(const Target *t, const char *src, const char *obj,
                          const EzStrVec *all_flags, int has_out, time_t out_mtime,
                          int *need_relink)
{
    EzStrVec cmd = {0};
    ez_strvec_push(&cmd, g_state.cfg.compiler);

    if (g_state.cfg.c_standard && g_state.cfg.c_standard[0] != '\0') {
        ez_strvec_push(&cmd, own_string(ez_printf_alloc("-std=%s", g_state.cfg.c_standard)));
    }
    if (t->kind == TARGET_SHARED_LIB) {
        ez_strvec_push(&cmd, "-fPIC");
    }

    for (size_t j = 0; j < all_flags->count; j++) {
        ez_strvec_push(&cmd, all_flags->items[j]);
    }
    for (size_t j = 0; j < t->includes.count; j++) {
        ez_strvec_push(&cmd, own_string(ez_printf_alloc("-I%s", t->includes.items[j])));
    }
    for (size_t j = 0; j < t->extra_includes.count; j++) {
        ez_strvec_push(&cmd, own_string(ez_printf_alloc("-I%s", t->extra_includes.items[j])));
    }
    for (size_t j = 0; j < t->defines.count; j++) {
        ez_strvec_push(&cmd, own_string(ez_printf_alloc("-D%s", t->defines.items[j])));
    }
    for (size_t j = 0; j < t->extra_defines.count; j++) {
        ez_strvec_push(&cmd, own_string(ez_printf_alloc("-D%s", t->extra_defines.items[j])));
    }

    ez_strvec_push(&cmd, "-c");
    ez_strvec_push(&cmd, src);
    ez_strvec_push(&cmd, "-o");
    ez_strvec_push(&cmd, obj);

    ez_compdb_record(&g_state.compdb, g_state.cwd, src, obj, &cmd);

    time_t src_mtime = 0;
    time_t obj_mtime = 0;
    int has_src = ez_stat_mtime(src, &src_mtime);
    int has_obj = ez_stat_mtime(obj, &obj_mtime);
    int rc = 0;

    if (!has_obj || (has_src && src_mtime > obj_mtime)) {
        if (!g_state.cfg.dry_run && ez_mkdir_parent(obj) != 0) {
            rc = -1;
        } else {
            fprintf(stdout, "[cc] %s -> %s\n", src, obj);
            if (ez_run_process(&cmd, g_state.cfg.verbose, g_state.cfg.dry_run) != 0) {
                rc = -1;
            } else {
                *need_relink = 1;
            }
        }
    } else if (has_out && obj_mtime > out_mtime) {
        *need_relink = 1;
    }

    ez_strvec_free(&cmd);
    return rc;
}

static int deps_newer_than(const Target *t, time_t out_mtime)
{
    for (size_t i = 0; i < t->deps.count; i++) {
        time_t dep_mtime = 0;
        if (ez_stat_mtime(resolve_output_path(t->deps.items[i]), &dep_mtime) &&
            dep_mtime > out_mtime) {
            return 1;
        }
    }
    for (size_t i = 0; i < t->extra_dep_count; i++) {
        time_t dep_mtime = 0;
        if (ez_stat_mtime(resolve_output_path(t->extra_deps[i]), &dep_mtime) &&
            dep_mtime > out_mtime) {
            return 1;
        }
    }
    return 0;
}

static int link_target(const Target *t, const char *out_path, const EzStrVec *objs,
                       const EzStrVec *all_flags)
{
    if (!g_state.cfg.dry_run && ez_mkdir_parent(out_path) != 0) {
        return -1;
    }

    EzStrVec link_cmd = {0};
    if (t->kind == TARGET_STATIC_LIB) {
        ez_strvec_push(&link_cmd, "ar");
        ez_strvec_push(&link_cmd, "rcs");
        ez_strvec_push(&link_cmd, out_path);
        for (size_t i = 0; i < objs->count; i++) {
            ez_strvec_push(&link_cmd, objs->items[i]);
        }
        fprintf(stdout, "[ar] %s\n", out_path);
    } else {
        ez_strvec_push(&link_cmd, g_state.cfg.compiler);
        if (t->kind == TARGET_SHARED_LIB) {
            ez_strvec_push(&link_cmd, "-shared");
        }
        for (size_t i = 0; i < all_flags->count; i++) {
            if (is_link_flag(all_flags->items[i])) {
                ez_strvec_push(&link_cmd, all_flags->items[i]);
            }
        }
        for (size_t i = 0; i < objs->count; i++) {
            ez_strvec_push(&link_cmd, objs->items[i]);
        }
        for (size_t i = 0; i < t->deps.count; i++) {
            ez_strvec_push(&link_cmd, resolve_output_path(t->deps.items[i]));
        }
        for (size_t i = 0; i < t->extra_dep_count; i++) {
            ez_strvec_push(&link_cmd, resolve_output_path(t->extra_deps[i]));
        }
        for (size_t i = 0; i < t->libs.count; i++) {
            ez_strvec_push(&link_cmd, own_string(ez_printf_alloc("-l%s", t->libs.items[i])));
        }
        for (size_t i = 0; i < t->extra_libs.count; i++) {
            ez_strvec_push(&link_cmd, own_string(ez_printf_alloc("-l%s", t->extra_libs.items[i])));
        }
        ez_strvec_push(&link_cmd, "-o");
        ez_strvec_push(&link_cmd, out_path);
        fprintf(stdout, "[ld] %s\n", out_path);
    }

    int rc = ez_run_process(&link_cmd, g_state.cfg.verbose, g_state.cfg.dry_run) == 0 ? 0 : -1;
    ez_strvec_free(&link_cmd);
    return rc;
}

void add_source(Target *t, const char *path_or_glob)
{
    ez_strvec_push(&t->extra_sources, path_or_glob);
}

void add_include(Target *t, const char *dir)
{
    ez_strvec_push(&t->extra_includes, dir);
}

void add_define(Target *t, const char *def)
{
    ez_strvec_push(&t->extra_defines, def);
}

void add_lib(Target *t, const char *lib)
{
    ez_strvec_push(&t->extra_libs, lib);
}

void add_flag(Target *t, const char *flag)
{
    ez_strvec_push(&t->extra_flags, flag);
}

void add_dep(Target *t, Target *dep)
{
    if (t->extra_dep_count == t->extra_dep_cap) {
        size_t next_cap = t->extra_dep_cap ? t->extra_dep_cap * 2 : 4;
        t->extra_deps = ez_xrealloc(t->extra_deps, next_cap * sizeof(*t->extra_deps));
        t->extra_dep_cap = next_cap;
    }
    t->extra_deps[t->extra_dep_count++] = dep;
}

void add_step(Target *t, StepKind kind, const char *command)
{
    stepvec_push(&t->steps, kind, command);
}

EzList ez_all_in(const char *dir, EzList extensions)
{
    ensure_initialized();
    EzStrVec found = {0};
    if (ez_collect_all_in(dir, extensions, &found, &g_state.owned_strings) != 0) {
        ez_strvec_free(&found);
        return (EzList){0};
    }
    own_array(found.items);
    return (EzList){
        .items = found.items,
        .count = found.count,
    };
}

EzList ez_args(void)
{
    ensure_initialized();
    return (EzList){
        .items = g_state.task_args.items,
        .count = g_state.task_args.count,
    };
}

int ez_exec(EzList cmd)
{
    ensure_initialized();
    if (cmd.count == 0) {
        fprintf(stderr, "eazybuild: ez_exec called with empty command\n");
        return -1;
    }

    EzStrVec vec = {0};
    for (size_t i = 0; i < cmd.count; i++) {
        ez_strvec_push(&vec, cmd.items[i]);
    }
    int rc = ez_run_process(&vec, g_state.cfg.verbose, g_state.cfg.dry_run);
    ez_strvec_free(&vec);
    return rc == 0 ? 0 : -1;
}

int ez_exec_with_args(const char *program)
{
    ensure_initialized();
    if (!program || program[0] == '\0') {
        fprintf(stderr, "eazybuild: ez_exec_with_args called with empty program\n");
        return -1;
    }

    EzStrVec vec = {0};
    ez_strvec_push(&vec, program);
    for (size_t i = 0; i < g_state.task_args.count; i++) {
        ez_strvec_push(&vec, g_state.task_args.items[i]);
    }
    int rc = ez_run_process(&vec, g_state.cfg.verbose, g_state.cfg.dry_run);
    ez_strvec_free(&vec);
    return rc == 0 ? 0 : -1;
}

int ez_shell(const char *command)
{
    ensure_initialized();
    if (!command || command[0] == '\0') {
        fprintf(stderr, "eazybuild: ez_shell called with empty command\n");
        return -1;
    }
    return ez_run_shell(command, g_state.cfg.verbose, g_state.cfg.dry_run);
}

int build_target(Target *t)
{
    ensure_initialized();

    if (!t || !t->name || t->name[0] == '\0') {
        fprintf(stderr, "eazybuild: target is missing a name\n");
        return -1;
    }
    if (t->built == 2) {
        return 0;
    }
    if (t->built == 1) {
        fprintf(stderr, "eazybuild: dependency cycle detected at target '%s'\n", t->name);
        return -1;
    }

    t->built = 1;
    g_state.built_any = 1;

    for (size_t i = 0; i < t->deps.count; i++) {
        if (build_target(t->deps.items[i]) != 0) {
            return -1;
        }
    }
    for (size_t i = 0; i < t->extra_dep_count; i++) {
        if (build_target(t->extra_deps[i]) != 0) {
            return -1;
        }
    }

    const char *out_path = resolve_output_path(t);
    if (run_target_steps(t, STEP_PRE) != 0) {
        return -1;
    }

    EzStrVec sources = {0};
    for (size_t i = 0; i < t->sources.count; i++) {
        if (ez_expand_source_pattern(t->sources.items[i], &sources, &g_state.owned_strings) != 0) {
            ez_strvec_free(&sources);
            return -1;
        }
    }
    for (size_t i = 0; i < t->extra_sources.count; i++) {
        if (ez_expand_source_pattern(t->extra_sources.items[i], &sources, &g_state.owned_strings) !=
            0) {
            ez_strvec_free(&sources);
            return -1;
        }
    }

    if (sources.count == 0) {
        fprintf(stderr, "eazybuild: target '%s' matched no source files\n", t->name);
        ez_strvec_free(&sources);
        return -1;
    }

    EzStrVec all_flags = {0};
    EzStrVec objs = {0};
    collect_profile_flags(t, &all_flags);

    time_t out_mtime = 0;
    int has_out = ez_stat_mtime(out_path, &out_mtime);
    int need_relink = g_state.profile_changed || !has_out;
    int rc = 0;

    for (size_t i = 0; i < sources.count; i++) {
        const char *src = sources.items[i];
        if (is_header_file(src)) {
            continue;
        }
        const char *obj = own_string(source_to_object_path(t, src));
        ez_strvec_push(&objs, obj);
        if (compile_source(t, src, obj, &all_flags, has_out, out_mtime, &need_relink) != 0) {
            rc = -1;
            break;
        }
    }

    if (rc == 0 && objs.count == 0) {
        fprintf(stderr, "eazybuild: target '%s' matched no compilable source files\n", t->name);
        rc = -1;
    }

    if (rc == 0 && has_out && !need_relink && deps_newer_than(t, out_mtime)) {
        need_relink = 1;
    }

    if (rc == 0) {
        if (need_relink) {
            rc = link_target(t, out_path, &objs, &all_flags);
        } else {
            fprintf(stdout, "[ok] %s is up to date\n", out_path);
        }
    }

    ez_strvec_free(&objs);
    ez_strvec_free(&all_flags);
    ez_strvec_free(&sources);

    if (rc != 0 || run_target_steps(t, STEP_POST) != 0) {
        return -1;
    }

    t->built = 2;
    return 0;
}

void ez_init(const EzConfig *cfg)
{
    memset(&g_state, 0, sizeof(g_state));
    g_state.cfg = *cfg;
    if (!g_state.cfg.compiler || g_state.cfg.compiler[0] == '\0') {
        g_state.cfg.compiler = "cc";
    }
    if (!g_state.cfg.out_dir || g_state.cfg.out_dir[0] == '\0') {
        g_state.cfg.out_dir = "build";
    }
    g_state.cwd = getcwd(NULL, 0);
    if (!g_state.cwd) {
        g_state.cwd = ez_strdup(".");
    }
    g_state.initialized = 1;
}

int ez_apply_cli(int argc, char **argv)
{
    ensure_initialized();
    int after_sep = 0;

    for (int i = 1; i < argc; i++) {
        if (after_sep) {
            ez_strvec_push(&g_state.task_args, argv[i]);
            continue;
        }
        if (strcmp(argv[i], "--") == 0) {
            after_sep = 1;
        } else if (strcmp(argv[i], "--profile=release") == 0) {
            g_state.cfg.profile = PROFILE_RELEASE;
        } else if (strcmp(argv[i], "--profile=debug") == 0) {
            g_state.cfg.profile = PROFILE_DEBUG;
        } else if (strcmp(argv[i], "--verbose") == 0) {
            g_state.cfg.verbose = 1;
        } else if (strcmp(argv[i], "--dry-run") == 0) {
            g_state.cfg.dry_run = 1;
        } else if (strcmp(argv[i], "--clean") == 0) {
            g_state.cfg.clean = 1;
        } else if (strcmp(argv[i], "--list") == 0) {
            g_state.list_mode = 1;
        } else if (strncmp(argv[i], "--task=", 7) == 0) {
            ez_strvec_push(&g_state.requested_tasks, argv[i] + 7);
        } else if (strncmp(argv[i], "--has-task=", 11) == 0) {
            g_state.query_task = argv[i] + 11;
        } else {
            fprintf(stderr, "eazybuild: unknown runner option '%s'\n", argv[i]);
            return -1;
        }
    }

    if (!g_state.cfg.clean && !g_state.list_mode && !g_state.query_task) {
        char *marker = ez_printf_alloc("%s/.last_profile", g_state.cfg.out_dir);
        const char *cur = profile_name(g_state.cfg.profile);
        char prev[32] = {0};
        FILE *fp = fopen(marker, "r");
        if (fp) {
            if (fgets(prev, (int)sizeof(prev), fp)) {
                size_t len = strlen(prev);
                while (len > 0 && (prev[len - 1] == '\n' || prev[len - 1] == '\r')) {
                    prev[--len] = '\0';
                }
            }
            fclose(fp);
        }
        if (strcmp(prev, cur) != 0) {
            g_state.profile_changed = 1;
        }
        free(marker);
    }

    return 0;
}

static int clean_out_dir(void)
{
    if (!ez_is_safe_clean_path(g_state.cfg.out_dir)) {
        fprintf(stderr, "eazybuild: refusing to clean unsafe path '%s'\n", g_state.cfg.out_dir);
        return -1;
    }

    struct stat st;
    if (stat(g_state.cfg.out_dir, &st) != 0) {
        return 0;
    }

    if (g_state.cfg.dry_run || g_state.cfg.verbose) {
        fprintf(stdout, "[clean] %s\n", g_state.cfg.out_dir);
    }
    if (g_state.cfg.dry_run) {
        return 0;
    }
    return ez_remove_tree(g_state.cfg.out_dir);
}

int ez_run_main(void)
{
    ensure_initialized();

    if (g_state.query_task) {
        return ez_has_task(g_state.query_task) ? 0 : 1;
    }
    if (g_state.list_mode) {
        ez_list_tasks();
        return 0;
    }
    if (g_state.cfg.clean) {
        return clean_out_dir();
    }

    if (g_state.requested_tasks.count == 0) {
        return ez_run_task("build");
    }

    for (size_t i = 0; i < g_state.requested_tasks.count; i++) {
        if (ez_run_task(g_state.requested_tasks.items[i]) != 0) {
            return -1;
        }
    }
    return 0;
}

void ez_finish(void)
{
    if (!g_state.initialized) {
        return;
    }

    if (g_state.built_any && !g_state.cfg.clean && !g_state.list_mode && !g_state.query_task) {
        if (!g_state.cfg.dry_run) {
            char *marker = ez_printf_alloc("%s/.last_profile", g_state.cfg.out_dir);
            if (ez_mkdir_parent(marker) == 0) {
                FILE *fp = fopen(marker, "w");
                if (fp) {
                    fprintf(fp, "%s\n", profile_name(g_state.cfg.profile));
                    fclose(fp);
                }
            }
            free(marker);
        }
        if (g_state.cfg.compile_commands) {
            ez_compdb_write(&g_state.compdb, g_state.cfg.out_dir, g_state.cfg.verbose,
                            g_state.cfg.dry_run);
        }
    }

    ez_compdb_free(&g_state.compdb);
    ez_tasks_free();
    ez_strvec_free(&g_state.requested_tasks);
    ez_strvec_free(&g_state.task_args);
    for (size_t i = 0; i < g_state.owned_strings.count; i++) {
        free((char *)g_state.owned_strings.items[i]);
    }
    ez_strvec_free(&g_state.owned_strings);
    for (size_t i = 0; i < g_state.owned_array_count; i++) {
        free(g_state.owned_arrays[i]);
    }
    free(g_state.owned_arrays);
    free(g_state.cwd);
    memset(&g_state, 0, sizeof(g_state));
}
