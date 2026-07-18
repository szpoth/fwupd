# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project Overview

fwupd is a Linux daemon for managing firmware updates. Version: 2.1.4. Written in C (C17) using GLib/GObject conventions, built with Meson.

## Development Environment Setup

```shell
./contrib/setup          # installs deps, sets up virtualenv at venv/, installs pre-commit hooks
source venv/bin/activate # enter the virtualenv (prompt shows "(fwupd)")
build-fwupd              # configure + build (meson + ninja under venv/build, installs to venv/dist)
test-fwupd               # run the full test suite
deactivate               # leave the virtualenv
```

For manual meson invocation:

```shell
meson setup build
ninja -C build
ninja -C build test
```

Run a single test binary directly (after build):

```shell
./build/libfwupdplugin/tests/fu-self-test   # example
```

## Key Binaries

- **`fwupd`**: Background daemon, runs as root
- **`fwupdmgr`**: Client tool for end users (communicates with daemon over D-Bus)
- **`fwupdtool`**: Developer debugging tool; runs plugins directly without the daemon (`--plugins vli --verbose get-devices`)

In the virtualenv, all three are wrappers that use `venv/dist`. `fwupd` and `fwupdtool` auto-use `sudo`.

## Code Architecture

### Library layers (bottom → top)

1. **`libfwupd/`** — Public client library (API/ABI stable). Objects: `FwupdDevice`, `FwupdRelease`, `FwupdRemote`, `FwupdClient`, etc. Used by external consumers.

2. **`libfwupdplugin/`** — Plugin SDK library (API stable within minor version, ABI may break at minor bumps). Base classes: `FuDevice`, `FuPlugin`, `FuFirmware`, `FuBackend`, `FuContext`, `FuProgress`. Contains all the firmware format parsers (DFU, iHEX, SREC, EFI, etc.) and device type abstractions (USB, HID, I2C, udev, PCI, etc.).

3. **`src/`** — The fwupd daemon (`fu-engine.c` is the core), plus `fwupdmgr` (`fu-util.c`) and `fwupdtool` (`fu-tool.c`). Contains D-Bus interface, cabinet/CAB handling, security attestation, jcat signature verification, history database.

4. **`plugins/`** — ~100 device-specific plugins. Each plugin is a static library compiled into the daemon. Every plugin subdirectory contains a `meson.build`, a `fu-<name>-plugin.c`, optional `fu-<name>-device.c`, `fu-<name>-firmware.c`, `*.quirk`, and `.rs` struct definitions.

### Struct code generation (`*.rs` files)

The `.rs` files in this project are **not Rust** — they are a custom DSL processed by `libfwupdplugin/rustgen.py` at build time to generate C structs, enums, and serialization boilerplate. Each `.rs` file produces a `*-struct.h` and `*-struct.c`.

### Quirk system

Device-specific overrides (flags, names, GUIDs, plugin assignments) are stored in `.quirk` files under `data/` and each plugin directory. Keys match device instance IDs like `USB\VID_17EF&PID_305A`. Quirks avoid hardcoding device-specific behavior in plugin code.

### Plugin interaction

Inter-plugin metadata contracts are defined in `libfwupdplugin/fu-device-metadata.h`. Any cross-plugin property must be declared there.

### Backends

Device enumeration is handled by backends (`FuBackend` subclasses in `src/`): `FuUdevBackend`, `FuUsbBackend`, `FuBluezBackend`, `FuUefiBackend`. Backends feed devices to the engine which routes them to the appropriate plugin.

## Creating a New Plugin

Use the scaffolding script:

```shell
./contrib/create-plugin.py --vendor MyVendor --plugin my-plugin
```

This instantiates the `plugins/vendor-example/` templates. After creation, add the plugin directory to `plugins/meson.build`.

API migration notes for out-of-tree plugins: see `libfwupdplugin/README.md`. Use `./contrib/migrate.py` to automate updates.

## Coding Style

- 8-space tabs for indentation
- Lines ≤ 100 columns
- No space between function name and `()`
- Single-statement `if/else` without `{}`
- `g_autoptr()` / `g_autofree` everywhere; avoid `goto out` error handling
- Failing methods return `FALSE` and set a `GError **`; never use `g_error()` in the daemon
- C-style comments `/* like this */`, not `//`
- Pointers checked explicitly: `foo != NULL` not `!foo`
- Debug levels: `g_debug()` (dev), `g_info()` (verbose), `g_message()` (service), `g_warning()`, `g_critical()`

Auto-format the current patch:

```shell
./contrib/reformat-code.py           # formats current patch
./contrib/reformat-code.py <commit>  # formats everything since <commit>
```

## Pre-commit Hooks

`./contrib/setup` installs pre-commit hooks that run on `git commit`:

- `clang-format`, `black`, `shfmt` for code formatting
- `shellcheck` for shell scripts
- `contrib/ci/check-source.py` for GError/fwupd anti-patterns and plugin header checks
- Spell checking via `codespell`

If a source check fires incorrectly, suppress with `/* nocheck:token */` and file an issue.

## Debugging

Attach gdbserver by setting `DEBUG=1`:

```shell
DEBUG=1 fwupdtool get-devices   # listens on port 9091 for gdb/vscode
```

VS Code launch configs and tasks are generated at build time (`ctrl-shift-b` to build, command palette → "Run test task" for tests, "gdbserver-fwupd" task for daemon debugging).
