# Core-Boosting Massively Parallel Solution-Improving Search for Maximum Satisfiability

Solver source code, benchmark lists, configurations, solver logs and results for the paper.

## Table of Contents
1. [Folder Structure](#folder-structure)
2. [Building Mallob](#building-mallob)
3. [Configurations](#configurations)
4. [Analyzing the logs](#analyzing-the-logs)
5. [Result files](#result-files)
6. [Benchmarks](#benchmarks)
7. [Baseline solvers](#baseline-solvers)


## Folder Structure

├── **mallob/** — Source code of the solver as used in the experiments  
├── **benchmarks/** — Instance lists, MSE 2026 cost tables, the reference costs used for scoring, and the script that drew the sample  
├── **scripts/analyze.py** — Analyzes the logs of one run  
├── **results/** — One `<run>.csv` per run of the experiments, with one row per instance  
├── **logs/** — One `<run>.tar.xz` per run with the solver log of every instance  
└── **supplement.pdf** — Supplementary material of the paper: detailed pseudocodes of core-guided and solution-improving search  

## Building Mallob
With MPI, CMake, a Rust toolchain (cargo), curl and unzip installed, run from the repository root:
```
cd mallob
CC=$(which mpicc) CXX=$(which mpicxx) bash scripts/setup/cmake-make.sh build \
  -DMALLOB_ASSERT=1 -DMALLOB_LOG_VERBOSITY=2 \
  -DMALLOB_APP_SAT=1 -DMALLOB_APP_INCSAT=1 -DMALLOB_APP_MAXSAT=1 \
  -DMALLOB_APP_SMT=0 -DMALLOB_APP_SATWITHPRE=0 -DMALLOB_APP_PALRUPCHECK=0 -DMALLOB_APP_KMEANS=0 -DMALLOB_APP_SATCNC=0 \
  -DMALLOB_BUILD_IMPCHECK=0 -DMALLOB_BUILD_CHECKER=0 \
  -DMALLOB_USE_CADICAL=1 -DMALLOB_USE_RUSTSAT=1 -DMALLOB_USE_MAXPRE=1 \
  -DMALLOB_USE_MINISAT=0 -DMALLOB_USE_KISSAT=0 -DMALLOB_USE_LINGELING=0 -DMALLOB_USE_SATSUMA=0 \
  -DMALLOB_USE_JEMALLOC=0 -DMALLOB_USE_ASAN=0
```
The binary is `mallob/build/mallob`.

## Configurations
All of our runs share the options
```
RDMAV_FORK_SAFE=1 mpiexec -n <4 × nodes> --bind-to core --map-by numa build/mallob \
  -mono-app=MAXSAT -mono=<instance.wcnf.xz> -jwl=<time limit> -T=<time limit + 30> -wam=60000 -pre-cleanup=1 -q=1 \
  -log=<log dir> -s2f=<log dir>/model -os=1 -v=2 -iff=0 -cm=1 -pph=4 -mlpt=20000000 -t=12 \
  -rs=0 -jc=2 -satsolver=C -isp=1 -seed=86543 -cjc=1
```

The core-boosted configurations share the options

```
CG = -maxsat-cg=1 -maxsat-cg-heuristic=3 -maxsat-cg-threshold=15 -maxsat-cg-first-launches=2
     -maxsat-cg-stratification=1 -maxsat-cg-hardening=1 -maxsat-cg-share-vars=1 -maxsat-harden-ub=1
```

| Paper label | Configuration options |
|---|---|
| `k2` | `-maxsat-cg=0 -maxsat-searchers=2 -maxpre-timeout-post=5 -maxsat-focus-period=30 -adc=1 -g=0.1` |
| `k2 + cg portfolio` | `CG -maxsat-cg-distributed=1 -maxsat-searchers=2 -maxsat-cg-launches=0 -maxpre-timeout-post=5 -maxsat-cg-share-bounds=0 -maxsat-cg-cross-group=0` |
| `k2+0 cg` | `CG -maxsat-cg-distributed=1 -maxsat-searchers=2 -maxsat-cg-launches=0 -maxpre-timeout-post=5` |
| `k2+1 cg` | `CG -maxsat-cg-distributed=1 -maxsat-searchers=3 -maxsat-cg-launches=1 -maxpre-timeout-post=5` |
| `k2+1 cg -- seq` | as `k2+1 cg`, with `-maxsat-cg-distributed=0` |
| `k2+1 cg -- no XXS` | as `k2+1 cg`, plus `-maxsat-cg-cross-group=0` |
| `k2+1 cg -- no added MaxPRE` | as `k2+1 cg`, with `-maxpre-timeout-post=0` |
| `k2+3 cg` | `CG -maxsat-cg-distributed=1 -maxsat-searchers=5 -maxsat-cg-launches=1 -maxpre-timeout-post=5` |
| `k2+3 cg -- no XXS` | as `k2+3 cg`, plus `-maxsat-cg-cross-group=0` |
| `k2+3×2 cg` | `CG -maxsat-cg-distributed=1 -maxsat-searchers=8 -maxsat-cg-launches=2 -maxpre-timeout-post=5` |
| `k2+6 cg` | `CG -maxsat-cg-distributed=1 -maxsat-searchers=8 -maxsat-cg-launches=1 -maxpre-timeout-post=5` |

Run `build/mallob --help` for a description of every option.


## Analyzing the logs
`scripts/analyze.py` analyzes the logs of one Mallob run and prints the number of optima, the PAR-2 score, the MSE and TM scores and the source of the final best solution. The script reads its inputs from three paths at its top, which have to be set to the instance list, the cost list and the unpacked run directory (`SAMPLES`, `COSTS`, `RUN_DIR`).

Each archive in `logs/` unpacks to a directory `<run>/` with one subdirectory `<i>/` per instance, where `<i>` is the line number of the instance in its instance list. It holds the instance name in `instance.txt` and the solver log of rank 0 in `0/log.0`. For example, to analyze the run `m4-k2+1-cg`, unpack it:
```
mkdir -p unpacked
tar xJf logs/m4-k2+1-cg.tar.xz -C unpacked
```
set the paths at the top of `scripts/analyze.py` to
```
SAMPLES = "benchmarks/sample2026.txt"
COSTS = "benchmarks/sample2026.refcosts.txt"
RUN_DIR = "unpacked/m4-k2+1-cg"
```
and run `python3 scripts/analyze.py` from the repository root. It prints
```
run                           opt   PAR2     MSE      TM     initial   init-srch reform-srch          CG         SIS       final        none       other
m4-k2+1-cg                    340  277.8  0.9064  0.8495          37         204         136         207           0           0          16           0
```


## Result files
Each file in `results/` has one row per instance with a log:

|Column|Description|
|-|-|
|`index`|Line number of the instance in its instance list|
|`instance`|Instance file name|
|`optimal`|1 if an optimum was found and proven within the time limit|
|`recovered`|1 if the proof was recovered from the final bounds in the log|
|`cost`|Cost of the best solution found (empty if none)|
|`par2`|Time to the optimality proof in seconds, or twice the time limit|
|`mse`, `tm`|MSE and time-aware MSE score of the instance against its reference cost (empty without a reference cost)|
|`source`|Component that found the final best solution: `initial` (first model), `init-srch` (SIS on the input instance), `reform-srch` (SIS on a reformulation), `CG` (core-guided search), `SIS` (MallobMax searchers), `final` (final SAT call), `none`|

The files `uwr-*.csv` and `aperture-*.csv` contain the baselines. Their `optimal` and `par2` columns come from the solver's exit status and wall-clock time, and an optimum counts if it was reported within 330 s. UWrMaxSAT has no anytime scores.


## Benchmarks
|File|Description|
|-|-|
|`instances2026.txt`, `costs2026.csv`|The 1216 instances of the MSE 2026 exact track (609 weighted, 607 unweighted, 98 families) with their best known and optimal costs from MSE 2026|
|`sample2026.txt`, `sample2026.costs.txt`|The 600-instance stratified sample (300 weighted, 300 unweighted) and the MSE 2026 best known cost per line|
|`control2026.txt`, `control2026.costs.txt`|The remaining 616 instances (309 weighted, 307 unweighted)|
|`open-sample.txt`, `open-control.txt`|The 126 and 138 instances without a proven optimum in MSE 2026|
|`reference-costs.csv`, `*.refcosts.txt`|The reference costs used for the MSE and TM scores: the lowest cost reported in MSE 2026 or found in any of our runs|
|`sample_mse2026.py`|Draws the sample from `instances2026.txt` and `costs2026.csv`; reproduces `sample2026.txt`|


## Baseline solvers
We ran the MSE 2026 versions of [UWrMaxSAT](https://maxsat-evaluations.github.io/2026/) (exact track) and Aperture-KBG (anytime track) sequentially, on the decompressed instance, with a memory limit of 20 GB:

```
uwrmaxsat [-no-bin] -no-par -maxpre-time=60 -scip-cpu=900 -scip-cpu-add=400 -m -bm -cpu-lim=300 -mem-lim=20000 <instance.wcnf>
aperture_static <instance.wcnf> -v 1 opti -i
```
