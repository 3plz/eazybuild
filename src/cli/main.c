#define _XOPEN_SOURCE 700

#include "core/process.h"
#include "core/util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <stdint.h>
#endif

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define EZ_CACHE_DIR ".eazybuild"
#define EZ_CACHE_LOCK ".eazybuild.lock"
#define EZ_RUNNER_SRC EZ_CACHE_DIR "/runner.c"
#define EZ_RUNNER_OBJ EZ_CACHE_DIR "/runner.o"
#define EZ_RUNNER_DEP EZ_CACHE_DIR "/runner.d"
#define EZ_RUNNER_SCRIPT EZ_CACHE_DIR "/runner-input.c"
#define EZ_RUNNER_API EZ_CACHE_DIR "/runner-api.h"
#define EZ_RUNNER_BIN EZ_CACHE_DIR "/runner"
#define EZ_RUNNER_NEW EZ_CACHE_DIR "/runner.new"
#define EZ_RUNNER_STAMP EZ_CACHE_DIR "/runner.cmd"

typedef struct {
    const char *build_file;
    const char *profile;
    EzStrVec tasks;
    EzStrVec task_args;
    int verbose;
    int dry_run;
    int plain;
    int clean;
    int rebuild;
    int list;
    int show_help;
} CliOptions;

static void print_usage(const char *prog)
{
    fprintf(stdout,
            "Usage: %s [task...] [options] [-- args...]\n"
            "\n"
            "Options:\n"
            "  -f, --file <path>   Path to build script (default: build.c)\n"
            "  -d, --debug         Build with debug flags (default)\n"
            "  -r, --release       Build with release flags\n"
            "  -v, --verbose       Print executed commands\n"
            "  -n, --dry-run       Print actions without executing them\n"
            "      --plain         Use line-by-line compile output instead of progress bars\n"
            "  -l, --list          List tasks defined in build script\n"
            "      --clean         Remove build output and %s cache\n"
            "      --rebuild       Remove build output and %s cache, then rebuild\n"
            "  -h, --help          Show this help message\n"
            "\n"
            "Note:\n"
            "  $CC (or cc) compiles build.c itself; COMPILER in build.c applies to targets.\n",
            prog, EZ_CACHE_DIR, EZ_CACHE_DIR);
}

static int ends_with(const char *s, const char *suffix)
{
    size_t s_len = strlen(s);
    size_t suf_len = strlen(suffix);
    return s_len >= suf_len && strcmp(s + s_len - suf_len, suffix) == 0;
}

static int compare_cstr(const void *a, const void *b)
{
    const char *const *sa = a;
    const char *const *sb = b;
    return strcmp(*sa, *sb);
}

static void free_owned_strings(EzStrVec *owned)
{
    for (size_t i = 0; i < owned->count; i++) {
        free((char *)owned->items[i]);
    }
    ez_strvec_free(owned);
}

static int is_dir(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static void collect_runtime_dir_walk(const char *dir_path, EzStrVec *headers, EzStrVec *sources,
                                     EzStrVec *owned, const EzDirAncestor *parent)
{
    EzDirAncestor current;
    DIR *dir = ez_open_dir(dir_path, parent, &current);
    if (!dir) {
        return;
    }

    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }

        char *full_path = ez_printf_alloc("%s/%s", dir_path, entry->d_name);
        struct stat st;
        if (stat(full_path, &st) == 0) {
            if (S_ISDIR(st.st_mode)) {
                collect_runtime_dir_walk(full_path, headers, sources, owned, &current);
                free(full_path);
            } else if (S_ISREG(st.st_mode) && ends_with(entry->d_name, ".h")) {
                ez_strvec_push(owned, full_path);
                ez_strvec_push(headers, full_path);
            } else if (S_ISREG(st.st_mode) && ends_with(entry->d_name, ".c")) {
                ez_strvec_push(owned, full_path);
                ez_strvec_push(sources, full_path);
            } else {
                free(full_path);
            }
        } else {
            free(full_path);
        }
    }

    closedir(dir);
}

