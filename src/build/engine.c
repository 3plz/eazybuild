#define _XOPEN_SOURCE 700

#include "build/compdb.h"
#include "build/sources.h"
#include "build/tasks.h"
#include "core/process.h"
#include "core/util.h"
#include "eazybuild.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    const char *src;
    const char *obj;
    char *dep_path;
    char *stamp_path;
    char *label;
    EzStrVec cmd;
} EzCompileJob;

typedef struct {
    EzCompileJob *items;
    size_t count;
    size_t cap;
} EzCompileJobVec;

typedef struct {
    EzConfig cfg;
    int jobs;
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

static char *mangle_path(const char *path)
{
    size_t len = strlen(path);
    char *mangled = ez_xmalloc(len * 2 + 1);
    size_t j = 0;
    for (size_t i = 0; i < len; i++) {
        char c = path[i];
        if (c == '_' || c == '/' || c == '\\') {
            mangled[j++] = '_';
            mangled[j++] = c == '/' ? 's' : c == '\\' ? 'b' : '_';
        } else {
            mangled[j++] = c;
        }
    }
    mangled[j] = '\0';
    return mangled;
}

static char *source_to_object_path(const Target *t, const char *src)
{
    char *mangled = mangle_path(src);
    char *obj = ez_printf_alloc("%s/obj/%s/%s/%s.o", g_state.cfg.out_dir,
                                profile_name(g_state.cfg.profile), t->name, mangled);
    free(mangled);
    return obj;
}

static char *output_to_link_stamp_path(const char *out_path)
{
    char *mangled = mangle_path(out_path);
    char *stamp = ez_printf_alloc("%s/obj/.links/%s.cmd", g_state.cfg.out_dir, mangled);
    free(mangled);
    return stamp;
}

static void target_ptr_push(Target ***items, size_t *count, size_t *cap, Target *target)
{
    if (*count == *cap) {
        size_t next_cap = *cap ? *cap * 2 : 8;
        *items = ez_xrealloc(*items, next_cap * sizeof(**items));
        *cap = next_cap;
    }
    (*items)[(*count)++] = target;
}

static void visit_dep_postorder(Target *t, Target ***visited, size_t *v_count, size_t *v_cap,
                                Target ***order, size_t *o_count, size_t *o_cap)
{
    for (size_t i = 0; i < *v_count; i++) {
        if ((*visited)[i] == t) {
            return;
        }
    }
    target_ptr_push(visited, v_count, v_cap, t);

    for (size_t i = 0; i < t->deps.count; i++) {
        visit_dep_postorder(t->deps.items[i], visited, v_count, v_cap, order, o_count, o_cap);
    }
    for (size_t i = 0; i < t->extra_dep_count; i++) {
        visit_dep_postorder(t->extra_deps[i], visited, v_count, v_cap, order, o_count, o_cap);
    }

    target_ptr_push(order, o_count, o_cap, t);
}

static void collect_transitive_deps(const Target *t, Target ***out_deps, size_t *out_count)
{
    Target **visited = NULL;
    size_t v_count = 0;
    size_t v_cap = 0;
    Target **order = NULL;
    size_t o_count = 0;
    size_t o_cap = 0;

    for (size_t i = 0; i < t->deps.count; i++) {
        visit_dep_postorder(t->deps.items[i], &visited, &v_count, &v_cap, &order, &o_count, &o_cap);
    }
    for (size_t i = 0; i < t->extra_dep_count; i++) {
        visit_dep_postorder(t->extra_deps[i], &visited, &v_count, &v_cap, &order, &o_count, &o_cap);
    }
    free(visited);

    /* Reverse post-order so dependents appear before the libraries they depend on. */
    for (size_t i = 0; i < o_count / 2; i++) {
        Target *tmp = order[i];
        order[i] = order[o_count - 1 - i];
        order[o_count - 1 - i] = tmp;
    }

    *out_deps = order;
    *out_count = o_count;
}

static void push_unique_lib(EzStrVec *libs, const char *lib)
{
    for (size_t i = 0; i < libs->count; i++) {
        if (strcmp(libs->items[i], lib) == 0) {
            return;
        }
    }
    ez_strvec_push(libs, lib);
}

static const char *skip_current_dir(const char *path)
{
    while (strncmp(path, "./", 2) == 0) {
        path += 2;
        while (*path == '/') {
            path++;
        }
    }
    return path;
}

static void discard_duplicate_sources(EzStrVec *sources)
{
    size_t unique = 0;
    for (size_t i = 0; i < sources->count; i++) {
        const char *path = skip_current_dir(sources->items[i]);
        size_t j = 0;
        while (j < unique && strcmp(path, skip_current_dir(sources->items[j])) != 0) {
            j++;
        }
        if (j == unique) {
            sources->items[unique++] = sources->items[i];
        }
    }
    sources->count = unique;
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
#if defined(__APPLE__)
        path = ez_printf_alloc("%s/lib%s.dylib", g_state.cfg.out_dir, t->name);
#else
        path = ez_printf_alloc("%s/lib%s.so", g_state.cfg.out_dir, t->name);
#endif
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

static int parse_jobs_count(const char *spec, int *out_jobs)
{
    if (!spec) {
        *out_jobs = 1;
        return 0;
    }

    const char *start = spec;
    while (*start == ' ' || *start == '\t') {
        start++;
    }
    size_t len = strlen(start);
    while (len > 0 && (start[len - 1] == ' ' || start[len - 1] == '\t')) {
        len--;
    }
    if (len == 0) {
        *out_jobs = 1;
        return 0;
    }
    if (len == 5 && memcmp(start, "nproc", 5) == 0) {
        *out_jobs = ez_cpu_count();
        return 0;
    }

    for (size_t i = 0; i < len; i++) {
        if (!isdigit((unsigned char)start[i])) {
            fprintf(stderr,
                    "eazybuild: invalid JOBSCOUNT '%s' (expected positive integer or nproc)\n",
                    spec);
            return -1;
        }
    }

    char *num = ez_xmalloc(len + 1);
    memcpy(num, start, len);
    num[len] = '\0';
    errno = 0;
    char *end = NULL;
    long val = strtol(num, &end, 10);
    int ok = errno == 0 && end == num + len && val >= 1 && val <= INT_MAX;
    free(num);
    if (!ok) {
        fprintf(stderr, "eazybuild: invalid JOBSCOUNT '%s' (expected positive integer or nproc)\n",
                spec);
        return -1;
    }

    *out_jobs = (int)val;
    return 0;
}

static void compile_jobvec_push(EzCompileJobVec *vec, EzCompileJob job)
{
    if (vec->count == vec->cap) {
        size_t next_cap = vec->cap ? vec->cap * 2 : 8;
        vec->items = ez_xrealloc(vec->items, next_cap * sizeof(*vec->items));
        vec->cap = next_cap;
    }
    vec->items[vec->count++] = job;
}

static void compile_jobvec_free(EzCompileJobVec *vec)
{
    for (size_t i = 0; i < vec->count; i++) {
        free(vec->items[i].dep_path);
        free(vec->items[i].stamp_path);
        free(vec->items[i].label);
        ez_strvec_free(&vec->items[i].cmd);
    }
    free(vec->items);
    vec->items = NULL;
    vec->count = 0;
    vec->cap = 0;
}

static void prepare_compile_job(const Target *t, const char *src, const char *obj,
                                const EzStrVec *all_flags, int has_out, EzTime out_mtime,
                                EzCompileJobVec *jobs, int *need_relink)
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

    char *dep_path = ez_printf_alloc("%s.d", obj);
    char *stamp_path = ez_printf_alloc("%s.cmd", obj);
    ez_strvec_push(&cmd, "-MMD");
    ez_strvec_push(&cmd, "-MP");
    ez_strvec_push(&cmd, "-MF");
    ez_strvec_push(&cmd, dep_path);
    ez_strvec_push(&cmd, "-MT");
    ez_strvec_push(&cmd, "eazybuild");

    EzTime src_mtime = {0};
    EzTime obj_mtime = {0};
    int has_src = ez_stat_mtime_ts(src, &src_mtime);
    int has_obj = ez_stat_mtime_ts(obj, &obj_mtime);
    int need_compile = g_state.cfg.rebuild || !has_obj ||
                       (has_src && ez_time_gt(src_mtime, obj_mtime)) ||
                       !ez_cmd_stamp_matches(stamp_path, &cmd) ||
                       ez_depfile_needs_rebuild(dep_path, obj_mtime);

    if (need_compile) {
        EzCompileJob job = {
            .src = src,
            .obj = obj,
            .dep_path = dep_path,
            .stamp_path = stamp_path,
            .label = ez_printf_alloc("[cc] %s -> %s", src, obj),
            .cmd = cmd,
        };
        compile_jobvec_push(jobs, job);
        return;
    }

    if (has_out && ez_time_gt(obj_mtime, out_mtime)) {
        *need_relink = 1;
    }
    free(stamp_path);
    free(dep_path);
    ez_strvec_free(&cmd);
}

static int run_compile_jobs(const EzCompileJobVec *jobs, int *need_relink)
{
    if (jobs->count == 0) {
        return 0;
    }

    if (!g_state.cfg.dry_run) {
        for (size_t i = 0; i < jobs->count; i++) {
            if (ez_mkdir_parent(jobs->items[i].obj) != 0) {
                return -1;
            }
        }
    }

    EzProcessJob *proc_jobs = ez_xmalloc(jobs->count * sizeof(*proc_jobs));
    for (size_t i = 0; i < jobs->count; i++) {
        proc_jobs[i].cmd = &jobs->items[i].cmd;
        proc_jobs[i].label = jobs->items[i].label;
        proc_jobs[i].name = jobs->items[i].src;
        proc_jobs[i].ran = 0;
        proc_jobs[i].exit_code = 0;
    }

    int rc = ez_run_processes(proc_jobs, jobs->count, g_state.jobs, g_state.cfg.verbose,
                              g_state.cfg.dry_run, g_state.cfg.plain);
    for (size_t i = 0; i < jobs->count; i++) {
        if (proc_jobs[i].ran && proc_jobs[i].exit_code == 0) {
            if (!g_state.cfg.dry_run &&
                ez_cmd_stamp_write(jobs->items[i].stamp_path, &jobs->items[i].cmd) != 0) {
                rc = -1;
            }
            *need_relink = 1;
        }
    }

    free(proc_jobs);
    return rc == 0 ? 0 : -1;
}

static int deps_newer_than(Target *const *deps, size_t dep_count, EzTime out_mtime)
{
    for (size_t i = 0; i < dep_count; i++) {
        EzTime dep_mtime = {0};
        if (ez_stat_mtime_ts(resolve_output_path(deps[i]), &dep_mtime) &&
            ez_time_gt(dep_mtime, out_mtime)) {
            return 1;
        }
    }
    return 0;
}

static void build_link_cmd(const Target *t, const char *out_path, const EzStrVec *objs,
                           const EzStrVec *all_flags, Target *const *trans_deps,
                           size_t trans_dep_count, EzStrVec *link_cmd)
{
    if (t->kind == TARGET_STATIC_LIB) {
        ez_strvec_push(link_cmd, "ar");
        ez_strvec_push(link_cmd, "rcs");
        ez_strvec_push(link_cmd, out_path);
        for (size_t i = 0; i < objs->count; i++) {
            ez_strvec_push(link_cmd, objs->items[i]);
        }
        return;
    }

    ez_strvec_push(link_cmd, g_state.cfg.compiler);
    if (t->kind == TARGET_SHARED_LIB) {
#if defined(__APPLE__)
        ez_strvec_push(link_cmd, "-dynamiclib");
#else
        ez_strvec_push(link_cmd, "-shared");
#endif
    }
    for (size_t i = 0; i < all_flags->count; i++) {
        if (is_link_flag(all_flags->items[i])) {
            ez_strvec_push(link_cmd, all_flags->items[i]);
        }
    }
    for (size_t i = 0; i < objs->count; i++) {
        ez_strvec_push(link_cmd, objs->items[i]);
    }
    for (size_t i = 0; i < trans_dep_count; i++) {
        ez_strvec_push(link_cmd, resolve_output_path(trans_deps[i]));
    }

    EzStrVec libs = {0};
    for (size_t i = 0; i < t->libs.count; i++) {
        push_unique_lib(&libs, t->libs.items[i]);
    }
    for (size_t i = 0; i < t->extra_libs.count; i++) {
        push_unique_lib(&libs, t->extra_libs.items[i]);
    }
    for (size_t i = 0; i < trans_dep_count; i++) {
        const Target *dep = trans_deps[i];
        if (dep->kind != TARGET_STATIC_LIB) {
            continue;
        }
        for (size_t j = 0; j < dep->libs.count; j++) {
            push_unique_lib(&libs, dep->libs.items[j]);
        }
        for (size_t j = 0; j < dep->extra_libs.count; j++) {
            push_unique_lib(&libs, dep->extra_libs.items[j]);
        }
    }
    for (size_t i = 0; i < libs.count; i++) {
        ez_strvec_push(link_cmd, own_string(ez_printf_alloc("-l%s", libs.items[i])));
    }
    ez_strvec_free(&libs);

    ez_strvec_push(link_cmd, "-o");
    ez_strvec_push(link_cmd, out_path);
}

static int link_target(const Target *t, const char *out_path, const char *link_stamp,
                       const EzStrVec *link_cmd)
{
    if (!g_state.cfg.dry_run && ez_mkdir_parent(out_path) != 0) {
        return -1;
    }

    if (t->kind == TARGET_STATIC_LIB) {
        if (!g_state.cfg.dry_run && remove(out_path) != 0 && errno != ENOENT) {
            fprintf(stderr, "eazybuild: remove '%s': %s\n", out_path, strerror(errno));
            return -1;
        }
        fprintf(stdout, "[ar] %s\n", out_path);
    } else {
        fprintf(stdout, "[ld] %s\n", out_path);
    }

    if (ez_run_process(link_cmd, g_state.cfg.verbose, g_state.cfg.dry_run) != 0) {
        return -1;
    }
    if (!g_state.cfg.dry_run && ez_cmd_stamp_write(link_stamp, link_cmd) != 0) {
        return -1;
    }
    return 0;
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

static int build_target_impl(Target *t)
{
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
    discard_duplicate_sources(&sources);

    EzStrVec all_flags = {0};
    EzStrVec objs = {0};
    collect_profile_flags(t, &all_flags);

    EzTime out_mtime = {0};
    int has_out = ez_stat_mtime_ts(out_path, &out_mtime);
    int need_relink = !has_out || g_state.cfg.rebuild;
    int rc = 0;

    EzCompileJobVec jobs = {0};

    for (size_t i = 0; i < sources.count; i++) {
        const char *src = sources.items[i];
        if (is_header_file(src)) {
            continue;
        }
        const char *obj = own_string(source_to_object_path(t, src));
        ez_strvec_push(&objs, obj);
        prepare_compile_job(t, src, obj, &all_flags, has_out, out_mtime, &jobs, &need_relink);
    }

    if (objs.count == 0) {
        fprintf(stderr, "eazybuild: target '%s' matched no compilable source files\n", t->name);
        rc = -1;
    } else if (run_compile_jobs(&jobs, &need_relink) != 0) {
        rc = -1;
    }
    compile_jobvec_free(&jobs);

    if (rc == 0) {
        Target **trans_deps = NULL;
        size_t trans_dep_count = 0;
        collect_transitive_deps(t, &trans_deps, &trans_dep_count);

        EzStrVec link_cmd = {0};
        build_link_cmd(t, out_path, &objs, &all_flags, trans_deps, trans_dep_count, &link_cmd);
        char *link_stamp = output_to_link_stamp_path(out_path);

        if (!need_relink &&
            (!ez_cmd_stamp_matches(link_stamp, &link_cmd) ||
             (has_out && deps_newer_than(trans_deps, trans_dep_count, out_mtime)))) {
            need_relink = 1;
        }

        if (need_relink) {
            rc = link_target(t, out_path, link_stamp, &link_cmd);
        } else {
            fprintf(stdout, "[ok] %s is up to date\n", out_path);
        }

        free(link_stamp);
        ez_strvec_free(&link_cmd);
        free(trans_deps);
    }

    ez_strvec_free(&objs);
    ez_strvec_free(&all_flags);
    ez_strvec_free(&sources);

    if (rc != 0 || run_target_steps(t, STEP_POST) != 0) {
        return -1;
    }

    return 0;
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
    int rc = build_target_impl(t);
    t->built = rc == 0 ? 2 : 0;
    return rc;
}

void ez_init(const EzConfig *cfg)
{
    memset(&g_state, 0, sizeof(g_state));
    g_state.cfg = *cfg;
    g_state.jobs = 1;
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
        } else if (strcmp(argv[i], "--plain") == 0) {
            g_state.cfg.plain = 1;
        } else if (strcmp(argv[i], "--clean") == 0) {
            g_state.cfg.clean = 1;
        } else if (strcmp(argv[i], "--rebuild") == 0) {
            g_state.cfg.rebuild = 1;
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

    return 0;
}

static int clean_out_dir(void)
{
    if (!ez_is_safe_clean_path(g_state.cfg.out_dir)) {
        fprintf(stderr, "eazybuild: refusing to clean unsafe path '%s'\n", g_state.cfg.out_dir);
        return -1;
    }

    struct stat st;
    if (lstat(g_state.cfg.out_dir, &st) != 0) {
        if (errno == ENOENT) {
            return 0;
        }
        fprintf(stderr, "eazybuild: cannot inspect '%s': %s\n", g_state.cfg.out_dir,
                strerror(errno));
        return -1;
    }
    if (!S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode)) {
        fprintf(stderr, "eazybuild: output path is not a directory: '%s'\n", g_state.cfg.out_dir);
        return -1;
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
    if (parse_jobs_count(g_state.cfg.jobs, &g_state.jobs) != 0) {
        return -1;
    }
    if (g_state.cfg.rebuild && clean_out_dir() != 0) {
        return -1;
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

int ez_finish(void)
{
    if (!g_state.initialized) {
        return 0;
    }

    int rc = 0;
    if (g_state.built_any && g_state.cfg.compile_commands && !g_state.cfg.clean &&
        !g_state.list_mode && !g_state.query_task) {
        rc = ez_compdb_write(&g_state.compdb, g_state.cfg.out_dir, g_state.cfg.verbose,
                            g_state.cfg.dry_run);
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
    return rc;
}
