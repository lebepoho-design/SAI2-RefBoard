"""SAI2 参考图板 安装 / 卸载 / 状态。

    python install.py install   [--sai-dir 目录]
    python install.py uninstall [--sai-dir 目录]
    python install.py status    [--sai-dir 目录]
    尚未实机验证的版本需要再加 --allow-unverified

支持 PaintTool SAI Ver.2（64 位）2026.07.29 / 2026.09.25 / 2026.10.11 / 2026.10.19
（含官方原版及常见汉化/修改版）。
插件是放在 sai2.exe 旁边的 userenv.dll：sai2.exe 本来就导入 userenv.dll，Windows 先找
程序目录，于是加载插件；插件把这个系统 DLL 的全部函数转给 System32 里的原件。
sai2.exe 不做任何修改，卸载就是删除这个文件。
0.4.7 及更早的版本改过 sai2.exe（导入 refboard.dll）：安装时先用它的备份还原，再换成新方式。
已保存的参考图资料库（及旧版 *.refs 文件）不会被删除。
"""
import argparse
import ctypes
import ctypes.wintypes as wt
import hashlib
import json
import os
import re
import struct
import sys
import time
from collections import deque
from pathlib import Path

HERE = Path(__file__).resolve().parent
for _p in (HERE, HERE.parent / 'tools'):
    if _p.is_dir() and str(_p) not in sys.path:
        sys.path.insert(0, str(_p))
try:
    from pe_patch import Image  # noqa: E402
except ImportError:
    Image = None

VERSION = '0.6.2'
# Original sai2.exe -> (version, verified on a running copy).
SUPPORTED = {
    '3163a7678b3de5908b0970a07b764fba0515fb822f80a84b7d92d6b32ddc3283': ('2026.10.11', True),
    'ad4f7e66075d15de5f8ccf86bf04fb91314195c3ef8f4f581823322a1f763cb4': ('2026.09.25', True),
    'f1cc2c89ddcb30bc0232a2c15d722949e0ee031798c7ef3caddd13f4bf63ee40': ('2026.10.19', True),
    # Official Japanese builds.
    '041ac5954aa66b37df7930248775550bf96c23d24120efc81d97f7e8bafef363': ('2026.07.29 官方', True),
    '502d8ab95fe86af164c4677cce0fff756ba2f2e65f458ef0f3bd8a5200c422a0': ('2026.09.25 官方', True),
    'bf2747e8f14b44fa2473adc7fbbe69728cc131575d79587d0f083edef0435db3': ('2026.10.11 官方', True),
    'dbcc58c6f3fe42139bb5113d917542270af3c03928536ba3acf55276f16423c5': ('2026.10.19 官方', True),
}
DLL = 'userenv.dll'          # the plugin, under the name sai2.exe imports
EXPORT = 'rb_anchor'          # what tells our DLL from another one of that name
LEGACY_DLL = 'refboard.dll'   # 0.4.7 and before: imported by a patched sai2.exe
BACKUP = 'sai2.exe.before-refboard'
RECORD = 'refboard-install.json'
SECTION = '.rbimp'
MAX_SEARCH_DEPTH = 3
SUPPORTED_SUMMARY = '2026.07.29 / 2026.09.25 / 2026.10.11 / 2026.10.19'

# Shared structural code-fingerprint spec (identical to src/sai.cpp and share/install.ps1).
SIG_SAMPLE = bytes.fromhex('40534883ec304c8b5160488b5168b800010000488bd9668541727409488b89c0000000eb07488b89c80000004885c9')
SIG_APPLY_PICK = bytes.fromhex('4883ec28488b51684c8bc1488b4a08488bc148894c243048c1e8303d00400000')
SIG_POST = bytes.fromhex('41b820000000e9f5feffffcccccccccc4533c0e9e8feffff')
SIG_RUN_OP_HEAD = bytes.fromhex('4883ec384c8bc9c7442428000000004889542420')
SIG_RUN_OP_TAIL = bytes.fromhex('4883c438c3')
SIG_WORKER_PROLOG = bytes.fromhex('48895c2410488974241848897c2420554154415541564157')
SIG_MODAL_PROLOG = bytes.fromhex('48895c2408488974241048897c2418')
SIG_SEL_BOUNDS = bytes.fromhex('4889542410534881ec900000004c8d442420ba03000000488bd9e881fdffff84c075094881c4900000005bc3')
SIG_SET_FG_00 = bytes.fromhex('4883ec38f30f1015')
SIG_SET_FG_0C = bytes.fromhex('f30f1005')
SIG_SET_FG_14 = bytes.fromhex('8bc1c1e8108bd1880d')
SIG_SET_FG_27 = bytes.fromhex('0fb6c0c1ea08f30f1144242c')
SIG_HAND_00 = bytes.fromhex('40564883ec2083b90c07000005488bf10f8594000000f20f2c81c8000000448b05')
SIG_HAND_25 = bytes.fromhex('48895c243041b10133d248897c2438f20f2c99d00000002b05')
SIG_HAND_42 = bytes.fromhex('488b49482b1d')
SIG_PAN_VIEW = bytes.fromhex('48895c2408488974241048897c241841544883ec40418bf0448be2488bd94881c150030000e8')
SIG_SET_ROT = bytes.fromhex('4883ec480f104128440fb64910488d44243048894424280fb64111448bc20f294424308b510888442420e821faffff4883c448c3')
SIG_EDIT_MODE_TAIL = bytes.fromhex('ffc883f8017718803d')

