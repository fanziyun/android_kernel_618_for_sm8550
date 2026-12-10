#!/usr/bin/env python3
"""k618_tpid_patch.py <goodix_core.ko> <out.ko> <llvm-objdump>

madrid's goodix_core registers its panel with xiaomi_touch as touch id 1 (mov w0/w1, #1
before every xiaomi_touch call), while the K70's touch HAL -- written for the 5.15 driver,
which calls register_touch_panel(0, ...) -- selects touch id 0 and finds nothing registered
(observed live: "select touch id 0 ... hasn't registered" once a second).

This rewrites just those immediates in the prebuilt module's .text: every call to a
xiaomi_touch API that carries a touch id gets id 0 instead of 1.  All other arguments,
code and data are untouched.  It refuses to write an output if any call site's id is not
the expected "mov wN, #1", so a different module build fails loudly instead of half patching.
"""
import re
import struct
import subprocess
import sys

# xiaomi_touch entry points that take a touch id, and its argument register
TARGETS = {
	"register_touch_panel": 1,
	"xiaomi_register_panel_notifier": 1,
	"driver_get_touch_mode": 0,
	"driver_update_touch_mode": 0,
	"xiaomi_get_gesture_type": 0,
	"register_xiaomi_input_dev": 0,
	"unregister_xiaomi_input_dev": 0,
	"xiaomi_touch_mievent_report_int": 1,
	"xiaomi_touch_mievent_report_str": 1,
}

MOVZ = 0x52800000		# movz wN, #imm16
MOVZ_ONE = MOVZ | (1 << 5)	# ... and imm16 = 1


def main():
	if len(sys.argv) != 4:
		sys.exit("usage: k618_tpid_patch.py <in.ko> <out.ko> <llvm-objdump>")
	src, dst, objdump = sys.argv[1:4]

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
		if flags & 0x4:		# SHF_EXECINSTR only: module sections can overlap at 0
			secs.append((addr, off, size))

	def foff(vaddr):
		for addr, off, size in secs:
			if addr <= vaddr < addr + size:
				return off + (vaddr - addr)
		sys.exit("address %#x is not in code" % vaddr)

	out = subprocess.run([objdump, "-dr", src], capture_output=True, text=True).stdout
	if not out:
		sys.exit("objdump produced nothing")
	insn, calls = {}, {}
	for ln in out.splitlines():
		m = re.match(r"^\s*([0-9a-f]+):\s+([0-9a-f]+)\s+(\S+)\s*(.*)$", ln)
		if m:
			insn[int(m.group(1), 16)] = (int(m.group(2), 16), m.group(3),
						     m.group(4).strip())
			continue
		m = re.match(r"^\s*([0-9a-f]+):\s+R_AARCH64_CALL26\s+(\S+)", ln)
		if m:
			calls[int(m.group(1), 16)] = m.group(2)

	def writes(reg, ops):
		first = ops.split(",")[0].strip()
		return first == "w%d" % reg

	patched, missing = [], []
	for a in sorted(calls):
		sym = calls[a]
		if sym not in TARGETS:
			continue
		reg = TARGETS[sym]
		# the compiler sets the id right before the call; take the nearest write
		found = None
		for back in range(4, 4 * 96, 4):
			x = a - back
			if x not in insn:
				break
			if writes(reg, insn[x][2]):
				found = x
				break
		if found is None or insn[found][0] != MOVZ_ONE | reg:
			missing.append((a, sym))
			continue
		patched.append((found, sym, reg))

	if missing:
		for a, sym in missing:
			print("no 'mov wN, #1' id at call %#x %s" % (a, sym))
		sys.exit("%s: refusing to write a half-patched module" % src)

	seen = set()
	for addr, sym, reg in patched:
		if addr in seen:
			continue
		seen.add(addr)
		o = foff(addr)
		struct.pack_into("<I", data, o, MOVZ | reg)
		print("touch id 1 -> 0 at %#x (%s)" % (addr, sym))

	open(dst, "wb").write(data)
	print("wrote %s: %d call sites, %d instructions" % (dst, len(patched), len(seen)))


if __name__ == "__main__":
	main()
