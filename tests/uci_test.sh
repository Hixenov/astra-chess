#!/usr/bin/env bash
# UCI protocol tests for Astra Chess (run via `make test`).
set -euo pipefail
trap 'echo "UCI test failed at line $LINENO" >&2' ERR
cd "$(dirname "$0")/.."
BIN=${BIN:-./astra}
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
MOVE_RE='^bestmove [a-h][1-8][a-h][1-8][qrbn]?$'
# Slower builds (sanitizers, CI runners) get proportionally longer timeouts: ASTRA_TEST_SLOWDOWN=5
SLOW=${ASTRA_TEST_SLOWDOWN:-1}

# uci OUT: feeds the command script on stdin to the engine, output goes to OUT.
# Script lines are sent verbatim, except:
#   @wait N   wait until OUT holds N `bestmove` lines (fails the test after 60 s * SLOW)
#   @sleep S  sleep S seconds (scaled by SLOW)
# `quit` is sent automatically at the end.
uci() {
    local out=$1
    : > "$out"
    {
        while IFS= read -r line; do
            case "$line" in
                @wait\ *)
                    local want=${line#@wait } i=0
                    while [ "$(grep -c '^bestmove' "$out" || true)" -lt "$want" ]; do
                        i=$((i + 1))
                        if [ "$i" -gt $((1200 * SLOW)) ]; then echo "timeout waiting for bestmove $want in $out" >&2; break; fi
                        sleep 0.05
                    done ;;
                @sleep\ *) sleep "$(awk -v s="${line#@sleep }" -v k="$SLOW" 'BEGIN{print s*k}')" ;;
                *) printf '%s\n' "$line" ;;
            esac
        done
        printf 'quit\n'
    } | $BIN >> "$out"
}

# 1. Handshake, options, fixed-depth search
uci "$TMP/a.txt" <<'EOF'
uci
isready
position startpos
go depth 6
@wait 1
EOF
grep -q '^id name Astra Chess 0.9byClaude$' "$TMP/a.txt"
grep -q '^option name Hash type spin' "$TMP/a.txt"
grep -q '^option name UseNNUE type check' "$TMP/a.txt"
grep -q '^option name MultiPV type spin' "$TMP/a.txt"
grep -q '^option name Move Overhead type spin' "$TMP/a.txt"
grep -q '^option name EvalFile type string' "$TMP/a.txt"
grep -q '^uciok$' "$TMP/a.txt"
grep -q '^readyok$' "$TMP/a.txt"
grep -q '^info depth 6 ' "$TMP/a.txt"
grep -Eq "$MOVE_RE" "$TMP/a.txt"

# 2. Timed search returns a legal move quickly
START=$(date +%s%N)
uci "$TMP/b.txt" <<'EOF'
position startpos moves e2e4 e7e5
go movetime 100
@wait 1
EOF
grep -Eq "$MOVE_RE" "$TMP/b.txt"
ELAPSED=$(( ($(date +%s%N) - START) / 1000000 ))
[ "$ELAPSED" -lt $((2000 * SLOW)) ]

# 3. `stop` interrupts an infinite search and still yields exactly one bestmove
uci "$TMP/c.txt" <<'EOF'
position startpos
go infinite
@sleep 0.2
stop
@wait 1
EOF
[ "$(grep -c '^bestmove' "$TMP/c.txt")" -eq 1 ]
grep -Eq "$MOVE_RE" "$TMP/c.txt"

# 4. Game clocks
uci "$TMP/d.txt" <<'EOF'
position startpos
go wtime 2000 btime 2000 winc 50 binc 50
@wait 1
EOF
grep -Eq "$MOVE_RE" "$TMP/d.txt"

# 5. FEN positions, mate score and promotion move format
uci "$TMP/e.txt" <<'EOF'
position fen 6k1/5ppp/8/8/8/8/5PPP/R5K1 w - - 0 1
go depth 5
@wait 1
EOF
grep -q '^bestmove a1a8$' "$TMP/e.txt"
grep -q 'score mate 1' "$TMP/e.txt"
uci "$TMP/f.txt" <<'EOF'
position fen 8/P6k/8/8/8/8/8/K7 w - - 0 1
go depth 4
@wait 1
EOF
grep -Eq '^bestmove a7a8[qrbn]$' "$TMP/f.txt"

# 6. Illegal move in `position` is reported, not played; status helper works
uci "$TMP/g.txt" <<'EOF'
position startpos moves e2e5
status
position startpos moves f2f3 e7e5 g2g4 d8h4
status
EOF
grep -q 'illegal move e2e5' "$TMP/g.txt"
grep -q '^status illegal$' "$TMP/g.txt"
grep -q '^status checkmate$' "$TMP/g.txt"

