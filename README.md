# tc4linux MHT plugin (packer sample)

A [tc4linux](https://github.com/lagueux/tc4linux) packer plugin (`.WCX`
equivalent) for **MHTML** (`.mht`, `.mhtml`) — a saved web page: the HTML plus
every image, stylesheet, and script it needs, wrapped in one MIME
`multipart/related` document. That makes it an archive in every sense a file
manager cares about, and it needs no third-party code beyond `Qt6::Core`, which
is why it is the packer sample.

It reads **and** writes, because a sample that only unpacks teaches half the
interface, and the half authors get wrong is packing.

## Build & test

```sh
cmake -S . -B build -G Ninja
cmake --build build
ctest --test-dir build --output-on-failure
```

The only dependencies are `Qt6::Core` (`qt6-base-dev` on Ubuntu/Debian or
`qt6-qtbase-devel` on Fedora) and
[tc4linux-plugin-sdk 1.0.0](https://github.com/lagueux/tc4linux-plugin-sdk/releases/tag/1.0.0)
(fetched automatically by CMake `FetchContent` if not already installed via
`find_package(tc4pluginsdk 1.0 CONFIG)`). Catch2 v3 is used only for tests.

## What to look at

- `src/main.cpp` — the `PluginServer` entry point. The SDK owns length-prefixed
  JSON framing, the `hello` handshake, concurrent dispatch, keep-alive
  negotiation, cancellation, and cleanup.
- `src/mht_packer_plugin.hpp` / `src/mht_packer_plugin.cpp` — the
  `WritablePackerPlugin` implementation: streaming `listEntries`, safe
  `extract`, atomic `pack`, progress reporting, and `std::stop_token`
  cancellation.
- `src/mht_archive.hpp` / `src/mht_archive.cpp` — the format itself: pure
  C++23 / `Qt6::Core` MIME parsing and building, kept free of SDK and
  filesystem dependencies so it is testable without any host.
- `manifest.json` — the plugin metadata read by `tc4linux` before launching the
  executable.

Two details in the parser are load-bearing and covered by tests:

- The line break (`\r\n` or `\n`) **before** a MIME boundary belongs to the
  boundary, not to the extracted file. Keep it and every extracted file gains a
  stray newline.
- A part's `Content-Location` is percent-encoded on write (preserving UTF-8,
  `#`, `?`, `%`, and spaces) and single-percent-decoded then sanitized to a
  safe relative path on read, blocking `../`, backslashes, Windows drive
  prefixes, absolute paths, NUL bytes, and control characters so a hostile
  archive cannot escape its extraction target.

## Capabilities, host services & atomic writes

```cpp
class MhtPackerPlugin final : public tc4::pluginsdk::WritablePackerPlugin
```

`tc4linux-plugin-sdk` derives `pkcap::create` automatically from
`WritablePackerPlugin`; plugins do not declare packer capability bits by hand.
Both `manifest.json` and `extensions()` claim only `mht` and `mhtml` (built-in
archive extensions are reserved by `tc4linux`).

- **`PackerOptions`:** `savePaths = true` preserves sanitized relative paths;
  `savePaths = false` flattens entries to their basenames and disambiguates
  collisions case-insensitively (`dup.txt`, `dup-2.txt`, …). Because MHTML is
  an uncompressed base64 MIME container, `compressionLevel` is accepted and
  ignored.
- **Keep-alives & cancellation:** `extract` and `pack` report progress through
  `HostServices::report(...)`. `PluginServer` emits non-final keep-alive frames
  only when the host negotiated `hostsvc::singleReplyKeepAlive`. Both I/O loops
  and the `MhtArchive::parse`/`build` codec poll `services.stopToken()` (per
  part and roughly every 1 MiB) and stop with `ErrorKind::Cancelled`.
- **Atomic writes & commit window:** Both `extract` and `pack` refuse symlink
  or directory destinations (`lstat`) and write through `QSaveFile`
  (`setDirectWriteFallback(false)`), staging into a sibling temporary file in
  the same directory and publishing with an atomic `rename()` on `commit()`.
  Cancelling before `commit()` removes the temporary file immediately and
  leaves any pre-existing destination intact. Once `QSaveFile::commit()` has
  been entered after the final cancellation check, the atomic rename either
  completes cleanly or fails without partial corruption.
- **Wire & `stdout` discipline:** `stdout` carries SDK 2 wire frames only;
  `HostServices::log(...)` writes diagnostics exclusively to `stderr`.

## Packaging & installing

```sh
./make-plugin.sh
```

By default, `make-plugin.sh` builds a `Release` binary (`./make-plugin.sh debug`
for `Debug`), assembles a symlink-free `Mht.tc4lplugin/` bundle
(`Contents/Resources/manifest.json` + `Contents/Linux/Mht`, mode `0755`), and
atomically installs it into `$OUT_DIR/Mht.tc4lplugin`:

- **Default `OUT_DIR`:** `$HOME/Developer/tc4/tc4linux-plugins-uat`
- **Custom destination:**

  ```sh
  OUT_DIR=. ./make-plugin.sh
  OUT_DIR="$HOME/.config/tc4linux/plugins" ./make-plugin.sh
  ```

- **Optional Ed25519 minisign seal:**

  ```sh
  MINISIGN_SECRET_KEY=/path/to/minisign.key ./make-plugin.sh
  ```

  Generates `Contents/CHECKSUMS` (SHA-256 manifest) and
  `Contents/CHECKSUMS.minisig` matching `tc4linux` trust verification.

In `tc4linux`, install `Mht.tc4lplugin` via **Plugins -> Install**, then enable
it. `.mht` and `.mhtml` files then open in panels like any other archive, and
the **Pack** (`Alt+F5`) dialog can create them.

## License

MIT. See [LICENSE](LICENSE).
