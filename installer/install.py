"""SAI2 参考图板 安装 / 卸载 / 状态。

    python install.py install   [--sai-dir 目录]
    python install.py uninstall [--sai-dir 目录]
    python install.py status    [--sai-dir 目录]
    尚未实机验证的版本需要再加 --allow-unverified

只装到下面 SUPPORTED 表里的 PaintTool SAI Ver.2 (64bit)。插件是放在 sai2.exe 旁边的 userenv.dll：
sai2.exe 本来就导入 userenv.dll，Windows 先找程序目录，于是加载插件；插件把这个系统 DLL 的全部
函数转给 System32 里的原件。sai2.exe 不做任何修改，卸载就是删除这个文件。
0.4.7 及更早的版本改过 sai2.exe（导入 refboard.dll）：安装时先用它的备份还原，再换成新方式。
已保存的参考图资料库（及旧版 *.refs 文件）不会被删除。
"""
import argparse
import ctypes
import ctypes.wintypes as wt
import hashlib
import json
import os
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from pe_patch import Image  # noqa: E402

VERSION = '0.6.1'
DEFAULT_DIR = next((Path(p) for p in [os.environ.get('ProgramFiles', '') + r'\PaintTool SAI Ver2', r'C:\PaintTool SAI Ver2', r'D:\PaintTool SAI Ver2'] if p and (Path(p) / 'sai2.exe').is_file()), Path(r'C:\PaintTool SAI Ver2'))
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


class Fail(Exception):
    pass


