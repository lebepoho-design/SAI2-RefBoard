"""Functional regression checks for the reference board, on the isolated SAI2 test copy.

    python tools\\perf\\regress.py
    set REFBOARD_COPY=E:\\sai2-versions\\w\\0925-p   (a copy from tools\\version\\prepare_version.py with the
    probe build; then this drives that copy instead of the 2026.10.11 test copy)

Uses reports\\perf\\regress_canvas.png (a copy of the 1600x1000 test canvas) with a fresh .refs.
Prints PASS / FAIL per check and exits non-zero if anything failed.
"""
import os
import re
import shutil
import struct
import subprocess
import sys
import time
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from run_perf import Probe, kv, ROOT, OUT  # noqa: E402

REPORTS = os.path.join(ROOT, 'reports')
DOC = os.path.join(OUT, 'regress_canvas.png')
DOC2 = os.path.join(OUT, 'regress_v2.png')
VIEW_MENU = int(os.environ.get('REFBOARD_MENU_X', 757))  # where the View menu is: the Japanese UI is wider
REF = os.path.join(REPORTS, 'ref.png')  # 600x400 quadrants: c81e1e / 1ea03c / 283cc8 / e6c828
ALPHA = os.path.join(OUT, 'alpha.png')
COPY = os.environ.get('REFBOARD_COPY')
NEW_CANVAS = bool(os.environ.get('REFBOARD_NEW_CANVAS'))  # the copy cannot open files: limited mode without a certificate
failures = []


def check(name, ok, detail=''):
    print(('PASS ' if ok else 'FAIL ') + name + (f'  ({detail})' if detail else ''), flush=True)
    if not ok:
        failures.append(name)


def write_alpha_png(path):
    """200x100: left half transparent, right half opaque green."""
    rows = b''.join(b'\0' + b''.join(b'\0\0\0\0' if x < 100 else b'\x10\xc0\x20\xff' for x in range(200)) for _ in range(100))
    chunk = lambda t, d: struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d))
    png = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', 200, 100, 8, 6, 0, 0, 0)) + chunk(b'IDAT', zlib.compress(rows)) + chunk(b'IEND', b'')
    open(path, 'wb').write(png)


def launch(doc, keep_refs=False):
    if not keep_refs and os.path.exists(doc + '.refs'):
        os.remove(doc + '.refs')
    if COPY:
        subprocess.run(['powershell', '-NoProfile', '-File', os.path.join(ROOT, 'tools', 'version', 'run_copy.ps1'), '-Dir', COPY, '-Open', doc], capture_output=True)
    else:
        subprocess.run(['powershell', '-NoProfile', '-File', os.path.join(ROOT, 'tools', 'launch.ps1'), '-Open', doc], capture_output=True)
    p = Probe()
    name = os.path.basename(doc).replace('.', r'\.')
    for _ in range(60):
        if COPY:  # some localized builds show a notice box at every start
            wins = p('wins')
            for box in re.findall(r'^(\w+) parent=\w+ vis=1 #32770 ', wins, re.M):
                p(f'post {box} 111 1 0')  # WM_COMMAND IDOK
            # No certificate in the copy: SAI says it starts with limited functions, OK to go on.
            if re.search(r'parent=0000000000000000 vis=1 sflRootWindow "SAI2 VER [^"]*" \[\S+ 577x156\]', wins):
                subprocess.run(['powershell', '-NoProfile', '-File', os.path.join(ROOT, 'tools', 'toolkit', 'realinput.ps1'), '-Exe', os.path.join(COPY, 'sai2.exe'),
                                '-Window', 'SAI2 VER', '-Do', 'click 288 118; wait 300; click 288 118; wait 800'], capture_output=True)
        root = re.search(r'^(\w+) parent=0000000000000000 vis=1 sflRootWindow "SAI2 (?:REFBOARD TEST|VER )', p('wins'), re.M)
        cv = re.search(r'^(\w+) loaded=1 .*' + name + '$', p('docs'), re.M)
        if NEW_CANVAS and root:
            if 'loaded=' not in p('docs'):
                real('notop; wait 200; click 1800 15; wait 400; click 1800 15; wait 400; down 0x11; key 0x4E; up 0x11; wait 1300; key 0x0D; wait 2000')
            cv = re.search(r'^(\w+) loaded=', p('docs'), re.M)
        if root and cv:
            p(f'post {root.group(1)} 112 F030 0')
            time.sleep(2)
            p(f'command {cv.group(1)} 20188')
            time.sleep(0.5)
            return p, root.group(1), cv.group(1)
        time.sleep(1)
    raise SystemExit('test copy did not come up')


