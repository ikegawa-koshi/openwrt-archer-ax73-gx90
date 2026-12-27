#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mlody1212 <kudzo51@gmail.com>
# SPDX-License-Identifier: GPL-2.0-only
"""Take the vendor files the image needs out of the vendors' own downloads.

These files are proprietary and not in this repository (tplink-bca/FIRMWARE.md).

  --ax73 FILE     TP-Link Archer AX73 v1 firmware, the .zip or the .bin in it:
                  cferam.000, and the board data of both radios
  --gx90 FILE     TP-Link Archer GX90 v1 firmware, the .zip or the .bin in it:
                  the board data of the three radios
  --raxe500 FILE  Netgear RAXE500 firmware V1.2.14.114, the .zip or the .chk in
                  it: the firmware of the BCM43684
  --rt-ax55 FILE  ASUS RT-AX55 firmware 3.0.0.4.386_53244, the .zip or the .w in
                  it: the microcode of the radios inside the BCM6750 and BCM6755
  --be900v2-gpl FILE
                  TP-Link Archer BE900 v2 GPL code, the .tar.gz ("-" reads it
                  from the standard input) or the directory it was unpacked to:
                  the firmware of the BCM54991E, the PHY of the 2.5G socket of
                  the GX90

Each file goes to its place in the tree and is compared with
tplink-bca/firmware.sha256. Needs unsquashfs (squashfs-tools).
"""
import argparse
import hashlib
import io
import struct
import subprocess
import sys
import tarfile
import tempfile
import zipfile
import zlib
from pathlib import Path

TOP = Path(__file__).resolve().parents[2]
RADIO = "package/firmware/bcm43684-firmware/files/brcmfmac43684-pcie"
FIRMWARE = RADIO + ".bin"
AX73_NVRAM = RADIO + ".tplink,archer-ax73-v1.txt"
GX90_NVRAM = RADIO + ".tplink,archer-gx90-v1.txt"
B67 = "package/firmware/b67-firmware/files/"
AX73_NVRAM_2G = B67 + "tplink,archer-ax73-v1-2g.txt"
GX90_NVRAM_2G = B67 + "tplink,archer-gx90-v1-2g.txt"
GX90_NVRAM_5G = B67 + "tplink,archer-gx90-v1-5g.txt"
PHY = "package/firmware/bcm5499x-firmware/files/bcm5499x-b0.bin"
AX73_CFERAM = "dl/tplink-archer-ax73-v1-cferam.000"


def load(name, suffix):
    """The file itself, or the biggest one with this suffix in a .zip."""
    if not zipfile.is_zipfile(name):
        return Path(name).read_bytes()
    with zipfile.ZipFile(name) as z:
        names = [i for i in z.infolist() if i.filename.lower().endswith(suffix)]
        if not names:
            raise SystemExit(f"{name}: no {suffix} in it")
        return z.read(max(names, key=lambda i: i.file_size))


def jffs2_files(d):
    """Files of the little endian JFFS2 with the boot files."""
    names, parts = {}, {}
    o = d.find(b"\x85\x19")
    while 0 <= o < len(d) - 12:
        magic, kind, size, crc = struct.unpack_from("<HHII", d, o)
        # the header CRC tells a node from data that only looks like one
        if magic != 0x1985 or zlib.crc32(d[o:o + 8], 0xffffffff) ^ 0xffffffff != crc:
            o = d.find(b"\x85\x19", o + 1)
            continue
        if kind == 0xe001:
            ino, n = struct.unpack_from("<I", d, o + 20)[0], d[o + 28]
            if ino:
                names[ino] = d[o + 40:o + 40 + n].decode("latin1")
        elif kind == 0xe002:
            ino, version = struct.unpack_from("<II", d, o + 12)
            offset, csize, dsize, compr = struct.unpack_from("<IIIB", d, o + 44)
            data = d[o + 68:o + 68 + csize]
            if compr == 6:
                data = zlib.decompress(data)
            elif compr == 1:
                data = bytes(dsize)
            elif compr:
                raise SystemExit(f"JFFS2 compression {compr} is not supported")
            parts.setdefault(ino, {})[version] = (offset, data)
        o += (max(size, 12) + 3) & ~3
    files = {}
    for ino, name in names.items():
        out = bytearray()
        for _, (offset, data) in sorted(parts.get(ino, {}).items()):
            out[len(out):] = bytes(max(0, offset - len(out)))
            out[offset:offset + len(data)] = data
        files[name] = bytes(out)
    return files


