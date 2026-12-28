# eazybuild Guide

Write your build configuration in `build.c`, compile it once with `eazybuild`, and run tasks from the command line.

## Install

Build a bootstrap binary and install `eazybuild`, `eazybuild.h`, and the runtime files:

```bash
cc -std=c11 -O2 -Isrc src/cli/main.c src/core/util.c src/core/process.c -o /tmp/ez_boot
/tmp/ez_boot --release install
rm /tmp/ez_boot
```

Default prefix is `/usr/local`. Override it with `PREFIX`:

```bash
PREFIX="$HOME/.local" eazybuild --release install
```

If you do not have write permission for `PREFIX`, the `install` task uses `sudo` or `doas` in a single command.

On Windows, use the MSYS2 **MSYS** shell with `gcc` and `base-devel` installed
(`pacman -S gcc base-devel`). The same installation commands work there. This
build depends on the MSYS2 runtime; native MinGW and MSVC are not supported.
Use `-o /tmp/ez_boot.exe`, run `/tmp/ez_boot.exe`, and remove that `.exe`
in the bootstrap commands above.

## Minimal `build.c`

```c
#include <eazybuild.h>

#define PROJECT          "hello"
#define VERSION          "0.1.0"
#define CSTAND           c11
#define COMPILER         clang
#define OUT_DIR          "build"
#define COMPILE_COMMANDS 1

EZ_TASK(build)
{
    Target app = {
        .name = PROJECT,
        .kind = TARGET_EXE,
        .sources = EZ_ALLIN("src/", ".c"),
    };
    return build_target(&app);
}
```

Run it:

```bash
eazybuild
./build/hello
```

## Config Macros

All macros are optional:

| Macro | Default | Notes |
| --- | --- | --- |
| `PROJECT` | `"app"` | Project name string |
| `VERSION` | `"0.1.0"` | Project version string |
| `CSTAND` | `c11` | Bare token, passed as `-std=<CSTAND>` (no quotes) |
| `COMPILER` | `cc` | Bare token used to compile and link targets (no quotes) |
| `OUT_DIR` | `"build"` | Output directory for binaries, objects, and `compile_commands.json` |
| `COMPILE_COMMANDS` | `0` | Set to `1` to generate `<OUT_DIR>/compile_commands.json` |
| `JOBSCOUNT` | `1` | Parallel compile jobs: positive integer or bare token `nproc` (no quotes) |

`COMPILER` only applies to targets. `build.c` itself is compiled with `$CC` (or `cc`).

## CLI Usage

```text
eazybuild [task...] [options] [-- args...]
```

If no task is given, `eazybuild` runs `build`.

| Flag | Description |
| --- | --- |
| `-f, --file <path>` | Path to build script (default: `build.c`) |
| `-d, --debug` | Build with `debug_flags` (default) |
| `-r, --release` | Build with `release_flags` |
| `-v, --verbose` | Print executed commands |
| `-n, --dry-run` | Print actions without executing them |
| `--plain` | Use line-by-line compile output instead of live progress bars |
| `-l, --list` | List tasks defined in `build.c` |
| `--clean` | Remove `OUT_DIR` and `.eazybuild/` |
| `--rebuild` | Remove `OUT_DIR` and `.eazybuild/`, then rebuild |
| `-h, --help` | Show help |

Running `eazybuild clean` executes your `EZ_TASK(clean)` if you defined one; otherwise it runs the built-in clean. `--clean` always runs the built-in clean.

On a cold or stale cache, `--dry-run` prints the commands that would compile the build runner. An up-to-date cached runner can also show the task's planned build actions.

Common commands:

```bash
eazybuild --list
eazybuild --release
eazybuild run -- --help
eazybuild fmt build
eazybuild -v --dry-run
eazybuild --clean
eazybuild --rebuild
```

## Targets

Supported `TargetKind` values:

- `TARGET_EXE` -> `<OUT_DIR>/<name>`
- `TARGET_STATIC_LIB` -> `<OUT_DIR>/lib<name>.a`
- `TARGET_SHARED_LIB` -> `<OUT_DIR>/lib<name>.so` (compiled with `-fPIC`, linked with `-shared`)

In MSYS2 and Cygwin, executable targets default to `<OUT_DIR>/<name>.exe`.

Set `.out` to override the output path.

List helpers:

