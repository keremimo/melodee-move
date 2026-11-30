#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# Runs on a Move on Ableton's firmware, as root, from tools/deploy-stock.sh.
# Ableton's app is stopped the way the Move's own shutdown stops it
# (/etc/init.d/move stop), whatever is left holding /dev/ablspi0.0 is ended
# (as Schwung's standalone launcher does), melodee-move runs with the device
# to itself and realtime priority, and Ableton's app is started again
# however it ends: Shift + Back, Ctrl-C, the SSH connection dropping, or a
# crash. Nothing is installed or changed; a reboot is stock Move, always.
# Files Schwung's modules write while Melodee plays them, and Melodee's own
# card, are given back to the Move's user on the way out.
# Arguments go to melodee-move.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
[ "$(id -u)" = 0 ] || { echo "Run as root." >&2; exit 1; }
[ -e /dev/ablspi0.0 ] || { echo "No /dev/ablspi0.0: this is not a Move on Ableton's firmware." >&2; exit 1; }

holders() {
    for process in /proc/[0-9]*; do
        for descriptor in "$process"/fd/*; do
            case "$(readlink "$descriptor" 2>/dev/null)" in
            /dev/ablspi*) echo "${process#/proc/}"; break ;;
            esac
        done
    done
}
# Schwung's modules, played on the synth track, may write in Schwung's
# folder (logs, caches). Here they run as root; what this run made there
# goes back to the owner of /data/UserData (ableton), so Schwung can write
# it again. Older files are not touched.
SCHWUNG=/data/UserData/schwung
STARTED=$(mktemp /tmp/melodee-move.XXXXXX)
give_back() {
    owner=$(stat -c %u:%g /data/UserData 2>/dev/null) || return 0
    # Never a setuid helper (Schwung's schwung-heal is one): chown would
    # strip its setuid bit.
    [ -d "$SCHWUNG" ] && find "$SCHWUNG" -newer "$STARTED" -user root ! -perm -4000 -exec chown "$owner" {} \; 2>/dev/null
    # Melodee's own files, made here as root: its card (src/drivers/move_card.h, MELODEE_CARD for another), so
    # Melodee started by Schwung as that user can write them again.
    CARD=${MELODEE_CARD:-/data/UserData/melodee-card}
    [ -d "$CARD" ] && find "$CARD" -user root -exec chown "$owner" {} \; 2>/dev/null
    rm -f "$STARTED"
}
restore() {
    give_back
    # Ableton's app, and Schwung and every tool started from it, inherit what this run was given: a run's own card
    # (MELODEE_CARD, SAMPLE_BASE_STORAGE...) would become Tools > Melodee's until the next reboot. Started as at power-on.
    for name in $(env | sed -n -e 's/^\(MELODEE_[A-Za-z0-9_]*\)=.*/\1/p' -e 's/^\(SAMPLE_BASE_[A-Za-z0-9_]*\)=.*/\1/p'); do
        unset "$name"
    done
    pidof MoveLauncher >/dev/null 2>&1 || /etc/init.d/move start
}

melodee=""
# Hang-up, Ctrl-C and TERM are passed to melodee-move, which turns the
# lights off and blanks the screen; one still running 5 seconds later is
# stuck, and is killed. The EXIT trap brings Ableton's app back.
stop_melodee() {
    [ -n "$melodee" ] || return 0
    kill -TERM "$melodee" 2>/dev/null || return 0
    (sleep 5; kill -KILL "$melodee" 2>/dev/null) &
}
trap stop_melodee HUP INT TERM
trap restore EXIT

echo "Stopping Ableton's app (it comes back when melodee-move ends)..."
/etc/init.d/move stop
for name in MoveMessageDisplay MoveLauncher Move MoveOriginal schwung shadow_ui; do
    pids=$(pidof "$name") && kill $pids 2>/dev/null
done
tries=0
while [ -n "$(holders)" ] && [ "$tries" -lt 50 ]; do sleep 0.1; tries=$((tries + 1)); done
for pid in $(holders); do kill -9 "$pid" 2>/dev/null; done
[ -n "$(holders)" ] && sleep 0.5
if [ -n "$(holders)" ]; then
    echo "Something still holds /dev/ablspi0.0; giving up." >&2
    exit 1
fi

# In the background, so a signal reaches this script at once. Its control channel in run/ beside it (sample-base's
# runtime takes only a folder private to the user it runs as): `melodee-move --runtime-dir DIR/run --ctl status`.
mkdir -p "$HERE/run" && chmod 700 "$HERE/run"
"$HERE/melodee-move" --runtime-dir "$HERE/run" "$@" &
melodee=$!
status=0
while kill -0 "$melodee" 2>/dev/null; do
    wait "$melodee"
    status=$?
done
exit "$status"