CANONICAL_TARGETS = (
    {
        'version': '2026.07.29',
        'sample': 0x1f9e10, 'apply_pick': 0x1ecf30, 'post': 0xb4c0, 'run_op': 0xd8a0,
        'sel_bounds': 0x119250, 'set_fg_rgb': 0x1923a0, 'fg_argb': 0x4717d0, 'cur_tool': 0x48fe30,
        'edit_mode': 0x471180, 'hand_drag': 0x1fad60, 'pan_view': 0x1f5190, 'set_rot': 0xe1d90,
        'press_x': 0x477a28, 'press_y': 0x477a2c, 'ct_off': 0x69, 'edit_mode_site': 0x1fa530,
    },
    {
        'version': '2026.09.25',
        'sample': 0x1fca40, 'apply_pick': 0x1eef10, 'post': 0xb550, 'run_op': 0xdbe0,
        'sel_bounds': 0x11b580, 'set_fg_rgb': 0x194870, 'fg_argb': 0x4786e8, 'cur_tool': 0x496d70,
        'edit_mode': 0x478080, 'hand_drag': 0x1fdac0, 'pan_view': 0x1f83d0, 'set_rot': 0xe3f60,
        'press_x': 0x47e978, 'press_y': 0x47e97c, 'ct_off': 0x6e, 'edit_mode_site': 0x1fd280,
    },
    {
        'version': '2026.10.11',
        'sample': 0x1fde80, 'apply_pick': 0x1f0180, 'post': 0xb8a0, 'run_op': 0xe000,
        'sel_bounds': 0x11b760, 'set_fg_rgb': 0x195000, 'fg_argb': 0x47a818, 'cur_tool': 0x498ef0,
        'edit_mode': 0x47a180, 'hand_drag': 0x1fef00, 'pan_view': 0x1f9800, 'set_rot': 0xe40a0,
        'press_x': 0x480af8, 'press_y': 0x480afc, 'ct_off': 0x6e, 'edit_mode_site': 0x1fe6c0,
    },
    {
        'version': '2026.10.19',
        'sample': 0x1fdb70, 'apply_pick': 0x1efe50, 'post': 0xb890, 'run_op': 0xe020,
        'sel_bounds': 0x11b850, 'set_fg_rgb': 0x195170, 'fg_argb': 0x47a818, 'cur_tool': 0x498ef0,
        'edit_mode': 0x47a180, 'hand_drag': 0x1febf0, 'pan_view': 0x1f9500, 'set_rot': 0xe4130,
        'press_x': 0x480af8, 'press_y': 0x480afc, 'ct_off': 0x6e, 'edit_mode_site': 0x1fe3b0,
    },
)

SAI_UTF16_NEEDLE = 'PaintTool SAI Ver.2'.encode('utf-16le')
DATE_RE = re.compile(r'20\d\d\.\d\d\.\d\d')


class Fail(Exception):
    pass


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def sha256(path):
    return sha256_bytes(Path(path).read_bytes())


def parse_pe_info(data):
    """Parse minimal PE header & sections safely without raising on malformed files."""
    n = len(data)
    if n < 0x40 or data[0:2] != b'MZ':
        return None
    lfanew = struct.unpack_from('<I', data, 0x3c)[0]
    if lfanew == 0 or lfanew + 24 > n:
        return None
    if data[lfanew:lfanew + 4] != b'PE\0\0':
        return None
    machine, num_sec = struct.unpack_from('<HH', data, lfanew + 4)
    opt_size = struct.unpack_from('<H', data, lfanew + 20)[0]
    magic = struct.unpack_from('<H', data, lfanew + 24)[0] if opt_size >= 2 and lfanew + 26 <= n else 0
    is_pe64 = (machine == 0x8664 and magic == 0x020b and opt_size >= 240 and lfanew + 264 <= n)
    is_pe32 = (machine == 0x014c or magic == 0x010b)
    size_of_image = struct.unpack_from('<I', data, lfanew + 24 + 56)[0] if (is_pe64 or (is_pe32 and opt_size >= 60 and lfanew + 84 <= n)) else 0
    table_off = lfanew + 24 + opt_size
    sections = []
    if num_sec >= 1 and table_off + num_sec * 40 <= n:
        for i in range(num_sec):
            o = table_off + i * 40
            raw_name = data[o:o + 8]
            vsize, va, raw_size, raw_ptr = struct.unpack_from('<IIII', data, o + 8)
            chars = struct.unpack_from('<I', data, o + 36)[0]
            sections.append({
                'raw_name': raw_name,
                'name': raw_name.rstrip(b'\0').decode('ascii', 'replace'),
                'vsize': vsize,
                'va': va,
                'raw_size': raw_size,
                'raw_ptr': raw_ptr,
                'chars': chars,
            })
    return {
        'lfanew': lfanew,
        'machine': machine,
        'num_sec': num_sec,
        'opt_size': opt_size,
        'magic': magic,
        'is_pe64': is_pe64,
        'is_pe32': is_pe32,
        'size_of_image': size_of_image,
        'sections': sections,
    }


def _rva_to_off(pe, rva, size=1):
    for s in pe['sections']:
        if s['va'] <= rva and (rva - s['va']) + size <= s['raw_size']:
            return s['raw_ptr'] + (rva - s['va'])
    return None


def _read_cstr(data, off, limit=260):
    if off is None or off < 0 or off >= len(data):
        return None
    end = data.find(b'\0', off, min(len(data), off + limit))
    if end < 0:
        return None
    return data[off:end]


