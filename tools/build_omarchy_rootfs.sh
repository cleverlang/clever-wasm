#!/bin/bash
# Builds the Omarchy disk image that clever-unkernel and CleverBox.app boot: Arch Linux ARM with
# the packages and user setup of Omarchy, as a compressed EROFS file system labelled kwroot. The
# kernel is not in it: it comes from the unkernel bundle.
#
#   tools/build_omarchy_rootfs.sh [--output FILE] [--force] [--rebuild-packages] [--record-cache] [--jobs N]
#
# Everything runs in Docker (arm64), in three steps:
#   1. packages    ALARM root file system (pinned sha256 and OpenPGP signature) + pacman, which
#                  checks every package's signature. Kept as the Docker image
#                  clever-omarchy:packages-HASH, so it runs again only when its inputs change.
#   2. configure   tools/omarchy/configure.sh and tools/omarchy/files. Seconds.
#   3. image       mkfs.erofs and fsck.erofs. A minute or two.
# Once for each set of packages, between 1 and 2: the desktop of an image made quickly runs in the
# sandbox (out/unkernel_host), and the shaders and QML it compiles are kept for the real image.
# A run with nothing changed does nothing. Arch's repositories roll, so step 1 on another day
# installs other versions of Arch's packages; the JSON next to the image records them.
#
# Boot switches of the image, on the kernel command line:
#   omarchy.boot=desktop|console|text   omarchy.session=hyprland|sway
# (see tools/omarchy/files/usr/local/sbin/kw-init)
set -euo pipefail

omarchy_version=${OMARCHY_VERSION:-4.6.1}
theme=${OMARCHY_THEME:-tokyo-night}
user=omarchy
hostname=omarchy

alarm_url=${ALARM_URL:-http://os.archlinuxarm.org/os/ArchLinuxARM-aarch64-latest.tar.gz}
alarm_sha256=${ALARM_SHA256:-42a4eeaa038994ffd31fa173256ef2f0ef511358eeb41b9ea1f8626391b9b319}
alarm_key=68B3537F39A313B3E574D06777193F152BDBE6A6
omarchy_key=40DFB630FF42BCFFB047046CF0134EE680CAC571
tools_image=clever-omarchy:tools

die() { echo "build_omarchy_rootfs: $*" >&2; exit 1; }
note() { echo "[$(date +%H:%M:%S)] $*"; }
usage() {
    sed -n '2,/^set -euo/p' "$0" | sed '$d; s/^# \{0,1\}//'
    cat <<'USAGE'
Options:
  --output FILE        the image (default ~/.cache/clever-wasm/omarchy/omarchy-arm64.erofs); its
                       manifest goes next to it, as FILE with .json for .erofs
  --force              configure and write the image again even if nothing changed
  --rebuild-packages   install the packages again too
  --record-cache       record the warm caches again (after a change of the sandbox's CPU features)
  --no-warm-cache      do not record them; a recording that exists is still used
  --jobs N             CPUs for Docker (default 4)
Environment: OMARCHY_VERSION, OMARCHY_THEME, OMARCHY_EXTRA_PACKAGES, ALARM_URL, ALARM_SHA256,
UNKERNEL_HOST and UNKERNEL_WASM (the runner and the kernel that record the warm caches).
USAGE
}

cache=${XDG_CACHE_HOME:-$HOME/.cache}/clever-wasm/omarchy
output=$cache/omarchy-arm64.erofs
force=0 rebuild_packages=0 record=1 jobs=4
while (($#)); do
    case $1 in
    --output) output=${2:?--output needs a file}; shift ;;
    --output=*) output=${1#*=} ;;
    --jobs) jobs=${2:?--jobs needs a number}; shift ;;
    --jobs=*) jobs=${1#*=} ;;
    --force) force=1 ;;
    --rebuild-packages) rebuild_packages=1 force=1 ;;
    --record-cache) record=2 ;;
    --no-warm-cache) record=0 ;;
    -h | --help) usage; exit 0 ;;
    *) die "unknown option: $1 (see --help)" ;;
    esac
    shift
done
[[ $jobs =~ ^[1-9][0-9]*$ ]] || die "--jobs needs a number, not $jobs"
[[ $output == *.erofs ]] || die "--output must end in .erofs"