def refs(p):
    """{id: (w, h, x, y, scale)} in stacking order (dict keeps insertion order)."""
    return {int(i): (int(w), int(h), float(x), float(y), float(s))
            for i, w, h, x, y, s in re.findall(r'ref (\d+) (\d+)x(\d+) at (-?[\d.]+),(-?[\d.]+) scale ([\d.]+)', p('refs'))}


def ref_state(p, rid):
    """The non-destructive edits of one ref, as the probe prints them."""
    m = re.search(rf'ref {rid} \d+x\d+ at \S+ scale \S+ rot (\S+) crop (\S+) flip (\S+) opacity (\d+) locked (\d)', p('refs'))
    return {'rot': float(m[1]), 'crop': m[2], 'flip': m[3], 'opacity': int(m[4]), 'locked': int(m[5])}


def boards(p):
    return re.findall(r'board hwnd=(\w+) .*refs=(\d+)', p('refs'))


def stop_copy():
    script = ['tools\\version\\run_copy.ps1', '-Dir', COPY, '-Stop'] if COPY else ['tools\\launch.ps1', '-Stop']
    subprocess.run(['powershell', '-NoProfile', '-File', os.path.join(ROOT, script[0])] + script[1:], capture_output=True)


def safety(p, cv, root, DOC):
    """Data safety of .refs (0.4.1): closing, crop preview, damaged files."""
    side = DOC + '.refs'
    # An edit right before the document's last view closes is on disk afterwards
    rid = addref(p, REF, 2000, 300)
    n0 = kv(p('pstats')).get('rwrite_n', 0)
    p(f'touchrefs {cv}')
    wait_saved(p, n0)
    # With background saving stopped, only the save at closing can write this. Ctrl+W, not a window
    # message: SAI ignores WM_CLOSE on its windows.
    p('persist 0')
    p(f'refset {rid} rot=45')
    time.sleep(1.5)
    check('background saving is really off', ' rot 45.0 ' not in refs_file(side))
    real('notop; wait 200; click 1800 30; wait 500; down 0x11; key 0x57; up 0x11; wait 1200')
    check('the last view closed', p('refs').strip() == 'no boards', p('refs')[:100])
    check('closing read the live document path', p('closepath').strip().lower() == DOC.lower(), p('closepath'))
    check('edit right before closing the last view is saved', ' rot 45.0 ' in refs_file(side), refs_file(side).replace('\n', ' | '))
    p('persist 1')

    # A click that only brings a ref to the front is an edit too
    p, root, cv = launch(DOC, keep_refs=True)
    time.sleep(2)
    a, b = addref(p, REF, 2000, 300), addref(p, REF, 2000, 800)
    n0 = kv(p('pstats')).get('rwrite_n', 0)
    p(f'touchrefs {cv}')
    wait_saved(p, n0)
    p('select')
    p(f'dragbench {cv} {a} 0 0 1 1')  # press and release, no movement
    time.sleep(1.8)
    rows = [l for l in refs_file(side).splitlines() if l.startswith('  ')]
    top = refs(p)[a]
    check('click on a lower ref saves the new order', list(refs(p))[-1] == a and rows[-1].lstrip().startswith(f'{top[2]:.1f},{top[3]:.1f}'), ' | '.join(rows))
    p(f'delref {a}')
    p(f'delref {b}')
    time.sleep(1.2)
    real('notop; wait 200; click 1800 30; wait 500; down 0x11; key 0x57; up 0x11; wait 1200')

    # A crop being edited never reaches the file, and Esc leaves the ref as it was
    p, root, cv = launch(DOC, keep_refs=True)
    time.sleep(2)
    rid = list(refs(p))[0]
    p(f'refset {rid} rot=0 lock=0 crop=10,10,300,200')
    n0 = kv(p('pstats')).get('rwrite_n', 0)
    p(f'touchrefs {cv}')
    wait_saved(p, n0)
    p(f'select {rid}')
    p('refcmd 6')
    check('crop mode entered', f'crop_id={rid}' in p('refs'), p('refs')[:120])
    p(f'dragbench {cv} {rid} 0 0 1 1')
    p(f'touchrefs {cv}')  # the moment a background save would write
    time.sleep(2)
    check('crop preview is not saved', ' crop 10,10,300,200 ' in refs_file(side), refs_file(side).replace('\n', ' | '))
    p('cropkey 27')
    time.sleep(0.4)
    check('Esc restores the crop', ref_state(p, rid)['crop'] == '10,10,300,200', str(ref_state(p, rid)))
    # Closing a view in the middle of a crop drops the crop
    p('refcmd 6')
    p('persist 0')
    check('crop mode again', f'crop_id={rid}' in p('refs'), p('refs')[:120])
    real('notop; wait 200; click 1800 30; wait 500; down 0x11; key 0x57; up 0x11; wait 1200')
    p('persist 1')
    check('closing during a crop saves the committed crop', ' crop 10,10,300,200 ' in refs_file(side), refs_file(side).replace('\n', ' | '))

    # A damaged sidecar is kept under another name, never overwritten
    for f in os.listdir(os.path.dirname(side)):
        if '.damaged-' in f:
            os.remove(os.path.join(os.path.dirname(side), f))
    original = open(side, 'rb').read()
    data = bytearray(original)
    data[16:32] = struct.pack('<QQ', 32, 2 ** 64 - 31)  # a table range that wraps around
    data = data[:len(data) - 32]                        # and no footer to recover from
    open(side, 'wb').write(data)
    p, root, cv = launch(DOC, keep_refs=True)
    time.sleep(2.5)
    kept = [f for f in os.listdir(os.path.dirname(side)) if '.damaged-' in f]
    check('damaged file is set aside', len(kept) == 1 and open(os.path.join(os.path.dirname(side), kept[0]), 'rb').read() == bytes(data), str(kept))
    check('damaged file: nothing loaded, nothing crashed', len(refs(p)) == 0, p('refs')[:100])
    if kept:
        os.remove(os.path.join(os.path.dirname(side), kept[0]))
    return p, root, cv


