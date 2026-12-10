#!/usr/bin/env python3
"""k618_pen_tag_patch.py <panel_event_notifier.ko> [--apply] <llvm-objdump>

madrid's xiaomi_touch registers for panel events with tag = 2, which in this tree's
panel_event_notifier.h is PANEL_EVENT_NOTIFICATION_SECONDARY; msm_drm triggers every
notification with tag = 1 (PRIMARY).  panel_event_notification_trigger() therefore drops
every event for it ("tag mismatch entry->tag:2 tag:1" in dmesg), and the touch driver
never learns that the panel is on: it keeps its screen-off state, reports nothing but
gestures -- which is why double tap wakes the phone but the screen stays dead to fingers.

One panel on this phone, so the tag filter has nothing to separate here: this rewrites
the `b.ne` after the `cmp entry->tag, tag` in panel_event_notification_trigger() into a
nop, leaving the panel-pointer check (the real filter) in place.

Measured on the 6.18 boot of 2026-12-10:
  panel_event_notification_trigger  tag=1 type=1 old_fps=1 new_fps=0   (BLANK)
  panel_event_notification_trigger  tag=1 type=2                     (UNBLANK)
  dmesg: tag mismatch entry->tag:2 tag:1        x6 per off/on cycle
  xiaomi_drm_panel_notifier_callback = 0 calls   (goodix_set_panel_status = 0)
"""
import re
import struct
import subprocess
import sys

NOP = 0xD503201F


def main():
	args = [a for a in sys.argv[1:] if a != "--apply"]
	apply = "--apply" in sys.argv[1:]
	if len(args) != 2:
		sys.exit("usage: k618_pen_tag_patch.py <in.ko> [--apply] <llvm-objdump>")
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
		if flags & 0x4:		# SHF_EXECINSTR
			secs.append((addr, off, size))

	def foff(vaddr):
		for addr, off, size in secs:
			if addr <= vaddr < addr + size:
				return off + (vaddr - addr)
		sys.exit("address %#x is not in code" % vaddr)

	out = subprocess.run([objdump, "-dr", src], capture_output=True, text=True).stdout
	if not out:
		sys.exit("objdump produced nothing")

	# instructions of the one function we care about
	insns = []
	in_fn = False
	for ln in out.splitlines():
		if re.match(r"^[0-9a-f]+ <panel_event_notification_trigger>:", ln):
			in_fn = True
			continue
		if in_fn and re.match(r"^[0-9a-f]+ <", ln):
			break
		m = re.match(r"^\s*([0-9a-f]+):\s+([0-9a-f]+)\s+(\S+)\s*(.*)$", ln)
		if in_fn and m:
			insns.append((int(m.group(1), 16), int(m.group(2), 16),
				      m.group(3), m.group(4).strip()))
	if not insns:
		sys.exit("panel_event_notification_trigger not found")

	hits = []
	for i in range(2, len(insns)):
		a, w, mn, ops = insns[i]
		if mn != "b.ne":
			continue
		w2, mn2, ops2 = insns[i - 1][1], insns[i - 1][2], insns[i - 1][3]
		w3, mn3, ops3 = insns[i - 2][1], insns[i - 2][2], insns[i - 2][3]
		# cmp wN, wK   <-  ldr wN, [xX, #0x8]   (entry->tag)
		if mn2 == "cmp" and mn3 == "ldr" and "#0x8]" in ops3:
			reg = ops3.split(",")[0].strip()
			if ops2.split(",")[0].strip() == reg:
				hits.append((a, w, ops, ops2))

	if not hits:
		# already rewritten: the cmp is still there, the branch after it is a nop
		for i in range(1, len(insns) - 1):
			if insns[i][2] != "cmp" or insns[i + 1][2] != "nop":
				continue
			prev = insns[i - 1]
			if prev[2] == "ldr" and "#0x8]" in prev[3] and \
			   prev[3].split(",")[0].strip() == insns[i][3].split(",")[0].strip():
				print("%s: %#x already a nop -- already patched" % (src, insns[i + 1][0]))
				return
		sys.exit("%s: expected exactly one tag check, found none" % src)
	if len(hits) != 1:
		for h in hits:
			print("candidate %#x: %s (%s)" % (h[0], h[2], h[3]))
		sys.exit("%s: expected exactly one tag check, found %d" % (src, len(hits)))

	addr, word, ops, cmp_ops = hits[0]
	if word == NOP:
		print("%s: %#x is already a nop -- already patched" % (src, addr))
		return
	print("tag check: %#x  b.ne %s   (after cmp %s)" % (addr, ops, cmp_ops))
	# must really be a B.cond with condition NE, or the rewrite below would turn
	# some other instruction into a nop
	if (word & 0xFF000010) != 0x54000000 or (word & 0xF) != 0x1:
		sys.exit("%s: %#010x at %#x is not a b.ne" % (src, word, addr))
	if not apply:
		print("dry run: would write nop at %#x" % addr)
		return
	o = foff(addr)
	old, = struct.unpack_from("<I", data, o)
	struct.pack_into("<I", data, o, NOP)
	open(src, "wb").write(data)
	print("patched %#x: %#08x -> %#08x (tag filter removed, panel check kept)"
	      % (addr, old, NOP))


if __name__ == "__main__":
	main()
