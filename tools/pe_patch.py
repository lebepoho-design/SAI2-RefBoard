"""Minimal PE32+ patching shared by the test-copy builder and the installer (standard library only)."""
import struct


def align(n, a):
    return (n + a - 1) // a * a


class Image:
    def __init__(self, data):
        self.b = bytearray(data)
        self.pe = struct.unpack_from('<I', self.b, 0x3c)[0]
        self.opt = self.pe + 24
        self.optsize = struct.unpack_from('<H', self.b, self.pe + 20)[0]
        self.count = struct.unpack_from('<H', self.b, self.pe + 6)[0]
        self.headers = self.opt + self.optsize
        if struct.unpack_from('<H', self.b, self.opt)[0] != 0x20b:
            raise ValueError('expected PE32+')

    def sections(self):
        out = []
        for i in range(self.count):
            o = self.headers + i * 40
            vs, rva, size, raw = struct.unpack_from('<IIII', self.b, o + 8)
            out.append(dict(header=o, rva=rva, vsize=vs, size=size, raw=raw))
        return out

    def offset(self, rva):
        for s in self.sections():
            if s['rva'] <= rva < s['rva'] + s['size']:
                return s['raw'] + rva - s['rva']
        raise ValueError(f'rva {rva:#x} not file-backed')

    def directory(self, i):
        return struct.unpack_from('<II', self.b, self.opt + 112 + i * 8)

    def replace_utf16(self, rva, expected, replacement):
        old = expected.encode('utf-16le') + b'\0\0'
        new = replacement.encode('utf-16le') + b'\0\0'
        off = self.offset(rva)
        if self.b[off:off + len(old)] != old:
            raise ValueError(f'unexpected bytes at {rva:#x}')
        if len(new) > len(old):
            raise ValueError(f'replacement too long at {rva:#x}')
        self.b[off:off + len(old)] = new.ljust(len(old), b'\0')

    def add_import(self, dll, export):
        filealign = struct.unpack_from('<I', self.b, self.opt + 36)[0]
        sectalign = struct.unpack_from('<I', self.b, self.opt + 32)[0]
        secs = self.sections()
        first_raw = min(s['raw'] for s in secs if s['raw'])
        room = self.headers + (self.count + 1) * 40 <= first_raw
        # Copy the existing import descriptors and append ours.
        imp_rva, _ = self.directory(1)
        off = self.offset(imp_rva)
        descriptors = bytearray()
        while any(self.b[off:off + 20]):
            descriptors += self.b[off:off + 20]
            off += 20
        last = max(secs, key=lambda s: s['rva'])
        if room:
            rva = align(max(s['rva'] + max(s['vsize'], s['size']) for s in secs), sectalign)
            raw = align(len(self.b), filealign)
        else:
            # No room for a header (the 2024 builds): grow the last section instead. Only over
            # bytes the file really has, and only when nothing follows them.
            if last['vsize'] > last['size'] or last['raw'] + last['size'] != len(self.b) or len(self.b) % filealign:
                raise ValueError('no room for another section header')
            rva = last['rva'] + last['size']
            raw = last['raw'] + last['size']
        content = bytearray()

        def put(value, a=1):
            content.extend(bytes((-len(content)) % a))
            pos = len(content)
            content.extend(value)
            return pos

        table = put(descriptors + bytes(40), 8)
        name = put(dll.encode('ascii') + b'\0')
        hint = put(b'\0\0' + export.encode('ascii') + b'\0', 2)
        ilt = put(struct.pack('<QQ', rva + hint, 0), 8)
        iat = put(struct.pack('<QQ', rva + hint, 0), 8)
        struct.pack_into('<IIIII', content, table + len(descriptors),
                         rva + ilt, 0, 0, rva + name, rva + iat)
        size = align(len(content), filealign)
        if room:
            header = struct.pack('<8sIIIIIIHHI', b'.rbimp', len(content), rva, size, raw,
                                 0, 0, 0, 0, 0xc0000040)
            self.b[self.headers + self.count * 40:self.headers + (self.count + 1) * 40] = header
            self.count += 1
            struct.pack_into('<H', self.b, self.pe + 6, self.count)
        else:
            flags = struct.unpack_from('<I', self.b, last['header'] + 36)[0]
            struct.pack_into('<II', self.b, last['header'] + 8, last['size'] + len(content), last['rva'])
            struct.pack_into('<I', self.b, last['header'] + 16, last['size'] + size)
            struct.pack_into('<I', self.b, last['header'] + 36, flags | 0x80000000)  # the loader writes the IAT
            inited = struct.unpack_from('<I', self.b, self.opt + 8)[0]
            struct.pack_into('<I', self.b, self.opt + 8, inited + size)
        struct.pack_into('<I', self.b, self.opt + 56, align(rva + size, sectalign))
        struct.pack_into('<I', self.b, self.opt + 64, 0)  # checksum
        struct.pack_into('<II', self.b, self.opt + 112 + 8, rva + table, len(descriptors) + 40)
        struct.pack_into('<II', self.b, self.opt + 112 + 11 * 8, 0, 0)  # bound imports
        self.b.extend(bytes(raw - len(self.b)))
        self.b.extend(content)
        self.b.extend(bytes(size - len(content)))

    def imports(self, dll):
        """Whether the import table names this DLL."""
        off = self.offset(self.directory(1)[0])
        while any(self.b[off:off + 20]):
            name = self.offset(struct.unpack_from('<I', self.b, off + 12)[0])
            if bytes(self.b[name:self.b.index(0, name)]).decode('ascii', 'replace').lower() == dll.lower():
                return True
            off += 20
        return False

    def exports(self, name):
        """Whether the export table has this name."""
        rva, size = self.directory(0)
        if not rva:
            return False
        o = self.offset(rva)
        count = struct.unpack_from('<I', self.b, o + 24)[0]   # NumberOfNames
        names = struct.unpack_from('<I', self.b, o + 32)[0]   # AddressOfNames
        table = self.offset(names)
        for i in range(count):
            n = self.offset(struct.unpack_from('<I', self.b, table + 4 * i)[0])
            if bytes(self.b[n:self.b.index(0, n)]) == name.encode('ascii'):
                return True
        return False

    def section_names(self):
        return [self.b[s['header']:s['header'] + 8].rstrip(b'\0').decode('ascii', 'replace') for s in self.sections()]
