#!/usr/bin/env python3
"""Prepare an exact-version SNPE unwind compatibility candidate; never installs it."""
import argparse
import hashlib
from pathlib import Path
import struct

ORIGINAL_SHA256 = '88f8781476d7f2ad2d851162529859114e55c53ae8a7f5eb2c5c4063dac416c6'
ENTRY = 0x826A14
ORIGINAL_CODE = bytes.fromhex(
    'ff431ed1fd7bb4a9fd030091f35303a9e827086db4430391e'
    'a2f096de00701a9ec370a6de20f02a9ee3f0b6de2031eaa')


def patch(source: bytes) -> bytes:
    if hashlib.sha256(source).hexdigest() != ORIGINAL_SHA256:
        raise ValueError('unsupported libSNPE.so: SHA-256 mismatch')
    if source[ENTRY:ENTRY + len(ORIGINAL_CODE)] != ORIGINAL_CODE:
        raise ValueError('unexpected resume entry instructions')
    # Retain the exception pointer and caller LR while resolving the system
    # _Unwind_Resume through this library's existing dlsym PLT. The system
    # runtime created this exception; its cursor ABI must also resume it.
    instructions = [
        0xA9BF7BE0,  # stp x0, x30, [sp, #-16]!
        0xD2800000,  # mov x0, #0 (RTLD_DEFAULT)
        0x100000A1,  # adr x1, name
        0x94000000 | (((0x6F840 - (ENTRY + 12)) // 4) & 0x3FFFFFF),
        0xAA0003F0,  # mov x16, x0
        0xA8C17BE0,  # ldp x0, x30, [sp], #16
        0xD61F0200,  # br x16
    ]
    code = struct.pack('<7I', *instructions) + b'_Unwind_Resume\0'
    if len(code) > len(ORIGINAL_CODE):
        raise ValueError('_Unwind_Resume stub does not fit')
    code = code.ljust(len(ORIGINAL_CODE), b'\0')
    result = bytearray(source)
    result[ENTRY:ENTRY + len(code)] = code
    return bytes(result)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    result = patch(args.source.read_bytes())
    with args.output.open('xb') as handle:
        handle.write(result)
    print('candidate SHA-256:', hashlib.sha256(result).hexdigest())
    print('Not installed. Requires camera lifecycle validation; DSP/video faults remain separate.')


if __name__ == '__main__':
    main()
