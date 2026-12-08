# Changelog

## 0.9byClaude
Released from the `by-Claude` branch; the original 0.9 stays on `main`. No absolute strength is claimed (see README
and `docs/ELO.md` for the match against 0.9).
* Rules: a checkmate delivered on the 100th half-move takes precedence over the 50-move rule (the search used to
  miss a mate in 1 at half-move 99).
* UCI: real pondering - `Ponder` option, `go ponder` no longer acts like `go infinite`, `ponderhit` starts the clock
  and applies the time limits, no `bestmove` is sent while pondering.
* UCI: `UCI_LimitStrength` / `UCI_Elo` (800-2400) cap the depth and pick among 4 candidate moves with level-dependent
  noise; `go infinite` analysis stays at full strength. The Elo scale is uncalibrated.
* Release: SSE2-only `-compat` binaries for Linux and Windows next to the AVX2 ones; `make static` / `make native`
  no longer race `clean` under `make -j`.
* Tests/CI: UCI tests wait for `bestmove` instead of sleeping (`ASTRA_TEST_SLOWDOWN` for slow runners), bench
  node-count signature (`tests/bench_signature.txt`), UCI suite under ASan/UBSan and a ThreadSanitizer job.
* Search: per-ply search stack (`Stack`), continuation history over the last 1/2/4/6 plies, razoring, ProbCut,
  internal iterative reduction, multi-cut and double extensions in singular search, history/futility/SEE/late-move
  pruning tuned per depth, evasion pruning and delta pruning in quiescence, correction history applied in quiescence too.
* Time management: separate soft/hard limits, soft limit scaled by best-move stability; `softNodes` limit for data generation.
* Transposition table: 64-byte clusters of 4 slots (one cache line), 5-bit generation, PV flag, prefetch on make move,
  replacement "same key > empty > lowest depth - 8 * age"; `clear()` runs in parallel for large hash sizes.
* NNUE: format `ASTN` v2 (SCReLU activation, up to 8 output buckets by piece count, hidden layer up to 1024),
  v1 networks still load; AVX2 inference and accumulator updates; evaluation fades towards a draw with the 50-move
  counter; a network can be compiled into the binary (`tools/embed_net.py`, `EvalFile=<embedded>`).
* Trainer: defaults `hidden=256 epochs=20 lambda=0.75 lr=0.002 buckets=8`; `tools/make_net.py` gains `--buckets`/`--lr`.
* Build: x86-64 builds use `-mavx2 -mbmi -mpopcnt` by default (`make ARCHFLAGS=` for SSE2 only); MSVC support
  (`build.bat`, intrinsics in `bitboard.h`, binary stdout on Windows).
* Tools: `legalmoves` UCI helper used by `tools/match.py` for randomised openings; `BIN=` override in `tests/uci_test.sh`.
* Self-tests: TT test adapted to 4-way clusters.

## 0.9
Search/infrastructure release. No absolute strength is claimed (see README).
* Transposition table: 2-way buckets with 6-bit ageing and depth/age-based replacement (stale entries from earlier
  searches no longer block fresh ones); `newSearch()` per move; `hashfull` counts current-age entries.
* Pawn-structure correction history: the search learns the systematic error of the static evaluation per pawn
  structure and applies it to pruning decisions (raw evaluation is what is stored in the TT).
* Time management: soft limit scaled by best-move stability and score drops between iterations.
* Self-tests: new TT test (bucketing, eviction, ageing), Scholar's-mate search test; UCI suite updated to 0.9.

## 0.8
Lazy SMP (`Threads` option) with a lock-free shared transposition table, singular extensions, capture history,
`tools/make_net.py` (one-command NNUE pipeline), SMP tests in the UCI suite.

## 0.7
Built-in NNUE trainer (`--train-nnue`), self-play data now includes search scores, NNUE docs with training lessons
(validation must hold out whole games), trainer smoke test in the UCI test suite.

## 0.6
GUI compatibility (MultiPV, Move Overhead, CRLF-safe UCI, serialised output, release binaries in CI), GPL-3.0-or-later
licence, new evaluation terms (threats, outposts, king safety), Texel-tuned weights, TT in quiescence, countermove and
continuation history, IIR, `--datagen` / `--tune`.

## 0.5
Bitboards + magic bitboards, incremental Zobrist, SEE, NNUE architecture (inference, file format, incremental
accumulators), match runner with Elo/LOS/SPRT, expanded self-tests, CI, multi-file source layout.

## 0.4
Aspiration windows, 0x88 edge-wrap fixes, en-passant unmake fix, perft regression suite.

## 0.3 / 0.2 / 0.1
Search heuristics, timed asynchronous UCI search, initial engine.