def pe_imports(data, dll_name):
    pe = parse_pe_info(data)
    if not pe or not pe['is_pe64'] or not pe['sections']:
        return False
    imp_rva, _ = struct.unpack_from('<II', data, pe['lfanew'] + 24 + 112 + 8)
    if not imp_rva:
        return False
    off = _rva_to_off(pe, imp_rva, 20)
    if off is None:
        return False
    want = dll_name.lower().encode('ascii')
    seen = 0
    while off + 20 <= len(data) and seen < 512:
        entry = data[off:off + 20]
        if not any(entry):
            return False
        name_rva = struct.unpack_from('<I', data, off + 12)[0]
        name = _read_cstr(data, _rva_to_off(pe, name_rva, 1))
        if name is not None and name.lower() == want:
            return True
        off += 20
        seen += 1
    return False


def pe_exports(data, export_name):
    pe = parse_pe_info(data)
    if not pe or not pe['is_pe64'] or not pe['sections']:
        return False
    exp_rva, _ = struct.unpack_from('<II', data, pe['lfanew'] + 24 + 112)
    if not exp_rva:
        return False
    off = _rva_to_off(pe, exp_rva, 40)
    if off is None:
        return False
    count = struct.unpack_from('<I', data, off + 24)[0]
    names_rva = struct.unpack_from('<I', data, off + 32)[0]
    if count == 0 or count > 10000:
        return False
    table = _rva_to_off(pe, names_rva, count * 4)
    if table is None:
        return False
    want = export_name.encode('ascii')
    for i in range(count):
        n_rva = struct.unpack_from('<I', data, table + i * 4)[0]
        name = _read_cstr(data, _rva_to_off(pe, n_rva, 1))
        if name == want:
            return True
    return False


def has_legacy_patch(data):
    pe = parse_pe_info(data)
    if not pe or not pe['is_pe64']:
        return False
    if any(s['name'] == SECTION for s in pe['sections']):
        return True
    if pe_imports(data, LEGACY_DLL):
        return True
    if Image is not None:
        try:
            image = Image(data)
            return SECTION in image.section_names() or image.imports(LEGACY_DLL)
        except Exception:
            pass
    return False


def extract_sai_version_string(data):
    """Scan UTF-16LE null-terminated 'PaintTool SAI Ver.2 ...' strings; prefer one containing YYYY.MM.DD."""
    idx = 0
    fallback = ''
    n = len(data)
    while True:
        pos = data.find(SAI_UTF16_NEEDLE, idx)
        if pos < 0:
            break
        end = pos
        limit = min(n - 1, pos + 240)
        while end + 1 < limit:
            if data[end] == 0 and data[end + 1] == 0:
                break
            end += 2
        s = data[pos:end].decode('utf-16le', errors='ignore').strip()
        if s:
            if DATE_RE.search(s):
                return s
            if not fallback:
                fallback = s
        idx = pos + 2
    return fallback


