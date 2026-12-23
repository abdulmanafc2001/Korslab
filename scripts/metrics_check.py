#!/usr/bin/env python3
"""Fetch a Prometheus text exposition, check it strictly and evaluate an expression on it.

    scripts/metrics_check.py URL [EXPR]

The checks match controlplane/internal/metrics.Parse: HELP/TYPE before each family's
samples, every family's samples together, no duplicate series, counters named _total and
never negative, histogram buckets cumulative with a +Inf bucket equal to _count. A
failed check exits 1.

EXPR is Python with these helpers (labels as keyword arguments):
    get(name, **labels)    value of one series (KeyError if missing)
    has(name, **labels)    whether the series exists
    total(name, **labels)  sum over every series of name whose labels include these
    count(name, **labels)  number of such series
    types[name]            the family's TYPE
The result is printed; with no EXPR the number of series is printed.
"""
import math
import re
import sys
import urllib.request

NAME = re.compile(r"^[a-zA-Z_:][a-zA-Z0-9_:]*$")
SAMPLE = re.compile(r"^([a-zA-Z_:][a-zA-Z0-9_:]*)(\{.*\})? (\S+)$")
LABEL = re.compile(r'([a-zA-Z_][a-zA-Z0-9_]*)="((?:[^"\\]|\\.)*)"(,|$)')


def die(msg):
    print(f"metrics_check: {msg}", file=sys.stderr)
    sys.exit(1)


def value(s):
    special = {"+Inf": math.inf, "-Inf": -math.inf, "NaN": math.nan}
    return special[s] if s in special else float(s)


def labels_of(s, line):
    out = {}
    if not s:
        return out
    body = s[1:-1]
    pos = 0
    while pos < len(body):
        m = LABEL.match(body, pos)
        if not m:
            die(f"line {line}: bad labels {s}")
        k = m.group(1)
        if k in out:
            die(f"line {line}: repeated label {k}")
        out[k] = re.sub(r"\\(.)", lambda x: "\n" if x.group(1) == "n" else x.group(1), m.group(2))
        pos = m.end()
    return out


def parse(text):
    types, series, done, cur = {}, {}, set(), None
    for i, ln in enumerate(text.splitlines(), 1):
        if not ln:
            continue
        if ln.startswith("#"):
            f = ln.split(" ", 3)
            if len(f) < 3 or f[1] not in ("HELP", "TYPE"):
                continue
            name = f[2]
            if not NAME.match(name):
                die(f"line {i}: bad name {name}")
            if name != cur:
                if name in done:
                    die(f"line {i}: family {name} appears twice")
                if cur:
                    done.add(cur)
                cur = name
            if f[1] == "TYPE":
                if name in types:
                    die(f"line {i}: second TYPE for {name}")
                types[name] = f[3]
            continue
        m = SAMPLE.match(ln)
        if not m:
            die(f"line {i}: bad sample {ln!r}")
        sname, lab, val = m.group(1), labels_of(m.group(2), i), value(m.group(3))
        fam = sname
        for suf in ("_bucket", "_sum", "_count"):
            if sname.endswith(suf) and types.get(sname[: -len(suf)]) == "histogram":
                fam = sname[: -len(suf)]
        if fam not in types:
            die(f"line {i}: {sname} without TYPE")
        if fam != cur:
            die(f"line {i}: sample of {fam} inside family {cur}")
        if types[fam] == "counter" and (not fam.endswith("_total") or val < 0 or val != val):
            die(f"line {i}: bad counter {sname} = {val}")
        key = (sname, tuple(sorted(lab.items())))
        if key in series:
            die(f"line {i}: duplicate series {sname}{lab}")
        series[key] = val
    hist = {}
    for (sname, lab), val in series.items():
        for suf in ("_bucket", "_count"):
            base = sname[: -len(suf)]
            if sname.endswith(suf) and types.get(base) == "histogram":
                d = dict(lab)
                le = d.pop("le", None)
                h = hist.setdefault((base, tuple(sorted(d.items()))), {"b": {}, "c": None})
                if suf == "_count":
                    h["c"] = val
                else:
                    if le is None:
                        die(f"{sname}{lab}: bucket without le")
                    h["b"][value(le)] = val
    for key, h in hist.items():
        bs = sorted(h["b"])
        if not bs or bs[-1] != math.inf:
            die(f"{key}: no +Inf bucket")
        if any(h["b"][bs[j]] < h["b"][bs[j - 1]] for j in range(1, len(bs))):
            die(f"{key}: buckets not cumulative")
        if h["c"] != h["b"][math.inf]:
            die(f"{key}: _count {h['c']} != +Inf bucket {h['b'][math.inf]}")
    return types, series


def main():
    if len(sys.argv) < 2:
        die("usage: metrics_check.py URL [EXPR]")
    with urllib.request.urlopen(sys.argv[1], timeout=20) as r:
        ct = r.headers.get("Content-Type", "")
        if not ct.startswith("text/plain; version=0.0.4"):
            die(f"content type {ct!r}")
        text = r.read().decode()
    types, series = parse(text)

    def match(lab, want):
        d = dict(lab)
        return all(d.get(k) == v for k, v in want.items())

    def get(name, **kw):
        return series[(name, tuple(sorted(kw.items())))]

    def has(name, **kw):
        return (name, tuple(sorted(kw.items()))) in series

    def total(name, **kw):
        return sum(v for (n, lab), v in series.items() if n == name and match(lab, kw))

    def count(name, **kw):
        return sum(1 for (n, lab) in series if n == name and match(lab, kw))

    if len(sys.argv) < 3 or not sys.argv[2].strip():
        print(len(series))
        return
    env = {"get": get, "has": has, "total": total, "count": count, "types": types, "math": math}
    print(eval("(" + sys.argv[2] + "\n)", env))  # parenthesized: multi-line expressions


if __name__ == "__main__":
    main()
