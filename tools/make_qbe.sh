#!/bin/sh
# Build a pinned QBE plus Piskra's tracked backend patches.
set -eu
REPO=https://github.com/ibara/qbe
COMMIT=cd778b44ba11925d65ee10ff29fe22d4a45809dd
BUILD_DIR=.qbe-build
QBE_DIR=$BUILD_DIR/qbe
TOOL_DIR=$(CDPATH='' cd "$(dirname "$0")" && pwd)
case "${OS:-}" in Windows_NT) EXE=.exe ;; *) EXE= ;; esac
JOBS=${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}

mkdir -p "$BUILD_DIR"
if [ ! -d "$QBE_DIR/.git" ]; then
    echo "cloning qbe (pinned $COMMIT)..."
    git clone --filter=blob:none "$REPO" "$QBE_DIR"
fi
if [ "$(git -C "$QBE_DIR" rev-parse HEAD 2>/dev/null || true)" != "$COMMIT" ]; then
    git -C "$QBE_DIR" fetch --depth 1 origin "$COMMIT"
    git -C "$QBE_DIR" checkout --detach "$COMMIT"
fi
changed=0
for patch in qbe-const-div.patch qbe-windows.patch; do
    if git -C "$QBE_DIR" apply --reverse --check "$TOOL_DIR/$patch" >/dev/null 2>&1; then
        :
    else
        echo "qbe: applying $patch"
        git -C "$QBE_DIR" apply "$TOOL_DIR/$patch"
        changed=1
    fi
done
if [ "$changed" -eq 1 ] || [ ! -x "$QBE_DIR/qbe$EXE" ] || [ "$TOOL_DIR/qbe-const-div.patch" -nt "$QBE_DIR/qbe$EXE" ] || [ "$TOOL_DIR/qbe-windows.patch" -nt "$QBE_DIR/qbe$EXE" ]; then
    make -C "$QBE_DIR" -j"$JOBS"
fi
echo "qbe built: $QBE_DIR/qbe$EXE"