static int collect_runtime_files(const char *runtime_dir, EzStrVec *headers, EzStrVec *sources,
                                 EzStrVec *owned)
{
    char *public_hdr = ez_printf_alloc("%s/eazybuild.h", runtime_dir);
    ez_strvec_push(owned, public_hdr);
    ez_strvec_push(headers, public_hdr);

    char *core_dir = ez_printf_alloc("%s/core", runtime_dir);
    char *build_dir = ez_printf_alloc("%s/build", runtime_dir);
    collect_runtime_dir_walk(core_dir, headers, sources, owned, NULL);
    collect_runtime_dir_walk(build_dir, headers, sources, owned, NULL);
    free(build_dir);
    free(core_dir);

    if (headers->count > 0) {
        qsort((void *)headers->items, headers->count, sizeof(*headers->items), compare_cstr);
    }
    if (sources->count > 0) {
        qsort((void *)sources->items, sources->count, sizeof(*sources->items), compare_cstr);
    }
    return sources->count > 0 ? 0 : -1;
}

static int try_runtime_dir(const char *candidate, char *out_dir, size_t out_size)
{
    char *header = ez_printf_alloc("%s/eazybuild.h", candidate);
    char *core_dir = ez_printf_alloc("%s/core", candidate);
    char *build_dir = ez_printf_alloc("%s/build", candidate);
    char *engine = ez_printf_alloc("%s/build/engine.c", candidate);
    char *util = ez_printf_alloc("%s/core/util.c", candidate);

    int ok = ez_file_exists(header) && is_dir(core_dir) && is_dir(build_dir) &&
             ez_file_exists(engine) && ez_file_exists(util);

    free(util);
    free(engine);
    free(build_dir);
    free(core_dir);
    free(header);

    if (!ok) {
        return 0;
    }

    if (!realpath(candidate, out_dir)) {
        int n = snprintf(out_dir, out_size, "%s", candidate);
        return n >= 0 && (size_t)n < out_size;
    }
    return 1;
}

static int locate_runtime_dir(const char *argv0, char *out_dir, size_t out_size)
{
    char exe_path[PATH_MAX];
    int have_exe = 0;
#if defined(__APPLE__)
    char raw_path[PATH_MAX];
    uint32_t raw_size = sizeof(raw_path);
    if (_NSGetExecutablePath(raw_path, &raw_size) == 0 && realpath(raw_path, exe_path)) {
        have_exe = 1;
    }
#else
    ssize_t len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
    if (len > 0) {
        exe_path[len] = '\0';
        have_exe = 1;
    }
#endif
    if (!have_exe && realpath(argv0, exe_path)) {
        have_exe = 1;
    }

    if (have_exe) {
        char *slash = strrchr(exe_path, '/');
        if (slash) {
            *slash = '\0';

            char *share_dir = ez_printf_alloc("%s/../share/eazybuild", exe_path);
            int found = try_runtime_dir(share_dir, out_dir, out_size);
            free(share_dir);
            if (found) {
                return 0;
            }

            char *child_src = ez_printf_alloc("%s/src", exe_path);
            found = try_runtime_dir(child_src, out_dir, out_size);
            free(child_src);
            if (found) {
                return 0;
            }

            char *parent_src = ez_printf_alloc("%s/../src", exe_path);
            found = try_runtime_dir(parent_src, out_dir, out_size);
            free(parent_src);
            if (found) {
                return 0;
            }

            if (try_runtime_dir(exe_path, out_dir, out_size)) {
                return 0;
            }
        }
    }

    if (try_runtime_dir("src", out_dir, out_size)) {
        return 0;
    }
    return -1;
}

