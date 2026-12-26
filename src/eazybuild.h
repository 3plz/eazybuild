#ifndef EAZYBUILD_H
#define EAZYBUILD_H

#include <stddef.h>

#define EZ_STR_IMPL(x) #x
#define EZ_STR(x) EZ_STR_IMPL(x)

typedef struct Target Target;

typedef struct {
    const char *const *items;
    size_t count;
} EzList;

typedef struct {
    Target *const *items;
    size_t count;
} EzTargetList;

#define EZ_LIST(...)                                                                               \
    ((EzList){                                                                                     \
        .items = (const char *const[]){__VA_ARGS__},                                               \
        .count = sizeof((const char *const[]){__VA_ARGS__}) / sizeof(const char *),                \
    })

#define EZ_ARRAY(arr) ((EzList){.items = (arr), .count = sizeof(arr) / sizeof((arr)[0])})

#define EZ_DEPS(...)                                                                               \
    ((EzTargetList){                                                                               \
        .items = (Target *const[]){__VA_ARGS__},                                                   \
        .count = sizeof((Target *const[]){__VA_ARGS__}) / sizeof(Target *),                        \
    })

typedef enum {
    TARGET_EXE = 0,
    TARGET_STATIC_LIB,
    TARGET_SHARED_LIB,
} TargetKind;

typedef enum {
    STEP_PRE = 0,
    STEP_POST,
} StepKind;

typedef enum {
    PROFILE_DEBUG = 0,
    PROFILE_RELEASE,
} BuildProfile;

typedef struct {
    const char **items;
    size_t count;
    size_t cap;
} EzStrVec;

typedef struct {
    StepKind kind;
    const char *command;
} EzStep;

typedef struct {
    EzStep *items;
    size_t count;
    size_t cap;
} EzStepVec;

struct Target {
    const char *name;
    TargetKind kind;
    EzList sources;
    EzList includes;
    EzList defines;
    EzList libs;
    EzList flags;
    EzList debug_flags;
    EzList release_flags;
    EzTargetList deps;
    const char *out;

    EzStrVec extra_sources;
    EzStrVec extra_includes;
    EzStrVec extra_defines;
    EzStrVec extra_libs;
    EzStrVec extra_flags;
    EzStepVec steps;
    Target **extra_deps;
    size_t extra_dep_count;
    size_t extra_dep_cap;

    int built;
    const char *resolved_out;
};

typedef struct {
    const char *project;
    const char *version;
    const char *c_standard;
    const char *compiler;
    const char *out_dir;
    int compile_commands;
    const char *jobs;
    BuildProfile profile;
    int verbose;
    int dry_run;
    int plain;
    int clean;
    int rebuild;
} EzConfig;

#if defined(__GNUC__) || defined(__clang__)
#define EZ_CONSTRUCTOR __attribute__((constructor))
#else
#error "EZ_TASK requires constructor attribute support"
#endif

typedef int (*EzTaskFn)(void);

#define EZ_TASK_DESC(name, description)                                                            \
    static int ez_task_fn_##name(void);                                                            \
    static void EZ_CONSTRUCTOR ez_task_reg_##name(void)                                            \
    {                                                                                              \
        ez_register_task(#name, ez_task_fn_##name, description);                                   \
    }                                                                                              \
    static int ez_task_fn_##name(void)

#define EZ_TASK(name) EZ_TASK_DESC(name, NULL)

#define EZ_ALLIN(dir, ...) ez_all_in((dir), EZ_LIST(__VA_ARGS__))

/* Public API available inside build.c */
void ez_register_task(const char *name, EzTaskFn fn, const char *desc);
EzList ez_all_in(const char *dir, EzList extensions);
void add_source(Target *t, const char *path_or_glob);
void add_include(Target *t, const char *dir);
void add_define(Target *t, const char *def);
void add_lib(Target *t, const char *lib);
void add_flag(Target *t, const char *flag);
void add_dep(Target *t, Target *dep);
void add_step(Target *t, StepKind kind, const char *command);
int build_target(Target *t);
int ez_run_task(const char *name);
EzList ez_args(void);
int ez_exec(EzList cmd);
int ez_exec_with_args(const char *program);
int ez_shell(const char *command);

/* Runtime hooks used by the generated runner */
void ez_init(const EzConfig *cfg);
int ez_apply_cli(int argc, char **argv);
int ez_run_main(void);
void ez_finish(void);

#endif
