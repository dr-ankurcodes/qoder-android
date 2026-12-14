#!/usr/bin/env python3
"""patch-loader.py - apply the three byte patches to the Alpine musl ld.so
(arm64, musl 1.2.5) used by qodercli-for-Android.

Usage:  python3 patch-loader.py <input ld-musl-aarch64.so.1> [output] [--port N]

Patches (all length-preserving, in place):
  1. "/etc/resolv.conf\\0" -> "/proc/self/fd/3\\0\\0"
     The wrapper opens the real config on fd 3; Android has no /etc/resolv.conf
     and an unprivileged app cannot create one.
  2. DNS port constant 53 -> 5333 in the resolver's two server-address setups:
     `mov wN, #0x35` (0x528006a0 | N) whose next few instructions contain a
     BL to htons().  5333 is used because Android sets
     net.ipv4.ip_unprivileged_port_start=1024 (binding port 53 needs root).
  3. "LD_PRELOAD\\0" -> "XD_PRELOAD\\0"
     Termux exports LD_PRELOAD=libtermux-exec*.so (a Bionic lib). musl must not
     try to load it (relocation errors); the real env var name is left intact
     so child processes keep their Termux exec interceptor.

The script locates everything structurally (dynsym for htons, BL targets,
string search), so it also works if offsets shift in another musl build.
Exit code != 0 if any patch site is missing/ambiguous.
"""
import struct, sys

def find_load_segments(data):
    e_phoff = struct.unpack_from('<Q', data, 0x20)[0]
    e_phent = struct.unpack_from('<H', data, 0x36)[0]
    e_phnum = struct.unpack_from('<H', data, 0x38)[0]
    loads = []
    for i in range(e_phnum):
        off = e_phoff + i * e_phent
        p_type = struct.unpack_from('<I', data, off)[0]
        if p_type == 1:  # PT_LOAD
            p_offset, p_vaddr, _, p_filesz, p_memsz, p_flags, p_align = \
                struct.unpack_from('<QQQQQQQ', data, off + 8)
            loads.append((p_offset, p_vaddr, p_filesz))
    return loads

def vaddr_to_off(loads, vaddr):
    for off, va, sz in loads:
        if va <= vaddr < va + sz:
            return vaddr - va + off
    return None

def dynsym_value(data, loads, want):
    """Look up a dynamic symbol value (vaddr) via section headers."""
    e_shoff = struct.unpack_from('<Q', data, 0x28)[0]
    e_shent = struct.unpack_from('<H', data, 0x3A)[0]
    e_shnum = struct.unpack_from('<H', data, 0x3C)[0]
    if not e_shoff or not e_shnum:
        return None
    secs = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shent
        sh = struct.unpack_from('<IIQQQQIIQQ', data, off)
        secs.append(sh)  # type, flags, addr, offset, size, link, info, align, entsize
    for sh in secs:
        if sh[1] == 11:  # SHT_DYNSYM (sh_type)
            symoff, symsize, link, entsize = sh[4], sh[5], sh[6], (sh[9] or 24)
            strtab = secs[link]
            stroff, strsize = strtab[4], strtab[5]
            for p in range(0, symsize // entsize):
                so = symoff + p * entsize
                st_name = struct.unpack_from('<I', data, so)[0]
                if st_name == 0 or st_name >= strsize:
                    continue
                end = data.find(b'\0', stroff + st_name)
                name = bytes(data[stroff + st_name:end])
                if name == want.encode():
                    return struct.unpack_from('<Q', data, so + 8)[0]  # st_value
    return None

def main():
    args = [a for a in sys.argv[1:]]
    port = 5333
    if '--port' in args:
        i = args.index('--port')
        port = int(args[i + 1])
        del args[i:i + 2]
    if not args:
        sys.exit(__doc__)
    src_path = args[0]
    dst_path = args[1] if len(args) > 1 else src_path
    data = bytearray(open(src_path, 'rb').read())
    if data[:4] != b'\x7fELF' or data[4] != 2 or struct.unpack_from('<H', data, 0x12)[0] != 183:
        sys.exit('not an ELF64 aarch64 file')
    loads = find_load_segments(data)
    patched = {}

    # 1) resolv.conf path
    needle = b'/etc/resolv.conf\x00'
    hits = []
    i = data.find(needle)
    while i != -1:
        hits.append(i)
        i = data.find(needle, i + 1)
    if len(hits) != 1:
        sys.exit(f'expected exactly 1 "{needle}" occurrence, found {len(hits)}')
    new = b'/proc/self/fd/3' + b'\0' * (len(needle) - len(b'/proc/self/fd/3'))
    data[hits[0]:hits[0] + len(needle)] = new
    patched['resolv.conf path'] = f'offset {hits[0]:#x}'

    # 2) DNS port (mov wN, #0x35 followed by BL to htons)
    htons_va = dynsym_value(data, loads, 'htons')
    if htons_va is None:
        sys.exit('htons symbol not found in .dynsym')
    port_sites = []
    for off in range(0, len(data) - 4, 4):
        w = struct.unpack_from('<I', data, off)[0]
        if (w & 0xFFFFFFE0) == 0x528006A0:          # mov wN, #0x35
            for k in range(1, 6):                    # look ahead for BL htons
                noff = off + 4 * k
                if noff + 4 > len(data):
                    break
                nw = struct.unpack_from('<I', data, noff)[0]
                if (nw & 0xFC000000) == 0x94000000:  # BL imm26
                    imm = nw & 0x03FFFFFF
                    if imm & 0x02000000:
                        imm -= 0x04000000
                    target = (noff + imm * 4)           # BL is PC-relative to itself
                    if target == htons_va:
                        port_sites.append(off)
                        break
    if len(port_sites) != 2:
        sys.exit(f'expected 2 htons(53) call sites, found {len(port_sites)} '
                 f'({[hex(x) for x in port_sites]}); adjust manually')
    new_insn = 0x52800000 | ((port & 0xFFFF) << 5)   # mov wN, #port
    for off in port_sites:
        w = struct.unpack_from('<I', data, off)[0]
        struct.pack_into('<I', data, off, new_insn | (w & 0x1F))
    patched['dns port'] = f'{port} at {[hex(x) for x in port_sites]}'

    # 3) LD_PRELOAD env name
    needle = b'LD_PRELOAD\x00'
    hits = []
    i = data.find(needle)
    while i != -1:
        hits.append(i)
        i = data.find(needle, i + 1)
    if len(hits) != 1:
        sys.exit(f'expected exactly 1 "{needle}" occurrence, found {len(hits)}')
    data[hits[0]:hits[0] + len(needle)] = b'XD_PRELOAD\x00'
    patched['LD_PRELOAD alias'] = f'offset {hits[0]:#x}'

    open(dst_path, 'wb').write(data)
    print('patched:', src_path, '->', dst_path)
    for k, v in patched.items():
        print(f'  {k}: {v}')

if __name__ == '__main__':
    main()
