#!/bin/bash
# Runs as root in the sandbox, on the desktop of an image without caches: uses the desktop a
# little and saves what Quickshell and Mesa compiled meanwhile as warm.tar next to this script (a
# directory of the host). Not in Docker: Mesa's entries are for the CPU features of the sandbox.
set -uo pipefail
here=$(dirname "$0") home=/home/omarchy
say() { echo "record-cache: $(cut -d' ' -f1 /proc/uptime) s: $*"; }
state=
while state=$(cat /run/omarchy-vm/desktop-state 2> /dev/null); [[ $state != ready ]]; do
    case $state in
    timeout* | no-display) say "no desktop: $state"; exit 1 ;;
    esac
    sleep 1
done
say "desktop ready"

ticks() { # the CPU time of the shell and the compositor so far, in hundredths of a second
    local pid stat sum=0
    for pid in $(pgrep -x 'quickshell|Hyprland'); do
        read -r stat 2> /dev/null < "/proc/$pid/stat" || continue
        # shellcheck disable=SC2086 # the fields after "(name) "
        set -- ${stat##*) }
        sum=$((sum + ${12} + ${13}))
    done
    echo "$sum"
}
settle() { # until they have used under 10% of a CPU for 5 s
    local before after
    before=$(ticks)
    for ((i = 0; i < 36; i++)); do
        sleep 5
        after=$(ticks)
        ((after - before >= 50)) || return 0
        before=$after
    done
    say "still busy after 180 s"
}
settle
say "idle after $(ticks) ticks of CPU"
desk=/usr/lib/omarchy-vm/desk
for step in "omarchy-launch-terminal" "omarchy-shell shell toggle omarchy.menu {\"menu\":\"root\"}" \
    "omarchy-shell shell toggle omarchy.menu {\"menu\":\"root\"}" "omarchy-shell omarchy.dock apps" "omarchy-shell omarchy.dock apps"; do
    read -ra command <<< "$step"
    "$desk" "${command[@]}" < /dev/null > /dev/null 2>&1 &
    sleep 3
    settle
    say "$step"
done
# Both caches are written in the background.
sleep 5
cd $home/.cache || exit 1
du -s ./* | sort -rn | head
tar -cf "$here/warm.tar.partial" quickshell mesa_shader_cache* || exit 1
sync
mv "$here/warm.tar.partial" "$here/warm.tar"
say "saved $(stat -c %s "$here/warm.tar") bytes"
