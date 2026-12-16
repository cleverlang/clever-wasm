#!/bin/bash
# Runs as root in a container of the Arch Linux ARM root file system: the packages. The result
# is kept as a Docker image, so this runs again only when it or the package list changes.
#   install.sh OMARCHY-VERSION ALARM-KEY-FINGERPRINT OMARCHY-KEY-FINGERPRINT EXTRA-PACKAGE...
set -euo pipefail
version=$1 alarm_key=$2 omarchy_key=$3
shift 3
export LC_ALL=C
mirror=https://arm-stable-mirror.omarchy.org
omarchy=https://pkgs.omarchy.org/stable

# /proc/mounts shows no mount point for / that pacman's CheckSpace likes, and its download
# sandbox needs Landlock and a user switch that containers may refuse.
cat > /etc/pacman.conf <<CONF
[options]
HoldPkg = pacman glibc
Architecture = aarch64
ParallelDownloads = 4
DisableSandbox
SigLevel = Required DatabaseOptional
LocalFileSigLevel = Required
NoExtract = usr/share/man/* usr/share/doc/* usr/share/gtk-doc/* usr/share/info/*
NoExtract = usr/share/help/* usr/share/locale/* !usr/share/locale/locale.alias !usr/share/locale/en*/*
NoExtract = usr/include/* usr/lib/*.a usr/lib/cmake/* usr/lib/pkgconfig/* usr/share/pkgconfig/*
NoExtract = boot/* usr/lib/firmware/* usr/share/gir-1.0/* usr/share/vala/*

[omarchy]
Server = $omarchy/\$arch

[core]
Server = $mirror/\$arch/\$repo

[extra]
Server = $mirror/\$arch/\$repo

[alarm]
Server = $mirror/\$arch/\$repo
CONF

# Trust: the two signing keys, by the fingerprints the caller pins. Arch Linux ARM's comes with
# its root file system (which the caller has verified), Omarchy's from a key server.
pacman-key --init
pacman-key --populate archlinuxarm
pacman-key --finger "$alarm_key" > /dev/null || { echo "install: no key $alarm_key in archlinuxarm-keyring" >&2; exit 1; }
for server in hkps://keys.openpgp.org hkps://keyserver.ubuntu.com; do
    pacman-key --keyserver "$server" --recv-keys "$omarchy_key" && break
done
pacman-key --finger "$omarchy_key" > /dev/null || { echo "install: cannot fetch the key $omarchy_key" >&2; exit 1; }
pacman-key --lsign-key "$omarchy_key"

# The kernel and its firmware come from the bundle that boots the image.
pacman -Rdd --noconfirm linux-aarch64 linux-firmware mkinitcpio 2> /dev/null || true
mapfile -t firmware < <(pacman -Qq | grep -E '^linux-(aarch64|firmware)' || true)
(( ${#firmware[@]} == 0 )) || pacman -Rdd --noconfirm "${firmware[@]}"

pacman -Sy --noconfirm omarchy-keyring
pacman-key --populate
mapfile -t packages < <(sed 's/#.*//; s/[[:space:]]*$//; /^$/d' /build/packages.txt)
pacman -Su --needed --noconfirm "${packages[@]}" "$@"

got=$(pacman -Q omarchy | cut -d' ' -f2)
[[ $got == "$version"-* ]] || { echo "install: the repository has omarchy $got, not $version (set OMARCHY_VERSION to accept it)" >&2; exit 1; }

# The wallpapers are up to 5120x2880: 15 megapixels for the guest to decode on the CPU, for a
# display of one or two. 2560 wide is enough.
shrink() {
    local width
    width=$(ffprobe -v error -select_streams v:0 -show_entries stream=width -of csv=p=0 "$1")
    [[ $width =~ ^[0-9]+$ ]] && ((width > 2560)) || return 0
    local quality=(-q:v 2)
    [[ $1 != *.webp ]] || quality=(-quality 90)
    ffmpeg -v error -nostdin -y -i "$1" -vf scale=2560:-2:flags=lanczos -frames:v 1 "${quality[@]}" "/tmp/$$-${1##*/}" &&
        cat "/tmp/$$-${1##*/}" > "$1"
    rm -f "/tmp/$$-${1##*/}"
}
export -f shrink
# shellcheck disable=SC2016 # the inner shell expands it
find /usr/share/omarchy/themes -path '*/backgrounds/*' -not -path '*/intros/*' -type f \( -name '*.webp' -o -name '*.jpg' -o -name '*.png' \) -print0 |
    xargs -0 -P 4 -I{} bash -c 'shrink "$1"' _ {}
rm -rf /var/cache/pacman/pkg/* /var/lib/pacman/sync/* /usr/lib/modules /usr/lib/firmware
find /boot -mindepth 1 -delete
