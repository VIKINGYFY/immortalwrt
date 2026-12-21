import argparse
import hashlib
import struct
from pathlib import Path


ORDERED_SHA256 = '1647724e5886faec6aae0dd721fc537043900e8cd54a0edab032cd91abc52426'
TRAMPOLINE_OFFSET = 0x3F000
TRAMPOLINE = bytes.fromhex(
    'b7120000938282bb637a55069302f07f'
    '63eab20663880506130101fe232e1100'
    '232ca100232ab1002328c1002326d100'
    '1705000013058506ef506cf3e31a05fe'
    '0f00f00f032581018325410103260101'
    '8326c100efb0acfd0f00f00f232ca100'
    '1705000013058503ef50ecf603258101'
    '8320c101130101026780000013050000'
    '678000001305f0ff678000000f00f00f'
    '3717b51f6fb07c850a00000000000000'
)


def jump(source, target, destination_register):
    offset = target - source
    if offset & 1 or not -(1 << 20) <= offset < (1 << 20):
        raise ValueError('RV32 jump out of range')
    encoded = ((offset >> 20 & 1) << 31 | (offset >> 1 & 0x3FF) << 21 |
               (offset >> 11 & 1) << 20 | (offset >> 12 & 0xFF) << 12 |
               destination_register << 7 | 0x6F)
    return struct.pack('<I', encoded)


def serialize_enqueue(image):
    if hashlib.sha256(image).hexdigest() != ORDERED_SHA256:
        raise ValueError('expected the pinned length-guard and pipeline-order firmware')
    if image[0x5BFA:0x5BFE] != bytes.fromhex('ef405043'):
        raise ValueError('unexpected TDMA enqueue call')
    if image[0xA8E6:0xA8EA] != bytes.fromhex('3717b51f'):
        raise ValueError('unexpected TDMA doorbell code')
    patched = bytearray(image)
    patched.extend(bytes(TRAMPOLINE_OFFSET - len(patched)))
    patched.extend(TRAMPOLINE)
    patched[0x5BFA:0x5BFE] = jump(0x5BFA, TRAMPOLINE_OFFSET, 1)
    patched[0xA8E6:0xA8EA] = jump(0xA8E6, TRAMPOLINE_OFFSET + 0x8C, 0)
    if len(patched) > 0x40000:
        raise ValueError('firmware exceeds the reserved instruction region')
    return bytes(patched)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('firmware', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    patched = serialize_enqueue(args.firmware.read_bytes())
    args.output.write_bytes(patched)
    print(hashlib.sha256(patched).hexdigest(), args.output)


if __name__ == '__main__':
    main()
