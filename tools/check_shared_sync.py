#!/usr/bin/env python3
"""check_shared_sync.py - verify all 21 shared C/H files stay byte-identical between
ds_custommodes and ds_multiplayer whenever the sibling repository is present.

Usage: check_shared_sync.py [cm_dir] [mp_dir]
Exit 0: all 21 files match (or sibling repo is not present).
Exit 1: one or more shared files drifted or are missing.
"""
import os
import sys

SHARED = [
    ("home/cm_il.c", "src/cm_il.c"),
    ("home/cm_il.h", "src/cm_il.h"),
    ("i18n/ds_i18n.h", "src/ds_i18n.h"),
    ("fe/fe_json.c", "src/fe_json.c"),
    ("fe/fe_json.h", "src/fe_json.h"),
    ("fe/fe_save.c", "src/fe_save.c"),
    ("fe/fe_save.h", "src/fe_save.h"),
    ("units/mu_card.c", "src/mu_card.c"),
    ("units/mu_card.h", "src/mu_card.h"),
    ("units/mu_card_tables.h", "src/mu_card_tables.h"),
    ("units/mu_look.c", "src/mu_look.c"),
    ("units/mu_look.h", "src/mu_look.h"),
    ("units/mu_save.c", "src/mu_save.c"),
    ("units/mu_save.h", "src/mu_save.h"),
    ("units/mu_tip.c", "src/mu_tip.c"),
    ("units/mu_ui.c", "src/mu_ui.c"),
    ("units/mu_ui.h", "src/mu_ui.h"),
    ("units/pvp_unit_tables.h", "src/pvp_unit_tables.h"),
    ("units/pvp_wiki.c", "src/pvp_wiki.c"),
    ("units/pvp_wiki.h", "src/pvp_wiki.h"),
    ("units/pvp_wiki_tables.h", "src/pvp_wiki_tables.h"),
]


def resolve_repos(argv):
    if len(argv) >= 3:
        return os.path.abspath(argv[1]), os.path.abspath(argv[2])
    here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    parent = os.path.dirname(here)
    if os.path.isfile(os.path.join(here, "units", "mu_ui.c")):
        cm = here
        mp = os.path.join(parent, "ds_multiplayer")
    elif os.path.isfile(os.path.join(here, "src", "mu_ui.c")):
        mp = here
        cm = os.path.join(parent, "ds_custommodes")
    else:
        cm = os.path.join(parent, "ds_custommodes")
        mp = os.path.join(parent, "ds_multiplayer")
    return cm, mp


def main():
    cm, mp = resolve_repos(sys.argv)
    if not (os.path.isdir(os.path.join(cm, "units")) and os.path.isdir(os.path.join(mp, "src"))):
        print("check_shared_sync: sibling repo not present, skipping")
        return 0
    drift = []
    for cm_rel, mp_rel in SHARED:
        p_cm = os.path.join(cm, cm_rel)
        p_mp = os.path.join(mp, mp_rel)
        if not os.path.isfile(p_cm):
            drift.append(f"MISSING ds_custommodes/{cm_rel}")
            continue
        if not os.path.isfile(p_mp):
            drift.append(f"MISSING ds_multiplayer/{mp_rel}")
            continue
        with open(p_cm, "rb") as f1, open(p_mp, "rb") as f2:
            if f1.read() != f2.read():
                drift.append(f"DRIFT ds_custommodes/{cm_rel} != ds_multiplayer/{mp_rel}")
    if drift:
        print("check_shared_sync: shared files out of sync:", file=sys.stderr)
        for d in drift:
            print("  " + d, file=sys.stderr)
        return 1
    print(f"check_shared_sync: ok ({len(SHARED)} shared files in sync)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
