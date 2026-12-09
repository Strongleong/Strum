/**
 * strum -- a test runner for the .tspec format.
 *
 * Execution model is a single streaming pass:
 *
 *   FILE * -> read line -> accumulate current command -> at the next
 *   :command / :test / EOF boundary: execute, validate, discard, continue.
 *
 * NOTE: the unit of buffering is the command, not the line. Section 8 of the
 * spec declares field order inside a command insignificant, so a command
 * cannot run until a boundary closes it. Nothing else is retained, which is
 * why tests and commands per file are unbounded.
 *
 * NOTE: nothing in the run path mutates process-wide state, so running each
 * file on its own thread later is a small change rather than a rewrite.
 * Everything a file needs lives in a caller-owned StrumRunner, the parent
 * never chdir()s (only freshly-forked children do), and per-file tallies are
 * summed afterwards instead of incremented into a shared counter.
 *
 * Naming: tspec_ and Tspec name things defined by the .tspec format itself,
 * strum_ and Strum name this runner's own policy.
 *
 * NOTE: LOGCIE_TRACE marks a step of a run, not every call. A function gets
 * one if it touches the outside world (a file, a process, the filesystem) or
 * advances the parse position; pure functions do not, because they are called
 * per line or per byte and would bury the log instead of describing it.
 */

#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE   700

// NOTE: MinGW's default printf is msvcrt's, which does not know %zu.
#define __USE_MINGW_ANSI_STDIO 1
// NOTE: MSVC calls strerror, fopen and friends unsafe and wants its _s versions.
#define _CRT_SECURE_NO_WARNINGS

#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
// NOTE: NOGDI because wingdi.h defines ERROR, which breaks OPTLY_LOG(ERROR, ...).
#define NOGDI
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
// --
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
// --
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#endif

#define LOGCIE_MODULE "STRUM"
#define LOGCIE_IMPLEMENTATION
#include "./thirdparty/logcie.h"

#define OPTLY_GEN_HELP_FLAG
#define OPTLY_GEN_VERSION_FLAG
// NOTE: optly's version flag defaults to -v, which we want for --verbose.
#define OPTLY_VERSION_SHORT_FLAG 'V'
#define OPTLY_NO_EXIT
#define OPTLY_IMPLEMENTATION
#include "./thirdparty/optly.h"

// ============================================================================
// Constants
// ============================================================================

// NOTE: ./build release bumps these three.
#define STRUM_VERSION_MAJOR 1
#define STRUM_VERSION_MINOR 3
#define STRUM_VERSION_PATCH 0

#define STRUM_STRINGIFY_(x) #x
#define STRUM_STRINGIFY(x)  STRUM_STRINGIFY_(x)
#define STRUM_VERSION       STRUM_STRINGIFY(STRUM_VERSION_MAJOR) "." STRUM_STRINGIFY(STRUM_VERSION_MINOR) "." STRUM_STRINGIFY(STRUM_VERSION_PATCH)

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define TSPEC_MAX_BLOB_SIZE  8192
#define TSPEC_MAX_LINE_SIZE  512
#define TSPEC_MAX_NAME_SIZE  256
#define TSPEC_MAX_ARG_SIZE   512
#define TSPEC_MAX_ARGV       64
#define TSPEC_MAX_ASSERTIONS 16

// NOTE: output is matched as it streams, so nothing here bounds how much a
// command may produce. STRUM_READ_CHUNK is one read(); the head is kept purely
// so a failure can show what the command actually wrote.
#define STRUM_READ_CHUNK        4096
#define STRUM_STREAM_HEAD_SIZE  8192
#define STRUM_REPORT_SIZE       65536
#define STRUM_NAME_COLUMN       52
#define STRUM_MAX_PATH          512
#define STRUM_MAX_SPEC_FILES    512
#define STRUM_MAX_DEPTH         32
#define STRUM_MAX_DISPLAY_BYTES 512

#define STRUM_SIDE_EFFECTS_DIRNAME ".side_effects"
#define STRUM_DEFAULT_TARGET       "tests"

// NOTE: put this in every switch or table that must cover an enum. Adding an
// enum value bumps its _Count, which breaks the assert at every site that has
// to be updated, instead of leaving them to be found by hand.
#define STRUM_ASSERT_ALL_CASES(count, expected) \
  _Static_assert((count) == (expected), #count " changed: every case here needs updating, then bump the expected count")

// NOTE: a diagnostic that explains a failure has to appear whenever that
// failure does, so these log at WARN and survive -q. WARN is the wrong word to
// print in front of them, though, so they carry a display label in the module
// (see strum_log_formatter) and come out as "NOTE:" and "INFO:" instead.
#define STRUM_NOTE(...)   LOGCIE_WARN_MOD(LOGCIE_MODULE ":NOTE", __VA_ARGS__)
#define STRUM_DETAIL(...) LOGCIE_WARN_MOD(LOGCIE_MODULE ":INFO", __VA_ARGS__)

// NOTE: exit codes are split so CI (and strum's own .tspec tests) can tell
// "your tests failed" apart from "your test files are broken".
#define STRUM_EXIT_OK           0
#define STRUM_EXIT_TESTS_FAILED 1
#define STRUM_EXIT_ERROR        2
#define STRUM_EXIT_USAGE        3

// NOTE: a plain function with its own data, rather than the logcie_filter_*
// constructors, because those build compound literals whose lifetime ends with
// the enclosing block -- fine at file scope, a dangling pointer if built in an
// init function. This is also runtime-adjustable, which the constructors are not.
// NOTE: a runner's output is usually being read by a pipe (a CI log, or
// another strum running this one as a test), where escape codes are noise, so
// colour is off unless stdout is a terminal.
static uint8_t strum_color = 0;

// NOTE: With noescape blob printing will be stopped at '\0', but wihtout its
// it will continue.
static uint8_t strum_noescape = 0;

// NOTE: the newest .tspec version strum reads. Spec 5.1.
#define STRUM_TSPEC_VERSION_MAX 2

// NOTE: --tspec-version: read every file as this version, whatever it declares.
// 0 when not given.
static uint32_t strum_tspec_version = 0;

// NOTE: --pedantic: warn about what still works but is outdated.
static uint8_t strum_pedantic = 0;

// NOTE: --dry-run: parse and check every file, run nothing, change nothing.
static uint8_t strum_dry_run = 0;

// NOTE: spec 12.1.
typedef struct StrumPlatform {
  const char *name;
  const char *family;
} StrumPlatform;

static const StrumPlatform strum_platforms[] = {
  {"linux", "posix"},
  {"macos", "posix"},
  {"freebsd", "posix"},
  {"netbsd", "posix"},
  {"openbsd", "posix"},
  {"windows", "dos"},
};

// NOTE: where strum was built for, unless --platform says otherwise. A system
// the spec does not name is still posix, as that is what strum runs on there.
#if defined(_WIN32)
static StrumPlatform strum_platform = {"windows", "dos"};
#elif defined(__APPLE__)
static StrumPlatform strum_platform = {"macos", "posix"};
#elif defined(__linux__)
static StrumPlatform strum_platform = {"linux", "posix"};
#elif defined(__FreeBSD__)
static StrumPlatform strum_platform = {"freebsd", "posix"};
#elif defined(__NetBSD__)
static StrumPlatform strum_platform = {"netbsd", "posix"};
#elif defined(__OpenBSD__)
static StrumPlatform strum_platform = {"openbsd", "posix"};
#else
static StrumPlatform strum_platform = {"unknown", "posix"};
#endif

// ============================================================================
// Types
// ============================================================================

// NOTE: +1 on every buffer for a \0 so contents stay debug-printable. Blob
// content is binary-safe and may contain embedded NULs, so printing it with
// %s shows a prefix only -- sizes are always logged alongside.
typedef struct TspecBlob {
  uint8_t data[TSPEC_MAX_BLOB_SIZE + 1];
  size_t  size;
} TspecBlob;

// NOTE: `size` is what was kept, `total` is what the command actually wrote.
// They differ once output passes STRUM_MAX_CAPTURE_SIZE, and keeping both is
// what lets an exact-match assertion still be decided correctly on a command
// that floods: a size comparison needs `total`, not the truncated prefix.
typedef enum TspecAssertionType {
  TSPEC_ASSERT_RETURN = 0,
  TSPEC_ASSERT_STDOUT,
  TSPEC_ASSERT_STDERR,
  TSPEC_ASSERT_STDOUT_CONTAINS,
  TSPEC_ASSERT_STDERR_CONTAINS,
  TSPEC_ASSERT_FILE,
  TSPEC_ASSERT_FILE_CONTAINS,
  TSPEC_ASSERT_FILE_MISSING,
  TspecAssertionType_Count,
} TspecAssertionType;

typedef struct TspecFile {
  char      path[STRUM_MAX_PATH];
  size_t    path_len;
  // NOTE: only populated for TSPEC_ASSERT_FILE_CONTAINS
  TspecBlob content;
} TspecFile;

typedef struct TspecAssertion {
  TspecAssertionType type;
  uint32_t           line;
  // NOTE: a :text field, spec 6.3: "\r\n" in the output counts as "\n".
  uint8_t            text;
  // NOTE: spec 12.3, see strum_add_field.
  uint8_t            rank;

  union {
    int32_t   as_int;
    TspecBlob as_blob;
    TspecFile as_file;
  } value;
} TspecAssertion;

typedef struct TspecCommand {
  char     name[TSPEC_MAX_NAME_SIZE];
  uint32_t line;
  uint32_t timeout_line;

  TspecBlob executable;
  TspecBlob args;

  int32_t timeout_ms;

  // NOTE: spec 12.3, see strum_add_field.
  uint8_t executable_rank;
  uint8_t args_rank;
  uint8_t timeout_rank;

  TspecAssertion assertions[TSPEC_MAX_ASSERTIONS];
  size_t         assertion_count;
} TspecCommand;

typedef enum TspecMatchKind {
  TSPEC_MATCH_EXACT = 0,
  TSPEC_MATCH_CONTAINS,
} TspecMatchKind;

// NOTE: one per stream assertion, advanced chunk by chunk as the command runs
// rather than by comparing a buffer afterwards. `offset` is how much of an
// exact expectation has matched so far; `found` is whether a substring has
// turned up yet.
typedef struct TspecMatcher {
  const TspecAssertion *assertion;
  const TspecBlob      *expected;
  TspecMatchKind        kind;
  uint8_t               text;

  size_t  offset;
  size_t  diverged_at;
  uint8_t diverged;
  uint8_t excess;
  uint8_t found;
} TspecMatcher;

// NOTE: a substring can straddle the boundary between two reads, so the last
// `overlap` bytes of each chunk are carried into the window that the next one
// is appended to. overlap is one less than the longest substring looked for,
// which is the most that can span a boundary without being found already.
typedef struct TspecWindow {
  uint8_t data[TSPEC_MAX_BLOB_SIZE + STRUM_READ_CHUNK];
  size_t  size;
  size_t  overlap;
} TspecWindow;

// NOTE: `head` is diagnostics only. Matching never reads it, so a command may
// write gigabytes and still be compared exactly.
//
// NOTE: :blob matchers see the output as it is, :text matchers see it with
// every "\r\n" turned into "\n", each through their own window. A "\r" that
// ends one read is held in `pending_cr` until the next byte shows whether it
// starts a "\r\n".
typedef struct TspecStream {
  const char *name;

  TspecMatcher matchers[TSPEC_MAX_ASSERTIONS];
  size_t       matcher_count;

  TspecWindow windows[2];
  uint8_t     has_text;
  uint8_t     pending_cr;
  size_t      text_total;

  uint8_t head[STRUM_STREAM_HEAD_SIZE + 1];
  size_t  head_size;
  uint8_t shown;

  size_t total;
} TspecStream;

// NOTE: a child that never reached execvp reports why through a close-on-exec
// pipe. Without it the parent sees only exit status 127 and cannot tell "no
// such executable" from "could not enter the test directory" -- the two most
// common setup mistakes, and the two hardest to tell apart from a distance.
typedef enum StrumChildStage {
  STRUM_CHILD_OK = 0,
  STRUM_CHILD_CHDIR,
  STRUM_CHILD_STDIN,
  STRUM_CHILD_EXEC,
} StrumChildStage;

typedef struct StrumChildReport {
  int32_t stage;
  int32_t error;
} StrumChildReport;

typedef struct TspecExecResult {
  int32_t return_code;
  uint8_t timed_out;

  StrumChildReport start_failure;

  TspecStream out;
  TspecStream err;
} TspecExecResult;

typedef enum TspecDirectiveId {
  TSPEC_DIR_TEST = 0,
  TSPEC_DIR_COMMAND,
  TSPEC_DIR_EXECUTABLE,
  TSPEC_DIR_ARGS,
  TSPEC_DIR_TIMEOUT_MS,
  TSPEC_DIR_RETURN,
  TSPEC_DIR_STDIN,
  TSPEC_DIR_STDOUT,
  TSPEC_DIR_STDERR,
  TSPEC_DIR_STDOUT_CONTAINS,
  TSPEC_DIR_STDERR_CONTAINS,
  TSPEC_DIR_FILE,
  TSPEC_DIR_FILE_CONTAINS,
  TSPEC_DIR_FILE_MISSING,
  TSPEC_DIR_VERSION,
  TSPEC_DIR_ONLY,
  TSPEC_DIR_SKIP,
  TspecDirectiveId_Count,
} TspecDirectiveId;

// NOTE: `since` is the version that added the tag. Spec 5.1.
typedef struct TspecDirectiveDef {
  const char      *tag;
  TspecDirectiveId id;
  uint32_t         since;
  uint8_t          text;
} TspecDirectiveDef;

// NOTE: `failed` exists because tspec_reader_next_line reports both "no more
// lines" and "this line is malformed" by returning NULL, and a caller that
// cannot tell them apart would treat a broken file as one that simply ended.
typedef struct TspecReader {
  FILE       *file;
  const char *path;
  uint32_t    line_number;
  uint8_t     failed;
  char        line[TSPEC_MAX_LINE_SIZE];
} TspecReader;

// NOTE: a passing test should cost one line. Everything a test logs while it
// runs is captured here instead of printed, and is thrown away when the test
// passes -- so the detail exists for the failures that need it without the
// noise for the ones that do not.
typedef struct StrumReport {
  char    data[STRUM_REPORT_SIZE];
  size_t  size;
  uint8_t overflowed;
} StrumReport;

// NOTE: merged after a file finishes rather than incremented into a shared
// counter during it, so a thread pool needs no lock here.
typedef struct StrumOutcome {
  size_t tests_run;
  size_t tests_passed;
  size_t tests_failed;
  size_t tests_skipped;
  size_t commands_run;
  size_t commands_skipped;
} StrumOutcome;

typedef struct StrumSuite {
  StrumOutcome totals;
  size_t       files_total;
  size_t       files_errored;
} StrumSuite;

// NOTE: this carries ~2.3MB of fixed buffers. main keeps one in .bss; a thread
// pool should give each worker its own rather than put it on a thread stack.
typedef struct StrumRunner {
  TspecReader reader;

  char base_dir[STRUM_MAX_PATH];
  char side_effects_dir[PATH_MAX];

  TspecCommand    cmd;
  TspecExecResult result;

  char     test_name[TSPEC_MAX_NAME_SIZE];
  uint32_t test_line;
  size_t   test_index;
  size_t   cmd_index;

  // NOTE: where the test failed, for the verdict line: the command and the
  // line in the .tspec file of what failed in it.
  char     fail_cmd[TSPEC_MAX_NAME_SIZE];
  uint32_t fail_line;

  uint8_t have_test;
  uint8_t have_cmd;
  uint8_t test_failed;

  // NOTE: spec 12.2, the test or the command is not run on this platform.
  uint8_t test_off;
  uint8_t cmd_off;

  StrumReport report;

  // NOTE: the .tspec version the file is read as, known from its first line.
  uint32_t version;
  uint8_t  seen_line;

  StrumOutcome outcome;
} StrumRunner;

typedef struct StrumFileList {
  char   paths[STRUM_MAX_SPEC_FILES][STRUM_MAX_PATH];
  size_t count;
} StrumFileList;

static const TspecDirectiveDef tspec_directives[] = {
  {"test", TSPEC_DIR_TEST, 1, 0},
  {"command", TSPEC_DIR_COMMAND, 1, 0},
  {"blob executable", TSPEC_DIR_EXECUTABLE, 1, 0},
  {"blob args", TSPEC_DIR_ARGS, 1, 0},
  {"int timeout_ms", TSPEC_DIR_TIMEOUT_MS, 1, 0},
  {"int return", TSPEC_DIR_RETURN, 1, 0},
  {"blob stdin", TSPEC_DIR_STDIN, 1, 0},
  {"blob stdout", TSPEC_DIR_STDOUT, 1, 0},
  {"blob stderr", TSPEC_DIR_STDERR, 1, 0},
  {"blob stdout_contains", TSPEC_DIR_STDOUT_CONTAINS, 1, 0},
  {"blob stderr_contains", TSPEC_DIR_STDERR_CONTAINS, 1, 0},
  {"text stdout", TSPEC_DIR_STDOUT, 2, 1},
  {"text stderr", TSPEC_DIR_STDERR, 2, 1},
  {"text stdout_contains", TSPEC_DIR_STDOUT_CONTAINS, 2, 1},
  {"text stderr_contains", TSPEC_DIR_STDERR_CONTAINS, 2, 1},
  {"file_contains", TSPEC_DIR_FILE_CONTAINS, 1, 0},
  {"file_blob", TSPEC_DIR_FILE_CONTAINS, 2, 0},
  {"file_text", TSPEC_DIR_FILE_CONTAINS, 2, 1},
  {"file_missing", TSPEC_DIR_FILE_MISSING, 1, 0},
  {"file", TSPEC_DIR_FILE, 1, 0},
  {"version", TSPEC_DIR_VERSION, 1, 0},
  {"only", TSPEC_DIR_ONLY, 2, 0},
  {"skip", TSPEC_DIR_SKIP, 2, 0},
};

STRUM_ASSERT_ALL_CASES(TspecDirectiveId_Count, 17);
// NOTE: the :text forms share the id of their :blob form, and :file_blob is
// :file_contains under its version 2 name, as is :file_text, with text.
_Static_assert(
  sizeof(tspec_directives) / sizeof(tspec_directives[0]) == TspecDirectiveId_Count + 6,
  "tspec_directives is missing a row for a directive"
);

// ============================================================================
// Common helpers
// ============================================================================

static uint8_t strum_bytes_equal(const uint8_t *a, size_t a_size, const uint8_t *b, size_t b_size) {
  assert(a);
  assert(b);

  if (a_size != b_size) {
    return 0;
  }

  return memcmp(a, b, a_size) == 0;
}

static uint8_t strum_bytes_contain(const uint8_t *haystack, size_t haystack_size, const uint8_t *needle, size_t needle_size) {
  assert(haystack);
  assert(needle);

  if (needle_size == 0) {
    return 1;
  }

  if (needle_size > haystack_size) {
    return 0;
  }

  for (size_t i = 0; i <= haystack_size - needle_size; i++) {
    if (memcmp(haystack + i, needle, needle_size) == 0) {
      return 1;
    }
  }

  return 0;
}

static uint8_t strum_join_path(const char *base_dir, const char *rel_path, char *out, size_t out_cap) {
  assert(base_dir);
  assert(rel_path);
  assert(out);
  assert(out_cap > 0);

  int32_t written = snprintf(out, out_cap, "%s/%s", base_dir, rel_path);

  if (written < 0 || (size_t)written >= out_cap) {
    LOGCIE_ERROR("Path too long: '%s/%s'", base_dir, rel_path);
    out[0] = '\0';
    return 0;
  }

  return 1;
}

// NOTE: deliberately not dirname(3): dirname may modify its argument and its
// buffer ownership differs between implementations. This is a pure function.
static uint8_t strum_dir_of(const char *path, char *out, size_t out_cap) {
  assert(path);
  assert(out);
  assert(out_cap > 1);

  const char *slash = strrchr(path, '/');

  if (!slash) {
    out[0] = '.';
    out[1] = '\0';
    return 1;
  }

  size_t len = (size_t)(slash - path);

  if (len == 0) {
    // NOTE: "/foo.tspec" lives in "/", not in ""
    out[0] = '/';
    out[1] = '\0';
    return 1;
  }

  if (len >= out_cap) {
    LOGCIE_ERROR("Directory of '%s' is too long (max %zu bytes)", path, out_cap - 1);
    return 0;
  }

  memcpy(out, path, len);
  out[len] = '\0';
  return 1;
}

static uint8_t strum_has_suffix(const char *s, const char *suffix) {
  assert(s);
  assert(suffix);

  size_t s_len   = strlen(s);
  size_t suf_len = strlen(suffix);

  if (suf_len > s_len) {
    return 0;
  }

  return strcmp(s + s_len - suf_len, suffix) == 0;
}

static void strum_copy_name(char *dst, size_t dst_cap, const char *src) {
  assert(dst);
  assert(dst_cap > 0);
  assert(src);

  size_t len = strlen(src);

  if (len >= dst_cap) {
    LOGCIE_WARN("Name '%s' exceeds %zu bytes, truncating", src, dst_cap - 1);
    len = dst_cap - 1;
  }

  memcpy(dst, src, len);
  dst[len] = '\0';
}

// ============================================================================
// Platform
// ============================================================================
//
// NOTE: everything that differs between POSIX and Windows, apart from running
// a command. Failures leave errno set, so callers report them with strerror().

static uint64_t strum_time_ms(void) {
#ifdef _WIN32
  return (uint64_t)GetTickCount64();
#else
  struct timespec ts;

  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
    LOGCIE_ERROR("clock_gettime failed: %s", strerror(errno));
    return 0;
  }

  return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
#endif
}

