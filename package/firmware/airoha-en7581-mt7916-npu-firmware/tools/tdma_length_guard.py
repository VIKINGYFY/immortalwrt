import argparse
import hashlib
from pathlib import Path


STOCK_SHA256 = 'd74aa2f81214fda24725529a6000bb05c22c2da6f40dfd63f0c20ef067db08af'
PATCH = 0x5B50
ORIGINAL = bytes.fromhex('b305c840 97e78fba 83c757c7 f915 c205 918b c181')
GUARD = bytes.fromhex('b305c840 f915 6355b00a 97e78fba 83c7f7c6 918b')


def guard(image):
    if hashlib.sha256(image).hexdigest() != STOCK_SHA256:
        raise ValueError('unexpected MT7916 NPU firmware SHA256')
    if image[PATCH:PATCH + len(ORIGINAL)] != ORIGINAL:
        raise ValueError('unexpected TDMA length calculation')
    if len(GUARD) != len(ORIGINAL):
        raise ValueError('TDMA guard changes code size')
    return image[:PATCH] + GUARD + image[PATCH + len(GUARD):]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('firmware', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    patched = guard(args.firmware.read_bytes())
    args.output.write_bytes(patched)
    print(hashlib.sha256(patched).hexdigest(), args.output)


if __name__ == '__main__':
    main()
