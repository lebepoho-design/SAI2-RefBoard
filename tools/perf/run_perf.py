"""Reference-board performance harness. Runs on the Windows test machine against the isolated
SAI2 test copy only (never the installed SAI2).

    python tools\\perf\\run_perf.py --label before [--levels 0,10,50,100,200] [--max 400]

Launches the test copy on reports\\perf\\perf_canvas.png, then for each ref count: adds refs
(tools/perf/make_images.ps1 material), measures view pan / zoom / rotate frames, dragging one ref
and a 10-ref group, canvas growth with refs following, a pencil stroke, memory, GPU, and .refs
save / load. Stops early when frames clearly stutter or free memory gets low.
Writes reports\\perf\\<label>.jsonl and <label>.md.
"""
import argparse
import ctypes
import ctypes.wintypes as wt
import datetime
import json
import os
import re
import socket
import subprocess
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
OUT = os.path.join(ROOT, 'reports', 'perf')
CANVAS = os.path.join(OUT, 'perf_canvas.png')
IMAGES = os.path.join(OUT, 'images')


# ---- probe connection ------------------------------------------------------------------------
class Probe:
    def __init__(self):
        for _ in range(60):
            try:
                self.s = socket.create_connection(('127.0.0.1', 47811), timeout=600)
                break
            except OSError:
                time.sleep(1)
        else:
            raise SystemExit('probe not reachable')
        self.f = self.s.makefile('rwb')

    def __call__(self, cmd):
        self.f.write(cmd.encode() + b'\n')
        self.f.flush()
        out = []
        while (line := self.f.readline().decode('utf-8', 'replace')) not in ('.\n', ''):
            out.append(line)
        return ''.join(out)


def kv(text):
    """key=value pairs of a probe answer -> dict (numbers converted)."""
    d = {}
    for k, v in re.findall(r'(\w+)=(\S+)', text):
        try:
            d[k] = float(v) if '.' in v else int(v)
        except ValueError:
            d[k] = v
    return d


# ---- GPU sampling through PDH with English counter names (the OS is localized) ---------------
class GpuSampler(threading.Thread):
    def __init__(self, pid):
        super().__init__(daemon=True)
        self.pid, self.samples, self.stop = pid, [], False
        pdh = ctypes.WinDLL('pdh')
        self.pdh = pdh
        self.q = wt.HANDLE()
        pdh.PdhOpenQueryW(None, None, ctypes.byref(self.q))
        self.util, self.vram = wt.HANDLE(), wt.HANDLE()
        pdh.PdhAddEnglishCounterW(self.q, f'\\GPU Engine(pid_{pid}_*)\\Utilization Percentage', None, ctypes.byref(self.util))
        pdh.PdhAddEnglishCounterW(self.q, f'\\GPU Process Memory(pid_{pid}_*)\\Dedicated Usage', None, ctypes.byref(self.vram))

    def total(self, counter):
        PDH_FMT_DOUBLE = 0x200
        size, count = wt.DWORD(0), wt.DWORD(0)
        self.pdh.PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, ctypes.byref(size), ctypes.byref(count), None)
        if not size.value:
            return 0.0
        buf = (ctypes.c_byte * size.value)()
        if self.pdh.PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, ctypes.byref(size), ctypes.byref(count), buf):
            return 0.0

        class Item(ctypes.Structure):
            _fields_ = [('name', ctypes.c_wchar_p), ('status', wt.DWORD), ('pad', wt.DWORD), ('value', ctypes.c_double)]
        items = ctypes.cast(buf, ctypes.POINTER(Item))
        return sum(items[i].value for i in range(count.value) if items[i].status == 0)

    def run(self):
        self.pdh.PdhCollectQueryData(self.q)
        while not self.stop:
            time.sleep(0.5)
            self.pdh.PdhCollectQueryData(self.q)
            self.samples.append((time.time(), self.total(self.util), self.total(self.vram) / 2**20))

    def window(self, t0, t1):
        s = [x for x in self.samples if t0 <= x[0] <= t1 + 0.6]
        return {'gpu_pct_max': round(max((x[1] for x in s), default=0), 1),
                'gpu_pct_avg': round(sum(x[1] for x in s) / len(s), 1) if s else 0,
                'vram_mb_max': round(max((x[2] for x in s), default=0))}


