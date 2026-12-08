// SPDX-License-Identifier: GPL-3.0-or-later
// Astra Chess - Copyright (C) Astra Chess contributors. See LICENSE.
#pragma once
#include <string>
namespace astra {
// Trains a (768 -> H) x 2 -> 1 x buckets SCReLU network (see nnue.h) on "FEN;result[;score]" data and exports
// an ASTN v2 file. Pure C++, no external dependencies. `lambda` blends search score (1.0) and game result (0.0).
int runTrain(const std::string& dataFile, const std::string& outFile, int hidden, int epochs, double lambda,
             int threads, double lr, int buckets);
}
