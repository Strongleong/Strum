# strum

A test runner for the `.tspec` format. A `.tspec` file declares commands to
run and what they should produce — exit code, stdout, stderr, files on disk —
and `strum` runs them and reports pass or fail.

It is aimed at testing compilers, command line tools and build pipelines:
things whose behaviour is observable from the outside as process results and
filesystem side effects.

## Table of Contents

- [Build](#build)
- [Usage](#usage)
  - [Exit codes](#exit-codes)
  - [Output](#output)
- [Writing tests](#writing-tests)
  - [Conventions](#conventions)
- [Tests](#tests)
- [Limits](#limits)
- [Roadmap](#roadmap)
- [Credits](#credits)
- [License](#license)
- [Related projects](#related-projects)

## Build

Strum uses [build.c](https://github.com/Strongleong/build.c).

```console
cc -o build build.c
./build --help
```

Run `./build` to compile `out/strum`.

## Usage

```sh
strum [FLAGS] [target...]
```

A target is a `.tspec` file or a directory to search recursively. With no
target, `strum` looks for `tests/`; if that directory does not exist there is
simply nothing to run. A target named on the command line that does not exist
is an error.

To move a suite to `.tspec` version 2, this lists every line to change:

```sh
strum --tspec-version 2 --pedantic --dry-run tests
```

| flag                | meaning                                                       |
| ---                 | ---                                                           |
| `-v`, `--verbose`   | show every command and assertion, not just failures           |
| `-q`, `--quiet`     | warnings and errors only                                      |
| `-l`, `--log-level` | `trace`, `debug`, `verbose`, `info`, `warn`, `error`, `fatal` |
| `-c`, `--color`     | `auto` (default), `always`, `never`                           |
| `-n`, `--noescape`  | Do not escpae blob content                                    |
| `--gitignore`       | Generate .gitignore entry for .side_effects folder                 |
| `-r`, `--dry-run`   | parse and check every file, run nothing                       |
| `--pedantic`        | warn about what still works but is outdated: a missing `:version` line, `:file_contains` in a version 2 file |
| `--platform`        | run as if on `linux`, `macos`, `freebsd`, `netbsd`, `openbsd` or `windows` |
| `--tspec-version`   | read every file as this `.tspec` version, whatever it declares |
| `-V`, `--version`   | print the version                                             |
| `-h`, `--help`      | print usage                                                   |

### Exit codes

| code | meaning                                               |
| ---  | ---                                                   |
| 0    | everything passed                                     |
| 1    | at least one test failed                              |
| 2    | a file could not be run — malformed, or a setup error |
| 3    | usage error                                           |

### Output

A passing test is one line. A failing test prints its commands and the
assertion that failed, indented underneath:

```
[STRUM] INFO:  tests/filesystem/test.tspec:23 side_effects_is_wiped_before_each_run  pass
[STRUM] ERROR: tests/assertions/test.tspec:16 stdout_and_stderr_match_exactly::out  fail
```

Each verdict starts with `<file>:<line>`: the `:test` line of a test that
passed, and for one that failed, the line of what failed in it (the
assertion, the `:int timeout_ms` it overran, or the `:command` that could
not start), followed by the test and that command. In Vim, `gF` on the
line opens it there; for the quickfix list:

```vim
set errorformat=[STRUM]\ %t%*[A-Z]:\ %f:%l\ %m
```

`NOTE:` lines are diagnostics for the mistakes that are easy to make and hard
to see: an off-by-one byte count, a forgotten trailing newline, a directive
missing its space, a path resolved against the wrong directory, an executable
that could not be started and why.

## Writing tests

The format is specified in [`spec/tspec_specification_v2.txt`](spec/tspec_specification_v2.txt).
A file starting with `:version 2` is version 2; a file with no `:version` line
is version 1, specified in [`spec/tspec_specification_v1.txt`](spec/tspec_specification_v1.txt).
The short version:

```
:version 2

:test pedantic_enabled

:command compile
:blob executable 3
cc
:blob args 45
main.c -o .side_effects/main -I../..
:int return 0

:command run
:blob executable 20
.side_effects/main
:int return 0
:blob stdout_contains 7
success

:file_blob 21 .side_effects/out.log 6
hello
```

Blob fields declare an exact byte count and the content follows on the next
line, so arbitrary bytes need no escaping. **The count excludes the newline
that terminates the payload.** If the value you are matching itself ends in a
newline — as most command output does — count it and leave a blank line after
the payload. Getting this wrong is the most common mistake; strum tells you
the number to use.

In a version 2 file, `:text` is written like `:blob` but counts `\r\n` in the
output as `\n`, for output whose line endings depend on the platform.
`:file_text` does the same for a file, next to `:file_blob`:

```
:text stdout 6
hello

```

`:only` and `:skip` limit a test, or a command, to some platforms: `linux`,
`macos`, `freebsd`, `netbsd`, `openbsd`, `windows`, or the families `posix`
and `dos`. `:skip always` turns it off. What is not run is reported as `skip`:

```
:test killed_by_a_signal
:only posix
```

A field or a check followed by `@` and a platform or family exists only
there. Of a field used once, such as `return`, the most specific value wins:

```
:int return -11
:int return@windows -1073741819
```

### Conventions

- One `.tspec` file per directory. Two would fight over the same
  `.side_effects`, and strum refuses to run them.
- Commands run with their `.tspec` file's directory as the working directory.
  Paths in assertions are resolved against it.
- Anything a command generates belongs in .side_effects/, which is deleted
  and recreated before each run. `strum --gitignore >> .gitignore` adds the
  right pattern.
- Commands get `/dev/null` on stdin. `:blob stdin` is reserved by the format
  and rejected.
- A failing command skips the rest of its own test; later tests still run, and
  a file that fails to parse does not stop other files.
- Files are discovered in sorted order, so a run over an unchanged tree
  reports in the same order every time.

## Tests

`tests/` is strum's own suite, written in `.tspec` and run by strum:

```sh
./build test
```

- `tests/v1/` covers the features of `.tspec` version 1,
- `tests/v2/` what version 2 adds and changes,
- `tests/strum/` strum itself: its flags, output, exit codes and diagnostics.

Each directory under them covers one area. Tests that need to inspect strum's
own behaviour invoke `../../../out/strum` on a fixture in `fixtures/`. Fixtures
use the `.tspec.in` extension so discovery, which only picks up `*.tspec`,
does not try to run them directly.

**The binary path is baked into the tests.** If you change the output
directory, update `../../../out/strum` in `tests/*/*/test.tspec` to match.

## Limits

Compile-time, in `strum.c`. Memory use is fixed and predictable; there is no
allocator in the run path.

| constant               | default | bounds                       |
| ---                    | ---     | ---                          |
| `TSPEC_MAX_BLOB_SIZE`  | 8192    | one declared blob value      |
| `TSPEC_MAX_LINE_SIZE`  | 512     | one control line             |
| `TSPEC_MAX_ASSERTIONS` | 16      | assertions per command       |
| `TSPEC_MAX_ARGV`       | 64      | arguments per command        |
| `STRUM_MAX_SPEC_FILES` | 512     | files discovered in one run  |
| `STRUM_REPORT_SIZE`    | 65536   | buffered detail for one test |

Tests and commands per file are unbounded — the file is streamed, and only one
command is held in memory at a time. Command output is unbounded too: it is
matched as it arrives rather than buffered, so a command may print gigabytes
and still be compared byte for byte.

## Roadmap

Planned:
  - Parallel .tspec execution
  - Record mode (saves output of commands as expected)

Maybe someday:
  - Test matrices (one test run with several sets of values)

Done:
  - .tspec version 2: `:text`, `:file_text`, `:only`, `:skip`, `@platform`
  - Windows support (MinGW and MSVC)
  - Runs and evaluates .tspec files

## Credits

Heavily inspired by [Porth](https://gitlab.com/tsoding/porth) by Alexey
Kutepov (rexim), and specifically by its
[test.py](https://gitlab.com/tsoding/porth/-/blob/master/test.py) — the idea
of recording a command's expected output into a binary-safe file with explicit
size prefixes, and replaying it as a test, comes from there.

Uses [logcie](https://github.com/strongleong/logcie) for logging and [optly.h](https://github.com/strongleong/optly)
for argument parsing, both vendored in `thirdparty/`.

## License

MIT.

## Related projects

- [Optly](https://github.com/Strongleong/Optly) — Command-line argument parsing in C.
- [logcie](https://github.com/Strongleong/logcie) — Single-header logging with custom sinks.
- [Based](https://github.com/Strongleong/Based) — Base16, Base32 and Base64 codecs.
