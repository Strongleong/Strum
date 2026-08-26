/**
 * build.c -- the build system for strum.
 *
 * Bootstraps itself: `cc build.c -o build` once, then `./build`.
 *
 * NOTE: targets are listed explicitly rather than discovered by walking the
 * tree. Walking meant descending into out/ and tests/ and trying to compile
 * whatever turned up there, and it made the output path depend on where a
 * source happened to sit. Adding a target is one line in strum_targets.
 */

#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <direct.h>
#include <process.h>
#include <windows.h>

// NOTE: windows.h defines ERROR, which collides with the logging macros.
#ifdef ERROR
#undef ERROR
#endif

#define mkdir(path, mode) _mkdir(path)
#define PATH_SEP          "\\"
#else
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define PATH_SEP "/"
#endif  // _WIN32

#define LOGCIE_MODULE "build"
#define LOGCIE_IMPLEMENTATION
#include "./thirdparty/logcie.h"

#define OPTLY_GEN_HELP_FLAG
#define OPTLY_NO_EXIT
#include "./thirdparty/optly.h"

// ============================================================================
// Constants
// ============================================================================

#define BUILD_MAX_PATH    4096
#define BUILD_MAX_ARGV    32
#define BUILD_MAX_CMDLINE 1024

#define BUILD_EXIT_OK    0
#define BUILD_EXIT_ERROR 1
#define BUILD_EXIT_USAGE 2

// ============================================================================
// Types
// ============================================================================

typedef struct BuildTarget {
  const char *source;
  const char *output;
} BuildTarget;

typedef struct BuildOptions {
  const char *compiler;
  const char *outdir;

  uint8_t debug;
  uint8_t dry_run;
} BuildOptions;

static const BuildTarget build_targets[] = {
  {"./strum.c", "strum"},
  {"./build.c", "build"},
};

// NOTE: the runner is the first target, so --run knows what to start without
// a second list to keep in sync.
#define BUILD_RUN_TARGET build_targets[0]

// ============================================================================
// Logging
// ============================================================================

static Logcie_LogLevel build_min_level = LOGCIE_LEVEL_INFO;

static uint8_t build_log_filter(const void *data, Logcie_Log *log) {
  const Logcie_LogLevel *min_level = (const Logcie_LogLevel *)data;

  if (!log->module || log->level < *min_level) {
    return 0;
  }

  return strcmp(log->module, LOGCIE_MODULE) == 0 || strcmp(log->module, "optly") == 0;
}

static Logcie_Sink build_sink = {
  .formatter = {logcie_printf_formatter, (void *)(LOGCIE_COLOR_GRAY "[$M]$r $c$L$r:$<6$m")},
  .writer    = {logcie_printf_writer,    NULL                                             },
  .filter    = {build_log_filter,        &build_min_level                                 },
};

static void build_log_init(void) {
  build_sink.writer.data = stdout;
  logcie_add_sink(&build_sink);
}

// ============================================================================
// Processes
// ============================================================================

static size_t build_cmd_to_string(char *const argv[], char *out, size_t out_cap) {
  assert(argv);
  assert(out);
  assert(out_cap > 0);

  size_t len = 0;
  out[0]     = '\0';

  for (char *const *arg = argv; *arg; arg++) {
    int32_t written = snprintf(out + len, out_cap - len, len > 0 ? " %s" : "%s", *arg);

    if (written < 0 || (size_t)written >= out_cap - len) {
      break;
    }

    len += (size_t)written;
  }

  return len;
}

