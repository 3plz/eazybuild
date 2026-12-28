#define _POSIX_C_SOURCE 200809L

#include "eazybuild.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define PROJECT "eazybuild"
#define VERSION "0.1.0"
#define CSTAND c11
#define COMPILER cc
#define OUT_DIR "build"
#define COMPILE_COMMANDS 1
#define JOBSCOUNT nproc

#if defined(__MSYS__) || defined(__CYGWIN__)
#define APP_PATH OUT_DIR "/" PROJECT ".exe"
#else
#define APP_PATH OUT_DIR "/" PROJECT
#endif

EZ_TASK_DESC(build, "Build eazybuild binary")
{
    const char *comp_flags[] = {"-Wall", "-Wextra", "-Werror", "-Wpedantic"};
#if defined(__MSYS__) || defined(__CYGWIN__)
    const char *debug_flags[] = {"-O0", "-g"};
#else
    const char *debug_flags[] = {"-O0", "-g", "-fsanitize=address,undefined"};
#endif
    const char *release_flags[] = {"-O3", "-flto", "-DNDEBUG"};

    Target app = {
        .name = PROJECT,
        .kind = TARGET_EXE,
        .sources = EZ_ALLIN("src/", ".c", ".h"),
        .includes = EZ_LIST("src"),
        .flags = EZ_ARRAY(comp_flags),
        .debug_flags = EZ_ARRAY(debug_flags),
        .release_flags = EZ_ARRAY(release_flags),
        .out = APP_PATH,
    };

    return build_target(&app);
}

EZ_TASK_DESC(run, "Build and run eazybuild (pass args after --)")
{
    if (ez_run_task("build") != 0) {
        return -1;
    }
    return ez_exec_with_args(APP_PATH);
}

static int install_files_in(EzList files, const char *dst_dir)
{
    for (size_t i = 0; i < files.count; i++) {
        if (ez_exec(EZ_LIST("install", "-m", "644", files.items[i], dst_dir)) != 0) {
            return -1;
        }
    }
    return 0;
}

static int format_path(char *buf, size_t size, const char *prefix, const char *suffix)
{
    int n = snprintf(buf, size, "%s/%s", prefix, suffix);
    if (n < 0 || (size_t)n >= size) {
        fprintf(stderr, "eazybuild: install path is too long\n");
        return -1;
    }
    return 0;
}

static int path_is_writable(const char *path)
{
    char probe[640];
    size_t len = strlen(path);
    if (len >= sizeof(probe)) {
        return 0;
    }
    memcpy(probe, path, len + 1);

    struct stat st;
    while (stat(probe, &st) != 0) {
        if (strcmp(probe, "/") == 0) {
            return 0;
        }
        char *slash = strrchr(probe, '/');
        if (!slash) {
            memcpy(probe, ".", 2);
            break;
        }
        if (slash == probe) {
            probe[1] = '\0';
        } else {
            *slash = '\0';
        }
    }

    if (stat(probe, &st) != 0 || !S_ISDIR(st.st_mode)) {
        return 1;
    }
    return access(probe, W_OK | X_OK) == 0;
}

static int has_command(const char *name)
{
    const char *path_env = getenv("PATH");
    if (!path_env || path_env[0] == '\0') {
        return 0;
    }

    size_t name_len = strlen(name);
    const char *p = path_env;
    while (1) {
        const char *sep = strchr(p, ':');
        size_t dir_len = sep ? (size_t)(sep - p) : strlen(p);
        const char *dir = dir_len > 0 ? p : ".";
        size_t actual_dir_len = dir_len > 0 ? dir_len : 1;

        size_t total = actual_dir_len + 1 + name_len + 1;
        char *candidate = malloc(total);
        if (!candidate) {
            return 0;
        }
        memcpy(candidate, dir, actual_dir_len);
        candidate[actual_dir_len] = '/';
        memcpy(candidate + actual_dir_len + 1, name, name_len + 1);

        struct stat st;
        int ok = stat(candidate, &st) == 0 && S_ISREG(st.st_mode) && access(candidate, X_OK) == 0;
        free(candidate);
        if (ok) {
            return 1;
        }

        if (!sep) {
            break;
        }
        p = sep + 1;
    }
    return 0;
}

static const char *find_elevator(void)
{
    if (has_command("sudo")) {
        return "sudo";
    }
    if (has_command("doas")) {
        return "doas";
    }
    return NULL;
}

