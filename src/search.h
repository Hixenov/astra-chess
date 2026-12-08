// SPDX-License-Identifier: GPL-3.0-or-later
// Astra Chess - Copyright (C) Astra Chess contributors. See LICENSE.
// Astra Chess - search
#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <random>
#include <vector>

#include "movegen.h"
#include "position.h"
#include "tt.h"

namespace astra {

struct Limits {
    int depth = MAX_PLY - 2;
    long long movetime = -1;
    long long wtime = -1, btime = -1, winc = 0, binc = 0;
    int movestogo = 0;
    std::uint64_t nodes = 0;      // 0 = unlimited (hard limit)
    std::uint64_t softNodes = 0;  // 0 = unlimited; stop after the iteration that passes it (data generation)
    bool infinite = false;
    bool ponder = false;  // `go ponder`: no time-based stop until ponderhit (see Searcher::startClock)
    int multiPv = 1;
    int moveOverheadMs = 10;
};

struct RootLine {
    Move move = MOVE_NONE;
    int score = 0;
};

struct SearchResult {
    Move best = MOVE_NONE;
    int score = 0;
    int depth = 0;
    std::uint64_t nodes = 0;
    std::vector<RootLine> lines;  // root lines of the last completed iteration, best first (MultiPV)
};

// Reduced strength (UCI_LimitStrength / UCI_Elo). The mapping to Elo is a rough guess, not calibrated.
namespace strength {
constexpr int MIN_ELO = 800, MAX_ELO = 2400, DEFAULT_ELO = 1500;
int levelFromElo(int elo);   // 0 (weakest) .. 20
int depthLimit(int level);   // maximum search depth at this level
constexpr int MULTI_PV = 4;  // candidate moves searched when strength is limited
// Picks a move among the candidate lines: lower levels add more random noise to the scores, so they
// sometimes prefer a worse move; level 20 nearly always plays the best line.
Move pickMove(const std::vector<RootLine>& lines, int level, std::mt19937& rng);
}  // namespace strength

class Searcher {
public:
    Searcher();  // owns its transposition table and may own helper threads (see setThreads)
    Searcher(TranspositionTable* sharedTt, std::atomic<bool>* sharedStop);  // helper worker
    void setHashMb(std::size_t mb);
    void setThreads(int n);  // Lazy SMP: n-1 helper threads share the transposition table
    int threads() const { return threads_; }
    void clear();  // new game: clears TT, history, killers
    void stop() { stop_.store(true, std::memory_order_relaxed); }

    // Pondering. The UCI thread calls startClock(true) before launching a `go ponder` search, so a
    // `ponderhit` that arrives before the search thread starts is not lost. ponderhit() restarts the
    // clock used for time management and lets the time limits apply.
    void startClock(bool ponder);
    void ponderhit();
    bool pondering() const { return pondering_.load(std::memory_order_acquire); }

    // Blocking search. `pos` is taken by value-reference and is restored on return.
    SearchResult think(Position& pos, const Limits& limits, bool printInfo = true);

private:
    static constexpr int SS_OFF = 6;  // stack_[ply + SS_OFF]; lets ss-1 .. ss-6 be read at the root
    struct Stack {
        Move move = MOVE_NONE;
        Move excluded = MOVE_NONE;
        int staticEval = VALUE_NONE;
        int doubleExt = 0;
        std::int16_t* cont = nullptr;  // continuation-history slice of the move made at this ply
    };

    int search(Position& pos, int depth, int alpha, int beta, int ply, bool cutNode);
    int qsearch(Position& pos, int alpha, int beta, int ply);
    void checkLimits();
    int quietScore(const Position& pos, Move m, int ply) const;
    int scoreMove(const Position& pos, Move m, Move ttMove, int ply) const;
    void updateCaptureStats(const Position& pos, Move bestCapture, const Move* caps, int nCaps, int bonus);
    void updateQuietStats(const Position& pos, Move best, const Move* quiets, int nQuiets, int bonus, int ply);
    void updateContinuation(int ply, Piece pc, Square to, int delta);
    void makeMoveSs(Position& pos, Move m, int ply);
    int correctedEval(const Position& pos, int raw) const;
    void updateCorrection(const Position& pos, int diff, int depth);
    struct PvLine { int score = 0; int len = 0; Move moves[MAX_PLY + 1]; };
    void printInfo(int depth, int multipvIdx, bool multi, const PvLine& line, long long elapsedMs) const;
    void resetStack();

    void init();
    void clearLocal();
    void helperThink(Position pos, int id, int maxDepth);
    std::uint64_t totalNodes() const;
    bool stopped() const { return stopFlag_->load(std::memory_order_relaxed); }
    void requestStop() { stopFlag_->store(true, std::memory_order_relaxed); }
    int hashfull() const { return tt_->hashfull(); }

    std::unique_ptr<TranspositionTable> ownTt_;
    TranspositionTable* tt_ = nullptr;
    std::vector<std::unique_ptr<Searcher>> helpers_;
    int threads_ = 1;

    std::atomic<bool> stop_{false};
    std::atomic<bool>* stopFlag_ = &stop_;
    std::atomic<std::uint64_t> publishedNodes_{0};
    std::uint64_t nodes_ = 0;
    int rootDepth_ = 0;
    int selDepth_ = 0;
    Move rootBest_ = MOVE_NONE;
    Move rootExcluded_[256];
    int nRootExcluded_ = 0;

    std::chrono::steady_clock::time_point start_;  // search start (info output)
    std::atomic<std::int64_t> tmStartNs_{0};        // time-management start (go, or ponderhit)
    std::atomic<bool> pondering_{false};
    long long tmElapsedMs() const;
    long long softMs_ = -1, hardMs_ = -1;
    std::uint64_t nodeLimit_ = 0;
    bool verbose_ = true;

    Stack stack_[MAX_PLY + SS_OFF + 4];
    Move pv_[MAX_PLY + 1][MAX_PLY + 1];
    int pvLen_[MAX_PLY + 1];
    Move killers_[MAX_PLY + 4][2];
    int history_[2][64][64];
    Move counter_[64][64];
    int capHist_[12][64][6];  // [moving piece][to][captured type]
    static constexpr int CORR_SIZE = 16384;
    int corrHist_[2][CORR_SIZE];  // pawn-structure correction of the static evaluation
    std::vector<std::int16_t> contHist_;  // [prevPiece][prevTo][piece][to]
    std::vector<std::int16_t> contDummy_;  // read-only zero slice for "no previous move"
    std::int16_t* contSlice(Piece pc, Square to) { return &contHist_[(std::size_t(pc) * 64 + to) * 768]; }
    int lmrTable_[64][64];
};

}  // namespace astra
