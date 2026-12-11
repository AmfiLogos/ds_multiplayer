#!/bin/zsh
# make_instance.sh A|B  - build an isolated copy of Dungeon Settlers for the test rig.
# Copy = APFS clone of the source app; stock GameAssembly + Steam gate patch;
# own bundle id (prefs separate); LSBackgroundOnly. The source install is only READ.
# Env:
#   DSRIG_BUILD          Steam build id (default: 25846389)
#   DSRIG_STOCK_APP      source DungeonSettlers.app (default: Steam's live app;
#                        e.g. ~/DungeonSettlers_Backup_2026-05-13/app_stock_25846389/DungeonSettlers.app)
#   DSRIG_STEAM_GATE_RVA arm64 RVA of StoreRuntimeHandler.SteamRuntime.get_IsEnabled
#                        (default: 0xD25730 on 25846389; else resolved from rva/<build>_mac.tsv or DSRIG_DUMP/script.json;
#                        pass 'none' or '0' to skip patching)
#   DSRIG_DUMP           Il2CppDumper dir for non-reference build Steam gate lookup (default: ~/ds_skill_truth/dump_<build>)
#   DSRIG_REFRESH=1      replace an existing instance app (moves old copy aside, never uses rm)
set -e
X=$1; [[ $X == [A-J] ]] || { echo "usage: $0 A..J" >&2; exit 1; }
REPO=${0:A:h:h}
BUILD=${DSRIG_BUILD:-25846389}
REAL=${DSRIG_STOCK_APP:-"$HOME/Library/Application Support/Steam/steamapps/common/Dungeon Settlers/DungeonSettlers.app"}
[[ -d "$REAL" ]] || { echo "stock app not found: $REAL" >&2; exit 1; }
I=${DSRIG_INST_ROOT:-$REPO/instances}/$X; APP=$I/DungeonSettlers.app; FW=$APP/Contents/Frameworks
mkdir -p "$I"
if [[ -d "$APP" ]]; then
  PREV_BUILD=$(cat "$I/.rig_build" 2>/dev/null || echo "25846389")
  if [[ "$PREV_BUILD" != "$BUILD" || -n "$DSRIG_REFRESH" ]]; then
    mv "$APP" "$I/old_app_${PREV_BUILD}_$(date +%Y%m%d-%H%M%S)"
  fi
fi
if [[ ! -d "$APP" ]]; then cp -c -R "$REAL" "$APP"; fi
# stock GameAssembly (new inode via mv, never write over a mapped file)
STOCK_GA="$REAL/Contents/Frameworks/GameAssembly.dylib.stock_$BUILD"
[[ -f "$STOCK_GA" ]] || STOCK_GA="$REAL/Contents/Frameworks/GameAssembly.dylib"
[[ -f "$STOCK_GA" ]] || { echo "stock GameAssembly not found in $REAL (build $BUILD)" >&2; exit 1; }
codesign -v "$STOCK_GA"   # Steam-signed stock file, read only
cp -c "$STOCK_GA" "$FW/GameAssembly.dylib.rig_tmp"
# Resolve StoreRuntimeHandler.SteamRuntime.get_IsEnabled RVA for this build
GATE_RVA=$(python3 - "$BUILD" "$REPO" "${DSRIG_STEAM_GATE_RVA:-}" "${DSRIG_DUMP:-}" <<'PY'
import json, os, sys
build, repo, env_rva, env_dump = sys.argv[1:5]
if env_rva:
    if env_rva.lower() in ('none', '0', '0x0'):
        print('NONE'); sys.exit(0)
    print(hex(int(env_rva, 0))); sys.exit(0)
if build == '25846389':
    print('0xd25730'); sys.exit(0)
rva_tsv = os.path.join(repo, 'rva', f'{build}_mac.tsv')
if os.path.isfile(rva_tsv):
    for ln in open(rva_tsv):
        s = ln.strip()
        if not s or s.startswith('#'): continue
        f = s.split()
        if len(f) < 2: continue
        if f[0].lower() in ('steam_gate', 'storeruntimehandler.steamruntime.get_isenabled',
                            'refactor.main.storeruntimehandler.steamruntime$$get_isenabled'):
            print(hex(int(f[1], 0))); sys.exit(0)
        try:
            if int(f[0], 0) == 0xD25730:
                print(hex(int(f[1], 0))); sys.exit(0)
        except ValueError:
            pass
dump_dir = os.path.expanduser(env_dump) if env_dump else os.path.expanduser(f'~/ds_skill_truth/dump_{build}')
sj = os.path.join(dump_dir, 'script.json')
if os.path.isfile(sj):
    d = json.load(open(sj))
    for m in d.get('ScriptMethod', ()):
        if m.get('Name') == 'Refactor.Main.StoreRuntimeHandler.SteamRuntime$$get_IsEnabled':
            print(hex(int(m['Address']))); sys.exit(0)
sys.exit(f'cannot resolve Steam gate RVA for build {build}: set DSRIG_STEAM_GATE_RVA=0x..., add steam_gate row to rva/{build}_mac.tsv, or pass DSRIG_DUMP=<dir>')
PY
)
if [[ "$GATE_RVA" != "NONE" ]]; then
  python3 - "$FW/GameAssembly.dylib.rig_tmp" "$GATE_RVA" <<'PY'