static uint8_t strum_is_terminal(FILE *stream) {
#ifdef _WIN32
  return _isatty(_fileno(stream)) ? 1 : 0;
#else
  return isatty(fileno(stream)) ? 1 : 0;
#endif
}

typedef enum StrumPathKind {
  STRUM_PATH_NONE,
  STRUM_PATH_FILE,
  STRUM_PATH_DIR,
} StrumPathKind;

// NOTE: with follow = 0 a symlink is a file, whatever it points to, so
// strum_rm_rf removes the link and never walks into its target.
static StrumPathKind strum_path_kind(const char *path, uint8_t follow) {
  assert(path);

#ifdef _WIN32
  DWORD attributes = GetFileAttributesA(path);

  if (attributes == INVALID_FILE_ATTRIBUTES) {
    DWORD error = GetLastError();
    errno       = (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) ? ENOENT : EACCES;
    return STRUM_PATH_NONE;
  }

  if (!follow && (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
    return STRUM_PATH_FILE;
  }

  return (attributes & FILE_ATTRIBUTE_DIRECTORY) ? STRUM_PATH_DIR : STRUM_PATH_FILE;
#else
  struct stat st;

  if ((follow ? stat(path, &st) : lstat(path, &st)) != 0) {
    return STRUM_PATH_NONE;
  }

  return S_ISDIR(st.st_mode) ? STRUM_PATH_DIR : STRUM_PATH_FILE;
#endif
}

static uint8_t strum_file_size(const char *path, uint64_t *size) {
  assert(path);
  assert(size);

#ifdef _WIN32
  WIN32_FILE_ATTRIBUTE_DATA data;

  if (!GetFileAttributesExA(path, GetFileExInfoStandard, &data)) {
    DWORD error = GetLastError();
    errno       = (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) ? ENOENT : EACCES;
    return 0;
  }

  *size = ((uint64_t)data.nFileSizeHigh << 32) | data.nFileSizeLow;
  return 1;
#else
  struct stat st;

  if (stat(path, &st) != 0) {
    return 0;
  }

  *size = (uint64_t)st.st_size;
  return 1;
#endif
}

static int32_t strum_make_dir(const char *path) {
#ifdef _WIN32
  return _mkdir(path);
#else
  return mkdir(path, 0755);
#endif
}

static int32_t strum_remove_dir(const char *path) {
#ifdef _WIN32
  return _rmdir(path);
#else
  return rmdir(path);
#endif
}

// NOTE: a file or a symlink. On Windows a symlink to a directory only goes
// away with _rmdir.
static int32_t strum_remove_file(const char *path) {
#ifdef _WIN32
  return remove(path) == 0 ? 0 : _rmdir(path);
#else
  return unlink(path);
#endif
}

// NOTE: on POSIX fails like realpath(); on Windows the path does not have to
// exist and symlinks are not resolved.
static uint8_t strum_full_path(const char *path, char *out, size_t out_cap) {
#ifdef _WIN32
  return _fullpath(out, path, out_cap) != NULL;
#else
  char resolved[PATH_MAX];

  if (!realpath(path, resolved)) {
    return 0;
  }

  if (strlen(resolved) >= out_cap) {
    errno = ENAMETOOLONG;
    return 0;
  }

  strcpy(out, resolved);
  return 1;
#endif
}

typedef struct StrumDir {
#ifdef _WIN32
  HANDLE           handle;
  WIN32_FIND_DATAA data;
  uint8_t          has_entry;
  char             name[MAX_PATH];
#else
  DIR *dir;
#endif
} StrumDir;

static uint8_t strum_dir_open(StrumDir *dir, const char *path) {
  assert(dir);
  assert(path);

#ifdef _WIN32
  char pattern[PATH_MAX];

  if (snprintf(pattern, sizeof(pattern), "%s\\*", path) >= (int)sizeof(pattern)) {
    errno = ENAMETOOLONG;
    return 0;
  }

  dir->handle = FindFirstFileA(pattern, &dir->data);

  if (dir->handle == INVALID_HANDLE_VALUE) {
    DWORD error = GetLastError();
    errno       = (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) ? ENOENT : EACCES;
    return 0;
  }

  dir->has_entry = 1;
  return 1;
#else
  dir->dir = opendir(path);
  return dir->dir != NULL;
#endif
}

// NOTE: the next name in the directory, without "." and "..", or NULL at the end.
static const char *strum_dir_next(StrumDir *dir) {
  assert(dir);

  for (;;) {
#ifdef _WIN32
    if (!dir->has_entry) {
      return NULL;
    }

    const char *name = dir->name;
    snprintf(dir->name, sizeof(dir->name), "%s", dir->data.cFileName);
    dir->has_entry = FindNextFileA(dir->handle, &dir->data) ? 1 : 0;
#else
    struct dirent *entry = readdir(dir->dir);

    if (!entry) {
      return NULL;
    }

    const char *name = entry->d_name;
#endif

    if (strcmp(name, ".") != 0 && strcmp(name, "..") != 0) {
      return name;
    }
  }
}

static void strum_dir_close(StrumDir *dir) {
  assert(dir);

#ifdef _WIN32
  FindClose(dir->handle);
#else
  closedir(dir->dir);
#endif
}

static void strum_rm_rf(const char *path) {
  LOGCIE_TRACE("strum_rm_rf(\"%s\")", path);

  assert(path);

  StrumPathKind kind = strum_path_kind(path, 0);

  if (kind == STRUM_PATH_NONE) {
    return;
  }

  if (kind != STRUM_PATH_DIR) {
    if (strum_remove_file(path) != 0) {
      LOGCIE_WARN("Could not remove '%s': %s", path, strerror(errno));
    }

    return;
  }

  StrumDir dir;

  if (strum_dir_open(&dir, path)) {
    const char *name;

    while ((name = strum_dir_next(&dir)) != NULL) {
      char child[PATH_MAX];

      if (strum_join_path(path, name, child, sizeof(child))) {
        strum_rm_rf(child);
      }
    }

    strum_dir_close(&dir);
  }

  if (strum_remove_dir(path) != 0) {
    LOGCIE_WARN("Could not remove directory '%s': %s", path, strerror(errno));
  }
}

// ============================================================================
// Scalar scanning
// ============================================================================
//
// NOTE: scan_* consume a prefix and report where they stopped; parse_*_field
// require the value to be the entire remainder of the line.

static const char *tspec_skip_ws(const char *s) {
  assert(s);

  while (*s == ' ' || *s == '\t') {
    s++;
  }

  return s;
}

static uint8_t tspec_scan_int(const char *s, int32_t *out, const char **end_out) {
  assert(s);
  assert(out);

  char *end  = NULL;
  errno      = 0;
  long value = strtol(s, &end, 10);

  if (end == s || errno == ERANGE || value < INT32_MIN || value > INT32_MAX) {
    return 0;
  }

  *out = (int32_t)value;

  if (end_out) {
    *end_out = end;
  }

  return 1;
}

static uint8_t tspec_scan_size(const char *s, size_t *out, const char **end_out) {
  assert(s);
  assert(out);

  char *end  = NULL;
  errno      = 0;
  long value = strtol(s, &end, 10);

  if (end == s || errno == ERANGE || value < 0) {
    return 0;
  }

  *out = (size_t)value;

  if (end_out) {
    *end_out = end;
  }

  return 1;
}

static uint8_t tspec_parse_int_field(const char *s, int32_t *out) {
  const char *end = NULL;

  if (!tspec_scan_int(s, out, &end) || *end != '\0') {
    return 0;
  }

  return 1;
}

static uint8_t tspec_parse_size_field(const char *s, size_t *out) {
  const char *end = NULL;

  if (!tspec_scan_size(s, out, &end) || *end != '\0') {
    return 0;
  }

  return 1;
}

static uint8_t tspec_scan_sized_inline(const char *line, char *out, size_t out_cap, size_t *size_out, const char **rest_out) {
  assert(line);
  assert(out);
  assert(out_cap > 0);

  size_t      size = 0;
  const char *end  = NULL;

  if (!tspec_scan_size(line, &size, &end)) {
    LOGCIE_ERROR("Malformed sized field: expected a byte count");
    return 0;
  }

  if (*end != ' ') {
    LOGCIE_ERROR("Malformed sized field: expected a space after the byte count");
    return 0;
  }

  const char *data = end + 1;

  if (size + 1 > out_cap) {
    LOGCIE_ERROR("Sized field of %zu bytes exceeds capacity of %zu", size, out_cap - 1);
    return 0;
  }

  if (strlen(data) < size) {
    LOGCIE_ERROR("Sized field declares %zu bytes but the line holds %zu", size, strlen(data));
    return 0;
  }

  memcpy(out, data, size);
  out[size] = '\0';

  if (size_out) {
    *size_out = size;
  }

  if (rest_out) {
    *rest_out = data + size;
  }

  return 1;
}

// ============================================================================
// Reader
// ============================================================================

static uint8_t tspec_reader_open(TspecReader *reader, const char *path) {
  LOGCIE_TRACE("tspec_reader_open(%p, \"%s\")", (void *)reader, path);

  assert(reader);
  assert(path);

  memset(reader, 0, sizeof(*reader));

  reader->path = path;
  reader->file = fopen(path, "rb");

  if (!reader->file) {
    LOGCIE_ERROR("Failed to open '%s': %s", path, strerror(errno));
    return 0;
  }

  return 1;
}

static void tspec_reader_close(TspecReader *reader) {
  LOGCIE_TRACE("tspec_reader_close(%p)", (void *)reader);

  assert(reader);

  if (reader->file) {
    fclose(reader->file);
    reader->file = NULL;
  }
}

static const char *tspec_reader_next_line(TspecReader *reader) {
  LOGCIE_TRACE("tspec_reader_next_line(%p)", (void *)reader);

  assert(reader);
  assert(reader->file);

  if (!fgets(reader->line, sizeof(reader->line), reader->file)) {
    return NULL;
  }

  reader->line_number++;
  size_t len = strlen(reader->line);

  if (len > 0 && reader->line[len - 1] == '\n') {
    // NOTE: len can legitimately be 1 here (a blank line, which the format
    // explicitly allows). len - 2 must not be evaluated unless len >= 2,
    // otherwise this underflows (len is size_t) and reads out of bounds.
    if (len >= 2 && reader->line[len - 2] == '\r') {
      LOGCIE_ERROR("%s:%u: CRLF line endings are not allowed", reader->path, reader->line_number);
      reader->failed = 1;
      return NULL;
    }

    reader->line[len - 1] = '\0';
    return reader->line;
  }

  // NOTE: a missing newline is either the last line of the file or a control
  // line longer than the buffer. Left alone, the second case silently splits
  // into two bogus lines instead of erroring.
  if (!feof(reader->file)) {
    LOGCIE_ERROR("%s:%u: Control line exceeds %d bytes", reader->path, reader->line_number, TSPEC_MAX_LINE_SIZE - 1);
    reader->failed = 1;
    return NULL;
  }

  return reader->line;
}

// NOTE: this is the only path that consumes blob content, which is why one
// pass over the file is enough and a scanning pre-pass is not: nothing that
// skips payloads can tell blob content apart from directives.
static uint8_t tspec_reader_read_payload(TspecReader *reader, size_t size, uint8_t *out, size_t out_cap, size_t *size_out) {
  LOGCIE_TRACE("tspec_reader_read_payload(%p, %zu, %p, %zu, %p)", (void *)reader, size, (void *)out, out_cap, (void *)size_out);

  assert(reader);
  assert(reader->file);
  assert(out);

  if (size + 1 > out_cap) {
    LOGCIE_ERROR("%s:%u: Payload of %zu bytes exceeds capacity of %zu", reader->path, reader->line_number, size, out_cap - 1);
    STRUM_NOTE("raise TSPEC_MAX_BLOB_SIZE if a test legitimately needs a payload this large.");
    return 0;
  }

  if (fread(out, 1, size, reader->file) != size) {
    LOGCIE_ERROR("%s:%u: Payload is short: %s", reader->path, reader->line_number, feof(reader->file) ? "unexpected end of file" : strerror(errno));
    return 0;
  }

  out[size] = '\0';

  if (size_out) {
    *size_out = size;
  }

  int32_t c = fgetc(reader->file);

  if (c != '\n') {
    LOGCIE_ERROR("%s:%u: Payload of %zu bytes is not terminated by a newline", reader->path, reader->line_number, size);

    if (c == EOF) {
      STRUM_NOTE("the file ends before the payload's terminating newline.");
    } else if (c == ':' && size > 0) {
      STRUM_NOTE("the next byte begins a directive, so the declared size is one too many and swallowed the terminating newline. Try %zu.", size - 1);
    } else {
      STRUM_NOTE("the declared size is probably too small. If the content ends with a newline, count it and leave a blank line after the payload.");
    }

    return 0;
  }

  // NOTE: the payload consumed a line's worth of file without going through
  // tspec_reader_next_line, so the counter has to be advanced by hand.
  reader->line_number++;

  LOGCIE_DEBUG("Read payload (%zu bytes): '%s'", size, out);
  return 1;
}

static uint8_t tspec_reader_read_blob_field(TspecReader *reader, const char *rest, TspecBlob *out) {
  LOGCIE_TRACE("tspec_reader_read_blob_field(%p, \"%s\", %p)", (void *)reader, rest, (void *)out);

  assert(reader);
  assert(rest);
  assert(out);

  size_t size = 0;

  if (!tspec_parse_size_field(rest, &size)) {
    LOGCIE_ERROR("%s:%u: Invalid blob size '%s'", reader->path, reader->line_number, rest);
    return 0;
  }

  return tspec_reader_read_payload(reader, size, out->data, sizeof(out->data), &out->size);
}

// ============================================================================
// Directive matching
// ============================================================================

// NOTE: a tag can never shadow a longer tag, because the character after it
// must be a space: ":file_contains ..." cannot be read as ":file". Table order
// therefore carries no meaning.
// NOTE: `at` is the platform name after "@" (spec 12.3), not terminated, and
// `at_len` is 0 when there is none.
static const char *tspec_match_tag(const char *line, const char *tag, const char **at, size_t *at_len) {
  assert(line);
  assert(tag);
  assert(at);
  assert(at_len);

  if (*line != ':') {
    return NULL;
  }

  line++;
  size_t tag_len = strlen(tag);

  if (strncmp(line, tag, tag_len) != 0) {
    return NULL;
  }

  line += tag_len;
  *at_len = 0;

  if (*line == '@') {
    *at     = line + 1;
    *at_len = strcspn(*at, " ");
    line    = *at + *at_len;
  }

  if (*line != ' ') {
    return NULL;
  }

  return line + 1;
}

static const TspecDirectiveDef *tspec_match_directive(const char *line, const char **rest_out, const char **at, size_t *at_len) {
  assert(line);
  assert(rest_out);

  for (size_t i = 0; i < sizeof(tspec_directives) / sizeof(tspec_directives[0]); i++) {
    const char *rest = tspec_match_tag(line, tspec_directives[i].tag, at, at_len);

    if (rest) {
      *rest_out = rest;
      return &tspec_directives[i];
    }
  }

  return NULL;
}

// ============================================================================
// Command assembly
// ============================================================================

static TspecAssertion *tspec_cmd_add_assertion(TspecCommand *cmd, TspecAssertionType type, uint32_t line) {
  assert(cmd);

  if (cmd->assertion_count >= TSPEC_MAX_ASSERTIONS) {
    LOGCIE_ERROR("Too many assertions in command '%s' (max %d)", cmd->name, TSPEC_MAX_ASSERTIONS);
    return NULL;
  }

  TspecAssertion *assertion = &cmd->assertions[cmd->assertion_count++];

  memset(assertion, 0, sizeof(*assertion));
  assertion->type = type;
  assertion->line = line;

  return assertion;
}

// NOTE: spec 6.3. A "\r" or NUL in text content could never match: "\r\n" in
// the output is compared as "\n", and text is for output that is text.
static uint8_t tspec_check_text(const TspecReader *reader, uint32_t line, const TspecBlob *blob) {
  assert(reader);
  assert(blob);

  if (memchr(blob->data, '\r', blob->size) || memchr(blob->data, '\0', blob->size)) {
    LOGCIE_ERROR("%s:%u: Text cannot hold a carriage return or a NUL byte", reader->path, line);
    STRUM_NOTE("use :blob to match those bytes exactly.");
    return 0;
  }

  return 1;
}

static uint8_t tspec_parse_blob_assertion(TspecReader *reader, TspecCommand *cmd, const char *rest, TspecAssertionType type, uint8_t text) {
  LOGCIE_TRACE("tspec_parse_blob_assertion(%p, %p, \"%s\", %d, %u)", (void *)reader, (void *)cmd, rest, type, text);

  STRUM_ASSERT_ALL_CASES(TspecAssertionType_Count, 8);

  assert(reader);
  assert(cmd);
  assert(rest);
  assert(type >= TSPEC_ASSERT_STDOUT && type <= TSPEC_ASSERT_STDERR_CONTAINS);

  TspecAssertion *assertion = tspec_cmd_add_assertion(cmd, type, reader->line_number);

  if (!assertion) {
    return 0;
  }

  if (!tspec_reader_read_blob_field(reader, rest, &assertion->value.as_blob)) {
    LOGCIE_ERROR("%s:%u: Failed reading blob assertion", reader->path, reader->line_number);
    cmd->assertion_count--;
    return 0;
  }

  assertion->text = text;

  if (text && !tspec_check_text(reader, assertion->line, &assertion->value.as_blob)) {
    cmd->assertion_count--;
    return 0;
  }

  return 1;
}

static uint8_t tspec_parse_file_assertion(TspecReader *reader, TspecCommand *cmd, const TspecDirectiveDef *def, const char *rest, TspecAssertionType type) {
  LOGCIE_TRACE("tspec_parse_file_assertion(%p, %p, \"%s\", \"%s\", %d)", (void *)reader, (void *)cmd, def->tag, rest, type);

  STRUM_ASSERT_ALL_CASES(TspecAssertionType_Count, 8);

  assert(reader);
  assert(cmd);
  assert(def);
  assert(rest);
  assert(type == TSPEC_ASSERT_FILE || type == TSPEC_ASSERT_FILE_CONTAINS || type == TSPEC_ASSERT_FILE_MISSING);

  TspecAssertion *assertion = tspec_cmd_add_assertion(cmd, type, reader->line_number);

  if (!assertion) {
    return 0;
  }

  TspecFile *file = &assertion->value.as_file;

  if (!tspec_scan_sized_inline(rest, file->path, sizeof(file->path), &file->path_len, &rest)) {
    LOGCIE_ERROR("%s:%u: Malformed file assertion", reader->path, reader->line_number);
    cmd->assertion_count--;
    return 0;
  }

  LOGCIE_DEBUG("Parsed file path: '%s' (%zu bytes)", file->path, file->path_len);

  if (type != TSPEC_ASSERT_FILE_CONTAINS) {
    return 1;
  }

  if (*rest != ' ') {
    LOGCIE_ERROR("%s:%u: %s is missing its content size", reader->path, reader->line_number, def->tag);
    cmd->assertion_count--;
    return 0;
  }

  rest++;
  size_t content_size = 0;

  if (!tspec_parse_size_field(rest, &content_size)) {
    LOGCIE_ERROR("%s:%u: Invalid content size '%s' for %s", reader->path, reader->line_number, rest, def->tag);
    cmd->assertion_count--;
    return 0;
  }

  if (!tspec_reader_read_payload(reader, content_size, file->content.data, sizeof(file->content.data), &file->content.size)) {
    LOGCIE_ERROR("%s:%u: Failed reading %s content", reader->path, reader->line_number, def->tag);
    cmd->assertion_count--;
    return 0;
  }

  assertion->text = def->text;

  if (assertion->text && !tspec_check_text(reader, assertion->line, &file->content)) {
    cmd->assertion_count--;
    return 0;
  }

  return 1;
}

static uint8_t tspec_parse_command_field(TspecReader *reader, TspecCommand *cmd, const TspecDirectiveDef *def, const char *rest) {
  LOGCIE_TRACE("tspec_parse_command_field(%p, %p, \"%s\", \"%s\")", (void *)reader, (void *)cmd, def->tag, rest);

  STRUM_ASSERT_ALL_CASES(TspecDirectiveId_Count, 17);

  assert(reader);
  assert(cmd);
  assert(def);
  assert(rest);

  switch (def->id) {
    case TSPEC_DIR_EXECUTABLE: {
      if (cmd->executable.size > 0) {
        // NOTE: section 9.1 says the last occurrence wins, so this is legal.
        LOGCIE_WARN("%s:%u: Command '%s' declares more than one executable, using the last", reader->path, reader->line_number, cmd->name);
      }

      return tspec_reader_read_blob_field(reader, rest, &cmd->executable);
    }

    case TSPEC_DIR_ARGS: {
      return tspec_reader_read_blob_field(reader, rest, &cmd->args);
    }

    case TSPEC_DIR_TIMEOUT_MS: {
      if (!tspec_parse_int_field(rest, &cmd->timeout_ms)) {
        LOGCIE_ERROR("%s:%u: Invalid timeout_ms '%s'", reader->path, reader->line_number, rest);
        return 0;
      }

      cmd->timeout_line = reader->line_number;
      LOGCIE_VERBOSE("Timeout for '%s' set to %dms", cmd->name, cmd->timeout_ms);
      return 1;
    }

    case TSPEC_DIR_RETURN: {
      TspecAssertion *assertion = tspec_cmd_add_assertion(cmd, TSPEC_ASSERT_RETURN, reader->line_number);

      if (!assertion) {
        return 0;
      }

      if (!tspec_parse_int_field(rest, &assertion->value.as_int)) {
        LOGCIE_ERROR("%s:%u: Invalid return value '%s'", reader->path, reader->line_number, rest);
        cmd->assertion_count--;
        return 0;
      }

      return 1;
    }

    case TSPEC_DIR_STDIN: {
      LOGCIE_ERROR("%s:%u: stdin is reserved by the format and not supported", reader->path, reader->line_number);
      return 0;
    }

    case TSPEC_DIR_STDOUT:          return tspec_parse_blob_assertion(reader, cmd, rest, TSPEC_ASSERT_STDOUT, def->text);
    case TSPEC_DIR_STDERR:          return tspec_parse_blob_assertion(reader, cmd, rest, TSPEC_ASSERT_STDERR, def->text);
    case TSPEC_DIR_STDOUT_CONTAINS: return tspec_parse_blob_assertion(reader, cmd, rest, TSPEC_ASSERT_STDOUT_CONTAINS, def->text);
    case TSPEC_DIR_STDERR_CONTAINS: return tspec_parse_blob_assertion(reader, cmd, rest, TSPEC_ASSERT_STDERR_CONTAINS, def->text);

    case TSPEC_DIR_FILE:            return tspec_parse_file_assertion(reader, cmd, def, rest, TSPEC_ASSERT_FILE);
    case TSPEC_DIR_FILE_CONTAINS:   return tspec_parse_file_assertion(reader, cmd, def, rest, TSPEC_ASSERT_FILE_CONTAINS);
    case TSPEC_DIR_FILE_MISSING:    return tspec_parse_file_assertion(reader, cmd, def, rest, TSPEC_ASSERT_FILE_MISSING);

    case TSPEC_DIR_TEST:
    case TSPEC_DIR_COMMAND:
    case TSPEC_DIR_VERSION:
    case TSPEC_DIR_ONLY:
    case TSPEC_DIR_SKIP:
    case TspecDirectiveId_Count:
      break;
  }

  LOGCIE_ERROR("%s:%u: Directive is not valid inside a command", reader->path, reader->line_number);
  return 0;
}

// ============================================================================
// Process execution
// ============================================================================

#ifndef _WIN32
static void strum_set_nonblocking(int32_t fd) {
  LOGCIE_TRACE("strum_set_nonblocking(%d)", fd);

  assert(fd >= 0);

  int32_t flags = fcntl(fd, F_GETFL);

  if (flags == -1) {
    LOGCIE_WARN("fcntl(F_GETFL) failed: %s", strerror(errno));
    return;
  }

  if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) == -1) {
    LOGCIE_WARN("fcntl(F_SETFL) failed: %s", strerror(errno));
  }
}
#endif