static const char runner_source[] =
    "int main(int argc, char **argv)\n"
    "{\n"
    "    EzConfig cfg = {\n"
    "#ifdef PROJECT\n"
    "        .project = PROJECT,\n"
    "#else\n"
    "        .project = \"app\",\n"
    "#endif\n"
    "#ifdef VERSION\n"
    "        .version = VERSION,\n"
    "#else\n"
    "        .version = \"0.1.0\",\n"
    "#endif\n"
    "#ifdef CSTAND\n"
    "        .c_standard = EZ_STR(CSTAND),\n"
    "#else\n"
    "        .c_standard = \"c11\",\n"
    "#endif\n"
    "#ifdef COMPILER\n"
    "        .compiler = EZ_STR(COMPILER),\n"
    "#else\n"
    "        .compiler = \"cc\",\n"
    "#endif\n"
    "#ifdef OUT_DIR\n"
    "        .out_dir = OUT_DIR,\n"
    "#else\n"
    "        .out_dir = \"build\",\n"
    "#endif\n"
    "#ifdef COMPILE_COMMANDS\n"
    "        .compile_commands = (COMPILE_COMMANDS) != 0,\n"
    "#else\n"
    "        .compile_commands = 0,\n"
    "#endif\n"
    "#ifdef JOBSCOUNT\n"
    "        .jobs = EZ_STR(JOBSCOUNT),\n"
    "#else\n"
    "        .jobs = \"1\",\n"
    "#endif\n"
    "        .profile = PROFILE_DEBUG,\n"
    "    };\n"
    "    ez_init(&cfg);\n"
    "    if (ez_apply_cli(argc, argv) != 0) {\n"
    "        ez_finish();\n"
    "        return 1;\n"
    "    }\n"
    "    int rc = ez_run_main();\n"
    "    int finish_rc = ez_finish();\n"
    "    return rc == 0 && finish_rc == 0 ? 0 : 1;\n"
    "}\n";

static int runtime_is_fresh(const EzStrVec *headers, const EzStrVec *sources, const EzStrVec *stamp)
{
    size_t size = 0;
    char *source = ez_read_file(EZ_RUNNER_SRC, &size);
    int matches = source && size == sizeof(runner_source) - 1 &&
                  memcmp(source, runner_source, size) == 0;
    free(source);
    if (!matches || !ez_cmd_stamp_matches(EZ_RUNNER_STAMP, stamp)) {
        return 0;
    }

    EzTime bin_mtime = {0};
    EzTime obj_mtime = {0};
    if (!ez_stat_mtime_ts(EZ_RUNNER_BIN, &bin_mtime) ||
        !ez_stat_mtime_ts(EZ_RUNNER_OBJ, &obj_mtime) ||
        ez_time_gt(obj_mtime, bin_mtime) ||
        ez_depfile_needs_rebuild(EZ_RUNNER_DEP, obj_mtime)) {
        return 0;
    }

    for (size_t i = 0; i < headers->count; i++) {
        EzTime mtime = {0};
        if (!ez_stat_mtime_ts(headers->items[i], &mtime) || ez_time_gt(mtime, bin_mtime)) {
            return 0;
        }
    }

    for (size_t i = 0; i < sources->count; i++) {
        EzTime mtime = {0};
        if (!ez_stat_mtime_ts(sources->items[i], &mtime) || ez_time_gt(mtime, bin_mtime)) {
            return 0;
        }
    }
    return 1;
}

static int write_runner_alias(const char *alias, const char *path)
{
    if ((unlink(alias) == 0 || errno == ENOENT) && symlink(path, alias) == 0) {
        return 0;
    }
    fprintf(stderr, "eazybuild: cannot link '%s' to '%s': %s\n", alias, path, strerror(errno));
    return -1;
}

static int lock_runner_cache(int dry_run, int *lock_fd)
{
    int mode = dry_run ? O_RDONLY : O_RDWR | O_CREAT;
    int fd = open(EZ_CACHE_LOCK, mode | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0666);
    if (fd < 0) {
        if (dry_run && errno == ENOENT) {
            *lock_fd = -1;
            return 0;
        }
        fprintf(stderr, "eazybuild: cannot open '%s': %s\n", EZ_CACHE_LOCK, strerror(errno));
        return -1;
    }

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        fprintf(stderr, "eazybuild: '%s' must be a regular file\n", EZ_CACHE_LOCK);
        close(fd);
        return -1;
    }
    struct flock lock = {.l_type = dry_run ? F_RDLCK : F_WRLCK, .l_whence = SEEK_SET};
    while (fcntl(fd, F_SETLKW, &lock) != 0) {
        if (errno != EINTR) {
            fprintf(stderr, "eazybuild: cannot lock '%s': %s\n", EZ_CACHE_LOCK, strerror(errno));
            close(fd);
            return -1;
        }
    }
    *lock_fd = fd;
    return 0;
}

typedef enum {
    RUNNER_ERROR = -1,
    RUNNER_READY = 0,
    RUNNER_PLAN_ONLY,
} RunnerStatus;

