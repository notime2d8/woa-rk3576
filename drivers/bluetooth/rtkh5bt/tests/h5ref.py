#!/usr/bin/env python3
"""Independent reference for the H5 (Three-wire UART) framing and the
Realtek download, written from the Bluetooth Core specification (Vol 4,
Part D) and the btrtl.c file formats, not from the driver. It generates
the reference streams in captures/ that the C tests decode and compare.

  python3 -I h5ref.py <firmware.bin> <config.bin> <outdir>
"""
import hashlib
import json
import random
import struct
import sys
from pathlib import Path


def crc_ccitt_reflected(data, crc=0xFFFF):
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = (crc >> 1) ^ 0x8408 if crc & 1 else crc >> 1
    return crc


def bitrev16(v):
    return int(f'{v:016b}'[::-1], 2)


def slip(data):
    out = bytearray()
    for b in data:
        if b == 0xC0:
            out += b'\xdb\xdc'
        elif b == 0xDB:
            out += b'\xdb\xdd'
        else:
            out.append(b)
    return bytes(out)


def frame(ptype, payload, seq=0, ack=0, reliable=False, crc=False, crc_xor=0, hdr_xor=0):
    h0 = (seq & 7) | ((ack & 7) << 3) | (0x40 if crc else 0) | (0x80 if reliable else 0)
    h1 = (ptype & 0xF) | ((len(payload) & 0xF) << 4)
    h2 = len(payload) >> 4
    h3 = ((~(h0 + h1 + h2)) & 0xFF) ^ hdr_xor
    body = bytes([h0, h1, h2, h3]) + payload
    if crc:
        c = bitrev16(crc_ccitt_reflected(body)) ^ crc_xor
        body += bytes([c >> 8, c & 0xFF])
    return b'\xc0' + slip(body) + b'\xc0'


def cmd_complete(opcode, params, ncmd=1):
    p = bytes([ncmd]) + struct.pack('<H', opcode) + params
    return bytes([0x0E, len(p)]) + p


def controller_stream():
    """What a controller sends during link establishment and a few
    commands, with the awkward cases: CRC frames, escaped bytes in the
    header and payload, junk and doubled delimiters between frames, a
    duplicate (retransmitted) reliable frame, an ACL packet."""
    out = bytearray()
    expect = []   # (type, payload hex) the host must deliver, in order
    out += b'\x00\x55'                          # line noise before the first delimiter
    out += frame(15, b'\x01\x7e')               # SYNC
    out += frame(15, b'\x02\x7d')               # SYNC RESPONSE
    out += b'\xc0'                              # doubled delimiter
    out += frame(15, b'\x03\xfc\x14')           # CONFIG (window 4, CRC)
    out += frame(15, b'\x04\x7b\x14')           # CONFIG RESPONSE
    # Command Complete, Read Local Version: RTL8852B ROM values.
    ev = cmd_complete(0x1001, bytes([0, 0x0B]) + struct.pack('<H', 0x000B) +
                      bytes([0x0B]) + struct.pack('<HH', 0x005D, 0x8852))
    out += frame(4, ev, seq=0, reliable=True)
    expect.append((4, ev))
    # Same frame again (lost ack): must be dropped, not delivered twice.
    out += frame(4, ev, seq=0, reliable=True)
    # With CRC, and payload bytes that need escaping (0xC0, 0xDB).
    ev2 = cmd_complete(0xFC61, bytes([0x00, 0xC0, 0xDB]))
    out += frame(4, ev2, seq=1, reliable=True, crc=True)
    expect.append((4, ev2))
    # A frame with a bad CRC: dropped.
    out += frame(4, cmd_complete(0x0C03, b'\x00'), seq=2, reliable=True, crc=True, crc_xor=0x0101)
    # A frame with a bad header checksum: dropped.
    out += frame(4, cmd_complete(0x0C03, b'\x00'), seq=2, reliable=True, hdr_xor=0x10)
    out += b'\x11\x22'                          # junk between frames
    # The good copy of seq 2.
    ev3 = cmd_complete(0x0C03, b'\x00')
    out += frame(4, ev3, seq=2, reliable=True)
    expect.append((4, ev3))
    # An ACL packet of 64 bytes.
    acl = struct.pack('<HH', 0x0001, 60) + bytes(range(60))
    f = frame(2, acl, seq=3, reliable=True)
    out += f
    expect.append((2, acl))
    # A pure acknowledgement and an unreliable event.
    out += frame(0, b'')
    ev4 = bytes([0x13, 0x05, 0x01, 0x01, 0x00, 0x01, 0x00])   # Number Of Completed Packets
    out += frame(4, ev4)
    expect.append((4, ev4))
    return bytes(out), expect


def expected_download(fw, cfg, rom_version):
    num = struct.unpack_from('<H', fw, 12)[0]
    for i in range(num):
        chip = struct.unpack_from('<H', fw, 14 + 2 * i)[0]
        if chip == rom_version + 1:
            plen = struct.unpack_from('<H', fw, 14 + 2 * num + 2 * i)[0]
            poff = struct.unpack_from('<I', fw, 14 + 4 * num + 4 * i)[0]
            return fw[poff:poff + plen - 4] + fw[8:12] + cfg
    return None


def main():
    fw = Path(sys.argv[1]).read_bytes()
    cfg = Path(sys.argv[2]).read_bytes()
    out = Path(sys.argv[3])
    out.mkdir(parents=True, exist_ok=True)

    stream, expect = controller_stream()
    (out / 'controller_stream.bin').write_bytes(stream)
    with (out / 'controller_stream.expect').open('w') as f:
        for t, p in expect:
            f.write(f'{t} {len(p)} {p.hex()}\n')

    # Single frames the C encoder must reproduce byte for byte.
    vectors = [
        ('sync', frame(15, b'\x01\x7e')),
        ('sync_rsp', frame(15, b'\x02\x7d')),
        ('config_w4_crc', frame(15, b'\x03\xfc\x14')),
        ('config_rsp', frame(15, b'\x04\x7b')),
        ('read_local_version_seq0', frame(1, b'\x01\x10\x00', seq=0, ack=0, reliable=True)),
        ('reset_seq5_ack3_crc', frame(1, b'\x03\x0c\x00', seq=5, ack=3, reliable=True, crc=True)),
        ('pure_ack', frame(0, b'')),
        ('escape_payload', frame(1, b'\xc0\xdb\xc0', seq=7, ack=7, reliable=True)),
    ]
    with (out / 'frames.txt').open('w') as f:
        for name, b in vectors:
            f.write(f'{name} {b.hex()}\n')

    # CRC check value (CRC-16/MCRF4XX of "123456789") and its bit reversal.
    c = crc_ccitt_reflected(b'123456789')
    (out / 'crc.txt').write_text(f'{c:04x} {bitrev16(c):04x}\n')

    for rom in (0, 1):
        d = expected_download(fw, cfg, rom)
        (out / f'download_rom{rom}.sha256').write_text(
            f'{len(d)} {hashlib.sha256(d).hexdigest()}\n')
        (out / f'download_rom{rom}.bin').write_bytes(d)

    meta = {'firmware_sha256': hashlib.sha256(fw).hexdigest(),
            'config_sha256': hashlib.sha256(cfg).hexdigest(),
            'stream_bytes': len(stream), 'expected_packets': len(expect)}
    (out / 'meta.json').write_text(json.dumps(meta, indent=1) + '\n')
    print(f'wrote {out}: stream {len(stream)} bytes, {len(expect)} packets, {len(vectors)} frame vectors')


if __name__ == '__main__':
    main()