def structural_match(data, pe=None):
    """Match PE64 .text + multi-site code fingerprint identically to src/sai.cpp."""
    if pe is None:
        pe = parse_pe_info(data)
    if not pe or not pe['is_pe64'] or not pe['sections']:
        return None
    sec0 = pe['sections'][0]
    if (sec0['raw_name'] != b'.text\0\0\0' or sec0['va'] != 0x1000 or
            (sec0['chars'] & 0x20000000) == 0 or
            sec0['raw_ptr'] + sec0['raw_size'] > len(data)):
        return None

    size_of_image = pe['size_of_image']
    writable_spans = [
        (s['va'], s['va'] + max(s['vsize'], s['raw_size']))
        for s in pe['sections']
        if (s['chars'] & 0x80000000) != 0
    ]

    def writable_rva(rva):
        if rva < 0 or rva + 8 > size_of_image:
            return False
        for start, end in writable_spans:
            if start <= rva and rva + 8 <= end:
                return True
        return False

    def text_slice(rva, length):
        if rva < 0x1000:
            return None
        rel = rva - 0x1000
        if rel + length > sec0['raw_size']:
            return None
        off = sec0['raw_ptr'] + rel
        return data[off:off + length]

    def rip_target(base_rva, disp_off, instr_end):
        raw = text_slice(base_rva + disp_off, 4)
        if raw is None:
            return None
        disp = struct.unpack_from('<i', raw, 0)[0]
        target = base_rva + instr_end + disp
        return target if target >= 0 else None

    matches = []
    for t in CANONICAL_TARGETS:
        # 0. Writable globals.
        if not all(writable_rva(t[k]) for k in ('fg_argb', 'cur_tool', 'edit_mode', 'press_x', 'press_y')):
            continue
        # 1. sample.
        if text_slice(t['sample'], 47) != SIG_SAMPLE:
            continue
        # 2. apply_pick + current_tool.
        if text_slice(t['apply_pick'], 32) != SIG_APPLY_PICK:
            continue
        ct = t['apply_pick'] + t['ct_off']
        s_ct = text_slice(ct, 10)
        if not s_ct or s_ct[0:3] != b'\x48\x8b\x1d' or s_ct[7:10] != b'\x39\x53\x1c':
            continue
        if rip_target(ct, 3, 7) != t['cur_tool']:
            continue
        # 3. post.
        if text_slice(t['post'], 24) != SIG_POST:
            continue
        # 4. run_operation + worker + modal_run.
        ro = text_slice(t['run_op'], 51)
        if (not ro or ro[0:20] != SIG_RUN_OP_HEAD or ro[20:23] != b'\x48\x8d\x15' or
                ro[27:30] != b'\x4c\x8d\x05' or ro[34:37] != b'\x48\x8d\x0d' or
                ro[41:42] != b'\xe8' or ro[46:51] != SIG_RUN_OP_TAIL):
            continue
        worker_rva = rip_target(t['run_op'], 37, 41)
        modal_rva = rip_target(t['run_op'], 42, 46)
        if worker_rva is None or text_slice(worker_rva, 24) != SIG_WORKER_PROLOG:
            continue
        if modal_rva is None or text_slice(modal_rva, 15) != SIG_MODAL_PROLOG:
            continue
        # 5. selection_bounds.
        if text_slice(t['sel_bounds'], 44) != SIG_SEL_BOUNDS:
            continue
        # 6. set_fg_rgb + fg_argb.
        sfg = text_slice(t['set_fg_rgb'], 0x40)
        if (not sfg or sfg[0x00:0x08] != SIG_SET_FG_00 or sfg[0x0c:0x10] != SIG_SET_FG_0C or
                sfg[0x14:0x1d] != SIG_SET_FG_14 or sfg[0x21:0x23] != b'\x88\x05' or
                sfg[0x27:0x33] != SIG_SET_FG_27 or sfg[0x33:0x35] != b'\x88\x15' or
                sfg[0x39:0x3b] != b'\xc6\x05' or sfg[0x3f:0x40] != b'\xff'):
            continue
        if (rip_target(t['set_fg_rgb'], 0x1d, 0x21) != t['fg_argb'] or
                rip_target(t['set_fg_rgb'], 0x23, 0x27) != t['fg_argb'] + 2 or
                rip_target(t['set_fg_rgb'], 0x35, 0x39) != t['fg_argb'] + 1 or
                rip_target(t['set_fg_rgb'], 0x3b, 0x40) != t['fg_argb'] + 3):
            continue
        # 7. hand_drag + press_x + press_y.
        hd = text_slice(t['hand_drag'], 0x4c)
        if (not hd or hd[0x00:0x21] != SIG_HAND_00 or
                hd[0x25:0x3e] != SIG_HAND_25 or hd[0x42:0x48] != SIG_HAND_42):
            continue
        if (rip_target(t['hand_drag'], 0x3e, 0x42) != t['press_x'] or
                rip_target(t['hand_drag'], 0x48, 0x4c) != t['press_y']):
            continue
        # 8. pan_view.
        if text_slice(t['pan_view'], 38) != SIG_PAN_VIEW:
            continue
        # 9. set_rotation.
        if text_slice(t['set_rot'], 52) != SIG_SET_ROT:
            continue
        # 10. edit_mode.
        em = text_slice(t['edit_mode_site'], 15)
        if (not em or em[0:2] != b'\x8b\x05' or em[6:15] != SIG_EDIT_MODE_TAIL or
                rip_target(t['edit_mode_site'], 2, 6) != t['edit_mode']):
            continue
        matches.append(t['version'])

    return matches[0] if len(matches) == 1 else None


def _clean_sec_name(name):
    cleaned = ''.join(ch if 32 <= ord(ch) < 127 else '?' for ch in name)
    return cleaned or '(空)'


def inspect_exe(exe_path, check_legacy=True):
    """Inspect a candidate executable and classify its compatibility and diagnostics."""
    exe_path = Path(exe_path)
    try:
        data = exe_path.read_bytes()
    except OSError:
        return {'status': 'invalid', 'path': exe_path, 'short_hash': ''}

    digest = sha256_bytes(data)
    short_hash = digest[:12].upper()
    if digest in SUPPORTED:
        name, verified = SUPPORTED[digest]
        return {
            'status': 'supported_exact',
            'kind': 'original',
            'path': exe_path,
            'dir': exe_path.parent,
            'sha256': digest,
            'short_hash': short_hash,
            'version': name,
            'verified': verified,
        }

    if check_legacy and exe_path.name.lower() == 'sai2.exe' and has_legacy_patch(data):
        backup = exe_path.parent / BACKUP
        if backup.is_file():
            bk = inspect_exe(backup, check_legacy=False)
            if bk['status'] in ('supported_exact', 'supported_structural'):
                return {
                    'status': 'legacy',
                    'kind': 'legacy',
                    'path': exe_path,
                    'dir': exe_path.parent,
                    'backup': backup,
                    'sha256': bk['sha256'],
                    'short_hash': bk['short_hash'],
                    'version': bk['version'],
                    'verified': bk['verified'],
                }
        return {
            'status': 'legacy_broken',
            'path': exe_path,
            'dir': exe_path.parent,
            'short_hash': short_hash,
        }

    pe = parse_pe_info(data)
    if not pe:
        return {'status': 'invalid', 'path': exe_path, 'dir': exe_path.parent, 'short_hash': short_hash}

    if pe['is_pe32'] and not pe['is_pe64']:
        ver_str = extract_sai_version_string(data)
        return {
            'status': 'unsupported_32bit',
            'path': exe_path,
            'dir': exe_path.parent,
            'arch': '32 位 (x86)',
            'version_string': ver_str,
            'is_sai': bool(ver_str) or (SAI_UTF16_NEEDLE in data),
            'short_hash': short_hash,
        }

    if pe['is_pe64']:
        matched_ver = structural_match(data, pe)
        if matched_ver:
            return {
                'status': 'supported_structural',
                'kind': 'original',
                'path': exe_path,
                'dir': exe_path.parent,
                'sha256': digest,
                'short_hash': short_hash,
                'version': f'{matched_ver}（兼容修改/汉化版）',
                'verified': True,
            }
        ver_str = extract_sai_version_string(data)
        sec0 = pe['sections'][0] if pe['sections'] else None
        packed_hint = ''
        if sec0 is not None and sec0['raw_name'] != b'.text\0\0\0':
            packed_hint = f'可能被加壳/压缩，首节：{_clean_sec_name(sec0["name"])}'
        return {
            'status': 'unsupported_64bit',
            'path': exe_path,
            'dir': exe_path.parent,
            'arch': '64 位 (x64)',
            'size': len(data),
            'version_string': ver_str,
            'packed_hint': packed_hint,
            'short_hash': short_hash,
        }

    return {'status': 'invalid', 'path': exe_path, 'dir': exe_path.parent, 'short_hash': short_hash}


