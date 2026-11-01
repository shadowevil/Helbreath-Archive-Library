"""Hand-built and patched .hba archives for the xcheck harness (spec sect. 2, 4, 6, 7, 10).

Forge takes a single-file or spanned PRIMARY written by one of the CLIs, lets a case change
header fields, index records, paths and blob bytes, and writes it back with the section offsets,
the name hashes, the hash table and the trailer hash (XXH3-128, tools/xcheck/xxh3.py) all
recomputed, so the only thing wrong with the result is what the case put there.
"""

import struct

from xxh3 import xxh3_64, xxh3_128

HEADER_SIZE = 128
FOOTER_SIZE = 32
REC_SIZE = 80
EMPTY = 0xFFFFFFFF

HEAD = {  # name: (offset, struct format)
    "header_flags": (6, "<H"), "encryption_algo": (24, "<I"), "kdf_algo": (28, "<I"),
    "data_offset": (32, "<Q"), "data_used": (40, "<Q"), "dict_offset": (48, "<Q"), "dict_size": (56, "<Q"),
    "meta_offset": (64, "<Q"), "meta_size": (72, "<Q"), "pathblob_offset": (80, "<Q"),
    "pathblob_size": (88, "<Q"), "index_offset": (96, "<Q"), "index_size": (104, "<Q"),
    "hashtable_offset": (112, "<Q"), "entry_count": (120, "<I"), "hashtable_slots": (124, "<I"),
}
REC = {
    "content_hash": (0, 16), "name_hash": (16, "<Q"), "data_offset": (24, "<Q"), "stored_size": (32, "<Q"),
    "raw_size": (40, "<Q"), "path_offset": (48, "<I"), "path_length": (52, "<H"), "type": (54, "<H"),
    "entry_flags": (56, "<H"), "meta_offset": (58, "<I"), "meta_size": (62, "<I"), "nonce": (66, 12),
    "reserved": (78, "<H"),
}


def h128(data):
    """XXH3-128 as the 16 bytes the format stores (low 64 bits first, both little-endian)."""
    lo, hi = xxh3_128(bytes(data))
    return lo.to_bytes(8, "little") + hi.to_bytes(8, "little")


def reseal(data):
    """Recompute the trailer hash of a primary in place (bytearray)."""
    toff, = struct.unpack_from("<Q", data, len(data) - FOOTER_SIZE)
    data[len(data) - 24:len(data) - 8] = h128(data[toff:len(data) - FOOTER_SIZE])


def parts_table_offset(data):
    parts_len, = struct.unpack_from("<I", data, len(data) - 8)
    return len(data) - FOOTER_SIZE - parts_len if parts_len else None


def set_part_size(raw, value):
    """A spanned primary with part_size_bytes rewritten and the trailer hash resealed."""
    data = bytearray(raw)
    start = parts_table_offset(data)
    if start is None:
        raise ValueError("not a spanned primary")
    struct.pack_into("<I", data, start + 4, value)
    reseal(data)
    return bytes(data)