def sha256(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def running_from(directory):
    """Paths of running sai2.exe processes located in this directory."""
    k32 = ctypes.WinDLL('kernel32', use_last_error=True)
    psapi = ctypes.WinDLL('psapi')
    pids = (wt.DWORD * 4096)()
    got = wt.DWORD()
    psapi.EnumProcesses(pids, ctypes.sizeof(pids), ctypes.byref(got))
    k32.OpenProcess.restype = wt.HANDLE
    found = []
    target = os.path.normcase(str(directory / 'sai2.exe'))
    for pid in pids[:got.value // 4]:
        h = k32.OpenProcess(0x1000, False, pid)  # PROCESS_QUERY_LIMITED_INFORMATION
        if not h:
            continue
        buf = ctypes.create_unicode_buffer(32768)
        size = wt.DWORD(len(buf))
        if k32.QueryFullProcessImageNameW(h, 0, buf, ctypes.byref(size)) and os.path.normcase(buf.value) == target:
            found.append(pid)
        k32.CloseHandle(h)
    return found


def write_atomic(path, data):
    tmp = path.with_name(path.name + '.refboard-tmp')
    tmp.write_bytes(data)
    os.replace(tmp, path)


def state(sai_dir):
    """('original' or 'legacy', sha256 of the original program). legacy: patched by 0.4.7 or before."""
    exe = sai_dir / 'sai2.exe'
    if not exe.is_file():
        raise Fail(f'找不到 {exe}')
    data = exe.read_bytes()
    digest = hashlib.sha256(data).hexdigest()
    if digest in SUPPORTED:
        return 'original', digest
    try:
        image = Image(data)
        ours = SECTION in image.section_names() or image.imports(LEGACY_DLL)
    except Exception:
        ours = False  # not even a 64-bit program: falls through to the version message
    if ours:
        backup = sai_dir / BACKUP
        original = sha256(backup) if backup.is_file() else ''
        if original in SUPPORTED:
            return 'legacy', original
        raise Fail(f'sai2.exe 被旧版参考图板改过，但备份 {BACKUP} 缺失或不对，不做自动处理。')
    raise Fail('这个 sai2.exe 不是支持的版本（只支持 ' + '、'.join(v for v, _ in SUPPORTED.values()) + ' 的 64 位版），'
               '或者已被其他工具修改过。没有改动任何文件。')


def ours(path):
    try:
        return Image(path.read_bytes()).exports(EXPORT)
    except Exception:
        return False


def restore_program(sai_dir, original):
    """Undo a 0.4.7-or-before install: the backup back in place, checked."""
    exe, backup = sai_dir / 'sai2.exe', sai_dir / BACKUP
    write_atomic(exe, backup.read_bytes())
    if sha256(exe) != original:
        raise Fail('还原后的 sai2.exe 校验失败，请手动用备份替换。')


def ensure_closed(sai_dir):
    pids = running_from(sai_dir)
    if pids:
        raise Fail(f'SAI2 正在运行（进程 {", ".join(map(str, pids))}）。请先保存作品并关闭 SAI2，再运行。')


def install(sai_dir, allow_unverified=False):
    ensure_closed(sai_dir)
    kind, original = state(sai_dir)
    name, verified = SUPPORTED[original]
    if not verified and not allow_unverified:
        raise Fail(f'SAI2 {name} 的适配还没有实机验证，默认不安装。没有改动任何文件。')
    src_dll = HERE / DLL
    if not src_dll.is_file():
        raise Fail(f'安装包里缺少 {DLL}')
    exe, dll = sai_dir / 'sai2.exe', sai_dir / DLL
    if dll.exists() and not ours(dll):
        raise Fail(f'SAI2 目录里已有一个不属于参考图板的 {DLL}，可能是其他插件。为免冲突没有安装，没有改动任何文件。')
    patched = exe.read_bytes()
    old_dll = dll.read_bytes() if dll.exists() else None
    try:
        if kind == 'legacy':
            restore_program(sai_dir, original)
        write_atomic(dll, src_dll.read_bytes())
    except Exception:
        # Roll back: the program as it was, the previous plugin file.
        if sha256(exe) != hashlib.sha256(patched).hexdigest():
            write_atomic(exe, patched)
        if old_dll is not None:
            write_atomic(dll, old_dll)
        elif dll.exists():
            dll.unlink()
        raise
    if kind == 'legacy':  # the old way's files, now unused
        for f in (sai_dir / LEGACY_DLL, sai_dir / BACKUP):
            if f.exists():
                f.unlink()
    (sai_dir / RECORD).write_text(json.dumps({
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
    print(f'插件文件：{dll}（sai2.exe 没有改动）')
    print('参考资料保存在当前用户的资料库；旧 .refs 仅复制导入，原文件不改不删。')
    print('请使用插件内的备份和携带包入口。仅复制工程文件不会带走参考。')


def uninstall(sai_dir):
    ensure_closed(sai_dir)
    kind, original = state(sai_dir)
    if kind == 'legacy':
        restore_program(sai_dir, original)
        (sai_dir / BACKUP).unlink()
    dll = sai_dir / DLL
    if dll.exists() and not ours(dll):
        print(f'注意：{dll} 不属于参考图板，没有删除。')
    elif dll.exists():
        dll.unlink()
    for f in (sai_dir / LEGACY_DLL, sai_dir / RECORD):
        if f.exists():
            f.unlink()
    print('已卸载。已保存的参考图资料库（及旧版 .refs 文件）保留不动。')


def status(sai_dir):
    try:
        kind, original = state(sai_dir)
    except Fail as e:
        print(e)
        return
    dll = sai_dir / DLL
    if kind == 'legacy':
        print('已安装（旧方式，改过 sai2.exe）', SUPPORTED[original][0])
    elif dll.exists() and ours(dll):
        print('已安装', SUPPORTED[original][0])
    else:
        print('未安装', SUPPORTED[original][0])
    record = sai_dir / RECORD
    if record.is_file():
        print(record.read_text(encoding='utf-8'))


def main():
    p = argparse.ArgumentParser(description='SAI2 参考图板 安装工具')
    p.add_argument('action', choices=['install', 'uninstall', 'status'])
    p.add_argument('--sai-dir', type=Path, default=DEFAULT_DIR)
    p.add_argument('--allow-unverified', action='store_true', help='也安装到尚未实机验证的版本（仅测试用）')
    a = p.parse_args()
    try:
        if a.action == 'install':
            install(a.sai_dir, a.allow_unverified)
        else:
            {'uninstall': uninstall, 'status': status}[a.action](a.sai_dir)
    except Fail as e:
        print('失败：' + str(e))
        sys.exit(1)
    except PermissionError as e:
        print(f'失败：没有写入权限（{e.filename}）。请确认 SAI2 已关闭，必要时以管理员身份运行。')
        sys.exit(1)


if __name__ == '__main__':
    main()