# ---- test copy ----------------------------------------------------------------------------------
def launch(dll=None):
    refs = CANVAS + '.refs'
    if os.path.exists(refs):
        os.remove(refs)
    extra = ['-Dll', dll] if dll else []
    subprocess.run(['powershell', '-NoProfile', '-File', os.path.join(ROOT, 'tools', 'launch.ps1'), '-Open', CANVAS] + extra, capture_output=True)
    p = Probe()

    def find():
        root = re.search(r'^(\w+) parent=0000000000000000 vis=1 sflRootWindow "SAI2 REFBOARD TEST', p('wins'), re.M)
        doc = re.search(r'^(\w+) loaded=1 .*perf_canvas\.png$', p('docs'), re.M)
        return root and root.group(1), doc and doc.group(1)
    for _ in range(60):
        root, cv = find()
        if root and cv:
            break
        time.sleep(1)
    else:
        raise SystemExit('test copy did not come up')
    p(f'post {root} 112 F030 0')  # maximize
    time.sleep(2)
    root, cv = find()
    size = re.search(r'^' + cv + r' parent=\w+ vis=1 sflChildWindow "[^"]*" \[\S+ (\d+)x(\d+)\]', p('wins'), re.M | re.I)
    return p, root, cv, int(size.group(1)), int(size.group(2))


def ref_ids(p):
    """[(id, x, y)] of the board's refs."""
    return [(int(a), float(b), float(c)) for a, b, c in re.findall(r'ref (\d+) \d+x\d+ at (-?[\d.]+),(-?[\d.]+)', p('refs'))]


def ref_rects(p):
    """[(x0, y0, x1, y1)] doc rects of the board's refs."""
    return [(float(x), float(y), float(x) + int(w) * float(s), float(y) + int(h) * float(s))
            for w, h, x, y, s in re.findall(r'ref \d+ (\d+)x(\d+) at (-?[\d.]+),(-?[\d.]+) scale ([\d.]+)', p('refs'))]


def doc2client(p, cv, x, y):
    """Client coords of a doc point; works with older probe builds too (reads the view object)."""
    d = kv(p(f'doc2client {cv} {x} {y}'))
    if 'cx' in d:
        return d['cx'], d['cy'], d['doc_w'], d['doc_h']
    import struct
    view = int(re.search(r'view=(\w+)', p('refs')).group(1), 16)
    raw = lambda off, n: bytes.fromhex(p(f'read {view + off:x} {n:x}').strip())
    m = struct.unpack('<4d', raw(0x3e8, 32))
    c = struct.unpack('<2d', raw(0x388, 16))
    half = struct.unpack('<2i', raw(0xa8, 8))
    W, H = struct.unpack('<2i', raw(0x350, 8))
    dx, dy = x - c[0], y - c[1]
    return int(m[0] * dx + m[2] * dy + half[0] + 0.5), int(m[1] * dx + m[3] * dy + half[1] + 0.5), W, H


def stroke_start(p, cv):
    """A canvas point not under any ref (the stroke may then run under refs), in client coords."""
    _, _, W, H = doc2client(p, cv, 0, 0)
    rects = ref_rects(p)
    for j in range(1, 20):
        for i in range(1, 10):
            x, y = W * i / 20, H * j / 20
            # The rectangles ignore rotation: ask the board too, also just beside the point, since
            # a press on a ref or on its edge (the resize handles) is not a stroke.
            near = [(x + dx, y + dy) for dx in (-60, 0, 60) for dy in (-60, 0, 60)]
            if not any(a <= x < c and b <= y < e for a, b, c, e in rects) and all(kv(p(f'pick {cv} {u} {v}')).get('hit') == 0 for u, v in near):
                return doc2client(p, cv, x, y)[:2]
    return None


