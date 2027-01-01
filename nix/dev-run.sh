#!/usr/bin/env bash
# The browser of this tree with the engine of dev-engine.sh, for trying calls on real sites. Its own profile
# ($WPE_DEV/profile), so the installed browser's is not touched.
#
#   web/nix/dev-run.sh [ADDRESS…]
#
# MEMRIUM_WEB_SHARE_NET: pages' processes keep the network here (calls need it until the network process hands them
# sockets, web/WEB.md). A page that takes over its process then has the network too: for trying, not for every day.
set -e
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
export WPE_DEV=${WPE_DEV:-$HOME/Data/wpe-build}
engine=$WPE_DEV/engine/bin/memrium_web_engine
[ -x "$engine" ] || { echo "no engine: web/nix/dev-build.sh, then web/nix/dev-engine.sh" >&2; exit 1; }

# the run-time variables of the engine's nix shell
"$here/dev-engine.sh" run "declare -px LD_LIBRARY_PATH GIO_EXTRA_MODULES GST_PLUGIN_SYSTEM_PATH_1_0 XDG_DATA_DIRS PATH > $WPE_DEV/engine.env"
cat > "$WPE_DEV/engine-run" <<RUN
#!/usr/bin/env bash
. "$WPE_DEV/engine.env"
export MEMRIUM_WEB_SHARE_NET=1
# what calls do, in the terminal (addresses included)
export MEMRIUM_WEB_RTC_LOG=1
exec "$engine" "\$@"
RUN
chmod +x "$WPE_DEV/engine-run"

(cd "$root" && nix-shell shell.nix --run 'cargo build --release -p memrium-web')
mkdir -p "$WPE_DEV/profile/data" "$WPE_DEV/profile/cache"
XDG_DATA_HOME=$WPE_DEV/profile/data XDG_CACHE_HOME=$WPE_DEV/profile/cache \
    MEMRIUM_WEB_ENGINE=$WPE_DEV/engine-run exec "$root/target/release/memrium_web" "$@"
