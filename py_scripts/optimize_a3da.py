#!/usr/bin/env python3
"""
Auth3D merge + UID remapper for Project DIVA (Switch / PC).

Default mode remaps each *_auth_3d_db.bin in place (.bak kept).
With --merge, emits a single auth_3d_db.bin containing all discovered DBs.
"""
import argparse
import glob
import os
import re
import shutil
import struct
import sys

KEEP_BELOW = 5100
DEFAULT_BASE = 12001
OUT_NAME = "auth_3d_db.bin"

LINE_RE = re.compile(r"^(category|uid)\.(\d+)\.(\w+)=(.*)$")


def parse_db(path):
    cats, uids = {}, {}
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            m = LINE_RE.match(line)
            if not m:
                continue
            kind, idx, field, val = m.group(1), int(m.group(2)), m.group(3), m.group(4)
            (cats if kind == "category" else uids).setdefault(idx, {})[field] = val
    return cats, uids


def find_inputs(root, exclude_path=None):
    exclude_abs = os.path.abspath(exclude_path) if exclude_path else None
    dbs, stages = [], []
    for p in sorted(glob.glob(os.path.join(root, "**", "*.bin"), recursive=True)):
        if exclude_abs and os.path.abspath(p) == exclude_abs:
            continue
        b = os.path.basename(p)
        if b.startswith("merged"):
            continue
        if b.endswith("_auth_3d_db.bin"):
            dbs.append(p)
        elif b.endswith("_stage_data.bin"):
            stages.append(p)
    return dbs, stages


def patch_stage_data(path, uid_map, dry):
    if not uid_map:
        return 0

    mode = "rb" if dry else "r+b"
    backed_up = False
    patched = 0

    with open(path, mode) as f:
        f.seek(0, os.SEEK_END)
        file_size = f.tell()
        if file_size < 20:
            return 0

        f.seek(0)
        stage_count, _, _, counts_off, offsets_off = struct.unpack("<5I", f.read(20))
        if stage_count == 0:
            return 0

        if counts_off + 4 * stage_count > file_size:
            print(f"    WARNING: {path}: counts_off out of bounds -> skipped")
            return 0
        if offsets_off + 8 * stage_count > file_size:
            print(f"    WARNING: {path}: offsets_off out of bounds -> skipped")
            return 0

        f.seek(counts_off)
        counts = struct.unpack(f"<{stage_count}I", f.read(4 * stage_count))
        f.seek(offsets_off)
        arrays = [struct.unpack("<2I", f.read(8))[1] for _ in range(stage_count)]

        for i in range(stage_count):
            cnt = counts[i]
            arr_off = arrays[i]
            if cnt == 0 or arr_off == 0:
                continue
            if arr_off + 4 * cnt > file_size:
                print(f"    WARNING: {path}: stage[{i}] array out of bounds -> skipped")
                continue

            f.seek(arr_off)
            for _ in range(cnt):
                pos = f.tell()
                (auth_id,) = struct.unpack("<I", f.read(4))
                new_id = uid_map.get(auth_id)
                if new_id is None:
                    continue
                if not dry:
                    if not backed_up and not os.path.exists(path + ".bak"):
                        f.flush()
                        shutil.copy2(path, path + ".bak")
                        backed_up = True
                    f.seek(pos)
                    f.write(struct.pack("<I", new_id))
                patched += 1

    return patched


def render(cats, uids):
    lines = ["#A3DA__________", "# date time was eliminated."]

    for i, e in enumerate(cats):
        for field in sorted(e.keys(), key=lambda x: {"value": 0}.get(x, 9)):
            lines.append(f"category.{i}.{field}={e[field]}")
    lines.append(f"category.length={len(cats)}")

    order = {"category": 0, "org_uid": 1, "size": 2, "value": 3}
    for i, e in enumerate(uids):
        for field in sorted(e.keys(), key=lambda x: order.get(x, 9)):
            lines.append(f"uid.{i}.{field}={e[field]}")

    max_uid = max((int(e["org_uid"]) for e in uids), default=0)
    lines.append(f"uid.length={len(uids)}")
    lines.append(f"uid.max={max_uid}")
    return "\n".join(lines) + "\n", max_uid


def write_text_atomic(path, text):
    tmp_path = path + ".tmp"
    with open(tmp_path, "w", newline="\n", encoding="utf-8") as f:
        f.write(text)
    if os.path.exists(path) and not os.path.exists(path + ".bak"):
        shutil.copy2(path, path + ".bak")
    os.replace(tmp_path, path)


def build_parser():
    p = argparse.ArgumentParser(description="Auth3D merge and UID remapper.")
    p.add_argument("root", help="Root directory containing mod .bin files")
    p.add_argument("--merge", action="store_true", help="Merge all DBs into one file")
    p.add_argument("--base", type=int, default=DEFAULT_BASE, help=f"First remapped UID (default: {DEFAULT_BASE})")
    p.add_argument("--out", default=None, help=f"Output path for --merge (default: <root>/{OUT_NAME})")
    p.add_argument("--preserve-ids", action="store_true", help="Keep original UIDs when unused")
    p.add_argument("--dedupe", action="store_true", help="Deduplicate identical (category, value, size) entries in --merge mode")
    p.add_argument("--dry-run", action="store_true", help="Show planned changes without writing files")
    p.add_argument("--force", action="store_true", help="Write output even if duplicate UIDs are detected")
    return p