def measure(p, root, cv, cw, ch, n, gpu, args):
    row = {'refs': n}

    def phase(name, cmd):
        t0 = time.time()
        r = kv(p(cmd))
        t1 = time.time()
        row.update({f'{name}.{k}': v for k, v in r.items()})
        row.update({f'{name}.{k}': v for k, v in gpu.window(t0, t1).items()})
        return r

    p(f'command {cv} 20188')  # fit the canvas in the view
    time.sleep(0.5)
    def want(name):
        return not args.only or name in args.only.split(',')

    for kind in ('pan', 'zoom', 'rotate'):
        if want(kind):
            phase(kind, f'frames {cv} {kind} {args.frames}')
    if args.only and not want('brush'):
        row.update({f'mem.{k}': v for k, v in kv(p('mem')).items()})
        return row
    p(f'command {cv} 2018a')  # reset rotation
    start = stroke_start(p, cv) if want('brush') else None
    if args.only:
        if p('tool').startswith('tool=13') and start:
            phase('brush', f'brushbench {cv} {start[0]} {start[1]} 800 150 60 16')
        row.update({f'mem.{k}': v for k, v in kv(p('mem')).items()})
        return row
    for _ in range(3):
        p(f'command {cv} 20180')  # zoom out: every ref in view
    time.sleep(0.5)
    phase('pan_all', f'frames {cv} pan {args.frames}')
    p(f'command {cv} 20188')
    time.sleep(0.5)
    refs = [r for r in ref_ids(p)]
    # The off-canvas ref nearest the canvas's left edge, so the drag is on screen at fit zoom.
    off = sorted((r for r in refs if r[1] < 0), key=lambda r: -r[1])
    if off:
        rid = off[0][0]
        phase('drag', f'dragbench {cv} {rid} 300 0 {args.steps} 1')
        phase('drag10', f'dragbench {cv} {rid} -300 0 {args.steps} {min(10, len(refs))}')
    phase('canvas', f'canvasbench {cv} 500')
    p('select')  # a selected ref's rotate zone and "..." button would take the press
    start = stroke_start(p, cv)  # again: the view was reset
    if p('tool').startswith('tool=13') and start:
        phase('brush', f'brushbench {cv} {start[0]} {start[1]} 800 150 60 16')
    # .refs save (by the background thread) and load
    p('pstats reset')
    p(f'touchrefs {cv}')
    t0 = time.time()
    while time.time() - t0 < 120:
        s = kv(p('pstats'))
        if s.get('rwrite_n', 0) >= 1:
            row['save.ms'] = s['rwrite_avg_ms']
            time.sleep(0.2)
            row['save.mb'] = round(os.path.getsize(CANVAS + '.refs') / 2**20, 1)
            break
        time.sleep(0.3)
    if os.path.exists(CANVAS + '.refs'):
        phase('load', f'refsload {CANVAS}.refs')
    row.update({f'mem.{k}': v for k, v in kv(p('mem')).items()})
    return row


COLUMNS = [
    ('refs', 'refs'), ('mem.ref_mpix', '参考图像素(MP)'),
    ('pan.frame_avg', '平移 avg'), ('pan.frame_p95', '平移 p95'), ('pan.frame_over33', '平移 >33ms'),
    ('pan_all.frame_avg', '全览平移 avg'), ('pan_all.frame_p95', '全览平移 p95'), ('pan_all.frame_over33', '全览 >33ms'),
    ('zoom.frame_avg', '缩放 avg'), ('zoom.frame_p95', '缩放 p95'),
    ('rotate.frame_avg', '旋转 avg'), ('rotate.frame_p95', '旋转 p95'),
    ('pan_all.rebuild_avg_ms', '重绘参考图 avg'), ('pan_all.cpu_cores', 'CPU 核(全览平移)'),
    ('drag.step_avg', '拖动 avg'), ('drag.step_p95', '拖动 p95'),
    ('drag10.step_avg', '10张拖动 avg'), ('drag10.step_p95', '10张拖动 p95'),
    ('canvas.grow_ms', '画布扩展'), ('canvas.track_avg_ms', '参考图跟随'),
    ('brush.input_avg', '笔刷延迟 avg'), ('brush.input_p95', '笔刷 p95'), ('brush.compose_avg_ms', '笔刷合成/次'),
    ('save.ms', '.refs 保存 ms'), ('save.mb', '.refs MB'), ('load.load_ms', '.refs 加载 ms'),
    ('mem.peak_ws_mb', '内存峰值 MB'), ('mem.private_mb', '私有内存 MB'), ('mem.gdi', 'GDI 对象'),
    ('pan_all.gpu_pct_max', 'GPU% 峰值'), ('pan_all.vram_mb_max', '显存 MB'),
]


