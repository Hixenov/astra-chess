// SPDX-License-Identifier: GPL-3.0-or-later
// Astra Chess - Copyright (C) Astra Chess contributors. See LICENSE.
#include "search.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <sstream>
#include <thread>

#include "eval.h"
#include "io.h"

namespace astra {

using Clock = std::chrono::steady_clock;

namespace {
constexpr int HISTORY_MAX = 16384;
constexpr int CORR_GRAIN = 256;
constexpr int CORR_MAX = CORR_GRAIN * 48;

int toTT(int score, int ply) {
    if (score >= MATE_IN_MAX) return score + ply;
    if (score <= -MATE_IN_MAX) return score - ply;
    return score;
}
int fromTT(int score, int ply) {
    if (score >= MATE_IN_MAX) return score - ply;
    if (score <= -MATE_IN_MAX) return score + ply;
    return score;
}
inline void gravity(int& h, int delta) { h += delta - h * std::abs(delta) / HISTORY_MAX; }
inline void gravity16(std::int16_t& h, int delta) { h = std::int16_t(h + delta - h * std::abs(delta) / HISTORY_MAX); }
inline int statBonus(int depth) { return std::min(170 * depth - 80, 1700); }

inline std::uint64_t pawnHash(const Position& pos) {
    std::uint64_t a = pos.pieces(WHITE, PAWN) * 0x9E3779B97F4A7C15ULL;
    std::uint64_t b = pos.pieces(BLACK, PAWN) * 0xC2B2AE3D27D4EB4FULL;
    a ^= a >> 29;
    b ^= b >> 31;
    return (a + 0x165667B19E3779F9ULL * b) >> 20;
}
}  // namespace

Searcher::Searcher() : ownTt_(new TranspositionTable()) {
    tt_ = ownTt_.get();
    init();
    setHashMb(64);
    clear();
}

Searcher::Searcher(TranspositionTable* sharedTt, std::atomic<bool>* sharedStop) : tt_(sharedTt) {
    stopFlag_ = sharedStop;
    init();
    clearLocal();
}

void Searcher::init() {
    eval::init();
    for (int d = 1; d < 64; ++d)
        for (int m = 1; m < 64; ++m) lmrTable_[d][m] = int(0.80 + std::log(double(d)) * std::log(double(m)) / 2.20);
    for (int i = 0; i < 64; ++i) lmrTable_[0][i] = lmrTable_[i][0] = 0;
    contHist_.assign(std::size_t(12) * 64 * 12 * 64, 0);
    contDummy_.assign(768, 0);
}

void Searcher::setHashMb(std::size_t mb) { tt_->resize(mb); tt_->clear(); }

void Searcher::setThreads(int n) {
    threads_ = std::clamp(n, 1, 64);
    helpers_.clear();
    for (int i = 1; i < threads_; ++i) helpers_.push_back(std::make_unique<Searcher>(tt_, &stop_));
}

void Searcher::clearLocal() {
    std::memset(killers_, 0, sizeof(killers_));
    std::memset(history_, 0, sizeof(history_));
    std::memset(counter_, 0, sizeof(counter_));
    std::memset(capHist_, 0, sizeof(capHist_));
    std::memset(corrHist_, 0, sizeof(corrHist_));
    std::fill(contHist_.begin(), contHist_.end(), std::int16_t(0));
}

void Searcher::clear() {
    tt_->clear();
    clearLocal();
    for (auto& h : helpers_) h->clearLocal();
}

void Searcher::resetStack() {
    for (Stack& s : stack_) { s = Stack{}; s.cont = contDummy_.data(); }
    std::memset(killers_, 0, sizeof(killers_));
    for (int i = 0; i < MAX_PLY + 1; ++i) pvLen_[i] = i;
}

std::uint64_t Searcher::totalNodes() const {
    std::uint64_t n = nodes_;
    for (const auto& h : helpers_) n += h->publishedNodes_.load(std::memory_order_relaxed);
    return n;
}

void Searcher::startClock(bool ponder) {
    tmStartNs_.store(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count(),
                     std::memory_order_release);
    pondering_.store(ponder, std::memory_order_release);
}

void Searcher::ponderhit() {
    if (pondering()) startClock(false);
}

long long Searcher::tmElapsedMs() const {
    const std::int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
    return (now - tmStartNs_.load(std::memory_order_acquire)) / 1'000'000;
}

void Searcher::checkLimits() {
    publishedNodes_.store(nodes_, std::memory_order_relaxed);
    if (rootDepth_ <= 1) return;  // always finish depth 1 so we have a move
    if (pondering()) return;      // no limits until ponderhit
    if (nodeLimit_ && totalNodes() >= nodeLimit_) requestStop();
    if (hardMs_ >= 0 && tmElapsedMs() >= hardMs_) requestStop();
}

// ---------------------------------------------------------------------------------------
// Static evaluation correction (pawn-structure keyed)
// ---------------------------------------------------------------------------------------

int Searcher::correctedEval(const Position& pos, int raw) const {
    const int c = corrHist_[pos.sideToMove()][pawnHash(pos) & (CORR_SIZE - 1)] / CORR_GRAIN;
    return std::clamp(raw + c, -MATE_IN_MAX + 1, MATE_IN_MAX - 1);
}

void Searcher::updateCorrection(const Position& pos, int diff, int depth) {
    int& e = corrHist_[pos.sideToMove()][pawnHash(pos) & (CORR_SIZE - 1)];
    const int w = std::min(depth + 1, 16);
    e = std::clamp((e * (256 - w) + diff * CORR_GRAIN * w) / 256, -CORR_MAX, CORR_MAX);
}

// ---------------------------------------------------------------------------------------
// Move ordering
// ---------------------------------------------------------------------------------------

int Searcher::quietScore(const Position& pos, Move m, int ply) const {
    const Stack* ss = &stack_[ply + SS_OFF];
    const Piece pc = pos.pieceOn(fromSq(m));
    const int idx = int(pc) * 64 + toSq(m);
    return history_[pos.sideToMove()][fromSq(m)][toSq(m)] + (ss - 1)->cont[idx] + (ss - 2)->cont[idx] +
           (ss - 4)->cont[idx] / 2;
}

int Searcher::scoreMove(const Position& pos, Move m, Move ttMove, int ply) const {
    if (m == ttMove) return 100'000'000;
    if (isTactical(m)) {
        int s = 0;
        if (isCapture(m)) {
            const Piece victim = isEnPassant(m) ? makePiece(~pos.sideToMove(), PAWN) : pos.pieceOn(toSq(m));
            s = eval::PieceValue[typeOf(victim)] * 16 + capHist_[pos.pieceOn(fromSq(m))][toSq(m)][typeOf(victim)] / 16;
        }
        if (isPromotion(m)) s += eval::PieceValue[promoType(m)] * 8;
        // Good/equal captures first, losing captures (by SEE) after quiet killers. Sign of the score encodes SEE.
        return pos.seeGe(m, 0) ? 50'000'000 + s : -50'000'000 + s;
    }
    if (m == killers_[ply][0]) return 40'000'000;
    if (m == killers_[ply][1]) return 39'000'000;
    int s = quietScore(pos, m, ply);
    const Move prev = stack_[ply + SS_OFF - 1].move;
    if (prev != MOVE_NONE && prev != MOVE_NULL && counter_[fromSq(prev)][toSq(prev)] == m) s += 8000;
    return s;
}

void Searcher::updateContinuation(int ply, Piece pc, Square to, int delta) {
    Stack* ss = &stack_[ply + SS_OFF];
    const int idx = int(pc) * 64 + to;
    for (int back : {1, 2, 4}) {
        std::int16_t* slice = (ss - back)->cont;
        if (slice == contDummy_.data()) continue;
        gravity16(slice[idx], back == 4 ? delta / 2 : delta);
    }
}

void Searcher::updateQuietStats(const Position& pos, Move best, const Move* quiets, int nQuiets, int bonus, int ply) {
    if (killers_[ply][0] != best) {
        killers_[ply][1] = killers_[ply][0];
        killers_[ply][0] = best;
    }
    const Move prev = stack_[ply + SS_OFF - 1].move;
    if (prev != MOVE_NONE && prev != MOVE_NULL) counter_[fromSq(prev)][toSq(prev)] = best;
    const Color us = pos.sideToMove();
    auto upd = [&](Move m, int delta) {
        gravity(history_[us][fromSq(m)][toSq(m)], delta);
        updateContinuation(ply, pos.pieceOn(fromSq(m)), toSq(m), delta);
    };
    upd(best, bonus);
    for (int i = 0; i < nQuiets; ++i)
        if (quiets[i] != best) upd(quiets[i], -bonus);
}

void Searcher::updateCaptureStats(const Position& pos, Move bestCapture, const Move* caps, int nCaps, int bonus) {
    auto upd = [&](Move m, int delta) {
        const Piece victim = isEnPassant(m) ? makePiece(~pos.sideToMove(), PAWN) : pos.pieceOn(toSq(m));
        if (victim == NO_PIECE) return;
        gravity(capHist_[pos.pieceOn(fromSq(m))][toSq(m)][typeOf(victim)], delta);
    };
    if (bestCapture != MOVE_NONE) upd(bestCapture, bonus);
    for (int i = 0; i < nCaps; ++i)
        if (caps[i] != bestCapture) upd(caps[i], -bonus);
}

void Searcher::makeMoveSs(Position& pos, Move m, int ply) {
    Stack* ss = &stack_[ply + SS_OFF];
    const Piece pc = pos.pieceOn(fromSq(m));
    ss->move = m;
    ss->cont = contSlice(pc, toSq(m));
    pos.makeMove(m);
    tt_->prefetch(pos.key());
}

// ---------------------------------------------------------------------------------------
// Quiescence search
// ---------------------------------------------------------------------------------------

int Searcher::qsearch(Position& pos, int alpha, int beta, int ply) {
    ++nodes_;
    if ((nodes_ & 2047) == 0) checkLimits();
    if (stopped()) return 0;
    selDepth_ = std::max(selDepth_, ply);
    pvLen_[ply] = ply;

    if (pos.isDraw(ply)) return 0;
    const bool inCheck = pos.inCheck();
    if (ply >= MAX_PLY - 1) return inCheck ? 0 : eval::evaluate(pos);

    const bool pvNode = beta - alpha > 1;
    const Key key = pos.key();
    TTEntry e;
    const bool ttHit = tt_->probe(key, e);
    const int ttScore = ttHit ? fromTT(e.score, ply) : VALUE_NONE;
    if (ttHit && !pvNode) {
        if (e.bound == BOUND_EXACT || (e.bound == BOUND_LOWER && ttScore >= beta) || (e.bound == BOUND_UPPER && ttScore <= alpha))
            return ttScore;
    }
    const Move ttMove = ttHit ? e.move : MOVE_NONE;
    const int origAlpha = alpha;
    int best = -INF;
    int rawEval = VALUE_NONE, stand = -INF;
    if (!inCheck) {
        rawEval = (ttHit && e.eval != VALUE_NONE) ? e.eval : eval::evaluate(pos);
        stand = correctedEval(pos, rawEval);
        if (ttHit && ((e.bound == BOUND_LOWER && ttScore > stand) || (e.bound == BOUND_UPPER && ttScore < stand) ||
                      e.bound == BOUND_EXACT) && std::abs(ttScore) < MATE_IN_MAX)
            stand = ttScore;
        best = stand;
        if (stand >= beta) {
            if (!ttHit) {
                TTEntry n;
                n.key = key; n.score = std::int16_t(toTT(stand, ply)); n.eval = std::int16_t(rawEval);
                n.depth = -1; n.bound = BOUND_LOWER;
                tt_->store(n);
            }
            return stand;
        }
        alpha = std::max(alpha, stand);
    }

    MoveList ml;
    generate(pos, ml, inCheck ? GEN_ALL : GEN_CAPTURES);
    int scores[256];
    for (int i = 0; i < ml.size; ++i) scores[i] = scoreMove(pos, ml.moves[i], ttMove, ply);

    int legalCount = 0;
    Move bestMove = MOVE_NONE;
    for (int i = 0; i < ml.size; ++i) {
        int bi = i;
        for (int j = i + 1; j < ml.size; ++j) if (scores[j] > scores[bi]) bi = j;
        std::swap(ml.moves[i], ml.moves[bi]);
        std::swap(scores[i], scores[bi]);
        const Move m = ml.moves[i];
        if (!pos.legal(m)) continue;
        ++legalCount;

        if (!inCheck) {
            // Losing captures by SEE come last (negative score) and are skipped; so are hopeless ones (delta).
            if (scores[i] < 0 && m != ttMove) break;
            if (m == ttMove && !pos.seeGe(m, 0)) continue;
            if (isCapture(m) && !isPromotion(m)) {
                const Piece victim = isEnPassant(m) ? W_PAWN : pos.pieceOn(toSq(m));
                if (stand + eval::PieceValue[typeOf(victim)] + 180 <= alpha) continue;
            }
        } else if (best > -MATE_IN_MAX && legalCount > 2 && !isTactical(m)) {
            continue;  // evasion pruning: after two evasions only consider tactical ones
        }

        makeMoveSs(pos, m, ply);
        const int score = -qsearch(pos, -beta, -alpha, ply + 1);
        pos.unmakeMove();
        if (stopped()) return 0;

        if (score > best) {
            best = score;
            if (score > alpha) {
                bestMove = m;
                alpha = score;
                if (alpha >= beta) break;
            }
        }
    }
    if (inCheck && legalCount == 0) return -MATE + ply;

    TTEntry n;
    n.key = key;
    n.score = std::int16_t(toTT(best, ply));
    n.eval = std::int16_t(rawEval);
    n.depth = 0;
    n.move = bestMove;
    n.bound = best >= beta ? BOUND_LOWER : (best > origAlpha ? BOUND_EXACT : BOUND_UPPER);
    tt_->store(n);
    return best;
}

// ---------------------------------------------------------------------------------------
// Main search (PVS)
// ---------------------------------------------------------------------------------------

int Searcher::search(Position& pos, int depth, int alpha, int beta, int ply, bool cutNode) {
    const bool pvNode = beta - alpha > 1;
    const bool root = ply == 0;
    Stack* ss = &stack_[ply + SS_OFF];
    pvLen_[ply] = ply;

    if (depth <= 0) return qsearch(pos, alpha, beta, ply);
    const bool inCheck = pos.inCheck();

    ++nodes_;
    if ((nodes_ & 2047) == 0) checkLimits();
    if (stopped()) return 0;
    selDepth_ = std::max(selDepth_, ply);

    if (!root) {
        if (pos.isDraw(ply)) return 0;
        if (ply >= MAX_PLY - 1) return inCheck ? 0 : eval::evaluate(pos);
        // Mate distance pruning
        alpha = std::max(alpha, -MATE + ply);
        beta = std::min(beta, MATE - ply - 1);
        if (alpha >= beta) return alpha;
    }
    killers_[ply + 2][0] = killers_[ply + 2][1] = MOVE_NONE;
    (ss + 1)->excluded = MOVE_NONE;

    // Transposition table
    const Key key = pos.key();
    const Move excluded = ss->excluded;
    const bool excl = excluded != MOVE_NONE;
    TTEntry e;
    const bool ttHit = !excl && tt_->probe(key, e);
    const int ttScore = ttHit ? fromTT(e.score, ply) : VALUE_NONE;
    const Move ttMove = ttHit ? e.move : (root && rootBest_ != MOVE_NONE ? rootBest_ : MOVE_NONE);
    const bool ttPv = pvNode || (ttHit && e.pv);
    const bool ttCapture = ttMove != MOVE_NONE && isTactical(ttMove);
    if (ttHit && !pvNode && e.depth >= depth &&
        (e.bound == BOUND_EXACT || (e.bound == BOUND_LOWER && ttScore >= beta) || (e.bound == BOUND_UPPER && ttScore <= alpha))) {
        // Reward a quiet hash move that produced the cutoff.
        if (ttMove != MOVE_NONE && ttScore >= beta && !isTactical(ttMove) && pos.halfmoveClock() < 90) {
            const Color us = pos.sideToMove();
            gravity(history_[us][fromSq(ttMove)][toSq(ttMove)], statBonus(depth));
            updateContinuation(ply, pos.pieceOn(fromSq(ttMove)), toSq(ttMove), statBonus(depth));
        }
        if (pos.halfmoveClock() < 90) return ttScore;
    }

    // Static evaluation
    int rawEval = VALUE_NONE, staticEval = VALUE_NONE, evalAdj = VALUE_NONE;
    bool improving = false;
    if (inCheck) {
        ss->staticEval = VALUE_NONE;
    } else if (excl) {
        staticEval = evalAdj = ss->staticEval;  // same position as the parent singular search
        rawEval = staticEval;
    } else {
        rawEval = (ttHit && e.eval != VALUE_NONE) ? e.eval : eval::evaluate(pos);
        staticEval = correctedEval(pos, rawEval);
        ss->staticEval = staticEval;
        evalAdj = staticEval;
        if (ttHit && std::abs(ttScore) < MATE_IN_MAX &&
            ((e.bound == BOUND_LOWER && ttScore > staticEval) || (e.bound == BOUND_UPPER && ttScore < staticEval) ||
             e.bound == BOUND_EXACT))
            evalAdj = ttScore;
    }
    if (!inCheck) {
        if ((ss - 2)->staticEval != VALUE_NONE) improving = staticEval > (ss - 2)->staticEval;
        else if ((ss - 4)->staticEval != VALUE_NONE) improving = staticEval > (ss - 4)->staticEval;
        else improving = true;
    }
    const bool hasPieces = pos.nonPawnPieces(pos.sideToMove()) > 0;

    if (!pvNode && !inCheck && !excl) {
        // Razoring: hopeless static eval at low depth -> verify with quiescence.
        if (depth <= 3 && evalAdj + 220 * depth <= alpha) {
            const int v = qsearch(pos, alpha, alpha + 1, ply);
            if (v <= alpha) return v;
        }
        // Reverse futility pruning
        if (depth <= 8 && evalAdj - 75 * (depth - (improving ? 1 : 0)) >= beta && evalAdj < MATE_IN_MAX)
            return (evalAdj + beta) / 2;

        // Null-move pruning
        if ((ss - 1)->move != MOVE_NULL && depth >= 3 && evalAdj >= beta && staticEval >= beta - 20 * depth + 160 &&
            hasPieces && beta > -MATE_IN_MAX) {
            const int R = 4 + depth / 3 + std::min(3, (evalAdj - beta) / 200);
            ss->move = MOVE_NULL;
            ss->cont = contDummy_.data();
            pos.makeNull();
            const int ns = -search(pos, depth - R, -beta, -beta + 1, ply + 1, !cutNode);
            pos.unmakeNull();
            if (stopped()) return 0;
            if (ns >= beta) return ns >= MATE_IN_MAX ? beta : ns;
        }

        // ProbCut: a good capture that beats beta by a margin at reduced depth very likely fails high.
        const int probBeta = beta + 200;
        if (depth >= 5 && std::abs(beta) < MATE_IN_MAX &&
            !(ttHit && e.depth >= depth - 3 && ttScore != VALUE_NONE && ttScore < probBeta)) {
            MoveList cl;
            generate(pos, cl, GEN_CAPTURES);
            int cs[256];
            for (int i = 0; i < cl.size; ++i) cs[i] = scoreMove(pos, cl.moves[i], ttCapture ? ttMove : MOVE_NONE, ply);
            for (int i = 0; i < cl.size; ++i) {
                int bi = i;
                for (int j = i + 1; j < cl.size; ++j) if (cs[j] > cs[bi]) bi = j;
                std::swap(cl.moves[i], cl.moves[bi]);
                std::swap(cs[i], cs[bi]);
                const Move m = cl.moves[i];
                if (cs[i] < 0) break;
                if (!pos.legal(m) || !pos.seeGe(m, probBeta - staticEval)) continue;
                makeMoveSs(pos, m, ply);
                int v = -qsearch(pos, -probBeta, -probBeta + 1, ply + 1);
                if (v >= probBeta) v = -search(pos, depth - 4, -probBeta, -probBeta + 1, ply + 1, !cutNode);
                pos.unmakeMove();
                if (stopped()) return 0;
                if (v >= probBeta) {
                    TTEntry n;
                    n.key = key; n.score = std::int16_t(toTT(v, ply)); n.eval = std::int16_t(rawEval);
                    n.move = m; n.depth = std::int8_t(depth - 3); n.bound = BOUND_LOWER; n.pv = ttPv;
                    tt_->store(n);
                    return v - (probBeta - beta);
                }
            }
        }
    }

    // Internal iterative reduction: no hash move at a node we expect to matter -> search a bit shallower.
    if (depth >= 4 && ttMove == MOVE_NONE && !excl && (pvNode || cutNode)) --depth;

    // Move loop
    MoveList ml;
    generate(pos, ml, GEN_ALL);
    int scores[256];
    for (int i = 0; i < ml.size; ++i) scores[i] = scoreMove(pos, ml.moves[i], ttMove, ply);

    const int origAlpha = alpha;
    int best = -INF;
    Move bestMove = MOVE_NONE;
    int moveCount = 0;
    Move quiets[64];
    int nQuiets = 0;
    Move captures[32];
    int nCaptures = 0;
    bool skipQuiets = false;

    for (int i = 0; i < ml.size; ++i) {
        int bi = i;
        for (int j = i + 1; j < ml.size; ++j) if (scores[j] > scores[bi]) bi = j;
        std::swap(ml.moves[i], ml.moves[bi]);
        std::swap(scores[i], scores[bi]);
        const Move m = ml.moves[i];
        if (m == excluded) continue;
        if (!pos.legal(m)) continue;
        if (root && nRootExcluded_) {
            bool skip = false;
            for (int x = 0; x < nRootExcluded_; ++x) skip |= rootExcluded_[x] == m;
            if (skip) continue;
        }
        ++moveCount;
        const bool tactical = isTactical(m);
        const int hist = tactical ? 0 : quietScore(pos, m, ply);
        const int lmrDepth = std::max(0, depth - 1 - lmrTable_[std::min(depth, 63)][std::min(moveCount, 63)]);

        if (!root && best > -MATE_IN_MAX && hasPieces && !inCheck) {
            if (!tactical) {
                if (skipQuiets) continue;
                // Late-move pruning
                if (moveCount >= (3 + depth * depth) / (improving ? 1 : 2) && depth <= 8) { skipQuiets = true; continue; }
                // History pruning
                if (lmrDepth < 4 && hist < -3500 * depth) continue;
                // Futility pruning
                if (lmrDepth < 8 && staticEval + 110 + 110 * lmrDepth <= alpha) { skipQuiets = true; continue; }
                // SEE pruning for quiets
                if (lmrDepth < 8 && !pos.seeGe(m, -22 * lmrDepth * lmrDepth)) continue;
            } else if (depth <= 7 && !pos.seeGe(m, -95 * depth)) {
                continue;
            }
        }

        // Extensions
        int ext = 0;
        if (!root && m == ttMove && !excl && depth >= 7 && ttHit && e.depth >= depth - 3 && (e.bound & BOUND_LOWER) &&
            std::abs(ttScore) < MATE_IN_MAX && ply < 2 * rootDepth_) {
            const int sBeta = ttScore - 2 * depth;
            ss->excluded = m;
            const int sScore = search(pos, (depth - 1) / 2, sBeta - 1, sBeta, ply, cutNode);
            ss->excluded = MOVE_NONE;
            pvLen_[ply] = ply;
            if (stopped()) return 0;
            if (sScore < sBeta) {
                ext = 1;
                if (!pvNode && sScore < sBeta - 18 && ss->doubleExt <= 8) ext = 2;
            } else if (sBeta >= beta) {
                return sBeta;  // multi-cut: even without the hash move the node fails high
            } else if (ttScore >= beta) {
                ext = -1;
            } else if (cutNode) {
                ext = -1;
            }
        }

        makeMoveSs(pos, m, ply);
        const bool givesCheck = pos.inCheck();
        if (ext == 0 && givesCheck && ply < 2 * rootDepth_ && depth <= 8) ext = 1;
        (ss + 1)->doubleExt = ss->doubleExt + (ext >= 2 ? 1 : 0);
        const int newDepth = depth - 1 + ext;
        int score = 0;

        if (depth >= 2 && moveCount > 1 + (pvNode ? 1 : 0)) {
            int r = lmrTable_[std::min(depth, 63)][std::min(moveCount, 63)];
            if (ttPv) --r;
            if (cutNode) r += 2;
            if (!improving) ++r;
            if (givesCheck) --r;
            if (tactical) {
                r -= 1 + (scores[i] > 0 ? 1 : 0);
            } else {
                if (ttCapture) ++r;
                if (m == killers_[ply][0] || m == killers_[ply][1]) --r;
                r -= std::clamp((hist - 3000) / 8000, -3, 3);
            }
            const int d = newDepth <= 1 ? newDepth : std::clamp(newDepth - r, 1, newDepth);
            score = -search(pos, d, -alpha - 1, -alpha, ply + 1, true);
            if (score > alpha && d < newDepth) score = -search(pos, newDepth, -alpha - 1, -alpha, ply + 1, !cutNode);
        } else if (!pvNode || moveCount > 1) {
            score = -search(pos, newDepth, -alpha - 1, -alpha, ply + 1, !cutNode);
        }
        if (pvNode && (moveCount == 1 || (score > alpha && (root || score < beta))))
            score = -search(pos, newDepth, -beta, -alpha, ply + 1, false);
        pos.unmakeMove();
        if (stopped()) return 0;

        if (score > best) {
            best = score;
            if (score > alpha) {
                bestMove = m;
                if (pvNode) {
                    pv_[ply][ply] = m;
                    for (int j = ply + 1; j < pvLen_[ply + 1]; ++j) pv_[ply][j] = pv_[ply + 1][j];
                    pvLen_[ply] = pvLen_[ply + 1] > ply + 1 ? pvLen_[ply + 1] : ply + 1;
                }
                if (root) rootBest_ = m;
                if (score >= beta) {
                    const int bonus = statBonus(depth + (best > beta + 80 ? 1 : 0));
                    if (!tactical) updateQuietStats(pos, m, quiets, nQuiets, bonus, ply);
                    else updateCaptureStats(pos, isCapture(m) ? m : MOVE_NONE, nullptr, 0, bonus);
                    updateCaptureStats(pos, MOVE_NONE, captures, nCaptures, bonus);
                    break;
                }
                alpha = score;
            }
        }
        if (m != bestMove) {
            if (!tactical && nQuiets < 64) quiets[nQuiets++] = m;
            else if (isCapture(m) && nCaptures < 32) captures[nCaptures++] = m;
        }
    }

    if (moveCount == 0) return excl ? alpha : (inCheck ? -MATE + ply : 0);

    const std::uint8_t bound = best >= beta ? BOUND_LOWER : (best > origAlpha ? BOUND_EXACT : BOUND_UPPER);
    if (!stopped() && !excl) {
        // Learn the static evaluation's error for this pawn structure (quiet best moves only).
        if (!inCheck && (bestMove == MOVE_NONE || !isTactical(bestMove)) &&
            !(bound == BOUND_LOWER && best <= staticEval) && !(bound == BOUND_UPPER && best >= staticEval) &&
            std::abs(best) < MATE_IN_MAX)
            updateCorrection(pos, best - staticEval, depth);
        TTEntry n;
        n.key = key;
        n.score = std::int16_t(toTT(best, ply));
        n.eval = std::int16_t(rawEval);
        n.move = bestMove;
        n.depth = std::int8_t(depth);
        n.bound = bound;
        n.pv = ttPv;
        tt_->store(n);
    }
    return best;
}

// ---------------------------------------------------------------------------------------
// Iterative deepening driver
// ---------------------------------------------------------------------------------------

void Searcher::printInfo(int depth, int multipvIdx, bool multi, const PvLine& line, long long elapsedMs) const {
    std::ostringstream o;
    o << "info depth " << depth << " seldepth " << selDepth_;
    if (multi) o << " multipv " << multipvIdx;
    o << " score ";
    if (std::abs(line.score) >= MATE_IN_MAX) {
        const int moves = (MATE - std::abs(line.score) + 1) / 2;
        o << "mate " << (line.score > 0 ? moves : -moves);
    } else {
        o << "cp " << line.score;
    }
    const std::uint64_t tn = totalNodes();
    const long long nps = elapsedMs > 0 ? (long long)(tn) * 1000 / elapsedMs : (long long)tn * 1000;
    o << " nodes " << tn << " nps " << nps << " hashfull " << hashfull() << " time " << elapsedMs << " pv";
    for (int i = 0; i < line.len; ++i) o << ' ' << moveToUci(line.moves[i]);
    std::lock_guard<std::mutex> lock(outMutex());
    std::cout << o.str() << std::endl;
}

void Searcher::helperThink(Position pos, int id, int maxDepth) {
    nodes_ = 0;
    publishedNodes_.store(0, std::memory_order_relaxed);
    selDepth_ = 0;
    nodeLimit_ = 0;
    hardMs_ = softMs_ = -1;
    nRootExcluded_ = 0;
    rootBest_ = MOVE_NONE;
    start_ = Clock::now();
    resetStack();
    for (auto& a : history_) for (auto& b : a) for (int& v : b) v /= 2;
    pos.attachNetwork(eval::activeNetwork());

    int prevScore = 0;
    for (rootDepth_ = 1 + (id & 1); rootDepth_ <= maxDepth && !stopped(); ++rootDepth_) {
        // Diversify the helpers: some of them skip certain depths so threads do not all search the same tree.
        if (id >= 2 && rootDepth_ > 3 && (rootDepth_ + id) % 3 == 0) continue;
        int window = 18;
        int alpha = rootDepth_ >= 4 ? std::max(-INF, prevScore - window) : -INF;
        int beta = rootDepth_ >= 4 ? std::min(INF, prevScore + window) : INF;
        while (true) {
            const int score = search(pos, rootDepth_, alpha, beta, 0, false);
            if (stopped()) break;
            prevScore = score;
            if (score <= alpha) {
                beta = (alpha + beta) / 2;
                alpha = std::max(-INF, score - window);
            } else if (score >= beta) {
                beta = std::min(INF, score + window);
            } else {
                break;
            }
            window += window / 2;
            if (window > 1000) { alpha = -INF; beta = INF; }
        }
    }
    publishedNodes_.store(nodes_, std::memory_order_relaxed);
}

SearchResult Searcher::think(Position& pos, const Limits& lim, bool verbose) {
    verbose_ = verbose;
    stop_.store(false);
    for (auto& h : helpers_) h->publishedNodes_.store(0, std::memory_order_relaxed);
    nodes_ = 0;
    selDepth_ = 0;
    rootBest_ = MOVE_NONE;
    nodeLimit_ = lim.nodes;
    start_ = Clock::now();
    if (!lim.ponder) startClock(false);  // for `go ponder` the UCI thread has already started the clock
    resetStack();
    tt_->newSearch();
    // History is aged rather than cleared between moves.
    for (auto& a : history_) for (auto& b : a) for (int& v : b) v /= 2;

    SearchResult res;
    MoveList legal;
    if (generateLegal(pos, legal) == 0) return res;
    res.best = legal.moves[0];

    // Time management: `softMs_` is the target time per move, `hardMs_` the never-exceed limit.
    softMs_ = hardMs_ = -1;
    bool timed = false;
    if (!lim.infinite) {
        if (lim.movetime >= 0) {
            hardMs_ = std::max(1LL, lim.movetime - lim.moveOverheadMs);
            softMs_ = -1;  // use the full movetime
        } else {
            const long long remain = pos.sideToMove() == WHITE ? lim.wtime : lim.btime;
            const long long inc = pos.sideToMove() == WHITE ? lim.winc : lim.binc;
            if (remain >= 0) {
                timed = true;
                const long long left = std::max(1LL, remain - lim.moveOverheadMs - 5);
                const int mtg = lim.movestogo > 0 ? std::min(lim.movestogo, 40) : 22;
                long long optimum = left / mtg + inc * 3 / 4;
                hardMs_ = std::max(1LL, std::min(optimum * 4, left * 3 / 5));
                softMs_ = std::max(1LL, std::min(optimum, hardMs_));
                if (legal.size == 1) softMs_ = std::max(1LL, softMs_ / 10);
            }
        }
    }

    pos.attachNetwork(eval::activeNetwork());

    const int maxDepth = std::clamp(lim.depth, 1, MAX_PLY - 2);
    const int mpv = std::clamp(lim.multiPv, 1, std::min(legal.size, 255));
    const bool multi = mpv > 1;
    std::vector<PvLine> lines(mpv);
    std::vector<int> prevScore(mpv, 0);

    // Lazy SMP: helpers search the same root with a shared transposition table (not combined with MultiPV).
    std::vector<std::thread> workers;
    if (threads_ > 1 && !multi) {
        for (int i = 0; i < int(helpers_.size()); ++i) {
            Searcher* h = helpers_[i].get();
            workers.emplace_back([h, pos, i, maxDepth]() mutable { h->helperThink(pos, i + 1, maxDepth); });
        }
    }

    Move lastBest = MOVE_NONE;
    int stableIters = 0;
    int prevIterScore = VALUE_NONE;
    for (rootDepth_ = 1; rootDepth_ <= maxDepth; ++rootDepth_) {
        bool halted = false;
        nRootExcluded_ = 0;
        for (int k = 0; k < mpv && !halted; ++k) {
            int window = 18;
            const bool useWindow = rootDepth_ >= 4;
            int alpha = useWindow ? std::max(-INF, prevScore[k] - window) : -INF;
            int beta = useWindow ? std::min(INF, prevScore[k] + window) : INF;
            int score = 0;
            Move iterBest = MOVE_NONE;
            rootBest_ = k == 0 ? lastBest : MOVE_NONE;
            while (true) {
                const Move hint = rootBest_;
                rootBest_ = hint;
                score = search(pos, rootDepth_, alpha, beta, 0, false);
                if (rootBest_ != MOVE_NONE && rootBest_ != hint) iterBest = rootBest_;
                else if (rootBest_ != MOVE_NONE && score > alpha) iterBest = rootBest_;
                if (stopped()) break;
                if (score <= alpha) {
                    beta = (alpha + beta) / 2;
                    alpha = std::max(-INF, score - window);
                } else if (score >= beta) {
                    beta = std::min(INF, score + window);
                } else {
                    break;
                }
                window += window / 2;
                if (window > 1000) { alpha = -INF; beta = INF; }
            }
            if (stopped()) {
                halted = true;
                // A partially searched first line is only trusted if it already found a new best move.
                if (k == 0 && iterBest != MOVE_NONE && rootDepth_ > 1) res.best = iterBest;
                break;
            }
            PvLine& L = lines[k];
            L.score = score;
            L.len = std::max(1, pvLen_[0]);
            for (int i = 0; i < L.len; ++i) L.moves[i] = pv_[0][i];
            if (pvLen_[0] == 0) L.moves[0] = rootBest_ != MOVE_NONE ? rootBest_ : res.best;
            prevScore[k] = score;
            rootExcluded_[nRootExcluded_++] = L.moves[0];
        }
        if (halted) break;
        // Report lines best-first (a later line can outscore an earlier one due to search instability).
        std::vector<PvLine> shown = lines;
        std::stable_sort(shown.begin(), shown.end(), [](const PvLine& a, const PvLine& b) { return a.score > b.score; });
        res.best = shown[0].moves[0];
        res.score = shown[0].score;
        res.depth = rootDepth_;
        res.lines.clear();
        for (const PvLine& l : shown) res.lines.push_back({l.moves[0], l.score});
        const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start_).count();
        if (verbose_)
            for (int k = 0; k < mpv; ++k) printInfo(rootDepth_, k + 1, multi, shown[k], ms);

        stableIters = res.best == lastBest ? stableIters + 1 : 0;
        lastBest = res.best;
        const int score0 = res.score;
        if (lim.softNodes && totalNodes() >= lim.softNodes) break;
        if (timed && !pondering() && softMs_ >= 0 && rootDepth_ >= 4) {
            const double stability = std::max(0.55, 1.45 - 0.12 * stableIters);
            const double fall = prevIterScore == VALUE_NONE ? 1.0
                                : std::clamp(1.0 + (prevIterScore - score0) / 120.0, 0.85, 1.6);
            if (double(tmElapsedMs()) >= double(softMs_) * stability * fall * 0.62) break;
        }
        prevIterScore = score0;
        if (!multi && std::abs(score0) >= MATE_IN_MAX && rootDepth_ >= 8 && (MATE - std::abs(score0)) * 2 + 4 <= rootDepth_ &&
            !lim.infinite && !pondering())
            break;
    }
    nRootExcluded_ = 0;
    if (!workers.empty()) {
        requestStop();  // finish the helpers
        for (auto& w : workers) w.join();
    }
    res.nodes = totalNodes();
    pos.attachNetwork(nullptr);
    return res;
}

namespace strength {

int levelFromElo(int elo) { return (std::clamp(elo, MIN_ELO, MAX_ELO) - MIN_ELO) * 20 / (MAX_ELO - MIN_ELO); }

int depthLimit(int level) { return 1 + std::clamp(level, 0, 20) / 2; }

Move pickMove(const std::vector<RootLine>& lines, int level, std::mt19937& rng) {
    if (lines.empty()) return MOVE_NONE;
    // Scheme after Stockfish's "Skill Level": each candidate gets a random bonus that grows with the
    // weakness and with its distance from the best line, which keeps blunders plausible rather than absurd.
    const int weakness = 120 - 2 * std::clamp(level, 0, 20);
    const int top = lines.front().score;
    const int delta = std::min(top - lines.back().score, 100);
    Move best = lines.front().move;
    int bestValue = -INF * 4;
    for (const RootLine& l : lines) {
        const int push = (weakness * (top - l.score) + delta * int(rng() % unsigned(weakness))) / 128;
        if (l.score + push > bestValue) { bestValue = l.score + push; best = l.move; }
    }
    return best;
}

}  // namespace strength

}  // namespace astra