here=$(cd "$(dirname "${BASH_SOURCE[0]}")/omarchy" && pwd)
sha256=(shasum -a 256)
! command -v sha256sum > /dev/null || sha256=(sha256sum)
sha256() { "${sha256[@]}" "$@" | cut -d' ' -f1; }
tree_hash() { (cd "$here" && find "$@" -type f -exec "${sha256[@]}" {} + | LC_ALL=C sort -k2 | sha256); }

command -v docker > /dev/null || die "docker is not installed. Install Docker Desktop, OrbStack or Colima and start it."
docker info > /dev/null 2>&1 || die "docker is installed but its daemon does not answer. Start it and try again."
mkdir -p "$cache" "$(dirname "$output")"
output=$(cd "$(dirname "$output")" && pwd)/$(basename "$output")
manifest=${output%.erofs}.json
container=clever-omarchy-$$
work=
trap 'docker rm -f "$container" > /dev/null 2>&1 || true; rm -rf "$work"; rm -f "$output.partial" "$manifest.partial" "$cache/.alarm.partial"' EXIT
run=(docker run --platform linux/arm64 --cpus "$jobs")

packages_hash=$({ echo "$omarchy_version $alarm_sha256 ${OMARCHY_EXTRA_PACKAGES:-}"; tree_hash install.sh packages.txt; } | sha256 | cut -c1-16)
packages_image=clever-omarchy:packages-$packages_hash
# The caches of a first session, recorded in the sandbox (record-cache.sh) once for each set of
# packages and kept next to the image.
warm=${output%.erofs}.warm-$packages_hash.tar
work=$(dirname "$output")/.recording-$$
runner=${UNKERNEL_HOST:-$(dirname "$here")/../out/unkernel_host}
kernel=${UNKERNEL_WASM:-/private/tmp/unkernel-inspect/npm-pkg/latest/package/dist/unkernel.wasm}
can_record=1
if ((!record)); then
    can_record=0
elif [[ ! -x $runner || ! -s $kernel ]]; then
    can_record=0
    [[ -s $warm ]] || note "no warm caches in this image: recording them needs $runner and $kernel (UNKERNEL_HOST, UNKERNEL_WASM)"
fi
((record != 2)) || rm -f "$warm"
set_inputs_hash() {
    inputs_hash=$({ echo "$packages_hash $theme $user $hostname"; tree_hash configure.sh manifest.sh files; [[ ! -s $warm ]] || sha256 "$warm"; } | sha256 | cut -c1-16)
}
set_inputs_hash
if ((!force)) && [[ -s $warm || $can_record == 0 ]] && [[ -s $output && -s $manifest ]] && grep -q "\"inputs\": \"$inputs_hash\"" "$manifest"; then
    note "$output is up to date (--force builds it again)"
    exit 0
fi

