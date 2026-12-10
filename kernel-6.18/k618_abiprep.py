#!/usr/bin/env python3
"""k618_abiprep.py: what stands between goodix_core_515.ko and this 6.18 kernel.

Inputs
  <ko>              the stock 5.15 vermeer module (goodix_core_515.ko)
  <kallsyms.txt>    every symbol name of the running 6.18 boot (awk '{print $3}' /proc/kallsyms | sort -u)
  <symvers> ...     Module.symvers files of the 6.18 build (out-gki, soc)

Prints
  1. the module's vermagic vs the one this tree builds
  2. imports that do not exist at all in 6.18  (need a shim module)
  3. imports that exist but whose CRC differs  (need __versions patching)
  4. imports that match                          (nothing to do)
"""
import struct
import subprocess
import sys


def imports(ko, objdump):
	out = subprocess.run([objdump, "-t", ko], capture_output=True, text=True).stdout
	names = []
	for ln in out.splitlines():
		if "*UND*" in ln:
			f = ln.split()
			if f:
				names.append(f[-1])
	return sorted(set(names))


def vermagic(ko):
	out = subprocess.run(["strings", "-a", ko], capture_output=True, text=True).stdout
	for ln in out.splitlines():
		if ln.startswith("vermagic="):
			return ln.split("=", 1)[1]
	return None


def versions(ko):
	"""__versions entries: (crc, name) -- modversions layout is 4-byte crc + 56-byte name."""
	data = open(ko, "rb").read()
	# find the section via ELF headers
	e_shoff, = struct.unpack_from("<Q", data, 0x28)
	e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 0x3A)
	shstr_off, shstr_size = struct.unpack_from("<QQ", data, e_shoff + e_shstrndx * e_shentsize + 0x18)[0:2]
	strtab = data[shstr_off:shstr_off + shstr_size]
	res = {}
	for i in range(e_shnum):
		o = e_shoff + i * e_shentsize
		name_off, = struct.unpack_from("<I", data, o)
		name = strtab[name_off:strtab.index(b"\0", name_off)].decode()
		if name != "__versions":
			continue
		off, size = struct.unpack_from("<QQ", data, o + 0x18)
		for p in range(off, off + size, 64):
			# struct modversion_info { unsigned long crc; char name[MODULE_NAME_LEN]; }
			crc, = struct.unpack_from("<Q", data, p)
			nm = data[p + 8:p + 64].split(b"\0")[0].decode(errors="replace")
			res[nm] = crc
	return res


def symvers_crc(paths):
	res = {}
	for p in paths:
		try:
			for ln in open(p, errors="replace"):
				f = ln.split()
				if len(f) >= 2 and f[0].startswith("0x"):
					res[f[1]] = int(f[0], 16)
		except OSError:
			pass
	return res


def main():
	ko, ksyms, objdump = sys.argv[1:4]
	symvers = sys.argv[4:]
	imp = imports(ko, objdump)
	vm = vermagic(ko)
	ver = versions(ko)
	crcs = symvers_crc(symvers)
	known = set(open(ksyms, errors="replace").read().split())

	missing = [s for s in imp if s not in known and s not in crcs]
	crc_diff, crc_same, crc_unknown = [], [], []
	for s in imp:
		if s in missing:
			continue
		ko_crc = ver.get(s)
		tr_crc = crcs.get(s)
		if ko_crc is None:
			crc_unknown.append((s, "no __versions entry in the module"))
		elif tr_crc is None:
			crc_unknown.append((s, "in kallsyms but not exported (no CRC here)"))
		elif ko_crc != tr_crc:
			crc_diff.append((s, ko_crc, tr_crc))
		else:
			crc_same.append(s)

	print("module vermagic : %s" % vm)
	print("imports         : %d" % len(imp))
	print("missing in 6.18 : %d" % len(missing))
	print("CRC differs     : %d" % len(crc_diff))
	print("CRC same        : %d" % len(crc_same))
	print("CRC unknown     : %d" % len(crc_unknown))
	print()
	if missing:
		print("== need a shim (not in 6.18 at all) ==")
		for s in missing:
			print("   %s" % s)
		print()
	if crc_diff:
		print("== need __versions patching (crc in ko != crc here) ==")
		for s, a, b in crc_diff:
			print("   %-40s %#010x -> %#010x" % (s, a, b))
		print()
	if crc_unknown:
		print("== unresolved for another reason ==")
		for s, why in crc_unknown:
			print("   %-40s %s" % (s, why))
		print()
	print("== clean ==")
	print("   " + " ".join(crc_same))


if __name__ == "__main__":
	main()
