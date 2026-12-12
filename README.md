# Astra Chess 0.9byClaude

This is the `by-Claude` line of Astra Chess: the 0.9 release plus the search, transposition-table, NNUE, build
and UCI work done with Claude. The original 0.9 stays on the `main` branch.

A UCI chess engine in C++17, developed in the spirit of
[Stockfish](https://github.com/official-stockfish/Stockfish), [Velvet](https://github.com/mhonert/velvet-chess)
and [Winter](https://github.com/rosenthj/Winter). Licensed under **GPL-3.0-or-later** (see `LICENSE`, `NOTICE.md`).

**No absolute Elo rating is claimed.** Strength has only been measured against earlier Astra versions; see
[`docs/ELO.md`](docs/ELO.md) for how to measure an absolute estimate (e.g. against Stockfish `UCI_Elo`).
In particular, nothing in this repository demonstrates a rating of 2900 or any other specific value.

## Use it in a GUI (En Croissant, Arena, CuteChess, ...)

Astra Chess speaks standard UCI. Build it (`make`) or download a binary from the GitHub *Releases* page
(built by CI for Linux, Windows and macOS), then add it as a **local UCI engine** in your GUI.
Supports `Threads` (multi-core search), `MultiPV` analysis, `Hash`, `Move Overhead`, `Ponder` (thinking on the
opponent's time) and `UCI_LimitStrength` / `UCI_Elo` (a weaker opponent for human players). Details: [`docs/GUI.md`](docs/GUI.md).

Which binary to download: the x86-64 binaries need a CPU with AVX2 (Intel Haswell / AMD Zen or newer, roughly 2013+).
On an older CPU, or if the engine exits with "illegal instruction", use the `-compat` build
(`astra-windows-x86_64-compat.exe`, `astra-linux-x86_64-compat`), which only needs SSE2 and is slower.

## Build and run

```bash
make            # x86-64: AVX2 build | make ARCHFLAGS=  (SSE2 only) | make native | make static
build.bat       # Windows with Visual Studio Build Tools (MSVC)
make test       # self-test + UCI protocol tests
./astra         # speaks UCI
./astra --bench 9
./astra --perft 5
```

## What's new in 0.9byClaude (compared with 0.9)

| Area | Change |
|------|--------|
| **Search** | Per-ply search stack, continuation history (1/2/4/6 plies), razoring, ProbCut, internal iterative reduction, multi-cut and double extensions, more pruning (history, futility, SEE, late-move, evasion, delta), correction history also in quiescence |
| **Time management** | Separate soft and hard limits; soft limit scaled by best-move stability |
| **Transposition table** | 64-byte clusters of 4 slots (one cache line) with prefetch, PV flag and ageing; parallel clear for large hashes |
| **NNUE** | Network format v2 (SCReLU, output buckets, hidden layer up to 1024), AVX2 inference, networks can be compiled into the binary |
| **Rules** | Checkmate on the 100th half-move now wins instead of being scored as a 50-move draw |
| **UCI** | Real pondering (`Ponder`, `go ponder`, `ponderhit`); `UCI_LimitStrength` / `UCI_Elo` (800-2400, uncalibrated) for weaker play |
| **Builds** | AVX2 by default, SSE2-only `-compat` release binaries for older CPUs, MSVC `build.bat` |
| **Tests / CI** | UCI tests wait for `bestmove` instead of fixed sleeps, bench node-count signature, UCI suite under ASan/UBSan and ThreadSanitizer |

Full list: [`CHANGELOG.md`](CHANGELOG.md). Earlier versions: Lazy SMP, singular extensions, capture history, NNUE
toolchain, Texel tuning.

## Measured results (all against earlier Astra versions, single core)

| Test | Games | Result | Note |
|------|-------|--------|------|
| **0.9byClaude vs 0.9** (`by-Claude` 59761bd vs `main` 1664029), 5 s + 0.05 s, 3 games in parallel on 4 cores | 1200 | +721 =368 -111 | **about +195 Elo, 95% CI +178..+213, LOS 100%** |
| 0.9 vs 0.8-equivalent (legacy TT, no correction history, old time management), 40 ms/move | 160 | +42 =82 -36 | about +13 Elo, 95% CI -25..+51, LOS 75% (**not statistically confirmed**; no regression detected) |
| 0.8 candidate (singular extensions + capture history) vs 0.7 | 249 | +86 =97 -66 | about +28 Elo, 95% CI -6..+62 (not confirmed) |
| Texel-tuned weights vs untuned | 194 | +88 =41 -65 | about +41 Elo, 95% CI -2..+86, LOS ~97% (not yet confirmed) |

The 0.9 baseline was built from the 0.9 sources with the three 0.9 changes disabled, not from the original 0.8
binary. Self-play against a close relative overstates real gains, short time controls favour different ideas than
long ones, and nothing here anchors the engine to a rated scale.

## Using several cores

Set `Threads` to the number of physical cores (e.g. 6-8) in your GUI, and `Hash` to 256-1024 MB for long games.
To measure the benefit on your machine: `python tools/match.py ./astra ./astra --opt1 Threads=4 --opt2 Threads=1 --games 200 --movetime 100` (concurrency 1, so the engines do not fight for cores).

## Building a better NNUE network (the biggest lever for real strength)

```bash
python tools/make_net.py ./astra --procs 6 --games-per-proc 9000 --depth 6 --hidden 128 --epochs 40 --match 200
```
Runs in about an hour on 8 cores, produces `nnue_work/net.nnue`, and plays net-vs-classical. Use the net only if it wins.
Reaching a high rating needs a network trained on tens to hundreds of millions of positions (see `docs/NNUE.md`).

## Reproducing the tuning

```bash
./astra --datagen 3000 7 77 data.txt          # ~10 min: games at depth 7 -> quiet positions + results
./astra --tune data.txt 6 tuned_params.txt    # coordinate descent, resumable
```
The shipped values are in `tools/tuned_params.txt`.

## Measuring strength

```bash
cp astra astra-old                                   # build the baseline first
python3 tools/match.py ./astra ./astra-old --games 1000 --movetime 100 --concurrency 4 --sprt 0 10
```

## Known limitations

* Standard chess only (no Chess960), no Syzygy, no `searchmoves`.
* SEE does not exclude absolutely pinned recapturers; promotions/en passant count as neutral.
* Some tuned weights are odd (e.g. a negative 2nd-rank passed-pawn middlegame bonus); they fit the data but are
  unproven in long games.
* The default build targets AVX2 (Haswell, 2013+) on x86-64; use the `-compat` release binaries or `make ARCHFLAGS=`
  on older CPUs.
* `UCI_Elo` is a rough guess, not calibrated against rated players.
* The classical evaluation is simple; no trained NNUE network is bundled (a first net trained on 1.5M positions was
  not proven stronger). Absolute strength is unmeasured.

## Roadmap

1. Scale up NNUE: tens of millions of positions, king-bucketed features; validate by games.
2. SPSA tuning of search constants; longer-time-control validation on a multi-core machine.
3. Gauntlet against rated engines to get an Elo anchor (and to calibrate `UCI_Elo`); Syzygy.
