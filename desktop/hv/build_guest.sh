#!/usr/bin/env bash
# The guest side of CleverBox's Hypervisor mode: an arm64 Linux kernel with a display and input
# devices, and an initramfs that starts the Omarchy desktop. Needs Docker; takes a few minutes once.
#
#   desktop/hv/build_guest.sh      -> ~/.cache/clever-wasm/hv/desktop/{Image,initrd.cpio.gz}
#
# tools/build_hv.sh makes the kernel of the command line's hypervisor mode, which has neither. This
# takes its pinned source and its configuration, adds virtio-gpu, virtio-input and what systemd and
# a Wayland session ask for, and leaves out buses that the machine does not have. There are no
# virtual terminals, as in unkernel.wasm: Omarchy's session asks logind for a seat without any.
# Nothing built here goes into the repository.
set -euo pipefail
cd "$(dirname "$0")/../.."
version=7.3.9
cache=${XDG_CACHE_HOME:-$HOME/.cache}/clever-wasm/hv
out=$cache/desktop
image=clever-hv:kbuild
jobs=${JOBS:-$(sysctl -n hw.ncpu)}
pages=${HV_PAGE_SIZE:-16k}
hash() { shasum -a 256 | cut -c1-16; }
mkdir -p "$out"

fragment() {
    cat <<'CONFIG'
CONFIG_LOCALVERSION="-cleverbox-desktop"
CONFIG_DRM=y
CONFIG_DRM_KMS_HELPER=y
CONFIG_DRM_VIRTIO_GPU=y
CONFIG_DRM_VIRTIO_GPU_KMS=y
# CONFIG_DRM_FBDEV_EMULATION is not set
CONFIG_INPUT=y
CONFIG_INPUT_EVDEV=y
CONFIG_VIRTIO_INPUT=y
CONFIG_VIRTIO_CONSOLE=y
CONFIG_HVC_DRIVER=y
CONFIG_EXPERT=y
# CONFIG_VT is not set
# CONFIG_USB_SUPPORT is not set
# CONFIG_SPI is not set
# CONFIG_MTD is not set
# CONFIG_WLAN is not set
# CONFIG_WIRELESS is not set
# CONFIG_IIO is not set
# CONFIG_MEDIA_SUPPORT is not set
# CONFIG_IPMI_HANDLER is not set
# CONFIG_ATA is not set
# CONFIG_PCI is not set
CONFIG_DMA_SHARED_BUFFER=y
CONFIG_SYNC_FILE=y
CONFIG_UDMABUF=y
CONFIG_MEMFD_CREATE=y
CONFIG_FANOTIFY=y
CONFIG_INOTIFY_USER=y
CONFIG_SIGNALFD=y
CONFIG_TIMERFD=y
CONFIG_EPOLL=y
CONFIG_CGROUP_PIDS=y
CONFIG_CGROUP_FREEZER=y
CONFIG_CGROUP_SCHED=y
CONFIG_CGROUP_BPF=y
CONFIG_NETFILTER=y
# CONFIG_SUSPEND is not set
# CONFIG_HIBERNATION is not set
CONFIG
    case $pages in
    4k) printf '%s\n' CONFIG_ARM64_4K_PAGES=y '# CONFIG_ARM64_16K_PAGES is not set' CONFIG_ARM64_VA_BITS_48=y ;;
    16k) printf '%s\n' CONFIG_ARM64_16K_PAGES=y '# CONFIG_ARM64_4K_PAGES is not set' CONFIG_ARM64_VA_BITS_48=y ;;
    *) echo "build_guest: HV_PAGE_SIZE is 4k or 16k" >&2; exit 2 ;;
    esac
}

# The base configuration and the checked source tarball come from tools/build_hv.sh.
[[ -f $cache/linux-$version.tar.xz && -L $cache/Image ]] || bash tools/build_hv.sh kernel
base=config-${version}-$(readlink "$cache/Image" | sed "s/^Image-$version-//")
[[ -f $cache/$base ]] || { echo "build_guest: no $cache/$base; run tools/build_hv.sh kernel" >&2; exit 1; }
docker image inspect $image >/dev/null 2>&1 || bash tools/build_hv.sh initrd

h=$({ cat "$cache/$base"; fragment; } | hash)
if [[ ! -f $out/Image-$version-$h ]]; then
    echo "build_guest: Linux $version with virtio-gpu and virtio-input, $jobs jobs"
    fragment >"$out/fragment-$h"
    docker run --rm --platform linux/arm64 -v "$cache:/hv" -e "V=$version" -e "H=$h" -e "J=$jobs" -e "B=$base" $image bash -euc '
        mkdir -p /build && cd /build
        tar -xJf "/hv/linux-$V.tar.xz" && cd "linux-$V"
        cp "/hv/$B" .config
        scripts/kconfig/merge_config.sh -m -O . .config "/hv/desktop/fragment-$H" >/dev/null
        make -s ARCH=arm64 olddefconfig
        for o in DRM_VIRTIO_GPU VIRTIO_INPUT INPUT_EVDEV VIRTIO_CONSOLE; do
            grep -q "^CONFIG_$o=y" .config || { echo "the kernel configuration lost $o" >&2; exit 1; }
        done
        ! grep -q "^CONFIG_VT=y" .config || { echo "the kernel configuration kept CONFIG_VT" >&2; exit 1; }
        make -s ARCH=arm64 -j"$J" Image
        cp arch/arm64/boot/Image "/hv/desktop/Image-$V-$H.partial"
        cp .config "/hv/desktop/config-$V-$H"'
    mv "$out/Image-$version-$h.partial" "$out/Image-$version-$h"
    rm -f "$out/fragment-$h"
fi
ln -sf "Image-$version-$h" "$out/Image"

h=$(hash <desktop/hv/init)
if [[ ! -f $out/initrd-$h.cpio.gz ]]; then
    cp desktop/hv/init "$out/init-$h"
    docker run --rm --platform linux/arm64 -v "$out:/out" -e "H=$h" $image bash -euc '
        mkdir -p /r/bin /r/proc /r/sys /r/dev /r/lower /r/rw /r/newroot && cd /r
        cp /bin/busybox bin/busybox
        install -m 755 "/out/init-$H" init
        find . | LC_ALL=C sort | cpio -o -H newc --quiet | gzip -9 >"/out/initrd-$H.partial"'
    mv "$out/initrd-$h.partial" "$out/initrd-$h.cpio.gz"
    rm -f "$out/init-$h"
fi
ln -sf "initrd-$h.cpio.gz" "$out/initrd.cpio.gz"
echo "build_guest: ok -> $out"
