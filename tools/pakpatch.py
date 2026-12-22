#!/usr/bin/env python3
"""Append modified entries to a UE4 v11 pak and rewrite its indices.

Keeps every original data blob untouched. Modified files are appended
uncompressed at the end of the data region; their FPakEntry records in the
primary index are rewritten in place (same record length, so directory and
path-hash index offsets stay identical). Primary index, path-hash index
descriptor, directory index location and footer hash/offset are updated.
"""
import hashlib
import os
import struct
import sys
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from pakoodle import Pak


def parse_primary(ix):
    q = 0

    def fstr(q):
        l = struct.unpack_from('<i', ix, q)[0]
        q += 4
        if l < 0:
            s = ix[q:q - 2 * l].decode('utf-16le')[:-1]
            q += -2 * l
        else:
            s = ix[q:q + l - 1].decode()
            q += l
        return s, q

    mount, q = fstr(q)
    num = struct.unpack_from('<I', ix, q)[0]; q += 4
    seed = struct.unpack_from('<q', ix, q)[0]; q += 8
    flag = struct.unpack_from('<I', ix, q)[0]; q += 4
    ph_off_pos = q
    ph_off, ph_size = struct.unpack_from('<qq', ix, q); q += 16
    ph_hash_pos = q
    ph_hash = ix[q:q + 20]; q += 20
    assert struct.unpack_from('<I', ix, q)[0] == 1
    q += 4
    fdo_pos = q
    fdo, fds = struct.unpack_from('<qq', ix, q); q += 16
    dir_hash = ix[q:q + 20]; q += 20
    enc_len = struct.unpack_from('<I', ix, q)[0]; q += 4
    enc_start = q
    return {
        'mount': mount, 'num': num, 'seed': seed, 'flag': flag,
        'ph_off_pos': ph_off_pos, 'ph_off': ph_off, 'ph_size': ph_size,
        'ph_hash': ph_hash, 'fdo_pos': fdo_pos, 'fdo': fdo, 'fds': fds,
        'dir_hash': dir_hash, 'enc_len': enc_len, 'enc_start': enc_start,
    }


def parse_directory(fd):
    q = 0

    def fstr(q):
        l = struct.unpack_from('<i', fd, q)[0]
        q += 4
        if l < 0:
            s = fd[q:q - 2 * l].decode('utf-16le')[:-1]
            q += -2 * l
        else:
            s = fd[q:q + l - 1].decode()
            q += l
        return s, q

    nd = struct.unpack_from('<i', fd, q)[0]; q += 4
    files = []
    for _ in range(nd):
        d, q = fstr(q)
        nf = struct.unpack_from('<i', fd, q)[0]; q += 4
        for _ in range(nf):
            nm, q = fstr(q)
            eo = struct.unpack_from('<i', fd, q)[0]; q += 4
            files.append((d + nm, eo))
    assert q == len(fd)
    return files


def read_fstr_field(ix, q):
    l = struct.unpack_from('<i', ix, q)[0]
    q += 4
    if l < 0:
        s = ix[q:q - 2 * l].decode('utf-16le')[:-1]
        q += -2 * l
    else:
        s = ix[q:q + l - 1].decode()
        q += l
    return s, q


def parse_enc_record(enc, eo, rec_len):
    """Return dict with fields of a serialized FPakEntry (index form)."""
    o = eo
    v = struct.unpack_from('<I', enc, o)[0]; o += 4
    rec = {'v': v}
    if (v & 0x3f) == 0x3f:
        rec['extra'] = struct.unpack_from('<I', enc, o)[0]; o += 4
    cm = (v >> 23) & 0x3f
    rec['cm'] = cm
    if v >> 31:
        rec['off'] = struct.unpack_from('<I', enc, o)[0]; o += 4
    else:
        rec['off'] = struct.unpack_from('<Q', enc, o)[0]; o += 8
    if v & (1 << 30):
        rec['us'] = struct.unpack_from('<I', enc, o)[0]; o += 4
    else:
        rec['us'] = struct.unpack_from('<Q', enc, o)[0]; o += 8
    if cm:
        if v & (1 << 29):
            rec['sz'] = struct.unpack_from('<I', enc, o)[0]; o += 4
        else:
            rec['sz'] = struct.unpack_from('<Q', enc, o)[0]; o += 8
    rec['hdr_used'] = o - eo
    rec['rec_len'] = rec_len
    return rec


