#!/usr/bin/env python3
# Copyright 2026 Marco Pastorio
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
r"""
Offline tuning of the flip check on fp_eval results (never on the execution path).

Runs the product flip check (libmanyforge_flip_check_c.so, the same C++/CUDA code the
sequencer links) on every "ok" FoundationPose result of an fp_eval run over the pile set,
and reports per model (group of classes) and pooled:

- flips before (FoundationPose's pose) and after (the kept pose): object X axis more than
  90 deg from ground truth, as fp_eval_metrics.py counts them;
- flips corrected and flips introduced by the check;
- for each candidate accept threshold: accepted share, flips among accepted, share of
  accepted within 5 mm / 5 deg; the proposed threshold is the lowest one meeting OD-469
  P2-9 (at most 1 % flips and at least 90 % within 5 mm / 5 deg among accepted poses),
  with at least --min_accepted accepted poses;
- the cost per check (wall time around the call, depth upload per frame separately).

Run in the perception container on Thor (GPU, numpy, the built library):

  python3 flip_check_tune.py /results/gt.jsonl --dataset /data --mesh_dir /meshes \\
      --fp_eval /fp_eval --lib /opt/manyforge/lib/libmanyforge_flip_check_c.so \\
      --groups groups.json --out /results/flip_check.jsonl --report /results/flip_check.json

groups.json maps class -> model name (e.g. every "*_capped" class -> "marker_capped");
without it every class is its own model. The ambiguity is the same for every mesh here:
--axis (part frame) and --angle_deg about the mesh bounding-box centre (markers: 180 deg
about z, the end-to-end reversal of open_pick_eval's flip_end_to_end).
"""

import argparse
import ctypes
import json
import math
import os
import sys
import time

import numpy as np

CHECK_STATUS = ['checked', 'no_depth', 'frame_over_capacity', 'unknown_mesh', 'gpu_failure']
VERDICT = ['kept', 'alternative', 'rejected']
OUT_SIZE = 25


class FlipCheck:
    """ctypes wrapper of the C entry points (src/flip_check_c.cpp)."""

    def __init__(self, lib_path, width, height, config, meshes):
        lib = ctypes.CDLL(lib_path)
        u32, dbl = ctypes.c_uint32, ctypes.c_double
        lib.mf_flip_check_create.restype = ctypes.c_void_p
        lib.mf_flip_check_create.argtypes = [
            u32, u32, dbl, u32, u32, u32, ctypes.POINTER(ctypes.c_char_p),
            ctypes.POINTER(ctypes.c_uint8), ctypes.POINTER(dbl), ctypes.POINTER(dbl),
            ctypes.POINTER(ctypes.c_int)]
        lib.mf_flip_check_load_depth.restype = ctypes.c_int
        lib.mf_flip_check_load_depth.argtypes = [
            ctypes.c_void_p, ctypes.c_void_p, u32, u32, u32]
        lib.mf_flip_check_run.restype = ctypes.c_int
        lib.mf_flip_check_run.argtypes = [
            ctypes.c_void_p, u32, ctypes.POINTER(dbl), ctypes.POINTER(dbl), ctypes.c_void_p,
            u32, ctypes.POINTER(u32), ctypes.POINTER(dbl)]
        lib.mf_flip_check_destroy.argtypes = [ctypes.c_void_p]
        n = len(meshes)
        paths = (ctypes.c_char_p * n)(*[m['path'].encode() for m in meshes])
        has = (ctypes.c_uint8 * n)(*[1] * n)
        amb = (dbl * (12 * n))(*[v for m in meshes for v in m['ambiguity']])
        accept = (dbl * n)(*[0.0] * n)  # raw scores: the threshold is chosen offline
        error = ctypes.c_int(0)
        self._lib = lib
        self._handle = lib.mf_flip_check_create(
            width, height, config.depth_tol, config.min_rendered_px, config.roi_margin_px, n,
            paths, has, amb, accept, ctypes.byref(error))
        if not self._handle:
            raise SystemExit(f'flip check configuration failed (ConfigError {error.value})')
        self._out = (dbl * OUT_SIZE)()

    def load_depth(self, depth):
        status = self._lib.mf_flip_check_load_depth(
            self._handle, depth.ctypes.data, depth.shape[1], depth.shape[0], depth.strides[0])
        return CHECK_STATUS[status]

    def run(self, mesh_index, K, T, mask, box):
        dbl = ctypes.c_double
        intr = (dbl * 4)(K[0][0], K[1][1], K[0][2], K[1][2])
        pose = (dbl * 12)(*np.asarray(T)[:3, :3].ravel(), *np.asarray(T)[:3, 3])
        b = (ctypes.c_uint32 * 4)(*box)
        status = self._lib.mf_flip_check_run(
            self._handle, mesh_index, intr, pose, mask.ctypes.data, mask.strides[0], b, self._out)
        o = list(self._out)
        kept = np.eye(4)
        kept[:3, :3] = np.array(o[2:11]).reshape(3, 3)
        kept[:3, 3] = o[11:14]
        return {'status': CHECK_STATUS[status], 'verdict': VERDICT[int(o[0])], 'score': o[1],
                'T_kept': kept, 'pose_terms': o[14:19],
                'alt_terms': o[19:24] if o[24] else None}

    def close(self):
        self._lib.mf_flip_check_destroy(self._handle)