// NOTE: returns the child's exit code, or -1 if it could not be started or was
// killed. Callers only ever need "did this succeed", but --run has to hand the
// runner's own exit code back to whoever invoked the build.
static int32_t build_run_command(char *const argv[]) {
  assert(argv);
  assert(argv[0]);

  // NOTE: the child writes to the same stdout. Without this its output can
  // overtake anything this process has buffered but not yet written.
  fflush(stdout);
  fflush(stderr);

#ifdef _WIN32
  intptr_t handle = _spawnvp(_P_NOWAIT, argv[0], (const char *const *)argv);

  if (handle == -1) {
    LOGCIE_ERROR("Could not start '%s': %s", argv[0], strerror(errno));
    return -1;
  }

  DWORD status = 0;

  if (WaitForSingleObject((HANDLE)handle, INFINITE) == WAIT_FAILED || !GetExitCodeProcess((HANDLE)handle, &status)) {
    LOGCIE_ERROR("Could not wait for '%s'", argv[0]);
    CloseHandle((HANDLE)handle);
    return -1;
  }

  CloseHandle((HANDLE)handle);
  return (int32_t)status;
#else
  pid_t pid = fork();

  if (pid == -1) {
    LOGCIE_ERROR("Could not fork for '%s': %s", argv[0], strerror(errno));
    return -1;
  }

  if (pid == 0) {
    execvp(argv[0], argv);
    fprintf(stderr, "Could not execute '%s': %s\n", argv[0], strerror(errno));
    _exit(127);
  }

  int32_t status = 0;

  for (;;) {
    if (waitpid(pid, &status, 0) == -1) {
      if (errno == EINTR) {
        continue;
      }

      LOGCIE_ERROR("Could not wait for '%s': %s", argv[0], strerror(errno));
      return -1;
    }

    if (WIFEXITED(status)) {
      return WEXITSTATUS(status);
    }

    if (WIFSIGNALED(status)) {
      LOGCIE_ERROR("'%s' was killed by signal %d", argv[0], WTERMSIG(status));
      return -1;
    }
  }
#endif
}

// ============================================================================
// Building
// ============================================================================

static uint8_t build_ensure_outdir(const char *outdir) {
  assert(outdir);

  struct stat st;

  if (stat(outdir, &st) == 0) {
    if (S_ISDIR(st.st_mode)) {
      return 1;
    }

    LOGCIE_ERROR("'%s' exists but is not a directory", outdir);
    return 0;
  }

  LOGCIE_VERBOSE("Creating output directory '%s'", outdir);

  if (mkdir(outdir, 0755) == -1) {
    LOGCIE_ERROR("Could not create '%s': %s", outdir, strerror(errno));
    return 0;
  }

  return 1;
}

static uint8_t build_target(const BuildTarget *target, const BuildOptions *options) {
  assert(target);
  assert(options);

  char output[BUILD_MAX_PATH];

  if ((size_t)snprintf(output, sizeof(output), "%s%s", options->outdir, target->output) >= sizeof(output)) {
    LOGCIE_ERROR("Output path for '%s' is too long", target->source);
    return 0;
  }

  char   *argv[BUILD_MAX_ARGV];
  size_t  argc = 0;

  argv[argc++] = (char *)options->compiler;
  argv[argc++] = "-Wall";
  argv[argc++] = "-Wextra";
  argv[argc++] = "-std=c11";

  if (options->debug) {
    argv[argc++] = "-ggdb";
#ifndef _WIN32
    argv[argc++] = "-fsanitize=address";
#endif
    argv[argc++] = "-fno-omit-frame-pointer";
    argv[argc++] = "-Og";
  } else {
    argv[argc++] = "-O3";
  }

  argv[argc++] = "-I.";
  argv[argc++] = (char *)target->source;
  argv[argc++] = "-o";
  argv[argc++] = output;
  argv[argc]   = NULL;

  assert(argc < BUILD_MAX_ARGV);

  char line[BUILD_MAX_CMDLINE];
  build_cmd_to_string(argv, line, sizeof(line));
  LOGCIE_INFO("%s", line);

  if (options->dry_run) {
    return 1;
  }

  return build_run_command(argv) == 0;
}

// ============================================================================
// Entry point
// ============================================================================

