# tc4linux-sample-mht — Repository Guide

## Purpose & Architecture

`lagueux/tc4linux-sample-mht` is the public, MIT-licensed reference **Packer plugin** (`.WCX` equivalent) sample for **tc4linux**. Built on [`lagueux/tc4linux-plugin-sdk`](https://github.com/lagueux/tc4linux-plugin-sdk), it demonstrates both reading (browsing and extracting) and writing (atomic packing) MHTML (`.mht`, `.mhtml`) web archives with zero third-party dependencies beyond `Qt6::Core`.

### Current Repository State
- This repository is currently scaffolded with `LICENSE` and root agent configuration files only. No `CMakeLists.txt`, `make-plugin.sh`, source tree, or GitHub Actions workflows are committed yet.
- Initial implementation (blocked on `lagueux/tc4linux-plugin-sdk` `1.0.0`, pairing with `lagueux/tc4linux#654` for `Alt+F5` `archive.pack` integration) is tracked in [`lagueux/tc4linux-sample-mht#1`](https://github.com/lagueux/tc4linux-sample-mht/issues/1).

### Target Architecture
- **Plugin Role:** Out-of-process `WritablePackerPlugin` running on `PluginServer` over the SDK 2 length-prefixed JSON `stdin`/`stdout` wire protocol, handling extensions `["mht", "mhtml"]` for streaming `archive.entries`, `archive.extract`, and atomic `archive.pack` with progress/keep-alives and `std::stop_token` cancellation.
- **MIME Engine (`MhtArchive` + `MhtPackerPlugin`):** Pure C++23 / `Qt6::Core` MHTML MIME parser and writer with zero external library dependencies (and without `tc4linux`'s internal `TC4_MHT_*` test fault-injection knobs).
- **Bundle Output:** `make-plugin.sh` assembles an unpacked universal `Mht.tcplugin/` directory (`Contents/Resources/manifest.json` + `Contents/Linux/Mht`, optional detached Ed25519 minisign seal, zero symlinks) with output destination configurable via `OUT_DIR`.
- **Stack:** C++23, `Qt6::Core` only (no `Qt6::Widgets`, no third-party MIME libraries), `tc4::pluginsdk` (`1.0.0` via CMake `FetchContent` / `find_package`), CMake >= 3.22, Ninja, Catch2, `x86_64` Linux.

## Links

- **Repository:** https://github.com/lagueux/tc4linux-sample-mht
- **GitHub Project Kanban Board:** https://github.com/users/lagueux/projects/13 (`tc4linux-sdk`)
- **Product Binder:** https://github.com/lagueux/tc4binder
  - Master specification: https://github.com/lagueux/tc4binder/blob/main/tc4--specs.md
  - Linux Plugin System specification (§6): https://github.com/lagueux/tc4binder/blob/main/tc4linux/tc4linux--specs.md#6-plugins
    - §6.1 The wire (`#61-the-wire`), §6.2 Bundle layout (`#62-bundle-layout`), §6.5 Packer adapter (`#65-the-four-adapters`)
- **Plugin SDK:** https://github.com/lagueux/tc4linux-plugin-sdk
- **Reference macOS Sample:** https://github.com/lagueux/tc4mac-sample-mht

## Build, Test & Preflight Commands

This repository does not yet contain `CMakeLists.txt`, `make-plugin.sh`, or `.github/workflows/`. Update this section with the exact verified commands when [`#1`](https://github.com/lagueux/tc4linux-sample-mht/issues/1) lands.

### Linux Toolchain & Distro Dependencies
- **Compiler & Build Tools:** GCC >= 12 or Clang (C++23), CMake >= 3.22, Ninja
- **System Libraries:** `Qt6::Core` only (`qt6-base-dev` on Ubuntu 26.04 / `qt6-qtbase-devel` on Fedora 43)
- **SDK & Tests:** `lagueux/tc4linux-plugin-sdk` `1.0.0` (`FetchContent` / `find_package`), Catch2
- **CI:** No GitHub Actions workflows are configured yet.

### Expected Build, Test & Packaging Workflow (once `#1` lands)
```sh
cmake -S . -B build -G Ninja
cmake --build build
ctest --test-dir build --output-on-failure
./make-plugin.sh
```

## Hard Invariants

- **No AI attribution lines:** Never include AI attribution anywhere in commits, PR titles, PR bodies, code, or docs (no AI co-author trailers or tool-attribution footers).
- **Squash-merge only:** Pull requests merge into `main` by squash-merge only.
- **Red -> Green regression test on bug fixes:** Every bug fix must add a regression test proven to fail before the fix and pass after.
- **Never commit secrets:** Never commit tokens, credentials, private signing keys, or `.env`/`.env.local` files.
- **Never run `git clean -x` or `git clean -X`:** They destroy gitignored local tooling directories (`.claude/`, `.codex/`).
- **Public MIT hygiene & zero extra dependencies:** Depend only on `tc4::pluginsdk` and `Qt6::Core`; never copy `tc4linux` internal `TC4_MHT_*` fault-injection knobs, proprietary internals, or machine-specific local paths.
- **MIME boundary & path-traversal safety:** Always treat the line break preceding a MIME boundary as part of the boundary (never part of the extracted file), and sanitize `Content-Location` into a safe relative path blocking `..` / directory traversal.
- **Non-built-in extensions only:** Claim only `mht` and `mhtml` in both the bundle manifest and handshake (`tc4linux` rejects built-in archive extensions `zip`, `tar`, `tgz`, `txz`, `tbz2`, `rar`, `7z`).
- **Wire & stdout discipline:** Never write logs to `stdout` (reserved exclusively for SDK 2 wire frames; log to `stderr`); honor `std::stop_token` cancellation and negotiated keep-alives during extraction and atomic packing.
- **Symlink-free `.tcplugin` bundle:** `Mht.tcplugin/` must contain only regular files and directories (`Contents/Resources/manifest.json` and owner-executable `Contents/Linux/Mht`); `tc4linux` rejects any bundle containing symlinks or special files.