# mkfs.erofs, sqv and jq, none of which macOS has.
docker image inspect "$tools_image" > /dev/null 2>&1 || {
    note "tools image"
    docker build --platform linux/arm64 -q -t "$tools_image" - > /dev/null <<'DOCKERFILE'
FROM debian:trixie-slim
RUN apt-get update && apt-get install -y --no-install-recommends erofs-utils jq sqv && rm -rf /var/lib/apt/lists/*
DOCKERFILE
}

if ((rebuild_packages)) || ! docker image inspect "$packages_image" > /dev/null 2>&1; then
    alarm=$cache/ArchLinuxARM-aarch64-latest.tar.gz
    if [[ ! -s $alarm || $(sha256 "$alarm") != "$alarm_sha256" ]]; then
        note "downloading $alarm_url"
        curl -fL --retry 3 -o "$cache/.alarm.partial" "$alarm_url"
        got=$(sha256 "$cache/.alarm.partial")
        [[ $got == "$alarm_sha256" ]] || die "$alarm_url has sha256 $got, not the pinned $alarm_sha256.
The file is replaced upstream from time to time. Set ALARM_SHA256=$got to use the new one; its signature is checked either way."
        mv "$cache/.alarm.partial" "$alarm"
        rm -f "$alarm.sig"
    fi
    [[ -s $alarm.sig ]] || curl -fL --retry 3 -o "$alarm.sig" "$alarm_url.sig"
    note "checking the signature of $(basename "$alarm")"
    signer=$("${run[@]}" --rm --network none -v "$cache:/cache:ro" -v "$here:/build:ro" "$tools_image" \
        sqv --keyring "/build/$alarm_key.asc" "/cache/$(basename "$alarm").sig" "/cache/$(basename "$alarm")") ||
        die "the signature of $alarm does not verify"
    [[ $signer == "$alarm_key" ]] || die "$alarm is signed by $signer, not by $alarm_key"

    note "installing the packages of Omarchy $omarchy_version (about 1.2 GB to download)"
    base=$(docker import --platform linux/arm64 "$alarm")
    log=$cache/install.log
    extra=()
    read -ra extra <<< "${OMARCHY_EXTRA_PACKAGES:-}"
    "${run[@]}" --name "$container" -v "$here:/build:ro" "$base" bash /build/install.sh \
        "$omarchy_version" "$alarm_key" "$omarchy_key" ${extra[@]+"${extra[@]}"} > "$log" 2>&1 ||
        { tail -30 "$log" >&2; die "installing the packages failed; the whole log is $log"; }
    docker commit "$container" "$packages_image" > /dev/null
    docker rm "$container" > /dev/null
    docker rmi "$base" > /dev/null 2>&1 || true
fi

# make_image IMAGE WARM-CACHE [quick]: the configured packages to IMAGE and its manifest. With
# "quick", uncompressed.
make_image() {
    local image=$1 warm=$2 quick=${3:-} mounts=()
    [[ ! -s $warm ]] || mounts=(-v "$warm:/warm.tar:ro")
    note "configuring"
    docker rm -f "$container" > /dev/null 2>&1 || true
    "${run[@]}" --name "$container" --network none -v "$here:/build:ro" ${mounts[@]+"${mounts[@]}"} "$packages_image" \
        bash /build/configure.sh "$user" "$hostname" "$theme"
    # zstd at 128 KiB is what the kernel bundle's own images use: it unpacks fast there (LZ4 goes
    # through a bounce buffer).
    note "writing $image"
    docker export "$container" | "${run[@]}" --rm -i --network none -v "$(dirname "$image"):/out" -v "$here:/build:ro" -e QUICK="$quick" "$tools_image" \
        bash /build/manifest.sh "$(basename "$image")" "$(basename "${image%.erofs}.json")" "$inputs_hash" "$omarchy_version" "$theme" \
        "$alarm_url" "$alarm_sha256" "$alarm_key" "$omarchy_key" "$hostname"
}

# The caches of a first session: without them Quickshell and Mesa compile for a minute and more of
# CPU time after every boot, as the image keeps nothing.
if ((can_record)) && [[ ! -s $warm ]]; then
    note "recording the warm caches: an image without them first"
    mkdir "$work"
    make_image "$work/cold.erofs" "" quick
    cp "$here/record-cache.sh" "$work/"
    note "running its desktop in the sandbox (some minutes)"
    if "$runner" "$kernel" --cpus 4 --mem 3072 --disk "$work/cold.erofs" --display 1280x800 --mount "$work:/host" --timeout 900 \
        --screenshot "$work/screen.png" --cmd "bash /host/record-cache.sh" > "$work/console.log" 2>&1 && [[ -s $work/warm.tar ]]; then
        grep -a '^record-cache:' "$work/console.log" || true
        # It comes out of a sandbox: nothing but files and directories, under the two names.
        if tar -tvf "$work/warm.tar" | grep -Ev '^[-d]' || tar -tf "$work/warm.tar" | grep -Ev '^(quickshell|mesa_shader_cache[a-z_]*)/' ||
            tar -tf "$work/warm.tar" | grep -F ..; then
            die "the recorded caches have unexpected entries (above)"
        fi
        rm -f "${output%.erofs}".warm-*.tar
        mv "$work/warm.tar" "$warm"
        set_inputs_hash
    else
        cp "$work/console.log" "$cache/record.log"
        note "recording the caches failed, so the image is built without them; the console is in $cache/record.log"
    fi
    rm -rf "$work"
fi

make_image "$output" "$warm"
note "done: $output ($(($(wc -c < "$output") / 1048576)) MiB), $manifest"