def ubi_volume(d, vol, peb=128 * 1024):
    """Data of UBI volume number `vol`: the blocks in the order of their LEBs."""
    start = d.find(b"UBI#")
    lebs = {}
    for o in range(start, len(d) - peb + 1, peb) if start >= 0 else ():
        if d[o:o + 4] != b"UBI#":
            continue
        vid, data = struct.unpack_from(">II", d, o + 16)
        if d[o + vid:o + vid + 4] != b"UBI!":
            continue
        vol_id, lnum = struct.unpack_from(">II", d, o + vid + 8)
        if vol_id == vol:
            lebs[lnum] = d[o + data:o + peb]
    return b"".join(lebs[i] for i in sorted(lebs))


def from_squashfs(image, name):
    """One file of a squashfs image."""
    with tempfile.TemporaryDirectory() as tmp:
        (Path(tmp) / "image").write_bytes(image)
        run = subprocess.run(["unsquashfs", "-no-progress", "-no-xattrs", "-d", f"{tmp}/out",
                              f"{tmp}/image", name], capture_output=True, text=True)
        out = Path(tmp) / "out" / name
        if not out.is_file():
            raise SystemExit(f"{name} is not in the root file system: "
                             f"{run.stderr.strip() or run.stdout.strip()}")
        return out.read_bytes()


def from_gpl(gpl, name):
    """One file of a GPL package, a directory or the .tar.gz (that takes a minute)."""
    if gpl.is_dir():
        for path in gpl.rglob(name):
            return path.read_bytes()
    else:
        source = sys.stdin.buffer if str(gpl) == "-" else gpl.open("rb")
        with tarfile.open(fileobj=source, mode="r|gz") as tar:
            for member in tar:
                if member.isfile() and member.name.endswith("/" + name):
                    return tar.extractfile(member).read()
    raise SystemExit(f"{gpl}: no {name} in it")


def nvram(text, path):
    """Entries of the radio at `path`, without the prefix that numbers it."""
    lines = [line.strip() for line in io.StringIO(text.decode("latin1"))]
    number = [line[7:].split("=")[0] for line in lines
              if line.startswith("devpath") and line.split("=")[1].strip("/") == path]
    if len(number) != 1:
        raise SystemExit(f"no radio at {path} in the board data")
    prefix = number[0] + ":"
    # The address is a template for the vendor's scripts to fill in. OpenWrt gives
    # the access point the address of the router, any will do here.
    return "".join(line[len(prefix):].replace("${maclo12}", "0:00") + "\n" for line in lines
                   if line.startswith(prefix) and "=" in line).encode()


def elf_objects(image):
    """Bytes of the data objects of a little endian 32-bit ELF object file."""
    if image[:6] != b"\x7fELF\x01\x01":
        raise SystemExit("the wl driver is not a 32-bit ELF file")
    shoff, = struct.unpack_from("<I", image, 0x20)
    shentsize, shnum = struct.unpack_from("<HH", image, 0x2e)
    sections = [struct.unpack_from("<10I", image, shoff + i * shentsize) for i in range(shnum)]
    objects = {}
    for section in sections:
        if section[1] != 2:             # SHT_SYMTAB
            continue
        names = sections[section[6]][4]
        for o in range(section[4], section[4] + section[5], 16):
            name, value, size, info, _, shndx = struct.unpack_from("<IIIBBH", image, o)
            if info & 15 != 1 or not size or not 0 < shndx < shnum or sections[shndx][1] == 8:
                continue
            start = names + name
            key = image[start:image.index(b"\0", start)].decode("latin1")
            data = sections[shndx][4] + value
            objects[key] = image[data:data + size]
    return objects