def ambiguity_transform(axis, angle_deg, point):
    """Rotation by angle_deg about the axis through point, as 12 values (R row-major, t)."""
    a = np.asarray(axis, dtype=np.float64)
    x, y, z = a / np.linalg.norm(a)
    th = math.radians(angle_deg)
    c, s, t = math.cos(th), math.sin(th), 1.0 - math.cos(th)
    R = np.array([[t * x * x + c, t * x * y - s * z, t * x * z + s * y],
                  [t * x * y + s * z, t * y * y + c, t * y * z - s * x],
                  [t * x * z - s * y, t * y * z + s * x, t * z * z + c]])
    p = np.asarray(point, dtype=np.float64)
    return [*R.ravel(), *(p - R @ p)]


def mask_box(mask):
    rows = np.flatnonzero(mask.any(axis=1))
    cols = np.flatnonzero(mask.any(axis=0))
    if not len(rows):
        return (0, 0, 0, 0)
    return (int(cols[0]), int(rows[0]), int(cols[-1]) + 1, int(rows[-1]) + 1)


def wilson_upper(k, n, z=1.96):
    """95 % Wilson upper bound of a rate k / n."""
    if n == 0:
        return 1.0
    p = k / n
    centre = p + z * z / (2 * n)
    spread = z * math.sqrt(p * (1 - p) / n + z * z / (4 * n * n))
    return (centre + spread) / (1 + z * z / n)


def propose_threshold(rows, max_flip_rate, min_within, min_accepted):
    """Lowest accept threshold meeting the flip and accuracy bounds among accepted poses."""
    sweep = []
    for t in sorted({r['score'] for r in rows}):
        acc = [r for r in rows if r['score'] >= t]
        if len(acc) < min_accepted:
            break
        flips = sum(r['flip_after'] for r in acc)
        within = sum(r['within_after'] for r in acc)
        sweep.append({'threshold': t, 'accepted': len(acc), 'yield': len(acc) / len(rows),
                      'flip_rate': flips / len(acc),
                      'flip_rate_upper95': wilson_upper(flips, len(acc)),
                      'within_rate': within / len(acc)})
    meeting = [s for s in sweep
               if s['flip_rate'] <= max_flip_rate and s['within_rate'] >= min_within]
    return (meeting[0] if meeting else None), sweep