static void strum_stream_init(TspecStream *stream, const char *name, const TspecCommand *cmd, TspecAssertionType exact_type, TspecAssertionType contains_type) {
  assert(stream);
  assert(name);
  assert(cmd);

  memset(stream, 0, sizeof(*stream));
  stream->name = name;

  for (size_t i = 0; i < cmd->assertion_count; i++) {
    const TspecAssertion *assertion = &cmd->assertions[i];

    if (assertion->type != exact_type && assertion->type != contains_type) {
      continue;
    }

    TspecMatcher *matcher = &stream->matchers[stream->matcher_count++];

    matcher->assertion = assertion;
    matcher->expected  = &assertion->value.as_blob;
    matcher->kind      = assertion->type == exact_type ? TSPEC_MATCH_EXACT : TSPEC_MATCH_CONTAINS;
    matcher->text      = assertion->text;

    if (matcher->text) {
      stream->has_text = 1;
    }

    if (matcher->kind != TSPEC_MATCH_CONTAINS) {
      continue;
    }

    // NOTE: an empty substring is contained in everything, including output
    // that never arrives, so it is settled before a single byte is read.
    if (matcher->expected->size == 0) {
      matcher->found = 1;
      continue;
    }

    TspecWindow *window = &stream->windows[matcher->text];

    if (matcher->expected->size - 1 > window->overlap) {
      window->overlap = matcher->expected->size - 1;
    }
  }
}

static const TspecMatcher *strum_stream_matcher(const TspecStream *stream, const TspecAssertion *assertion) {
  assert(stream);
  assert(assertion);

  for (size_t i = 0; i < stream->matcher_count; i++) {
    if (stream->matchers[i].assertion == assertion) {
      return &stream->matchers[i];
    }
  }

  return NULL;
}

static void strum_matcher_feed_exact(TspecMatcher *matcher, const uint8_t *data, size_t size) {
  assert(matcher);
  assert(data);

  if (matcher->diverged || matcher->excess) {
    return;
  }

  const TspecBlob *expected  = matcher->expected;
  size_t           remaining = expected->size - matcher->offset;
  size_t           compare   = size < remaining ? size : remaining;

  for (size_t i = 0; i < compare; i++) {
    if (data[i] != expected->data[matcher->offset + i]) {
      matcher->diverged    = 1;
      matcher->diverged_at = matcher->offset + i;
      return;
    }
  }

  matcher->offset += compare;

  if (size > compare) {
    matcher->excess = 1;
  }
}

static uint8_t strum_matcher_passed(const TspecMatcher *matcher) {
  assert(matcher);

  if (matcher->kind == TSPEC_MATCH_CONTAINS) {
    return matcher->found;
  }

  return !matcher->diverged && !matcher->excess && matcher->offset == matcher->expected->size;
}

// NOTE: feeds the matchers of one kind, :blob or :text, with output already in
// the form they compare.
static void strum_stream_match(TspecStream *stream, uint8_t text, const uint8_t *data, size_t size) {
  assert(stream);
  assert(data);
  assert(size <= STRUM_READ_CHUNK);

  TspecWindow *window    = &stream->windows[text];
  uint8_t      searching = 0;

  for (size_t i = 0; i < stream->matcher_count; i++) {
    TspecMatcher *matcher = &stream->matchers[i];

    if (matcher->text != text) {
      continue;
    }

    if (matcher->kind == TSPEC_MATCH_EXACT) {
      strum_matcher_feed_exact(matcher, data, size);
      continue;
    }

    if (!matcher->found) {
      searching = 1;
    }
  }

  if (!searching) {
    return;
  }

  memcpy(window->data + window->size, data, size);
  window->size += size;

  for (size_t i = 0; i < stream->matcher_count; i++) {
    TspecMatcher *matcher = &stream->matchers[i];

    if (matcher->text != text || matcher->kind != TSPEC_MATCH_CONTAINS || matcher->found) {
      continue;
    }

    if (strum_bytes_contain(window->data, window->size, matcher->expected->data, matcher->expected->size)) {
      matcher->found = 1;
    }
  }

  if (window->size > window->overlap) {
    memmove(window->data, window->data + window->size - window->overlap, window->overlap);
    window->size = window->overlap;
  }
}

static void strum_stream_match_text(TspecStream *stream, const uint8_t *data, size_t size) {
  stream->text_total += size;
  strum_stream_match(stream, 1, data, size);
}

