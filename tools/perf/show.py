"""Print chosen columns of perf results: python show.py <label> [col ...] (default: main ones)."""
import json
import os
import sys

OUT = os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))), 'reports', 'perf')
cols = sys.argv[2:] or ['refs', 'pan.frame_avg', 'pan_all.frame_p95', 'zoom.frame_avg', 'rotate.frame_avg', 'rotate.frame_p95',
                        'drag.step_p95', 'drag10.step_p95', 'brush.input_avg', 'brush.input_p95', 'save.ms', 'load.load_ms',
                        'mem.private_mb', 'mem.peak_ws_mb', 'mem.ref_fine_mb']
rows = [json.loads(l) for l in open(os.path.join(OUT, sys.argv[1] + '.jsonl'), encoding='utf-8')]
for c in cols:
    print(f'{c:22}', ' '.join(f'{r[c]:8.1f}' if isinstance(r.get(c), (int, float)) else '       -' for r in rows))
