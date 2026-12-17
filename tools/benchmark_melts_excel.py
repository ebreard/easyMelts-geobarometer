"""Benchmark easyMelts geobarometer pressures against MELTS_Excel (or any other reference).

    python benchmark_melts_excel.py name_summary.csv reference.csv [--tolerance 5] [--out name]

name_summary.csv is the summary written by easyMelts (the tab's Export, or geobarometer_cli).
reference.csv has one row per run computed with MELTS_Excel, with these columns (any order,
case ignored; docs/melts_excel_reference_template.csv is an empty copy):

    sample      the name of the analysis, as in the easyMelts input file
    fO2_offset  the fO2 value of the MELTS_Excel run (log units from the buffer)
    P3          pressure from the three-phase residual, MPa (P_3phase_MPa also accepted)
    P2          pressure from the two-phase residual, MPa (P_2phase_MPa also accepted)
    phases      optional, e.g. "quartz feldspar1 feldspar2": a warning is printed if easyMelts used others
    note        optional, copied to the output

Leave P3 or P2 blank when MELTS_Excel gave no pressure. Rows are paired by sample and offset; an
analysis that appears several times under the same name (the same glass name for several
analyses) is paired by its order among those, so keep the rows of each name in input order.
--by-row pairs row n of the reference with the n-th run of the summary instead.

Writes <out>_benchmark.csv (one row per pair, with the differences) and prints the statistics:
mean difference (easyMelts minus reference), mean and largest absolute difference, RMS, and the
runs where only one program found a pressure. The exit code is 1 when a difference is larger
than the tolerance (MPa) or a pressure is found by only one program, so the script can run in a
test.
"""
import argparse
import csv
import math
import sys

ALIASES = {
    "sample": ["sample", "name", "analysis", "run"],
    "offset": ["fo2_offset", "offset", "fo2", "fo2 offset", "fo2_value", "fo2 value", "delta qfm", "delta nno"],
    "p3": ["p3", "p_3phase_mpa", "p3 (mpa)", "p 3 phase", "p_3phase"],
    "p2": ["p2", "p_2phase_mpa", "p2 (mpa)", "p 2 phase", "p_2phase"],
    "phases": ["phases"],
    "note": ["note", "notes", "comment"],
}


def read(path):
    with open(path, newline="", encoding="utf-8-sig") as f:
        rows = list(csv.DictReader(f))
    if not rows:
        sys.exit("no rows in %s" % path)
    return rows


def column(row, key):
    lower = {k.strip().lower(): v for k, v in row.items() if k}
    for name in ALIASES[key]:
        if name in lower:
            return (lower[name] or "").strip()
    return None


def number(text):
    try:
        v = float(text)
        return v if math.isfinite(v) else None
    except (TypeError, ValueError):
        return None


