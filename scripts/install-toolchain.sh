#!/usr/bin/env bash
# Install the pinned Blood 0.0.25 compiler into .toolchain/ for Shot.
# Linux x86_64 only (the target for this workspace).
# Usage: bash scripts/install-toolchain.sh [--force]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

BLOOD_VER="0.0.25"
BLOOD_TAG="v${BLOOD_VER}"
BLOOD_REPO="anomalyco/blood"
REV="live-blood-${BLOOD_VER}"
DEST="$ROOT/.toolchain/${REV}"
LINK="$ROOT/.toolchain/blood-${BLOOD_VER}"

FORCE=0
[ "${1:-}" = "--force" ] && FORCE=1

if [ -x "$LINK" ] && [ "$FORCE" = "0" ]; then
  echo "install-toolchain.sh: blood ${BLOOD_VER} already present at $LINK"
  exit 0
fi

case "$(uname -s)/$(uname -m)" in
  Linux/x86_64)  PLATFORM="linux-x86_64" ;;
  Linux/aarch64) PLATFORM="linux-arm64" ;;
  *) echo "install-toolchain.sh: unsupported platform $(uname -s)/$(uname -m)" >&2; exit 1 ;;
esac

TAR_NAME="blood-${BLOOD_VER}-${PLATFORM}.tar.gz"
URL="https://github.com/${BLOOD_REPO}/releases/download/${BLOOD_TAG}/${TAR_NAME}"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/shot-blood.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

echo "install-toolchain.sh: downloading $URL"
curl -fL -o "$TMP/$TAR_NAME" "$URL"
rm -rf "$DEST"
mkdir -p "$DEST"
tar -xzf "$TMP/$TAR_NAME" -C "$DEST"

if [ ! -x "$DEST/bin/blood" ]; then
  echo "install-toolchain.sh: $DEST/bin/blood missing after extract" >&2
  exit 1
fi

mkdir -p "$ROOT/.toolchain"
ln -sfn "$REV/bin/blood" "$LINK"
echo "install-toolchain.sh: installed blood ${BLOOD_VER} -> $LINK"