def real(steps):
    exe = ['-Exe', os.path.join(COPY, 'sai2.exe')] if COPY else []
    subprocess.run(['powershell', '-NoProfile', '-File', os.path.join(ROOT, 'tools', 'toolkit', 'realinput.ps1'), '-Do', steps] + exe, capture_output=True, timeout=150)


def views(p, cv):
    """A second view of the document (SAI's floating view) draws the same refs; the first keeps them."""
    a = addref(p, REF, 800 if NEW_CANVAS else 2000, 300)  # a new canvas is small, and so is its floating view
    r = refs(p)[a]
    x, y = r[2] + 150 * r[4], r[3] + 100 * r[4]  # middle of the red quadrant
    p('select')
    for _ in range(3):
        p(f'command {cv} 20180')  # the off-canvas ref in view on the main window
    time.sleep(0.6)
    real(f'notop; wait 200; click 1800 30; wait 500; click {VIEW_MENU} 54; wait 900; click {VIEW_MENU + 45} 128; wait 1500')
    for _ in range(40):
        if len(boards(p)) == 2:
            break
        time.sleep(0.25)
    bs = boards(p)
    check('a floating view gets a board with the refs', len(bs) == 2 and bs[0][1] == bs[1][1], str(bs))
    if len(bs) != 2:
        return
    time.sleep(1)
    px = kv(p(f'viewpx {cv} {x} {y}'))
    check('the main view keeps the off-canvas ref', px.get('rgb') == 'c81e1e', str(px))
    other = next(h for h, _ in bs if int(h, 16) != int(cv, 16))
    for _ in range(5 if NEW_CANVAS else 3):
        p(f'command {other} 20180')  # goes to the view with the focus
    time.sleep(1)
    px = kv(p(f'viewpx {other} {x} {y}'))
    check('the floating view shows the off-canvas ref', px.get('rgb') == 'c81e1e', str(px))
    p(f'refset {a} opacity=128')
    time.sleep(1)
    want, main = kv(p(f'viewpx {other} {x} {y}')), kv(p(f'viewpx {cv} {x} {y}'))
    check('a half transparent ref looks the same in both views', want.get('rgb') == main.get('rgb') != 'c81e1e', f'{want} {main}')
    p(f'refset {a} opacity=255')
    before = refs(p)[a]
    p(f'dragbench {other} {a} 20 30 6 1')
    time.sleep(1)
    moved = refs(p)[a]
    px = kv(p(f'viewpx {cv} {moved[2] + 150 * moved[4]} {moved[3] + 100 * moved[4]}'))
    check('a drag in one view shows in the other', moved != before and px.get('rgb') == 'c81e1e', f'{before} {moved} {px}')
    p(f'refset {a} rot=30 fliph=1')
    time.sleep(1)
    d = kv(p(f'refbtn {a}'))
    check('rotation shows on both views', d.get('ay', 0) != 0, str(d))
    p(f'refset {a} rot=0 fliph=0')
    o, u = kv(p(f'doc2client {other} 0 0')), kv(p(f'doc2client {other} 100 100'))
    zoom = (u['cx'] - o['cx']) / 100
    ghost = addref(p, REF, 400, (6 - o['cy']) / zoom + 200)  # by its center: the top row just inside the view, under the title bar
    p('select')
    time.sleep(0.5)
    real('notop; wait 200; click 1800 15; wait 500; click 300 60; wait 900')
    g = refs(p)[ghost]
    px = kv(p(f'winpx {other} {int(o["cx"] + 110 * zoom + 7)} 20'))
    shown = kv(p(f'viewpx {other} {g[2] + 10} {g[3] + 10}'))
    check("the refs stay out of a floating window's title bar", px.get('rgb') not in ('c81e1e', None) and shown.get('rgb') == 'c81e1e', f'{px} {shown}')
    p(f'delref {ghost}')
    real('notop; wait 200; click 300 60; wait 500; down 0x11; key 0x57; up 0x11; wait 1000')
    time.sleep(0.5)
    check('closing the floating view keeps the main board', len(boards(p)) == 1, str(boards(p)))
    folder = COPY or os.path.join(ROOT, 'runtime')
    if not any(os.path.exists(os.path.join(folder, n)) for n in ('dwmapi.dll', 'mscms.dll')):
        return
    # sai2-toolkit's floating grayscale window is a view too
    p(f'refset {a} rot=0 fliph=0')
    time.sleep(0.6)
    gray_menu = f'notop; wait 200; click 1800 30; wait 500; click {VIEW_MENU} 54; wait 900; click {VIEW_MENU + 45} 611; wait 1800'
    real(gray_menu)
    for _ in range(30):
        if len(boards(p)) == 2:
            break
        time.sleep(0.25)
    bs = boards(p)
    check('toolkit gray window gets a board', len(bs) == 2, str(bs))
    if len(bs) == 2:
        time.sleep(1)
        other = next(h for h, _ in bs if int(h, 16) != int(cv, 16))
        moved = refs(p)[a]
        x, y = moved[2] + 150 * moved[4], moved[3] + 100 * moved[4]
        px = kv(p(f'viewpx {cv} {x} {y}'))
        check('main view keeps the ref beside the gray window', px.get('rgb') == 'c81e1e', str(px))
        for _ in range(3):
            p(f'command {other} 20180')
        time.sleep(1)
        px = kv(p(f'viewpx {other} {x} {y}'))
        check('toolkit gray window shows the ref in color', px.get('rgb') == 'c81e1e', str(px))
        real(gray_menu)
        time.sleep(0.8)
        check('toolkit gray window closes cleanly', len(boards(p)) == 1, str(boards(p)))