def walk_dirs(root, max_depth=MAX_SEARCH_DEPTH):
    """Breadth-first walk of directories up to max_depth (0 = root only), ignoring unreadable dirs."""
    root = Path(root)
    result = []
    seen = set()
    q = deque([(root, 0)])
    while q:
        cur, depth = q.popleft()
        try:
            key = os.path.normcase(os.path.realpath(str(cur)))
        except OSError:
            key = os.path.normcase(str(cur))
        if key in seen:
            continue
        seen.add(key)
        result.append((cur, depth))
        if depth >= max_depth:
            continue
        try:
            subs = sorted((p for p in cur.iterdir() if p.is_dir()), key=lambda p: p.name.lower())
        except OSError:
            continue
        for sub in subs:
            q.append((sub, depth + 1))
    return result


def _prefilter_renamed_exe(path):
    """Fast header prefilter for renamed exe scan in Pass 2: returns ('pe64_text', 'pe32', or None)."""
    try:
        size = path.stat().st_size
    except OSError:
        return None
    if size < 0x40 or size > 64 * 1024 * 1024:
        return None
    try:
        with path.open('rb') as f:
            head = f.read(4096)
    except OSError:
        return None
    if len(head) < 0x40 or head[0:2] != b'MZ':
        return None
    lfanew = struct.unpack_from('<I', head, 0x3c)[0]
    if lfanew == 0 or lfanew + 26 > len(head) or head[lfanew:lfanew + 4] != b'PE\0\0':
        return None
    machine, num_sec = struct.unpack_from('<HH', head, lfanew + 4)
    opt_size = struct.unpack_from('<H', head, lfanew + 20)[0]
    magic = struct.unpack_from('<H', head, lfanew + 24)[0] if opt_size >= 2 else 0
    if machine == 0x8664 and magic == 0x020b and size >= 1024 * 1024 and num_sec >= 1 and opt_size >= 240:
        table_off = lfanew + 24 + opt_size
        if table_off + 40 <= len(head):
            sec0_name = head[table_off:table_off + 8]
            sec0_va = struct.unpack_from('<I', head, table_off + 12)[0]
            if sec0_name == b'.text\0\0\0' and sec0_va == 0x1000:
                return 'pe64_text'
    elif (machine == 0x014c or magic == 0x010b) and size <= 32 * 1024 * 1024:
        return 'pe32'
    return None


def _format_unsupported_diagnostics(root, legacy_broken, unsup64, unsup32, invalid_sai):
    if legacy_broken:
        paths = '\n  '.join(str(x['path']) for x in legacy_broken)
        return (f'sai2.exe 被旧版参考图板改过，但备份 {BACKUP} 缺失或不对，不做自动处理：\n  {paths}\n'
                '没有改动任何文件。')
    if unsup64:
        lines = ['检测到 64 位 sai2.exe，但不在支持的版本范围内，没有改动任何文件：']
        for item in unsup64:
            lines.append(f'  路径：{item["path"]}')
            lines.append(f'  架构：{item["arch"]}')
            if 'size' in item:
                lines.append(f'  大小：{item["size"]} 字节')
            ver_text = item['version_string'] or '未识别到版本文字'
            lines.append(f'  版本：{ver_text}')
            if item.get('packed_hint'):
                lines.append(f'  提示：{item["packed_hint"]}')
            lines.append(f'  SHA-256 前 12 位：{item["short_hash"]}')
        lines.append(f'目前仅支持 64 位 PaintTool SAI Ver.2：{SUPPORTED_SUMMARY}（含官方原版及常见汉化/修改版）。')
        lines.append('如确认属于上述日期的 64 位版，请将以上信息反馈给作者排查。')
        return '\n'.join(lines)
    if unsup32:
        lines = ['检测到的是 32 位版 SAI2，本插件仅支持 64 位版 SAI2（手动复制 userenv.dll 到 32 位目录也不会生效）：']
        for item in unsup32:
            ver_part = f'（{item["version_string"]}）' if item.get('version_string') else ''
            lines.append(f'  {item["path"]}{ver_part}')
        lines.append(f'如果解压包内同时有 64bit 文件夹，请改选 64bit 文件夹；否则请改用 64 位版 SAI2（{SUPPORTED_SUMMARY}）。没有改动任何文件。')
        return '\n'.join(lines)
    if invalid_sai:
        return f'找到的 sai2.exe 不是有效的 Windows 程序文件（可能已损坏或未完整解压）：{invalid_sai[0]["path"]}。没有改动任何文件。'
    return (f'在所选文件夹及往下 {MAX_SEARCH_DEPTH} 层子文件夹里都没有找到 sai2.exe：{root}\n'
            '请先完整解压 SAI2，并选择装有 sai2.exe 的程序文件夹（不要选快捷方式或压缩包）。没有改动任何文件。')


