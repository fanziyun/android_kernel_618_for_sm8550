#!/usr/bin/env python3
"""Prepare exact-version QNN static-unwinder compatibility candidates; never installs them."""
import argparse
import hashlib
from pathlib import Path
import struct

QNN_HTP_SHA256 = 'c6c96cce5d7207aab44c5242f9c395175ba611d4d505ea717391c3d6585df130'
# File offset, function size in bytes and original entry instructions.
FUNCTIONS = {
    '_Unwind_Resume': (0x130824, 252, bytes.fromhex(
        'ff431ed1fd7bb4a9fd030091f35303a9e827086db4430391e'
        'a2f096de00701a9ec370a6de20f02a9ee3f0b6de2031eaa')),
    '_Unwind_Resume_or_Rethrow': (0x130920, 248, bytes.fromhex(
        'ff431ed1fd7bb4a9fd030091e827086de00701a9ea2f096d'
        '010840f9ec370a6de20f02a9ee3f0b6df55b04a9f35303a9f76305a9f96b06a9fb7307a9e2031eaa')),
}
DLOPEN_PLT = 0x410F0
DLSYM_PLT = 0x40D50


def bl(target: int, pc: int) -> int:
    return 0x94000000 | (((target - pc) // 4) & 0x3FFFFFF)


def adr(target: int, pc: int, rd: int) -> int:
    imm = target - pc
    return 0x10000000 | ((imm & 3) << 29) | (((imm >> 2) & 0x7FFFF) << 5) | rd


def resolver_stub(entry: int, symbol: str) -> bytes:
    libc_name = b'libc.so\0'
    symbol_name = symbol.encode() + b'\0'
    names = libc_name + symbol_name
    name_base = entry + 13 * 4
    libc_at = name_base
    symbol_at = name_base + len(libc_name)
    instructions = [
        0xA9BE7BE0,                         # stp x0, x30, [sp, #-32]!
        0xA90153F3,                         # stp x19, x20, [sp, #16]
        adr(libc_at, entry + 8, 0),         # adr x0, "libc.so"
        0x52800041,                         # mov w1, #2 (RTLD_NOW)
        bl(DLOPEN_PLT, entry + 16),         # bl dlopen@plt
        0xAA0003F3,                         # mov x19, x0
        adr(symbol_at, entry + 24, 1),      # adr x1, symbol
        0xAA1303E0,                         # mov x0, x19
        bl(DLSYM_PLT, entry + 32),          # bl dlsym@plt
        0xAA0003F0,                         # mov x16, x0
        0xA94153F3,                         # ldp x19, x20, [sp, #16]
        0xA8C27BE0,                         # ldp x0, x30, [sp], #32
        0xD61F0200,                         # br x16
    ]
    return struct.pack('<13I', *instructions) + names


def patch(source: bytes) -> bytes:
    if hashlib.sha256(source).hexdigest() != QNN_HTP_SHA256:
        raise ValueError('unsupported libQnnHtp.so: SHA-256 mismatch')
    result = bytearray(source)
    for symbol, (entry, size, expected) in FUNCTIONS.items():
        if source[entry:entry + len(expected)] != expected:
            raise ValueError(f'unexpected {symbol} entry instructions')
        stub = resolver_stub(entry, symbol)
        if len(stub) > size:
            raise ValueError(f'{symbol} stub does not fit')
        result[entry:entry + len(stub)] = stub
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
    print('Not installed. Bind-mount temporarily for camera lifecycle validation.')


if __name__ == '__main__':
    main()
