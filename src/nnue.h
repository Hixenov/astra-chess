// SPDX-License-Identifier: GPL-3.0-or-later
// Astra Chess - Copyright (C) Astra Chess contributors. See LICENSE.
// Astra Chess - NNUE architecture (inference side)
//
// Architecture "(768 -> H) x 2 -> 1 x B" (single hidden layer, perspective network):
//   * 768 input features per perspective: (own/enemy) x (6 piece types) x 64 squares,
//     squares are mirrored vertically for the black perspective.
//   * Hidden layer of H neurons (H <= MAX_HIDDEN), one accumulator per perspective,
//     updated incrementally on make/unmake.
//   * Activation: CReLU clamp(x, 0, 1) (v1 files) or SCReLU clamp(x, 0, 1)^2 (v2 files).
//   * Output: [act(acc[stm]) | act(acc[!stm])] . w[bucket] + b[bucket], with B output buckets
//     selected by the number of pieces on the board (B = 1 for v1 files).
//
// Quantisation: feature weights/biases are int16 scaled by QA, output weights are int16
// scaled by QB, output bias is int32 scaled by QA*QB.
//   CReLU : eval_cp = (sum clamp(a)*w + bias) * SCALE / (QA*QB)
//   SCReLU: eval_cp = (sum clamp(a)^2*w / QA + bias) * SCALE / (QA*QB)
//
// File format (little endian), "ASTN":
//   v1: char[4] "ASTN"; u32 1; u32 featureSet = 1; u32 hidden;
//       i16 fw[768][hidden]; i16 fb[hidden]; i16 ow[2*hidden]; i32 ob
//   v2: char[4] "ASTN"; u32 2; u32 featureSet = 1; u32 hidden; u32 activation (0 CReLU, 1 SCReLU); u32 buckets;
//       i16 fw[768][hidden]; i16 fb[hidden]; i16 ow[buckets][2*hidden]; i32 ob[buckets]
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "types.h"

namespace astra {
class Position;

namespace nnue {

constexpr int INPUTS = 768;
constexpr int MAX_HIDDEN = 1024;
constexpr int MAX_BUCKETS = 8;
constexpr int QA = 255;
constexpr int QB = 64;
constexpr int SCALE = 400;
constexpr std::uint32_t FORMAT_VERSION = 2;
constexpr std::uint32_t FEATURE_SET_PS768 = 1;
enum Activation : std::uint32_t { ACT_CRELU = 0, ACT_SCRELU = 1 };

struct Accumulator {
    Accumulator() {}  // deliberately uninitialised: filled by refresh() or an incremental update
    alignas(64) std::int16_t v[2][MAX_HIDDEN];
};

struct Network {
    int hidden = 0;
    int activation = ACT_CRELU;
    int buckets = 1;
    std::vector<std::int16_t> featureWeights;  // [INPUTS][hidden]
    std::vector<std::int16_t> featureBias;     // [hidden]
    std::vector<std::int16_t> outputWeights;   // [buckets][2 * hidden]
    std::vector<std::int32_t> outputBias;      // [buckets]
};

inline int featureIndex(Color perspective, Piece pc, Square sq) {
    const int rel = colorOf(pc) == perspective ? 0 : 1;
    const int s = perspective == WHITE ? sq : (sq ^ 56);
    return (rel * 6 + typeOf(pc)) * 64 + s;
}
inline int bucketOf(int pieceCount, int buckets) {
    if (buckets <= 1) return 0;
    const int b = (pieceCount - 2) * buckets / 31;
    return b < 0 ? 0 : (b >= buckets ? buckets - 1 : b);
}

// A feature change list for one move (at most 2 additions and 2 removals).
struct Delta {
    int nAdd = 0, nSub = 0;
    Piece addP[2]; Square addS[2];
    Piece subP[2]; Square subS[2];
};

void addFeature(const Network& net, Accumulator& acc, Piece pc, Square sq);
void subFeature(const Network& net, Accumulator& acc, Piece pc, Square sq);
// dst = src + delta (both perspectives); dst may not alias src.
void applyDelta(const Network& net, const Accumulator& src, Accumulator& dst, const Delta& d);
void refresh(const Network& net, const Position& pos, Accumulator& acc);
int evaluate(const Network& net, const Accumulator& acc, Color stm, int pieceCount);

bool load(const std::string& path, Network& out, std::string& err);
bool loadFromMemory(const unsigned char* data, std::size_t size, Network& out, std::string& err);
// Writes a deterministic pseudo-random v2 network (for tests / plumbing checks only).
bool writeRandom(const std::string& path, int hidden, std::uint64_t seed, std::string& err);

}  // namespace nnue
}  // namespace astra
