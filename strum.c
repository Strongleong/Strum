/**
 * strum -- a test runner for the .tspec format.
 *
 * Execution model is a single streaming pass:
 *
 *   FILE * -> read line -> accumulate current command -> at the next
 *   :command / :test / EOF boundary: execute, validate, discard, continue.
 *
 * Naming: tspec_ and Tspec name things defined by the .tspec format itself,
 * strum_ and Strum name this runner's own policy.
 */

#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE   700

// NOTE: MinGW's default printf is msvcrt's, which does not know %zu.
#define __USE_MINGW_ANSI_STDIO 1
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
// NOTE: wingdi.h defines ERROR, which breaks OPTLY_LOG(ERROR, ...).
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
// NOTE: optly's default is -v, which is --verbose here.
#define OPTLY_VERSION_SHORT_FLAG 'V'
#define OPTLY_NO_EXIT
#define OPTLY_IMPLEMENTATION
#include "./thirdparty/optly.h"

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

#define STRUM_ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

#define STRUM_NOTE(...)   LOGCIE_WARN_MOD(LOGCIE_MODULE ":NOTE", __VA_ARGS__)
#define STRUM_DETAIL(...) LOGCIE_WARN_MOD(LOGCIE_MODULE ":INFO", __VA_ARGS__)

#define STRUM_EXIT_OK           0
#define STRUM_EXIT_TESTS_FAILED 1
#define STRUM_EXIT_ERROR        2
#define STRUM_EXIT_USAGE        3

#define STRUM_TSPEC_VERSION_MAX 2

static Logcie_LogLevel strum_min_level     = LOGCIE_LEVEL_INFO;
static uint8_t         strum_color         = 0;
static uint8_t         strum_noescape      = 0;
static uint8_t         strum_pedantic      = 0;
static uint8_t         strum_dry_run       = 0;
static uint32_t        strum_tspec_version = 0;

typedef struct StrumPlatform {
  const char *name;
  const char *family;
} StrumPlatform;

#define STRUM_PLATFORM_NAMES "linux, macos, freebsd, netbsd, openbsd or windows"

static const StrumPlatform strum_platforms[] = {
  {"linux", "posix"},
  {"macos", "posix"},
  {"freebsd", "posix"},
  {"netbsd", "posix"},
  {"openbsd", "posix"},
  {"windows", "dos"},
};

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

typedef struct TspecBlob {
  uint8_t data[TSPEC_MAX_BLOB_SIZE + 1];
  size_t  size;
} TspecBlob;

typedef struct TspecFile {
  char      path[STRUM_MAX_PATH];
  TspecBlob content;
} TspecFile;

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

typedef struct TspecAssertion {
  TspecAssertionType type;
  uint32_t           line;
  uint8_t            text;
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

  uint8_t executable_rank;
  uint8_t args_rank;
  uint8_t timeout_rank;

  TspecAssertion assertions[TSPEC_MAX_ASSERTIONS];
  size_t         assertion_count;
} TspecCommand;

typedef struct StrumMatcher {
  const TspecAssertion *assertion;
  const TspecBlob      *expected;
  uint8_t               contains;
  uint8_t               text;

  size_t  offset;
  size_t  diverged_at;
  uint8_t diverged;
  uint8_t excess;
  uint8_t found;
} StrumMatcher;

// NOTE: keeps the last `overlap` bytes of a read, for a substring split across two reads.
typedef struct StrumWindow {
  uint8_t data[TSPEC_MAX_BLOB_SIZE + STRUM_READ_CHUNK];
  size_t  size;
  size_t  overlap;
} StrumWindow;

typedef struct StrumStream {
  const char *name;

  StrumMatcher matchers[TSPEC_MAX_ASSERTIONS];
  size_t       matcher_count;

  StrumWindow blob_window;
  StrumWindow text_window;
  uint8_t     has_text;
  uint8_t     pending_cr;
  size_t      text_total;

  uint8_t head[STRUM_STREAM_HEAD_SIZE + 1];
  size_t  head_size;
  uint8_t shown;

  size_t total;
} StrumStream;

typedef enum StrumChildStage {
  STRUM_CHILD_OK = 0,
  STRUM_CHILD_CHDIR,
  STRUM_CHILD_STDIN,
  STRUM_CHILD_EXEC,
  StrumChildStage_Count,
} StrumChildStage;

static const char *const strum_child_stage_failures[] = {
  [STRUM_CHILD_OK]    = "start",
  [STRUM_CHILD_CHDIR] = "enter the test directory",
  [STRUM_CHILD_STDIN] = "open the null device for stdin",
  [STRUM_CHILD_EXEC]  = "execute",
};

static_assert(StrumChildStage_Count == 4, "strum_child_stage_failures is missing a stage");

typedef struct StrumChildReport {
  int32_t stage;
  int32_t error;
} StrumChildReport;

typedef struct StrumExecResult {
  int32_t return_code;
  uint8_t timed_out;

  StrumChildReport start_failure;

  StrumStream out;
  StrumStream err;
} StrumExecResult;

// NOTE: makes both TspecDirectiveId and tspec_directives. Columns: id, tag, version that added it, :text.
#define TSPEC_DIRECTIVES(X)                             \
  X(TEST, "test", 1, 0)                                 \
  X(COMMAND, "command", 1, 0)                           \
  X(EXECUTABLE, "blob executable", 1, 0)                \
  X(ARGS, "blob args", 1, 0)                            \
  X(TIMEOUT_MS, "int timeout_ms", 1, 0)                 \
  X(RETURN, "int return", 1, 0)                         \
  X(STDIN, "blob stdin", 1, 0)                          \
  X(STDOUT, "blob stdout", 1, 0)                        \
  X(STDERR, "blob stderr", 1, 0)                        \
  X(STDOUT_CONTAINS, "blob stdout_contains", 1, 0)      \
  X(STDERR_CONTAINS, "blob stderr_contains", 1, 0)      \
  X(TEXT_STDOUT, "text stdout", 2, 1)                   \
  X(TEXT_STDERR, "text stderr", 2, 1)                   \
  X(TEXT_STDOUT_CONTAINS, "text stdout_contains", 2, 1) \
  X(TEXT_STDERR_CONTAINS, "text stderr_contains", 2, 1) \
  X(FILE, "file", 1, 0)                                 \
  X(FILE_CONTAINS, "file_contains", 1, 0)               \
  X(FILE_BLOB, "file_blob", 2, 0)                       \
  X(FILE_TEXT, "file_text", 2, 1)                       \
  X(FILE_MISSING, "file_missing", 1, 0)                 \
  X(VERSION, "version", 1, 0)                           \
  X(ONLY, "only", 2, 0)                                 \
  X(SKIP, "skip", 2, 0)

typedef enum TspecDirectiveId {
#define X(id, tag, since, text) TSPEC_DIR_##id,
  TSPEC_DIRECTIVES(X) TspecDirectiveId_Count,
#undef X
} TspecDirectiveId;

typedef struct TspecDirectiveDef {
  TspecDirectiveId id;
  const char      *tag;
  size_t           tag_len;
  uint32_t         since;
  uint8_t          text;
} TspecDirectiveDef;

