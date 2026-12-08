// SPDX-License-Identifier: GPL-3.0-or-later
// Astra Chess - Copyright (C) Astra Chess contributors. See LICENSE.
#include "nnue.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>

#include "position.h"

#if defined(__AVX2__)
#include <immintrin.h>
#define ASTRA_AVX2 1
#endif

namespace astra {
namespace nnue {

namespace {
inline const std::int16_t* column(const Network& net, Color persp, Piece pc, Square sq) {
    return &net.featureWeights[std::size_t(featureIndex(persp, pc, sq)) * net.hidden];
}
}  // namespace

void addFeature(const Network& net, Accumulator& acc, Piece pc, Square sq) {
    const int h = net.hidden;
    for (int persp = 0; persp < 2; ++persp) {
        const std::int16_t* w = column(net, Color(persp), pc, sq);
        std::int16_t* a = acc.v[persp];
        for (int i = 0; i < h; ++i) a[i] = std::int16_t(a[i] + w[i]);
    }
}

void subFeature(const Network& net, Accumulator& acc, Piece pc, Square sq) {
    const int h = net.hidden;
    for (int persp = 0; persp < 2; ++persp) {
        const std::int16_t* w = column(net, Color(persp), pc, sq);
        std::int16_t* a = acc.v[persp];
        for (int i = 0; i < h; ++i) a[i] = std::int16_t(a[i] - w[i]);
    }
}

void applyDelta(const Network& net, const Accumulator& src, Accumulator& dst, const Delta& d) {
    const int h = net.hidden;
    for (int persp = 0; persp < 2; ++persp) {
        const Color c = Color(persp);
        const std::int16_t* s = src.v[persp];
        std::int16_t* o = dst.v[persp];
        const std::int16_t* a0 = d.nAdd > 0 ? column(net, c, d.addP[0], d.addS[0]) : nullptr;
        const std::int16_t* a1 = d.nAdd > 1 ? column(net, c, d.addP[1], d.addS[1]) : nullptr;
        const std::int16_t* s0 = d.nSub > 0 ? column(net, c, d.subP[0], d.subS[0]) : nullptr;
        const std::int16_t* s1 = d.nSub > 1 ? column(net, c, d.subP[1], d.subS[1]) : nullptr;
        if (a0 && s0 && !a1 && !s1) {  // quiet move: one add, one sub
            for (int i = 0; i < h; ++i) o[i] = std::int16_t(s[i] + a0[i] - s0[i]);
        } else if (a0 && s0 && s1 && !a1) {  // capture
            for (int i = 0; i < h; ++i) o[i] = std::int16_t(s[i] + a0[i] - s0[i] - s1[i]);
        } else {
            for (int i = 0; i < h; ++i) {
                int v = s[i];
                if (a0) v += a0[i];
                if (a1) v += a1[i];
                if (s0) v -= s0[i];
                if (s1) v -= s1[i];
                o[i] = std::int16_t(v);
            }
        }
    }
}

void refresh(const Network& net, const Position& pos, Accumulator& acc) {
    for (int persp = 0; persp < 2; ++persp)
        for (int i = 0; i < net.hidden; ++i) acc.v[persp][i] = net.featureBias[i];
    Bitboard occ = pos.occupied();
    while (occ) {
        const Square s = popLsb(occ);
        addFeature(net, acc, pos.pieceOn(s), s);
    }
}

int evaluate(const Network& net, const Accumulator& acc, Color stm, int pieceCount) {
    const int h = net.hidden;
    const int b = bucketOf(pieceCount, net.buckets);
    const std::int16_t* w = &net.outputWeights[std::size_t(b) * 2 * h];
    const std::int16_t* us = acc.v[stm];
    const std::int16_t* them = acc.v[~stm];
    std::int64_t sum = 0;
    if (net.activation == ACT_SCRELU) {
#if ASTRA_AVX2
        if (h % 16 == 0) {
            const __m256i zero = _mm256_setzero_si256(), qa = _mm256_set1_epi16(QA);
            __m256i s = _mm256_setzero_si256();
            for (int side = 0; side < 2; ++side) {
                const std::int16_t* a = side == 0 ? us : them;
                const std::int16_t* ww = w + side * h;
                for (int i = 0; i < h; i += 16) {
                    __m256i v = _mm256_load_si256(reinterpret_cast<const __m256i*>(a + i));
                    v = _mm256_min_epi16(_mm256_max_epi16(v, zero), qa);
                    const __m256i t = _mm256_mullo_epi16(v, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ww + i)));
                    s = _mm256_add_epi32(s, _mm256_madd_epi16(t, v));
                }
            }
            __m128i x = _mm_add_epi32(_mm256_castsi256_si128(s), _mm256_extracti128_si256(s, 1));
            x = _mm_add_epi32(x, _mm_shuffle_epi32(x, 0x4E));
            x = _mm_add_epi32(x, _mm_shuffle_epi32(x, 0xB1));
            sum = _mm_cvtsi128_si32(x);
        } else
#endif
        {
            for (int i = 0; i < h; ++i) {
                const int a = std::clamp<int>(us[i], 0, QA), c = std::clamp<int>(them[i], 0, QA);
                sum += std::int64_t(std::int16_t(a * w[i])) * a + std::int64_t(std::int16_t(c * w[h + i])) * c;
            }
        }
        sum = sum / QA + net.outputBias[b];
    } else {
        for (int i = 0; i < h; ++i) {
            sum += std::clamp<int>(us[i], 0, QA) * w[i];
            sum += std::clamp<int>(them[i], 0, QA) * w[h + i];
        }
        sum += net.outputBias[b];
    }
    return int(sum * SCALE / (QA * QB));
}

