#!/usr/bin/env python3
"""Lists and extracts files from the InstallShield 3 (.z) archives on the Dark Colony CD.

Usage:
  is3-extract.py <archive.z>                     list the entries
  is3-extract.py <archive.z> <name> <output>     extract one entry

Index entry layout (before the name):
  original size (u32), compressed size (u32), offset (u32), date (u16), time (u16),
  attributes (u32), entry size (u16), 4 bytes, name length (u8), name.
The data uses PKWARE Data Compression Library compression ("implode"); the decoder
follows the algorithm described in blast.c by Mark Adler (zlib/contrib/blast).
"""
import struct
import sys

# Format tables (code lengths in compact form: (repeats-1)<<4 | length)
LITLEN = [11, 124, 8, 7, 28, 7, 188, 13, 76, 4, 10, 8, 12, 10, 12, 10, 8, 23, 8, 9, 7, 6, 7, 8, 7, 6, 55, 8, 23, 24,
          12, 11, 7, 9, 11, 12, 6, 7, 22, 5, 7, 24, 6, 11, 9, 6, 7, 22, 7, 11, 38, 7, 9, 8, 25, 11, 8, 11, 9, 12, 8, 12,
          5, 38, 5, 38, 5, 11, 7, 5, 6, 21, 6, 10, 53, 8, 7, 24, 10, 27, 44, 253, 253, 253, 252, 252, 252, 13, 12, 45,
          12, 45, 12, 61, 12, 45, 44, 173]
LENLEN = [2, 35, 36, 53, 38, 23]
DISTLEN = [2, 20, 53, 230, 247, 151, 248]
BASE = [3, 2, 4, 5, 6, 7, 8, 9, 10, 12, 16, 24, 40, 72, 136, 264]
EXTRA = [0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8]


class Huffman:
    def __init__(self, compact):
        lengths = []
        for b in compact:
            lengths += [b & 15] * ((b >> 4) + 1)
        self.count = [0] * 14
        for n in lengths:
            self.count[n] += 1
        offs = [0] * 14
        for n in range(1, 13):
            offs[n + 1] = offs[n] + self.count[n]
        self.symbol = [0] * len(lengths)
        for sym, n in enumerate(lengths):
            if n:
                self.symbol[offs[n]] = sym
                offs[n] += 1


class Reader:
    def __init__(self, data):
        self.data, self.pos, self.buf, self.left = data, 0, 0, 0

    def bits(self, need):
        while self.left < need:
            self.buf |= self.data[self.pos] << self.left
            self.pos += 1
            self.left += 8
        v = self.buf & ((1 << need) - 1)
        self.buf >>= need
        self.left -= need
        return v

    def decode(self, h):
        code = first = index = 0
        for length in range(1, 14):
            code |= self.bits(1) ^ 1  # inverted codes
            count = h.count[length]
            if code < first + count:
                return h.symbol[index + code - first]
            index += count
            first = (first + count) << 1
            code <<= 1
        raise ValueError("invalid Huffman code")


LITCODE, LENCODE, DISTCODE = Huffman(LITLEN), Huffman(LENLEN), Huffman(DISTLEN)


def explode(data):
    r = Reader(data)
    lit, dictbits = r.bits(8), r.bits(8)
    if lit > 1 or dictbits not in (4, 5, 6):
        raise ValueError("invalid implode header")
    out = bytearray()
    while True:
        if r.bits(1):
            sym = r.decode(LENCODE)
            length = BASE[sym] + r.bits(EXTRA[sym])
            if length == 519:
                return bytes(out)
            shift = 2 if length == 2 else dictbits
            dist = (r.decode(DISTCODE) << shift) + r.bits(shift) + 1
            if dist > len(out):
                raise ValueError("distance past the start")
            for _ in range(length):
                out.append(out[-dist])
        else:
            out.append(r.decode(LITCODE) if lit else r.bits(8))


def entries(archive):
    """Finds the index entries by looking for the structure that precedes each name."""
    result = []
    # Scan: each entry ends with the name length followed by the ASCII name.
    for i in range(30, len(archive) - 1):
        n = archive[i]
        if not (1 <= n <= 64) or i + 1 + n > len(archive):
            continue
        name = archive[i + 1:i + 1 + n]
        if not all(32 < c < 127 for c in name) or b"." not in name:
            continue
        h = i - 26
        size, packed, offset, date, time, attrib, entry_len = struct.unpack_from("<IIIHHIH", archive, h)
        if entry_len < n + 26 or entry_len > n + 64 or offset + packed > len(archive) or size == 0:
            continue
        result.append((name.decode("ascii"), size, packed, offset))
    return result


def main():
    archive = open(sys.argv[1], "rb").read()
    if archive[:4] != b"\x13\x5d\x65\x8c":
        sys.exit("not an InstallShield 3 archive")
    found = entries(archive)
    if len(sys.argv) == 2:
        for name, size, packed, offset in found:
            print(f"{name}\t{size}\t{packed}\t{offset:#x}")
        return
    wanted = sys.argv[2].lower()
    for name, size, packed, offset in found:
        if name.lower() == wanted:
            data = explode(archive[offset:offset + packed])
            if len(data) != size:
                sys.exit(f"extracted size {len(data)} differs from declared size {size}")
            open(sys.argv[3], "wb").write(data)
            print(f"{name}: {size} bytes extracted")
            return
    sys.exit("entry not found")


if __name__ == "__main__":
    main()
