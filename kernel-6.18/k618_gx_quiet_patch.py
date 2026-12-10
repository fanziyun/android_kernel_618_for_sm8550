#!/usr/bin/env python3
"""k618_gx_quiet_patch.py <goodix_core.ko> [--apply] <llvm-objdump>

Silences the per-frame "touch head checksum err" flood of the GT9615 (madrid)
build when the IC is in its doze/gesture reporting (screen off): 159 lines a
second at ERR level, plus the two ktime_get_real_ts64/rtc_time64_to_tm
conversions that build the timestamp for each line.

It only re-targets the branch that enters the logging block to the block's own
tail (mov w8,#1 / mov w0,#-22 / b <exit>), so the frame is dropped and -22
returned exactly as before -- nothing but the two _printk() calls and their
timestamp setup is skipped.

The branch is picked structurally, never by "looks close to the log": it is the
one straight after the checksum_cmp() call that takes the 8-byte head
(mov w1, #0x8), and the block it jumps to must contain the line-1587 print.
Running this twice is a no-op.
"""
import re
import struct
import subprocess
import sys

NOP = 0xD503201F
FUNC = "brl_event_handler"
LINE_ERR = 0x633	# printk tag: brl_event_handler 1587 "touch head checksum err"


def main():
	apply = "--apply" in sys.argv[1:]
	args = [a for a in sys.argv[1:] if a != "--apply"]
	if len(args) != 2:
		sys.exit("usage: k618_gx_quiet_patch.py <goodix_core.ko> [--apply] <llvm-objdump>")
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
		if re.match(r"^[0-9a-f]+ <%s>:" % FUNC, ln):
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
		sys.exit("%s: %s not found" % (src, FUNC))

	by_addr = {i[0]: n for n, i in enumerate(insns)}

	def is_tail(a):
		"""mov w8,#1 / mov w0,#-0x16 : the block's own tail we jump to"""
		n = by_addr.get(a)
		if n is None or n + 1 >= len(insns):
			return False
		cur, nxt = insns[n], insns[n + 1]
		return (cur[2] == "mov" and cur[3].replace(" ", "").startswith("w8,#0x1") and
			nxt[2] == "mov" and nxt[3].replace(" ", "").startswith("w0,#-0x16"))

	# the 8-byte head checksum: ... mov w1, #0x8 ... bl checksum_cmp / cbnz|cbz
	candidates = []
	for n, (a, w, mn, ops) in enumerate(insns):
		if calls.get(a) != "checksum_cmp":
			continue
		window = insns[max(0, n - 5):n]
		if not any(x[2] == "mov" and re.match(r"w1,\s*#0x8(\s|$)", x[3]) for x in window):
			continue
		if n + 1 >= len(insns) or insns[n + 1][2] not in ("cbnz", "cbz"):
			continue
		candidates.append(n + 1)
	if len(candidates) != 1:
		sys.exit("%s: expected one head-checksum branch, found %d" % (src, len(candidates)))

	br = insns[candidates[0]]
	m = re.search(r"0x([0-9a-f]+) <", br[3])
	if not m:
		sys.exit("%s: %#x has no branch target" % (src, br[0]))
	blk_start = int(m.group(1), 16)

	# the block must be the logging one: the line-1587 tag has to be in it
	if blk_start not in by_addr:
		sys.exit("%s: branch target %#x is outside %s" % (src, blk_start, FUNC))
	if is_tail(blk_start):
		print("%s: branch already lands on the block tail -- already patched" % src)
		return
	start_n = by_addr[blk_start]
	tag_n = None
	for n in range(start_n, min(start_n + 64, len(insns))):
		if insns[n][2] == "mov" and "#0x%x" % LINE_ERR in insns[n][3]:
			tag_n = n
			break
	if tag_n is None:
		sys.exit("%s: %#x does not start the line-1587 logging block" % (src, blk_start))

	# the block's tail: mov w8,#1 / mov w0,#-0x16 / b <exit>
	tail = None
	for n in range(tag_n, min(tag_n + 40, len(insns) - 1)):
		a, w, mn, ops = insns[n]
		if mn == "mov" and ops.replace(" ", "").startswith("w0,#-0x16"):
			prev = insns[n - 1]
			if prev[2] == "mov" and prev[3].replace(" ", "").startswith("w8,#0x1"):
				tail = prev[0]
				break
	if tail is None:
		sys.exit("%s: logging block tail not found" % src)

	imm = ((tail - br[0]) // 4) & 0x7FFFF
	new_word = (br[1] & ~(0x7FFFF << 5)) | (imm << 5)
	print("branch      : %#x  %s %s" % (br[0], br[2], br[3]))
	print("log block   : %#x -> tail %#x" % (blk_start, tail))
	if not apply:
		print("dry run: would write %#010x at %#x" % (new_word, br[0]))
		return
	o = foff(br[0])
	old, = struct.unpack_from("<I", data, o)
	struct.pack_into("<I", data, o, new_word)
	open(src, "wb").write(data)
	print("patched %#x: %#08x -> %#08x (frame still dropped, the ERR lines gone)"
	      % (br[0], old, new_word))


if __name__ == "__main__":
	main()