def b67_files(wl):
    """The files of the b67 driver, from the vendor's wl driver.

    A file has a header: "u" or "i", 1, two zero bytes and a big endian size. "u"
    is microcode, the words of the object turned to big endian, and the size is in
    bytes. "i" is a list of register writes, and the size is their number: a big
    endian 16-bit offset, with bit 15 set for a 32-bit value, and the value.
    """
    objects = elf_objects(wl)
    names = {"vasip_11ax_2x2_pmw": "I", "vasip_11ax_2x2_dmw": "I", "smc1": "H"}
    # Minor revision 0 of the 802.11 core: AX73 and GX90. The RT-AX55 has 1.
    for minor in ("", "_1"):
        names.update({f"{name}130{minor}": "I" for name in ("ucode_mu", "ucodex_mu")})
        names.update({f"ax51{name}130{minor}": None
                      for name in ("initvals", "initvalsx", "bsinitvals")})
    files = {}
    for name, word in names.items():
        data = objects.get("d11" + name, objects.get(name, b""))
        if word is None and len(data) < 8:
            data = objects.get("d11" + name.removesuffix("_1"), b"")
        if not data:
            raise SystemExit(f"no {name} in the wl driver")
        if word:
            n = len(data) // struct.calcsize(word)
            files[name] = struct.pack(">cBxxI", b"u", 1, len(data)) + \
                struct.pack(f">{n}{word}", *struct.unpack(f"<{n}{word}", data))
            continue
        out = []
        for offset, width, value in struct.iter_unpack("<HHI", data):
            if offset == 0xffff:
                break
            out.append(struct.pack(">HI", offset | 0x8000, value) if width == 4 else
                       struct.pack(">HH", offset, value))
        files[name] = struct.pack(">cBxxI", b"i", 1, len(out)) + b"".join(out)
    return files


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--ax73", metavar="FILE")
    parser.add_argument("--gx90", metavar="FILE")
    parser.add_argument("--raxe500", metavar="FILE")
    parser.add_argument("--rt-ax55", metavar="FILE")
    parser.add_argument("--be900v2-gpl", metavar="FILE", type=Path)
    parser.add_argument("--out", metavar="DIR", type=Path, default=TOP, help="the OpenWrt tree")
    args = parser.parse_args()
    if not (args.ax73 or args.gx90 or args.raxe500 or args.rt_ax55 or args.be900v2_gpl):
        parser.error("nothing to do")

    out = {}
    if args.ax73:
        d = load(args.ax73, ".bin")
        cferam = [data for name, data in jffs2_files(d).items() if name.startswith("cferam.")]
        if len(cferam) != 1:
            raise SystemExit(f"{args.ax73}: no single cferam in it")
        out[AX73_CFERAM] = cferam[0]
        setting = from_squashfs(ubi_volume(d, 0), "etc/wlan/kernel_nvram.setting")
        out[AX73_NVRAM] = nvram(setting, "pci/1/1")
        out[AX73_NVRAM_2G] = nvram(setting, "sb/0")
    if args.gx90:
        d = load(args.gx90, ".bin")
        setting = from_squashfs(ubi_volume(d, 0), "etc/wlan/kernel_nvram.setting")
        out[GX90_NVRAM] = nvram(setting, "pci/1/1")
        out[GX90_NVRAM_2G] = nvram(setting, "sb/0")
        out[GX90_NVRAM_5G] = nvram(setting, "sb/1")
    if args.be900v2_gpl:
        d = from_gpl(args.be900v2_gpl, "blackfin_b0_firmware.bin")
        # The driver sends 32-bit words, the file has them in the other byte order
        out[PHY] = struct.pack(f">{len(d) // 4}I", *struct.unpack(f"<{len(d) // 4}I", d))
    if args.raxe500:
        d = load(args.raxe500, ".chk")
        start = d.find(b"hsqs")
        if start < 0:
            raise SystemExit(f"{args.raxe500}: no squashfs in it")
        out[FIRMWARE] = from_squashfs(d[start:], "etc/wlan/dhd/43684b0/rtecdc.bin")

    if args.rt_ax55:
        d = load(args.rt_ax55, ".w")
        wl = from_squashfs(ubi_volume(d, 0), "lib/modules/4.1.52/extra/wl.ko")
        for name, data in b67_files(wl).items():
            out[f"{B67}{name}.fw"] = data

    known = dict(line.split()[::-1] for line in
                 (TOP / "tplink-bca/firmware.sha256").read_text().splitlines()
                 if line and not line.startswith("#"))
    bad = 0
    for name, data in out.items():
        if hashlib.sha256(data).hexdigest() != known.get(name):
            print(f"DIFFERENT {name}: not the file that was tested, not written")
            bad = 1
            continue
        path = args.out / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        print(f"ok        {name}")
    return bad


if __name__ == "__main__":
    sys.exit(main())