typedef struct TspecReader {
  FILE       *file;
  const char *path;
  uint32_t    line_number;
  uint8_t     failed;
  char        line[TSPEC_MAX_LINE_SIZE];
} TspecReader;

typedef struct StrumReport {
  char    data[STRUM_REPORT_SIZE];
  size_t  size;
  uint8_t overflowed;
} StrumReport;

typedef struct StrumTotals {
  size_t files;
  size_t files_errored;
  size_t tests;
  size_t tests_passed;
  size_t tests_failed;
  size_t tests_skipped;
  size_t commands_run;
  size_t commands_skipped;
} StrumTotals;

static StrumTotals strum_totals;

typedef struct StrumRunner {
  TspecReader reader;

  char base_dir[STRUM_MAX_PATH];
  char side_effects_dir[PATH_MAX];

  TspecCommand    cmd;
  StrumExecResult result;

  char     test_name[TSPEC_MAX_NAME_SIZE];
  uint32_t test_line;
  size_t   test_count;
  size_t   cmd_index;

  char     fail_cmd[TSPEC_MAX_NAME_SIZE];
  uint32_t fail_line;

  uint8_t have_test;
  uint8_t have_cmd;
  uint8_t test_failed;

  uint8_t test_off;
  uint8_t cmd_off;

  StrumReport report;

  // NOTE: 0 until the first line that is not blank.
  uint32_t version;
} StrumRunner;

typedef struct StrumFileList {
  char   paths[STRUM_MAX_SPEC_FILES][STRUM_MAX_PATH];
  size_t count;
} StrumFileList;

static const TspecDirectiveDef tspec_directives[] = {
#define X(id, tag, since, text) {TSPEC_DIR_##id, tag, sizeof(tag) - 1, since, text},
  TSPEC_DIRECTIVES(X)
#undef X
};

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

#ifdef _WIN32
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
#endif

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

// NOTE: with follow = 0 a symlink counts as a file, so strum_rm_rf never walks into its target.
static StrumPathKind strum_path_kind(const char *path, uint8_t follow) {
  assert(path);

#ifdef _WIN32
  DWORD attributes = GetFileAttributesA(path);

  if (attributes == INVALID_FILE_ATTRIBUTES) {
    errno = strum_errno_from_win32(GetLastError());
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

// NOTE: on Windows a symlink to a directory only goes away with _rmdir.
static int32_t strum_remove_file(const char *path) {
#ifdef _WIN32
  return remove(path) == 0 ? 0 : _rmdir(path);
#else
  return unlink(path);
#endif
}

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
    errno = strum_errno_from_win32(GetLastError());
    return 0;
  }

  dir->has_entry = 1;
  return 1;
#else
  dir->dir = opendir(path);
  return dir->dir != NULL;
#endif
}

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

static const char *tspec_skip_ws(const char *s) {
  assert(s);

  while (*s == ' ' || *s == '\t') {
    s++;
  }

  return s;
}

static uint8_t tspec_scan_number(const char *s, long min, long max, long *out, const char **end_out) {
  assert(s);
  assert(out);
  assert(end_out);

  char *end = NULL;
  errno     = 0;
  *out      = strtol(s, &end, 10);
  *end_out  = end;

  return end != s && errno != ERANGE && *out >= min && *out <= max;
}

static uint8_t tspec_parse_int_field(const char *s, int32_t *out) {
  long        value;
  const char *end;

  if (!tspec_scan_number(s, INT32_MIN, INT32_MAX, &value, &end) || *end != '\0') {
    return 0;
  }

  *out = (int32_t)value;
  return 1;
}

static uint8_t tspec_parse_size_field(const char *s, size_t *out) {
  long        value;
  const char *end;

  if (!tspec_scan_number(s, 0, LONG_MAX, &value, &end) || *end != '\0') {
    return 0;
  }

  *out = (size_t)value;
  return 1;
}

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
    if (len >= 2 && reader->line[len - 2] == '\r') {
      LOGCIE_ERROR("%s:%u: CRLF line endings are not allowed", reader->path, reader->line_number);
      reader->failed = 1;
      return NULL;
    }

    reader->line[len - 1] = '\0';
    return reader->line;
  }

  if (!feof(reader->file)) {
    LOGCIE_ERROR("%s:%u: Control line exceeds %d bytes", reader->path, reader->line_number, TSPEC_MAX_LINE_SIZE - 1);
    reader->failed = 1;
    return NULL;
  }

  return reader->line;
}

static uint8_t tspec_reader_read_payload(TspecReader *reader, size_t size, TspecBlob *out) {
  LOGCIE_TRACE("tspec_reader_read_payload(%p, %zu, %p)", (void *)reader, size, (void *)out);

  assert(reader);
  assert(reader->file);
  assert(out);

  if (size > TSPEC_MAX_BLOB_SIZE) {
    LOGCIE_ERROR("%s:%u: Payload of %zu bytes exceeds capacity of %d", reader->path, reader->line_number, size, TSPEC_MAX_BLOB_SIZE);
    STRUM_NOTE("raise TSPEC_MAX_BLOB_SIZE if a test legitimately needs a payload this large.");
    return 0;
  }

  if (fread(out->data, 1, size, reader->file) != size) {
    LOGCIE_ERROR("%s:%u: Payload is short: %s", reader->path, reader->line_number, feof(reader->file) ? "unexpected end of file" : strerror(errno));
    return 0;
  }

  out->data[size] = '\0';
  out->size       = size;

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

  reader->line_number++;

  LOGCIE_DEBUG("Read payload (%zu bytes): '%s'", size, out->data);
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

  return tspec_reader_read_payload(reader, size, out);
}

// NOTE: a tag ends at a space or "@", so ":file_contains" never matches ":file".
static const char *tspec_match_tag(const char *line, const TspecDirectiveDef *def, const char **at, size_t *at_len) {
  assert(line);
  assert(def);
  assert(at);
  assert(at_len);

  if (*line != ':') {
    return NULL;
  }

  line++;

  if (strncmp(line, def->tag, def->tag_len) != 0) {
    return NULL;
  }

  line += def->tag_len;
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

  for (size_t i = 0; i < STRUM_ARRAY_LEN(tspec_directives); i++) {
    const char *rest = tspec_match_tag(line, &tspec_directives[i], at, at_len);

    if (rest) {
      *rest_out = rest;
      return &tspec_directives[i];
    }
  }

  return NULL;
}

static TspecAssertion *tspec_cmd_next_assertion(const TspecReader *reader, TspecCommand *cmd, TspecAssertionType type) {
  assert(reader);
  assert(cmd);

  if (cmd->assertion_count >= TSPEC_MAX_ASSERTIONS) {
    LOGCIE_ERROR("%s:%u: Too many assertions in command '%s' (max %d)", reader->path, reader->line_number, cmd->name, TSPEC_MAX_ASSERTIONS);
    return NULL;
  }

  TspecAssertion *assertion = &cmd->assertions[cmd->assertion_count];

  memset(assertion, 0, sizeof(*assertion));
  assertion->type = type;
  assertion->line = reader->line_number;

  return assertion;
}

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

  assert(reader);
  assert(cmd);
  assert(rest);

  TspecAssertion *assertion = tspec_cmd_next_assertion(reader, cmd, type);

  if (!assertion || !tspec_reader_read_blob_field(reader, rest, &assertion->value.as_blob)) {
    return 0;
  }

  assertion->text = text;

  if (text && !tspec_check_text(reader, assertion->line, &assertion->value.as_blob)) {
    return 0;
  }

  cmd->assertion_count++;
  return 1;
}

