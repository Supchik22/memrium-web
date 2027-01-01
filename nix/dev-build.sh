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

# our WebRTC library, which WebKit links to
export rtc=$here/../rtc
nix-shell "$here/../../shell.nix" --run "cd $rtc && CARGO_TARGET_DIR=$WPE_DEV/rtc-target cargo build --release" </dev/null

exec nix-shell "$here/wpewebkit.nix" --run '
set -e
export out=$WPE_DEV/prefix dev=$WPE_DEV/prefix
# (the configure hook takes the prefix from here, not from `out`)
export prefix=$WPE_DEV/prefix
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
# (an older build directory: bring what changed in wpewebkit.nix since it was configured)
grep -qx "CMAKE_INSTALL_PREFIX:PATH=$prefix" CMakeCache.txt && grep -qx "ENABLE_WEB_RTC:BOOL=ON" CMakeCache.txt &&
  grep -q "^MEMRIUM_RTC_LIB:[A-Z]*=$WPE_DEV/" CMakeCache.txt ||
  cmake -DCMAKE_INSTALL_PREFIX="$prefix" -DENABLE_WEB_RTC=ON -DMEMRIUM_RTC_DIR="$(cd "$rtc" && pwd)" \
    -DMEMRIUM_RTC_LIB="$WPE_DEV/rtc-target/release/libmemrium_web_rtc.a" .
nice ninja -j "$JOBS" $NINJA_ARGS
[ -n "$NINJA_ARGS_ONLY" ] || ninja -j "$JOBS" install
'