def discover_sai(root):
    """Discover a supported/legacy 64-bit SAI2 executable within depth 0..3 from root."""
    root = Path(root)
    if root.is_file() and root.suffix.lower() == '.exe':
        info = inspect_exe(root, check_legacy=True)
        if info['status'] in ('supported_exact', 'supported_structural', 'legacy'):
            return info
        raise Fail(_format_unsupported_diagnostics(
            root.parent,
            [info] if info['status'] == 'legacy_broken' else [],
            [info] if info['status'] == 'unsupported_64bit' else [],
            [info] if info['status'] == 'unsupported_32bit' else [],
            [info] if info['status'] == 'invalid' else [],
        ))
    if not root.is_dir():
        raise Fail(f'找不到目录：{root}')

    dirs = walk_dirs(root, MAX_SEARCH_DEPTH)

    # Pass 1: sai2.exe (case-insensitive) at depth 0..3.
    supported = []
    legacy_broken = []
    unsup64 = []
    unsup32 = []
    invalid_sai = []

    for d, depth in dirs:
        try:
            entries = sorted(d.iterdir(), key=lambda p: p.name.lower())
        except OSError:
            continue
        for p in entries:
            if not p.is_file() or p.name.lower() != 'sai2.exe':
                continue
            info = inspect_exe(p, check_legacy=True)
            st = info['status']
            if st in ('supported_exact', 'supported_structural', 'legacy'):
                if depth == 0:
                    return info
                supported.append(info)
            elif st == 'legacy_broken':
                legacy_broken.append(info)
            elif st == 'unsupported_64bit':
                unsup64.append(info)
            elif st == 'unsupported_32bit':
                unsup32.append(info)
            else:
                invalid_sai.append(info)

    if len(supported) == 1:
        return supported[0]
    if len(supported) > 1:
        listed = '\n  '.join(f'{x["path"]}（{x["version"]}）' for x in supported)
        raise Fail(f'在所选目录下找到多个支持的 64 位 SAI2，请直接指定你平时使用的那一个文件夹：\n  {listed}')
    if legacy_broken:
        raise Fail(_format_unsupported_diagnostics(root, legacy_broken, unsup64, unsup32, invalid_sai))

    # Pass 2: renamed 64-bit SAI2 .exe (only if Pass 1 found no supported/legacy sai2.exe).
    renamed_supported = []
    renamed_32bit = []
    for d, depth in dirs:
        try:
            entries = sorted(d.iterdir(), key=lambda p: p.name.lower())
        except OSError:
            continue
        for p in entries:
            if not p.is_file() or p.suffix.lower() != '.exe' or p.name.lower() == 'sai2.exe':
                continue
            hint = _prefilter_renamed_exe(p)
            if hint == 'pe64_text':
                info = inspect_exe(p, check_legacy=False)
                if info['status'] in ('supported_exact', 'supported_structural'):
                    info['renamed'] = True
                    info['depth'] = depth
                    renamed_supported.append(info)
            elif hint == 'pe32':
                info = inspect_exe(p, check_legacy=False)
                if info['status'] == 'unsupported_32bit' and info.get('is_sai'):
                    renamed_32bit.append(info)

    depth0_renamed = [x for x in renamed_supported if x['depth'] == 0]
    if len(depth0_renamed) == 1:
        return depth0_renamed[0]
    if len(depth0_renamed) > 1:
        listed = '\n  '.join(f'{x["path"]}（{x["version"]}）' for x in depth0_renamed)
        raise Fail(f'在所选文件夹里找到多个改名后的 64 位 SAI2 主程序，请保留你平时使用的那一个或分目录存放：\n  {listed}')
    if len(renamed_supported) == 1:
        return renamed_supported[0]
    if len(renamed_supported) > 1:
        listed = '\n  '.join(f'{x["path"]}（{x["version"]}）' for x in renamed_supported)
        raise Fail(f'找到多个改名后的 64 位 SAI2 主程序，请直接指定对应的文件夹：\n  {listed}')

    raise Fail(_format_unsupported_diagnostics(root, legacy_broken, unsup64, unsup32 or renamed_32bit, invalid_sai))


def ours(path):
    path = Path(path)
    if not path.is_file():
        return False
    try:
        data = path.read_bytes()
    except OSError:
        return False
    if pe_exports(data, EXPORT):
        return True
    if Image is not None:
        try:
            return Image(data).exports(EXPORT)
        except Exception:
            pass
    return False


