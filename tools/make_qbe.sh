#!/bin/sh
# Build the QBE backend (a pinned commit) into .qbe-build/qbe.
# QBE: the compiler backend from https://c9x.me/compile/ — "A Quick Backend".
# License: see vendor/qbe LICENSE
set -e
REPO=https://github.com/ibara/qbe
COMMIT=cd778b44ba11925d65ee10ff29fe22d4a45809dd
BUILD_DIR=.qbe-build
QBE_DIR=$BUILD_DIR/qbe

if [ -x "$QBE_DIR/qbe" ]; then
    echo "qbe already built: $QBE_DIR/qbe"
    exit 0
fi

mkdir -p $BUILD_DIR
if [ ! -d "$QBE_DIR" ]; then
    echo "cloning qbe (pinned $COMMIT)..."
    git clone --filter=blob:none $REPO $QBE_DIR
fi
cd $QBE_DIR
git fetch --depth 1 origin $COMMIT 2>/dev/null || true
git checkout $COMMIT
make -j$(nproc 2>/dev/null || echo 4)
echo "qbe built: $QBE_DIR/qbe"
