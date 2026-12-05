#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Scores C++ jasmine_parity_main / jasmine_mozc_eval_main TSV output against
expected answers in <ref-dir>/<set>_report.json (and optional reference outputs)."""

import argparse
import collections
import json
import os
import sys


def half_width_digits(s: str) -> str:
    out = []
    for ch in s:
        o = ord(ch)
        if 0xFF10 <= o <= 0xFF19:
            out.append(chr(ord("0") + (o - 0xFF10)))
        else:
            out.append(ch)
    return "".join(out)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--tsv", required=True)
    ap.add_argument(
        "--ref-dir",
        required=True,
        help="Directory containing <ref-prefix><set>_report.json files",
    )
    ap.add_argument("--ref-prefix", default="")
    ap.add_argument("--ref-variant", default="")
    args = ap.parse_args()

    by_set: dict[str, list[tuple[str, str, int]]] = collections.defaultdict(list)
    with open(args.tsv, encoding="utf-8") as f:
        for line in f:
            line = line.rstrip("\r\n")
            if not line:
                continue
            s, item_id, out, us = line.split("\t")
            by_set[s].append((item_id, out, int(us)))

    total_n = 0
    total_correct = 0
    total_same = 0
    for set_name, rows in by_set.items():
        ref_path = os.path.join(args.ref_dir, f"{args.ref_prefix}{set_name}_report.json")
        with open(ref_path, encoding="utf-8") as f:
            rep = json.load(f)
        items = rep["items"]
        by_id = {it["id"]: it for it in items}
        correct = 0
        same = 0
        lat = []
        mismatches = []
        for item_id, out, us in rows:
            assert item_id in by_id, f"{set_name}: missing id {item_id}"
            ref = by_id[item_id]
            lat.append(us / 1000.0)
            exp = ref.get("expected") or []
            if half_width_digits(out) in exp:
                correct += 1
            if args.ref_variant and args.ref_variant in ref:
                if out == ref[args.ref_variant]:
                    same += 1
                elif len(mismatches) < 10:
                    mismatches.append((item_id, out, ref[args.ref_variant]))
        lat.sort()
        mean_ms = sum(lat) / max(len(lat), 1)
        p50 = lat[len(lat) // 2] if lat else 0.0
        p95 = lat[(len(lat) * 95) // 100] if lat else 0.0
        extra = f" same_as_ref={same}/{len(rows)}" if args.ref_variant else ""
        print(
            f"[{set_name:20s}] correct={correct:4d}/{len(rows):4d} ({100.0*correct/len(rows):5.2f}%)"
            f"{extra} mean={mean_ms:.2f}ms p50={p50:.2f}ms p95={p95:.2f}ms"
        )
        for mid, co, ro in mismatches:
            print(f"   diff {mid}: cpp={co} ref={ro}")
        total_n += len(rows)
        total_correct += correct
        total_same += same

    extra = f" same={total_same}/{total_n}" if args.ref_variant else ""
    print(f"[TOTAL               ] correct={total_correct:4d}/{total_n:4d} ({100.0*total_correct/max(total_n,1):5.2f}%){extra}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
