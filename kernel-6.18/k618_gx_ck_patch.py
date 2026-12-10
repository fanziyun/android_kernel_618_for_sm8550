#!/usr/bin/env python3
"""k618_gx_ck_patch.py <goodix_core.ko> [--apply] <llvm-objdump>

Experiment A: the frame head the GT9916 sends is rejected by the GT9615 (madrid) build of
the driver -- "brl_event_handler 1587: touch head checksum err / touch_head 00 01 0a 01 cc
00 f8 00", ~200 a second, and goodix_parse_finger() is never reached.  This turns the
`cbnz w0, <err>` right after the 8-byte head's checksum_cmp() into a nop, so the frame is
parsed with whatever head it came with.

If touch then reports, only the checksum field/algorithm differs (frame layout is fine).
If the coordinates are junk, the frame format itself differs and the fix is elsewhere
(SPI mode / frame header length, see .analysis_tmp/o_spi_read.txt vs m_spi_read.txt).
"""
import re
import struct
import subprocess
import sys

NOP = 0xD503201F


def main():
	apply = "--apply" in sys.argv[1:]
	args = [a for a in sys.argv[1:] if a != "--apply"]
	if len(args) != 2:
		sys.exit("usage: k618_gx_ck_patch.py <goodix_core.ko> [--apply] <llvm-objdump>")
	src, objdump = args

	data = bytearray(open(src, "rb").read())
	if data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
		sys.exit("%s: not a little-endian 64-bit ELF" % src)
	e_shoff, = struct.unpack_from("<Q", data, 0x28)
	e_shentsize, e_shnum = struct.unpack_from("<HH", data, 0x3A)
	secs = []
	for i in range(e_shnum):
		o = e_shoff + i * e_shentsize
		flags, = struct.unpack_from("<Q", data, o + 0x08)
		addr, off, size = struct.unpack_from("<QQQ", data, o + 0x10)
		if flags & 0x4:
			secs.append((addr, off, size))

	def foff(v):
		for addr, off, size in secs:
			if addr <= v < addr + size:
				return off + (v - addr)
		sys.exit("address %#x is not in code" % v)

	out = subprocess.run([objdump, "-dr", src], capture_output=True, text=True).stdout
	if not out:
		sys.exit("objdump produced nothing")

	insns, calls, in_fn = [], {}, False
	for ln in out.splitlines():
		if re.match(r"^[0-9a-f]+ <brl_event_handler>:", ln):
			in_fn = True
			continue
		if in_fn and re.match(r"^[0-9a-f]+ <", ln):
			break
		m = re.match(r"^\s*([0-9a-f]+):\s+([0-9a-f]+)\s+(\S+)\s*(.*)$", ln)
		if in_fn and m:
			insns.append((int(m.group(1), 16), int(m.group(2), 16), m.group(3), m.group(4).strip()))
			continue
		m = re.match(r"^\s*([0-9a-f]+):\s+R_AARCH64_CALL26\s+(\S+)", ln)
		if in_fn and m:
			calls[int(m.group(1), 16)] = m.group(2)
	if not insns:
		sys.exit("brl_event_handler not found")

	hits = []
	for i in range(3, len(insns)):
		a, w, mn, ops = insns[i]
		if mn not in ("cbnz", "cbz"):
			continue
		if calls.get(insns[i - 1][0]) != "checksum_cmp":
			continue
		# the 8-byte head: ... mov w1, #0x8 / mov w2, wzr / bl checksum_cmp
		window = insns[max(0, i - 5):i - 1]
		if any(x[2] == "mov" and re.match(r"w1,\s*#0x8(\s|$)", x[3]) for x in window):
			hits.append((a, w, mn, ops))

	if len(hits) != 1:
		for h in hits:
			print("candidate %#x: %s %s" % (h[0], h[2], h[3]))
		sys.exit("%s: expected exactly one head-checksum branch, found %d" % (src, len(hits)))

	addr, word, mn, ops = hits[0]
	print("head checksum branch: %#x  %s %s" % (addr, mn, ops))
	if not apply:
		print("dry run: would write nop at %#x" % addr)
		return
	o = foff(addr)
	old, = struct.unpack_from("<I", data, o)
	struct.pack_into("<I", data, o, NOP)
	open(src, "wb").write(data)
	print("patched %#x: %#08x -> %#08x (head checksum failure no longer drops the frame)"
	      % (addr, old, NOP))


if __name__ == "__main__":
	main()
