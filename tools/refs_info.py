"""Print a .refs sidecar's header and placements: python refs_info.py <file.refs>"""
import struct
import sys

data = open(sys.argv[1], 'rb').read()
version, = struct.unpack_from('<I', data, 8)


def record(pos):
    name_len, = struct.unpack_from('<I', data, pos)
    name = data[pos + 4:pos + 4 + name_len * 2].decode('utf-16-le')
    n, = struct.unpack_from('<Q', data, pos + 4 + name_len * 2)
    return name, n, pos + 12 + name_len * 2 + n


if version >= 3:
    table, table_size = struct.unpack_from('<QQ', data, 16)
    w, h, count = struct.unpack_from('<iiI', data, table)
    print(f'v{version} count={count} doc={w}x{h} file={len(data)} table_at={table}')
    row = 64 if version >= 4 else 32
    for i in range(count):
        x, y, scale, rec = struct.unpack_from('<dddQ', data, table + 12 + i * row)
        name, n, _ = record(rec)
        extra = ''
        if version >= 4:
            rot, cl, ct, cr, cb, flags, opacity = struct.unpack_from('<diiiiII', data, table + 12 + i * row + 32)
            extra = f' rot {rot:.1f} crop {cl},{ct},{cr},{cb} flags {flags} opacity {opacity}'
        print(f'  {x:.1f},{y:.1f} scale {scale:.3f} {name} ({n} bytes @{rec}){extra}')
else:
    count, = struct.unpack_from('<I', data, 12)
    pos = 16
    size = (0, 0)
    if version >= 2:
        size = struct.unpack_from('<ii', data, pos)
        pos += 8
    print(f'v{version} count={count} doc={size[0]}x{size[1]}')
    for _ in range(count):
        x, y, scale = struct.unpack_from('<ddd', data, pos)
        name, n, pos = record(pos + 24)
        print(f'  {x:.1f},{y:.1f} scale {scale:.3f} {name} ({n} bytes)')
