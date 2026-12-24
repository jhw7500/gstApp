# AGENTS.md — gstApp

This file is guidance for agentic coding in `gstApp/`.

## Scope
- Repository: this directory (the gstApp repository root)
- Language: C++ with GLib/GStreamer APIs
- Build system: Makefile only
- Cursor rules: **none found** (`.cursor/rules/` or `.cursorrules` not present)
- Copilot rules: **none found** (`.github/copilot-instructions.md` not present)

## GitHub/GitLab workflow

This repo is often developed on GitHub first, then a curated result is pushed to company GitLab.

## Quick Commands (from `Makefile`)
- **First-time setup: `cp .env.example .env`**, then fill in the host paths. `.env` is
  gitignored, so each host keeps its own values without producing a commit diff.
  `.env.example` is the source of truth for what must be filled.
- **Build (cross-compile for i.MX8): `./make-for-imx8`** — reads `.env` for `SDK_LOC` /
  `SDK_NAME` (environment variables win over `.env`), sources the Yocto SDK, points
  `PKG_CONFIG_PATH` at the target sysroot, then runs `make` (args pass through, e.g.
  `./make-for-imx8 clean`). The wrapper stops with a message if `SDK_LOC` or `SDK_NAME`
  is empty. **Plain `make` on a dev host FAILS** with
  `fatal error: gst/gst.h: No such file or directory` because the host lacks the GStreamer
  dev libs. Always build via `./make-for-imx8`.
- Clean: `./make-for-imx8 clean` (or `make clean`)
- The wrapper passes argv through unchanged — `test/run-make-for-imx8-test.sh` pins that
  contract, so do not inject make variables into the `make` call inside the wrapper.

### Build Artifacts
- Output binary: `bin/gstApp`
- Object files: `obj/*.o` (moved by the `gstApp` target)

### Dependencies (from `Makefile`)
- `pkg-config` is used to resolve libs and flags.
- Required libs include:
  - `gstreamer-1.0`
  - `gstreamer-rtsp-server-1.0`
  - `gstreamer-plugins-base-1.0`
  - `gstreamer-app-1.0`
  - `gstreamer-video-1.0`
  - `glib-2.0`
  - `json-c`
  - `openssl`
  - `check`
- Additional link flags include `-lturbojpeg` and, when `RNNOISE_DIR` is set, rnnoise:
  - `-L$(RNNOISE_DIR)/lib -lrnnoise`
  - `-I$(RNNOISE_DIR)/include`
- `RNNOISE_DIR` is a make variable read from `.env`. Leave it empty and both flags are
  omitted (rnnoise is currently only referenced in commented-out code —
  `rtspServerBin.cpp:33,2425`). Override it the make way, since the wrapper does not
  touch it: `./make-for-imx8 RNNOISE_DIR=/other/path`.

### Lint / Format
- No lint target in `Makefile`.
- No formatter config (`.clang-format`, `.editorconfig`, etc.) in repo.
- Formatting is manual—match existing style in touched files.

### Tests
- Tests are shell scripts in `test/`. Run one directly, e.g. `bash test/run-make-deps-test.sh`;
  exit code 0 means pass, but read the output for `SKIPPED` parts
  (`run-capture-yuv-range-test.sh` skips its NEON part without the SDK or qemu). There is no
  `make test` target.
- No SDK or board needed: `test/*source-check*.sh`, `test/run-gate-selftest.sh`, and the scripts
  listed in `.github/workflows/source-contracts.yml`. CI runs all of these. Source checks are
  picked up by name; any other host-runnable test must be added to that list by hand.
- The rest are not in CI. **These reach a target board, so get the user's approval first**:
  `run-cfgjson-test.sh` and `run-sync-config-cli-test.sh` (they log in over SSH),
  `run-max9296-board-test.sh`, `run-fps-scenario.sh`, `run-skew55a.sh` and `probe-*.sh`
  (they run on the board itself).
- `run-record-sync-check.sh` is a measuring tool, not a pass/fail test. It takes an fps value and
  recorded mp4 files, needs `ffprobe`, and exits 0 even when it reports a sync change, so read the
  verdict it prints.
- The others need the Yocto SDK, `qemu-aarch64` or a sibling checkout; read the script before
  running it.
- `testBin.cpp` is part of gstApp, not a test.

## Code Style Guidelines (observed patterns)

### Formatting
- Indentation: 4 spaces (spaces, not tabs).
- Brace style: Allman (opening brace on next line).
- Blank lines separate logical blocks in functions.
- `#if 0` is used for large commented-out blocks; avoid adding new ones.

### Includes
- Local headers first, then system headers:
  - Example order: project headers (`"util.h"`), then `<fcntl.h>`, `<unistd.h>`.
- Prefer minimal includes needed for the file.

