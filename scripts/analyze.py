import os
import re

SAMPLES = os.path.expanduser("~/mallob-logs/maxsat-runs-logs/sample2026.txt")
COSTS = os.path.expanduser("~/mallob-logs/maxsat-runs-logs/sample2026.costs.txt")
RUN_DIR = os.path.expanduser("~/mallob-logs/maxsat-runs-logs/655-CG2+1-4n")

LIMIT = 300.0
PAR2_TIMEOUT = 2 * LIMIT
RECOVER_LIMIT = 330.0
BC_RE = re.compile(r"(\d+\.\d+) \d+ CG: BC=(\d+) \((.*?)\)")
LB_RE = re.compile(r"^c ([0-9.]+) 0 (?:c )?CG: LB=(\d+)")
UB_RE = re.compile(r"^c ([0-9.]+) 0 (?:c )?CG: UB=(\d+)")
RECOUNT_RE = re.compile(r"MAXPRE cost recount: (\d+) -> (\d+)")
SRC_TYPES = ("initial", "init-srch", "reform-srch", "CG", "SIS", "final", "none", "other")

instances = [l.strip() for l in open(SAMPLES)]
opt_costs = [int(c) if c.isdigit() else None for c in open(COSTS).read().split()]
assert len(instances) == len(opt_costs)

n = n_opt = n_scored = 0
par_total = mse_total = tm_total = 0.0
source_counts = dict.fromkeys(SRC_TYPES, 0)
for i in range(1, len(instances) + 1):
    k = opt_costs[i - 1]
    path = os.path.join(RUN_DIR, str(i), "0", "log.0")
    if not os.path.exists(path) or os.path.getsize(path) == 0:
        source_counts["none"] += 1
        continue
    name = open(os.path.join(RUN_DIR, str(i), "instance.txt")).read().strip()
    assert not name or os.path.basename(name) == os.path.basename(instances[i - 1]), i

    t0 = 0.0
    is_opt = cost_shifted = finished = in_final = False
    par = PAR2_TIMEOUT
    bc, solutions = [], []
    solution = None
    lb = ub = None
    best_bc = None
    first_initial = True
    src = "none"
    for line in open(path, errors="replace"):
        if "MAXSAT final SAT call" in line:
            in_final = True
        m = BC_RE.search(line)
        if m and (best_bc is None or int(m.group(2)) < best_bc
                  or (m.group(3) == "initial" and first_initial and src == "SIS" and int(m.group(2)) == best_bc)):
            best_bc = int(m.group(2))
            label = m.group(3)
            if in_final:
                src = "final"
            elif label.startswith("REFORMULATED"):
                src = "init-srch" if label.split()[1] == "0" else "reform-srch"
            else:
                src = label if label in ("initial", "CG", "SIS") else "other"
        if m and m.group(3) == "initial":
            first_initial = False
        m = LB_RE.match(line)
        if m:
            lb = (float(m.group(1)), int(m.group(2)))
        m = UB_RE.match(line)
        if m:
            ub = (float(m.group(1)), int(m.group(2)))
        m = RECOUNT_RE.search(line)
        if m and m.group(1) != m.group(2):
            cost_shifted = True
        if finished:
            continue
        tok = line.split()
        try:
            t = float(next(x for x in tok if x != "c"))
        except (StopIteration, ValueError):
            continue
        if "Assuming application" in line:
            t0 = t
        if "MAXSAT Initial model has cost" in line and tok[-1].isdigit():
            solutions.append((t, int(tok[-1])))
        if "BC=" in line:
            x = next((x[3:] for x in tok if x.startswith("BC=")), None)
            if x is not None and x.lstrip("-").isdigit():
                bc.append((t, int(x)))
        if "MAXSAT" in line and "COST" in tok:
            j = tok.index("COST") + 1
            if j < len(tok) and tok[j].lstrip("-").isdigit():
                solution = int(tok[j])
                solutions.append((t, solution))
        if "OPTIMAL COST" in line:
            is_opt = True
            par = t - t0
            finished = True

    if not is_opt and lb and ub and lb[1] == ub[1] == k and max(lb[0], ub[0]) <= RECOVER_LIMIT:
        is_opt = True
        par = max(lb[0], ub[0]) - t0

    n += 1
    n_opt += is_opt
    par_total += par
    source_counts[src] += 1

    if k is not None:
        bc_ok = not cost_shifted and not (bc and solution is not None and bc[-1][1] != solution)
        mse = tm = 0.0
        for t, c in sorted(solutions + (bc if bc_ok else []), key=lambda p: p[0]):
            if c >= 0 and t - t0 < LIMIT:
                s = (k + 1) / (c + 1)
                tm += (1 - (t - t0) / LIMIT) * (s - mse)
                mse = s
        if solution is not None and solution >= 0 and (k + 1) / (solution + 1) > mse:
            times = [t for t, _ in bc + solutions if t - t0 < LIMIT]
            t = min(max(times) if times else t0 + LIMIT - 1e-6, t0 + LIMIT - 1e-6)
            s = (k + 1) / (solution + 1)
            tm += (1 - (t - t0) / LIMIT) * (s - mse)
            mse = s
        n_scored += 1
        mse_total += mse
        tm_total += tm

print(f"{'run':<28} {'opt':>4} {'PAR2':>6} {'MSE':>7} {'TM':>7} " + " ".join(f"{s:>11}" for s in SRC_TYPES))
print(f"{os.path.basename(RUN_DIR):<28} {n_opt:>4} {par_total / n:6.1f} {mse_total / n_scored:7.4f} {tm_total / n_scored:7.4f} "
      + " ".join(f"{source_counts[s]:>11}" for s in SRC_TYPES))
