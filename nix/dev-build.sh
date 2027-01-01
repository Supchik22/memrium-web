#!/usr/bin/env bash
# Incremental WPE WebKit build, for work on WebKit itself (the recipe in wpewebkit.nix starts from nothing each time).
# Same source, patches and flags; object files stay, so a second run builds only what changed.
#
#   web/nix/dev-build.sh            # unpack and configure on the first run, then build and install
#
# WPE_DEV: where everything goes (default ~/Data/wpe-build). Installed into $WPE_DEV/prefix.
# JOBS: parallel compilers (default 8).
set -e

here=$(cd "$(dirname "$0")" && pwd)
export WPE_DEV=${WPE_DEV:-$HOME/Data/wpe-build}
export JOBS=${JOBS:-8}
mkdir -p "$WPE_DEV"

exec nix-shell "$here/wpewebkit.nix" --run '
set -e
export out=$WPE_DEV/prefix dev=$WPE_DEV/prefix
export NIX_BUILD_CORES=$JOBS
cd "$WPE_DEV"
if [ ! -f .unpacked ]; then
  unpackPhase
  mv "$sourceRoot" source
  (cd source && patchPhase)
  touch .unpacked
fi
cd source
if [ ! -f build/build.ninja ]; then
  cmakeConfigurePhase   # leaves us in source/build
else
  cd build
fi
nice ninja -j "$JOBS"
ninja install
'