def write_table(rows, path, label, machine):
    def cell(r, k):
        v = r.get(k, '')
        return f'{v:.1f}' if isinstance(v, float) else str(v)
    lines = [f'# 参考图性能：{label}', '', machine, '', '时间单位 ms（帧时间 = 发出视图命令到 SAI2 输出带参考图的新画面）。', '',
             '| ' + ' | '.join(c[1] for c in COLUMNS) + ' |', '|' + '---|' * len(COLUMNS)]
    lines += ['| ' + ' | '.join(cell(r, c[0]) for c in COLUMNS) + ' |' for r in rows]
    open(path, 'w', encoding='utf-8').write('\n'.join(lines) + '\n')


def machine_info():
    ps = ('$c=Get-CimInstance Win32_Processor; $m=Get-CimInstance Win32_OperatingSystem; $g=Get-CimInstance Win32_VideoController | '
          '? Name -like "*NVIDIA*"; "CPU: $($c.Name) ($($c.NumberOfCores)C/$($c.NumberOfLogicalProcessors)T); RAM: '
          '$([int]($m.TotalVisibleMemorySize/1MB)) GB; GPU: $($g.Name)"')
    return subprocess.run(['powershell', '-NoProfile', '-Command', ps], capture_output=True, text=True).stdout.strip()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--label', required=True)
    ap.add_argument('--levels', default='0,10,50,100,200')
    ap.add_argument('--max', type=int, default=1000, help='keep adding 100 at a time up to this while it stays smooth')
    ap.add_argument('--dll', help='plugin build to test (default: build\\probe\\refboard.dll)')
    ap.add_argument('--frames', type=int, default=40)
    ap.add_argument('--only', help='quick run: just these view tests, e.g. rotate,zoom')
    ap.add_argument('--steps', type=int, default=40)
    ap.add_argument('--mixed', action='store_true', help='some refs rotated, half transparent, cropped')
    args = ap.parse_args()
    os.makedirs(OUT, exist_ok=True)
    machine = machine_info()
    p, root, cv, cw, ch = launch(args.dll)
    pid = kv(p('ping'))['pid']
    gpu = GpuSampler(pid)
    gpu.start()
    p(f'click {root} 304 522')  # pencil in the tool palette (maximized layout), for the stroke test
    levels = [int(x) for x in args.levels.split(',')]
    while levels[-1] < args.max:
        levels.append(levels[-1] + 100)
    rows = []
    log = open(os.path.join(OUT, f'{args.label}.jsonl'), 'w', encoding='utf-8')
    for n in levels:
        r = kv(p(f'stress {cv} {n} {IMAGES}' + (' mixed' if args.mixed else '')))
        print(datetime.datetime.now().strftime('%H:%M:%S'), 'refs', r, flush=True)
        if 'error' in r:
            break
        time.sleep(2)
        row = measure(p, root, cv, cw, ch, r['count'], gpu, args)
        row['add_ms'] = r.get('add_ms')
        rows.append(row)
        log.write(json.dumps(row, ensure_ascii=False) + '\n')
        log.flush()
        write_table(rows, os.path.join(OUT, f'{args.label}.md'), args.label, machine)
        print({k: row.get(k) for k in ('refs', 'pan_all.frame_p95', 'drag.step_p95', 'mem.peak_ws_mb')}, flush=True)
        # Clear stutter: under 10 fps while panning the overview or dragging.
        if r.get('memguard') or max(row.get('pan_all.frame_p95', 0), row.get('drag.step_p95', 0)) > 100:
            print('stopping: memory guard or heavy stutter', flush=True)
            break
    gpu.stop = True
    subprocess.run(['powershell', '-NoProfile', '-File', os.path.join(ROOT, 'tools', 'launch.ps1'), '-Stop'], capture_output=True)
    print('wrote', os.path.join(OUT, f'{args.label}.md'))


if __name__ == '__main__':
    main()
