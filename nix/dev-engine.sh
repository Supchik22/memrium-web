#!/usr/bin/env bash
# The engine of engine.nix, built against the WebKit of dev-build.sh, without rebuilding WPE through nix.
#
#   web/nix/dev-engine.sh                     # build into $WPE_DEV/engine
#   web/nix/dev-engine.sh run COMMAND…        # run a command with what that engine needs at run time
set -e
here=$(cd "$(dirname "$0")" && pwd)
export WPE_DEV=${WPE_DEV:-$HOME/Data/wpe-build}
export here
export what="$*"
exec nix-shell "$here/engine.nix" --arg wpewebkit '(import <nixpkgs> { }).libwpe' --run '
set -e
export PKG_CONFIG_PATH=$WPE_DEV/prefix/lib/pkgconfig:$PKG_CONFIG_PATH
export LD_LIBRARY_PATH=$WPE_DEV/prefix/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
export GIO_EXTRA_MODULES=$(pkg-config --variable=giomoduledir gio-2.0)
for p in $buildInputs; do [ -d "$p/lib/gio/modules" ] && GIO_EXTRA_MODULES=$p/lib/gio/modules:$GIO_EXTRA_MODULES; done
case $what in
run\ *) eval "${what#run }" ;;
*)
  export out=$WPE_DEV/engine
  work=$(mktemp -d)
  cd "$work"
  eval "$buildPhase"
  eval "$installPhase"
  rm -rf "$work" ;;
esac
'