def keyed(rows, sample_of, offset_of):
    """(sample, offset rounded to 0.001, occurrence) for each row, in order."""
    seen, keys = {}, []
    for r in rows:
        off = number(offset_of(r))
        base = (sample_of(r).strip(), None if off is None else round(off, 3))
        seen[base] = seen.get(base, 0) + 1
        keys.append(base + (seen[base],))
    return keys


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("summary", help="easyMelts name_summary.csv")
    ap.add_argument("reference", help="MELTS_Excel results, one row per run")
    ap.add_argument("--tolerance", type=float, default=5.0, help="largest accepted difference, MPa (default 5)")
    ap.add_argument("--by-row", action="store_true", help="pair the rows by their order instead of by sample and offset")
    ap.add_argument("--out", default=None, help="prefix of the output file (default: that of the summary)")
    a = ap.parse_args()

    easy, ref = read(a.summary), read(a.reference)
    for k in ("sample", "offset"):
        if column(ref[0], k) is None and not (a.by_row and k == "sample"):
            sys.exit("the reference file has no %s column (accepted names: %s)" % (k, ", ".join(ALIASES[k])))
    if column(ref[0], "p3") is None and column(ref[0], "p2") is None:
        sys.exit("the reference file has neither a P3 nor a P2 column")

    if a.by_row:
        pairs = [(easy[i] if i < len(easy) else None, r) for i, r in enumerate(ref)]
    else:
        ek = keyed(easy, lambda r: r["sample"], lambda r: r["fO2_offset"])
        rk = keyed(ref, lambda r: column(r, "sample") or "", lambda r: column(r, "offset"))
        index = dict(zip(ek, easy))
        pairs = [(index.get(k), r) for k, r in zip(rk, ref)]

    out_rows, diffs, bad = [], {"P3": [], "P2": []}, 0
    for e, r in pairs:
        sample = column(r, "sample") or (e["sample"] if e else "")
        row = {"sample": sample, "fO2_offset": column(r, "offset")}
        if e is None:
            row["status"] = "not in the easyMelts summary"
            bad += 1
            out_rows.append(row)
            print("%-30s %8s  not in the easyMelts summary" % (sample[:30], row["fO2_offset"]))
            continue
        status = []
        for kind, ecol, rkey in (("P3", "P_3phase_MPa", "p3"), ("P2", "P_2phase_MPa", "p2")):
            rv, ev = number(column(r, rkey)), number(e.get(ecol))
            row[kind + "_easyMelts"], row[kind + "_reference"] = e.get(ecol, ""), column(r, rkey) or ""
            if column(r, rkey) is None:
                continue
            if rv is None and ev is None:
                continue
            if rv is None or ev is None:
                status.append("%s only in %s" % (kind, "easyMelts" if rv is None else "reference"))
                bad += 1
                continue
            d = ev - rv
            row["d" + kind] = "%.1f" % d
            diffs[kind].append(d)
            if abs(d) > a.tolerance:
                status.append("%s differs by %.1f MPa" % (kind, d))
                bad += 1
        ph = column(r, "phases")
        used = " ".join(e.get("phase%d" % i, "") for i in (1, 2, 3)).split()
        if ph and ph.replace(",", " ").split() != used:
            status.append("phases: reference %s, easyMelts %s" % (ph, " ".join(used)))
        row["flags_3phase"], row["flags_2phase"] = e.get("flags_3phase", ""), e.get("flags_2phase", "")
        row["note"] = column(r, "note") or ""
        row["status"] = "; ".join(status) or "ok"
        out_rows.append(row)
        print("%-30s %8s  P3 %7s / %-7s  P2 %7s / %-7s  %s" % (sample[:30], row["fO2_offset"], row["P3_easyMelts"] or "-",
              row["P3_reference"] or "-", row["P2_easyMelts"] or "-", row["P2_reference"] or "-", row["status"]))

    print("\n(easyMelts / reference, MPa; differences are easyMelts minus reference)")
    for kind, d in diffs.items():
        if not d:
            continue
        rms = math.sqrt(sum(x * x for x in d) / len(d))
        print("%s: %d pairs, mean difference %+.2f, mean |difference| %.2f, RMS %.2f, largest |difference| %.2f MPa"
              % (kind, len(d), sum(d) / len(d), sum(abs(x) for x in d) / len(d), rms, max(abs(x) for x in d)))
    out = (a.out or (a.summary[:-12] if a.summary.endswith("_summary.csv") else a.summary.rsplit(".", 1)[0])) + "_benchmark.csv"
    fields = ["sample", "fO2_offset", "P3_easyMelts", "P3_reference", "dP3", "P2_easyMelts", "P2_reference", "dP2",
              "flags_3phase", "flags_2phase", "note", "status"]
    with open(out, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=fields, extrasaction="ignore")
        w.writeheader()
        w.writerows(out_rows)
    print("table in %s" % out)
    print("PASS" if bad == 0 else "FAIL: %d pressure(s) outside %.1f MPa or found by one program only" % (bad, a.tolerance))
    return 0 if bad == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
