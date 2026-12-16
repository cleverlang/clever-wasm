#!/usr/bin/env bash
# Build CleverBox's Hypervisor.framework mode (macOS on Apple silicon): docs/CLEVERBOX_HYPERVISOR.md
#
#   tools/build_hv.sh [kernel|initrd|runner|all]   (default: all)
#
#   kernel   Linux $version for arm64, built in Docker (arm64) from kernel.org's tarball, checked
#            against a pinned sha256. Everything the machine needs is built in (no modules):
#            virtio-mmio block, net, 9P and rng, EROFS with zstd, overlayfs, the SBSA UART, GICv3.
#            -> ~/.cache/clever-wasm/hv/Image-$version-CONFIGHASH, and Image, a link to it.
#   initrd   a static BusyBox and the init that mounts the Omarchy image (Debian's busybox-static,
#            in Docker) -> ~/.cache/clever-wasm/hv/initrd-INITHASH.cpio.gz, and initrd.cpio.gz.
#   runner   out/cleverbox_hv: jit/unkernel_hv.c with jit/unkernel_host.c and jit/unkernel_net.c,
#            signed ad hoc with desktop/cleverbox_hv.entitlements (com.apple.security.hypervisor).
#            It needs the JIT that tools/build_unkernel.sh builds (CLEVER_BIN, CleverLang 0.3.2),
#            because `--exec-mode wasm` runs unkernel.wasm in the same binary.
#
# Nothing built here goes into the repository. A step whose inputs did not change does nothing.
set -euo pipefail
cd "$(dirname "$0")/.."
version=7.3.9
kernel_sha256=0b4e36affa68dcfe85fee4575e1760060fbf5d47b1794d63f9509c1a5dcc34ae
cache=${XDG_CACHE_HOME:-$HOME/.cache}/clever-wasm/hv
tools_image=clever-hv:kbuild
o=${JIT_OUT:-out}
jobs=${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || nproc)}
page_size=${HV_PAGE_SIZE:-16k} # the guest kernel's page size: 16k (Apple silicon's own, about 6% faster here) or 4k
die() { echo "build_hv: $*" >&2; exit 1; }
note() { echo "[$(date +%H:%M:%S)] $*"; }
sha256() { shasum -a 256 "$@" | cut -d' ' -f1; }
what=${1:-all}
case $what in kernel | initrd | runner | all) ;; *) die "unknown step $what (kernel, initrd, runner, all)" ;; esac
mkdir -p "$cache"