static RunnerStatus refresh_runner(const CliOptions *opts, const char *runtime_dir,
                                   const char *build_abs, const EzStrVec *headers,
                                   const EzStrVec *sources, int lock_fd)
{
    const char *cc = getenv("CC");
    if (!cc || cc[0] == '\0') {
        cc = "cc";
    }

    char *include_flag = ez_printf_alloc("-I%s", runtime_dir);
    char *public_header = ez_printf_alloc("%s/eazybuild.h", runtime_dir);
    /* Some compilers expand -include into a quoted preprocessor directive. */
    int alias_header = strpbrk(public_header, "\"\\\r\n") != NULL;
    int alias_script = strpbrk(build_abs, "\"\\\r\n") != NULL;
    const char *common[] = {cc, "-std=c11", "-Wall", "-Wextra", include_flag};
    const char *compile_args[] = {
        "-include", alias_header ? EZ_RUNNER_API : public_header,
        "-include", alias_script ? EZ_RUNNER_SCRIPT : build_abs, "-MMD", "-MF", EZ_RUNNER_DEP,
        "-MT", "eazybuild", "-c", EZ_RUNNER_SRC, "-o", EZ_RUNNER_OBJ,
    };
    EzStrVec compile = {0};
    EzStrVec link = {0};
    EzStrVec stamp = {0};
    char *script_quote_dir = NULL;
    char *script_file_map = NULL;
    char *script_relative_file_map = NULL;
    for (size_t i = 0; i < sizeof(common) / sizeof(*common); i++) {
        ez_strvec_push(&compile, common[i]);
        ez_strvec_push(&link, common[i]);
    }
    for (size_t i = 0; i < sizeof(compile_args) / sizeof(*compile_args); i++) {
        ez_strvec_push(&compile, compile_args[i]);
    }
    if (alias_script) {
        const char *slash = strrchr(build_abs, '/');
        int dir_len = slash == build_abs ? 1 : (int)(slash - build_abs);
        script_quote_dir = ez_printf_alloc("-iquote%.*s", dir_len, build_abs);
        script_file_map = ez_printf_alloc("-fmacro-prefix-map=" EZ_RUNNER_SCRIPT "=%s", build_abs);
        script_relative_file_map =
            ez_printf_alloc("-fmacro-prefix-map=./" EZ_RUNNER_SCRIPT "=%s", build_abs);
        ez_strvec_push(&compile, script_quote_dir);
        ez_strvec_push(&compile, script_file_map);
        ez_strvec_push(&compile, script_relative_file_map);
    }
    ez_strvec_push(&link, EZ_RUNNER_OBJ);
    for (size_t i = 0; i < sources->count; i++) {
        ez_strvec_push(&link, sources->items[i]);
    }
    ez_strvec_push(&link, "-o");
    ez_strvec_push(&link, EZ_RUNNER_NEW);

    for (size_t i = 0; i < compile.count; i++) {
        ez_strvec_push(&stamp, compile.items[i]);
    }
    for (size_t i = 0; i < link.count; i++) {
        ez_strvec_push(&stamp, link.items[i]);
    }

    int fresh = lock_fd >= 0 && runtime_is_fresh(headers, sources, &stamp);
    int rebuild = opts->rebuild && !opts->clean && !opts->list;
    RunnerStatus result = RUNNER_READY;
    if (opts->dry_run && (!fresh || rebuild)) {
        fprintf(stdout, "[self] would compile %s\n", opts->build_file);
        ez_run_process(&compile, 0, 1);
        ez_run_process(&link, 0, 1);
        if (!fresh) {
            fprintf(stdout, "[self] task actions require an up-to-date cached runner\n");
            result = RUNNER_PLAN_ONLY;
        }
    } else if (!fresh) {
        if (opts->verbose) {
            fprintf(stdout, "[self] compiling %s\n", opts->build_file);
        }
        if (unlink(EZ_RUNNER_STAMP) != 0 && errno != ENOENT) {
            fprintf(stderr, "eazybuild: cannot invalidate '%s': %s\n", EZ_RUNNER_STAMP,
                    strerror(errno));
            result = RUNNER_ERROR;
        } else if (ez_mkdir_p(EZ_CACHE_DIR) != 0 ||
                   (alias_header && write_runner_alias(EZ_RUNNER_API, public_header) != 0) ||
                   (alias_script && write_runner_alias(EZ_RUNNER_SCRIPT, build_abs) != 0) ||
                   ez_write_file(EZ_RUNNER_SRC, runner_source, sizeof(runner_source) - 1) != 0 ||
                   ez_run_process(&compile, opts->verbose, 0) != 0 ||
                   ez_run_process(&link, opts->verbose, 0) != 0) {
            result = RUNNER_ERROR;
        } else if (rename(EZ_RUNNER_NEW, EZ_RUNNER_BIN) != 0) {
            fprintf(stderr, "eazybuild: cannot replace '%s': %s\n", EZ_RUNNER_BIN, strerror(errno));
            result = RUNNER_ERROR;
        } else if (ez_cmd_stamp_write(EZ_RUNNER_STAMP, &stamp) != 0) {
            result = RUNNER_ERROR;
        }
    }
    ez_strvec_free(&stamp);
    ez_strvec_free(&link);
    ez_strvec_free(&compile);
    free(script_relative_file_map);
    free(script_file_map);
    free(script_quote_dir);
    free(public_header);
    free(include_flag);
    return result;
}

