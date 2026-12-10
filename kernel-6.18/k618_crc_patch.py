#!/usr/bin/env python3
# k618_crc_patch.py <module.ko> <symbol>=<crc> [...]: rewrite entries of a prebuilt module's
# __versions section (struct modversion_info: unsigned long crc, char name[56]; 64 bytes each).
#
# Why this exists: madrid's xiaomi_touch.ko (closed source, built by Xiaomi for the 18 Pro Max) was
# compiled against Xiaomi's own panel_event_notifier, whose exported CRCs differ from this tree's
# build of the same Qualcomm interface (the drivers are ABI-compatible -- the decompiled 5.15 code
# calls register(tag, client, panel, handler, pvt) exactly as the header here declares -- but
# gendwarfksyms hashes different type/enum definitions). The kernel refuses a module whose version
# entry differs from the provider's export, so one symbol's entry is restamped to the provider this
# image actually ships. Nothing else about the module changes.
import struct
import sys


def main():
    if len(sys.argv) < 3:
        sys.exit("usage: k618_crc_patch.py <module.ko> <symbol>=<crc> [...]")
    path = sys.argv[1]
    want = {}
    for a in sys.argv[2:]:
        n, sep, c = a.partition("=")
        if not sep:
            sys.exit("bad override: %s" % a)
        want[n] = int(c, 16)

    data = bytearray(open(path, "rb").read())
    if data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
        sys.exit("%s: not a little-endian 64-bit ELF" % path)

    e_shoff, = struct.unpack_from("<Q", data, 0x28)
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 0x3A)
    shs = []
    for i in range(e_shnum):
        o = e_shoff + i * e_shentsize
        name, _, _, _, off, size = struct.unpack_from("<IIQQQQ", data, o)
        shs.append((name, off, size))
    str_off = shs[e_shstrndx][1]

    def sname(off):
        end = data.index(b"\0", str_off + off)
        return data[str_off + off:end].decode()

    ver = None
    for name, off, size in shs:
        if sname(name) == "__versions":
            ver = (off, size)
            break
    if not ver:
        sys.exit("%s: no __versions section" % path)

    off, size = ver
    ent = 64			# unsigned long crc + char name[64 - sizeof(unsigned long)]
    if size % ent:
        sys.exit("%s: unexpected __versions size %d" % (path, size))

    done = set()
    for i in range(0, size, ent):
        o = off + i
        nm = data[o + 8:o + ent].split(b"\0")[0].decode(errors="replace")
        if nm in want:
            struct.pack_into("<Q", data, o, want[nm])
            done.add(nm)

    # 6.14+ extended modversions keep a second copy (names too long for __versions are listed here
    # only; every entry is repeated when CONFIG_EXTENDED_MODVERSIONS is on), so both must agree.
    sec = {sname(n): (o, z) for n, o, z in shs}
    if "__version_ext_names" in sec and "__version_ext_crcs" in sec:
        no, nsz = sec["__version_ext_names"]
        co = sec["__version_ext_crcs"][0]
        for i, nm in enumerate(data[no:no + nsz].split(b"\0")):
            if not nm:
                continue
            nm = nm.decode(errors="replace")
            if nm in want:
                struct.pack_into("<I", data, co + 4 * i, want[nm])
                done.add(nm)
    missing = sorted(set(want) - done)
    if missing:
        sys.exit("%s: not in __versions: %s" % (path, " ".join(missing)))

    with open(path, "wb") as f:
        f.write(data)
    print("k618_crc_patch: %s: %s" % (path.rsplit("/", 1)[-1],
                                      " ".join("%s=0x%x" % (n, want[n]) for n in sorted(done))))


main()