def discover_uninstall_target(root):
    """Locate installation directory within depth 0..3 for uninstall (works even on unsupported exes)."""
    root = Path(root)
    if root.is_file():
        root = root.parent
    if not root.is_dir():
        raise Fail(f'找不到目录：{root}')

    dirs = walk_dirs(root, MAX_SEARCH_DEPTH)
    installed_dirs = []
    sai_dirs = []

    for d, depth in dirs:
        dll = d / DLL
        has_ours = ours(dll)
        has_legacy = (d / LEGACY_DLL).is_file() or (d / BACKUP).is_file() or (d / RECORD).is_file()
        exe = None
        try:
            for p in sorted(d.iterdir(), key=lambda x: x.name.lower()):
                if p.is_file() and p.name.lower() == 'sai2.exe':
                    exe = p
                    break
        except OSError:
            pass
        if has_ours or has_legacy:
            if depth == 0:
                return d, exe
            installed_dirs.append((d, exe))
        elif exe is not None:
            sai_dirs.append((d, exe, depth))

    if len(installed_dirs) == 1:
        return installed_dirs[0]
    if len(installed_dirs) > 1:
        listed = '\n  '.join(str(d) for d, _ in installed_dirs)
        raise Fail(f'在所选目录下找到多个已安装参考图板的文件夹，请指定要卸载的那一个：\n  {listed}')

    if sai_dirs:
        # Prefer depth 0, then supported 64-bit, then single sai2.exe dir.
        for d, exe, depth in sai_dirs:
            if depth == 0:
                return d, exe
        supported_dirs = []
        for d, exe, _depth in sai_dirs:
            info = inspect_exe(exe, check_legacy=True)
            if info['status'] in ('supported_exact', 'supported_structural', 'legacy'):
                supported_dirs.append((d, exe))
        if len(supported_dirs) == 1:
            return supported_dirs[0]
        if len(sai_dirs) == 1:
            return sai_dirs[0][0], sai_dirs[0][1]
        listed = '\n  '.join(str(d) for d, _, _ in sai_dirs)
        raise Fail(f'找到多个 SAI2 目录且均未检测到参考图板插件：\n  {listed}')

    raise Fail(f'在所选文件夹及往下 {MAX_SEARCH_DEPTH} 层子文件夹里都没有找到 sai2.exe 或已安装的 {DLL}：{root}')


def _file_locked_win32(path):
    """Return True iff path exists and Windows reports ERROR_SHARING_VIOLATION (32) on exclusive open."""
    if sys.platform != 'win32' or path is None or not Path(path).is_file():
        return False
    k32 = ctypes.WinDLL('kernel32', use_last_error=True)
    k32.CreateFileW.restype = wt.HANDLE
    invalid = wt.HANDLE(-1).value
    # GENERIC_READ | GENERIC_WRITE, share=0 (exclusive), OPEN_EXISTING
    h = k32.CreateFileW(str(path), 0xC0000000, 0, None, 3, 0x80, None)
    if h == invalid:
        return ctypes.get_last_error() == 32
    k32.CloseHandle(h)
    return False


