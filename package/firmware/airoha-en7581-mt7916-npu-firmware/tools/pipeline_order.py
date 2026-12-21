import argparse
import hashlib
from pathlib import Path


LENGTH_GUARD_SHA256 = 'ca43154ae531139f20dd320757b6e757eb7e4df312531d345721d84a4b817b34'
REPLACEMENTS = (
    (0x7FF8,
     bytes.fromhex('0357a10023a03701239297000507420741832315e100'),
     bytes.fromhex('239297000f00100323a037010357a10005072315e100')),
    (0x8DBE,
     bytes.fromhex('03a709008357e1008e07ba978043e30b94fe0357e10003db47000507420741832317e1000357e1006314e9002317010084c323920700'),
     bytes.fromhex('03a709008357e1008e07ba978043e30b94fe0f0030020357e10003db470005072317e1000357e1006314e900231701000f00100384c3')),
)


def fix_order(image):
    if hashlib.sha256(image).hexdigest() != LENGTH_GUARD_SHA256:
        raise ValueError('expected MT7916 NPU firmware with TDMA length guard')
    patched = bytearray(image)
    for offset, original, replacement in REPLACEMENTS:
        if image[offset:offset + len(original)] != original:
            raise ValueError(f'unexpected pipeline code at {offset:#x}')
        if len(original) != len(replacement):
            raise ValueError('pipeline correction changes code size')
        patched[offset:offset + len(original)] = replacement
    return bytes(patched)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('firmware', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    patched = fix_order(args.firmware.read_bytes())
    args.output.write_bytes(patched)
    print(hashlib.sha256(patched).hexdigest(), args.output)


if __name__ == '__main__':
    main()
