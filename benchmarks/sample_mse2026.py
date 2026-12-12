#!/usr/bin/env python3
import csv, os, random

SEED = 20261003
N = 300  # instances per kind (weighted / unweighted)
rng = random.Random(SEED)


def instance_hash(path):
    # "/.../abc123.wcnf.xz" -> "abc123"
    filename = os.path.basename(path)
    return filename.split(".")[0]


def instance_kind(path):
    if "/weighted-2026/" in path:
        return "W"
    else:
        return "U"


rows = {}
with open("costs2026.csv") as f:
    for row in csv.DictReader(f):
        rows[row["hash"]] = row

paths = []
with open("instances2026.txt") as f:
    for line in f:
        line = line.strip()
        if line != "":
            paths.append(line)
paths.sort()

strata = {} # (kind, family) -> list of paths
for p in paths:
    family = rows[instance_hash(p)]["family"]
    key = (instance_kind(p), family)
    if key not in strata:
        strata[key] = []
    strata[key].append(p)

sample = []
for kind in ["W", "U"]:
    keys = []
    for s in strata:
        if s[0] == kind:
            keys.append(s)
    keys.sort()

    total = 0
    for s in keys:
        total += len(strata[s])

    exact = {}
    quota = {}
    for s in keys:
        exact[s] = N * len(strata[s]) / total
        quota[s] = int(exact[s])

    assigned = 0
    for s in keys:
        assigned += quota[s]
    rest = N - assigned

    candidates = []
    for s in keys:
        remainder = exact[s] - quota[s]
        candidates.append((-remainder, rng.random(), s))
    candidates.sort()  # largest remainder first
    for i in range(rest):
        s = candidates[i][2]
        quota[s] += 1

    assigned = 0
    for s in keys:
        assigned += quota[s]
    assert assigned == N

    for s in keys:
        chosen = rng.sample(strata[s], quota[s])
        for p in chosen:
            sample.append(p)

rng.shuffle(sample)

with open("sample2026.txt", "w") as f:
    for p in sample:
        f.write(p + "\n")
with open("sample2026.costs.txt", "w") as f:
    for p in sample:
        f.write(rows[instance_hash(p)]["best_known_cost"] + "\n")

num_w = 0
num_u = 0
num_unknown = 0
for p in sample:
    if instance_kind(p) == "W":
        num_w += 1
    else:
        num_u += 1
    if rows[instance_hash(p)]["best_known_cost"] == "unknown":
        num_unknown += 1

print("total %d (W %d, U %d), unique %d, seed %d" % (len(sample), num_w, num_u, len(set(sample)), SEED))
print("unknown best-known cost:", num_unknown)