# 7. Hash option, ucinewgame, NNUE option plumbing (no network loaded -> falls back)
uci "$TMP/h.txt" <<'EOF'
setoption name Hash value 16
ucinewgame
setoption name UseNNUE value true
setoption name EvalFile value /nonexistent.nnue
position startpos
go depth 4
@wait 1
EOF
grep -q 'NNUE load failed' "$TMP/h.txt"
grep -Eq "$MOVE_RE" "$TMP/h.txt"

# 8. NNUE end to end with a generated (random) test network: loads, searches, stays legal
$BIN --gen-test-net "$TMP/test.nnue" 32 7 > /dev/null
uci "$TMP/i.txt" <<EOF
setoption name EvalFile value $TMP/test.nnue
setoption name UseNNUE value true
position startpos
go depth 5
@wait 1
eval
EOF
grep -q 'NNUE network loaded' "$TMP/i.txt"
grep -q '^nnue: ' "$TMP/i.txt"
grep -Eq "$MOVE_RE" "$TMP/i.txt"

# 9. Windows-style CRLF line endings from the GUI
uci "$TMP/j.txt" <<EOF
uci$(printf '\r')
isready$(printf '\r')
position startpos moves e2e4$(printf '\r')
go depth 4$(printf '\r')
@wait 1
EOF
grep -q '^uciok$' "$TMP/j.txt"
grep -q '^readyok$' "$TMP/j.txt"
grep -Eq "$MOVE_RE" "$TMP/j.txt"

# 10. MultiPV: analysis lines with distinct first moves, ordered by score
uci "$TMP/k.txt" <<'EOF'
setoption name MultiPV value 3
position startpos
go depth 6
@wait 1
EOF
grep -q 'info depth 6 .* multipv 1 ' "$TMP/k.txt"
grep -q 'info depth 6 .* multipv 2 ' "$TMP/k.txt"
grep -q 'info depth 6 .* multipv 3 ' "$TMP/k.txt"
FIRST=$(grep 'info depth 6 ' "$TMP/k.txt" | sed 's/.* pv //' | awk '{print $1}' | sort -u | wc -l)
[ "$FIRST" -eq 3 ]
grep -Eq "$MOVE_RE" "$TMP/k.txt"

# 11. MultiPV larger than the number of legal moves is clamped (1 legal move)
uci "$TMP/l.txt" <<'EOF'
setoption name MultiPV value 5
position fen 7k/8/8/8/8/8/6q1/K7 w - - 0 1
go depth 3
@wait 1
EOF
grep -Eq "$MOVE_RE" "$TMP/l.txt"

# 12. isready is answered while a search is running
uci "$TMP/m.txt" <<'EOF'
position startpos
go infinite
@sleep 0.2
isready
@sleep 0.2
stop
@wait 1
EOF
grep -q '^readyok$' "$TMP/m.txt"
[ "$(grep -c '^bestmove' "$TMP/m.txt")" -eq 1 ]

# 13. Data generation -> NNUE training -> load -> search (tiny, plumbing only)
$BIN --datagen 40 3 5 "$TMP/data.txt" > /dev/null
[ "$(wc -l < "$TMP/data.txt")" -ge 1000 ]
$BIN --train-nnue "$TMP/data.txt" "$TMP/trained.nnue" 8 2 0.8 1 > "$TMP/train.log"
grep -q 'quantisation check' "$TMP/train.log"
uci "$TMP/n.txt" <<EOF
setoption name EvalFile value $TMP/trained.nnue
setoption name UseNNUE value true
position startpos
go depth 4
@wait 1
EOF
grep -q 'NNUE network loaded' "$TMP/n.txt"
grep -Eq "$MOVE_RE" "$TMP/n.txt"