// NOTE: every byte the command writes passes through here exactly once, which
// is what lets output of any size be matched against a bounded amount of memory.
static void strum_stream_feed(TspecStream *stream, const uint8_t *data, size_t size) {
  assert(stream);
  assert(data);
  assert(size <= STRUM_READ_CHUNK);

  stream->total += size;

  size_t room = STRUM_STREAM_HEAD_SIZE - stream->head_size;
  size_t copy = size < room ? size : room;

  if (copy > 0) {
    memcpy(stream->head + stream->head_size, data, copy);
    stream->head_size += copy;
    stream->head[stream->head_size] = '\0';
  }

  strum_stream_match(stream, 0, data, size);

  if (!stream->has_text || size == 0) {
    return;
  }

  // NOTE: a "\r" held from the last read is given on its own, so that the
  // rest of this one never grows past the size it came in at.
  if (stream->pending_cr && data[0] != '\n') {
    strum_stream_match_text(stream, (const uint8_t *)"\r", 1);
  }

  stream->pending_cr = 0;

  uint8_t text[STRUM_READ_CHUNK];
  size_t  text_size = 0;

  for (size_t i = 0; i < size; i++) {
    if (stream->pending_cr) {
      stream->pending_cr = 0;

      if (data[i] != '\n') {
        text[text_size++] = '\r';
      }
    }

    if (data[i] == '\r') {
      stream->pending_cr = 1;
      continue;
    }

    text[text_size++] = data[i];
  }

  strum_stream_match_text(stream, text, text_size);
}

// NOTE: the output has ended, so a held "\r" is not the start of a "\r\n".
static void strum_stream_finish(TspecStream *stream) {
  assert(stream);

  if (stream->pending_cr) {
    stream->pending_cr = 0;
    strum_stream_match_text(stream, (const uint8_t *)"\r", 1);
  }
}

// NOTE: reading continues past the point the buffer fills, discarding the
// excess, so the child never blocks on a full pipe while `total` keeps count.
//
// NOTE: no trace here despite the I/O -- this runs on every poll tick of every
// command, so tracing it would bury the run rather than describe it.
#ifndef _WIN32
static void strum_stream_drain(int32_t fd, TspecStream *stream) {
  assert(fd >= 0);
  assert(stream);

  uint8_t chunk[STRUM_READ_CHUNK];

  for (;;) {
    ssize_t n = read(fd, chunk, sizeof(chunk));

    if (n > 0) {
      strum_stream_feed(stream, chunk, (size_t)n);
      continue;
    }

    if (n == 0) {
      break;
    }

    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      break;
    }

    if (errno == EINTR) {
      continue;
    }

    LOGCIE_ERROR("%s read error: %s", stream->name, strerror(errno));
    break;
  }
}
#endif

// NOTE: splitting rules are section 9.1.2: spaces separate, double quotes
// group, "" inside a quoted argument is a literal quote, no other escapes.
static uint8_t strum_build_argv(const TspecCommand *cmd, char storage[][TSPEC_MAX_ARG_SIZE], char *argv[], size_t argv_cap) {
  assert(cmd);
  assert(storage);
  assert(argv);
  assert(argv_cap >= 2);

  const uint8_t *p   = cmd->args.data;
  const uint8_t *end = cmd->args.data + cmd->args.size;

  size_t argc  = 0;
  argv[argc++] = (char *)cmd->executable.data;

  while (p < end) {
    while (p < end && *p == ' ') {
      p++;
    }

    if (p == end) {
      break;
    }

    // NOTE: one slot for this token, one for the NULL execvp needs
    if (argc + 1 >= argv_cap) {
      LOGCIE_ERROR("Command '%s' has too many arguments (max %zu)", cmd->name, argv_cap - 2);
      return 0;
    }

    char   *out      = storage[argc - 1];
    char   *out_end  = out + TSPEC_MAX_ARG_SIZE - 1;
    uint8_t in_quote = 0;

    argv[argc++] = out;

    while (p < end) {
      if (*p == '"' && in_quote && p + 1 < end && p[1] == '"') {
        if (out >= out_end) {
          LOGCIE_ERROR("Argument in '%s' exceeds %d bytes", cmd->name, TSPEC_MAX_ARG_SIZE - 1);
          return 0;
        }

        *out++ = '"';
        p += 2;
        continue;
      }

      if (*p == '"') {
        in_quote = !in_quote;
        p++;
        continue;
      }

      if (!in_quote && *p == ' ') {
        p++;
        break;
      }

      if (out >= out_end) {
        LOGCIE_ERROR("Argument in '%s' exceeds %d bytes", cmd->name, TSPEC_MAX_ARG_SIZE - 1);
        return 0;
      }

      *out++ = (char)*p++;
    }

    if (in_quote) {
      LOGCIE_WARN("Command '%s' has an unterminated quote in its args", cmd->name);
    }

    *out = '\0';
  }

  argv[argc] = NULL;
  return 1;
}

#ifdef _WIN32
// Windows has no API that takes an argument vector. CreateProcess takes a
// single string and the child splits it again, so the vector strum built has
// to be written back out in a form that splits into the same elements.
//
// The tspec escape is not the Windows one. A literal quote is written "" in an
// args field and strum_build_argv has already turned it back into a bare ",
// so it goes out as \" here. A backslash run immediately before a quote is
// doubled for the same reason: without that, the backslash would escape the
// quote instead of standing for itself.
//
// _spawnv is not usable for this. It joins the vector with spaces and quotes
// nothing, so any argument containing a space silently becomes two.
static uint8_t strum_build_command_line(char *const argv[], char *out, size_t cap) {
  size_t len = 0;

#define PUT(ch)              \
  do {                       \
    if (len + 1 >= cap) {    \
      return 0;              \
    }                        \
    out[len++] = (char)(ch); \
  } while (0)

  for (size_t i = 0; argv[i]; i++) {
    if (i > 0) {
      PUT(' ');
    }

    const char *arg = argv[i];

    // An argument only needs quoting if it would otherwise split, or if it
    // would vanish. Everything else goes out as written, which keeps the
    // common command line readable in a log.
    uint8_t quote = (arg[0] == '\0' || strpbrk(arg, " \t\"") != NULL);

    if (quote) {
      PUT('"');
    }

    size_t slashes = 0;

    for (const char *p = arg; *p; p++) {
      if (*p == '\\') {
        slashes++;
        PUT('\\');
        continue;
      }

      if (*p == '"') {
        // The run of backslashes before a quote would escape it, so each one
        // is doubled and the quote itself is escaped.
        for (size_t n = 0; n < slashes; n++) {
          PUT('\\');
        }

        PUT('\\');
        PUT('"');
        slashes = 0;
        continue;
      }

      slashes = 0;
      PUT(*p);
    }

    if (quote) {
      // A trailing backslash run would escape the closing quote.
      for (size_t n = 0; n < slashes; n++) {
        PUT('\\');
      }

      PUT('"');
    }
  }

  if (len >= cap) {
    return 0;
  }

  out[len] = '\0';
  return 1;

#undef PUT
}
#endif  // _WIN32

#ifdef _WIN32
// NOTE: pipe buffer per stream. The child blocks once it is full, until the
// loop below reads it, so it is generous.
#define STRUM_PIPE_SIZE (64 * 1024)

// NOTE: the result carries an errno, like on POSIX, so the reporting is shared.
static int32_t strum_errno_from_win32(DWORD error) {
  switch (error) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_DIRECTORY:      return ENOENT;
    case ERROR_ACCESS_DENIED:  return EACCES;
    case ERROR_BAD_EXE_FORMAT: return ENOEXEC;
    default:                   return EINVAL;
  }
}

// NOTE: execvp after chdir resolves a name with a slash against the test
// directory and searches PATH otherwise, and so does this. CreateProcess must
// not search itself: it looks in System32 before PATH, so "bash" would be
// WSL's launcher instead of the bash on PATH. ".exe" is tried when the name as
// written does not exist (spec 9.1.1). Returns 0 when nothing was found.
static uint8_t strum_resolve_executable(const char *name, const char *base_dir, char *out, size_t out_cap) {
  assert(name);
  assert(base_dir);
  assert(out);

  if (strpbrk(name, "/\\")) {
    uint8_t absolute = name[0] == '/' || name[0] == '\\' || (name[0] != '\0' && name[1] == ':');

    if (absolute) {
      snprintf(out, out_cap, "%s", name);
    } else if (!strum_join_path(base_dir, name, out, out_cap)) {
      return 0;
    }

    if (strum_path_kind(out, 1) == STRUM_PATH_NONE && strlen(out) + 4 < out_cap) {
      strcat(out, ".exe");

      if (strum_path_kind(out, 1) == STRUM_PATH_NONE) {
        out[strlen(out) - 4] = '\0';
      }
    }

    return 1;
  }

  const char *path = getenv("PATH");

  while (path && *path) {
    size_t len = strcspn(path, ";");

    if (len > 0) {
      char        dir[PATH_MAX];
      const char *suffixes[] = {"", ".exe"};

      snprintf(dir, sizeof(dir), "%.*s", (int)len, path);

      for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); i++) {
        if (snprintf(out, out_cap, "%s\\%s%s", dir, name, suffixes[i]) < (int)out_cap && strum_path_kind(out, 1) == STRUM_PATH_FILE) {
          return 1;
        }
      }
    }

    path += len + (path[len] == ';');
  }

  return 0;
}

// NOTE: reads only what is already waiting, so it never blocks. Returns
// whether anything was read.
static uint8_t strum_pipe_drain(HANDLE pipe, TspecStream *stream) {
  assert(stream);

  uint8_t chunk[STRUM_READ_CHUNK];
  uint8_t got = 0;

  for (;;) {
    DWORD available = 0;

    if (!PeekNamedPipe(pipe, NULL, 0, NULL, &available, NULL) || available == 0) {
      return got;
    }

    DWORD n = 0;

    if (!ReadFile(pipe, chunk, available < sizeof(chunk) ? available : (DWORD)sizeof(chunk), &n, NULL) || n == 0) {
      return got;
    }

    strum_stream_feed(stream, chunk, n);
    got = 1;
  }
}

typedef struct StrumWinProcess {
  HANDLE out_read;
  HANDLE out_write;
  HANDLE err_read;
  HANDLE err_write;
  HANDLE null_in;
  HANDLE job;
  HANDLE process;
} StrumWinProcess;

static void strum_close_handle(HANDLE *handle) {
  if (*handle != NULL && *handle != INVALID_HANDLE_VALUE) {
    CloseHandle(*handle);
  }

  *handle = NULL;
}

static void strum_win_process_close(StrumWinProcess *p) {
  strum_close_handle(&p->out_read);
  strum_close_handle(&p->out_write);
  strum_close_handle(&p->err_read);
  strum_close_handle(&p->err_write);
  strum_close_handle(&p->null_in);
  strum_close_handle(&p->process);
  strum_close_handle(&p->job);
}

static void strum_report_start_failure(const TspecCommand *cmd, const char *base_dir, TspecExecResult *result, StrumChildStage stage, DWORD error) {
  result->start_failure.stage = stage;
  result->start_failure.error = strum_errno_from_win32(error);

  const char *what = stage == STRUM_CHILD_CHDIR ? "enter the test directory" : stage == STRUM_CHILD_STDIN ? "open NUL for stdin"
                                                                                                          : "execute";

  LOGCIE_ERROR("Command '%s' could not %s: %s (error %lu)", cmd->name, what, strerror(result->start_failure.error), (unsigned long)error);

  if (stage == STRUM_CHILD_EXEC) {
    LOGCIE_ERROR("  executable: '%s'", cmd->executable.data);

    if (strpbrk((const char *)cmd->executable.data, "/\\")) {
      STRUM_NOTE("that name contains a '/', so it is resolved relative to '%s', not against PATH.", base_dir);
    } else {
      STRUM_NOTE("that name has no '/', so it is looked up on PATH rather than in the test directory.");
    }
  }
}

static uint8_t strum_execute_command(const TspecCommand *cmd, const char *base_dir, TspecExecResult *result) {
  LOGCIE_TRACE("strum_execute_command(%p, \"%s\", %p)", (void *)cmd, base_dir, (void *)result);

  assert(cmd);
  assert(base_dir);
  assert(result);

  result->return_code         = 0;
  result->timed_out           = 0;
  result->start_failure.stage = STRUM_CHILD_OK;
  result->start_failure.error = 0;

  strum_stream_init(&result->out, "stdout", cmd, TSPEC_ASSERT_STDOUT, TSPEC_ASSERT_STDOUT_CONTAINS);
  strum_stream_init(&result->err, "stderr", cmd, TSPEC_ASSERT_STDERR, TSPEC_ASSERT_STDERR_CONTAINS);

  LOGCIE_VERBOSE("Executing: '%s%s%s'", cmd->executable.data, cmd->args.size > 0 ? " " : "", cmd->args.data);

  char *argv[TSPEC_MAX_ARGV];
  char  argv_storage[TSPEC_MAX_ARGV][TSPEC_MAX_ARG_SIZE];

  if (!strum_build_argv(cmd, argv_storage, argv, TSPEC_MAX_ARGV)) {
    return 0;
  }

  for (size_t i = 0; argv[i] != NULL; i++) {
    LOGCIE_DEBUG("argv[%zu]: '%s'", i, argv[i]);
  }

  // NOTE: CreateProcess's own limit is 32767 characters.
  char command_line[32768];

  if (!strum_build_command_line(argv, command_line, sizeof(command_line))) {
    LOGCIE_ERROR("Command line for '%s' is longer than Windows allows", cmd->name);
    return 0;
  }

  LOGCIE_DEBUG("Command line: '%s'", command_line);

  char application[PATH_MAX];

  if (!strum_resolve_executable(argv[0], base_dir, application, sizeof(application))) {
    strum_report_start_failure(cmd, base_dir, result, STRUM_CHILD_EXEC, ERROR_FILE_NOT_FOUND);
    return 1;
  }

  LOGCIE_DEBUG("Executable: '%s'", application);

  StrumWinProcess     p       = {0};
  SECURITY_ATTRIBUTES inherit = {sizeof(inherit), NULL, TRUE};

  if (!CreatePipe(&p.out_read, &p.out_write, &inherit, STRUM_PIPE_SIZE) || !CreatePipe(&p.err_read, &p.err_write, &inherit, STRUM_PIPE_SIZE)) {
    LOGCIE_ERROR("CreatePipe failed for '%s' (error %lu)", cmd->name, (unsigned long)GetLastError());
    strum_win_process_close(&p);
    return 0;
  }

  // NOTE: only the write ends belong to the child. An inherited read end would
  // be one more holder of the pipe, so it would never report that it is empty.
  SetHandleInformation(p.out_read, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(p.err_read, HANDLE_FLAG_INHERIT, 0);

  // The format reserves :blob stdin but does not define it yet, so a command
  // has no stdin. Without this the child inherits the runner's stdin and
  // anything that reads it hangs forever unless the author remembered a timeout.
  p.null_in = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, NULL);

  if (p.null_in == INVALID_HANDLE_VALUE) {
    strum_report_start_failure(cmd, base_dir, result, STRUM_CHILD_STDIN, GetLastError());
    strum_win_process_close(&p);
    return 1;
  }

  // NOTE: a job holds the whole tree, so a timeout kills grandchildren too,
  // like kill(-pid) does. Closing the last handle to it kills them as well, so
  // nothing outlives strum.
  p.job = CreateJobObjectA(NULL, NULL);

  if (p.job) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits;
    memset(&limits, 0, sizeof(limits));
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;

    if (!SetInformationJobObject(p.job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
      LOGCIE_WARN("Could not configure a job object for '%s' (error %lu)", cmd->name, (unsigned long)GetLastError());
    }
  } else {
    LOGCIE_WARN("Could not create a job object for '%s' (error %lu), a timeout only kills the command itself", cmd->name, (unsigned long)GetLastError());
  }

  STARTUPINFOA startup;
  memset(&startup, 0, sizeof(startup));
  startup.cb         = sizeof(startup);
  startup.dwFlags    = STARTF_USESTDHANDLES;
  startup.hStdInput  = p.null_in;
  startup.hStdOutput = p.out_write;
  startup.hStdError  = p.err_write;

  PROCESS_INFORMATION info;
  memset(&info, 0, sizeof(info));

  // NOTE: suspended until it is in the job, so it cannot start anything that
  // escapes it. The working directory is passed in, never set on strum itself.
  if (!CreateProcessA(application, command_line, NULL, NULL, TRUE, CREATE_SUSPENDED, NULL, base_dir, &startup, &info)) {
    DWORD error = GetLastError();
    strum_report_start_failure(cmd, base_dir, result, error == ERROR_DIRECTORY ? STRUM_CHILD_CHDIR : STRUM_CHILD_EXEC, error);
    strum_win_process_close(&p);
    return 1;
  }

  p.process = info.hProcess;

  if (p.job && !AssignProcessToJobObject(p.job, p.process)) {
    LOGCIE_WARN("Could not put '%s' in a job object (error %lu), a timeout only kills the command itself", cmd->name, (unsigned long)GetLastError());
    strum_close_handle(&p.job);
  }

  ResumeThread(info.hThread);
  CloseHandle(info.hThread);

  // NOTE: the child has its own copies now. Ours would keep the pipes open.
  strum_close_handle(&p.out_write);
  strum_close_handle(&p.err_write);
  strum_close_handle(&p.null_in);

  uint64_t start_ms = strum_time_ms();

  if (cmd->timeout_ms > 0) {
    LOGCIE_DEBUG("Waiting up to %dms for '%s'", cmd->timeout_ms, cmd->name);
  }

  for (;;) {
    DWORD wait_ms = 20;

    if (cmd->timeout_ms > 0) {
      uint64_t elapsed_ms = strum_time_ms() - start_ms;

      if (elapsed_ms >= (uint64_t)cmd->timeout_ms) {
        LOGCIE_WARN("'%s' timed out after %llums", cmd->name, (unsigned long long)elapsed_ms);

        if (p.job) {
          TerminateJobObject(p.job, 1);
        } else {
          TerminateProcess(p.process, 1);
        }

        WaitForSingleObject(p.process, INFINITE);
        result->timed_out = 1;
        break;
      }

      uint64_t remaining_ms = (uint64_t)cmd->timeout_ms - elapsed_ms;

      if (remaining_ms < (uint64_t)wait_ms) {
        wait_ms = (DWORD)remaining_ms;
      }
    }

    uint8_t got = strum_pipe_drain(p.out_read, &result->out);
    got         = strum_pipe_drain(p.err_read, &result->err) || got;

    // NOTE: no pause while output is flowing, so a full pipe never waits on us.
    DWORD waited = WaitForSingleObject(p.process, got ? 0 : wait_ms);

    if (waited == WAIT_OBJECT_0) {
      break;
    }

    if (waited == WAIT_FAILED) {
      LOGCIE_ERROR("Waiting for '%s' failed (error %lu)", cmd->name, (unsigned long)GetLastError());
      strum_win_process_close(&p);
      return 0;
    }
  }

  strum_pipe_drain(p.out_read, &result->out);
  strum_pipe_drain(p.err_read, &result->err);

  DWORD code = 0;

  if (!GetExitCodeProcess(p.process, &code)) {
    LOGCIE_ERROR("Could not get the exit code of '%s' (error %lu)", cmd->name, (unsigned long)GetLastError());
    code = (DWORD)-1;
  }

  result->return_code = (int32_t)code;

  if (!result->timed_out) {
    LOGCIE_VERBOSE("'%s' exited with code %d", cmd->name, result->return_code);
  }

  LOGCIE_DEBUG("stdout (%zu bytes): '%s'", result->out.total, result->out.head);
  LOGCIE_DEBUG("stderr (%zu bytes): '%s'", result->err.total, result->err.head);

  strum_win_process_close(&p);
  return 1;
}
#else
// NOTE: runs in the forked child, between fork and exec. write() is
// async-signal-safe; logging from here is not, which is why the parent does
// the reporting.
static void strum_child_abort(int32_t report_fd, StrumChildStage stage) {
  StrumChildReport report;

  report.stage = (int32_t)stage;
  report.error = errno;

  ssize_t written = write(report_fd, &report, sizeof(report));
  (void)written;

  _exit(127);
}