- `EZ_LIST("a.c", "b.c")` - inline string list
- `EZ_ARRAY(arr)` - existing `const char *arr[]` variable
- `EZ_ALLIN("src/", ".c", ".h")` - recursive file list by extension (sorted; works with `".c"` or `"c"`)
- `EZ_DEPS(&core, &math)` - target dependencies

`sources` also supports glob patterns such as `"src/*.c"` and `"src/**/*.c"`. Header files (`.h`) passed via `EZ_ALLIN("src/", ".c", ".h")` are skipped during compilation.

Mutating helpers for conditional or dynamic configuration:

```c
add_source(&app, "src/linux.c");
add_include(&app, "include");
add_define(&app, "NDEBUG");
add_lib(&app, "m");
add_flag(&app, "-O2");
add_dep(&app, &core);
add_step(&app, STEP_PRE, "echo before build");
add_step(&app, STEP_POST, "echo after build");
```

Common link flags (`-fsanitize*`, `-flto*`, `-fprofile*`, `-coverage`, `-pthread`, `-Wl,*`, `-L*`, `-static`, `-rdynamic`, `-m*`) are forwarded to the link step automatically. Transitive dependencies and `.libs` from `TARGET_STATIC_LIB` dependencies are linked in dependency order.

## Tasks

Use `EZ_TASK` or `EZ_TASK_DESC` to define any number of CLI tasks:

```c
EZ_TASK_DESC(build, "Build project")
{
    const char *flags[] = {"-Wall", "-Wextra", "-Werror"};
    const char *debug_flags[] = {"-O0", "-g"};
    const char *release_flags[] = {"-O3", "-DNDEBUG"};

    Target core = {
        .name = "core",
        .kind = TARGET_STATIC_LIB,
        .sources = EZ_ALLIN("src/core/", ".c"),
        .includes = EZ_LIST("include"),
        .flags = EZ_ARRAY(flags),
        .debug_flags = EZ_ARRAY(debug_flags),
        .release_flags = EZ_ARRAY(release_flags),
    };

    Target app = {
        .name = PROJECT,
        .kind = TARGET_EXE,
        .sources = EZ_LIST("src/main.c"),
        .includes = EZ_LIST("include"),
        .deps = EZ_DEPS(&core),
        .flags = EZ_ARRAY(flags),
        .debug_flags = EZ_ARRAY(debug_flags),
        .release_flags = EZ_ARRAY(release_flags),
    };

    return build_target(&app);
}

EZ_TASK_DESC(run, "Build and run (pass args after --)")
{
    if (ez_run_task("build") != 0) {
        return -1;
    }
    return ez_exec_with_args(OUT_DIR "/" PROJECT);
}

EZ_TASK_DESC(fmt, "Format sources")
{
    return ez_shell("clang-format -i build.c src/*.c src/*.h");
}
```

Task helpers:

- `ez_run_task("name")` - run another task (each task runs at most once per invocation; cycles are rejected)
- `ez_args()` - return `EzList` of arguments passed after `--`
- `ez_exec(EZ_LIST("cmd", "arg"))` - execute a process directly
- `ez_exec_with_args("path/to/bin")` - execute a program with all arguments passed after `--`
- `ez_shell("command")` - run a shell command via `/bin/sh`

## Incremental Builds

- Object files are stored per profile under `<OUT_DIR>/obj/<profile>/<target>/`.
- Header dependencies are tracked with `-MMD -MP -MF <obj>.d`.
- Exact compile and link commands are saved in `<obj>.cmd` and `<OUT_DIR>/obj/.links/<output>.cmd`, so changing flags, defines, libs, sources, compiler, or profile triggers rebuilds automatically.
- Static libraries (`.a`) are removed before `ar rcs` so deleted source files do not leave stale objects behind.
- The compiled build runner is cached in `.eazybuild/`. The cache tracks the build script's included headers and discovers all `.c` and `.h` files under `<runtime>/core/` and `<runtime>/build/` dynamically. The project keeps a `.eazybuild.lock` file so concurrent invocations can coordinate cache updates and cleanup.

## Current Notes

- `EZ_TASK` uses `__attribute__((constructor))` (GCC/Clang).
- Compilation within each target runs in parallel when `JOBSCOUNT` is set to `> 1` or `nproc` (diagnostics are buffered per job when running multiple processes). In interactive terminals, parallel compilation renders per-worker progress bars and a `[Total]` bar by default; pass `--plain` for the line-by-line output.
- Targets POSIX systems (tested on Linux).