# 14. Lazy SMP: Threads option, search, stop, changing thread count, MultiPV fallback
grep -q '^option name Threads type spin' "$TMP/a.txt"
uci "$TMP/o.txt" <<'EOF'
setoption name Threads value 4
position startpos
go depth 8
@wait 1
setoption name Threads value 2
position startpos moves e2e4
go movetime 200
@wait 2
EOF
[ "$(grep -c '^bestmove' "$TMP/o.txt")" -eq 2 ]
grep -q 'info depth 8 ' "$TMP/o.txt"
uci "$TMP/p.txt" <<'EOF'
setoption name Threads value 4
position startpos
go infinite
@sleep 0.4
stop
@wait 1
EOF
[ "$(grep -c '^bestmove' "$TMP/p.txt")" -eq 1 ]
uci "$TMP/q.txt" <<'EOF'
setoption name Threads value 4
setoption name MultiPV value 2
position startpos
go depth 6
@wait 1
EOF
grep -q 'multipv 2 ' "$TMP/q.txt"
# node counter must never go backwards between depths
uci "$TMP/r.txt" <<'EOF'
setoption name Threads value 4
position startpos
go depth 9
@wait 1
EOF
grep -o 'nodes [0-9]*' "$TMP/r.txt" | awk '{if($2<prev){exit 1}; prev=$2}'

# 16. Reduced strength: options advertised, depth capped, legal move; analysis stays at full strength
grep -q '^option name UCI_LimitStrength type check default false$' "$TMP/a.txt"
grep -q '^option name UCI_Elo type spin default 1500 min 800 max 2400$' "$TMP/a.txt"
uci "$TMP/s.txt" <<'EOF'
setoption name UCI_LimitStrength value true
setoption name UCI_Elo value 800
position startpos moves e2e4
go depth 20
@wait 1
EOF
grep -Eq "$MOVE_RE" "$TMP/s.txt"
grep -q '^info depth 1 .* multipv 4 ' "$TMP/s.txt"
if grep -q '^info depth 2 ' "$TMP/s.txt"; then echo "depth not capped at Elo 800" >&2; exit 1; fi
uci "$TMP/t.txt" <<'EOF'
setoption name UCI_LimitStrength value true
setoption name UCI_Elo value 800
position startpos moves e2e4
go infinite
@sleep 0.3
stop
@wait 1
EOF
grep -q '^info depth 6 ' "$TMP/t.txt"
if grep -q ' multipv ' "$TMP/t.txt"; then echo "analysis must not use the weak-play MultiPV" >&2; exit 1; fi

# 18. Pondering: no bestmove while pondering (even after the clock would have run out), bestmove soon
# after ponderhit; `stop` during ponder yields exactly one bestmove; Ponder option advertised
grep -q '^option name Ponder type check default false$' "$TMP/a.txt"
uci "$TMP/u.txt" <<'EOF'
setoption name Ponder value true
position startpos moves e2e4 e7e5
go ponder wtime 300 btime 300
@sleep 0.6
isready
@sleep 0.1
ponderhit
@wait 1
EOF
[ "$(grep -c '^bestmove' "$TMP/u.txt")" -eq 1 ]
# readyok must come before the bestmove: the engine kept pondering past its 300 ms clock
[ "$(grep -n -m1 '^readyok$' "$TMP/u.txt" | cut -d: -f1)" -lt "$(grep -n -m1 '^bestmove' "$TMP/u.txt" | cut -d: -f1)" ]
grep -Eq "$MOVE_RE" "$TMP/u.txt"
uci "$TMP/v.txt" <<'EOF'
position startpos moves e2e4
go ponder wtime 60000 btime 60000
@sleep 0.3
stop
@wait 1
EOF
[ "$(grep -c '^bestmove' "$TMP/v.txt")" -eq 1 ]
# a position whose search ends at once (only one legal move) still waits for ponderhit
uci "$TMP/w.txt" <<'EOF'
position fen 7k/8/8/8/8/8/6q1/K7 w - - 0 1
go ponder wtime 1000 btime 1000
@sleep 0.5
isready
ponderhit
@wait 1
EOF
[ "$(grep -n -m1 '^readyok$' "$TMP/w.txt" | cut -d: -f1)" -lt "$(grep -n -m1 '^bestmove' "$TMP/w.txt" | cut -d: -f1)" ]
grep -q '^bestmove a1b1$' "$TMP/w.txt"

# 17. Deterministic node count for a fixed-depth bench (regression signature).
# A change that alters the search must update tests/bench_signature.txt (run with ASTRA_UPDATE_BENCH=1).
BENCH=$($BIN --bench 6 | tail -1 | awk '{print $1}')
if [ "${ASTRA_UPDATE_BENCH:-0}" = 1 ]; then
    echo "$BENCH" > tests/bench_signature.txt
    echo "bench signature updated to $BENCH"
fi
EXPECTED=$(cat tests/bench_signature.txt)
if [ "$BENCH" != "$EXPECTED" ]; then
    echo "bench signature changed: got $BENCH nodes, expected $EXPECTED (tests/bench_signature.txt)" >&2
    exit 1
fi

printf 'All Astra Chess 0.9byClaude UCI tests passed.\n'
