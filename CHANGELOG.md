# Changelog

## Upcoming

## v1.4.0

### Added

- `.tspec` version 2 files: `:version 2` as the first line. A file with no
  `:version` line is version 1, a version strum does not know is an error.
- `--tspec-version N` reads every file as version N, whatever it declares.
- `--pedantic` warns about a file with no `:version` line, or, with
  `--tspec-version`, one that declares an older version, and about
  `:file_contains` in a version 2 file.
- `-r`, `--dry-run` reads and checks every file, but runs no command and
  creates no `.side_effects`.
- `:text` for `stdout`, `stderr`, `stdout_contains` and `stderr_contains`
  (version 2): written like `:blob`, but `\r\n` in the output counts as `\n`.
- `:file_blob` (version 2), the new name of `:file_contains`, which still
  works.
- `:file_text` (version 2): `:file_blob` with `\r\n` in the file counted as
  `\n`.
- `:only` and `:skip` (version 2) limit a test or a command to some
  platforms, `:skip always` turns it off. A skipped test is reported as
  `skip`, and the summary counts them.
- `@platform` after a field or a check (version 2) limits it to that
  platform or family. Of a field used once, the most specific value wins.
- `--platform NAME` runs as if on another platform, for example to check with
  `--dry-run` what runs on Windows. `-v` shows the platform.

### Changed

- Verdict lines start with `<file>:<line>`, the file as found from the current
  directory: the `:test` line for a pass, the line of what failed for a fail,
  which is also followed by the failing command (`test::command`). Editors can
  jump to it.

## v1.3.0

### Added

- Windows support, with MinGW and MSVC builds. Commands run through
  CreateProcess, and a timeout kills the whole process tree through a job
  object.

### Changed

- Bundled optly updated to v3.2.1. Unknown flags are logged as ERROR (were
  WARN), help shows what the target argument is.
- Bundled logcie updated to v3.3.1, which builds with MSVC. strum's log
  output is unchanged.
- The version is three defines, `STRUM_VERSION_{MAJOR,MINOR,PATCH}`, so
  `./build release` can bump it.

### Fixed

- Help lists `-V --version`. It said `-v`, which is `--verbose`.
- The release workflow builds strum. It ran a dry run, so there was no binary
  to upload. Release notes come from this changelog.

## v1.2.0

- No changelog was kept before this file existed.

## v1.0.0

- First release: runs and evaluates `.tspec` files.