import struct, sys
p, va = sys.argv[1], int(sys.argv[2], 0)
b = bytearray(open(p, 'rb').read())
magic = struct.unpack('>I', b[:4])[0]
base = None
if magic == 0xCAFEBABE:
    n = struct.unpack('>I', b[4:8])[0]
    for i in range(n):
        ct, cs, off, size, al = struct.unpack('>iiIII', b[8 + 20 * i:28 + 20 * i])
        if ct == 0x0100000C: base = off
elif magic == 0xCFFAEDFE:
    base = 0
assert base is not None, f'arm64 slice not found (magic {magic:#x})'
# StoreRuntimeHandler.SteamRuntime.get_IsEnabled: mov w0,#1 -> mov w0,#0
assert b[base + va:base + va + 8].hex() in ('20008052c0035fd6', '00008052c0035fd6'), b[base + va:base + va + 8].hex()
b[base + va:base + va + 4] = bytes.fromhex('00008052')
open(p, 'wb').write(b); print(f'steam gate patched at slice base {base:#x} + {va:#x}')
PY
  codesign -f -s - "$FW/GameAssembly.dylib.rig_tmp" 2>/dev/null
  mv -f "$FW/GameAssembly.dylib.rig_tmp" "$FW/GameAssembly.dylib"
  python3 - "$FW/GameAssembly.dylib" "$GATE_RVA" <<'PY'
import struct, sys
b, va = open(sys.argv[1], 'rb').read(), int(sys.argv[2], 0)
magic = struct.unpack('>I', b[:4])[0]
base = 0 if magic == 0xCFFAEDFE else None
if magic == 0xCAFEBABE:
    n = struct.unpack('>I', b[4:8])[0]
    for i in range(n):
        ct, cs, off, size, al = struct.unpack('>iiIII', b[8 + 20 * i:28 + 20 * i])
        if ct == 0x0100000C: base = off
print('verify after sign:', b[base + va:base + va + 8].hex())
PY
else
  echo "steam gate patch skipped (DSRIG_STEAM_GATE_RVA=$DSRIG_STEAM_GATE_RVA)"
  mv -f "$FW/GameAssembly.dylib.rig_tmp" "$FW/GameAssembly.dylib"
fi
# If the source app carried static asset changes (e.g. legacy weapon-slot on 25846389), restore stock assets
# verified against the source app's own Steam seal (CodeResources). Clean stock apps pass immediately.
python3 - "$APP" "$REAL" "$BUILD" <<'PY'
import plistlib, hashlib, os, shutil, sys
app, real_app, build = sys.argv[1:4]
real = os.path.join(real_app, 'Contents', '_CodeSignature', 'CodeResources')
seal = plistlib.load(open(real, 'rb'))['files2']
stock = os.path.expanduser(f'~/ds_weaponslot/b{build}/assets/work/stock_aa')
sha = lambda p: hashlib.sha256(open(p, 'rb').read()).digest()
for rel, v in seal.items():
    if not isinstance(v, dict) or 'hash2' not in v: continue
    p = os.path.join(app, 'Contents', rel)
    if os.path.exists(p) and sha(p) == v['hash2']: continue
    cand = os.path.join(stock, os.path.basename(rel))
    if not os.path.exists(cand) or sha(cand) != v['hash2']:
        sys.exit(f'no verified stock copy for {rel}')
    shutil.copyfile(cand, p + '.rigtmp'); os.replace(p + '.rigtmp', p)
    print('restored stock', rel)
print('all sealed resources match Steam')
PY
# Only GameAssembly + UnityPlayer are needed in Frameworks (backups/mod dylibs are moved aside;
# they are not signed and block codesign). steam_appid.txt in MacOS also blocks codesign.
mkdir -p "$I/fw_unused"
for f in "$FW"/*(N); do b=${f:t}; [[ $b == GameAssembly.dylib || $b == UnityPlayer.dylib ]] || mv "$f" "$I/fw_unused/"; done
[[ -f "$APP/Contents/MacOS/steam_appid.txt" ]] && mv "$APP/Contents/MacOS/steam_appid.txt" "$I/steam_appid.txt.moved"
PL="$APP/Contents/Info.plist"
plutil -replace CFBundleIdentifier -string "com.CanOpener.Dungeon-Settlers.mp$X" "$PL"
plutil -replace CFBundleName -string "DS rig $X" "$PL"
plutil -replace LSBackgroundOnly -bool YES "$PL"
plutil -replace LSUIElement -bool YES "$PL"
# Info.plist changed -> re-seal ad-hoc (no hardened runtime: DYLD_INSERT_LIBRARIES allowed, no library validation).
# Signing id = the Steam game's (same Mach-O UUID): macOS Local Network privacy then uses the Steam game's answer, so
# a hidden copy can reach the Windows VM (172.16.x) with no alert. Its own id was blocked without an alert (rc -4).
codesign -f -s - -i com.CanOpener.Dungeon-Settlers "$APP/Contents/MacOS/Dungeon Settlers" 2>&1 | tail -1
[[ $(plutil -extract LSBackgroundOnly raw "$PL") == true && $(plutil -extract LSUIElement raw "$PL") == true ]] || { echo "copy $X lacks the hidden-app flags" >&2; exit 1; }
mkdir -p "$I/home" "$I/data/Saves"
print -r -- "$BUILD" > "$I/.rig_build"
echo "instance $X ready (build $BUILD): $APP"
