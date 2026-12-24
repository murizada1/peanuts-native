#!/usr/bin/env python3
"""Fuzz packer/nup.py's Nup, the reader of a NUP file (a game's base, updates and add-ons in one file), and the reads of every file it lists.
Seeds: small files from the writer below (the SPEC's records, written here from nup.py's structs): a raw file, a zstd file, a base and an update sharing an extent, an empty
folder and an empty file, an add-on package and a program 1 package. check() writes the TOC's SHA-256 and the superblock's file size again before it opens an input, so a
mutation reaches the checks after the hash. Clean rejection: nup.Error. An accepted file must hold to what the checks promise, which the harness asserts: a walk of the whole
container ends (each package's directories are a tree), and every file reads (or its read is an Error). Any other exception, or a broken promise, is a finding.
Usage: see fuzzlib.py"""
import hashlib
import struct
import sys

import fuzzlib
import nup

HARNESS = 'nup'
fuzzlib.guard(nup)
TID = 0x0100000000010000


def write(packages):
    """packages: [(title ID, kind, version, {'exefs': tree, 'romfs': tree})], a tree {name: bytes, ('z', bytes) for a zstd file, or a tree}; equal contents share an extent"""
    dirs, files, kids, pool, names, extents, blob, pkgs = [], [], [], bytearray(), {}, {}, bytearray(), []
    def nm(b):
        if b not in names: names[b] = len(pool); pool.extend(b)
        return names[b], len(b)
    def add_dir(name, tree):   # its records, then each child directory's, depth first: ids are given before the children array is filled
        d = len(dirs); dirs.append(None)
        items = sorted(tree.items(), key=lambda kv: kv[0].encode())
        ids = [add_dir(k, v) if isinstance(v, dict) else ('f', k, v) for k, v in items]
        dirs[d] = (name.encode(), ids)
        return d
    roots = []
    for tid, kind, ver, tree in packages: roots.append((tid, kind, ver, add_dir('', tree)))
    nd = len(dirs)
    for d, (name, ids) in enumerate(dirs):   # files get ids after every directory
        out = []
        for c in ids:
            if isinstance(c, tuple):
                _, fname, v = c
                z = isinstance(v, tuple); data = v[1] if z else v
                if not data: rec = (fname.encode(), 0, 0, 0, b'\0' * 32, 0)
                else:
                    stored = nup.zstd().compress(data) if z else data
                    key = (z, data)
                    if key not in extents: blob.extend(bytes(-len(blob) % 16)); extents[key] = len(blob); blob.extend(stored)
                    rec = (fname.encode(), len(data), extents[key], len(stored), hashlib.sha256(data).digest(), nup.ZSTD if z else nup.RAW)
                files.append(rec); out.append(nd + len(files) - 1)
            else: out.append(c)
        dirs[d] = (name, out)
    for tid, kind, ver, root in roots:
        sub = dict((dirs[c][0], c) for c in dirs[root][1] if c < nd)
        pkgs.append((tid, root, sub.get(b'exefs', nup.NONE), sub.get(b'romfs', nup.NONE), ver, kind))
    o_dir = nup.TOC.size + nup.PKG.size * len(pkgs); o_file = o_dir + nup.DIR.size * nd; o_kids = o_file + nup.FILE.size * len(files)
    recs = bytearray()
    for name, out in dirs:
        no, nl = nm(name); recs += nup.DIR.pack(no, nl, len(kids), len(out), 0); kids.extend(out)
    frecs = [(nm(n), size, off, stored, sha, codec) for n, size, off, stored, sha, codec in files]
    o_pool = o_kids + 4 * len(kids)
    toc_len = o_pool + len(pool); blob_off = (0x80 + toc_len + 15) & ~15
    for (no, nl), size, off, stored, sha, codec in frecs: recs += nup.FILE.pack(no, nl, size, blob_off + off if size else 0, stored, sha, codec, 0, 0, bytes(12))
    toc = bytearray(nup.TOC.pack(nup.TOC_MAGIC, len(pkgs), nd, len(files), o_pool, len(pool), 0))
    for tid, root, exe, rom, ver, kind in pkgs: toc += nup.PKG.pack(tid, root, exe, rom, ver, kind, 0, 0, 0, 0, 0, bytes(20))
    toc += recs + struct.pack(f'<{len(kids)}I', *kids) + pool
    body = bytes(toc) + bytes(blob_off - 0x80 - len(toc)) + bytes(blob)
    sb = nup.SB.pack(nup.MAGIC, 0x80, 1, 0x80, len(toc), hashlib.sha256(toc).digest(), blob_off, 0x80 + len(body), len(pkgs), 0, bytes(16), bytes(32))
    return sb + body


def seeds():
    text = b'a text file that zstd shrinks well ' * 40
    same = bytes(range(256)) * 3
    exefs = {'main': b'NSO0' + bytes(60), 'main.npdm': b'META' + bytes(28)}
    base = {'exefs': exefs, 'romfs': {'a.txt': ('z', text), 'Empty': {}, 'zero': b'', 'Data': {'same.bin': same, 'raw.bin': b'raw bytes'}}}
    update = {'exefs': exefs, 'romfs': {'a.txt': ('z', text + b'v2'), 'Data': {'same.bin': same, 'new.bin': b'only in the update'}}}
    return {'raw': write([(TID, nup.BASE, 0, {'romfs': {'f': b'abcd'}})]),
            'zstd': write([(TID, nup.BASE, 0, {'exefs': exefs, 'romfs': {'big.txt': ('z', text * 4)}})]),
            'base_update': write([(TID, nup.BASE, 0, base), (TID, nup.UPDATE, 0x40000, update)]),
            'addon_program': write([(TID, nup.BASE, 0, base), (TID + 0x1001, nup.ADDON, 0, {'romfs': {'dlc.bin': ('z', text[:300])}}),
                                    (TID + 1, nup.BASE, 0, {'exefs': exefs, 'romfs': {'p1': b'program one'}})])}


def fixed(data):
    """The input with its superblock's file size and TOC SHA-256 written again (when the TOC lies inside it), so the checks after the hash see the mutation"""
    d = bytearray(data)
    if len(d) >= nup.SB.size and d[:4] == nup.MAGIC:
        toc_off, toc_size = struct.unpack_from('<QQ', d, 8)
        struct.pack_into('<Q', d, 0x40, len(d))
        if toc_off + toc_size <= len(d): d[0x18:0x38] = hashlib.sha256(d[toc_off:toc_off + toc_size]).digest()
    return bytes(d)


_file = fuzzlib.InputFile('game.nup')


def check(data):
    p = _file.write(fixed(data))
    try:
        n = nup.Nup(p)
        limit, walked = (n.nd + 2) * len(n.packages) + 16, 0   # each package's directories once, and the container's own folders
        for rel, ds, fs in n.walk(''):
            walked += 1
            if walked > limit: raise fuzzlib.broken('nup.py:Nup', f'the walk passes {walked} directories of {n.nd} in {len(n.packages)} packages')
            for f in fs:
                k = n.find(f'{rel}/{f}' if rel else f)
                n.read(k); n.verify(k)
    except nup.Error: return   # the declared rejection


if __name__ == '__main__':
    sys.exit(fuzzlib.main(HARNESS, check, seeds))