def write_v3(path, png_bytes, name, x, y, scale, w, h):
    """A .refs file as 0.3.1 wrote it: one image, one 32-byte table row."""
    head = struct.pack('<I', len(name)) + name.encode('utf-16-le') + struct.pack('<Q', len(png_bytes))
    table = struct.pack('<iiI', w, h, 1) + struct.pack('<dddQ', x, y, scale, 32)
    at = 32 + len(head) + len(png_bytes)
    open(path, 'wb').write(b'SAIREFS\0' + struct.pack('<IIQQ', 3, 0, at, len(table)) + head + png_bytes + table)


def edits(p, root, cv, DOC):
    """0.4.0: view rotation / mirroring, ref rotation, flip, crop, opacity, lock, menu commands."""
    a = addref(p, REF, 2000, 500)
    r = refs(p)[a]
    cx, cy = r[2] + 300 * r[4], r[3] + 200 * r[4]

    # The ref keeps its upright look on a rotated view, and comes back exactly at 0
    p(f'select {a}')
    btn0 = kv(p(f'refbtn {a}'))
    for _ in range(3):
        p(f'command {cv} 20186')  # rotate view
    time.sleep(0.5)
    btn = kv(p(f'refbtn {a}'))
    check('view rotation leaves the ref upright', abs(btn['ay']) < 0.01 and abs(btn['bx']) < 0.01 and btn['ax'] > 0, str(btn))
    check('view rotation does not move the ref', abs(btn['cx'] - btn0['cx']) < 1 and abs(btn['cy'] - btn0['cy']) < 1, f'{btn0} {btn}')
    p(f'command {cv} 2018a')  # reset rotation
    time.sleep(0.5)
    back = kv(p(f'refbtn {a}'))
    check('view back at 0 restores the place', abs(back['cx'] - btn0['cx']) < 1 and abs(back['cy'] - btn0['cy']) < 1, f'{btn0} {back}')

    # Ref rotation: the box around it counts against the canvas; picking follows the pixels
    p(f'refset {a} rot=90')
    r = refs(p)[a]
    m = ref_state(p, a)
    check('rotation stored', m['rot'] == 90, str(m))
    # Turned 90 degrees clockwise the red top-left quadrant is at the top right.
    pk = kv(p(f'pick {cv} {cx + 100 * r[4]} {cy - 150 * r[4]}'))
    check('pick on a rotated ref finds the pixel shown', pk.get('argb') == 'ffc81e1e', str(pk))
    p(f'refset {a} rot=0 fliph=1')
    pk = kv(p(f'pick {cv} {cx + 150 * r[4]} {cy - 100 * r[4]}'))
    check('pick on a flipped ref finds the pixel shown', pk.get('argb') == 'ffc81e1e', str(pk))
    p(f'refset {a} fliph=0 opacity=64')
    pk = kv(p(f'pick {cv} {cx - 150 * r[4]} {cy - 100 * r[4]}'))
    check('a half transparent ref picks the original color', pk.get('argb') == 'ffc81e1e', str(pk))
    for _ in range(2):
        p(f'command {cv} 20180')
    time.sleep(0.4)
    for kind in ('pan', 'zoom'):
        p(f'frames {cv} {kind} 6')
    d = kv(p(f'cachediff {cv}'))
    check('cache with opacity matches a full render', d.get('same_region') == 1 and d.get('differing', 1) == 0 and d.get('pixels', 0) > 0, str(d))
    p(f'command {cv} 20188')
    time.sleep(0.4)

    # Crop: the visible pixels stay where they are, picking stays exact
    p(f'refset {a} opacity=255 crop=300,0,600,200')  # the green quadrant only
    r2 = refs(p)[a]
    pk = kv(p(f'pick {cv} {r2[2] + 150 * r2[4]} {r2[3] + 100 * r2[4]}'))
    check('crop shows the same pixels in the same place', pk.get('argb') == 'ff1ea03c' and abs(r2[2] - (r[2] + 300 * r[4])) < 0.01, f'{pk} {r2}')
    pk = kv(p(f'pick {cv} {r[2] + 100 * r[4]} {r[3] + 100 * r[4]}'))
    check('the cropped-away part is not hit', pk.get('hit') == 0, str(pk))

    # Menu commands on the selection
    p(f'select {a}')
    p('refcmd 16')  # reset all
    m = ref_state(p, a)
    r3 = refs(p)[a]
    check('reset all restores the image', m['rot'] == 0 and m['flip'] == '0,0' and m['opacity'] == 255 and m['crop'] == '0,0,0,0', str(m))
    check('reset all keeps the pixels in place', abs(r3[2] - r[2]) < 0.01 and abs(r3[3] - r[3]) < 0.01, f'{r3} {r}')
    p('refcmd 12')  # lock
    before = refs(p)[a]
    p(f'dragbench {cv} {a} 40 30 6 1')
    check('a locked ref does not move', refs(p)[a] == before)
    pk = kv(p(f'pick {cv} {before[2] + 150 * before[4]} {before[3] + 100 * before[4]}'))
    check('a locked ref still picks', pk.get('argb') == 'ffc81e1e', str(pk))
    p('refcmd 12')
    check('unlocked again', ref_state(p, a)['locked'] == 0)

    # Sidecar: v4 keeps every edit, v3 still loads
    p(f'refset {a} rot=30 fliph=1 opacity=128 lock=1 crop=10,20,500,300')
    n0 = kv(p('pstats')).get('rwrite_n', 0)
    p(f'touchrefs {cv}')
    wait_saved(p, n0)
    check('file is v4 with the edits', ' rot 30.0 crop 10,20,500,300 flags 5 opacity 128' in refs_file(DOC + '.refs'), refs_file(DOC + '.refs').replace('\n', ' | '))
    state = ref_state(p, a)
    p, root, cv = launch(DOC, keep_refs=True)
    time.sleep(2)
    ids = list(refs(p))
    check('reopened with every edit', ids and ref_state(p, ids[-1]) == state, str(ids))
    return p, root, cv


