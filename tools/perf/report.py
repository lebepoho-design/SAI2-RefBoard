"""Comparison tables from harness results: python report.py [before] [after] > tables.md

Reads reports/perf/<label>.jsonl (written by run_perf.py).
"""
import json
import os
import sys

OUT = os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))), 'reports', 'perf')
METRICS = [
    ('pan.frame_avg', '平移（适合窗口）avg'), ('pan_all.frame_avg', '平移（全览）avg'), ('pan_all.frame_p95', '平移（全览）p95'),
    ('zoom.frame_avg', '缩放 avg'), ('zoom.frame_p95', '缩放 p95'),
    ('rotate.frame_avg', '旋转 avg'), ('rotate.frame_p95', '旋转 p95'), ('rotate.frame_over33', '旋转 >33ms 帧数（/40）'),
    ('drag.step_p95', '单张拖动 p95'), ('drag10.step_avg', '10 张多选拖动 avg'), ('drag10.step_p95', '10 张多选拖动 p95'),
    ('canvas.grow_ms', '画布扩展（含 SAI2 自身）'), ('canvas.track_avg_ms', '其中参考图跟随'),
    ('brush.input_avg', '笔刷延迟 avg'), ('brush.input_p95', '笔刷延迟 p95'),
    ('save.ms', '.refs 保存'), ('save.mb', '.refs 文件 MB'), ('load.load_ms', '.refs 加载'),
    ('mem.private_mb', '私有内存 MB'), ('mem.peak_ws_mb', '内存峰值 MB'), ('mem.gdi', 'GDI 对象'),
    ('pan_all.cpu_cores', 'CPU 核数（全览平移）'), ('rotate.cpu_cores', 'CPU 核数（旋转）'),
    ('pan_all.gpu_pct_max', 'GPU 占用峰值 %'), ('pan_all.vram_mb_max', '显存 MB'),
]


def load(label):
    return {r['refs']: r for r in map(json.loads, open(os.path.join(OUT, label + '.jsonl'), encoding='utf-8'))}


def fmt(v):
    if v is None:
        return '–'
    return f'{v:.0f}' if abs(v) >= 100 else f'{v:.1f}'


def compare(before, after, levels):
    lines = ['| 指标（ms，另注明的除外） | ' + ' | '.join(f'{n} 张' for n in levels) + ' |', '|---|' + '---|' * len(levels)]
    for key, name in METRICS:
        cells = []
        for n in levels:
            b, a = before.get(n, {}).get(key), after.get(n, {}).get(key)
            cells.append(f'{fmt(b)} → **{fmt(a)}**' if b is not None else f'**{fmt(a)}**')
        lines.append(f'| {name} | ' + ' | '.join(cells) + ' |')
    return '\n'.join(lines)


def single(rows, levels):
    lines = ['| 指标 | ' + ' | '.join(f'{n} 张' for n in levels) + ' |', '|---|' + '---|' * len(levels)]
    for key, name in METRICS:
        lines.append(f'| {name} | ' + ' | '.join(fmt(rows.get(n, {}).get(key)) for n in levels) + ' |')
    return '\n'.join(lines)


if __name__ == '__main__':
    before, after = load(sys.argv[1] if len(sys.argv) > 1 else 'before'), load(sys.argv[2] if len(sys.argv) > 2 else 'final')
    both = sorted(set(before) & set(after))
    print('## 改前 → 改后（同一测试脚本、同一台机器）\n')
    print(compare(before, after, both))
    rest = sorted(set(after) - set(before))
    if rest:
        print('\n## 改后继续加量（改前在 400 张时已停止）\n')
        print(single(after, rest))