# Options on top of arm64's defconfig. Without modules every driver that defconfig builds as a
# module is left out, which also keeps the build short.
config_fragment() {
    cat <<'CONFIG'
# CONFIG_MODULES is not set
CONFIG_LOCALVERSION="-cleverbox-hv"
# CONFIG_LOCALVERSION_AUTO is not set
CONFIG_NR_CPUS=64
CONFIG_VIRTIO=y
CONFIG_VIRTIO_MMIO=y
CONFIG_VIRTIO_BLK=y
CONFIG_VIRTIO_NET=y
CONFIG_VIRTIO_CONSOLE=y
CONFIG_HW_RANDOM=y
CONFIG_HW_RANDOM_VIRTIO=y
CONFIG_NET_9P=y
CONFIG_NET_9P_VIRTIO=y
CONFIG_9P_FS=y
CONFIG_9P_FS_POSIX_ACL=y
CONFIG_9P_FS_SECURITY=y
CONFIG_EROFS_FS=y
CONFIG_EROFS_FS_XATTR=y
CONFIG_EROFS_FS_POSIX_ACL=y
CONFIG_EROFS_FS_SECURITY=y
CONFIG_EROFS_FS_ZIP=y
CONFIG_EROFS_FS_ZIP_LZMA=y
CONFIG_EROFS_FS_ZIP_DEFLATE=y
CONFIG_EROFS_FS_ZIP_ZSTD=y
CONFIG_OVERLAY_FS=y
CONFIG_TMPFS=y
CONFIG_TMPFS_POSIX_ACL=y
CONFIG_TMPFS_XATTR=y
CONFIG_DEVTMPFS=y
CONFIG_DEVTMPFS_MOUNT=y
CONFIG_DEVMEM=y
CONFIG_BLK_DEV_INITRD=y
CONFIG_RD_GZIP=y
CONFIG_SERIAL_AMBA_PL011=y
CONFIG_SERIAL_AMBA_PL011_CONSOLE=y
CONFIG_ARM_GIC_V3=y
CONFIG_ARM_PSCI_FW=y
CONFIG_IKCONFIG=y
CONFIG_IKCONFIG_PROC=y
CONFIG_FUSE_FS=y
CONFIG_UNIX=y
CONFIG_INET=y
CONFIG_IPV6=y
CONFIG_PACKET=y
CONFIG_CGROUPS=y
CONFIG_MEMCG=y
CONFIG_NAMESPACES=y
CONFIG_USER_NS=y
CONFIG_SECCOMP=y
CONFIG_SECCOMP_FILTER=y
CONFIG_BPF_SYSCALL=y
CONFIG_AUTOFS_FS=y
# CONFIG_DRM is not set
# CONFIG_SOUND is not set
# CONFIG_DEBUG_INFO is not set
# CONFIG_DEBUG_INFO_DWARF_TOOLCHAIN_DEFAULT is not set
CONFIG_DEBUG_INFO_NONE=y
CONFIG
    case $page_size in
    4k) echo CONFIG_ARM64_4K_PAGES=y ;;
    16k) printf '%s\n' CONFIG_ARM64_16K_PAGES=y CONFIG_ARM64_VA_BITS_48=y ;;
    *) die "HV_PAGE_SIZE must be 4k or 16k" ;;
    esac
}