def running_from(exe_path, plugin_path=None):
    """PIDs of running processes whose full executable path matches exe_path (Windows only)."""
    if sys.platform != 'win32' or exe_path is None:
        return []
    k32 = ctypes.WinDLL('kernel32', use_last_error=True)
    psapi = ctypes.WinDLL('psapi')
    pids = (wt.DWORD * 4096)()
    got = wt.DWORD()
    psapi.EnumProcesses(pids, ctypes.sizeof(pids), ctypes.byref(got))
    k32.OpenProcess.restype = wt.HANDLE
    found = []
    unreadable = False
    target = os.path.normcase(os.path.realpath(str(exe_path)))
    for pid in pids[:got.value // 4]:
        h = k32.OpenProcess(0x1000, False, pid)  # PROCESS_QUERY_LIMITED_INFORMATION
        if not h:
            if ctypes.get_last_error() == 5:
                unreadable = True
            continue
        buf = ctypes.create_unicode_buffer(32768)
        size = wt.DWORD(len(buf))
        if k32.QueryFullProcessImageNameW(h, 0, buf, ctypes.byref(size)):
            try:
                cur = os.path.normcase(os.path.realpath(buf.value))
            except OSError:
                cur = os.path.normcase(buf.value)
            if cur == target:
                found.append(pid)
        else:
            unreadable = True
        k32.CloseHandle(h)
    if not found and unreadable and plugin_path is not None and _file_locked_win32(plugin_path):
        found.append('高权限进程')
    return found


def write_atomic(path, data):
    tmp = path.with_name(path.name + '.refboard-tmp')
    try:
        tmp.write_bytes(data)
        os.replace(tmp, path)
    except Exception:
        try:
            if tmp.exists():
                tmp.unlink()
        except OSError:
            pass
        raise


def restore_program(exe_path, backup_path, original_sha256):
    """Undo a 0.4.7-or-before install: put the backup back in place, checked."""
    write_atomic(exe_path, backup_path.read_bytes())
    if sha256(exe_path) != original_sha256:
        raise Fail('还原后的 sai2.exe 校验失败，请手动用备份替换。')


def ensure_closed(exe_path, plugin_path=None):
    pids = running_from(exe_path, plugin_path)
    if pids:
        raise Fail(f'SAI2 正在运行（{", ".join(map(str, pids))}）。请先保存作品并彻底关闭所有 SAI2 窗口（必要时在任务管理器结束 sai2.exe），再运行。')


def find_default_dir():
    candidates = [
        os.environ.get('ProgramFiles', '') + r'\PaintTool SAI Ver2' if os.environ.get('ProgramFiles') else '',
        r'C:\PaintTool SAI Ver2',
        r'D:\PaintTool SAI Ver2',
    ]
    for p in candidates:
        if not p:
            continue
        path = Path(p)
        if not path.is_dir():
            continue
        try:
            discover_sai(path)
            return path
        except Fail:
            continue
    return Path(r'C:\PaintTool SAI Ver2')


def install(sai_dir, allow_unverified=False):
    info = discover_sai(sai_dir)
    target_dir = info['dir']
    exe = info['path']
    dll = target_dir / DLL
    ensure_closed(exe, dll)
    name = info['version']
    verified = info['verified']
    kind = info['kind']
    original = info['sha256']
    if not verified and not allow_unverified:
        raise Fail(f'SAI2 {name} 的适配还没有实机验证，默认不安装。没有改动任何文件。')
    src_dll = HERE / DLL
    if not src_dll.is_file():
        raise Fail(f'安装包里缺少 {DLL}')
    if dll.exists() and not ours(dll):
        raise Fail(f'SAI2 目录里已有一个不属于参考图板的 {DLL}，可能是其他插件。为免冲突没有安装，没有改动任何文件。')
    if os.path.normcase(str(target_dir.resolve())) != os.path.normcase(str(Path(sai_dir).resolve())):
        print(f'自动定位到 64 位 SAI2 目录：{target_dir}')
    if info.get('renamed'):
        print(f'检测到改名后的 64 位 SAI2 主程序：{exe}')
    patched = exe.read_bytes()
    old_dll = dll.read_bytes() if dll.exists() else None
    try:
        if kind == 'legacy':
            restore_program(exe, info['backup'], original)
        write_atomic(dll, src_dll.read_bytes())
    except Exception:
        # Roll back best-effort without masking the original error (e.g. file locked by running SAI2).
        try:
            if sha256(exe) != sha256_bytes(patched):
                write_atomic(exe, patched)
        except OSError:
            pass
        try:
            if old_dll is not None:
                write_atomic(dll, old_dll)
            elif dll.exists():
                dll.unlink()
        except OSError:
            pass
        raise
    if kind == 'legacy':  # the old way's files, now unused
        for f in (target_dir / LEGACY_DLL, target_dir / BACKUP):
            if f.exists():
                f.unlink()
    (target_dir / RECORD).write_text(json.dumps({
        'version': VERSION,
        'installed_at': time.strftime('%Y-%m-%d %H:%M:%S'),
        'dll': DLL,
        'sai_version': name,
        'program_sha256': original,
    }, ensure_ascii=False, indent=2), encoding='utf-8')
    if kind == 'legacy':
        print('安装完成。旧版改过的 sai2.exe 已还原成原版，旧插件文件已删除。')
    else:
        print('已更新插件文件。' if old_dll is not None else '安装完成。')
    print(f'SAI2 版本：{name}')
    print(f'插件文件：{dll}（sai2.exe 没有改动）')
    print('参考资料保存在当前用户的资料库；旧 .refs 仅复制导入，原文件不改不删。')
    print('请使用插件内的备份和携带包入口。仅复制工程文件不会带走参考。')


def uninstall(sai_dir):
    target_dir, exe = discover_uninstall_target(sai_dir)
    dll = target_dir / DLL
    if exe is not None:
        ensure_closed(exe, dll)
        info = inspect_exe(exe, check_legacy=True)
        if info['status'] == 'legacy':
            restore_program(exe, info['backup'], info['sha256'])
            if info['backup'].exists():
                info['backup'].unlink()
    else:
        # Still check any renamed running exe in that folder if present.
        try:
            for p in target_dir.iterdir():
                if p.is_file() and p.suffix.lower() == '.exe':
                    ensure_closed(p, dll)
        except OSError:
            pass
    if dll.exists() and not ours(dll):
        print(f'注意：{dll} 不属于参考图板，没有删除。')
    elif dll.exists():
        dll.unlink()
        print(f'参考图板已卸载（{target_dir}）。')
    else:
        print(f'这个 SAI2 文件夹里没有装参考图板（{target_dir}）。')
    for f in (target_dir / LEGACY_DLL, target_dir / RECORD):
        if f.exists():
            f.unlink()
    print('已保存的参考图资料库（及旧版 .refs 文件）保留不动。')


def status(sai_dir):
    try:
        info = discover_sai(sai_dir)
    except Fail as e:
        print(e)
        return
    target_dir = info['dir']
    dll = target_dir / DLL
    if info['kind'] == 'legacy':
        print('已安装（旧方式，改过 sai2.exe）', info['version'], target_dir)
    elif dll.exists() and ours(dll):
        print('已安装', info['version'], target_dir)
    else:
        print('未安装', info['version'], target_dir)
    record = target_dir / RECORD
    if record.is_file():
        print(record.read_text(encoding='utf-8'))


def main():
    p = argparse.ArgumentParser(description='SAI2 参考图板 安装工具')
    p.add_argument('action', choices=['install', 'uninstall', 'status'])
    p.add_argument('--sai-dir', type=Path, default=None)
    p.add_argument('--allow-unverified', action='store_true', help='也安装到尚未实机验证的版本（仅测试用）')
    a = p.parse_args()
    sai_dir = a.sai_dir if a.sai_dir is not None else find_default_dir()
    try:
        if a.action == 'install':
            install(sai_dir, a.allow_unverified)
        else:
            {'uninstall': uninstall, 'status': status}[a.action](sai_dir)
    except Fail as e:
        print('失败：' + str(e))
        sys.exit(1)
    except OSError as e:
        winerr = getattr(e, 'winerror', None)
        if winerr == 32:
            print(f'失败：文件正在被占用（{e.filename or DLL}），很可能有以管理员身份运行的 SAI2 还没关闭。请先保存作品、彻底关闭所有 SAI2 窗口（必要时在任务管理器结束 sai2.exe）后再试。')
        elif isinstance(e, PermissionError) or winerr == 5:
            print(f'失败：没有写入权限（{e.filename}）。请确认 SAI2 已关闭，必要时以管理员身份运行。')
        else:
            print(f'失败：文件操作出错（{e}）。请确认 SAI2 已关闭后再试。')
        sys.exit(1)


if __name__ == '__main__':
    main()
