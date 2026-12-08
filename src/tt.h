// SPDX-License-Identifier: GPL-3.0-or-later
// Astra Chess - Copyright (C) Astra Chess contributors. See LICENSE.
// Astra Chess - lock-free transposition table shared by all search threads.
//
// The table is an array of 64-byte clusters (one cache line), each holding 4 slots. A slot is two
// 64-bit words stored with relaxed atomics: `data` holds the payload and `check` holds key ^ data.
// A torn read (two threads writing the same slot) makes key ^ data mismatch, so the entry is simply
// treated as a miss (the lockless scheme used by Stockfish/Crafty).
//
// Payload: score:16 | eval:16 | move:16 | depth:8 | bound:2 | pv:1 | generation:5
// Replacement: same key > empty slot > lowest (depth - 8 * age).
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

#if defined(__SSE__) || defined(_M_X64) || defined(_M_AMD64) || defined(__x86_64__)
#include <xmmintrin.h>
#define ASTRA_PREFETCH(p) _mm_prefetch(reinterpret_cast<const char*>(p), _MM_HINT_T0)
#else
#define ASTRA_PREFETCH(p) ((void)0)
#endif

#include "types.h"

namespace astra {

enum TTBound : std::uint8_t { BOUND_NONE, BOUND_UPPER, BOUND_LOWER, BOUND_EXACT };

struct TTEntry {
    Key key = 0;
    std::int16_t score = 0;
    std::int16_t eval = 0;
    Move move = MOVE_NONE;
    std::int8_t depth = 0;
    std::uint8_t bound = BOUND_NONE;
    bool pv = false;
};

class TranspositionTable {
public:
    static constexpr int CLUSTER = 4;

    void resize(std::size_t mb) {
        std::size_t n = std::max<std::size_t>(1, mb * 1024 * 1024 / sizeof(Cluster));
        std::size_t p = 1;
        while (p * 2 <= n) p *= 2;
        clusters_.reset();
        clusters_.reset(new Cluster[p]);
        size_ = p;
        mask_ = p - 1;
        gen_ = 0;
    }
    // Clears in parallel: a 1-4 GB table would otherwise stall `ucinewgame` for seconds.
    void clear(int threads = 0) {
        if (threads <= 0) threads = int(std::max(1u, std::min(8u, std::thread::hardware_concurrency())));
        if (size_ < 4096) threads = 1;
        std::vector<std::thread> pool;
        const std::size_t per = (size_ + threads - 1) / threads;
        for (int t = 0; t < threads; ++t) {
            pool.emplace_back([this, t, per]() {
                const std::size_t a = std::min(size_, t * per), b = std::min(size_, a + per);
                for (std::size_t i = a; i < b; ++i)
                    for (Slot& s : clusters_[i].s) {
                        s.check.store(0, std::memory_order_relaxed);
                        s.data.store(0, std::memory_order_relaxed);
                    }
            });
        }
        for (auto& th : pool) th.join();
        gen_ = 0;
    }
    void newSearch() { gen_ = (gen_ + 1) & 31; }
    void prefetch(Key key) const { ASTRA_PREFETCH(&clusters_[key & mask_]); }

    bool probe(Key key, TTEntry& out) const {
        const Cluster& c = clusters_[key & mask_];
        for (const Slot& s : c.s) {
            const std::uint64_t d = s.data.load(std::memory_order_relaxed);
            const std::uint64_t k = s.check.load(std::memory_order_relaxed);
            if ((k ^ d) != key || d == 0) continue;
            out = unpack(key, d);
            return out.bound != BOUND_NONE;
        }
        return false;
    }

    void store(const TTEntry& e) {
        Cluster& c = clusters_[e.key & mask_];
        Slot* victim = nullptr;
        int victimScore = 1 << 30;
        TTEntry n = e;
        for (Slot& s : c.s) {
            const std::uint64_t d = s.data.load(std::memory_order_relaxed);
            const std::uint64_t k = s.check.load(std::memory_order_relaxed);
            if (d == 0) {  // empty
                if (victimScore > -1000) { victim = &s; victimScore = -1000; }
                continue;
            }
            if ((k ^ d) == e.key) {
                const TTEntry old = unpack(e.key, d);
                // Keep a deeper entry of the same position unless the new one is exact or from a newer search.
                if (n.bound != BOUND_EXACT && n.depth + 4 < old.depth && genOf(d) == gen_) return;
                if (n.move == MOVE_NONE) n.move = old.move;
                victim = &s;
                break;
            }
            const int age = (gen_ - genOf(d)) & 31;
            const int score = int(std::int8_t((d >> 48) & 0xFF)) - 8 * age;
            if (score < victimScore) { victim = &s; victimScore = score; }
        }
        const std::uint64_t nd = pack(n, gen_);
        victim->data.store(nd, std::memory_order_relaxed);
        victim->check.store(e.key ^ nd, std::memory_order_relaxed);
    }

    // Permill of the first 1000 clusters' slots written during the current search.
    int hashfull() const {
        const std::size_t n = std::min<std::size_t>(250, size_);
        if (!n) return 0;
        int used = 0;
        for (std::size_t i = 0; i < n; ++i)
            for (const Slot& s : clusters_[i].s) {
                const std::uint64_t d = s.data.load(std::memory_order_relaxed);
                used += d != 0 && genOf(d) == gen_;
            }
        return int(used * 1000 / (n * CLUSTER));
    }

private:
    struct Slot {
        std::atomic<std::uint64_t> check{0};
        std::atomic<std::uint64_t> data{0};
    };
    struct alignas(64) Cluster {
        Slot s[CLUSTER];
    };
    static int genOf(std::uint64_t d) { return int((d >> 59) & 31); }
    static std::uint64_t pack(const TTEntry& e, int gen) {
        return std::uint64_t(std::uint16_t(e.score)) | (std::uint64_t(std::uint16_t(e.eval)) << 16) |
               (std::uint64_t(e.move) << 32) | (std::uint64_t(std::uint8_t(e.depth)) << 48) |
               (std::uint64_t(e.bound & 3) << 56) | (std::uint64_t(e.pv ? 1 : 0) << 58) |
               (std::uint64_t(gen & 31) << 59);
    }
    static TTEntry unpack(Key key, std::uint64_t d) {
        TTEntry e;
        e.key = key;
        e.score = std::int16_t(d & 0xFFFF);
        e.eval = std::int16_t((d >> 16) & 0xFFFF);
        e.move = Move((d >> 32) & 0xFFFF);
        e.depth = std::int8_t((d >> 48) & 0xFF);
        e.bound = std::uint8_t((d >> 56) & 3);
        e.pv = (d >> 58) & 1;
        return e;
    }
    std::unique_ptr<Cluster[]> clusters_;
    std::size_t size_ = 0, mask_ = 0;
    int gen_ = 0;
};

}  // namespace astra