static const char *strum_child_stage_name(int32_t stage) {
  switch (stage) {
    case STRUM_CHILD_CHDIR: return "enter the test directory";
    case STRUM_CHILD_STDIN: return "open /dev/null for stdin";
    case STRUM_CHILD_EXEC:  return "execute";
    default:                return "start";
  }
}

static uint8_t strum_execute_command(const TspecCommand *cmd, const char *base_dir, TspecExecResult *result) {
  LOGCIE_TRACE("strum_execute_command(%p, \"%s\", %p)", (void *)cmd, base_dir, (void *)result);

  assert(cmd);
  assert(base_dir);
  assert(result);

  result->return_code         = 0;
  result->timed_out           = 0;
  result->start_failure.stage = STRUM_CHILD_OK;
  result->start_failure.error = 0;

  strum_stream_init(&result->out, "stdout", cmd, TSPEC_ASSERT_STDOUT, TSPEC_ASSERT_STDOUT_CONTAINS);
  strum_stream_init(&result->err, "stderr", cmd, TSPEC_ASSERT_STDERR, TSPEC_ASSERT_STDERR_CONTAINS);

  LOGCIE_VERBOSE("Executing: '%s%s%s'", cmd->executable.data, cmd->args.size > 0 ? " " : "", cmd->args.data);

  char *argv[TSPEC_MAX_ARGV];
  char  argv_storage[TSPEC_MAX_ARGV][TSPEC_MAX_ARG_SIZE];

  if (!strum_build_argv(cmd, argv_storage, argv, TSPEC_MAX_ARGV)) {
    return 0;
  }

  for (size_t i = 0; argv[i] != NULL; i++) {
    LOGCIE_DEBUG("argv[%zu]: '%s'", i, argv[i]);
  }

  int32_t stdout_pipe[2];
  int32_t stderr_pipe[2];

  if (pipe(stdout_pipe) == -1) {
    LOGCIE_ERROR("pipe(stdout) failed for '%s': %s", cmd->name, strerror(errno));
    return 0;
  }

  if (pipe(stderr_pipe) == -1) {
    LOGCIE_ERROR("pipe(stderr) failed for '%s': %s", cmd->name, strerror(errno));
    close(stdout_pipe[0]);
    close(stdout_pipe[1]);
    return 0;
  }

  int32_t report_pipe[2];

  if (pipe(report_pipe) == -1) {
    LOGCIE_ERROR("pipe(report) failed for '%s': %s", cmd->name, strerror(errno));
    close(stdout_pipe[0]);
    close(stdout_pipe[1]);
    close(stderr_pipe[0]);
    close(stderr_pipe[1]);
    return 0;
  }

  // NOTE: a successful execvp closes this end for us, which is how the parent
  // learns the child got that far: it reads EOF instead of a report.
  if (fcntl(report_pipe[1], F_SETFD, FD_CLOEXEC) == -1) {
    LOGCIE_ERROR("fcntl(FD_CLOEXEC) failed for '%s': %s", cmd->name, strerror(errno));
    close(stdout_pipe[0]);
    close(stdout_pipe[1]);
    close(stderr_pipe[0]);
    close(stderr_pipe[1]);
    close(report_pipe[0]);
    close(report_pipe[1]);
    return 0;
  }

  pid_t pid = fork();

  if (pid == -1) {
    LOGCIE_ERROR("fork failed for '%s': %s", cmd->name, strerror(errno));
    close(stdout_pipe[0]);
    close(stdout_pipe[1]);
    close(stderr_pipe[0]);
    close(stderr_pipe[1]);
    close(report_pipe[0]);
    close(report_pipe[1]);
    return 0;
  }

  if (pid == 0) {
    close(stdout_pipe[0]);
    close(stderr_pipe[0]);
    close(report_pipe[0]);

    // The format reserves :blob stdin but does not define it yet, so a command
    // has no stdin. Without this the child inherits the runner's stdin and
    // anything that reads it (cat, a REPL, a prompting installer) hangs
    // forever unless the author remembered a timeout.
    int32_t null_fd = open("/dev/null", O_RDONLY);

    if (null_fd == -1) {
      strum_child_abort(report_pipe[1], STRUM_CHILD_STDIN);
    }

    dup2(null_fd, STDIN_FILENO);
    close(null_fd);

    dup2(stdout_pipe[1], STDOUT_FILENO);
    dup2(stderr_pipe[1], STDERR_FILENO);

    close(stdout_pipe[1]);
    close(stderr_pipe[1]);

    // NOTE: own process group so a timeout kills the whole tree, not just the
    // process that was exec'd.
    setpgid(0, 0);

    // NOTE: the chdir happens HERE, in the child, never in the parent. The
    // working directory is process-wide, so a parent-side chdir would be the
    // one thing that makes parallel file execution impossible.
    if (chdir(base_dir) != 0) {
      strum_child_abort(report_pipe[1], STRUM_CHILD_CHDIR);
    }

    execvp(argv[0], argv);
    strum_child_abort(report_pipe[1], STRUM_CHILD_EXEC);
  }

  setpgid(pid, pid);

  close(stdout_pipe[1]);
  close(stderr_pipe[1]);
  close(report_pipe[1]);

  // NOTE: this blocks only until the child execs or gives up, both of which
  // happen immediately, so it costs nothing and removes all the guesswork.
  for (;;) {
    ssize_t n = read(report_pipe[0], &result->start_failure, sizeof(result->start_failure));

    if (n == -1 && errno == EINTR) {
      continue;
    }

    if (n != (ssize_t)sizeof(result->start_failure)) {
      result->start_failure.stage = STRUM_CHILD_OK;
    }

    break;
  }

  close(report_pipe[0]);

  if (result->start_failure.stage != STRUM_CHILD_OK) {
    LOGCIE_ERROR(
      "Command '%s' could not %s: %s",
      cmd->name,
      strum_child_stage_name(result->start_failure.stage),
      strerror(result->start_failure.error)
    );

    if (result->start_failure.stage == STRUM_CHILD_EXEC) {
      LOGCIE_ERROR("  executable: '%s'", cmd->executable.data);

      if (strchr((const char *)cmd->executable.data, '/')) {
        STRUM_NOTE("that name contains a '/', so it is resolved relative to '%s', not against PATH.", base_dir);
      } else {
        STRUM_NOTE("that name has no '/', so it is looked up on PATH rather than in the test directory.");
      }
    }
  }

  strum_set_nonblocking(stdout_pipe[0]);
  strum_set_nonblocking(stderr_pipe[0]);

  struct pollfd fds[2];
  fds[0].fd     = stdout_pipe[0];
  fds[0].events = POLLIN;
  fds[1].fd     = stderr_pipe[0];
  fds[1].events = POLLIN;

  int32_t  status   = 0;
  uint64_t start_ms = strum_time_ms();

  if (cmd->timeout_ms > 0) {
    LOGCIE_DEBUG("Waiting up to %dms for '%s'", cmd->timeout_ms, cmd->name);
  }

  for (;;) {
    int32_t wait_ms = 20;

    if (cmd->timeout_ms > 0) {
      uint64_t elapsed_ms = strum_time_ms() - start_ms;

      if (elapsed_ms >= (uint64_t)cmd->timeout_ms) {
        LOGCIE_WARN("'%s' timed out after %llums", cmd->name, (unsigned long long)elapsed_ms);

        kill(-pid, SIGKILL);

        if (waitpid(pid, &status, 0) == -1) {
          LOGCIE_ERROR("waitpid after kill failed: %s", strerror(errno));
        }

        result->timed_out = 1;
        break;
      }

      uint64_t remaining_ms = (uint64_t)cmd->timeout_ms - elapsed_ms;

      if (remaining_ms < (uint64_t)wait_ms) {
        wait_ms = (int32_t)remaining_ms;
      }
    }

    poll(fds, 2, wait_ms);

    strum_stream_drain(stdout_pipe[0], &result->out);
    strum_stream_drain(stderr_pipe[0], &result->err);

    pid_t reaped = waitpid(pid, &status, WNOHANG);

    if (reaped == pid) {
      break;
    }

    if (reaped == -1) {
      LOGCIE_ERROR("waitpid failed for '%s': %s", cmd->name, strerror(errno));
      close(stdout_pipe[0]);
      close(stderr_pipe[0]);
      return 0;
    }
  }

  strum_stream_drain(stdout_pipe[0], &result->out);
  strum_stream_drain(stderr_pipe[0], &result->err);

  close(stdout_pipe[0]);
  close(stderr_pipe[0]);

  if (WIFEXITED(status)) {
    result->return_code = WEXITSTATUS(status);
    LOGCIE_VERBOSE("'%s' exited with code %d", cmd->name, result->return_code);
  } else if (WIFSIGNALED(status)) {
    int32_t sig         = WTERMSIG(status);
    result->return_code = -sig;

    if (!result->timed_out) {
      LOGCIE_WARN("'%s' was killed by signal %d", cmd->name, sig);
    }
  } else {
    result->return_code = -1;
    LOGCIE_ERROR("'%s' terminated abnormally", cmd->name);
  }

  LOGCIE_DEBUG("stdout (%zu bytes): '%s'", result->out.total, result->out.head);
  LOGCIE_DEBUG("stderr (%zu bytes): '%s'", result->err.total, result->err.head);

  return 1;
}
#endif

// ============================================================================
// Diagnostics
// ============================================================================
//
// NOTE: these exist because the two mistakes a .tspec author actually makes
// are an off-by-one byte count and a forgotten trailing newline, and both
// present as an unhelpful "mismatch". Hints log at WARN so they survive -q
// alongside the error they explain.

static uint8_t strum_ends_with_newline(const uint8_t *data, size_t size) {
  return size > 0 && data[size - 1] == '\n';
}

// NOTE: bytes >= 0x80 pass through unescaped so UTF-8 text stays readable;
// only C0 controls, DEL, the quote and the backslash are escaped. A blob is
// binary-safe, so this is presentation only and never affects a comparison.
static size_t strum_escape_bytes(const uint8_t *data, size_t size, char *out, size_t out_cap) {
  assert(data);
  assert(out);
  assert(out_cap > 0);

  static const char hex[] = "0123456789abcdef";

  size_t written = 0;

  for (size_t i = 0; i < size; i++) {
    char    escape[4];
    size_t  len  = 0;
    uint8_t byte = data[i];

    switch (byte) {
      case '\n':
        escape[0] = '\\';
        escape[1] = 'n';
        len       = 2;
        break;
      case '\r':
        escape[0] = '\\';
        escape[1] = 'r';
        len       = 2;
        break;
      case '\t':
        escape[0] = '\\';
        escape[1] = 't';
        len       = 2;
        break;
      case '\\':
        escape[0] = '\\';
        escape[1] = '\\';
        len       = 2;
        break;
      case '\'':
        escape[0] = '\\';
        escape[1] = '\'';
        len       = 2;
        break;

      default: {
        if (byte < 0x20 || byte == 0x7f) {
          escape[0] = '\\';
          escape[1] = 'x';
          escape[2] = hex[byte >> 4];
          escape[3] = hex[byte & 0x0f];
          len       = 4;
          break;
        }

        escape[0] = (char)byte;
        len       = 1;
        break;
      }
    }

    if (written + len + 1 > out_cap) {
      break;
    }

    memcpy(out + written, escape, len);
    written += len;
  }

  out[written] = '\0';
  return written;
}

static void strum_log_bytes(const char *label, const uint8_t *data, size_t size, size_t total) {
  assert(label);
  assert(data);

  char   escaped[STRUM_MAX_DISPLAY_BYTES * 4 + 1];
  size_t shown = size < STRUM_MAX_DISPLAY_BYTES ? size : STRUM_MAX_DISPLAY_BYTES;

  if (strum_noescape) {
    memcpy(escaped, data, shown);
    escaped[shown] = '\0';
  } else {
    strum_escape_bytes(data, shown, escaped, sizeof(escaped));
  }

  if (shown < total) {
    STRUM_DETAIL("  %s (%zu bytes, first %zu shown): '%s'", label, total, shown, escaped);
    return;
  }

  STRUM_DETAIL("  %s (%zu bytes): '%s'", label, total, escaped);
}

static void strum_hint_blob_mismatch(const uint8_t *expected, size_t expected_size, const uint8_t *actual, size_t actual_size, uint8_t actual_complete, uint8_t text) {
  assert(expected);
  assert(actual);

  if (!actual_complete) {
    return;
  }

  if (actual_size == expected_size + 1 && strum_ends_with_newline(actual, actual_size) && memcmp(actual, expected, expected_size) == 0) {
    STRUM_NOTE("the bytes match except for a trailing newline the command produced. The declared size has to include it: use %zu and leave a blank line after the payload.", actual_size);
    return;
  }

  if (expected_size == actual_size + 1 && strum_ends_with_newline(expected, expected_size) && memcmp(expected, actual, actual_size) == 0) {
    STRUM_NOTE("the expected value carries a trailing newline the command did not produce. Use %zu.", actual_size);
    return;
  }

  if (!text && memchr(actual, '\r', actual_size) != NULL && memchr(expected, '\r', expected_size) == NULL) {
    STRUM_NOTE("the output contains carriage returns, so the command is probably emitting CRLF line endings. :text and :file_text count \"\\r\\n\" as \"\\n\".");
  }
}

static void strum_hint_return_code(int32_t actual) {
  if (actual < 0) {
#ifdef _WIN32
    // NOTE: Windows has no signals. A crash ends the process with an NTSTATUS
    // code, which is negative as a signed int: 0xC0000005 is an access violation.
    STRUM_NOTE("a negative code is a Windows status code, here 0x%08lX, which usually means the process crashed.", (unsigned long)(uint32_t)actual);
#else
    STRUM_NOTE("a negative code means the process was killed by signal %d.", -actual);
#endif
  }
}

static uint8_t strum_path_is_side_effect(const char *path) {
  assert(path);

  return strncmp(path, STRUM_SIDE_EFFECTS_DIRNAME "/", sizeof(STRUM_SIDE_EFFECTS_DIRNAME)) == 0;
}

