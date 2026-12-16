"""Turn wasmdroid's release files into plain disk images. Run with python3 -I.

  wasmdroid_unpack.py erofs PAGE_DIR IN.erofs OUT.img    put the served image's chunks in order
  wasmdroid_unpack.py sparse IN.kwsparse.gz OUT.img      a KWSPARS1 file as a sparse image

The page serves the system image with its chunks in another order (so that a browser can stream
what a boot reads first); the order and the image's SHA-256 are in the page's JavaScript.
"""
import glob
import gzip
import hashlib
import os
import re
import struct
import sys


def number(text):
    return int(float(text))  # minified: 1e3


def erofs(page, src, dst):
    for path in sorted(glob.glob(os.path.join(page, "assets", "*.js"))):
        js = open(path, encoding="utf-8").read()
        at = js.find("distro:{url:")
        m = at >= 0 and re.compile(r"remap:\{chunkSize:([\de]+),served:\[([^\]]+)\]").search(js, at)
        if m:
            break
    else:
        sys.exit("wasmdroid_unpack: the page has no chunk order")
    want = re.search(r"imageSha256:[`\"']([0-9a-f]{64})", js[at:at + 4096])
    chunk, order = number(m[1]), [number(x) for x in m[2].split(",")]
    digest = hashlib.sha256()
    with open(src, "rb") as f, open(dst, "wb") as out:
        for i in order:
            f.seek(i * chunk)
            data = f.read(chunk)
            digest.update(data)
            out.write(data)
    if not want or digest.hexdigest() != want[1]:
        sys.exit("wasmdroid_unpack: the image does not match its SHA-256")


def sparse(src, dst):
    with gzip.open(src) as f, open(dst, "wb") as out:
        if f.read(8) != b"KWSPARS1":
            sys.exit("wasmdroid_unpack: not a KWSPARS1 file")
        size, block, count = struct.unpack("<QII", f.read(16))
        if block != 4096 or size % block or count > size // block:
            sys.exit("wasmdroid_unpack: damaged header")
        index = struct.unpack(f"<{count}Q", f.read(8 * count))
        out.truncate(size)
        for i in index:
            data = f.read(block)
            if i >= size // block or len(data) != block:
                sys.exit("wasmdroid_unpack: damaged block")
            out.seek(i * block)
            out.write(data)
        if f.read(1):  # also has gzip check its CRC
            sys.exit("wasmdroid_unpack: data after the last block")


def main(argv):
    if len(argv) == 5 and argv[1] == "erofs":
        tmp = argv[4] + ".part"
        erofs(argv[2], argv[3], tmp)
    elif len(argv) == 4 and argv[1] == "sparse":
        tmp = argv[3] + ".part"
        sparse(argv[2], tmp)
    else:
        sys.exit(__doc__)
    os.replace(tmp, argv[-1])


main(sys.argv)