class Forge:
    def __init__(self, raw):
        d = bytes(raw)
        self.head = bytearray(d[:HEADER_SIZE])
        toff, = struct.unpack_from("<Q", d, len(d) - FOOTER_SIZE)
        parts_len, = struct.unpack_from("<I", d, len(d) - 8)
        self.body = bytearray(d[HEADER_SIZE:toff])
        self.parts = d[len(d) - FOOTER_SIZE - parts_len:len(d) - FOOTER_SIZE]
        self.toff = toff
        dict_off, dict_size = self.get_head("dict_offset"), self.get_head("dict_size")
        self.dict = d[dict_off:dict_off + dict_size] if dict_size else b""
        mo, ms = self.get_head("meta_offset"), self.get_head("meta_size")
        self.meta = d[mo:mo + ms]
        po, ps = self.get_head("pathblob_offset"), self.get_head("pathblob_size")
        self.pathblob = d[po:po + ps]
        io, count = self.get_head("index_offset"), self.get_head("entry_count")
        self.recs = [bytearray(d[io + i * REC_SIZE:io + (i + 1) * REC_SIZE]) for i in range(count)]
        self.paths = []
        for rec in self.recs:
            off, length = self.get_rec(rec, "path_offset"), self.get_rec(rec, "path_length")
            self.paths.append(self.pathblob[off:off + length])

    # --- fields
    def get_head(self, name):
        off, fmt = HEAD[name]
        return struct.unpack_from(fmt, self.head, off)[0]

    def set_head(self, name, value):
        off, fmt = HEAD[name]
        struct.pack_into(fmt, self.head, off, value)

    @staticmethod
    def get_rec(rec, name):
        off, fmt = REC[name]
        if isinstance(fmt, int):
            return bytes(rec[off:off + fmt])
        return struct.unpack_from(fmt, rec, off)[0]

    @staticmethod
    def set_rec(rec, name, value):
        off, fmt = REC[name]
        if isinstance(fmt, int):
            rec[off:off + fmt] = value
        else:
            struct.pack_into(fmt, rec, off, value)

    def index_of(self, path):
        return self.paths.index(path.encode("utf-8") if isinstance(path, str) else path)

    def blob(self, i):
        """The stored bytes of record i (single file: logical == physical)."""
        off, size = self.get_rec(self.recs[i], "data_offset"), self.get_rec(self.recs[i], "stored_size")
        return bytes(self.body[off - HEADER_SIZE:off - HEADER_SIZE + size])

    def patch_data(self, offset, data):
        """Overwrite bytes of the data region at logical `offset` (inside the primary)."""
        start = offset - HEADER_SIZE
        if start < 0 or start + len(data) > len(self.body):
            raise ValueError("patch outside the primary's data region")
        self.body[start:start + len(data)] = data

    # --- output
    def to_bytes(self, relayout=False):
        """The archive with the trailer laid out again: dictionary, meta, path blob, index, hash
        table, parts table, footer. relayout=True also rebuilds the path blob from `paths`
        (offsets, lengths, name hashes); otherwise every record keeps the fields it carries."""
        head = bytearray(self.head)
        out = bytearray(head) + self.body
        recs = [bytearray(r) for r in self.recs]
        if relayout:
            blob = b"".join(self.paths)
            pos = 0
            for rec, path in zip(recs, self.paths):
                self.set_rec(rec, "path_offset", pos)
                self.set_rec(rec, "path_length", len(path))
                self.set_rec(rec, "name_hash", xxh3_64(path))
                pos += len(path)
        else:
            blob = self.pathblob
        pos = len(out)
        assert pos == self.toff
        if self.dict:
            struct.pack_into("<Q", head, HEAD["dict_offset"][0], pos)
            out += self.dict
            pos += len(self.dict)
        struct.pack_into("<Q", head, HEAD["meta_offset"][0], pos)
        out += self.meta
        pos += len(self.meta)
        struct.pack_into("<QQ", head, HEAD["pathblob_offset"][0], pos, len(blob))
        out += blob
        pos += len(blob)
        slots = struct.unpack_from("<I", head, HEAD["hashtable_slots"][0])[0]
        while len(recs) * 10 > slots * 7 or slots <= len(recs):
            slots *= 2
        struct.pack_into("<QQ", head, HEAD["index_offset"][0], pos, len(recs) * REC_SIZE)
        for rec in recs:
            out += rec
        pos += len(recs) * REC_SIZE
        table = [EMPTY] * slots
        for i, rec in enumerate(recs):
            slot = self.get_rec(rec, "name_hash") & (slots - 1)
            while table[slot] != EMPTY:
                slot = (slot + 1) & (slots - 1)
            table[slot] = i
        struct.pack_into("<Q", head, HEAD["hashtable_offset"][0], pos)
        out += struct.pack("<%dI" % slots, *table)
        struct.pack_into("<I", head, HEAD["entry_count"][0], len(recs))
        struct.pack_into("<I", head, HEAD["hashtable_slots"][0], slots)
        out += self.parts
        out += struct.pack("<Q", self.toff) + bytes(16) + struct.pack("<I", len(self.parts)) + b"HBA1"
        out[:HEADER_SIZE] = head
        reseal(out)
        return bytes(out)
