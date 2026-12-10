#!/usr/bin/env python3
"""k618_xt_abi_patch.py <xiaomi_touch.ko> <out.ko>

madrid's 6.18 xiaomi_touch hands its userspace 1032-byte (0x408) event frames: 8-byte header
(panel id, type, u16 length, u16 payload length) plus up to 1024 payload bytes.  The K70's
5.15 userspace -- the touchfeature HAL and /odm/bin/toucheventcheck -- reads exactly 520-byte
(0x208) frames, the 5.15 generation's frame: the same 8-byte header plus up to 512 payload
bytes.  Fed 1032-frame rules, read() returns 0 and both daemons spin.

The frame layout is otherwise identical (verified against the 5.15 driver's own
add_common_data_to_buf in the decompiled module), so this rewrites the three places in
xiaomi_touch_dev_read that name the frame size -- the read-count check, the copy length and
the returned length -- to 0x208.  The in-kernel ring stride stays 0x408.  Any frame carrying
more than 512 payload bytes is truncated to what a 5.15 reader could have got anyway.

The other userspace boundary is xiaomi_touch_mode, the common-data ioctl handler.  madrid
checks the size encoded in the ioctl command against 0x408 and copies that many bytes from
the caller; the K70 HAL issues 0x208-sized commands, so every common-data write/query is
rejected ("error common data size 520 1032") and touch feature configuration never reaches
the driver.  Rewrite the size gate and the copy length to 0x208 as well; the stack buffer
stays 0x408 and is still zeroed in full, so fields past 520 bytes read as 0.

madrid's xiaomi_touch also ships with enable_touch_raw defaulting to 1 (the int at
.data+0x468 that store_enable_touch_raw writes).  With it set, goodix_core reads the
touch IC's raw debug frames in the IRQ thread instead of reporting ABS_MT events -- the
driver sees ~250 interrupts/s of frames that fail the header checksum and the panel never
produces a touch.  The K70's userspace never clears it (it does not even know the node),
so boot every time into that state.  Set the module's default to 0 so normal touch
reporting starts from boot.
"""
import struct
import sys

# xiaomi_touch_dev_read, verified against madrid-OS4.0.24.0.XEOCNXM's xiaomi_touch.ko
PATCHES = [
	(0x526c, 0xf11022bf, 0xf10822bf, "cmp x21, #0x408 -> #0x208"),
	(0x52e8, 0x52808102, 0x52804102, "mov w2, #0x408 -> #0x208"),
	(0x5330, 0x52808114, 0x52804114, "mov w20, #0x408 -> #0x208"),
	# xiaomi_touch_mode: command-size gate and the common-data copy behind it
	(0x9c2c, 0x7110203f, 0x7108203f, "mode: cmp w1, #0x408 -> #0x208"),
	(0x9cbc, 0x52808102, 0x52804102, "mode: mov w2, #0x408 -> #0x208"),
]

# initialised data, by section name: (section, offset in section, old u32, new u32, what)
DATA_PATCHES = [
	(".data", 0x468, 1, 0, "enable_touch_raw default 1 -> 0"),
]


def main():
	if len(sys.argv) != 3:
		sys.exit("usage: k618_xt_abi_patch.py <in.ko> <out.ko>")
	src, dst = sys.argv[1:3]

	data = bytearray(open(src, "rb").read())
	if data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
		sys.exit("%s: not a little-endian 64-bit ELF" % src)

	e_shoff, = struct.unpack_from("<Q", data, 0x28)
	e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 0x3A)
	secs = []
	shdrs = []
	for i in range(e_shnum):
		o = e_shoff + i * e_shentsize
		nm, typ, flags, addr, off, size = struct.unpack_from("<IIQQQQ", data, o)
		shdrs.append((nm, typ, flags, addr, off, size))
		if flags & 0x4:		# SHF_EXECINSTR only: module sections can overlap at 0
			secs.append((addr, off, size))

	shstr = shdrs[e_shstrndx]
	strtab = data[shstr[4]:shstr[4] + shstr[5]]

	def secname(nm):
		end = strtab.index(b"\0", nm)
		return strtab[nm:end].decode()

	def foff(vaddr):
		for addr, off, size in secs:
			if addr <= vaddr < addr + size:
				return off + (vaddr - addr)
		sys.exit("address %#x is not in code" % vaddr)

	for vaddr, old, new, what in PATCHES:
		o = foff(vaddr)
		have, = struct.unpack_from("<I", data, o)
		if have != old:
			sys.exit("%#x: found %#x, expected %#x (%s) -- module build differs"
				 % (vaddr, have, old, what))
		struct.pack_into("<I", data, o, new)
		print("%#x: %s" % (vaddr, what))

	for sect, rel, old, new, what in DATA_PATCHES:
		for nm, typ, flags, addr, off, size in shdrs:
			if secname(nm) == sect:
				o = off + rel
				have, = struct.unpack_from("<I", data, o)
				if have != old:
					sys.exit("%s+%#x: found %#x, expected %#x (%s) -- module build differs"
						 % (sect, rel, have, old, what))
				struct.pack_into("<I", data, o, new)
				print("%s+%#x: %s" % (sect, rel, what))
				break
		else:
			sys.exit("section %s not found" % sect)

	open(dst, "wb").write(data)
	print("wrote %s: %d instructions, %d data words"
		  % (dst, len(PATCHES), len(DATA_PATCHES)))


if __name__ == "__main__":
	main()
