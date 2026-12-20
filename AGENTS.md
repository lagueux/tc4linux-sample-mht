# tc4linux-sample-mht — Repository Guide

## Purpose & Architecture

`lagueux/tc4linux-sample-mht` is the public, MIT-licensed reference **Packer plugin** (`.WCX` equivalent) sample for **tc4linux**. Built on [`lagueux/tc4linux-plugin-sdk`](https://github.com/lagueux/tc4linux-plugin-sdk) `1.0.0`, it demonstrates both reading (browsing and extracting) and writing (atomic packing) MHTML (`.mht`, `.mhtml`) web archives with zero third-party dependencies beyond `Qt6::Core`.

### Architecture
- **Plugin Role (`src/main.cpp` + `src/mht_packer_plugin.{hpp,cpp}`):** Out-of-process `MhtPackerPlugin : public tc4::pluginsdk::WritablePackerPlugin` running on `PluginServer` over the SDK 2 length-prefixed JSON `stdin`/`stdout` wire protocol, handling extensions `["mht", "mhtml"]` for streaming `archive.entries`, safe `archive.extract`, and atomic `archive.pack` with negotiated keep-alives and `std::stop_token` cancellation.
- **MIME Engine (`src/mht_archive.{hpp,cpp}`):** Pure C++23 / `Qt6::Core` MHTML MIME parser, writer, percent-encoding path sanitizer, and cancellable chunked base64/quoted-printable codec with zero SDK or third-party dependencies (and zero `TC4_MHT_*` internal fault-injection knobs).
- **Bundle Output (`manifest.json` + `make-plugin.sh`):** Uses `tc4_pluginsdk_add_tc4lplugin_bundle(...)` and `make-plugin.sh` to assemble and atomically install an unpacked, symlink-free `Mht.tc4lplugin/` directory (`Contents/Resources/manifest.json` + `Contents/Linux/Mht`, mode `0755`, optional detached Ed25519 minisign seal) with output destination configurable via `OUT_DIR` (default `$HOME/Developer/tc4/tc4linux-plugins-uat`).
- **Stack:** C++23, `Qt6::Core` only (no `Qt6::Widgets`, no third-party MIME libraries), `tc4::pluginsdk` (`1.0.0` pinned via CMake `FetchContent` / `find_package`), CMake >= 3.22, Ninja, Catch2 v3 (tests only), `x86_64` Linux.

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

### Linux Toolchain & Distro Dependencies
- **Compiler & Build Tools:** GCC >= 12 or Clang >= 16 (C++23), CMake >= 3.22, Ninja
- **System Libraries:** `Qt6::Core` only (`qt6-base-dev` on Ubuntu / `qt6-qtbase-devel` on Fedora)
- **SDK & Tests:** `lagueux/tc4linux-plugin-sdk` `1.0.0` (`find_package` or `FetchContent`), Catch2 v3
- **CI:** `.github/workflows/ci.yml` on GitHub-hosted `ubuntu-24.04` (GCC `-Werror` + `shellcheck` + `make-plugin.sh` smoke, Clang `-Werror`, ASan+UBSan, TSan).

### Build, Test & Packaging Commands
```sh
# Standard GCC build & test (-Werror)
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DTC4_SAMPLE_MHT_WERROR=ON
cmake --build build
ctest --test-dir build --output-on-failure

# Clang build & test (-Werror)
cmake -S . -B build-clang -G Ninja -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=RelWithDebInfo -DTC4_SAMPLE_MHT_WERROR=ON
cmake --build build-clang
ctest --test-dir build-clang --output-on-failure

# ASan + UBSan
cmake -S . -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined" -DTC4_SAMPLE_MHT_WERROR=ON
cmake --build build-asan
ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 ctest --test-dir build-asan --output-on-failure

# TSan
cmake -S . -B build-tsan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=thread -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread" -DTC4_SAMPLE_MHT_WERROR=ON
cmake --build build-tsan
TSAN_OPTIONS=halt_on_error=1 ctest --test-dir build-tsan --output-on-failure

# Package Mht.tc4lplugin bundle (Release default, or ./make-plugin.sh debug)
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
- **Symlink-free `.tc4lplugin` bundle:** `Mht.tc4lplugin/` must contain only regular files and directories (`Contents/Resources/manifest.json` and owner-executable `Contents/Linux/Mht`); `tc4linux` rejects any bundle containing symlinks or special files.