namespace {

struct Reader {
    const unsigned char* p;
    std::size_t left;
    bool ok = true;
    template <typename T>
    T get() {
        T v{};
        if (left < sizeof(T)) { ok = false; return v; }
        std::memcpy(&v, p, sizeof(T));
        p += sizeof(T);
        left -= sizeof(T);
        return v;
    }
    template <typename T>
    void vec(std::vector<T>& v, std::size_t n) {
        v.resize(n);
        if (left < n * sizeof(T)) { ok = false; return; }
        std::memcpy(v.data(), p, n * sizeof(T));
        p += n * sizeof(T);
        left -= n * sizeof(T);
    }
};

template <typename T>
void writeVal(std::ofstream& out, T v) { out.write(reinterpret_cast<const char*>(&v), sizeof(T)); }

}  // namespace

bool loadFromMemory(const unsigned char* data, std::size_t size, Network& out, std::string& err) {
    Reader r{data, size};
    if (size < 16 || std::memcmp(data, "ASTN", 4) != 0) { err = "bad magic (not an ASTN network)"; return false; }
    r.p += 4; r.left -= 4;
    const std::uint32_t version = r.get<std::uint32_t>();
    const std::uint32_t featureSet = r.get<std::uint32_t>();
    const std::uint32_t hidden = r.get<std::uint32_t>();
    if (version != 1 && version != 2) { err = "unsupported network version " + std::to_string(version); return false; }
    if (featureSet != FEATURE_SET_PS768) { err = "unsupported feature set"; return false; }
    if (hidden == 0 || hidden > std::uint32_t(MAX_HIDDEN)) { err = "hidden size out of range (1.." + std::to_string(MAX_HIDDEN) + ")"; return false; }
    Network n;
    n.hidden = int(hidden);
    if (version == 2) {
        n.activation = int(r.get<std::uint32_t>());
        n.buckets = int(r.get<std::uint32_t>());
        if (n.activation != ACT_CRELU && n.activation != ACT_SCRELU) { err = "unknown activation"; return false; }
        if (n.buckets < 1 || n.buckets > MAX_BUCKETS) { err = "output bucket count out of range"; return false; }
    }
    r.vec(n.featureWeights, std::size_t(INPUTS) * hidden);
    r.vec(n.featureBias, hidden);
    r.vec(n.outputWeights, std::size_t(n.buckets) * 2 * hidden);
    r.vec(n.outputBias, std::size_t(n.buckets));
    if (!r.ok) { err = "file truncated"; return false; }
    if (r.left != 0) { err = "trailing data after network"; return false; }
    out = std::move(n);
    return true;
}

bool load(const std::string& path, Network& out, std::string& err) {
    std::ifstream in(path, std::ios::binary);
    if (!in) { err = "cannot open file"; return false; }
    const std::vector<unsigned char> buf((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return loadFromMemory(buf.data(), buf.size(), out, err);
}

bool writeRandom(const std::string& path, int hidden, std::uint64_t seed, std::string& err) {
    if (hidden <= 0 || hidden > MAX_HIDDEN) { err = "hidden size out of range"; return false; }
    std::ofstream out(path, std::ios::binary);
    if (!out) { err = "cannot create file"; return false; }
    std::uint64_t s = seed ? seed : 1;
    auto next = [&]() { s ^= s >> 12; s ^= s << 25; s ^= s >> 27; return s * 2685821657736338717ULL; };
    const int buckets = 8;
    out.write("ASTN", 4);
    writeVal<std::uint32_t>(out, FORMAT_VERSION);
    writeVal<std::uint32_t>(out, FEATURE_SET_PS768);
    writeVal<std::uint32_t>(out, std::uint32_t(hidden));
    writeVal<std::uint32_t>(out, ACT_SCRELU);
    writeVal<std::uint32_t>(out, buckets);
    for (std::size_t i = 0; i < std::size_t(INPUTS) * hidden; ++i) writeVal<std::int16_t>(out, std::int16_t(int(next() % 41) - 20));
    for (int i = 0; i < hidden; ++i) writeVal<std::int16_t>(out, std::int16_t(int(next() % 61) - 30));
    for (int i = 0; i < buckets * 2 * hidden; ++i) writeVal<std::int16_t>(out, std::int16_t(int(next() % 41) - 20));
    for (int i = 0; i < buckets; ++i) writeVal<std::int32_t>(out, 0);
    return bool(out);
}

}  // namespace nnue
}  // namespace astra