int32_t main(int32_t argc, char **argv) {
  build_log_init();

  OptlyFlag flags[] = {
    optly_flag_bool("debug", 'd', "Compile with debug flags", .value.as_bool = false),
    optly_flag_bool("silent", 's', "Only report warnings and errors", .value.as_bool = false),
    optly_flag_bool("dry-run", 'n', "Show the compile commands without running them", .value.as_bool = false),
    optly_flag_bool("run", 'r', "Run the built runner afterwards", .value.as_bool = false),
    optly_flag_string("outdir", 'o', "Where to put the binaries", .value.as_string = "." PATH_SEP "out" PATH_SEP),
    optly_flag_string("compiler", 'c', "C compiler to use", .value.as_string = "clang"),
    NULL_FLAG,
  };

  OptlyPositional positionals[] = {
    optly_positional("args", "Arguments forwarded to the runner by --run", .min = 0, .max = 0),
    NULL_POSITIONAL,
  };

  OptlyCommand command = {
    .name        = "build",
    .description = "build -- compile strum",
    .flags       = flags,
    .commands    = NULL,
    .positionals = positionals,
  };

  OptlyErrors errs = optly_parse_args(argc, argv, &command);

  if (optly_errors_count(&errs) > 0) {
    for (size_t i = 0; i < optly_errors_count(&errs); i++) {
      OptlyError err = optly_errors_at(&errs, i);
      LOGCIE_ERROR("%s%s%s", optly_error_message(err.kind), err.arg ? ": " : "", err.arg ? err.arg : "");
    }

    optly_usage(&command);
    return BUILD_EXIT_USAGE;
  }

  if (optly_flag_value_bool(&command, "silent")) {
    build_min_level = LOGCIE_LEVEL_WARN;
  }

  char outdir[BUILD_MAX_PATH];

  if ((size_t)snprintf(outdir, sizeof(outdir), "%s", optly_flag_value_string(&command, "outdir")) >= sizeof(outdir)) {
    LOGCIE_ERROR("Output directory path is too long");
    return BUILD_EXIT_ERROR;
  }

  size_t outdir_len = strlen(outdir);

  if (outdir_len > 0 && outdir[outdir_len - 1] != PATH_SEP[0] && outdir_len + 1 < sizeof(outdir)) {
    outdir[outdir_len++] = PATH_SEP[0];
    outdir[outdir_len]   = '\0';
  }

  BuildOptions options = {
    .compiler = optly_flag_value_string(&command, "compiler"),
    .outdir   = outdir,
    .debug    = optly_flag_value_bool(&command, "debug") ? 1 : 0,
    .dry_run  = optly_flag_value_bool(&command, "dry-run") ? 1 : 0,
  };

  if (!options.dry_run && !build_ensure_outdir(outdir)) {
    return BUILD_EXIT_ERROR;
  }

  for (size_t i = 0; i < sizeof(build_targets) / sizeof(build_targets[0]); i++) {
    if (!build_target(&build_targets[i], &options)) {
      LOGCIE_ERROR("Build failed on '%s'", build_targets[i].source);
      return BUILD_EXIT_ERROR;
    }
  }

  if (!optly_flag_value_bool(&command, "run") || options.dry_run) {
    return BUILD_EXIT_OK;
  }

  char runner[BUILD_MAX_PATH];

  if ((size_t)snprintf(runner, sizeof(runner), "%s%s", outdir, BUILD_RUN_TARGET.output) >= sizeof(runner)) {
    LOGCIE_ERROR("Runner path is too long");
    return BUILD_EXIT_ERROR;
  }

  char            *run_argv[BUILD_MAX_ARGV];
  size_t           run_argc = 0;
  OptlyPositional *forwarded = optly_get_positional(&command, "args");

  run_argv[run_argc++] = runner;

  // NOTE: anything positional goes straight to the runner, so `./build -r
  // tests/parser` narrows the run without the build system knowing what a
  // target is.
  if (forwarded) {
    for (size_t i = 0; i < forwarded->count && run_argc + 1 < BUILD_MAX_ARGV; i++) {
      run_argv[run_argc++] = forwarded->values[i];
    }
  }

  run_argv[run_argc] = NULL;

  char line[BUILD_MAX_CMDLINE];
  build_cmd_to_string(run_argv, line, sizeof(line));
  LOGCIE_INFO("%s", line);

  int32_t code = build_run_command(run_argv);

  // NOTE: the runner's exit code is the build's exit code under --run, so a
  // failing test suite fails the command that started it.
  return code < 0 ? BUILD_EXIT_ERROR : code;
}