tools() {
    docker image inspect "$tools_image" >/dev/null 2>&1 && return
    note "Docker tools image $tools_image"
    docker build --platform linux/arm64 -q -t "$tools_image" - >/dev/null <<'DOCKERFILE'
FROM debian:trixie-slim
RUN apt-get update && apt-get install -y --no-install-recommends build-essential flex bison bc \
    libssl-dev libelf-dev perl python3 xz-utils cpio gzip busybox-static kmod && rm -rf /var/lib/apt/lists/*
DOCKERFILE
}

build_kernel() {
    local hash image tarball=$cache/linux-$version.tar.xz
    hash=$({ echo "$version $kernel_sha256"; config_fragment; } | sha256 | cut -c1-16)
    image=$cache/Image-$version-$hash
    if [[ -f $image ]]; then ln -sf "$(basename "$image")" "$cache/Image"; note "kernel: $image (built before)"; return; fi
    command -v docker >/dev/null || die "docker is not installed (Docker Desktop, OrbStack or Colima)"
    if [[ ! -f $tarball ]]; then
        note "fetching linux-$version"
        curl -fL --retry 3 -o "$tarball.part" "https://cdn.kernel.org/pub/linux/kernel/v${version%%.*}.x/linux-$version.tar.xz"
        mv "$tarball.part" "$tarball"
    fi
    [[ $(sha256 "$tarball") == "$kernel_sha256" ]] || die "$tarball has another checksum than linux-$version"
    tools
    note "kernel: building Linux $version with $jobs jobs in Docker"
    config_fragment >"$cache/config-$hash.fragment"
    docker run --rm --platform linux/arm64 -v "$cache:/hv" -e "V=$version" -e "H=$hash" -e "J=$jobs" "$tools_image" bash -euc '
        mkdir -p /build && cd /build
        tar -xJf /hv/linux-$V.tar.xz && cd linux-$V
        make -s ARCH=arm64 defconfig
        scripts/kconfig/merge_config.sh -m -O . .config /hv/config-$H.fragment >/dev/null
        make -s ARCH=arm64 olddefconfig
        make -s ARCH=arm64 -j"$J" Image 2>&1 | grep -v "^  " || true
        test -f arch/arm64/boot/Image
        cp arch/arm64/boot/Image /hv/Image-$V-$H.partial
        cp .config /hv/config-$V-$H'
    mv "$image.partial" "$image"
    ln -sf "$(basename "$image")" "$cache/Image"
    note "kernel: $image ($(du -h "$image" | cut -f1))"
}

# PID 1 of the guest: BusyBox in the initramfs. It mounts the Omarchy image (the first disk,
# EROFS) under a tmpfs overlay, the host's shares (virtio-9p), sets up the network, then runs
# the command in a chroot of it, or a login shell, and tells the host the exit status.
init_script() {
    cat <<'INIT'
#!/bin/busybox sh
/bin/busybox --install -s /bin
export PATH=/bin
mount -t proc proc /proc
mount -t sysfs sys /sys
mount -t devtmpfs dev /dev
echo "3 4 1 3" > /proc/sys/kernel/printk
# The machine has no RTC: the host gives the time on the command line.
# The host also gives its terminal's size, hv.tty=ROWSxCOLS.
for w in $(cat /proc/cmdline); do
    case $w in
    hv.time=*) date -u -s "@${w#hv.time=}" > /dev/null ;;
    hv.tty=*) size=${w#hv.tty=} ;;
    esac
done
# The host device page (jit/unkernel_hv.c): offset 0 ends the machine with a status, offset 4
# marks the moment the guest is ready.
hvdev=0x09010000
die() { echo "hv-init: $*"; devmem $hvdev 32 125; poweroff -f; }
r=/root
mkdir -p /lower /rw $r
mount -t erofs -o ro /dev/vda /lower || die "no EROFS root on /dev/vda"
mount -t tmpfs -o mode=755,size=90% rw /rw && mkdir -p /rw/upper /rw/work
mount -t overlay root -o lowerdir=/lower,upperdir=/rw/upper,workdir=/rw/work $r || die "no overlay"
mount -t proc proc $r/proc
mount -t sysfs sys $r/sys
mount -t devtmpfs dev $r/dev
mkdir -p $r/dev/pts $r/dev/shm
ln -sf /proc/self/fd $r/dev/fd
ln -sf /proc/self/fd/0 $r/dev/stdin
ln -sf /proc/self/fd/1 $r/dev/stdout
ln -sf /proc/self/fd/2 $r/dev/stderr
mount -t devpts -o gid=5,mode=620,ptmxmode=666 devpts $r/dev/pts
mount -t tmpfs -o mode=1777 shm $r/dev/shm
mount -t tmpfs -o mode=755 run $r/run
mount -t tmpfs -o mode=1777 tmp $r/tmp
# Shares: "TAG GUESTPATH ro|rw" per line.
if [ -f /hv/mounts ]; then
    while read -r tag path mode; do
        mkdir -p "$r$path"
        mount -t 9p -o "trans=virtio,version=9p2000.L,aname=$tag,msize=131072,cache=loose,$mode" "$tag" "$r$path" ||
            echo "hv-init: could not mount $tag on $path"
    done < /hv/mounts
fi
ip link set lo up
if [ -e /sys/class/net/eth0 ]; then
    ip link set eth0 up
    ip addr add 10.0.2.15/24 dev eth0
    ip route add default via 10.0.2.2
    rm -f $r/etc/resolv.conf
    echo "nameserver 10.0.2.3" > $r/etc/resolv.conf
fi
hostname omarchy
echo omarchy > $r/etc/hostname
cat /proc/sys/kernel/random/uuid | tr -d - > $r/etc/machine-id
env="HOME=/root TERM=${TERM:-linux} LANG=C.UTF-8 PATH=/usr/local/sbin:/usr/local/bin:/usr/bin:/usr/sbin:/bin:/sbin"
devmem 0x09010004 32 1
if [ -f /hv/cmd ]; then
    cp /hv/cmd $r/run/hv-cmd
    chroot $r /usr/bin/env -i $env /bin/bash -l /run/hv-cmd < /dev/console > /dev/console 2>&1
    status=$?
else
    [ -n "$size" ] && stty -F /dev/console rows ${size%x*} cols ${size#*x}
    setsid cttyhack chroot $r /usr/bin/env -i $env /bin/bash -l
    status=$?
fi
sync
devmem $hvdev 32 $status
poweroff -f
INIT
}

build_initrd() {
    local hash out
    hash=$({ init_script; echo v1; } | sha256 | cut -c1-16)
    out=$cache/initrd-$hash.cpio.gz
    if [[ -f $out ]]; then ln -sf "$(basename "$out")" "$cache/initrd.cpio.gz"; note "initrd: $out (built before)"; return; fi
    command -v docker >/dev/null || die "docker is not installed (Docker Desktop, OrbStack or Colima)"
    tools
    init_script >"$cache/init-$hash"
    docker run --rm --platform linux/arm64 -v "$cache:/hv" -e "H=$hash" "$tools_image" bash -euc '
        mkdir -p /r/bin /r/proc /r/sys /r/dev /r/hv /r/root /r/lower /r/rw && cd /r
        cp /bin/busybox bin/busybox
        install -m 755 /hv/init-$H init
        find . | LC_ALL=C sort | cpio -o -H newc --quiet | gzip -9 > /hv/initrd-$H.cpio.gz.partial'
    mv "$out.partial" "$out"
    rm -f "$cache/init-$hash"
    ln -sf "$(basename "$out")" "$cache/initrd.cpio.gz"
    note "initrd: $out ($(du -h "$out" | cut -f1))"
}

build_runner() {
    [[ $(uname -s)/$(uname -m) == Darwin/arm64 ]] || die "the runner needs macOS on Apple silicon"
    if [[ ! -f $o/jit/cw_jit.o || ! -f $o/jit/unkernel.id ]]; then
        note "runner: building the JIT and out/unkernel_host first (tools/build_unkernel.sh)"
        JIT_OUT=$o bash tools/build_unkernel.sh
    fi
    local cc=${CC:-clang} id
    read -r -a cpu <<<"${CPU_FLAGS:--mcpu=native}"
    flags=(-std=c11 -O3 "${cpu[@]}" "-I$o/jit" -Ijit)
    id=$(cat "$o/jit/unkernel.id")
    "$cc" "${flags[@]}" -Wall -Wextra -Werror "-DCW_UNK_BUILD_ID=\"$id\"" -c jit/unkernel_hv.c -o "$o/jit/unkernel_hv.o"
    [[ -f $o/jit/unkernel_net.o ]] || "$cc" "${flags[@]}" -Wall -Wextra -Werror -c jit/unkernel_net.c -o "$o/jit/unkernel_net.o"
    objects=("$o/jit/unkernel_kwemu_jit.o" "$o/jit/cw_interp.o" "$o/jit/cw_jit.o" "$o/jit/jit_host.o"
        "$o/jit/jit_cache.o" "$o/jit/fiber_arm64.o" "$o/jit/unkernel_smp.o" "$o/jit/unkernel_net.o" "$o/jit/unkernel_hv.o")
    "$cc" "${flags[@]}" "${objects[@]}" -framework Hypervisor -o "$o/cleverbox_hv"
    codesign -s - -f --entitlements desktop/cleverbox_hv.entitlements "$o/cleverbox_hv" 2>/dev/null
    codesign -d --entitlements - "$o/cleverbox_hv" 2>/dev/null | grep -q com.apple.security.hypervisor ||
        die "$o/cleverbox_hv has no hypervisor entitlement"
    note "runner: $o/cleverbox_hv (signed with com.apple.security.hypervisor)"
}

case $what in
kernel) build_kernel ;;
initrd) build_initrd ;;
runner) build_runner ;;
all) build_kernel; build_initrd; build_runner ;;
esac
