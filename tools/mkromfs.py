#!/usr/bin/env python3
"""Minimal pure-Python romfs image builder (genromfs replacement).

Supports directories, regular files, symlinks, hardlinks, and device nodes
encoded with the PicoLinux `@name,c,major,minor` convention.
"""
import os, stat, struct, sys

def pad16(b):
    r = len(b) & 15
    return b + (b'\x00' * (16 - r) if r else b'')

def csum(hdr):
    vals = struct.unpack('>' + 'I' * (len(hdr) // 4), hdr)
    return (-sum(vals)) & 0xffffffff

def make_cstr(s):
    return pad16(s.encode('ascii') + b'\x00')

def build_romfs(root_dir, volume='i2163linux', align=32):
    buf = bytearray()
    # Placeholder header: "-rom1fs-", size, checksum, volume
    vol_b = make_cstr(volume)
    hdr_len = 16 + len(vol_b)
    buf.extend(b'\x00' * hdr_len)

    # Track hardlinks: (st_dev, st_ino) -> file offset
    seen = {}

    def emit_dir(path, self_dir_off, parent_dir_off, is_root=False):
        entries = sorted(os.listdir(path))
        # Ensure "." and ".." first, then actual entries
        items = [('.', path, 'dot'), ('..', path, 'dotdot')]
        for name in entries:
            full = os.path.join(path, name)
            items.append((name, full, 'real'))

        prev_hdr_off = None
        first_off = len(buf)
        for name, full, kind in items:
            exec_bit = 0
            spec = 0
            ftype = 0
            payload = b''
            is_reg_new = False
            reg_key = None

            if kind == 'dot':
                if is_root:
                    # Root header (0x20) must be ROMFH_DIR so romfs_iget(sb, 0x20)
                    # returns "/" instead of looping on a self-referencing hardlink.
                    ftype = 1
                    exec_bit = 8
                    spec = first_off
                else:
                    ftype = 0  # hardlink to this directory's own entry header
                    spec = self_dir_off
                disp = '.'
            elif kind == 'dotdot':
                ftype = 0  # hardlink to parent directory's entry header
                spec = parent_dir_off
                disp = '..'
            elif name.startswith('@') and ',' in name:
                # PicoLinux device node marker: @name,c,major,minor
                parts = name[1:].split(',')
                if len(parts) != 4 or parts[1] not in ('c', 'b'):
                    continue
                disp = parts[0]
                ftype = 5 if parts[1] == 'c' else 4
                maj, minr = int(parts[2]), int(parts[3])
                spec = (maj << 16) | minr
            else:
                disp = name
                st = os.lstat(full)
                if stat.S_ISLNK(st.st_mode):
                    ftype = 3
                    payload = os.readlink(full).encode('ascii')
                elif stat.S_ISDIR(st.st_mode):
                    ftype = 1
                    exec_bit = 8
                elif stat.S_ISREG(st.st_mode):
                    reg_key = (st.st_dev, st.st_ino)
                    if reg_key in seen:
                        ftype = 0  # hardlink
                        spec = seen[reg_key]
                    else:
                        is_reg_new = True
                        ftype = 2
                        exec_bit = 8 if (st.st_mode & 0o111) else 0
                        with open(full, 'rb') as rf:
                            payload = rf.read()
                        spec = 0
                else:
                    continue

            # Align to 16 bytes and link previous entry only after accepting this entry.
            while len(buf) & 15:
                buf.append(0)
            off = len(buf)
            if prev_hdr_off is not None:
                old_next, = struct.unpack_from('>I', buf, prev_hdr_off)
                struct.pack_into('>I', buf, prev_hdr_off, (old_next & 0x0f) | off)
            prev_hdr_off = off
            if is_reg_new:
                seen[reg_key] = off

            name_b = make_cstr(disp)
            # For regular files we might align payload, keep simple (16B aligned)
            fsize = len(payload) if ftype in (2, 3) else 0
            next_word = ftype | exec_bit
            hdr = struct.pack('>4I', next_word, spec, fsize, 0) + name_b
            if ftype in (2, 3):
                # Pad payload to 16 bytes on disk, keep exact fsize in header
                pad_payload = pad16(payload)
            else:
                pad_payload = payload

            # Write header placeholder
            buf.extend(hdr)
            if ftype == 1:
                if kind == 'dot':
                    # Root "." stays a directory header pointing to itself (0x20).
                    buf.extend(pad_payload)
                else:
                    # Recurse for directory contents
                    child_off = len(buf)
                    emit_dir(full, off, self_dir_off)
                    struct.pack_into('>I', buf, off + 4, child_off)
            else:
                buf.extend(pad_payload)

            # Update header checksum (covers header + filename, up to first 512B)
            h_end = off + min(512, 16 + len(name_b))
            cs = csum(bytes(buf[off:h_end]))
            struct.pack_into('>I', buf, off + 12, cs)

        return first_off

    emit_dir(root_dir, hdr_len, hdr_len, is_root=True)
    total = len(buf)

    # Recompute every per-entry checksum after all next/child_off links are finalized.
    def fix_csums(start_off):
        off = start_off
        while off:
            nxt, spec, fsize, _ = struct.unpack_from('>4I', buf, off)
            end = buf.index(b'\x00', off + 16)
            h_end = ((end + 1) + 15) & ~15
            struct.pack_into('>I', buf, off + 12, 0)
            cs = csum(bytes(buf[off:off + min(512, h_end - off)]))
            struct.pack_into('>I', buf, off + 12, cs)
            ft = nxt & 7
            if ft == 1:
                disp = buf[off + 16:end]
                if disp not in (b'.', b'..'):
                    fix_csums(spec & ~15)
            off = nxt & ~15

    fix_csums(hdr_len)
    struct.pack_into('>8sII', buf, 0, b'-rom1fs-', total, 0)
    buf[16:hdr_len] = vol_b
    cs = csum(bytes(buf[:min(512, total)]))
    struct.pack_into('>I', buf, 12, cs)
    # Pad image to 1024-byte boundary for MTD
    while len(buf) & 1023:
        buf.append(0)
    return bytes(buf)

if __name__ == '__main__':
    root, out = sys.argv[1], sys.argv[2]
    vol = sys.argv[3] if len(sys.argv) > 3 else 'i2163linux'
    img = build_romfs(root, vol)
    with open(out, 'wb') as f:
        f.write(img)
    print(f'mkromfs: {out} ({len(img)} bytes)')