static void strum_hint_file_path(const char *path, const char *base_dir, uint8_t expected_to_exist) {
  assert(path);
  assert(base_dir);

  STRUM_NOTE("paths are resolved against '%s', the .tspec file's own directory.", base_dir);

  if (strum_path_is_side_effect(path)) {
    return;
  }

  if (expected_to_exist) {
    STRUM_NOTE("anything a command generates should be written into %s/, which is wiped and recreated before every run.", STRUM_SIDE_EFFECTS_DIRNAME);
    return;
  }

  STRUM_NOTE("'%s' sits outside %s/ and so is never wiped, which means this may be a leftover from an earlier run rather than something this command created.", path, STRUM_SIDE_EFFECTS_DIRNAME);
}

static void strum_hint_unknown_directive(const char *line) {
  assert(line);

  if (*line != ':') {
    STRUM_NOTE("control lines have to begin with ':'.");
    return;
  }

  for (size_t i = 0; i < sizeof(tspec_directives) / sizeof(tspec_directives[0]); i++) {
    const char *tag = tspec_directives[i].tag;

    if (strncmp(line + 1, tag, strlen(tag)) == 0) {
      STRUM_NOTE("':%s' takes its value after exactly one space.", tag);
      return;
    }
  }
}

// ============================================================================
// Validation
// ============================================================================

// NOTE: in place, for output that is all there: a "\r" at the end stays.
static size_t strum_text_from_bytes(uint8_t *data, size_t size) {
  assert(data);

  size_t out = 0;

  for (size_t i = 0; i < size; i++) {
    if (data[i] == '\r' && i + 1 < size && data[i + 1] == '\n') {
      continue;
    }

    data[out++] = data[i];
  }

  return out;
}

static uint8_t strum_check_stream(const TspecAssertion *assertion, TspecExecResult *result) {
  STRUM_ASSERT_ALL_CASES(TspecAssertionType_Count, 8);

  assert(assertion);
  assert(result);

  const TspecBlob *expected = &assertion->value.as_blob;
  TspecStream     *stream;

  switch (assertion->type) {
    case TSPEC_ASSERT_STDOUT:
    case TSPEC_ASSERT_STDOUT_CONTAINS: stream = &result->out; break;

    case TSPEC_ASSERT_STDERR:
    case TSPEC_ASSERT_STDERR_CONTAINS: stream = &result->err; break;

    default:
      LOGCIE_ERROR("Internal error: %d is not a stream assertion", assertion->type);
      return 0;
  }

  const TspecMatcher *matcher = strum_stream_matcher(stream, assertion);

  if (!matcher) {
    LOGCIE_ERROR("Internal error: no matcher was set up for this %s assertion", stream->name);
    return 0;
  }

  if (strum_matcher_passed(matcher)) {
    return 1;
  }

  // NOTE: a :text assertion is shown the output as it compared it.
  const uint8_t *head      = stream->head;
  size_t         head_size = stream->head_size;
  size_t         total     = stream->total;
  uint8_t        text_head[STRUM_STREAM_HEAD_SIZE + 1];

  if (matcher->text) {
    memcpy(text_head, stream->head, stream->head_size + 1);
    head      = text_head;
    head_size = strum_text_from_bytes(text_head, stream->head_size);
    total     = stream->text_total;
  }

  if (matcher->kind == TSPEC_MATCH_CONTAINS) {
    LOGCIE_ERROR("%s does not contain the expected substring", stream->name);
  } else if (expected->size != total) {
    LOGCIE_ERROR("%s mismatch: expected %zu bytes, got %zu", stream->name, expected->size, total);
  } else {
    LOGCIE_ERROR("%s mismatch: first difference at byte %zu", stream->name, matcher->diverged_at);
  }

  if (matcher->kind == TSPEC_MATCH_EXACT && matcher->diverged && expected->size != total) {
    STRUM_DETAIL("  first difference at byte %zu", matcher->diverged_at);
  }

  stream->shown = 1;

  strum_log_bytes("expected", expected->data, expected->size, expected->size);
  strum_log_bytes("actual  ", head, head_size, total);
  strum_hint_blob_mismatch(expected->data, expected->size, head, total, stream->total <= STRUM_STREAM_HEAD_SIZE, matcher->text);

  return 0;
}

static uint8_t strum_check_file(const TspecAssertion *assertion, const char *base_dir) {
  LOGCIE_TRACE("strum_check_file(%p, \"%s\")", (void *)assertion, base_dir);

  STRUM_ASSERT_ALL_CASES(TspecAssertionType_Count, 8);

  assert(assertion);
  assert(base_dir);

  const TspecFile *file = &assertion->value.as_file;

  // NOTE: paths inside a .tspec are relative to the file's own directory, and
  // are resolved here rather than by chdir'ing, so this stays thread-safe.
  char full_path[PATH_MAX];

  if (!strum_join_path(base_dir, file->path, full_path, sizeof(full_path))) {
    return 0;
  }

  if (assertion->type == TSPEC_ASSERT_FILE_MISSING) {
    if (strum_path_kind(full_path, 1) != STRUM_PATH_NONE) {
      LOGCIE_ERROR("Expected '%s' to be missing, but it exists", file->path);
      strum_hint_file_path(file->path, base_dir, 0);
      return 0;
    }

    return 1;
  }

  if (assertion->type == TSPEC_ASSERT_FILE) {
    if (strum_path_kind(full_path, 1) == STRUM_PATH_NONE) {
      LOGCIE_ERROR("Expected '%s' to exist: %s", file->path, strerror(errno));
      strum_hint_file_path(file->path, base_dir, 1);
      return 0;
    }

    return 1;
  }

  assert(assertion->type == TSPEC_ASSERT_FILE_CONTAINS);

  uint64_t size;

  if (!strum_file_size(full_path, &size)) {
    LOGCIE_ERROR("Expected '%s' to exist: %s", file->path, strerror(errno));
    strum_hint_file_path(file->path, base_dir, 1);
    return 0;
  }

  // NOTE: text can hold a "\r" before every "\n" it has, so up to twice as many
  // bytes may still compare equal.
  uint64_t most = assertion->text ? 2 * (uint64_t)file->content.size : file->content.size;

  if (size > most || (!assertion->text && size != file->content.size)) {
    LOGCIE_ERROR("Size mismatch for '%s': expected %zu bytes, got %llu", file->path, file->content.size, (unsigned long long)size);

    if (size == file->content.size + 1) {
      STRUM_NOTE("the file is exactly one byte longer, which is usually a trailing newline the declared size leaves out.");
    }

    return 0;
  }

  FILE *f = fopen(full_path, "rb");

  if (!f) {
    LOGCIE_ERROR("Failed to open '%s': %s", file->path, strerror(errno));
    return 0;
  }

  uint8_t actual[2 * TSPEC_MAX_BLOB_SIZE];
  size_t  got = fread(actual, 1, (size_t)size, f);
  fclose(f);

  if (assertion->text) {
    got = strum_text_from_bytes(actual, got);
  }

  if (!strum_bytes_equal(actual, got, file->content.data, file->content.size)) {
    LOGCIE_ERROR("Content mismatch for '%s'", file->path);
    strum_log_bytes("expected", file->content.data, file->content.size, file->content.size);
    strum_log_bytes("actual  ", actual, got, got);
    strum_hint_blob_mismatch(file->content.data, file->content.size, actual, got, 1, assertion->text);
    return 0;
  }

  return 1;
}

// NOTE: a command can fail with no stream assertion having run at all -- a bare
// :int return mismatch, or a timeout -- and then what the command actually
// wrote is the only thing that explains why. Anything a failing stream
// assertion already printed is skipped so nothing appears twice.
static void strum_log_unshown_streams(TspecExecResult *result) {
  assert(result);

  if (!result->out.shown && result->out.total > 0) {
    strum_log_bytes("stdout  ", result->out.head, result->out.head_size, result->out.total);
    result->out.shown = 1;
  }

  if (!result->err.shown && result->err.total > 0) {
    strum_log_bytes("stderr  ", result->err.head, result->err.head_size, result->err.total);
    result->err.shown = 1;
  }
}

static uint8_t strum_validate_assertions(const TspecCommand *cmd, TspecExecResult *result, const char *base_dir, uint32_t *fail_line) {
  LOGCIE_TRACE("strum_validate_assertions(%p, %p, \"%s\")", (void *)cmd, (void *)result, base_dir);

  STRUM_ASSERT_ALL_CASES(TspecAssertionType_Count, 8);

  assert(cmd);
  assert(result);
  assert(base_dir);
  assert(fail_line);

  for (size_t i = 0; i < cmd->assertion_count; i++) {
    const TspecAssertion *assertion = &cmd->assertions[i];
    *fail_line                      = assertion->line;

    switch (assertion->type) {
      case TSPEC_ASSERT_RETURN: {
        if (result->return_code != assertion->value.as_int) {
          LOGCIE_ERROR("Expected return code %d but got %d", assertion->value.as_int, result->return_code);
          strum_hint_return_code(result->return_code);
          return 0;
        }

        break;
      }

      case TSPEC_ASSERT_STDOUT:
      case TSPEC_ASSERT_STDERR:
      case TSPEC_ASSERT_STDOUT_CONTAINS:
      case TSPEC_ASSERT_STDERR_CONTAINS: {
        if (!strum_check_stream(assertion, result)) {
          return 0;
        }

        break;
      }

      case TSPEC_ASSERT_FILE:
      case TSPEC_ASSERT_FILE_CONTAINS:
      case TSPEC_ASSERT_FILE_MISSING:  {
        if (!strum_check_file(assertion, base_dir)) {
          return 0;
        }

        break;
      }

      case TspecAssertionType_Count:
      default:                       {
        LOGCIE_ERROR("Internal error: unknown assertion type %d", assertion->type);
        return 0;
      }
    }
  }

  return 1;
}

// ============================================================================
// Runner
// ============================================================================

static Logcie_LogLevel strum_min_level = LOGCIE_LEVEL_INFO;

// NOTE: logcie sinks are process-wide, so this is too. Running files in
// parallel would need one sink (and one of these) per worker; the buffer
// itself already lives in the runner, ready for that.
static StrumReport *strum_active_report = NULL;

// NOTE: stands in for logcie_file_writer, so that capturing a line and
// printing it are the same code path, formatting included.
static size_t strum_log_writer(void *user_data, const Logcie_Log *log, const char *bytes, size_t len) {
  (void)log;

  assert(bytes);

  if (strum_active_report) {
    StrumReport *report = strum_active_report;
    size_t       room   = sizeof(report->data) - 1 - report->size;

    if (len > room) {
      len                = room;
      report->overflowed = 1;
    }

    memcpy(report->data + report->size, bytes, len);
    report->size += len;
    report->data[report->size] = '\0';
    return len;
  }

  assert(user_data);
  return fwrite(bytes, 1, len, (FILE *)user_data);
}

// NOTE: a warning about the file rather than detail of the test it is in, so it
// is shown even when that test passes or is not run.
#define STRUM_WARN_ABOUT_FILE(...)             \
  do {                                         \
    StrumReport *held_  = strum_active_report; \
    strum_active_report = NULL;                \
    LOGCIE_WARN(__VA_ARGS__);                  \
    strum_active_report = held_;               \
  } while (0)

static void strum_report_begin(StrumReport *report) {
  assert(report);

  report->size       = 0;
  report->overflowed = 0;
  report->data[0]    = '\0';

  strum_active_report = report;
}

static void strum_report_end(void) {
  strum_active_report = NULL;
}

static void strum_report_flush(StrumReport *report) {
  assert(report);
  assert(!strum_active_report);

  if (report->size > 0) {
    fwrite(report->data, 1, report->size, stdout);
  }

  if (report->overflowed) {
    LOGCIE_WARN("Report buffer full, some detail above was dropped");
  }

  report->size    = 0;
  report->data[0] = '\0';
}

static uint8_t strum_resolve_base_dir(const char *spec_path, char *out, size_t out_cap) {
  LOGCIE_TRACE("strum_resolve_base_dir(\"%s\", %p, %zu)", spec_path, (void *)out, out_cap);

  assert(spec_path);
  assert(out);

  char dir[STRUM_MAX_PATH];

  if (!strum_dir_of(spec_path, dir, sizeof(dir))) {
    return 0;
  }

  if (!strum_full_path(dir, out, out_cap)) {
    LOGCIE_ERROR("Could not resolve directory '%s': %s", dir, strerror(errno));
    return 0;
  }
  LOGCIE_DEBUG("Base directory for '%s' is '%s'", spec_path, out);
  return 1;
}

static uint8_t strum_prepare_side_effects(StrumRunner *runner) {
  LOGCIE_TRACE("strum_prepare_side_effects(%p)", (void *)runner);

  assert(runner);

  if (!strum_join_path(runner->base_dir, STRUM_SIDE_EFFECTS_DIRNAME, runner->side_effects_dir, sizeof(runner->side_effects_dir))) {
    return 0;
  }

  strum_rm_rf(runner->side_effects_dir);

  if (strum_make_dir(runner->side_effects_dir) != 0) {
    LOGCIE_ERROR("Could not create '%s': %s", runner->side_effects_dir, strerror(errno));
    return 0;
  }

  LOGCIE_DEBUG("Prepared '%s'", runner->side_effects_dir);
  return 1;
}

static uint8_t strum_finish_command(StrumRunner *runner) {
  LOGCIE_TRACE("strum_finish_command(%p)", (void *)runner);

  assert(runner);

  runner->fail_line = runner->cmd.line;

  if (!strum_execute_command(&runner->cmd, runner->base_dir, &runner->result)) {
    return 0;
  }

  strum_stream_finish(&runner->result.out);
  strum_stream_finish(&runner->result.err);

  if (runner->result.start_failure.stage != STRUM_CHILD_OK) {
    strum_log_unshown_streams(&runner->result);
    return 0;
  }

  if (runner->result.timed_out) {
    runner->fail_line = runner->cmd.timeout_line;
    LOGCIE_ERROR("Command '%s' exceeded its %dms timeout", runner->cmd.name, runner->cmd.timeout_ms);
    STRUM_NOTE("raise :int timeout_ms if the command is simply slow. Commands get /dev/null on stdin, so waiting for input is not the cause.");
    strum_log_unshown_streams(&runner->result);
    return 0;
  }

  if (strum_validate_assertions(&runner->cmd, &runner->result, runner->base_dir, &runner->fail_line)) {
    return 1;
  }

  strum_log_unshown_streams(&runner->result);
  return 0;
}

static uint8_t strum_flush_command(StrumRunner *runner) {
  LOGCIE_TRACE("strum_flush_command(%p)", (void *)runner);

  assert(runner);

  if (!runner->have_cmd) {
    return 1;
  }

  if (runner->cmd.executable.size == 0) {
    LOGCIE_ERROR("%s:%u: Command '%s' has no executable", runner->reader.path, runner->reader.line_number, runner->cmd.name);
    return 0;
  }

  if (strum_dry_run) {
    LOGCIE_INFO("[%zu] command: %s (not run)", runner->cmd_index, runner->cmd.name);
    runner->outcome.commands_skipped++;
  } else if (runner->test_off || runner->cmd_off) {
    LOGCIE_INFO("[%zu] command: %s (skipped by :only or :skip)", runner->cmd_index, runner->cmd.name);
    runner->outcome.commands_skipped++;
  } else if (runner->test_failed) {
    // NOTE: section 7 -- once a command fails, the rest of its test is skipped.
    LOGCIE_INFO("[%zu] command: %s (skipped)", runner->cmd_index, runner->cmd.name);
    runner->outcome.commands_skipped++;
  } else {
    LOGCIE_INFO("[%zu] command: %s", runner->cmd_index, runner->cmd.name);
    runner->outcome.commands_run++;

    if (!strum_finish_command(runner)) {
      runner->test_failed = 1;
      strum_copy_name(runner->fail_cmd, sizeof(runner->fail_cmd), runner->cmd.name);
    }
  }

  runner->have_cmd = 0;
  runner->cmd_off  = 0;
  memset(&runner->cmd, 0, sizeof(runner->cmd));

  return 1;
}