static int runner_has_task(const char *runner_bin, const char *name)
{
    char *query = ez_printf_alloc("--has-task=%s", name);
    EzStrVec cmd = {0};
    ez_strvec_push(&cmd, runner_bin);
    ez_strvec_push(&cmd, query);
    int rc = ez_run_process(&cmd, 0, 0);
    ez_strvec_free(&cmd);
    free(query);
    return rc == 0;
}

static int parse_cli(int argc, char **argv, CliOptions *opts)
{
    memset(opts, 0, sizeof(*opts));
    opts->build_file = "build.c";
    opts->profile = "debug";

    int after_sep = 0;
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (after_sep) {
            ez_strvec_push(&opts->task_args, arg);
            continue;
        }
        if (strcmp(arg, "--") == 0) {
            after_sep = 1;
        } else if (strcmp(arg, "--clean") == 0) {
            opts->clean = 1;
        } else if (strcmp(arg, "--rebuild") == 0) {
            opts->rebuild = 1;
        } else if (strcmp(arg, "-d") == 0 || strcmp(arg, "--debug") == 0) {
            opts->profile = "debug";
        } else if (strcmp(arg, "-r") == 0 || strcmp(arg, "--release") == 0) {
            opts->profile = "release";
        } else if (strcmp(arg, "-v") == 0 || strcmp(arg, "--verbose") == 0) {
            opts->verbose = 1;
        } else if (strcmp(arg, "-n") == 0 || strcmp(arg, "--dry-run") == 0) {
            opts->dry_run = 1;
        } else if (strcmp(arg, "--plain") == 0) {
            opts->plain = 1;
        } else if (strcmp(arg, "-l") == 0 || strcmp(arg, "--list") == 0) {
            opts->list = 1;
        } else if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            opts->show_help = 1;
        } else if (strcmp(arg, "-f") == 0 || strcmp(arg, "--file") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "eazybuild: missing argument for '%s'\n", arg);
                return -1;
            }
            opts->build_file = argv[++i];
        } else if (arg[0] == '-') {
            fprintf(stderr, "eazybuild: unknown option '%s'\n", arg);
            return -1;
        } else {
            ez_strvec_push(&opts->tasks, arg);
        }
    }
    return 0;
}

static void free_cli_options(CliOptions *opts)
{
    ez_strvec_free(&opts->tasks);
    ez_strvec_free(&opts->task_args);
}