static uint8_t tspec_parse_file_assertion(TspecReader *reader, TspecCommand *cmd, const TspecDirectiveDef *def, const char *rest, TspecAssertionType type) {
  LOGCIE_TRACE("tspec_parse_file_assertion(%p, %p, \"%s\", \"%s\", %d)", (void *)reader, (void *)cmd, def->tag, rest, type);

  assert(reader);
  assert(cmd);
  assert(def);
  assert(rest);

  TspecAssertion *assertion = tspec_cmd_next_assertion(reader, cmd, type);

  if (!assertion) {
    return 0;
  }

  TspecFile  *file = &assertion->value.as_file;
  long        size;
  const char *path;

  if (!tspec_scan_number(rest, 0, sizeof(file->path) - 1, &size, &path) || *path != ' ' || strlen(path + 1) < (size_t)size) {
    LOGCIE_ERROR("%s:%u: :%s needs a byte count, a space and a path that long", reader->path, reader->line_number, def->tag);
    return 0;
  }

  memcpy(file->path, path + 1, (size_t)size);
  file->path[size] = '\0';
  rest             = path + 1 + size;

  LOGCIE_DEBUG("Parsed file path: '%s'", file->path);

  if (type == TSPEC_ASSERT_FILE_CONTAINS) {
    size_t content_size = 0;

    if (*rest != ' ') {
      LOGCIE_ERROR("%s:%u: %s is missing its content size", reader->path, reader->line_number, def->tag);
      return 0;
    }

    if (!tspec_parse_size_field(rest + 1, &content_size)) {
      LOGCIE_ERROR("%s:%u: Invalid content size '%s' for %s", reader->path, reader->line_number, rest + 1, def->tag);
      return 0;
    }

    if (!tspec_reader_read_payload(reader, content_size, &file->content)) {
      return 0;
    }

    assertion->text = def->text;

    if (assertion->text && !tspec_check_text(reader, assertion->line, &file->content)) {
      return 0;
    }
  }

  cmd->assertion_count++;
  return 1;
}

