#!/usr/bin/env bash
# Builds the MHT packer plugin and installs an unpacked, symlink-free
# Mht.tc4lplugin bundle into $OUT_DIR (default: $HOME/Developer/tc4/tc4linux-plugins-uat).
#
#   ./make-plugin.sh                        release build
#   ./make-plugin.sh debug                  debug build
#   OUT_DIR=. ./make-plugin.sh              install into current directory
#   MINISIGN_SECRET_KEY=... ./make-plugin.sh  seal Contents/CHECKSUMS with minisign
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"

CONFIG="${1:-release}"
case "$CONFIG" in
  release|Release)
    CMAKE_BUILD_TYPE="Release"
    CONFIG_LOWER="release"
    ;;
  debug|Debug)
    CMAKE_BUILD_TYPE="Debug"
    CONFIG_LOWER="debug"
    ;;
  *)
    echo "usage: $0 [release|debug]" >&2
    exit 1
    ;;
esac

if [ "${OUT_DIR+set}" = "set" ]; then
  TARGET_OUT_DIR="$OUT_DIR"
else
  TARGET_OUT_DIR="${HOME}/Developer/tc4/tc4linux-plugins-uat"
fi

if [ -z "$TARGET_OUT_DIR" ]; then
  echo "error: OUT_DIR must not be empty" >&2
  exit 1
fi

trimmed_out="$TARGET_OUT_DIR"
while [ "${trimmed_out%/}" != "$trimmed_out" ]; do
  trimmed_out="${trimmed_out%/}"
done
if [ -z "$trimmed_out" ]; then
  echo "error: refusing unsafe OUT_DIR: $TARGET_OUT_DIR" >&2
  exit 1
fi
TARGET_OUT_DIR="$trimmed_out"

BUILD_DIR="${BUILD_DIR:-${SCRIPT_DIR}/build-${CONFIG_LOWER}}"
BUNDLE_NAME="Mht.tc4lplugin"

CMAKE_CONFIGURE_ARGS=(
  -S "$SCRIPT_DIR"
  -B "$BUILD_DIR"
  -G Ninja
  "-DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
  -DTC4_SAMPLE_MHT_BUILD_TESTS=OFF
)

if [ -n "${FETCHCONTENT_SOURCE_DIR_TC4PLUGINSDK:-}" ]; then
  CMAKE_CONFIGURE_ARGS+=("-DFETCHCONTENT_SOURCE_DIR_TC4PLUGINSDK=${FETCHCONTENT_SOURCE_DIR_TC4PLUGINSDK}")
fi

cmake "${CMAKE_CONFIGURE_ARGS[@]}"
cmake --build "$BUILD_DIR" --target Mht

BUILT_BUNDLE="${BUILD_DIR}/${BUNDLE_NAME}"
if [ ! -f "${BUILT_BUNDLE}/Contents/Resources/manifest.json" ] || [ ! -f "${BUILT_BUNDLE}/Contents/Linux/Mht" ]; then
  echo "error: built bundle incomplete at ${BUILT_BUNDLE}" >&2
  exit 1
fi

mkdir -p -- "$TARGET_OUT_DIR"
RESOLVED_OUT_DIR="$(cd -- "$TARGET_OUT_DIR" && pwd)"
DEST_BUNDLE="${RESOLVED_OUT_DIR}/${BUNDLE_NAME}"

STAGE_DIR="$(mktemp -d "${RESOLVED_OUT_DIR}/.${BUNDLE_NAME}.staging.XXXXXX")"
BACKUP_DIR=""

cleanup() {
  if [ -n "$STAGE_DIR" ] && [ -e "$STAGE_DIR" ]; then
    rm -rf -- "$STAGE_DIR"
  fi
  if [ -n "$BACKUP_DIR" ] && [ -e "$BACKUP_DIR" ] && [ -e "$DEST_BUNDLE" ]; then
    rm -rf -- "$BACKUP_DIR"
  fi
}
trap cleanup EXIT

STAGE_BUNDLE="${STAGE_DIR}/${BUNDLE_NAME}"
mkdir -p -- "${STAGE_BUNDLE}/Contents/Linux" "${STAGE_BUNDLE}/Contents/Resources"

