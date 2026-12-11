#!/usr/bin/env python3
"""Restore Vermeer's controller FOD reports and stock touch input name."""

from pathlib import Path
import struct
import sys


GOODIX_BUILD_ID = "db8966c895f5c8f542bf31739ad05797cb7f31b3"
XIAOMI_TOUCH_BUILD_ID = "e1ae51163b34e2912a0171e330bda5fd3a16af80"
GATE_OFFSET = 0xF9E0
GATE = (
    0x71000C1F,  # cmp w0, #3
    0x54000061,  # b.ne to the duplicate check
    0xB9468509,  # ldr w9, [x8, #0x684]
    0x34000089,  # cbz w9, skip_report_fod
    0x39544908,  # ldrb w8, [x8, #0x512]
    0x7100051F,  # cmp w8, #1
    0x54000A01,  # b.ne to the existing press report
)
PATCHED_GATE = GATE[:3] + (0xD503201F,) + GATE[4:]
INPUT_NAME_OFFSET = 0x198F
MADRID_INPUT_NAME = b"Xiaomi_Touch_Input_%d\0"
VERMEER_INPUT_NAME = b"goodix_ts".ljust(len(MADRID_INPUT_NAME), b"\0")


def find_sections(data):
    if data[:6] != b"\x7fELF\x02\x01" or data[16:20] != b"\x01\x00\xb7\x00":
        raise ValueError("expected an AArch64 ELF64 little-endian module")

    table, = struct.unpack_from("<Q", data, 0x28)
    entry_size, count, names_index = struct.unpack_from("<HHH", data, 0x3A)
    if entry_size != 64 or names_index >= count or table + count * entry_size > len(data):
        raise ValueError("invalid ELF section table")

    names_header = table + names_index * entry_size
    names_offset, names_size = struct.unpack_from("<QQ", data, names_header + 0x18)
    names = data[names_offset:names_offset + names_size]
    sections = {}
    for index in range(count):
        header = table + index * entry_size
        name_offset, = struct.unpack_from("<I", data, header)
        name = names[name_offset:names.index(b"\0", name_offset)]
        offset, size = struct.unpack_from("<QQ", data, header + 0x18)
        sections[name] = (offset, size)
    return sections


def checked_sections(data, build_id):
    sections = find_sections(data)
    note_offset, note_size = sections.get(b".note.gnu.build-id", (0, 0))
    digest = bytes.fromhex(build_id)
    note = struct.pack("<III4s20s", 4, len(digest), 3, b"GNU\0", digest)
    if data[note_offset:note_offset + note_size] != note:
        raise ValueError(f"unsupported module (expected build ID {build_id})")
    return sections


def patch_goodix(data):
    sections = checked_sections(data, GOODIX_BUILD_ID)
    text_offset, text_size = sections.get(b".text", (0, 0))
    if GATE_OFFSET + len(GATE) * 4 > text_size:
        raise ValueError("FOD report gate is outside .text")
    offset = text_offset + GATE_OFFSET
    words = struct.Struct("<7I")
    actual = words.unpack_from(data, offset)
    if actual == PATCHED_GATE:
        return data
    if actual != GATE:
        raise ValueError(f"unexpected instructions at .text+{GATE_OFFSET:#x}")

    # This branch runs only with HTC off, after the IC's FOD flag and allowed
    # touch modes were checked. In mode 3 vermeer needs these same down/up
    # reports because the stock THP userspace path is unavailable here.
    data = bytearray(data)
    words.pack_into(data, offset, *PATCHED_GATE)
    return data


def patch_xiaomi_touch(data):
    sections = checked_sections(data, XIAOMI_TOUCH_BUILD_ID)
    rodata_offset, rodata_size = sections.get(b".rodata", (0, 0))
    if INPUT_NAME_OFFSET + len(MADRID_INPUT_NAME) > rodata_size:
        raise ValueError("touch input name is outside .rodata")
    start = rodata_offset + INPUT_NAME_OFFSET
    end = start + len(MADRID_INPUT_NAME)
    if data[start:end] == VERMEER_INPUT_NAME:
        return data
    if data[start:end] != MADRID_INPUT_NAME:
        raise ValueError(f"unexpected input name at .rodata+{INPUT_NAME_OFFSET:#x}")

    # Vermeer's mfp-daemon needs the stock evdev name before polling FOD.
    # This board registers a single touch device, on touch ID 0.
    return data[:start] + VERMEER_INPUT_NAME + data[end:]


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit("usage: k618_gx_fod_patch.py <goodix_core.ko> <xiaomi_touch.ko>")
    changes = []
    for filename, patch in zip(sys.argv[1:], (patch_goodix, patch_xiaomi_touch)):
        path = Path(filename)
        try:
            original = path.read_bytes()
            updated = patch(original)
        except (OSError, ValueError, struct.error) as error:
            sys.exit(f"{path}: {error}")
        if original != updated:
            changes.append((path, updated))

    for path, data in changes:
        try:
            path.write_bytes(data)
        except OSError as error:
            sys.exit(f"{path}: {error}")
        print(f"{path}: applied vermeer FOD patch")