### Types
- Prefer GLib types: `gint`, `guint8`, `gboolean`, `gchar*`, `gsize`, `gdouble`.
- Use `const gchar *` for constant strings.
- Enums are `typedef enum { ... } Name;` with uppercase enumerators.

### Naming
- Classes: `PascalCase` (e.g., `ParserClass`).
- Methods / functions: `camelCase` (e.g., `addSignalHandler`, `json_object_get_value`).
- Macros / constants: `UPPER_SNAKE_CASE` (e.g., `DEFAULT_RTSP_PORT`).
- Structs: `typedef struct { ... } Name;` (capitalized type name).

### Error Handling
- Log errors with `__LOG(...)` using `_FILE_` and `__LINE__`.
- Return `-1` or `FALSE` on failure; check for NULLs defensively.
- Do not ignore return values for GLib/GStreamer APIs.
- Prefer safe wrappers (`safe_write_file`, `safe_mkdir_p`, `safe_exec_i2c`) instead of `system()`.

### Memory Management
- GLib allocations must be freed with `g_free` (e.g., `g_strdup_printf`).
- `GError*` must be freed with `g_error_free`.
- `GDateTime*` must be unref’d with `g_date_time_unref`.
- GStreamer objects should be unref’d using `gst_object_unref` where required.

### Logging
- Use existing logging macros and categories (`__LOG`, `LOG_*`).
- Keep log messages consistent with the prefix format: `[TAG][file:line] ...`.
- Operator-facing logs must be `LOG_NOTICE` or above — and keep that set deliberately small.
  It means state transitions an operator has to act on or investigate: mode switches,
  decision-basis changes, connection/thread lifecycle. Per-frame, per-cycle, and periodic
  heartbeat output stays at `DEBUG` however useful it was during development. The deployed
  `log_level` is NOTICE(5), so `DEBUG` is invisible on target (verified in the field) — that
  is the intent, not a limitation to route around by promoting everything to NOTICE.
- Gate repeated lines on change-only emission: log the moment a value changes (including the
  first observation), not once per cycle. `main.cpp`'s `skew_basis` reporting shows the shape —
  last-reported state compared before emitting.
- That reporter holds its last-reported state in function-`static` variables, which is safe
  **only** because it is a single pipeline-wide reporter on one thread. For anything
  per-instance, or reachable from more than one thread, keep the last-reported state in the
  owning object (guarded if shared) — never in a `static`. Copying the `static` shape into a
  per-instance path silently makes instances interfere with each other.

### Concurrency & Signals
- Signal handlers log via `__LOG` and signal the GStreamer pipeline.
- Follow existing patterns for signal setup/teardown in `util.cpp`.

### Configuration & Constants
- Defaults are centralized in headers (`parser.h`, `util.h`), not duplicated.
- Avoid hardcoding values in `.cpp` files if a constant already exists.

### C/C++ Usage
- Code is C++ but uses C-style APIs heavily (GLib/GStreamer).
- Avoid introducing STL containers unless there is a clear pattern in the file.
- Prefer `g_*` utilities (e.g., `g_strdup_printf`, `g_getenv`).

## File Structure
- Most components are split into `.h`/`.cpp` pairs:
  - `videoBin.*`, `recordBin.*`, `muxSinkBin.*`, `rtspServerBin.*`, etc.
- Keep changes localized to the component’s pair when possible.

## JSON & Parser Patterns
- JSON access uses `json_object_object_get` and `json_object_get_*` with type checks.
- Log missing keys as errors and return `-1` (see `ParserClass::json_object_get_value`).
- Use `compareBuf()` for fixed-length token comparison where already used.

## String Handling
- `g_strdup_printf` is common for formatted strings; free with `g_free`.
- Use `strdup` only when ownership requires `free()`/`g_free()` symmetry.
- Keep string literals in headers as `DEFAULT_*` macros.

## Practical Guidance for Agents
- Match the style of the file you are editing (indentation and brace placement).
- Reuse `__LOG` for diagnostics; do not add new logging frameworks.
- Do not add new build systems or dependencies without explicit request.
- Avoid large refactors when fixing a bug; prefer minimal changes.

## Runtime & Debugging Notes
- `GST_DEBUG_DUMP_DOT_DIR` enables dot graph dumps (see signal handling in `util.cpp`).
- SIGINT/SIGHUP handling triggers EOS and optional dot snapshot dumps.
- Fault handler prints a gdb hint for `gstApp` on crashes.

## Security/Robustness Expectations
- Do not introduce `system()`/`popen()` calls; use existing safe helpers.
- Validate external inputs before using them in file paths or device commands.
- Prefer explicit error propagation over silent failure.

## Globals & Shared State
- Global state exists in `util.h` (`pipeline`, `loop`, `cmdArg`, `is_interrupted`).
- Avoid adding new global state; thread safety is fragile.

## References
- Build configuration: `Makefile`
- Core headers: `util.h`, `parser.h`
- Main entry point: `main.cpp`