# Copy an explicit allowlist of regular files so stale build artifacts or seals never leak.
cp -- "${BUILT_BUNDLE}/Contents/Resources/manifest.json" "${STAGE_BUNDLE}/Contents/Resources/manifest.json"
cp -- "${BUILT_BUNDLE}/Contents/Linux/Mht" "${STAGE_BUNDLE}/Contents/Linux/Mht"
chmod 0644 -- "${STAGE_BUNDLE}/Contents/Resources/manifest.json"
chmod 0755 -- "${STAGE_BUNDLE}/Contents/Linux/Mht"

# Unconditionally wipe any stale seal files before optional minisign sealing.
rm -f -- "${STAGE_BUNDLE}/Contents/CHECKSUMS" "${STAGE_BUNDLE}/Contents/CHECKSUMS.minisig"

# Optional Ed25519 minisign seal matching tc4linux trust verification (Contents/CHECKSUMS).
if [ -n "${MINISIGN_SECRET_KEY:-}" ]; then
  command -v minisign >/dev/null 2>&1 || {
    echo "error: MINISIGN_SECRET_KEY is set, but minisign is not installed" >&2
    exit 1
  }
  command -v sha256sum >/dev/null 2>&1 || {
    echo "error: sha256sum is required to generate Contents/CHECKSUMS" >&2
    exit 1
  }
  if [ ! -f "$MINISIGN_SECRET_KEY" ]; then
    echo "error: MINISIGN_SECRET_KEY file not found: ${MINISIGN_SECRET_KEY}" >&2
    exit 1
  fi

  (
    cd -- "$STAGE_BUNDLE"
    LC_ALL=C find Contents -type f \
      ! -path 'Contents/CHECKSUMS' \
      ! -path 'Contents/CHECKSUMS.minisig' \
      | LC_ALL=C sort \
      | while IFS= read -r relpath; do
          sha256sum -- "$relpath"
        done > Contents/CHECKSUMS
  )

  MINISIGN_ARGS=(
    -S
    -s "$MINISIGN_SECRET_KEY"
    -m "${STAGE_BUNDLE}/Contents/CHECKSUMS"
    -x "${STAGE_BUNDLE}/Contents/CHECKSUMS.minisig"
  )
  if [ -n "${MINISIGN_TRUSTED_COMMENT:-}" ]; then
    MINISIGN_ARGS+=(-t "$MINISIGN_TRUSTED_COMMENT")
  fi
  minisign "${MINISIGN_ARGS[@]}"
  chmod 0644 -- "${STAGE_BUNDLE}/Contents/CHECKSUMS" "${STAGE_BUNDLE}/Contents/CHECKSUMS.minisig"
fi

# Verify bundle invariants: regular files & directories only, zero symlinks, 0755 executable.
NON_REGULAR="$(find "$STAGE_BUNDLE" -not -type f -not -type d)"
if [ -n "$NON_REGULAR" ]; then
  echo "error: bundle contains symlinks or special files:" >&2
  echo "$NON_REGULAR" >&2
  exit 1
fi
if [ ! -x "${STAGE_BUNDLE}/Contents/Linux/Mht" ]; then
  echo "error: bundle executable is not executable" >&2
  exit 1
fi

# Atomic swap via sibling staging directory instead of bare rm -rf before copy.
if [ -e "$DEST_BUNDLE" ] || [ -L "$DEST_BUNDLE" ]; then
  BACKUP_DIR="$(mktemp -d "${RESOLVED_OUT_DIR}/.${BUNDLE_NAME}.old.XXXXXX")"
  rm -rf -- "$BACKUP_DIR"
  mv -- "$DEST_BUNDLE" "$BACKUP_DIR"
fi

if ! mv -- "$STAGE_BUNDLE" "$DEST_BUNDLE"; then
  if [ -n "$BACKUP_DIR" ] && [ -e "$BACKUP_DIR" ]; then
    mv -- "$BACKUP_DIR" "$DEST_BUNDLE" || true
  fi
  echo "error: failed to install ${DEST_BUNDLE}" >&2
  exit 1
fi

if [ -n "$BACKUP_DIR" ] && [ -e "$BACKUP_DIR" ]; then
  rm -rf -- "$BACKUP_DIR"
  BACKUP_DIR=""
fi

echo "built ${DEST_BUNDLE}"
echo "install it in tc4linux via Plugins -> Install, then enable it."