int main(int argc, char **argv)
{
    CliOptions opts;
    if (parse_cli(argc, argv, &opts) != 0) {
        print_usage(argv[0]);
        free_cli_options(&opts);
        return 1;
    }
    if (opts.show_help) {
        print_usage(argv[0]);
        free_cli_options(&opts);
        return 0;
    }

    char build_abs[PATH_MAX];
    if (!realpath(opts.build_file, build_abs)) {
        fprintf(stderr, "eazybuild: cannot find build script '%s': %s\n", opts.build_file,
                strerror(errno));
        free_cli_options(&opts);
        return 1;
    }

    char runtime_dir[PATH_MAX];
    if (locate_runtime_dir(argv[0], runtime_dir, sizeof(runtime_dir)) != 0) {
        fprintf(stderr, "eazybuild: cannot locate runtime modules (checked src/ and "
                        "../share/eazybuild/)\n");
        free_cli_options(&opts);
        return 1;
    }

    int lock_fd;
    if (lock_runner_cache(opts.dry_run, &lock_fd) != 0) {
        free_cli_options(&opts);
        return 1;
    }

    if (opts.rebuild && !opts.clean && !opts.list) {
        struct stat st;
        if (stat(EZ_CACHE_DIR, &st) == 0) {
            if (opts.dry_run || opts.verbose) {
                fprintf(stdout, "[clean] %s\n", EZ_CACHE_DIR);
            }
            if (!opts.dry_run && ez_remove_tree(EZ_CACHE_DIR) != 0) {
                free_cli_options(&opts);
                return 1;
            }
        }
    }

    EzStrVec rt_headers = {0};
    EzStrVec rt_sources = {0};
    EzStrVec rt_owned = {0};
    RunnerStatus runner = RUNNER_ERROR;
    if (collect_runtime_files(runtime_dir, &rt_headers, &rt_sources, &rt_owned) != 0) {
        fprintf(stderr, "eazybuild: no runtime source files found in '%s'\n", runtime_dir);
    } else {
        runner = refresh_runner(&opts, runtime_dir, build_abs, &rt_headers, &rt_sources, lock_fd);
    }
    ez_strvec_free(&rt_headers);
    ez_strvec_free(&rt_sources);
    free_owned_strings(&rt_owned);
    if (runner != RUNNER_READY) {
        free_cli_options(&opts);
        return runner == RUNNER_PLAN_ONLY ? 0 : 1;
    }

    if (!opts.clean && !opts.list && !opts.rebuild && opts.tasks.count == 1 &&
        strcmp(opts.tasks.items[0], "clean") == 0 && !runner_has_task(EZ_RUNNER_BIN, "clean")) {
        opts.clean = 1;
        opts.tasks.count = 0;
    }

    EzStrVec runner_cmd = {0};
    EzStrVec owned = {0};
    char *profile_arg = ez_printf_alloc("--profile=%s", opts.profile);
    ez_strvec_push(&owned, profile_arg);

    ez_strvec_push(&runner_cmd, EZ_RUNNER_BIN);
    ez_strvec_push(&runner_cmd, profile_arg);
    if (opts.verbose) {
        ez_strvec_push(&runner_cmd, "--verbose");
    }
    if (opts.dry_run) {
        ez_strvec_push(&runner_cmd, "--dry-run");
    }
    if (opts.plain) {
        ez_strvec_push(&runner_cmd, "--plain");
    }
    if (opts.list) {
        ez_strvec_push(&runner_cmd, "--list");
    } else if (opts.clean) {
        ez_strvec_push(&runner_cmd, "--clean");
    } else {
        if (opts.rebuild) {
            ez_strvec_push(&runner_cmd, "--rebuild");
        }
        for (size_t i = 0; i < opts.tasks.count; i++) {
            char *task_arg = ez_printf_alloc("--task=%s", opts.tasks.items[i]);
            ez_strvec_push(&owned, task_arg);
            ez_strvec_push(&runner_cmd, task_arg);
        }
    }

    if (opts.task_args.count > 0) {
        ez_strvec_push(&runner_cmd, "--");
        for (size_t i = 0; i < opts.task_args.count; i++) {
            ez_strvec_push(&runner_cmd, opts.task_args.items[i]);
        }
    }

    int clean_cache = opts.clean && !opts.list;
    /* exec closes the cache lock after opening the runner, so tasks can invoke eazybuild again. */
    int rc = clean_cache ? ez_run_process(&runner_cmd, opts.verbose, 0)
                         : ez_replace_process(&runner_cmd, opts.verbose);

    for (size_t i = 0; i < owned.count; i++) {
        free((char *)owned.items[i]);
    }
    ez_strvec_free(&owned);
    ez_strvec_free(&runner_cmd);
    free_cli_options(&opts);

    if (clean_cache && rc == 0) {
        if (opts.verbose || opts.dry_run) {
            fprintf(stdout, "[clean] %s\n", EZ_CACHE_DIR);
        }
        if (!opts.dry_run && ez_remove_tree(EZ_CACHE_DIR) != 0) {
            return 1;
        }
    }

    return rc;
}
