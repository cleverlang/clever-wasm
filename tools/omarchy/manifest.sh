#!/bin/bash
# Runs in the tools container: the root file system (a tar from docker export, on stdin) to the
# EROFS image in /out and its JSON manifest.
set -euo pipefail
output=$1 manifest=$2 inputs=$3 version=$4 theme=$5 alarm_url=$6 alarm_sha256=$7 alarm_key=$8 omarchy_key=$9 hostname=${10}
root=/rootfs
mkdir $root
tar -x --numeric-owner --xattrs --xattrs-include='*' -C $root --exclude=.dockerenv --exclude='dev/*' --exclude='proc/*' --exclude='sys/*'
# Docker owns these while a container runs.
rm -rf $root/.dockerenv $root/run
mkdir -p $root/{dev,proc,sys,run}
echo "$hostname" > $root/etc/hostname
printf '127.0.0.1 localhost\n127.0.1.1 %s\n::1 localhost\n' "$hostname" > $root/etc/hosts
: > $root/etc/resolv.conf
rm -f $root/etc/mtab
ln -s ../proc/self/mounts $root/etc/mtab
: > $root/etc/machine-id
built=$(date -u +%Y-%m-%dT%H:%M:%SZ)
echo "omarchy $version arm64 $built" > $root/usr/lib/kw-image

# Without -E fragments or dedupe, which make it single-threaded: ten times as long for 10% less.
compress=(-z "zstd,level=9" -C 131072 --workers="$(nproc)")
[[ -z ${QUICK:-} ]] || compress=()
mkfs.erofs --quiet -L kwroot -b 4096 ${compress[@]+"${compress[@]}"} "/out/$output.partial" $root
fsck.erofs "/out/$output.partial"
dump.erofs "/out/$output.partial" | grep -E 'block size|volume name|features|inode count' || true
label=$(dd if="/out/$output.partial" bs=1 skip=1088 count=16 status=none | tr -d '\0')
[[ $label == kwroot ]] || { echo "manifest: the label is '$label', not kwroot" >&2; exit 1; }
packages=$(awk '{print $1 "\t" $2}' $root/usr/lib/omarchy-vm/packages | jq -R 'split("\t") | {(.[0]): .[1]}' | jq -s add)
jq -n --arg image "$output" --arg sha256 "$(sha256sum "/out/$output.partial" | cut -d' ' -f1)" \
    --argjson bytes "$(stat -c %s "/out/$output.partial")" --argjson unpacked "$(du -sb $root | cut -f1)" \
    --arg built "$built" --arg inputs "$inputs" --arg version "$version" --arg theme "$theme" \
    --arg url "$alarm_url" --arg alarm "$alarm_sha256" --arg alarm_key "$alarm_key" --arg omarchy_key "$omarchy_key" \
    --argjson warm "$([[ -d $root/home/omarchy/.cache/quickshell ]] && echo true || echo false)" \
    --argjson packages "$packages" '{
        image: $image, sha256: $sha256, bytes: $bytes, unpackedBytes: $unpacked, label: "kwroot",
        architecture: "aarch64", built: $built, warmCaches: $warm, inputs: $inputs, omarchy: $version, theme: $theme,
        sources: {
            archLinuxArm: {url: $url, sha256: $alarm, signedBy: $alarm_key},
            packages: {omarchy: "https://pkgs.omarchy.org/stable/aarch64", arch: "https://arm-stable-mirror.omarchy.org/aarch64", trustedKeys: [$alarm_key, $omarchy_key]}
        },
        packages: $packages}' > "/out/$manifest.partial"
mv "/out/$output.partial" "/out/$output"
mv "/out/$manifest.partial" "/out/$manifest"