static void strum_conclude_test(StrumRunner *runner) {
  LOGCIE_TRACE("strum_conclude_test(%p)", (void *)runner);

  assert(runner);

  if (!runner->have_test) {
    return;
  }

  runner->outcome.tests_run++;
  strum_report_end();

  // NOTE: "<path>:<line>" first, so an editor can jump to it: the :test
  // line for a pass, the line of what failed for a fail.
  char label[STRUM_MAX_PATH + 2 * TSPEC_MAX_NAME_SIZE + 16];

  if (runner->test_failed) {
    snprintf(label, sizeof(label), "%s:%u %s::%s", runner->reader.path, runner->fail_line, runner->test_name, runner->fail_cmd);
  } else {
    snprintf(label, sizeof(label), "%s:%u %s", runner->reader.path, runner->test_line, runner->test_name);
  }

  if (strum_dry_run) {
    LOGCIE_INFO("%-*s  not run", (int32_t)STRUM_NAME_COLUMN, label);

    if (strum_min_level <= LOGCIE_LEVEL_VERBOSE) {
      strum_report_flush(&runner->report);
    }
  } else if (runner->test_off) {
    runner->outcome.tests_skipped++;
    LOGCIE_INFO("%-*s  skip", (int32_t)STRUM_NAME_COLUMN, label);

    if (strum_min_level <= LOGCIE_LEVEL_VERBOSE) {
      strum_report_flush(&runner->report);
    }
  } else if (runner->test_failed) {
    runner->outcome.tests_failed++;
    LOGCIE_ERROR("%-*s  fail", (int32_t)STRUM_NAME_COLUMN, label);
    strum_report_flush(&runner->report);
  } else {
    runner->outcome.tests_passed++;
    LOGCIE_INFO("%-*s  pass", (int32_t)STRUM_NAME_COLUMN, label);

    if (strum_min_level <= LOGCIE_LEVEL_VERBOSE) {
      strum_report_flush(&runner->report);
    }
  }

  runner->have_test = 0;
}

// NOTE: spec 5.1. Called with the first line that is not blank, so the version
// is known before any line it could change the meaning of. `declared` is what
// follows ":version", or NULL when the line is something else.
static uint8_t strum_start_version(StrumRunner *runner, const char *declared) {
  LOGCIE_TRACE("strum_start_version(%p, \"%s\")", (void *)runner, declared ? declared : "(null)");

  assert(runner);

  TspecReader *reader  = &runner->reader;
  int32_t      version = 1;

  if (declared) {
    if (!tspec_parse_int_field(declared, &version) || version < 1) {
      LOGCIE_ERROR("%s:%u: Invalid version '%s'", reader->path, reader->line_number, declared);
      return 0;
    }

    if (version > STRUM_TSPEC_VERSION_MAX && strum_tspec_version == 0) {
      LOGCIE_ERROR("%s:%u: This file needs .tspec version %d, strum %s reads versions 1 to %d", reader->path, reader->line_number, version, STRUM_VERSION, STRUM_TSPEC_VERSION_MAX);
      return 0;
    }

    if (strum_pedantic && strum_tspec_version > (uint32_t)version) {
      LOGCIE_WARN("%s:%u: Declares version %d; change it to ':version %u'", reader->path, reader->line_number, version, strum_tspec_version);
    }
  } else if (strum_pedantic && strum_tspec_version) {
    LOGCIE_WARN("%s:%u: No ':version' line; add ':version %u' as the first line", reader->path, reader->line_number, strum_tspec_version);
  } else if (strum_pedantic) {
    LOGCIE_WARN("%s:%u: No ':version' line, so it is read as version 1", reader->path, reader->line_number);
  }

  runner->version = strum_tspec_version ? strum_tspec_version : (uint32_t)version;
  LOGCIE_DEBUG("'%s' is read as .tspec version %u", reader->path, runner->version);
  return 1;
}

static uint8_t strum_name_is(const char *s, size_t len, const char *name) {
  return strlen(name) == len && memcmp(s, name, len) == 0;
}

// NOTE: spec 12.1. Whether a name is the platform strum runs as or its family.
static uint8_t strum_platform_matches(const char *name, size_t len) {
  return strum_name_is(name, len, strum_platform.name) || strum_name_is(name, len, strum_platform.family);
}

static void strum_check_platform_name(const TspecReader *reader, const char *name, size_t len) {
  assert(reader);
  assert(name);

  for (size_t i = 0; i < sizeof(strum_platforms) / sizeof(strum_platforms[0]); i++) {
    if (strum_name_is(name, len, strum_platforms[i].name) || strum_name_is(name, len, strum_platforms[i].family)) {
      return;
    }
  }

  STRUM_WARN_ABOUT_FILE("%s:%u: Unknown platform '%.*s'", reader->path, reader->line_number, (int)len, name);
}

// NOTE: spec 12.2. `runs` is whether :only or :skip lets the test or command run here.
static uint8_t strum_parse_only_or_skip(const TspecReader *reader, const TspecDirectiveDef *def, const char *rest, uint8_t *runs) {
  LOGCIE_TRACE("strum_parse_only_or_skip(%p, \"%s\", \"%s\", %p)", (void *)reader, def->tag, rest, (void *)runs);

  assert(reader);
  assert(def);
  assert(rest);
  assert(runs);

  if (def->id == TSPEC_DIR_SKIP && strcmp(rest, "always") == 0) {
    *runs = 0;
    return 1;
  }

  uint8_t named = 0;
  size_t  count = 0;

  while (*rest != '\0') {
    if (*rest == ' ') {
      rest++;
      continue;
    }

    size_t len = strcspn(rest, " ");

    if (strum_name_is(rest, len, "always")) {
      LOGCIE_ERROR("%s:%u: 'always' goes alone after ':skip'", reader->path, reader->line_number);
      return 0;
    }

    strum_check_platform_name(reader, rest, len);
    named = strum_platform_matches(rest, len) || named;
    rest += len;
    count++;
  }

  if (count == 0) {
    LOGCIE_ERROR("%s:%u: ':%s' needs a platform", reader->path, reader->line_number, def->tag);
    return 0;
  }

  *runs = def->id == TSPEC_DIR_ONLY ? named : !named;
  return 1;
}

static void strum_remove_assertion(TspecCommand *cmd, size_t index) {
  assert(cmd);
  assert(index < cmd->assertion_count);

  memmove(&cmd->assertions[index], &cmd->assertions[index + 1], (cmd->assertion_count - index - 1) * sizeof(cmd->assertions[0]));
  cmd->assertion_count--;
}

// NOTE: spec 12.3. `rank` is how specific a field is here: 1 without "@", 2
// for this family, 3 for this platform, 0 for another platform. Of a field
// that is used once, the value of the highest rank wins, and the values of one
// rank behave as they do without "@". A field that does not count here is
// still read, into `ignored`, so that its mistakes show on every platform.
static uint8_t strum_add_field(StrumRunner *runner, const TspecDirectiveDef *def, const char *rest, uint8_t rank) {
  LOGCIE_TRACE("strum_add_field(%p, \"%s\", \"%s\", %u)", (void *)runner, def->tag, rest, rank);

  assert(runner);
  assert(def);
  assert(rest);

  static TspecCommand ignored;

  TspecCommand      *cmd  = &runner->cmd;
  uint8_t           *held = NULL;
  TspecAssertionType type = TspecAssertionType_Count;

  switch (def->id) {
    case TSPEC_DIR_EXECUTABLE: held = &cmd->executable_rank; break;
    case TSPEC_DIR_ARGS:       held = &cmd->args_rank; break;
    case TSPEC_DIR_TIMEOUT_MS: held = &cmd->timeout_rank; break;
    case TSPEC_DIR_RETURN:     type = TSPEC_ASSERT_RETURN; break;
    case TSPEC_DIR_STDOUT:     type = TSPEC_ASSERT_STDOUT; break;
    case TSPEC_DIR_STDERR:     type = TSPEC_ASSERT_STDERR; break;
    default:                   break;
  }

  uint8_t best = held ? *held : 0;

  for (size_t i = 0; i < cmd->assertion_count; i++) {
    if (cmd->assertions[i].type == type && cmd->assertions[i].rank > best) {
      best = cmd->assertions[i].rank;
    }
  }

  if (rank == 0 || rank < best) {
    ignored.assertion_count = 0;
    ignored.executable.size = 0;
    memcpy(ignored.name, cmd->name, sizeof(ignored.name));
    return tspec_parse_command_field(&runner->reader, &ignored, def, rest);
  }

  if (rank > best && held) {
    switch (def->id) {
      case TSPEC_DIR_EXECUTABLE: cmd->executable.size = 0; break;
      case TSPEC_DIR_ARGS:       cmd->args.size = 0; break;
      default:                   cmd->timeout_ms = 0; break;
    }
  }

  for (size_t i = cmd->assertion_count; rank > best && i > 0; i--) {
    if (cmd->assertions[i - 1].type == type) {
      strum_remove_assertion(cmd, i - 1);
    }
  }

  size_t count = cmd->assertion_count;

  if (!tspec_parse_command_field(&runner->reader, cmd, def, rest)) {
    return 0;
  }

  if (held) {
    *held = rank;
  } else if (cmd->assertion_count > count) {
    cmd->assertions[count].rank = rank;
  }

  return 1;
}

static uint8_t strum_run_stream(StrumRunner *runner) {
  LOGCIE_TRACE("strum_run_stream(%p)", (void *)runner);

  STRUM_ASSERT_ALL_CASES(TspecDirectiveId_Count, 17);

  assert(runner);
  assert(runner->reader.file);

  const char *line;

  while ((line = tspec_reader_next_line(&runner->reader)) != NULL) {
    line = tspec_skip_ws(line);

    if (*line == '\0') {
      continue;
    }

    const char              *rest   = NULL;
    const char              *at     = NULL;
    size_t                   at_len = 0;
    const TspecDirectiveDef *def    = tspec_match_directive(line, &rest, &at, &at_len);

    if (!def) {
      LOGCIE_ERROR("%s:%u: Unknown directive '%s'", runner->reader.path, runner->reader.line_number, line);
      strum_hint_unknown_directive(line);
      return 0;
    }

    if (!runner->seen_line) {
      runner->seen_line = 1;

      if (!strum_start_version(runner, def->id == TSPEC_DIR_VERSION ? rest : NULL)) {
        return 0;
      }

      if (def->id == TSPEC_DIR_VERSION) {
        continue;
      }
    }

    if (def->since > runner->version) {
      LOGCIE_ERROR("%s:%u: ':%s' needs ':version %u' as the first line of the file", runner->reader.path, runner->reader.line_number, def->tag, def->since);
      return 0;
    }

    uint8_t rank = 1;

    if (at_len > 0) {
      if (runner->version < 2) {
        LOGCIE_ERROR("%s:%u: '@' needs ':version 2' as the first line of the file", runner->reader.path, runner->reader.line_number);
        return 0;
      }

      switch (def->id) {
        case TSPEC_DIR_TEST:
        case TSPEC_DIR_COMMAND:
        case TSPEC_DIR_VERSION:
        case TSPEC_DIR_ONLY:
        case TSPEC_DIR_SKIP:    {
          LOGCIE_ERROR("%s:%u: ':%s' cannot be for one platform", runner->reader.path, runner->reader.line_number, def->tag);
          return 0;
        }

        default: break;
      }

      strum_check_platform_name(&runner->reader, at, at_len);

      if (strum_name_is(at, at_len, strum_platform.name)) {
        rank = 3;
      } else if (strum_name_is(at, at_len, strum_platform.family)) {
        rank = 2;
      } else {
        rank = 0;
      }
    }

    if (strum_pedantic && runner->version >= 2 && strcmp(def->tag, "file_contains") == 0) {
      STRUM_WARN_ABOUT_FILE("%s:%u: ':file_contains' is ':file_blob' since version 2", runner->reader.path, runner->reader.line_number);
    }

    switch (def->id) {
      case TSPEC_DIR_VERSION: {
        LOGCIE_ERROR("%s:%u: ':version' has to be the first line of the file", runner->reader.path, runner->reader.line_number);
        return 0;
      }

      case TSPEC_DIR_TEST: {
        if (!strum_flush_command(runner)) {
          return 0;
        }

        strum_conclude_test(runner);

        runner->test_failed = 0;
        runner->test_off    = 0;
        runner->cmd_index   = 0;
        runner->have_test   = 1;
        runner->test_index++;

        strum_copy_name(runner->test_name, sizeof(runner->test_name), rest);
        runner->test_line = runner->reader.line_number;

        strum_report_begin(&runner->report);
        break;
      }

      case TSPEC_DIR_ONLY:
      case TSPEC_DIR_SKIP: {
        if (!runner->have_test) {
          LOGCIE_ERROR("%s:%u: ':%s' outside of a test", runner->reader.path, runner->reader.line_number, def->tag);
          return 0;
        }

        uint8_t runs = 1;

        if (!strum_parse_only_or_skip(&runner->reader, def, rest, &runs)) {
          return 0;
        }

        // NOTE: before the first :command it is about the test, after it
        // about the command it is in.
        if (!runs && runner->have_cmd) {
          runner->cmd_off = 1;
        } else if (!runs) {
          runner->test_off = 1;
        }

        break;
      }

      case TSPEC_DIR_COMMAND: {
        if (!runner->have_test) {
          LOGCIE_ERROR("%s:%u: Command outside of a test", runner->reader.path, runner->reader.line_number);
          return 0;
        }

        if (!strum_flush_command(runner)) {
          return 0;
        }

        runner->cmd_index++;
        runner->have_cmd = 1;

        strum_copy_name(runner->cmd.name, sizeof(runner->cmd.name), rest);
        runner->cmd.line = runner->reader.line_number;
        break;
      }

      default: {
        if (!runner->have_cmd) {
          LOGCIE_ERROR("%s:%u: Directive outside of a command", runner->reader.path, runner->reader.line_number);
          return 0;
        }

        if (!strum_add_field(runner, def, rest, rank)) {
          return 0;
        }

        break;
      }
    }
  }

  if (runner->reader.failed) {
    return 0;
  }

  if (!strum_flush_command(runner)) {
    return 0;
  }

  strum_conclude_test(runner);

  if (runner->test_index == 0) {
    LOGCIE_WARN("'%s' declares no tests", runner->reader.path);
  }

  return 1;
}

// NOTE: the runner is caller-owned so a thread pool can hand each worker its
// own. Nothing here touches state shared with another file, and the tally is
// left in runner->outcome for the caller to merge.
static uint8_t strum_run_file(const char *path, StrumRunner *runner) {
  LOGCIE_TRACE("strum_run_file(\"%s\", %p)", path, (void *)runner);

  assert(path);
  assert(runner);

  memset(runner, 0, sizeof(*runner));

  if (!strum_resolve_base_dir(path, runner->base_dir, sizeof(runner->base_dir))) {
    return 0;
  }

  runner->version = strum_tspec_version ? strum_tspec_version : 1;

  if (!strum_dry_run && !strum_prepare_side_effects(runner)) {
    return 0;
  }

  if (!tspec_reader_open(&runner->reader, path)) {
    return 0;
  }

  uint8_t ok = strum_run_stream(runner);

  // NOTE: a parse error can land in the middle of a test, with that test's
  // detail still captured. Printing it is the whole point at that moment.
  if (strum_active_report) {
    strum_report_end();
    strum_report_flush(&runner->report);
  }

  tspec_reader_close(&runner->reader);
  return ok;
}

// ============================================================================
// Discovery
// ============================================================================

static int32_t strum_path_cmp(const void *a, const void *b) {
  assert(a);
  assert(b);

  return strcmp((const char *)a, (const char *)b);
}

static uint8_t strum_list_push(StrumFileList *list, const char *path) {
  assert(list);
  assert(path);

  if (list->count >= STRUM_MAX_SPEC_FILES) {
    LOGCIE_ERROR("Too many .tspec files (max %d), skipping '%s'", STRUM_MAX_SPEC_FILES, path);
    return 0;
  }

  if (strlen(path) >= STRUM_MAX_PATH) {
    LOGCIE_ERROR("Path too long, skipping: '%s'", path);
    return 0;
  }

  strcpy(list->paths[list->count], path);
  list->count++;
  return 1;
}

static void strum_discover(const char *dir, StrumFileList *list, size_t depth) {
  LOGCIE_TRACE("strum_discover(\"%s\", %p, %zu)", dir, (void *)list, depth);

  assert(dir);
  assert(list);

  if (depth > STRUM_MAX_DEPTH) {
    LOGCIE_WARN("Maximum directory depth (%d) reached, not descending into '%s'", STRUM_MAX_DEPTH, dir);
    return;
  }

  StrumDir d;

  if (!strum_dir_open(&d, dir)) {
    LOGCIE_ERROR("Failed to open directory '%s': %s", dir, strerror(errno));
    return;
  }

  const char *name;

  while ((name = strum_dir_next(&d)) != NULL) {
    // NOTE: this is also what keeps discovery out of ".side_effects".
    if (name[0] == '.') {
      continue;
    }

    char child[STRUM_MAX_PATH];

    if (!strum_join_path(dir, name, child, sizeof(child))) {
      continue;
    }

    StrumPathKind kind = strum_path_kind(child, 1);

    if (kind == STRUM_PATH_NONE) {
      LOGCIE_WARN("Could not stat '%s': %s", child, strerror(errno));
      continue;
    }

    if (kind == STRUM_PATH_DIR) {
      strum_discover(child, list, depth + 1);
      continue;
    }

    if (strum_has_suffix(child, ".tspec")) {
      LOGCIE_VERBOSE("Discovered '%s'", child);
      strum_list_push(list, child);
    }
  }

  strum_dir_close(&d);
}

