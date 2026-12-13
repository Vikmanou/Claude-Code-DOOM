#!/usr/bin/env bash
set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DATA_DIR="${HOME}/.local/share/cc-doom"
WAD_DIR="${DATA_DIR}/wad"
DOOMGENERIC_DIR="${DATA_DIR}/doomgeneric"
PLUGIN_DIR="${HOME}/.claude/skills/cc-doom"
FREEDOOM_VER="0.13.0"
FREEDOOM_URL="https://github.com/freedoom/freedoom/releases/download/v${FREEDOOM_VER}/freedoom-${FREEDOOM_VER}.zip"

for cmd in git gcc make curl unzip; do
  if ! command -v "$cmd" >/dev/null 2>&1; then
    echo "Error: required tool '$cmd' is not installed." >&2
    exit 1
  fi
done

mkdir -p "$DATA_DIR" "$WAD_DIR"

echo "==> 1/4 Preparing doomgeneric (Chocolate Doom)..."
if [ ! -d "${DOOMGENERIC_DIR}/.git" ]; then
  git clone --depth 1 https://github.com/ozkl/doomgeneric.git "$DOOMGENERIC_DIR"
else
  git -C "$DOOMGENERIC_DIR" checkout -- doomgeneric/i_input.c doomgeneric/i_sound.c 2>/dev/null || true
fi

cp "${REPO_DIR}/engine/doomgeneric_cc.c" "${DOOMGENERIC_DIR}/doomgeneric/"
cp "${REPO_DIR}/engine/cc_sound.c" "${DOOMGENERIC_DIR}/doomgeneric/"
cp "${REPO_DIR}/engine/Makefile.cc" "${DOOMGENERIC_DIR}/doomgeneric/"

if ! git -C "$DOOMGENERIC_DIR" apply --check --reverse "${REPO_DIR}/engine/doomgeneric.patch" 2>/dev/null; then
  git -C "$DOOMGENERIC_DIR" apply "${REPO_DIR}/engine/doomgeneric.patch"
fi

echo "==> 2/4 Building cc-doom (-O3, 35 FPS, DMX + MUS audio)..."
JOBS="$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)"
make -C "${DOOMGENERIC_DIR}/doomgeneric" -f Makefile.cc clean
make -C "${DOOMGENERIC_DIR}/doomgeneric" -f Makefile.cc -j"${JOBS}"
cp "${DOOMGENERIC_DIR}/doomgeneric/cc-doom" "${DATA_DIR}/cc-doom.new"
mv -f "${DATA_DIR}/cc-doom.new" "${DATA_DIR}/cc-doom"

echo "==> 3/4 Installing open-source Freedoom ${FREEDOOM_VER} WADs (BSD-3-Clause)..."
if [ ! -f "${WAD_DIR}/freedoom1.wad" ] || [ ! -f "${WAD_DIR}/freedoom2.wad" ]; then
  TMP_ZIP="$(mktemp)"
  curl -fL "$FREEDOOM_URL" -o "$TMP_ZIP"
  unzip -qo "$TMP_ZIP" -d "$WAD_DIR"
  rm -f "$TMP_ZIP"
  cp -f "${WAD_DIR}/freedoom-${FREEDOOM_VER}/freedoom1.wad" "${WAD_DIR}/freedoom1.wad"
  cp -f "${WAD_DIR}/freedoom-${FREEDOOM_VER}/freedoom2.wad" "${WAD_DIR}/freedoom2.wad"
fi

echo "==> 4/4 Installing global Claude Code plugin to ${PLUGIN_DIR}..."
mkdir -p "${PLUGIN_DIR}/.claude-plugin" "${PLUGIN_DIR}/hooks" "${PLUGIN_DIR}/tests"
cp "${REPO_DIR}/.claude-plugin/plugin.json" "${PLUGIN_DIR}/.claude-plugin/"
cp "${REPO_DIR}/hooks/hooks.json" "${REPO_DIR}/hooks/register.tsx" "${REPO_DIR}/hooks/keys.tsx" "${PLUGIN_DIR}/hooks/"
cp "${REPO_DIR}/tests/doom.test.tsx" "${PLUGIN_DIR}/tests/"
cp "${REPO_DIR}/tsconfig.json" "${REPO_DIR}/README.md" "${REPO_DIR}/LICENSE" "${PLUGIN_DIR}/"

echo ""
echo "Done! Start a new Claude Code session and run:"
echo "  /doom"
echo ""
echo "Tip: Drop your own commercial IWAD (doom.wad / doom2.wad) in ${WAD_DIR} to play the original 1993 levels."