def make_uncompressed_record(orig_rec, rec_len, new_off, data_len):
    v = orig_rec['v']
    # clear compression method bits and the "has compressed size" flag
    v &= ~(((1 << 6) - 1) << 23)
    v &= ~(1 << 29)
    out = bytearray()
    out += struct.pack('<I', v)
    if (v & 0x3f) == 0x3f:
        out += struct.pack('<I', orig_rec.get('extra', 0))
    if v >> 31:
        out += struct.pack('<I', new_off & 0xffffffff)
    else:
        out += struct.pack('<Q', new_off)
    if v & (1 << 30):
        out += struct.pack('<I', data_len & 0xffffffff)
    else:
        out += struct.pack('<Q', data_len)
    if len(out) > rec_len:
        raise ValueError(f'new enc record ({len(out)}) larger than original ({rec_len})')
    out += b'\x00' * (rec_len - len(out))
    return bytes(out)


def make_inline_entry(data):
    n = len(data)
    hdr = bytearray()
    hdr += b'\x00' * 8
    hdr += struct.pack('<q', n)          # on-disk size (uncompressed)
    hdr += struct.pack('<q', n)          # uncompressed size
    hdr += struct.pack('<I', 0)          # compression method: none
    hdr += hashlib.sha1(data).digest()   # hash of on-disk payload
    hdr += b'\x00'                       # flags
    hdr += struct.pack('<I', 0)          # compression block size
    assert len(hdr) == 53
    return bytes(hdr) + data


def make_zlib_record(orig_rec, rec_len, new_off, data, orig_v, extra):
    # split into blocks matching original block table size
    v = (orig_v & ~(((1 << 6) - 1) << 23)) | (2 << 23)  # compression method index 2 = Zlib
    bc = (orig_v >> 6) & 0xffff
    if bc <= 1:
        blocks = [data]
    else:
        bs = extra if extra else 0x40000
        blocks = [data[i:i + bs] for i in range(0, len(data), bs)]
        if len(blocks) != bc:
            # keep record length by adjusting block count bits if possible
            bc = len(blocks)
            v = (v & ~(0xffff << 6)) | (bc << 6)
    comp = [zlib.compress(b, 9) for b in blocks]
    payload = b''.join(comp)
    sz = len(payload)
    # enc record
    out = bytearray()
    out += struct.pack('<I', v)
    if (v & 0x3f) == 0x3f:
        out += struct.pack('<I', extra)
    if v >> 31:
        out += struct.pack('<I', new_off & 0xffffffff)
    else:
        out += struct.pack('<Q', new_off)
    if v & (1 << 30):
        out += struct.pack('<I', len(data) & 0xffffffff)
    else:
        out += struct.pack('<Q', len(data))
    if v & (1 << 29):
        out += struct.pack('<I', sz & 0xffffffff)
    else:
        out += struct.pack('<Q', sz)
    if bc > 1:
        for c in comp:
            out += struct.pack('<I', len(c))
    if len(out) > rec_len:
        raise ValueError(f'zlib enc record ({len(out)}) > original ({rec_len})')
    out += b'\x00' * (rec_len - len(out))
    # inline blob
    nblocks = len(comp)
    hdr_len = 48 + 4 + 16 * nblocks + 1 + 4
    hdr = bytearray()
    hdr += b'\x00' * 8
    hdr += struct.pack('<q', sz)
    hdr += struct.pack('<q', len(data))
    hdr += struct.pack('<I', 2)  # Zlib
    hdr += hashlib.sha1(payload).digest()
    hdr += struct.pack('<I', nblocks)
    start = hdr_len
    for c in comp:
        end = start + len(c)
        hdr += struct.pack('<qq', start, end)
        start = end
    hdr += b'\x00'
    block_size_field = extra if (extra and bc > 1) else len(data)
    hdr += struct.pack('<I', block_size_field)
    assert len(hdr) == hdr_len, (len(hdr), hdr_len)
    return bytes(out), bytes(hdr) + payload