// NOTE: `required` separates "you asked for this and it is not there", which
// is an error, from the default target simply not existing, which just means
// the directory strum was run in holds no tests.
static uint8_t strum_collect_target(const char *target, StrumFileList *list, uint8_t required) {
  LOGCIE_TRACE("strum_collect_target(\"%s\", %p, %u)", target, (void *)list, required);

  assert(target);
  assert(list);

  StrumPathKind kind = strum_path_kind(target, 1);

  if (kind == STRUM_PATH_NONE) {
    if (!required && errno == ENOENT) {
      LOGCIE_VERBOSE("No '%s' directory here, so there is nothing to run", target);
      return 1;
    }

    LOGCIE_ERROR("Cannot read '%s': %s", target, strerror(errno));
    return 0;
  }

  if (kind == STRUM_PATH_DIR) {
    size_t before = list->count;

    strum_discover(target, list, 0);

    if (list->count == before) {
      LOGCIE_WARN("No .tspec files found under '%s'", target);
    }

    return 1;
  }

  return strum_list_push(list, target);
}

// NOTE: two .tspec files in one directory would fight over that directory's
// single .side_effects, which each run wipes and recreates. Sorting puts
// entries from the same directory next to each other, so adjacent pairs are
// the only comparison needed.
static uint8_t strum_check_unique_dirs(const StrumFileList *list) {
  assert(list);

  uint8_t ok = 1;

  for (size_t i = 1; i < list->count; i++) {
    char prev_dir[STRUM_MAX_PATH];
    char curr_dir[STRUM_MAX_PATH];

    if (!strum_dir_of(list->paths[i - 1], prev_dir, sizeof(prev_dir))) {
      continue;
    }

    if (!strum_dir_of(list->paths[i], curr_dir, sizeof(curr_dir))) {
      continue;
    }

    if (strcmp(prev_dir, curr_dir) == 0) {
      LOGCIE_ERROR("'%s' and '%s' are in the same directory", list->paths[i - 1], list->paths[i]);
      LOGCIE_ERROR("Each .tspec file needs its own directory: they would share (and wipe) one %s", STRUM_SIDE_EFFECTS_DIRNAME);
      ok = 0;
    }
  }

  return ok;
}

// ============================================================================
// Reporting
// ============================================================================

static void strum_outcome_merge(StrumOutcome *dst, const StrumOutcome *src) {
  assert(dst);
  assert(src);

  dst->tests_run += src->tests_run;
  dst->tests_passed += src->tests_passed;
  dst->tests_skipped += src->tests_skipped;
  dst->tests_failed += src->tests_failed;
  dst->commands_run += src->commands_run;
  dst->commands_skipped += src->commands_skipped;
}

static void strum_print_summary(const StrumSuite *suite) {
  assert(suite);

  LOGCIE_INFO(" ");
  LOGCIE_INFO("==================== summary ====================");
  LOGCIE_INFO("files:    %zu total, %zu could not be run (format/setup errors)", suite->files_total, suite->files_errored);

  if (strum_dry_run) {
    LOGCIE_INFO("tests:    %zu found, none run (--dry-run)", suite->totals.tests_run);
    LOGCIE_INFO("commands: %zu found, none run", suite->totals.commands_skipped);
    return;
  }

  LOGCIE_INFO("tests:    %zu total, %zu passed, %zu failed, %zu skipped", suite->totals.tests_run, suite->totals.tests_passed, suite->totals.tests_failed, suite->totals.tests_skipped);
  LOGCIE_INFO("commands: %zu executed, %zu skipped", suite->totals.commands_run, suite->totals.commands_skipped);
}

// ============================================================================
// Logging setup
// ============================================================================

static uint8_t strum_color_from_name(const char *name) {
  assert(name);

  if (strcmp(name, "always") == 0) {
    return 1;
  }

  if (strcmp(name, "never") == 0) {
    return 0;
  }

  return strum_is_terminal(stdout);
}

static uint8_t strum_log_filter(const void *data, Logcie_Log *log) {
  const Logcie_LogLevel *min_level = (const Logcie_LogLevel *)data;

  if (!log->module || log->level < *min_level) {
    return 0;
  }

  if (strcmp(log->module, "optly") == 0) {
    return 1;
  }

  // NOTE: matches "STRUM" and "STRUM:<label>" alike, since the part after the
  // colon is a display label rather than a different module.
  size_t len = strlen(LOGCIE_MODULE);

  return strncmp(log->module, LOGCIE_MODULE, len) == 0 && (log->module[len] == '\0' || log->module[len] == ':');
}

static const char *strum_level_labels[] = {"TRACE", "DEBUG", "VERB", "INFO", "WARN", "ERROR", "FATAL"};

static const char *strum_level_colors[] = {
  LOGCIE_COLOR_GRAY,
  LOGCIE_COLOR_GRAY,
  LOGCIE_COLOR_GRAY,
  LOGCIE_COLOR_BLUE,
  LOGCIE_COLOR_YELLOW,
  LOGCIE_COLOR_RED,
  LOGCIE_COLOR_BRIGHT_RED,
};

STRUM_ASSERT_ALL_CASES(Count_LOGCIE_LEVEL, 7);
_Static_assert(sizeof(strum_level_labels) / sizeof(strum_level_labels[0]) == Count_LOGCIE_LEVEL, "strum_level_labels is missing a level");
_Static_assert(sizeof(strum_level_colors) / sizeof(strum_level_colors[0]) == Count_LOGCIE_LEVEL, "strum_level_colors is missing a level");

// NOTE: a label that names a real level borrows that level's colour, so an
// "INFO:" detail line reads as info even though it was logged at WARN to get
// past -q. Anything else falls back to the colour of the level it was logged at.
static const char *strum_label_color(const char *label, Logcie_LogLevel level) {
  assert(label);
  assert(level < Count_LOGCIE_LEVEL);

  for (size_t i = 0; i < Count_LOGCIE_LEVEL; i++) {
    if (strcmp(label, strum_level_labels[i]) == 0) {
      return strum_level_colors[i];
    }
  }

  return strum_level_colors[level];
}

// NOTE: logcie's own formatter takes the label from log.level, so a pseudo
// label like NOTE cannot be expressed through it. Everything after a ':' in
// the module is treated as a display label here, which lets a line's label be
// chosen independently of the severity that decides whether it prints at all.
static size_t strum_log_formatter(Logcie_Writer *writer, void *user_data, Logcie_Log log) {
  (void)user_data;

  assert(writer);
  assert(writer->data);
  assert(log.level < Count_LOGCIE_LEVEL);

  char        module[64] = {0};
  const char *label      = NULL;

  if (log.module) {
    const char *colon = strchr(log.module, ':');

    if (colon) {
      size_t len = (size_t)(colon - log.module);

      if (len >= sizeof(module)) {
        len = sizeof(module) - 1;
      }

      memcpy(module, log.module, len);
      label = colon + 1;
    } else {
      snprintf(module, sizeof(module), "%s", log.module);
    }
  }

  if (!label || *label == '\0') {
    label = strum_level_labels[log.level];
  }

  char tag[16];
  snprintf(tag, sizeof(tag), "%s:", label);

  const char *dim   = strum_color ? LOGCIE_COLOR_GRAY : "";
  const char *color = strum_color ? strum_label_color(label, log.level) : "";
  const char *reset = strum_color ? LOGCIE_COLOR_RESET : "";

  // NOTE: anything written while a test is being captured is detail belonging
  // to that test, so it is indented here rather than at every call site.
  char prefix[128];
  int  prefix_len = snprintf(prefix, sizeof(prefix), "%s[%s]%s %s%-7s%s%s", dim, module, reset, color, tag, reset, strum_active_report ? "    " : "");

  if (prefix_len < 0) {
    return 0;
  }

  if ((size_t)prefix_len >= sizeof(prefix)) {
    prefix_len = (int)sizeof(prefix) - 1;
  }

  // NOTE: logcie wants one write per line, so the line is built whole. Most
  // fit on the stack; a long one (an escaped blob) goes to the heap.
  char   stack_line[1024];
  char  *line    = stack_line;
  size_t cap     = sizeof(stack_line) - (size_t)prefix_len - 1;
  size_t msg_len = logcie_render_message(stack_line + prefix_len, cap, &log);

  if (msg_len >= cap) {
    line = malloc((size_t)prefix_len + msg_len + 2);

    if (!line) {
      line    = stack_line;
      msg_len = cap - 1;
    } else {
      logcie_render_message(line + prefix_len, msg_len + 1, &log);
    }
  }

  memcpy(line, prefix, (size_t)prefix_len);
  line[prefix_len + msg_len] = '\n';

  size_t written = writer->write(writer->data, &log, line, (size_t)prefix_len + msg_len + 1);

  if (line != stack_line) {
    free(line);
  }

  return written;
}

static Logcie_Sink strum_sink = {
  .formatter = {strum_log_formatter, NULL},
  .writer    = {strum_log_writer, NULL, NULL},
  .filter    = {strum_log_filter, &strum_min_level},
};

static Logcie_LogLevel strum_level_from_name(const char *name) {
  STRUM_ASSERT_ALL_CASES(Count_LOGCIE_LEVEL, 7);

  assert(name);

  if (strcmp(name, "trace") == 0) return LOGCIE_LEVEL_TRACE;
  if (strcmp(name, "debug") == 0) return LOGCIE_LEVEL_DEBUG;
  if (strcmp(name, "verbose") == 0) return LOGCIE_LEVEL_VERBOSE;
  if (strcmp(name, "info") == 0) return LOGCIE_LEVEL_INFO;
  if (strcmp(name, "warn") == 0) return LOGCIE_LEVEL_WARN;
  if (strcmp(name, "error") == 0) return LOGCIE_LEVEL_ERROR;
  if (strcmp(name, "fatal") == 0) return LOGCIE_LEVEL_FATAL;

  return LOGCIE_LEVEL_INFO;
}

static void strum_log_init(void) {
  // NOTE: everything goes to one stream because a test runner's log is its
  // report, and splitting it across stdout/stderr interleaves unpredictably.
  strum_sink.writer.data = stdout;
  strum_color            = strum_color_from_name("auto");

  // NOTE: logcie starts with a default sink of its own.
  logcie_remove_all_sinks();
  logcie_add_sink(&strum_sink);
}

// ============================================================================
// Entry point
// ============================================================================

int32_t main(int32_t argc, char **argv) {
#ifdef _WIN32
  // NOTE: text mode would turn every "\n" strum prints into "\r\n", and
  // --noescape is meant to print blob bytes as they are.
  _setmode(_fileno(stdout), _O_BINARY);
  _setmode(_fileno(stderr), _O_BINARY);
#endif

  strum_log_init();

  OptlyFlag flags[] = {
    optly_flag_enum("log-level", 'l', "Minimum log level", optly_enum_values("info", "trace", "debug", "verbose", "info", "warn", "error", "fatal")),
    optly_flag_bool("verbose", 'v', "Shorthand for --log-level verbose", .value.as_bool = false),
    optly_flag_bool("quiet", 'q', "Shorthand for --log-level warn", .value.as_bool = false),
    optly_flag_enum("color", 'c', "When to colour output", optly_enum_values("auto", "auto", "always", "never")),
    optly_flag_bool("noescape", 'n', "Do not escape blob content", .value.as_bool = false),
    optly_flag_bool("gitignore", 0, "Generate .gitignore entry for .side_effects folder", .value.as_bool = false),
    optly_flag_bool("dry-run", 'r', "Parse and check every file, but run nothing", .value.as_bool = false),
    optly_flag_string("platform", 0, "Run as if on this platform: linux, macos, freebsd, netbsd, openbsd or windows", .value.as_string = NULL),
    optly_flag_bool("pedantic", 0, "Warn about what still works but is outdated", .value.as_bool = false),
    optly_flag_string("tspec-version", 0, "Read every file as this .tspec version (1 or 2), whatever it declares", .value.as_string = NULL),
    OPTLY_NULL_FLAG,
  };

  OptlyPositional positionals[] = {
    optly_positional("target", "A .tspec file or a directory to search (default: " STRUM_DEFAULT_TARGET ")", .min = 0, .max = 0),
    OPTLY_NULL_POSITIONAL,
  };

  OptlyCommand cmd = {
    .name        = NULL,
    .description = "strum -- run .tspec test files",
    .flags       = flags,
    .commands    = NULL,
    .positionals = positionals,
  };

  OptlyErrors errs = optly_parse_args(argc, argv, &cmd, STRUM_VERSION);

  if (optly_errors_count(&errs) > 0) {
    for (size_t i = 0; i < optly_errors_count(&errs); i++) {
      OptlyError err = optly_errors_at(&errs, i);
      LOGCIE_ERROR("%s%s%s", optly_error_message(err.kind), err.arg ? ": " : "", err.arg ? err.arg : "");
    }

    optly_usage(&cmd);
    return STRUM_EXIT_USAGE;
  }

  strum_min_level = strum_level_from_name(optly_flag_value_enum(&cmd, "log-level"));

  if (optly_flag_value_bool(&cmd, "verbose")) {
    strum_min_level = LOGCIE_LEVEL_VERBOSE;
  }

  if (optly_flag_value_bool(&cmd, "quiet")) {
    strum_min_level = LOGCIE_LEVEL_WARN;
  }

  if (optly_flag_value_bool(&cmd, "noescape")) {
    strum_noescape = 1;
  }

  strum_color    = strum_color_from_name(optly_flag_value_enum(&cmd, "color"));
  strum_pedantic = optly_flag_value_bool(&cmd, "pedantic") ? 1 : 0;
  strum_dry_run  = optly_flag_value_bool(&cmd, "dry-run") ? 1 : 0;

  const char *platform = optly_flag_value_string(&cmd, "platform");

  if (platform) {
    const StrumPlatform *found = NULL;

    for (size_t i = 0; i < sizeof(strum_platforms) / sizeof(strum_platforms[0]); i++) {
      if (strcmp(strum_platforms[i].name, platform) == 0) {
        found = &strum_platforms[i];
      }
    }

    if (!found) {
      LOGCIE_ERROR("Unknown platform '%s': it is one of linux, macos, freebsd, netbsd, openbsd and windows", platform);
      return STRUM_EXIT_USAGE;
    }

    strum_platform = *found;
  }

  const char *tspec_version = optly_flag_value_string(&cmd, "tspec-version");

  if (tspec_version) {
    int32_t     version = 0;
    const char *end     = NULL;

    if (!tspec_scan_int(tspec_version, &version, &end) || *end != '\0' || version < 1 || version > STRUM_TSPEC_VERSION_MAX) {
      LOGCIE_ERROR("--tspec-version must be 1 to %d, not '%s'", STRUM_TSPEC_VERSION_MAX, tspec_version);
      return STRUM_EXIT_USAGE;
    }

    strum_tspec_version = (uint32_t)version;
  }

  if (optly_flag_value_bool(&cmd, "gitignore")) {
    printf("**/.side_effects/\n");
    return 0;
  }

  LOGCIE_VERBOSE("strum %s starting on %s (%s)", STRUM_VERSION, strum_platform.name, strum_platform.family);

  StrumFileList    list    = {0};
  OptlyPositional *targets = optly_get_positional(&cmd, "target");

  if (!targets || targets->count == 0) {
    if (!strum_collect_target(STRUM_DEFAULT_TARGET, &list, 0)) {
      return STRUM_EXIT_ERROR;
    }
  } else {
    for (size_t i = 0; i < targets->count; i++) {
      if (!strum_collect_target(targets->values[i], &list, 1)) {
        return STRUM_EXIT_ERROR;
      }
    }
  }

  // NOTE: sorted so an unchanged tree reports in the same order every run.
  qsort(list.paths, list.count, STRUM_MAX_PATH, strum_path_cmp);

  if (!strum_check_unique_dirs(&list)) {
    return STRUM_EXIT_ERROR;
  }

  if (list.count == 0) {
    LOGCIE_WARN("Nothing to run");
    return STRUM_EXIT_OK;
  }

  StrumSuite suite = {0};

  // NOTE: this loop is the seam a thread pool would replace. Each iteration is
  // independent: its own runner, its own outcome, merged only afterwards.
  //
  // NOTE: static so the runner's few megabytes of capture buffer live in .bss
  // rather than on the stack. Giving each worker one of these is the single
  // line that changes when this loop grows threads.
  static StrumRunner runner;

  for (size_t i = 0; i < list.count; i++) {
    LOGCIE_VERBOSE("==================== %s ====================", list.paths[i]);
    suite.files_total++;

    if (!strum_run_file(list.paths[i], &runner)) {
      suite.files_errored++;
      LOGCIE_ERROR("'%s' did not complete (format/setup error)", list.paths[i]);
    }

    strum_outcome_merge(&suite.totals, &runner.outcome);
  }

  strum_print_summary(&suite);

  fflush(stdout);
  fflush(stderr);

  if (suite.files_errored > 0) {
    return STRUM_EXIT_ERROR;
  }

  return suite.totals.tests_failed == 0 ? STRUM_EXIT_OK : STRUM_EXIT_TESTS_FAILED;
}