def addref(p, path, x, y):
    for _ in range(20):  # right after a start the board may not be there yet
        reply = p(f'addref {path} {x} {y}')
        m = re.search(r'ref (\d+)', reply)
        if m:
            return int(m.group(1))
        time.sleep(0.5)
    raise SystemExit(f'addref failed: {reply}')


def wait_saved(p, before):
    for _ in range(200):
        if kv(p('pstats')).get('rwrite_n', 0) > before:
            return True
        time.sleep(0.1)
    return False


def refs_file(path):
    out = subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'refs_info.py'), path], capture_output=True, text=True).stdout
    return out


def main():
    shutil.copy(os.path.join(REPORTS, 'canvas.png'), DOC)
    write_alpha_png(ALPHA)
    p, root, cv = launch(DOC)

    # Adding, picking (opaque and transparent images)
    a = addref(p, REF, 2000, 500)
    r = refs(p)[a]
    check('drop beside the canvas stays off it', r[2] >= 1600, f'x={r[2]}')
    pk = kv(p(f'pick {cv} {r[2] + 150 * r[4]} {r[3] + 100 * r[4]}'))
    check('pick opaque photo', pk.get('argb') == 'ffc81e1e' and pk.get('alpha_copy') == 0, str(pk))
    b = addref(p, ALPHA, -400, 500)
    rb = refs(p)[b]
    pk_t = kv(p(f'pick {cv} {rb[2] + 50 * rb[4]} {rb[3] + 50 * rb[4]}'))
    pk_o = kv(p(f'pick {cv} {rb[2] + 150 * rb[4]} {rb[3] + 50 * rb[4]}'))
    check('pick transparent pixel finds nothing', pk_t.get('picked') == 0 and pk_t.get('alpha_copy') == 1, str(pk_t))
    check('pick opaque pixel of a transparent image', pk_o.get('argb') == 'ff10c020', str(pk_o))

    # Sticky border and break-in (fit view: about 1.9 client px per doc px on this display)
    p(f'dragbench {cv} {a} -200 0 10 1')  # ~105 doc px: reaches the border, pushes less than 8%
    r2 = refs(p)[a]
    check('a small push stops flush at the border', abs(r2[2] - 1600) < 0.01, f'x={r2[2]:.1f}')
    p(f'dragbench {cv} {a} -500 0 20 1')
    r3 = refs(p)[a]
    check('a clear push lets the ref onto the canvas', r3[2] < 1600, f'x={r3[2]:.1f}')
    p(f'dragbench {cv} {a} 700 0 20 1')
    check('dragged back out', refs(p)[a][2] >= 1600 - 0.01)

    # Group move: both refs shift by the same amount
    before = refs(p)
    p(f'dragbench {cv} {a} 0 60 10 2')
    after = refs(p)
    da = (after[a][2] - before[a][2], after[a][3] - before[a][3])
    db = (after[b][2] - before[b][2], after[b][3] - before[b][3])
    check('group move keeps relative positions', abs(da[0] - db[0]) < 0.01 and abs(da[1] - db[1]) < 0.01 and abs(da[1]) > 1, f'{da} {db}')

    # Cache consistency after each incremental path, zoomed out so the refs are on screen
    for _ in range(2):
        p(f'command {cv} 20180')
    time.sleep(0.4)
    for kind in ('pan', 'zoom', 'rotate'):
        p(f'frames {cv} {kind} 8')
        d = kv(p(f'cachediff {cv}'))
        ok = d.get('same_region') == 1 and d.get('pixels', 0) > 0 and d.get('differing', 1) == 0
        check(f'cache after {kind} matches a full render', ok, str(d))
    p(f'command {cv} 2018a')
    time.sleep(0.4)
    p(f'dragbench {cv} {b} 30 25 15 1')
    d = kv(p(f'cachediff {cv}'))
    check('cache after a drag matches a full render', d.get('same_region') == 1 and d.get('differing', 1) == 0 and d.get('pixels', 0) > 0, str(d))
    p(f'command {cv} 20188')
    time.sleep(0.4)

    # Canvas growth: refs follow, undo restores
    before = refs(p)
    p(f'canvasbench {cv} 200')
    check('canvas grow + undo restores refs', refs(p) == before)

    # Passthrough: a stroke away from refs composes nothing
    p(f'click {root} 304 522')
    time.sleep(0.8)
    if p('tool').startswith('tool=13'):
        st = kv(p(f'brushbench {cv} 900 900 300 100 20 16'))
        check('stroke away from refs passes straight through', st.get('pass_n', 0) > 0, f"pass={st.get('pass_n')} compose={st.get('compose_n')}")
    else:
        check('pencil selected for the stroke test', False, p('tool'))

    # Saving: v3, then in-place updates, then delete + add
    n0 = kv(p('pstats')).get('rwrite_n', 0)
    p(f'touchrefs {cv}')
    check('refs saved', wait_saved(p, n0))
    info = refs_file(DOC + '.refs')
    check('file is v4 with both refs', info.startswith('v4 count=2'), info.splitlines()[0] if info else '')
    size0 = os.path.getsize(DOC + '.refs')
    n0 = kv(p('pstats')).get('rwrite_n', 0)
    p(f'dragbench {cv} {a} 0 -30 5 1')
    wait_saved(p, n0)
    size1 = os.path.getsize(DOC + '.refs')
    check('moving a ref appends only a table', 0 < size1 - size0 < 4096, f'{size0} -> {size1}')
    xa = refs(p)[a]
    check('file has the moved position', f'{xa[2]:.1f},{xa[3]:.1f}' in refs_file(DOC + '.refs'))
    n0 = kv(p('pstats')).get('rwrite_n', 0)
    p(f'delref {b}')
    c = addref(p, os.path.join(OUT, 'images', 'perf_S_0.jpg'), -500, 200)
    wait_saved(p, n0)
    info = refs_file(DOC + '.refs')
    check('delete then add saves the right images', 'alpha.png' not in info and 'perf_S_0.jpg' in info and 'ref.png' in info, info.replace('\n', ' | '))
    loaded = kv(p(f'refsload {DOC}.refs'))
    check('file loads back', loaded.get('refs') == 2, str(loaded))

    # Reopen: same refs, same order and places
    order = [(v[0], v[1], round(v[2], 1), round(v[3], 1)) for v in refs(p).values()]
    p, root, cv = launch(DOC, keep_refs=True)
    time.sleep(2)
    again = [(v[0], v[1], round(v[2], 1), round(v[3], 1)) for v in refs(p).values()]
    check('reopened with the same refs in the same order', order == again, f'{order} vs {again}')

    # Old v2 files still load, and get upgraded
    old = os.path.join(REPORTS, 'canvas2.png.refs')
    if os.path.exists(old) and refs_file(old).startswith('v2'):
        shutil.copy(os.path.join(REPORTS, 'canvas2.png'), DOC2)
        shutil.copy(old, DOC2 + '.refs')
        want = int(re.search(r'count=(\d+)', refs_file(old)).group(1))
        p, root, cv = launch(DOC2, keep_refs=True)
        time.sleep(3)
        check('v2 file loads', len(refs(p)) == want, f'{len(refs(p))} of {want}')
        n0 = kv(p('pstats')).get('rwrite_n', 0)
        p(f'touchrefs {cv}')
        wait_saved(p, n0)
        check('v2 file upgraded to v4', refs_file(DOC2 + '.refs').startswith(f'v4 count={want}'))

    # A file written by 0.3.1 loads as it was, and is upgraded on save
    write_v3(DOC2 + '.refs', open(REF, 'rb').read(), 'ref.png', -700.0, 100.0, 1.0, 1600, 1000)
    p, root, cv = launch(DOC2, keep_refs=True)
    time.sleep(2)
    v3 = list(refs(p).values())
    check('v3 file loads', len(v3) == 1 and abs(v3[0][2] + 700) < 0.01, str(v3))
    n0 = kv(p('pstats')).get('rwrite_n', 0)
    p(f'touchrefs {cv}')
    wait_saved(p, n0)
    check('v3 file upgraded to v4', refs_file(DOC2 + '.refs').startswith('v4 count=1'))

    p, root, cv = launch(DOC)
    p, root, cv = edits(p, root, cv, DOC)
    views(p, cv)
    p, root, cv = safety(p, cv, root, DOC)
    if COPY:
        subprocess.run(['powershell', '-NoProfile', '-File', os.path.join(ROOT, 'tools', 'version', 'run_copy.ps1'), '-Dir', COPY, '-Stop'], capture_output=True)
    else:
        subprocess.run(['powershell', '-NoProfile', '-File', os.path.join(ROOT, 'tools', 'launch.ps1'), '-Stop'], capture_output=True)
    print(f'{len(failures)} failed' if failures else 'all passed')
    sys.exit(1 if failures else 0)


if __name__ == '__main__':
    main()
