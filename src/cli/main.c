#define _XOPEN_SOURCE 700

#include "core/process.h"
#include "core/util.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define EZ_CACHE_DIR ".eazybuild"

static const char *const k_runtime_headers[] = {
    "eazybuild.h",    "core/util.h",   "core/process.h",  "build/sources.h",
    "build/compdb.h", "build/tasks.h", "build/depfile.h",
};

static const char *const k_runtime_sources[] = {
    "build/engine.c", "core/util.c",   "core/process.c",  "build/sources.c",
    "build/compdb.c", "build/tasks.c", "build/depfile.c",
};

typedef struct {
    const char *build_file;
    const char *profile;
    EzStrVec tasks;
    EzStrVec task_args;
    int verbose;
    int dry_run;
    int clean;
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
            "  -l, --list          List tasks defined in build script\n"
            "      --clean         Remove build output and %s cache\n"
            "  -h, --help          Show this help message\n"
            "\n"
            "Note:\n"
            "  $CC (or cc) compiles build.c itself; COMPILER in build.c applies to targets.\n",
            prog, EZ_CACHE_DIR);
}

static int try_runtime_dir(const char *candidate, char *out_dir, size_t out_size)
{
    size_t hdr_count = sizeof(k_runtime_headers) / sizeof(k_runtime_headers[0]);
    for (size_t i = 0; i < hdr_count; i++) {
        char *path = ez_printf_alloc("%s/%s", candidate, k_runtime_headers[i]);
        int ok = ez_file_exists(path);
        free(path);
        if (!ok) {
            return 0;
        }
    }

    size_t src_count = sizeof(k_runtime_sources) / sizeof(k_runtime_sources[0]);
    for (size_t i = 0; i < src_count; i++) {
        char *path = ez_printf_alloc("%s/%s", candidate, k_runtime_sources[i]);
        int ok = ez_file_exists(path);
        free(path);
        if (!ok) {
            return 0;
        }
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
    ssize_t len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
    if (len > 0) {
        exe_path[len] = '\0';
        have_exe = 1;
    } else if (realpath(argv0, exe_path)) {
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

static int runner_matches_build_file(const char *runner_c, const char *build_abs)
{
    FILE *fp = fopen(runner_c, "r");
    if (!fp) {
        return 0;
    }

    char expected[PATH_MAX * 2 + 16];
    const char *prefix = "#include \"";
    size_t pos = strlen(prefix);
    memcpy(expected, prefix, pos);
    for (const char *p = build_abs; *p != '\0' && pos + 3 < sizeof(expected); p++) {
        if (*p == '\\' || *p == '"') {
            expected[pos++] = '\\';
        }
        expected[pos++] = *p;
    }
    expected[pos++] = '"';
    expected[pos++] = '\n';
    expected[pos] = '\0';

    char line[PATH_MAX * 2 + 16];
    int matches = 0;
    if (fgets(line, (int)sizeof(line), fp) && fgets(line, (int)sizeof(line), fp)) {
        matches = strcmp(line, expected) == 0;
    }
    fclose(fp);
    return matches;
}

static int runtime_is_fresh(const char *runtime_dir, const char *runner_c, const char *runner_bin,
                            const char *build_abs)
{
    if (!runner_matches_build_file(runner_c, build_abs)) {
        return 0;
    }

    time_t bin_mtime = 0;
    time_t build_mtime = 0;
    if (!ez_stat_mtime(runner_bin, &bin_mtime) || !ez_stat_mtime(build_abs, &build_mtime) ||
        bin_mtime < build_mtime) {
        return 0;
    }

    size_t hdr_count = sizeof(k_runtime_headers) / sizeof(k_runtime_headers[0]);
    for (size_t i = 0; i < hdr_count; i++) {
        char *path = ez_printf_alloc("%s/%s", runtime_dir, k_runtime_headers[i]);
        time_t mtime = 0;
        int ok = ez_stat_mtime(path, &mtime) && bin_mtime >= mtime;
        free(path);
        if (!ok) {
            return 0;
        }
    }

    size_t src_count = sizeof(k_runtime_sources) / sizeof(k_runtime_sources[0]);
    for (size_t i = 0; i < src_count; i++) {
        char *path = ez_printf_alloc("%s/%s", runtime_dir, k_runtime_sources[i]);
        time_t mtime = 0;
        int ok = ez_stat_mtime(path, &mtime) && bin_mtime >= mtime;
        free(path);
        if (!ok) {
            return 0;
        }
    }

    return 1;
}

static int write_runner_source(const char *runner_c, const char *build_abs)
{
    FILE *fp = fopen(runner_c, "w");
    if (!fp) {
        fprintf(stderr, "eazybuild: cannot write '%s': %s\n", runner_c, strerror(errno));
        return -1;
    }

    fprintf(fp, "#include \"eazybuild.h\"\n");
    fprintf(fp, "#include \"");
    for (const char *p = build_abs; *p != '\0'; p++) {
        if (*p == '\\' || *p == '"') {
            fputc('\\', fp);
        }
        fputc(*p, fp);
    }
    fprintf(fp, "\"\n\n");

    fprintf(fp, "int main(int argc, char **argv)\n"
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
                "        .profile = PROFILE_DEBUG,\n"
                "    };\n"
                "    ez_init(&cfg);\n"
                "    if (ez_apply_cli(argc, argv) != 0) {\n"
                "        ez_finish();\n"
                "        return 1;\n"
                "    }\n"
                "    int rc = ez_run_main();\n"
                "    ez_finish();\n"
                "    return rc == 0 ? 0 : 1;\n"
                "}\n");

    fclose(fp);
    return 0;
}

static int compile_runner(const char *runtime_dir, const char *runner_c, const char *runner_bin,
                          const CliOptions *opts)
{
    const char *cc = getenv("CC");
    if (!cc || cc[0] == '\0') {
        cc = "cc";
    }

    EzStrVec cmd = {0};
    EzStrVec owned = {0};
    char *include_flag = ez_printf_alloc("-I%s", runtime_dir);
    ez_strvec_push(&owned, include_flag);

    ez_strvec_push(&cmd, cc);
    ez_strvec_push(&cmd, "-std=c11");
    ez_strvec_push(&cmd, "-Wall");
    ez_strvec_push(&cmd, "-Wextra");
    ez_strvec_push(&cmd, include_flag);
    ez_strvec_push(&cmd, runner_c);

    size_t src_count = sizeof(k_runtime_sources) / sizeof(k_runtime_sources[0]);
    for (size_t i = 0; i < src_count; i++) {
        char *src_path = ez_printf_alloc("%s/%s", runtime_dir, k_runtime_sources[i]);
        ez_strvec_push(&owned, src_path);
        ez_strvec_push(&cmd, src_path);
    }

    ez_strvec_push(&cmd, "-o");
    ez_strvec_push(&cmd, runner_bin);

    if (opts->verbose) {
        fprintf(stdout, "[self] compiling %s\n", opts->build_file);
    }
    int rc = ez_run_process(&cmd, opts->verbose, 0);

    for (size_t i = 0; i < owned.count; i++) {
        free((char *)owned.items[i]);
    }
    ez_strvec_free(&owned);
    ez_strvec_free(&cmd);
    return rc;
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
        } else if (strcmp(arg, "-d") == 0 || strcmp(arg, "--debug") == 0) {
            opts->profile = "debug";
        } else if (strcmp(arg, "-r") == 0 || strcmp(arg, "--release") == 0) {
            opts->profile = "release";
        } else if (strcmp(arg, "-v") == 0 || strcmp(arg, "--verbose") == 0) {
            opts->verbose = 1;
        } else if (strcmp(arg, "-n") == 0 || strcmp(arg, "--dry-run") == 0) {
            opts->dry_run = 1;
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

    const char *runner_c = EZ_CACHE_DIR "/runner.c";
    const char *runner_bin = EZ_CACHE_DIR "/runner";

    if (!runtime_is_fresh(runtime_dir, runner_c, runner_bin, build_abs)) {
        if (ez_mkdir_p(EZ_CACHE_DIR) != 0 || write_runner_source(runner_c, build_abs) != 0 ||
            compile_runner(runtime_dir, runner_c, runner_bin, &opts) != 0) {
            free_cli_options(&opts);
            return 1;
        }
    }

    if (!opts.clean && !opts.list && opts.tasks.count == 1 &&
        strcmp(opts.tasks.items[0], "clean") == 0 && !runner_has_task(runner_bin, "clean")) {
        opts.clean = 1;
        opts.tasks.count = 0;
    }

    EzStrVec runner_cmd = {0};
    EzStrVec owned = {0};
    char *profile_arg = ez_printf_alloc("--profile=%s", opts.profile);
    ez_strvec_push(&owned, profile_arg);

    ez_strvec_push(&runner_cmd, runner_bin);
    ez_strvec_push(&runner_cmd, profile_arg);
    if (opts.verbose) {
        ez_strvec_push(&runner_cmd, "--verbose");
    }
    if (opts.dry_run) {
        ez_strvec_push(&runner_cmd, "--dry-run");
    }
    if (opts.list) {
        ez_strvec_push(&runner_cmd, "--list");
    } else if (opts.clean) {
        ez_strvec_push(&runner_cmd, "--clean");
    } else {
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

    int rc = ez_run_process(&runner_cmd, opts.verbose, 0);

    for (size_t i = 0; i < owned.count; i++) {
        free((char *)owned.items[i]);
    }
    ez_strvec_free(&owned);
    ez_strvec_free(&runner_cmd);
    free_cli_options(&opts);

    if (opts.clean && !opts.list && rc == 0 && !opts.dry_run) {
        if (opts.verbose) {
            fprintf(stdout, "[clean] %s\n", EZ_CACHE_DIR);
        }
        if (ez_remove_tree(EZ_CACHE_DIR) != 0) {
            return 1;
        }
    }

    return rc;
}
