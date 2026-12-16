#!/bin/bash
# Download the official wasmdroid v0.0.1 release files and check each one
# against the release's SHA256SUMS.
#
#   tools/fetch_wasmdroid.sh                 4-CPU and 8-CPU 1080p phones
#   tools/fetch_wasmdroid.sh --cpus 4        only the 4-CPU phone
#   tools/fetch_wasmdroid.sh --size 1440     the 1440x2560 phones instead
#   tools/fetch_wasmdroid.sh --check         verify what is there, no network
#
# Then unpack them: android.img (the system, put in order and checked against the
# page's SHA-256), data-SIZE-CPUS.img, and phone-SIZE-CPUS.snap (the .kwsnap as a
# snapshot of ours that machines map copy-on-write). The last step needs
# out/unkernel_host (tools/build_unkernel.sh) and is left out without it.
#
# Files go to $WASMDROID_CACHE (default ~/.cache/clever-wasm/wasmdroid). They
# are never part of this repository.
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
REL=https://github.com/Aditya1404Sal/wasmdroid/releases/download/v0.0.1
DIR="${WASMDROID_CACHE:-$HOME/.cache/clever-wasm/wasmdroid}"
CPUS="4 8"
SIZE=1080
CHECK=0
while [ $# -gt 0 ]; do
  case "$1" in
    --cpus) CPUS="$2"; shift 2 ;;
    --size) SIZE="$2"; shift 2 ;;
    --check) CHECK=1; shift ;;
    -h|--help) sed -n '2,16p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "fetch_wasmdroid: unknown option $1" >&2; exit 2 ;;
  esac
done
for c in $CPUS; do case "$c" in 4|8) ;; *) echo "fetch_wasmdroid: --cpus is 4 or 8" >&2; exit 2 ;; esac; done
case "$SIZE" in 1080|1440) ;; *) echo "fetch_wasmdroid: --size is 1080 or 1440" >&2; exit 2 ;; esac

mkdir -p "$DIR"
cd "$DIR"

files="wasmdroid-page.zip android-25b3694716302df8.erofs"
for c in $CPUS; do
  files="$files set-$SIZE-${c}cpus-data.kwsparse.gz set-$SIZE-${c}cpus-home.kwsnap.gz"
done

if [ ! -s SHA256SUMS ]; then
  [ "$CHECK" = 1 ] && { echo "fetch_wasmdroid: no SHA256SUMS in $DIR" >&2; exit 1; }
  curl -fsSL --retry 5 -o SHA256SUMS.part "$REL/SHA256SUMS"
  mv SHA256SUMS.part SHA256SUMS
fi

# A file is hashed once; the stamp holds its size, mtime and hash.
verify() {
  local f="$1" want st
  want=$(awk -v f="$f" '{n=$2; sub(/^\*/,"",n); if (n==f) print $1}' SHA256SUMS)
  [ -n "$want" ] || { echo "fetch_wasmdroid: $f is not in SHA256SUMS" >&2; return 2; }
  [ -f "$f" ] || return 1
  st="$(stat -f '%z %m' "$f" 2>/dev/null || stat -c '%s %Y' "$f") $want"
  [ "$CHECK" = 0 ] && [ -f ".$f.ok" ] && [ "$(cat ".$f.ok")" = "$st" ] && return 0
  [ "$(shasum -a 256 "$f" | cut -d' ' -f1)" = "$want" ] || return 1
  echo "$st" > ".$f.ok"
}

for f in $files; do
  if verify "$f"; then echo "ok   $f"; continue; fi
  if [ "$CHECK" = 1 ]; then echo "BAD  $f" >&2; exit 1; fi
  echo "get  $f"
  curl -fL --retry 8 --retry-all-errors -C - -sS -o "$f.part" "$REL/$f"
  mv "$f.part" "$f"
  verify "$f" || { echo "fetch_wasmdroid: $f does not match SHA256SUMS" >&2; mv "$f" "$f.bad"; exit 1; }
  echo "ok   $f"
done

# The page: unkernel.wasm, virgl.wasm and the phone manifests.
if [ ! -f page/.ok ] || [ wasmdroid-page.zip -nt page/.ok ]; then
  rm -rf page && mkdir page
  unzip -q wasmdroid-page.zip -d page
  touch page/.ok
fi
[ "$CHECK" = 1 ] && exit 0
unpack=(python3 -I "$root/desktop/wasmdroid_unpack.py")
[ -f android.img ] || { echo "unpack android.img"; "${unpack[@]}" erofs page android-25b3694716302df8.erofs android.img; }
for c in $CPUS; do
  data=data-$SIZE-$c.img
  [ -f "$data" ] || { echo "unpack $data"; "${unpack[@]}" sparse "set-$SIZE-${c}cpus-data.kwsparse.gz" "$data"; }
done

# A snapshot belongs to its disks, its kernel and the version of the format.
host="${UNKERNEL_HOST:-$root/out/unkernel_host}"
if [ ! -x "$host" ]; then echo "fetch_wasmdroid: no $host; the phones are not imported" >&2; echo "$DIR"; exit 0; fi
for c in $CPUS; do
  snap=phone-$SIZE-$c.snap
  virgl=$(echo page/assets/virgl-*/virgl.wasm)
  screen=1080x1920; [ "$SIZE" = 1440 ] && screen=1440x2560
  id="$("$host" --snapshot-version) $(stat -f '%i %m %z' android.img "data-$SIZE-$c.img" 2>/dev/null || stat -c '%i %Y %s' android.img "data-$SIZE-$c.img")"
  [ -f "$snap" ] && [ "$(cat ".$snap.ok" 2>/dev/null)" = "$id" ] && continue
  echo "import $snap"
  gzip -dc "set-$SIZE-${c}cpus-home.kwsnap.gz" | "$host" page/_android/unkernel.wasm --cpus "$c" --display "$screen" --virgl "$virgl" \
    --disk android.img --disk "data-$SIZE-$c.img:cow" --import-kwsnap - --snapshot "$snap"
  echo "$id" > ".$snap.ok"
done
echo "$DIR"
