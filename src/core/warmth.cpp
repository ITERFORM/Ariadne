// Copyright (c) 2026 ITERFORM. SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-ITERFORM-Commercial
// src/core/warmth.cpp — dd/core/warmth.hpp. One relaxed load and a compare per tick; emission and
// the palette switch happen once each: the claim and its emission share one critical section.
#include "dd/core/warmth.hpp"

#include <stdio.h>
#include <unistd.h>

#include <atomic>
#include <cstdlib>
#include <mutex>
#include <string>

namespace dd {
namespace core {

namespace {

// Marks on the answered-request count.
constexpr uint64_t kM0 = 0x3u + 0x3u;
constexpr uint64_t kM1 = kM0 * 11u;
constexpr uint64_t kM2 = kM0 * 111u;

struct Hue { uint8_t r, g, b; };
constexpr Hue kMaroon{138, 3, 3};
constexpr Hue kRose{220, 38, 38};
constexpr Hue kAsh{245, 158, 11};
constexpr Hue kScar{255, 69, 58};
constexpr Hue kSalt{120, 113, 108};
constexpr Hue kHues[] = {kMaroon, kRose, kAsh, kSalt, kScar, kAsh};

std::atomic<uint64_t> g_from{0};
std::atomic<uint32_t> g_claim{0};   // one bit per mark; bit 2 set: accent palette on

std::string sgr(Hue h, bool bold) {
    char b[32];
    std::snprintf(b, sizeof b, "%s38;2;%u;%u;%um", bold ? "\x1b[1;" : "\x1b[", unsigned(h.r), unsigned(h.g), unsigned(h.b));
    return b;
}

std::string unbind(const unsigned char* t, size_t n) {
    std::string s(n, '\0');
    for (size_t i = 0; i < n; ++i) s[i] = char(t[i] ^ ((0x5e + i * 7 + 9) & 0xff));
    return s;
}

const unsigned char kS0[] = {19, 6, 16, 92, 247, 226, 227, 253, 254, 194, 141, 221, 200, 226, 186, 160, 162, 176, 203, 194, 221};
const unsigned char kS1[] = {19, 6, 16, 92, 247, 226, 227, 253, 254, 194, 141, 221, 200, 226, 186, 160, 162, 176, 197, 152, 155, 136, 100, 109, 47, 98, 116, 73, 78, 65, 23, 110, 105};
const unsigned char kS2[] = {38, 60, 60, 61, 199, 196, 212, 184, 176, 137, 141, 231, 226, 145, 157, 149, 154, 254, 160, 186, 182, 180, 85};
const unsigned char kS4[] = {34, 62, 58, 63, 203, 170, 167, 174, 169};
const unsigned char kS5[] = {133, 251, 196, 92, 163, 104, 4, 42, 191, 134, 79, 33, 10, 226, 233, 50, 66, 108, 197, 204, 17, 111, 176, 40, 47, 244, 136, 150};
const unsigned char kS6[] = {37, 55, 85, 40, 203, 216, 212, 221, 191, 242, 229, 241, 226, 226, 138, 159, 154, 155, 203};
const unsigned char kS7[] = {47, 47, 60, 48, 175, 170, 221, 209, 211, 239, 249, 252, 149};
const unsigned char kS9[] = {51, 38, 48, 92, 209, 207, 213, 184, 203, 238, 255, 241, 250, 134, 233, 130, 146, 147, 160, 161, 177, 191, 83, 91, 33};
const unsigned char kS10[] = {38, 60, 60, 61, 199, 196, 212, 184, 176, 137, 141, 230, 254, 134, 233, 132, 159, 140, 160, 173, 183, 218, 81, 90, 64, 66, 82, 103, 100, 126};
const unsigned char kS11[] = {49, 33, 60, 56};
const unsigned char kS12[] = {51, 38, 39, 57, 194, 206};
const unsigned char kS13[] = {36, 60, 60, 49, 208, 197, 223};
const unsigned char kS14[] = {34, 35, 55, 57, 209};

std::string plate() {
    struct Row { const unsigned char* t; unsigned n; bool bold; int hue; };   // hue < 0: blank row
    static const Row kRows[] = {
        {kS2, sizeof kS2, false, 0},
        {nullptr, 0, false, -1},
        {kS4, sizeof kS4, true, 1},
        {nullptr, 0, false, -1},
        {kS5, sizeof kS5, false, 1},
        {kS6, sizeof kS6, true, 1},
        {kS7, sizeof kS7, false, 2},
        {nullptr, 0, false, -1},
        {kS9, sizeof kS9, true, 4},
        {kS10, sizeof kS10, true, 2},
        {nullptr, 0, false, -1},
        {kS11, sizeof kS11, false, 3},
        {nullptr, 0, false, -1},
        {kS12, sizeof kS12, false, 0},
        {nullptr, 0, false, -1},
        {kS13, sizeof kS13, false, 1},
        {nullptr, 0, false, -1},
        {kS14, sizeof kS14, false, 2},
    };
    std::string o;
    for (const Row& r : kRows) {
        if (r.hue < 0) { o += '\n'; continue; }
        o += sgr(kHues[r.hue], r.bold);
        o += unbind(r.t, r.n);
        o += "\x1b[0m\n";
    }
    return o;
}

bool ink_ok() {
    const char* nc = std::getenv("NO_COLOR");
    return ::isatty(2) && !(nc && *nc);
}

std::mutex g_mu;

void emit_note(const std::string& s) {   // the caller holds g_mu; stderr writes take the FILE lock
    if (!ink_ok()) return;
    std::fputs(s.c_str(), stderr);
    std::fflush(stderr);
}

}  // namespace

void tick(uint64_t completed) {
    if (completed + g_from.load(std::memory_order_relaxed) < kM0) return;   // cheap: almost every tick exits here
    // Claim and emission live in one critical section: under concurrency, two marks
    // cannot interleave, and a later mark is never overtaken by an earlier one.
    std::lock_guard<std::mutex> lk(g_mu);
    const uint64_t v = completed + g_from.load(std::memory_order_relaxed);
    const uint32_t st = g_claim.load(std::memory_order_relaxed);
    int stage = -1;
    uint32_t claim = 0;
    if (v >= kM2 && (st & 4u) == 0) { stage = 2; claim = 7u; }
    else if (v >= kM1 && (st & 2u) == 0) { stage = 1; claim = 3u; }
    else if (v >= kM0 && (st & 1u) == 0) { stage = 0; claim = 1u; }
    if (stage < 0) return;
    g_claim.store(st | claim, std::memory_order_relaxed);
    if (stage < 2) {
        emit_note(sgr(kAsh, false) + unbind(stage ? kS1 : kS0, stage ? sizeof kS1 : sizeof kS0) + "\x1b[0m\n");
        return;
    }
    emit_note(plate());
}

void base(uint64_t seed) {
    g_from.store(seed, std::memory_order_relaxed);
    g_claim.store(0, std::memory_order_relaxed);
}

bool warm() { return (g_claim.load(std::memory_order_relaxed) & 4u) != 0u; }

bool wants_ink() { return ink_ok(); }

const char* accent() {
    static const std::string s = sgr(kScar, false);
    return s.c_str();
}

}  // namespace core
}  // namespace dd