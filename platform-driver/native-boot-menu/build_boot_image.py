#!/usr/bin/env python3
"""Create the reviewed R89-layout boot-v4 wrapper for the new embedded-menu Image."""
import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess

HERE = Path(__file__).resolve().parent
ORIGINAL_BOOT = HERE.parent / '.cache/native-r52-progress-root-r1/r89-boot-candidate-root-r1/boot_candidate.img'
SIZE = 64 * 1024**2


def pin(raw):
    return {'bytes': len(raw), 'sha256': hashlib.sha256(raw).hexdigest()}


def build(image, vmlinux, output):
    image, vmlinux, output = Path(image).absolute(), Path(vmlinux).absolute(), Path(output).absolute()
    if output.exists():
        raise ValueError('output directory must be new')
    image_raw, elf = image.read_bytes(), vmlinux.read_bytes()
    if image_raw[56:60] != b'ARM\x64' or not elf.startswith(b'\x7fELF'):
        raise ValueError('unexpected Image/vmlinux format')
    archive = image.parents[3] / 'r77-generated/initramfs.cpio'
    packed = image.parents[3] / 'usr/initramfs_inc_data'
    raw_cpio, packed_raw = archive.read_bytes(), packed.read_bytes()
    if gzip.decompress(packed_raw) != raw_cpio:
        raise ValueError('embedded initramfs differs from reviewed CPIO')
    if image_raw.count(packed_raw) != 1 or elf.count(packed_raw) != 1:
        raise ValueError('embedded initramfs is not linked exactly once')
    output.mkdir(mode=0o700)
    with (output / 'Image.gz').open('xb') as stream:
        subprocess.run(['gzip', '-n', '-f', '-9', '-c', str(image)], stdout=stream, check=True)
    zipped = bytearray((output / 'Image.gz').read_bytes())
    zipped[9] = 255  # Match the retained deterministic wrapper's OS-unknown byte on every host.
    zipped = bytes(zipped)
    (output / 'Image.gz').write_bytes(zipped)
    if zipped[:10] != b'\x1f\x8b\x08\x00\x00\x00\x00\x00\x02\xff':
        raise ValueError('non-deterministic gzip header')
    if gzip.decompress(zipped) != image_raw:
        raise ValueError('Image.gz readback differs')
    original = ORIGINAL_BOOT.read_bytes()
    if len(original) != SIZE or original[:8] != b'ANDROID!':
        raise ValueError('unexpected original R89 boot image')
    kernel, ramdisk, os_version, header_size, a, b, c, d, version = struct.unpack_from('<9I', original, 8)
    signature = struct.unpack_from('<I', original, 1580)[0]
    if (ramdisk, header_size, a, b, c, d, version, signature) != (0, 1584, 0, 0, 0, 0, 4, 0):
        raise ValueError('unexpected R89 v4 layout')
    header = bytearray(original[:4096])
    struct.pack_into('<I', header, 8, len(zipped))
    end_body = 4096 + ((len(zipped) + 4095) // 4096) * 4096
    if end_body > SIZE:
        raise ValueError('boot candidate exceeds the retained partition size')
    body = bytes(header) + zipped
    body += bytes(end_body - len(body))
    full = body + bytes(SIZE - len(body))
    if full[:8] + full[12:4096] != original[:8] + original[12:4096]:
        raise ValueError('header fields other than kernel size changed')
    if full[4096:4096 + len(zipped)] != zipped or any(full[end_body:]):
        raise ValueError('unexpected boot payload or nonzero tail')
    (output / 'boot-body.img').write_bytes(body)
    (output / 'boot_candidate.img').write_bytes(full)
    if (output / 'boot-body.img').read_bytes() != full[:end_body]:
        raise ValueError('boot body mismatch')
    receipt = {
        'schema': 1,
        'original_boot': pin(original),
        'Image': pin(image_raw),
        'embedded_cpio': pin(raw_cpio),
        'compressed_initramfs': pin(packed_raw),
        'Image.gz': pin(zipped),
        'boot_body': pin(body),
        'boot_candidate': pin(full),
        'boot_image_created': True,
        'only_kernel_size_header_field_changed': True,
        'all_tail_bytes_zero': True,
        'avb_signature_added': False,
        'boot_admissible': False,
        'phone_operation': False,
        'flash_or_reboot_performed': False,
    }
    (output / 'receipt.json').write_text(json.dumps(receipt, sort_keys=True, indent=2) + '\n')
    (output / 'receipt.json').chmod(0o600)
    for name in ('Image.gz', 'boot-body.img', 'boot_candidate.img'):
        (output / name).chmod(0o600)
    return receipt


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--image', required=True, type=Path)
    parser.add_argument('--vmlinux', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    print(json.dumps(build(args.image, args.vmlinux, args.output), sort_keys=True))


if __name__ == '__main__':
    main()