def main(argv):
    args = build_parser().parse_args(argv)
    root = args.root
    out = args.out if args.out else os.path.join(root, OUT_NAME)

    dbs, stages = find_inputs(root, exclude_path=out if args.merge else None)
    if not dbs:
        print(f"no *_auth_3d_db.bin under {root}")
        return 1

    print(f"{'DRY RUN - nothing written' if args.dry_run else 'writing'}   root={root}  base={args.base}")
    print(f"  Found {len(dbs)} auth db(s), {len(stages)} stage_data file(s)")

    parsed = [(p, *parse_db(p)) for p in dbs]
    max_old = max(
        (int(e["org_uid"]) for _, _, uids in parsed for e in uids.values() if "org_uid" in e),
        default=args.base - 1,
    )

    dense_ctr = args.base
    fresh_ctr = max(max_old + 1, args.base)
    used_uids = set()
    conflicts = []

    def alloc_uid():
        nonlocal dense_ctr, fresh_ctr
        if args.preserve_ids:
            while fresh_ctr in used_uids:
                fresh_ctr += 1
            val = fresh_ctr
            fresh_ctr += 1
            return val
        while dense_ctr in used_uids:
            dense_ctr += 1
        val = dense_ctr
        dense_ctr += 1
        return val

    unified_cats = []
    seen_cats = set()
    seen_resources = {}
    merged_uids = []
    per_file_maps = {}
    dir_to_dbs = {}
    groups = []

    for p, cats, uids in parsed:
        dir_to_dbs.setdefault(os.path.dirname(p), []).append(p)
        my_cats = [cats[k] for k in sorted(cats)]
        for c in my_cats:
            cv = c.get("value")
            if cv not in seen_cats:
                seen_cats.add(cv)
                unified_cats.append(dict(c))

        fmap = {}
        file_uids = []
        deduped_here = 0

        for u_idx in sorted(uids):
            e = dict(uids[u_idx])
            if "org_uid" not in e:
                continue
            old_uid = int(e["org_uid"])
            res_key = (e.get("category", ""), e.get("value", ""), e.get("size", ""))

            if args.merge and args.dedupe and res_key[1] and res_key in seen_resources:
                new_uid = seen_resources[res_key]
                deduped_here += 1
                if new_uid != old_uid:
                    if old_uid in fmap and fmap[old_uid] != new_uid:
                        conflicts.append((p, old_uid, fmap[old_uid], new_uid, res_key))
                    fmap[old_uid] = new_uid
                continue

            if old_uid <= KEEP_BELOW:
                new_uid = old_uid
            elif args.preserve_ids and old_uid not in used_uids:
                new_uid = old_uid
            else:
                new_uid = alloc_uid()

            used_uids.add(new_uid)
            if new_uid != old_uid:
                if old_uid in fmap and fmap[old_uid] != new_uid:
                    conflicts.append((p, old_uid, fmap[old_uid], new_uid, res_key))
                fmap[old_uid] = new_uid

            if args.merge and args.dedupe and res_key[1] and res_key not in seen_resources:
                seen_resources[res_key] = new_uid

            e["org_uid"] = str(new_uid)
            file_uids.append(e)
            merged_uids.append(e)

        per_file_maps[p] = fmap
        groups.append((p, my_cats, file_uids, fmap))
        extra = f", {deduped_here} deduped" if deduped_here else ""
        print(f"    + {p}: {len(my_cats)} cats, {len(uids)} uids, {len(fmap)} remapped{extra}")

    final_uids = merged_uids if args.merge else [u for _, _, fu, _ in groups for u in fu]
    uid_list = [int(e["org_uid"]) for e in final_uids]
    dup_count = len(uid_list) - len(set(uid_list))
    max_uid = max(uid_list, default=0)

    print(
        f"  -> check: {len(uid_list)} uids, {len(set(uid_list))} distinct, max={max_uid}"
        + ("  <-- DUPLICATE IDS" if dup_count else "  OK")
    )
    if conflicts:
        print(f"  -> WARNING: {len(conflicts)} old_uid collision(s) within single DB(s), e.g. {conflicts[:3]}")
        if not args.force:
            print("     Aborting; fix duplicate org_uid values or re-run with --force.")
            return 2
    if dup_count and not args.force:
        print(f"  -> ERROR: {dup_count} duplicate UID(s) in output; re-run with --force to override.")
        return 2

    # Write DB file(s) before mutating any stage_data.bin
    if not args.dry_run:
        if args.merge:
            blob, mx = render(unified_cats, merged_uids)
            write_text_atomic(out, blob)
            print(f"\n[OK] Merged -> {out} (cats={len(unified_cats)}, uids={len(merged_uids)}, max={mx})")
            print("     NOTE: Remove or disable the original *_auth_3d_db.bin files so the game does not double-load them.")
        else:
            for p, my_cats, my_uids, fmap in groups:
                blob, mx = render(my_cats, my_uids)
                write_text_atomic(p, blob)
                print(f"[OK] Rewrote {p} (cats={len(my_cats)}, uids={len(my_uids)}, max={mx}, {len(fmap)} remapped)")

    # Match and patch stage_data.bin files
    total_patched = 0
    for s_path in stages:
        candidate_db = re.sub(r"stage_data\.bin$", "auth_3d_db.bin", s_path)
        matched_map = per_file_maps.get(candidate_db)

        if matched_map is None:
            same_dir_dbs = dir_to_dbs.get(os.path.dirname(s_path), [])
            if len(same_dir_dbs) == 1:
                matched_map = per_file_maps[same_dir_dbs[0]]

        if matched_map is None:
            print(f"    {s_path}: no unique matching auth_3d_db -> skipped")
            continue

        n = patch_stage_data(s_path, matched_map, args.dry_run)
        total_patched += n
        verb = "would be patched" if args.dry_run else "patched"
        print(f"    {s_path}: {n} stage id(s) {verb}")

    print(f"  -> Total {total_patched} stage_data ID(s) {'would be ' if args.dry_run else ''}patched")
    if args.dry_run:
        print("\nDRY RUN complete - nothing written.")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))