def percentiles(values):
    if not values:
        return None
    v = np.asarray(values, dtype=np.float64)
    return {'median': float(np.median(v)), 'p5': float(np.percentile(v, 5)),
            'p90': float(np.percentile(v, 90)), 'max': float(v.max())}


def summarize(rows, args):
    n = len(rows)
    flips_before = sum(r['flip_before'] for r in rows)
    flips_after = sum(r['flip_after'] for r in rows)
    corrected = sum(r['flip_before'] and not r['flip_after'] for r in rows)
    introduced = sum(r['flip_after'] and not r['flip_before'] for r in rows)
    best, sweep = propose_threshold(rows, args.max_flip_rate, args.min_within, args.min_accepted)
    good = [r['score'] for r in rows if r['within_after'] and not r['flip_after']]
    bad = [r['score'] for r in rows if not r['within_after'] or r['flip_after']]
    return {'n': n, 'flips_before': flips_before, 'flips_after': flips_after,
            'flip_rate_before': flips_before / n if n else None,
            'flip_rate_after': flips_after / n if n else None,
            'flips_corrected': corrected, 'flips_introduced': introduced,
            'within_before': sum(r['within_before'] for r in rows) / n if n else None,
            'within_after': sum(r['within_after'] for r in rows) / n if n else None,
            'score_correct': percentiles(good), 'score_wrong': percentiles(bad),
            'proposed': best, 'sweep': sweep[:: max(1, len(sweep) // 50)]}


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('results', help='fp_eval results.jsonl')
    ap.add_argument('--dataset', required=True, help='pile set directory (poses_NNNN.json)')
    ap.add_argument('--mesh_dir', required=True, help='<class>.obj meshes')
    ap.add_argument('--fp_eval', required=True, help='fp_eval directory (dataset/metrics code)')
    ap.add_argument('--lib', required=True, help='libmanyforge_flip_check_c.so')
    ap.add_argument('--pred_dir', default=None, help='predicted masks (mask_source pred)')
    ap.add_argument('--groups', default=None, help='JSON: class -> model name')
    ap.add_argument('--axis', type=float, nargs=3, default=[0.0, 0.0, 1.0])
    ap.add_argument('--angle_deg', type=float, default=180.0)
    ap.add_argument('--depth_tol', type=float, default=0.002)
    ap.add_argument('--min_rendered_px', type=int, default=80)
    ap.add_argument('--roi_margin_px', type=int, default=6)
    ap.add_argument('--within_mm', type=float, default=5.0)
    ap.add_argument('--within_deg', type=float, default=5.0)
    ap.add_argument('--max_flip_rate', type=float, default=0.01)
    ap.add_argument('--min_within', type=float, default=0.90)
    ap.add_argument('--min_accepted', type=int, default=100)
    ap.add_argument('--out', required=True, help='per-request JSON Lines')
    ap.add_argument('--report', required=True, help='summary JSON')
    args = ap.parse_args()

    sys.path.insert(0, os.path.abspath(args.fp_eval))
    import fp_eval_dataset as ds  # noqa: I100
    from fp_eval_metrics import axis_error_deg, load_obj_vertices, translation_error_mm

    with open(args.results) as f:
        records = [json.loads(line) for line in f if line.strip()]
    records = [r for r in records if r.get('status') == 'ok' and 'T_est' in r]
    groups = {}
    if args.groups:
        with open(args.groups) as f:
            groups = json.load(f)
    classes = sorted({r['class'] for r in records})
    meshes = []
    for cls in classes:
        path = os.path.join(args.mesh_dir, f'{cls}.obj')
        v = load_obj_vertices(path)
        centre = 0.5 * (v.min(0) + v.max(0))
        meshes.append({'path': path,
                       'ambiguity': ambiguity_transform(args.axis, args.angle_deg, centre)})
    index = {cls: i for i, cls in enumerate(classes)}

    by_frame = {}
    for r in records:
        by_frame.setdefault(r['frame'], []).append(r)
    first = ds.load_meta(args.dataset, next(iter(by_frame)))
    check = FlipCheck(args.lib, first['width'], first['height'], args, meshes)

    rows, check_ms, upload_ms, statuses = [], [], [], {}
    with open(args.out, 'w') as out:
        for fid, items in sorted(by_frame.items()):
            meta = ds.load_meta(args.dataset, fid)
            depth = ds.read_depth(os.path.join(args.dataset, meta['depth']))
            ids = None
            t0 = time.perf_counter()
            loaded = check.load_depth(depth)
            upload_ms.append(1000 * (time.perf_counter() - t0))
            if loaded != 'checked':
                raise SystemExit(f'frame {fid}: depth not loaded ({loaded})')
            for r in items:
                if r.get('mask_source', 'gt') == 'gt':
                    if ids is None:
                        ids = ds.read_instance_ids(
                            os.path.join(args.dataset, meta['instance_mask']))
                    mask = ds.mask_from_ids(ids, r['instance_id'])
                else:
                    mask = ds.read_pred_mask(args.pred_dir, fid, r['instance_id'])
                    if mask is None:
                        continue
                t0 = time.perf_counter()
                res = check.run(index[r['class']], meta['K'], r['T_est'], mask, mask_box(mask))
                check_ms.append(1000 * (time.perf_counter() - t0))
                statuses[res['status']] = statuses.get(res['status'], 0) + 1
                if res['status'] != 'checked':
                    continue
                T_est, T_gt = np.asarray(r['T_est']), np.asarray(r['T_gt'])
                row = {'frame': fid, 'instance_id': r['instance_id'], 'class': r['class'],
                       'model': groups.get(r['class'], r['class']), 'verdict': res['verdict'],
                       'score': res['score'], 'pose_terms': res['pose_terms'],
                       'alt_terms': res['alt_terms'], 'T_kept': res['T_kept'].tolist()}
                for tag, T in (('before', T_est), ('after', res['T_kept'])):
                    ax = axis_error_deg(T, T_gt)
                    tr = translation_error_mm(T, T_gt)
                    row[f'axis_err_deg_{tag}'] = ax
                    row[f't_err_mm_{tag}'] = tr
                    row[f'flip_{tag}'] = ax > 90.0
                    row[f'within_{tag}'] = tr <= args.within_mm and ax <= args.within_deg
                out.write(json.dumps(row) + '\n')
                rows.append(row)
    check.close()

    report = {'args': vars(args), 'check_status': statuses,
              'cost_ms': {'check': percentiles(check_ms), 'depth_upload': percentiles(upload_ms)},
              'pooled': summarize(rows, args), 'models': {}}
    for model in sorted({r['model'] for r in rows}):
        report['models'][model] = summarize([r for r in rows if r['model'] == model], args)
    with open(args.report, 'w') as f:
        json.dump(report, f, indent=1)

    print('| model | n | flips before | flips after | corrected | introduced | '
          'proposed threshold | yield | flips among accepted | within 5/5 among accepted |')
    print('|---|---|---|---|---|---|---|---|---|---|')
    for name, s in [('ALL', report['pooled'])] + sorted(report['models'].items()):
        p = s['proposed']
        prop = ('none meets P2-9' if p is None else
                f"{p['threshold']:.3f} | {p['yield']:.1%} | {p['flip_rate']:.2%} "
                f"(<= {p['flip_rate_upper95']:.2%}) | {p['within_rate']:.1%}")
        if p is None:
            prop += ' | | |'
        print(f"| {name} | {s['n']} | {s['flips_before']} | {s['flips_after']} | "
              f"{s['flips_corrected']} | {s['flips_introduced']} | {prop} |")
    c = report['cost_ms']['check']
    if c:
        print(f"check cost per instance: median {c['median']:.2f} ms, p90 {c['p90']:.2f} ms, "
              f"max {c['max']:.2f} ms over {len(check_ms)} checks")


if __name__ == '__main__':
    main()
