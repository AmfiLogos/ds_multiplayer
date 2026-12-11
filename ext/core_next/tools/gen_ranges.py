#!/usr/bin/env python3
"""Build ../build/det_ranges.tsv for the determinism layer (rig_det.c) and ../build/methods.tsv for desync_diff.py.

det_ranges.tsv: one line per GameAssembly method that matters for RNG routing:
  <start hex> <end hex> <class> <name>     class 1 = view (draws go to the view stream even inside a sim tick)
                                           class 2 = helper (RandomUtil...: look one frame further up)
methods.tsv: <start hex>\t<name> for every method (sorted), used to name return addresses.
Source: ~/ds_skill_truth/dump_25846389/script.json (build 25846389).

core_next lane_rand copy (2026-10-15): writes to ~/ds_multiplayer/ext/core_next/build (OUT below), and
  - every segment of the class name after its namespace is tested (nested classes: PostProcessingManager.<Co_Shake>d__4);
    the namespace comes from dump.cs "// Namespace:" lines (longest prefix), so namespace words are not tested;
  - generic argument lists are cut off first (List<SomeView.Data> is not view code because of its argument);
  - PostProcessingManager is a view class word (camera shake, random_scan.md 1). Not "PostProcessing": Edgar's
    DungeonGeneratorPostProcessing* classes are dungeon generation (gameplay);
  - the old rule (last segment of the full name, as in rig/tools/gen_ranges.py) still applies, so this copy only adds
    view methods, it never removes one;
  - VIEW_METHODS: single methods that are view code in a non-view class (loading tips, random_scan.md 3).
Windows: det_ranges_win.tsv is written by win/port/gen_port.py with its own copy of these rules (needs the same change)."""
import argparse, json, os, re

DEFAULT_DUMP = os.path.expanduser('~/ds_skill_truth/dump_25846389')
DEFAULT_OUT = os.path.expanduser('~/ds_multiplayer/ext/core_next/build')

ap = argparse.ArgumentParser(description='Generate det_ranges TSV for lockstep RNG view routing.')
ap.add_argument('--dump', default=DEFAULT_DUMP, help='Il2CppDumper output dir containing script.json and dump.cs (default: 25846389)')
ap.add_argument('--out', default=None, help='Output det_ranges TSV file (or directory; default: ext/core_next/build/det_ranges.tsv + methods.tsv)')
ap.add_argument('--methods', default=None, help='Optional output path for methods.tsv (written automatically when --out is omitted or a directory)')
args = ap.parse_args()

dump_dir = os.path.expanduser(args.dump)
SJ = os.path.join(dump_dir, 'script.json')
DUMP_CS = os.path.join(dump_dir, 'dump.cs')
if args.out is None:
    os.makedirs(DEFAULT_OUT, exist_ok=True)
    RANGES_OUT = os.path.join(DEFAULT_OUT, 'det_ranges.tsv')
    METHODS_OUT = os.path.expanduser(args.methods) if args.methods else os.path.join(DEFAULT_OUT, 'methods.tsv')
else:
    out_p = os.path.expanduser(args.out)
    if os.path.isdir(out_p) or args.out.endswith(os.sep):
        os.makedirs(out_p, exist_ok=True)
        RANGES_OUT = os.path.join(out_p, 'det_ranges.tsv')
        METHODS_OUT = os.path.expanduser(args.methods) if args.methods else os.path.join(out_p, 'methods.tsv')
    else:
        os.makedirs(os.path.dirname(os.path.abspath(out_p)), exist_ok=True)
        RANGES_OUT = out_p
        METHODS_OUT = os.path.expanduser(args.methods) if args.methods else None

d = json.load(open(SJ))
ms = sorted({(m['Address'], m['Name']) for m in d['ScriptMethod']})
if METHODS_OUT:
    os.makedirs(os.path.dirname(os.path.abspath(METHODS_OUT)), exist_ok=True)
    with open(METHODS_OUT, 'w') as f:
        for a, n in ms:
            f.write('%x\t%s\n' % (a, n))
HELPER = re.compile(r'^Refactor\.(RandomUtil|WeightedRandomUtil)\b')
VIEW_NS = re.compile(r'^(Refactor\.View\.|Refactor\.UI\.|Refactor\.FX\.|Febucci\.|AllIn1SpriteShader\.|DG\.Tweening|TMPro\.|Refactor\.Sound\.|UnityEngine\.|Unity\.)')
VIEW_CLS = re.compile(r'(FX|SFX|Sound|BGM|Ambience|Graphic|HUD|MapCloud|SpriteManager|Camera|PostProcessingManager|Presenter|Animator|Tween|Particle|Speech|UI$|^UI|View$|Tooltip)')
VIEW_METHODS = {'Refactor.Util.TextSheet$$GetRandomTip', 'Refactor.Util.DataSheetManager$$GetRandomTip'}
NAMESPACES = sorted({l.split('// Namespace:', 1)[1].strip() for l in open(DUMP_CS) if l.startswith('// Namespace:')} - {''}, key=len, reverse=True)
def strip_generic_args(s):
    """cut '<...>' when it follows a name character (generic arguments); keep compiler names like '<Co_Shake>d__4'"""
    out, depth = [], 0
    for i, ch in enumerate(s):
        if depth:
            depth += (ch == '<') - (ch == '>')
            continue
        if ch == '<' and out and (out[-1].isalnum() or out[-1] in '_`'):
            depth = 1
            continue
        out.append(ch)
    return ''.join(out)
def class_parts(cls_name):
    """the class name without its namespace and generic arguments, split into outer + nested class names"""
    cls_name = strip_generic_args(cls_name)
    for ns in NAMESPACES:
        if cls_name.startswith(ns + '.'):
            return cls_name[len(ns) + 1:].split('.')
    return cls_name.split('.')
n1 = n2 = 0
with open(RANGES_OUT, 'w') as f:
    for i, (a, n) in enumerate(ms):
        end = ms[i + 1][0] if i + 1 < len(ms) else a + 4
        if end <= a:
            continue
        cls_name = n.split('$$')[0]
        k = 0
        if HELPER.match(cls_name):
            k = 2
        elif VIEW_NS.match(cls_name) or VIEW_CLS.search(cls_name.split('.')[-1]) or n in VIEW_METHODS or any(VIEW_CLS.search(s) for s in class_parts(cls_name)):
            k = 1
        if k:
            f.write('%x %x %d %s\n' % (a, end, k, n.replace(' ', '_')))
            n1 += k == 1; n2 += k == 2
print('view methods', n1, 'helper methods', n2, '->', RANGES_OUT)