static uint8_t tspec_parse_command_field(TspecReader *reader, TspecCommand *cmd, const TspecDirectiveDef *def, const char *rest) {
  LOGCIE_TRACE("tspec_parse_command_field(%p, %p, \"%s\", \"%s\")", (void *)reader, (void *)cmd, def->tag, rest);

  assert(reader);
  assert(cmd);
  assert(def);
  assert(rest);

  static_assert(TspecDirectiveId_Count == 23, "a new directive needs a case here");
  switch (def->id) {
    case TSPEC_DIR_EXECUTABLE: {
      if (cmd->executable.size > 0) {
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
      TspecAssertion *assertion = tspec_cmd_next_assertion(reader, cmd, TSPEC_ASSERT_RETURN);

      if (!assertion) {
        return 0;
      }

      if (!tspec_parse_int_field(rest, &assertion->value.as_int)) {
        LOGCIE_ERROR("%s:%u: Invalid return value '%s'", reader->path, reader->line_number, rest);
        return 0;
      }

      cmd->assertion_count++;
      return 1;
    }

    case TSPEC_DIR_STDIN: {
      LOGCIE_ERROR("%s:%u: stdin is reserved by the format and not supported", reader->path, reader->line_number);
      return 0;
    }

    case TSPEC_DIR_TEXT_STDOUT:
    case TSPEC_DIR_STDOUT:               return tspec_parse_blob_assertion(reader, cmd, rest, TSPEC_ASSERT_STDOUT, def->text);
    case TSPEC_DIR_TEXT_STDERR:
    case TSPEC_DIR_STDERR:               return tspec_parse_blob_assertion(reader, cmd, rest, TSPEC_ASSERT_STDERR, def->text);
    case TSPEC_DIR_TEXT_STDOUT_CONTAINS:
    case TSPEC_DIR_STDOUT_CONTAINS:      return tspec_parse_blob_assertion(reader, cmd, rest, TSPEC_ASSERT_STDOUT_CONTAINS, def->text);
    case TSPEC_DIR_TEXT_STDERR_CONTAINS:
    case TSPEC_DIR_STDERR_CONTAINS:      return tspec_parse_blob_assertion(reader, cmd, rest, TSPEC_ASSERT_STDERR_CONTAINS, def->text);

    case TSPEC_DIR_FILE:                 return tspec_parse_file_assertion(reader, cmd, def, rest, TSPEC_ASSERT_FILE);
    case TSPEC_DIR_FILE_BLOB:
    case TSPEC_DIR_FILE_TEXT:
    case TSPEC_DIR_FILE_CONTAINS:        return tspec_parse_file_assertion(reader, cmd, def, rest, TSPEC_ASSERT_FILE_CONTAINS);
    case TSPEC_DIR_FILE_MISSING:         return tspec_parse_file_assertion(reader, cmd, def, rest, TSPEC_ASSERT_FILE_MISSING);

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

static void strum_stream_init(StrumStream *stream, const char *name, const TspecCommand *cmd, TspecAssertionType exact_type, TspecAssertionType contains_type) {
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

    StrumMatcher *matcher = &stream->matchers[stream->matcher_count++];

    matcher->assertion = assertion;
    matcher->expected  = &assertion->value.as_blob;
    matcher->contains  = assertion->type == contains_type;
    matcher->text      = assertion->text;

    if (matcher->text) {
      stream->has_text = 1;
    }

    if (!matcher->contains) {
      continue;
    }

    if (matcher->expected->size == 0) {
      matcher->found = 1;
      continue;
    }

    StrumWindow *window = matcher->text ? &stream->text_window : &stream->blob_window;

    if (matcher->expected->size - 1 > window->overlap) {
      window->overlap = matcher->expected->size - 1;
    }
  }
}

static const StrumMatcher *strum_stream_matcher(const StrumStream *stream, const TspecAssertion *assertion) {
  assert(stream);
  assert(assertion);

  for (size_t i = 0; i < stream->matcher_count; i++) {
    if (stream->matchers[i].assertion == assertion) {
      return &stream->matchers[i];
    }
  }

  return NULL;
}

static void strum_matcher_feed_exact(StrumMatcher *matcher, const uint8_t *data, size_t size) {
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

static uint8_t strum_matcher_passed(const StrumMatcher *matcher) {
  assert(matcher);

  if (matcher->contains) {
    return matcher->found;
  }

  return !matcher->diverged && !matcher->excess && matcher->offset == matcher->expected->size;
}

static void strum_stream_match(StrumStream *stream, uint8_t text, const uint8_t *data, size_t size) {
  assert(stream);
  assert(data);
  assert(size <= STRUM_READ_CHUNK);

  StrumWindow *window    = text ? &stream->text_window : &stream->blob_window;
  uint8_t      searching = 0;

  for (size_t i = 0; i < stream->matcher_count; i++) {
    StrumMatcher *matcher = &stream->matchers[i];

    if (matcher->text != text) {
      continue;
    }

    if (!matcher->contains) {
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
    StrumMatcher *matcher = &stream->matchers[i];

    if (matcher->text != text || !matcher->contains || matcher->found) {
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

static void strum_stream_match_text(StrumStream *stream, const uint8_t *data, size_t size) {
  stream->text_total += size;
  strum_stream_match(stream, 1, data, size);
}

static void strum_stream_feed(StrumStream *stream, const uint8_t *data, size_t size) {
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

  // NOTE: on its own, so that `text` below never needs more than `size` bytes.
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

static void strum_stream_finish(StrumStream *stream) {
  assert(stream);

  if (stream->pending_cr) {
    stream->pending_cr = 0;
    strum_stream_match_text(stream, (const uint8_t *)"\r", 1);
  }
}

static_assert(TSPEC_MAX_ARGV >= 2, "argv needs room for the executable and its NULL");

static uint8_t strum_build_argv(const TspecCommand *cmd, char storage[][TSPEC_MAX_ARG_SIZE], char *argv[TSPEC_MAX_ARGV]) {
  assert(cmd);
  assert(storage);
  assert(argv);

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

    if (argc + 1 >= TSPEC_MAX_ARGV) {
      LOGCIE_ERROR("Command '%s' has too many arguments (max %d)", cmd->name, TSPEC_MAX_ARGV - 2);
      return 0;
    }

    char   *out      = storage[argc - 1];
    char   *out_end  = out + TSPEC_MAX_ARG_SIZE - 1;
    uint8_t in_quote = 0;

    argv[argc++] = out;

    while (p < end) {
      char c = (char)*p++;

      if (c == '"' && in_quote && p < end && *p == '"') {
        p++;
      } else if (c == '"') {
        in_quote = !in_quote;
        continue;
      } else if (c == ' ' && !in_quote) {
        break;
      }

      if (out >= out_end) {
        LOGCIE_ERROR("Argument in '%s' exceeds %d bytes", cmd->name, TSPEC_MAX_ARG_SIZE - 1);
        return 0;
      }

      *out++ = c;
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
// NOTE: CreateProcess takes one string, split again by the child: a quote in an argument is \",
// and backslashes before a quote are doubled. _spawnv quotes nothing, so it is no use.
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
      for (size_t n = 0; n < slashes; n++) {
        PUT('\\');
      }

      PUT('"');
    }
  }

  out[len] = '\0';
  return 1;

#undef PUT
}

#define STRUM_PIPE_SIZE             (64 * 1024)
#define STRUM_COMMAND_LINE_MAX_SIZE 32768

// NOTE: CreateProcess would look in System32 before PATH, where "bash" is WSL's launcher.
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

      for (size_t i = 0; i < STRUM_ARRAY_LEN(suffixes); i++) {
        if (snprintf(out, out_cap, "%s\\%s%s", dir, name, suffixes[i]) < (int)out_cap && strum_path_kind(out, 1) == STRUM_PATH_FILE) {
          return 1;
        }
      }
    }

    path += len + (path[len] == ';');
  }

  return 0;
}

static uint8_t strum_pipe_drain(HANDLE pipe, StrumStream *stream) {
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

static void strum_start_failed(StrumExecResult *result, StrumChildStage stage, DWORD error) {
  LOGCIE_DEBUG("Windows error %lu", (unsigned long)error);
  result->start_failure.stage = stage;
  result->start_failure.error = strum_errno_from_win32(error);
}

static uint8_t strum_spawn(const TspecCommand *cmd, char *argv[], const char *base_dir, StrumExecResult *result) {
  char command_line[STRUM_COMMAND_LINE_MAX_SIZE];

  if (!strum_build_command_line(argv, command_line, sizeof(command_line))) {
    LOGCIE_ERROR("Command line for '%s' is longer than Windows allows", cmd->name);
    return 0;
  }

  LOGCIE_DEBUG("Command line: '%s'", command_line);

  char application[PATH_MAX];

  if (!strum_resolve_executable(argv[0], base_dir, application, sizeof(application))) {
    strum_start_failed(result, STRUM_CHILD_EXEC, ERROR_FILE_NOT_FOUND);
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

  // NOTE: the child must not inherit the read ends, or the pipes never look empty.
  SetHandleInformation(p.out_read, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(p.err_read, HANDLE_FLAG_INHERIT, 0);

  p.null_in = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, NULL);

  if (p.null_in == INVALID_HANDLE_VALUE) {
    strum_start_failed(result, STRUM_CHILD_STDIN, GetLastError());
    strum_win_process_close(&p);
    return 1;
  }

  // NOTE: a job holds the whole tree, so a timeout also kills grandchildren.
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

  // NOTE: suspended until it is in the job, so nothing it starts escapes the job.
  if (!CreateProcessA(application, command_line, NULL, NULL, TRUE, CREATE_SUSPENDED, NULL, base_dir, &startup, &info)) {
    DWORD error = GetLastError();
    strum_start_failed(result, error == ERROR_DIRECTORY ? STRUM_CHILD_CHDIR : STRUM_CHILD_EXEC, error);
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

  strum_close_handle(&p.out_write);
  strum_close_handle(&p.err_write);
  strum_close_handle(&p.null_in);

  uint64_t start_ms = strum_time_ms();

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

      if ((uint64_t)cmd->timeout_ms - elapsed_ms < wait_ms) {
        wait_ms = (DWORD)((uint64_t)cmd->timeout_ms - elapsed_ms);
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

  strum_win_process_close(&p);
  return 1;
}
#else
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

static void strum_stream_drain(int32_t fd, StrumStream *stream) {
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

// NOTE: between fork and exec only write() is safe, so the parent reports.
static void strum_child_abort(int32_t report_fd, StrumChildStage stage) {
  StrumChildReport report;

  report.stage = (int32_t)stage;
  report.error = errno;

  ssize_t written = write(report_fd, &report, sizeof(report));
  (void)written;

  _exit(127);
}

enum { STRUM_PIPE_OUT,
       STRUM_PIPE_ERR,
       STRUM_PIPE_REPORT,
       STRUM_PIPE_COUNT };

static void strum_close_pipes(int32_t pipes[STRUM_PIPE_COUNT][2]) {
  for (size_t i = 0; i < STRUM_PIPE_COUNT; i++) {
    for (size_t end = 0; end < 2; end++) {
      if (pipes[i][end] != -1) {
        close(pipes[i][end]);
        pipes[i][end] = -1;
      }
    }
  }
}

static uint8_t strum_spawn(const TspecCommand *cmd, char *argv[], const char *base_dir, StrumExecResult *result) {
  int32_t pipes[STRUM_PIPE_COUNT][2] = {{-1, -1}, {-1, -1}, {-1, -1}};

  for (size_t i = 0; i < STRUM_PIPE_COUNT; i++) {
    if (pipe(pipes[i]) == -1) {
      LOGCIE_ERROR("pipe failed for '%s': %s", cmd->name, strerror(errno));
      strum_close_pipes(pipes);
      return 0;
    }
  }

  // NOTE: exec closes this end, so the parent reads EOF unless the child reports a failure.
  if (fcntl(pipes[STRUM_PIPE_REPORT][1], F_SETFD, FD_CLOEXEC) == -1) {
    LOGCIE_ERROR("fcntl(FD_CLOEXEC) failed for '%s': %s", cmd->name, strerror(errno));
    strum_close_pipes(pipes);
    return 0;
  }

  pid_t pid = fork();

  if (pid == -1) {
    LOGCIE_ERROR("fork failed for '%s': %s", cmd->name, strerror(errno));
    strum_close_pipes(pipes);
    return 0;
  }

  if (pid == 0) {
    int32_t report_fd = pipes[STRUM_PIPE_REPORT][1];
    int32_t null_fd   = open("/dev/null", O_RDONLY);

    if (null_fd == -1) {
      strum_child_abort(report_fd, STRUM_CHILD_STDIN);
    }

    dup2(null_fd, STDIN_FILENO);
    dup2(pipes[STRUM_PIPE_OUT][1], STDOUT_FILENO);
    dup2(pipes[STRUM_PIPE_ERR][1], STDERR_FILENO);
    close(null_fd);
    close(pipes[STRUM_PIPE_OUT][0]);
    close(pipes[STRUM_PIPE_OUT][1]);
    close(pipes[STRUM_PIPE_ERR][0]);
    close(pipes[STRUM_PIPE_ERR][1]);
    close(pipes[STRUM_PIPE_REPORT][0]);

    // NOTE: own process group, so a timeout kills the whole tree.
    setpgid(0, 0);

    if (chdir(base_dir) != 0) {
      strum_child_abort(report_fd, STRUM_CHILD_CHDIR);
    }

    execvp(argv[0], argv);
    strum_child_abort(report_fd, STRUM_CHILD_EXEC);
  }

  setpgid(pid, pid);

  int32_t out_fd    = pipes[STRUM_PIPE_OUT][0];
  int32_t err_fd    = pipes[STRUM_PIPE_ERR][0];
  int32_t report_fd = pipes[STRUM_PIPE_REPORT][0];

  close(pipes[STRUM_PIPE_OUT][1]);
  close(pipes[STRUM_PIPE_ERR][1]);
  close(pipes[STRUM_PIPE_REPORT][1]);

  ssize_t n;

  do {
    n = read(report_fd, &result->start_failure, sizeof(result->start_failure));
  } while (n == -1 && errno == EINTR);

  if (n != (ssize_t)sizeof(result->start_failure)) {
    result->start_failure.stage = STRUM_CHILD_OK;
  }

  close(report_fd);

  strum_set_nonblocking(out_fd);
  strum_set_nonblocking(err_fd);

  struct pollfd fds[2] = {{.fd = out_fd, .events = POLLIN}, {.fd = err_fd, .events = POLLIN}};

  int32_t  status   = 0;
  uint64_t start_ms = strum_time_ms();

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

      if ((uint64_t)cmd->timeout_ms - elapsed_ms < (uint64_t)wait_ms) {
        wait_ms = (int32_t)((uint64_t)cmd->timeout_ms - elapsed_ms);
      }
    }

    poll(fds, 2, wait_ms);

    strum_stream_drain(out_fd, &result->out);
    strum_stream_drain(err_fd, &result->err);

    pid_t reaped = waitpid(pid, &status, WNOHANG);

    if (reaped == pid) {
      break;
    }

    if (reaped == -1) {
      LOGCIE_ERROR("waitpid failed for '%s': %s", cmd->name, strerror(errno));
      close(out_fd);
      close(err_fd);
      return 0;
    }
  }

  strum_stream_drain(out_fd, &result->out);
  strum_stream_drain(err_fd, &result->err);

  close(out_fd);
  close(err_fd);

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

  return 1;
}
#endif

#ifdef _WIN32
#define STRUM_PATH_SEPARATORS "/\\"
#else
#define STRUM_PATH_SEPARATORS "/"
#endif

static void strum_report_start_failure(const TspecCommand *cmd, const char *base_dir, const StrumChildReport *failure) {
  assert(failure->stage > STRUM_CHILD_OK && failure->stage < StrumChildStage_Count);

  LOGCIE_ERROR("Command '%s' could not %s: %s", cmd->name, strum_child_stage_failures[failure->stage], strerror(failure->error));

  if (failure->stage != STRUM_CHILD_EXEC) {
    return;
  }

  LOGCIE_ERROR("  executable: '%s'", cmd->executable.data);

  if (strpbrk((const char *)cmd->executable.data, STRUM_PATH_SEPARATORS)) {
    STRUM_NOTE("that name contains a '/', so it is resolved relative to '%s', not against PATH.", base_dir);
  } else {
    STRUM_NOTE("that name has no '/', so it is looked up on PATH rather than in the test directory.");
  }
}

static uint8_t strum_execute_command(const TspecCommand *cmd, const char *base_dir, StrumExecResult *result) {
  LOGCIE_TRACE("strum_execute_command(%p, \"%s\", %p)", (void *)cmd, base_dir, (void *)result);

  assert(cmd);
  assert(base_dir);
  assert(result);

  result->return_code   = 0;
  result->timed_out     = 0;
  result->start_failure = (StrumChildReport){STRUM_CHILD_OK, 0};

  strum_stream_init(&result->out, "stdout", cmd, TSPEC_ASSERT_STDOUT, TSPEC_ASSERT_STDOUT_CONTAINS);
  strum_stream_init(&result->err, "stderr", cmd, TSPEC_ASSERT_STDERR, TSPEC_ASSERT_STDERR_CONTAINS);

  LOGCIE_VERBOSE("Executing: '%s%s%s'", cmd->executable.data, cmd->args.size > 0 ? " " : "", cmd->args.data);

  char *argv[TSPEC_MAX_ARGV];
  char  argv_storage[TSPEC_MAX_ARGV][TSPEC_MAX_ARG_SIZE];

  if (!strum_build_argv(cmd, argv_storage, argv)) {
    return 0;
  }

  for (size_t i = 0; argv[i] != NULL; i++) {
    LOGCIE_DEBUG("argv[%zu]: '%s'", i, argv[i]);
  }

  if (cmd->timeout_ms > 0) {
    LOGCIE_DEBUG("Waiting up to %dms for '%s'", cmd->timeout_ms, cmd->name);
  }

  if (!strum_spawn(cmd, argv, base_dir, result)) {
    return 0;
  }

  strum_stream_finish(&result->out);
  strum_stream_finish(&result->err);

  if (result->start_failure.stage != STRUM_CHILD_OK) {
    strum_report_start_failure(cmd, base_dir, &result->start_failure);
  }

  LOGCIE_DEBUG("stdout (%zu bytes): '%s'", result->out.total, result->out.head);
  LOGCIE_DEBUG("stderr (%zu bytes): '%s'", result->err.total, result->err.head);
  return 1;
}

static uint8_t strum_ends_with_newline(const uint8_t *data, size_t size) {
  return size > 0 && data[size - 1] == '\n';
}

static size_t strum_escape_bytes(const uint8_t *data, size_t size, char *out, size_t out_cap) {
  assert(data);
  assert(out);
  assert(out_cap > 0);

  size_t written = 0;

  for (size_t i = 0; i < size; i++) {
    char    escape[5];
    uint8_t byte = data[i];

    switch (byte) {
      case '\n': strcpy(escape, "\\n"); break;
      case '\r': strcpy(escape, "\\r"); break;
      case '\t': strcpy(escape, "\\t"); break;
      case '\\': strcpy(escape, "\\\\"); break;
      case '\'': strcpy(escape, "\\'"); break;
      default:
        if (byte < 0x20 || byte == 0x7f) {
          snprintf(escape, sizeof(escape), "\\x%02x", byte);
        } else {
          escape[0] = (char)byte;
          escape[1] = '\0';
        }

        break;
    }

    size_t len = strlen(escape);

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
    STRUM_NOTE("a negative code is a Windows status code, here 0x%08lX, which usually means the process crashed.", (unsigned long)(uint32_t)actual);
#else
    STRUM_NOTE("a negative code means the process was killed by signal %d.", -actual);
#endif
  }
}

static void strum_hint_file_path(const char *path, const char *base_dir, uint8_t expected_to_exist) {
  assert(path);
  assert(base_dir);

  STRUM_NOTE("paths are resolved against '%s', the .tspec file's own directory.", base_dir);

  if (strncmp(path, STRUM_SIDE_EFFECTS_DIRNAME "/", sizeof(STRUM_SIDE_EFFECTS_DIRNAME)) == 0) {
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

  for (size_t i = 0; i < STRUM_ARRAY_LEN(tspec_directives); i++) {
    const char *tag = tspec_directives[i].tag;

    if (strncmp(line + 1, tag, tspec_directives[i].tag_len) == 0) {
      STRUM_NOTE("':%s' takes its value after exactly one space.", tag);
      return;
    }
  }
}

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

static uint8_t strum_check_stream(const TspecAssertion *assertion, StrumExecResult *result) {
  assert(assertion);
  assert(result);

  const TspecBlob    *expected = &assertion->value.as_blob;
  uint8_t             is_out   = assertion->type == TSPEC_ASSERT_STDOUT || assertion->type == TSPEC_ASSERT_STDOUT_CONTAINS;
  StrumStream        *stream   = is_out ? &result->out : &result->err;
  const StrumMatcher *matcher  = strum_stream_matcher(stream, assertion);

  assert(matcher);

  if (strum_matcher_passed(matcher)) {
    return 1;
  }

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

  if (matcher->contains) {
    LOGCIE_ERROR("%s does not contain the expected substring", stream->name);
  } else if (expected->size != total) {
    LOGCIE_ERROR("%s mismatch: expected %zu bytes, got %zu", stream->name, expected->size, total);
  } else {
    LOGCIE_ERROR("%s mismatch: first difference at byte %zu", stream->name, matcher->diverged_at);
  }

  if (!matcher->contains && matcher->diverged && expected->size != total) {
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

  assert(assertion);
  assert(base_dir);

  const TspecFile *file = &assertion->value.as_file;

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

  FILE *f = fopen(full_path, "rb");

  if (!f) {
    LOGCIE_ERROR("Expected '%s' to exist: %s", file->path, strerror(errno));
    strum_hint_file_path(file->path, base_dir, 1);
    return 0;
  }

  long size = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;

  if (size < 0) {
    LOGCIE_ERROR("Could not read '%s': %s", file->path, strerror(errno));
    fclose(f);
    return 0;
  }

  rewind(f);

  // NOTE: text may hold a "\r" before every "\n", so up to twice the bytes can match.
  size_t most = assertion->text ? 2 * file->content.size : file->content.size;

  if ((size_t)size > most || (!assertion->text && (size_t)size != file->content.size)) {
    LOGCIE_ERROR("Size mismatch for '%s': expected %zu bytes, got %ld", file->path, file->content.size, size);

    if ((size_t)size == file->content.size + 1) {
      STRUM_NOTE("the file is exactly one byte longer, which is usually a trailing newline the declared size leaves out.");
    }

    fclose(f);
    return 0;
  }

  uint8_t actual[2 * TSPEC_MAX_BLOB_SIZE];
  size_t  got = fread(actual, 1, (size_t)size, f);
  fclose(f);

  if (assertion->text) {
    got = strum_text_from_bytes(actual, got);
  }

  if (got != file->content.size || memcmp(actual, file->content.data, got) != 0) {
    LOGCIE_ERROR("Content mismatch for '%s'", file->path);
    strum_log_bytes("expected", file->content.data, file->content.size, file->content.size);
    strum_log_bytes("actual  ", actual, got, got);
    strum_hint_blob_mismatch(file->content.data, file->content.size, actual, got, 1, assertion->text);
    return 0;
  }

  return 1;
}

static void strum_log_unshown_streams(StrumExecResult *result) {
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

static uint8_t strum_validate_assertions(const TspecCommand *cmd, StrumExecResult *result, const char *base_dir, uint32_t *fail_line) {
  LOGCIE_TRACE("strum_validate_assertions(%p, %p, \"%s\")", (void *)cmd, (void *)result, base_dir);

  assert(cmd);
  assert(result);
  assert(base_dir);
  assert(fail_line);

  for (size_t i = 0; i < cmd->assertion_count; i++) {
    const TspecAssertion *assertion = &cmd->assertions[i];
    *fail_line                      = assertion->line;

    static_assert(TspecAssertionType_Count == 8, "a new assertion type needs a case here");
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

      case TspecAssertionType_Count: break;
    }
  }

  return 1;
}

static StrumReport *strum_active_report = NULL;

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

// NOTE: printed at once instead of held in the test's report, so a passing test cannot hide it.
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

  const char *skipped = strum_dry_run                         ? " (not run)"
                        : runner->test_off || runner->cmd_off ? " (skipped by :only or :skip)"
                        : runner->test_failed                 ? " (skipped)"
                                                              : NULL;

  LOGCIE_INFO("[%zu] command: %s%s", runner->cmd_index, runner->cmd.name, skipped ? skipped : "");

  if (skipped) {
    strum_totals.commands_skipped++;
  } else {
    strum_totals.commands_run++;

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

  strum_totals.tests++;
  strum_report_end();

  char label[STRUM_MAX_PATH + 2 * TSPEC_MAX_NAME_SIZE + 16];

  if (runner->test_failed) {
    snprintf(label, sizeof(label), "%s:%u %s::%s", runner->reader.path, runner->fail_line, runner->test_name, runner->fail_cmd);
  } else {
    snprintf(label, sizeof(label), "%s:%u %s", runner->reader.path, runner->test_line, runner->test_name);
  }

  if (strum_dry_run) {
    LOGCIE_INFO("%-*s  not run", (int32_t)STRUM_NAME_COLUMN, label);
  } else if (runner->test_off) {
    strum_totals.tests_skipped++;
    LOGCIE_INFO("%-*s  skip", (int32_t)STRUM_NAME_COLUMN, label);
  } else if (runner->test_failed) {
    strum_totals.tests_failed++;
    LOGCIE_ERROR("%-*s  fail", (int32_t)STRUM_NAME_COLUMN, label);
  } else {
    strum_totals.tests_passed++;
    LOGCIE_INFO("%-*s  pass", (int32_t)STRUM_NAME_COLUMN, label);
  }

  if ((runner->test_failed && !strum_dry_run) || strum_min_level <= LOGCIE_LEVEL_VERBOSE) {
    strum_report_flush(&runner->report);
  }

  runner->have_test = 0;
}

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

static uint8_t strum_platform_rank(const char *name, size_t len) {
  if (strum_name_is(name, len, strum_platform.name)) {
    return 3;
  }

  if (strum_name_is(name, len, strum_platform.family)) {
    return 2;
  }

  return 0;
}

static void strum_check_platform_name(const TspecReader *reader, const char *name, size_t len) {
  assert(reader);
  assert(name);

  for (size_t i = 0; i < STRUM_ARRAY_LEN(strum_platforms); i++) {
    if (strum_name_is(name, len, strum_platforms[i].name) || strum_name_is(name, len, strum_platforms[i].family)) {
      return;
    }
  }

  STRUM_WARN_ABOUT_FILE("%s:%u: Unknown platform '%.*s'", reader->path, reader->line_number, (int)len, name);
}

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
    named = strum_platform_rank(rest, len) > 0 || named;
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

// NOTE: of a field used once, the most specific value wins. `rank` is 3 for this platform, 2 for
// its family, 1 without "@", 0 for another platform, whose value is still parsed for mistakes.
static uint8_t strum_add_field(StrumRunner *runner, const TspecDirectiveDef *def, const char *rest, uint8_t rank) {
  LOGCIE_TRACE("strum_add_field(%p, \"%s\", \"%s\", %u)", (void *)runner, def->tag, rest, rank);

  assert(runner);
  assert(def);
  assert(rest);

  static TspecCommand ignored;

  TspecCommand      *cmd  = &runner->cmd;
  uint8_t           *held = NULL;
  TspecAssertionType type = TspecAssertionType_Count;

  static_assert(TspecDirectiveId_Count == 23, "a new directive needs a case here");
  switch (def->id) {
    case TSPEC_DIR_EXECUTABLE:  held = &cmd->executable_rank; break;
    case TSPEC_DIR_ARGS:        held = &cmd->args_rank; break;
    case TSPEC_DIR_TIMEOUT_MS:  held = &cmd->timeout_rank; break;
    case TSPEC_DIR_RETURN:      type = TSPEC_ASSERT_RETURN; break;
    case TSPEC_DIR_STDOUT:
    case TSPEC_DIR_TEXT_STDOUT: type = TSPEC_ASSERT_STDOUT; break;
    case TSPEC_DIR_STDERR:
    case TSPEC_DIR_TEXT_STDERR: type = TSPEC_ASSERT_STDERR; break;
    default:                    break;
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

  if (rank > best) {
    // NOTE: so "more than one executable" is only said of two of one rank.
    if (def->id == TSPEC_DIR_EXECUTABLE) {
      cmd->executable.size = 0;
    }

    for (size_t i = cmd->assertion_count; i > 0; i--) {
      if (cmd->assertions[i - 1].type == type) {
        memmove(&cmd->assertions[i - 1], &cmd->assertions[i], (cmd->assertion_count - i) * sizeof(cmd->assertions[0]));
        cmd->assertion_count--;
      }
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

    if (runner->version == 0) {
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

      static_assert(TspecDirectiveId_Count == 23, "a new directive needs a case here");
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
      rank = strum_platform_rank(at, at_len);
    }

    if (strum_pedantic && runner->version >= 2 && def->id == TSPEC_DIR_FILE_CONTAINS) {
      STRUM_WARN_ABOUT_FILE("%s:%u: ':file_contains' is ':file_blob' since version 2", runner->reader.path, runner->reader.line_number);
    }

    static_assert(TspecDirectiveId_Count == 23, "a new directive needs a case here");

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
        runner->test_count++;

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

  if (runner->test_count == 0) {
    LOGCIE_WARN("'%s' declares no tests", runner->reader.path);
  }

  return 1;
}

static uint8_t strum_run_file(const char *path, StrumRunner *runner) {
  LOGCIE_TRACE("strum_run_file(\"%s\", %p)", path, (void *)runner);

  assert(path);
  assert(runner);

  memset(runner, 0, sizeof(*runner));

  if (!strum_resolve_base_dir(path, runner->base_dir, sizeof(runner->base_dir))) {
    return 0;
  }

  if (!strum_dry_run && !strum_prepare_side_effects(runner)) {
    return 0;
  }

  if (!tspec_reader_open(&runner->reader, path)) {
    return 0;
  }

  uint8_t ok = strum_run_stream(runner);

  // NOTE: a format error inside a test leaves its detail held.
  if (strum_active_report) {
    strum_report_end();
    strum_report_flush(&runner->report);
  }

  tspec_reader_close(&runner->reader);
  return ok;
}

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

    size_t len    = strlen(name);
    size_t suffix = sizeof(".tspec") - 1;

    if (len > suffix && strcmp(name + len - suffix, ".tspec") == 0) {
      LOGCIE_VERBOSE("Discovered '%s'", child);
      strum_list_push(list, child);
    }
  }

  strum_dir_close(&d);
}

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

static void strum_print_summary(void) {
  const StrumTotals *t = &strum_totals;

  LOGCIE_INFO(" ");
  LOGCIE_INFO("==================== summary ====================");
  LOGCIE_INFO("files:    %zu total, %zu could not be run (format/setup errors)", t->files, t->files_errored);

  if (strum_dry_run) {
    LOGCIE_INFO("tests:    %zu found, none run (--dry-run)", t->tests);
    LOGCIE_INFO("commands: %zu found, none run", t->commands_skipped);
    return;
  }

  LOGCIE_INFO("tests:    %zu total, %zu passed, %zu failed, %zu skipped", t->tests, t->tests_passed, t->tests_failed, t->tests_skipped);
  LOGCIE_INFO("commands: %zu executed, %zu skipped", t->commands_run, t->commands_skipped);
}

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

  size_t len = sizeof(LOGCIE_MODULE) - 1;

  return strncmp(log->module, LOGCIE_MODULE, len) == 0 && (log->module[len] == '\0' || log->module[len] == ':');
}

typedef struct StrumLevel {
  const char *name;
  const char *label;
  const char *color;
} StrumLevel;

static const StrumLevel strum_levels[] = {
  [LOGCIE_LEVEL_TRACE]   = {"trace", "TRACE", LOGCIE_COLOR_GRAY},
  [LOGCIE_LEVEL_DEBUG]   = {"debug", "DEBUG", LOGCIE_COLOR_GRAY},
  [LOGCIE_LEVEL_VERBOSE] = {"verbose", "VERB", LOGCIE_COLOR_GRAY},
  [LOGCIE_LEVEL_INFO]    = {"info", "INFO", LOGCIE_COLOR_BLUE},
  [LOGCIE_LEVEL_WARN]    = {"warn", "WARN", LOGCIE_COLOR_YELLOW},
  [LOGCIE_LEVEL_ERROR]   = {"error", "ERROR", LOGCIE_COLOR_RED},
  [LOGCIE_LEVEL_FATAL]   = {"fatal", "FATAL", LOGCIE_COLOR_BRIGHT_RED},
};

static_assert(Count_LOGCIE_LEVEL == 7, "strum_levels is missing a level");

static const char *strum_label_color(const char *label, Logcie_LogLevel level) {
  assert(label);
  assert(level < Count_LOGCIE_LEVEL);

  for (size_t i = 0; i < Count_LOGCIE_LEVEL; i++) {
    if (strcmp(label, strum_levels[i].label) == 0) {
      return strum_levels[i].color;
    }
  }

  return strum_levels[level].color;
}

// NOTE: the part of the module after a ':' is the label shown instead of the level.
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
    label = strum_levels[log.level].label;
  }

  char tag[16];
  snprintf(tag, sizeof(tag), "%s:", label);

  const char *dim   = strum_color ? LOGCIE_COLOR_GRAY : "";
  const char *color = strum_color ? strum_label_color(label, log.level) : "";
  const char *reset = strum_color ? LOGCIE_COLOR_RESET : "";

  char prefix[128];
  int  prefix_len = snprintf(prefix, sizeof(prefix), "%s[%s]%s %s%-7s%s%s", dim, module, reset, color, tag, reset, strum_active_report ? "    " : "");

  if (prefix_len < 0) {
    return 0;
  }

  if ((size_t)prefix_len >= sizeof(prefix)) {
    prefix_len = (int)sizeof(prefix) - 1;
  }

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
  assert(name);

  for (size_t i = 0; i < Count_LOGCIE_LEVEL; i++) {
    if (strcmp(name, strum_levels[i].name) == 0) {
      return (Logcie_LogLevel)i;
    }
  }

  return LOGCIE_LEVEL_INFO;
}

static void strum_log_init(void) {
#ifdef _WIN32
  // NOTE: text mode would print every "\n" as "\r\n".
  _setmode(_fileno(stdout), _O_BINARY);
  _setmode(_fileno(stderr), _O_BINARY);
#endif

  strum_sink.writer.data = stdout;
  strum_color            = strum_color_from_name("auto");

  logcie_remove_all_sinks();
  logcie_add_sink(&strum_sink);
}

static uint8_t strum_read_options(OptlyCommand *cmd, int32_t argc, char **argv) {
  OptlyErrors errs = optly_parse_args(argc, argv, cmd, STRUM_VERSION);

  if (optly_errors_count(&errs) > 0) {
    optly_usage(cmd);
    return 0;
  }

  strum_min_level = strum_level_from_name(optly_flag_value_enum(cmd, "log-level"));

  if (optly_flag_value_bool(cmd, "verbose")) {
    strum_min_level = LOGCIE_LEVEL_VERBOSE;
  }

  if (optly_flag_value_bool(cmd, "quiet")) {
    strum_min_level = LOGCIE_LEVEL_WARN;
  }

  strum_color    = strum_color_from_name(optly_flag_value_enum(cmd, "color"));
  strum_noescape = optly_flag_value_bool(cmd, "noescape") ? 1 : 0;
  strum_pedantic = optly_flag_value_bool(cmd, "pedantic") ? 1 : 0;
  strum_dry_run  = optly_flag_value_bool(cmd, "dry-run") ? 1 : 0;

  const char *platform = optly_flag_value_string(cmd, "platform");

  if (platform) {
    const StrumPlatform *found = NULL;

    for (size_t i = 0; i < STRUM_ARRAY_LEN(strum_platforms) && !found; i++) {
      if (strcmp(strum_platforms[i].name, platform) == 0) {
        found = &strum_platforms[i];
      }
    }

    if (!found) {
      LOGCIE_ERROR("Unknown platform '%s': it is one of " STRUM_PLATFORM_NAMES, platform);
      return 0;
    }

    strum_platform = *found;
  }

  const char *tspec_version = optly_flag_value_string(cmd, "tspec-version");

  if (tspec_version) {
    int32_t version = 0;

    if (!tspec_parse_int_field(tspec_version, &version) || version < 1 || version > STRUM_TSPEC_VERSION_MAX) {
      LOGCIE_ERROR("--tspec-version must be 1 to %d, not '%s'", STRUM_TSPEC_VERSION_MAX, tspec_version);
      return 0;
    }

    strum_tspec_version = (uint32_t)version;
  }

  return 1;
}

static uint8_t strum_find_files(const OptlyPositional *targets, StrumFileList *files) {
  if (!targets || targets->count == 0) {
    if (!strum_collect_target(STRUM_DEFAULT_TARGET, files, 0)) {
      return 0;
    }
  } else {
    for (size_t i = 0; i < targets->count; i++) {
      if (!strum_collect_target(targets->values[i], files, 1)) {
        return 0;
      }
    }
  }

  qsort(files->paths, files->count, STRUM_MAX_PATH, strum_path_cmp);
  return strum_check_unique_dirs(files);
}

int32_t main(int32_t argc, char **argv) {
  strum_log_init();

  OptlyFlag flags[] = {
    optly_flag_enum("log-level", 'l', "Minimum log level", optly_enum_values("info", "trace", "debug", "verbose", "info", "warn", "error", "fatal")),
    optly_flag_bool("verbose", 'v', "Shorthand for --log-level verbose", .value.as_bool = false),
    optly_flag_bool("quiet", 'q', "Shorthand for --log-level warn", .value.as_bool = false),
    optly_flag_enum("color", 'c', "When to colour output", optly_enum_values("auto", "auto", "always", "never")),
    optly_flag_bool("noescape", 'n', "Do not escape blob content", .value.as_bool = false),
    optly_flag_bool("gitignore", 0, "Generate .gitignore entry for .side_effects folder", .value.as_bool = false),
    optly_flag_bool("dry-run", 'r', "Parse and check every file, but run nothing", .value.as_bool = false),
    optly_flag_string("platform", 0, "Run as if on this platform: " STRUM_PLATFORM_NAMES, .value.as_string = NULL),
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

  if (!strum_read_options(&cmd, argc, argv)) {
    return STRUM_EXIT_USAGE;
  }

  if (optly_flag_value_bool(&cmd, "gitignore")) {
    printf("**/.side_effects/\n");
    return STRUM_EXIT_OK;
  }

  LOGCIE_VERBOSE("strum %s starting on %s (%s)", STRUM_VERSION, strum_platform.name, strum_platform.family);

  // NOTE: static, both are too big for the stack.
  static StrumFileList files;
  static StrumRunner   runner;

  if (!strum_find_files(optly_get_positional(&cmd, "target"), &files)) {
    return STRUM_EXIT_ERROR;
  }

  if (files.count == 0) {
    LOGCIE_WARN("Nothing to run");
    return STRUM_EXIT_OK;
  }

  for (size_t i = 0; i < files.count; i++) {
    LOGCIE_VERBOSE("==================== %s ====================", files.paths[i]);
    strum_totals.files++;

    if (!strum_run_file(files.paths[i], &runner)) {
      strum_totals.files_errored++;
      LOGCIE_ERROR("'%s' did not complete (format/setup error)", files.paths[i]);
    }
  }

  strum_print_summary();

  if (strum_totals.files_errored > 0) {
    return STRUM_EXIT_ERROR;
  }

  return strum_totals.tests_failed == 0 ? STRUM_EXIT_OK : STRUM_EXIT_TESTS_FAILED;
}
