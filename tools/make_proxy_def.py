"""Write src/userenv.def: every export of the system userenv.dll, by the same ordinal, forwarded
to the one in System32. The plugin is installed as userenv.dll beside sai2.exe, which imports it,
so Windows loads it from there instead of patching sai2.exe.

    python tools/make_proxy_def.py C:\\Windows\\System32\\userenv.dll

A name another Windows build lacks costs nothing: forwarders are resolved only when used.
"""
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from pe_patch import Image  # noqa: E402

TARGET = 'C:\\\\Windows\\\\System32\\\\userenv'


def exports(path):
    img = Image(Path(path).read_bytes())
    rva, _ = img.directory(0)
    o = img.offset(rva)
    base, count, names, funcs, name_rvas, ords = struct.unpack_from('<IIIIII', img.b, o + 16)
    by_index = {}
    for i in range(names):
        n = img.offset(struct.unpack_from('<I', img.b, img.offset(name_rvas) + 4 * i)[0])
        idx = struct.unpack_from('<H', img.b, img.offset(ords) + 2 * i)[0]
        by_index[idx] = bytes(img.b[n:img.b.index(0, n)]).decode('ascii')
    for idx in range(count):
        if struct.unpack_from('<I', img.b, img.offset(funcs) + 4 * idx)[0]:
            yield base + idx, by_index.get(idx)


def main():
    lines = ['LIBRARY userenv', 'EXPORTS', '    rb_anchor']
    for ordinal, name in exports(sys.argv[1]):
        if name:
            lines.append(f'    {name} = "{TARGET}.{name}" @{ordinal}')
        else:
            lines.append(f'    __ord{ordinal} = "{TARGET}.#{ordinal}" @{ordinal} NONAME')
    Path(__file__).resolve().parents[1].joinpath('src', 'userenv.def').write_text('\n'.join(lines) + '\n', encoding='ascii')
    print(len(lines) - 3, 'forwarded')


if __name__ == '__main__':
    main()