def patch_pak(base_path, changes, out_path):
    """changes: dict relpath (e.g. 'WASABI/Content/...') -> bytes."""
    with open(base_path, 'rb') as f:
        orig = f.read()
    n = len(orig)
    footer = orig[n - 0xcc:]
    magic, ver, ioff, isz = struct.unpack_from('<IiqQ', footer, 0)
    assert magic == 0x5a6f12e1 and ver == 11
    fhash = footer[24:44]
    ix = orig[ioff:ioff + isz]
    assert hashlib.sha1(ix).digest() == fhash
    ph = parse_primary(ix)
    ph_off, ph_size, fdo, fds = ph['ph_off'], ph['ph_size'], ph['fdo'], ph['fds']
    ph_data = orig[ph_off:ph_off + ph_size]
    fd_data = orig[fdo:fdo + fds]
    assert hashlib.sha1(ph_data).digest() == ph['ph_hash']
    assert hashlib.sha1(fd_data).digest() == ph['dir_hash']
    gap_start = fdo + fds
    gap = orig[gap_start:n - 0xcc]
    files = parse_directory(fd_data)
    file_map = {nm: eo for nm, eo in files}
    enc_len = ph['enc_len']
    enc_start = ph['enc_start']
    enc = bytearray(ix[enc_start:enc_start + enc_len])
    tail_ix = ix[enc_start + enc_len:]
    eos = sorted(set(eo for _, eo in files))
    next_eo = {eo: (eos[i + 1] if i + 1 < len(eos) else enc_len) for i, eo in enumerate(eos)}

    # Parse all changed original records first (needed for zlib block layout).
    recs = {}
    for rel, data in changes.items():
        eo = file_map[rel]
        rec_len = next_eo[eo] - eo
        rec = parse_enc_record(enc, eo, rec_len)
        recs[rel] = (eo, rec_len, rec)
    # Build new data region: original prefix + appended inline entries.
    prefix = bytearray(orig[:ioff])
    new_offsets = {}
    new_records = {}
    for rel, data in changes.items():
        eo, rec_len, rec = recs[rel]
        if rec['cm'] != 0 and (rec['v'] & 0x3f) == 0x3f:
            extra = rec.get('extra', 0)
            newrec, blob = make_zlib_record(rec, rec_len, len(prefix), data, rec['v'], extra)
        else:
            blob = make_inline_entry(data)
            newrec = make_uncompressed_record(rec, rec_len, len(prefix), len(data))
        off = len(prefix)
        # fix record offset to actual blob start (we passed len(prefix))
        prefix += blob
        new_offsets[rel] = off
        new_records[rel] = newrec
    new_index_off = len(prefix)

    for rel, newrec in new_records.items():
        eo, rec_len, _ = recs[rel]
        enc[eo:eo + rec_len] = newrec

    new_ix = bytearray(ix)
    new_ix[enc_start:enc_start + enc_len] = enc
    new_ph_off = new_index_off + isz
    new_fdo = new_ph_off + ph_size
    struct.pack_into('<q', new_ix, ph['ph_off_pos'], new_ph_off)
    struct.pack_into('<q', new_ix, ph['fdo_pos'], new_fdo)
    new_ix = bytes(new_ix)
    new_fhash = hashlib.sha1(new_ix).digest()
    new_footer = bytearray(footer)
    struct.pack_into('<q', new_footer, 8, new_index_off)
    struct.pack_into('<Q', new_footer, 16, isz)
    new_footer[24:44] = new_fhash

    out = bytearray()
    out += prefix
    out += new_ix
    out += ph_data
    out += fd_data
    out += gap
    out += new_footer
    with open(out_path, 'wb') as f:
        f.write(out)
    return {
        'changes': len(changes), 'old_size': n, 'new_size': len(out),
        'index_off': new_index_off, 'blob_offsets': new_offsets,
    }


def main():
    if len(sys.argv) < 4:
        sys.exit('usage: pakpatch.py <base.pak> <changes_dir> <out.pak>')
    base, cdir, out = sys.argv[1:4]
    changes = {}
    for root, _, names in os.walk(cdir):
        for nm in names:
            p = os.path.join(root, nm)
            rel = os.path.relpath(p, cdir).replace(os.sep, '/')
            changes[rel] = open(p, 'rb').read()
    res = patch_pak(base, changes, out)
    print(res)


if __name__ == '__main__':
    main()
