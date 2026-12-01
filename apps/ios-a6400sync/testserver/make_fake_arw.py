#!/usr/bin/env python3
"""Writes a minimal TIFF ("fake .ARW") whose IFD0 carries an embedded JPEG in
JPEGInterchangeFormat (0x0201/0x0202), like a Sony ARW's preview slot, padded
to a RAW-like size. Exercises /preview/<seq>; Photos will NOT accept it as RAW,
which also exercises the app's "kept in Files" fallback.
usage: make_fake_arw.py preview.jpg out/DSC00008.ARW [pad_mb]"""
import struct, sys
jpg = open(sys.argv[1], "rb").read()
pad = int(sys.argv[3]) if len(sys.argv) > 3 else 20
entries = [(0x0100, 4, 1, 6000), (0x0101, 4, 1, 4000),
           (0x0201, 4, 1, 0), (0x0202, 4, 1, len(jpg))]
ifd_off = 8
ifd_len = 2 + 12 * len(entries) + 4
jpg_off = ifd_off + ifd_len
out = bytearray(b"II*\x00" + struct.pack("<I", ifd_off))
out += struct.pack("<H", len(entries))
for tag, typ, cnt, val in entries:
    if tag == 0x0201: val = jpg_off
    out += struct.pack("<HHII", tag, typ, cnt, val)
out += struct.pack("<I", 0)
out += jpg
out += bytes(pad * 1024 * 1024)
open(sys.argv[2], "wb").write(out)