static int run_elevated_install(const char *elevator, const char *prefix, EzList core_files,
                                EzList build_files)
{
    static const char *const k_install_script =
        "set -e\n"
        "prefix=\"$1\"; shift\n"
        "bin_src=\"$1\"; shift\n"
        "hdr_src=\"$1\"; shift\n"
        "install -d \"$prefix/bin\" \"$prefix/include\" "
        "\"$prefix/share/eazybuild/core\" \"$prefix/share/eazybuild/build\"\n"
        "install -m 755 \"$bin_src\" \"$prefix/bin\"\n"
        "install -m 644 \"$hdr_src\" \"$prefix/include\"\n"
        "install -m 644 \"$hdr_src\" \"$prefix/share/eazybuild\"\n"
        "for f in \"$@\"; do\n"
        "  case \"$f\" in\n"
        "    src/core/*) install -m 644 \"$f\" \"$prefix/share/eazybuild/core\" ;;\n"
        "    src/build/*) install -m 644 \"$f\" \"$prefix/share/eazybuild/build\" ;;\n"
        "  esac\n"
        "done\n";

    size_t count = 8 + core_files.count + build_files.count;
    const char **argv = malloc(count * sizeof(*argv));
    if (!argv) {
        fprintf(stderr, "eazybuild: out of memory\n");
        return -1;
    }

    size_t idx = 0;
    argv[idx++] = elevator;
    argv[idx++] = "sh";
    argv[idx++] = "-c";
    argv[idx++] = k_install_script;
    argv[idx++] = "eazybuild-install";
    argv[idx++] = prefix;
    argv[idx++] = APP_PATH;
    argv[idx++] = "src/eazybuild.h";
    for (size_t i = 0; i < core_files.count; i++) {
        argv[idx++] = core_files.items[i];
    }
    for (size_t i = 0; i < build_files.count; i++) {
        argv[idx++] = build_files.items[i];
    }

    fprintf(stdout, "[install] '%s' is not writable, elevating with %s\n", prefix, elevator);
    int rc = ez_exec((EzList){.items = argv, .count = idx});
    free(argv);
    return rc;
}

EZ_TASK_DESC(install, "Install eazybuild and eazybuild.h globally (override with PREFIX)")
{
    if (ez_run_task("build") != 0) {
        return -1;
    }

    const char *prefix = getenv("PREFIX");
    if (!prefix || prefix[0] == '\0') {
        prefix = "/usr/local";
    }

    size_t prefix_len = strlen(prefix);
    char clean_prefix[512];
    if (prefix_len >= sizeof(clean_prefix)) {
        fprintf(stderr, "eazybuild: PREFIX path is too long\n");
        return -1;
    }
    memcpy(clean_prefix, prefix, prefix_len + 1);
    while (prefix_len > 1 && clean_prefix[prefix_len - 1] == '/') {
        prefix_len--;
    }
    clean_prefix[prefix_len] = '\0';

    EzList core_files = EZ_ALLIN("src/core/", ".c", ".h");
    EzList build_files = EZ_ALLIN("src/build/", ".c", ".h");
    if (core_files.count == 0 || build_files.count == 0) {
        fprintf(stderr, "eazybuild: runtime source files are missing under src/\n");
        return -1;
    }

    char bin_dir[640];
    char inc_dir[640];
    char share_dir[640];
    char share_core[640];
    char share_build[640];

    if (format_path(bin_dir, sizeof(bin_dir), clean_prefix, "bin") != 0 ||
        format_path(inc_dir, sizeof(inc_dir), clean_prefix, "include") != 0 ||
        format_path(share_dir, sizeof(share_dir), clean_prefix, "share/eazybuild") != 0 ||
        format_path(share_core, sizeof(share_core), clean_prefix, "share/eazybuild/core") != 0 ||
        format_path(share_build, sizeof(share_build), clean_prefix, "share/eazybuild/build") != 0) {
        return -1;
    }

    int needs_elevation =
        geteuid() != 0 &&
        (!path_is_writable(bin_dir) || !path_is_writable(inc_dir) || !path_is_writable(share_dir) ||
         !path_is_writable(share_core) || !path_is_writable(share_build));
    if (needs_elevation) {
        const char *elevator = find_elevator();
        if (!elevator) {
            fprintf(stderr,
                    "eazybuild: no write permission for '%s' and neither sudo nor doas was found\n",
                    clean_prefix);
            return -1;
        }
        return run_elevated_install(elevator, clean_prefix, core_files, build_files);
    }

    if (ez_exec(EZ_LIST("install", "-d", bin_dir, inc_dir, share_core, share_build)) != 0) {
        return -1;
    }
    if (ez_exec(EZ_LIST("install", "-m", "755", APP_PATH, bin_dir)) != 0) {
        return -1;
    }
    if (ez_exec(EZ_LIST("install", "-m", "644", "src/eazybuild.h", inc_dir)) != 0) {
        return -1;
    }
    if (ez_exec(EZ_LIST("install", "-m", "644", "src/eazybuild.h", share_dir)) != 0) {
        return -1;
    }
    if (install_files_in(core_files, share_core) != 0) {
        return -1;
    }
    return install_files_in(build_files, share_build);
}
