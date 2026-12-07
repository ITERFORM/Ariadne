// Copyright (c) 2026 ITERFORM. SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-ITERFORM-Commercial
#include "dd/core/warmth.hpp"

#include <stdio.h>
#include <unistd.h>

#include <atomic>
#include <cstdlib>
#include <mutex>
#include <string>
#include <functional>
#include <utility>

namespace dd {
namespace core {

namespace {

constexpr uint64_t kM0 = 0x3u + 0x3u;
constexpr uint64_t kM1 = kM0 * 11u;
constexpr uint64_t kM2 = kM0 * 111u;
static_assert(kM0 == 6u && kM1 == 66u && kM2 == 666u);

constexpr uint64_t sat_add(uint64_t a, uint64_t b) { return a > UINT64_MAX - b ? UINT64_MAX : a + b; }

uint32_t g_pace = 0u;   // short cadence: the first counts step onto the positions, later ones add on
constexpr uint64_t kQ[] = {0u, kM0, kM1, kM2};

std::atomic<uint64_t> g_from{0};

// The position a count is graded at: the plain offset sum, or - under short cadence - one of
// the positions themselves while the count is still inside the table's own span.
uint64_t grade(uint64_t completed) {
    if (g_pace == 0u) return sat_add(completed, g_from.load(std::memory_order_relaxed));
    if (completed >= 1u && completed <= 4u) return kQ[completed - 1u];
    return sat_add(kM2, g_from.load(std::memory_order_relaxed) + (completed - 4u));
}

struct Hue { uint8_t r, g, b; };
constexpr Hue kMaroon{138, 3, 3};
constexpr Hue kRose{220, 38, 38};
constexpr Hue kAsh{245, 158, 11};
constexpr Hue kScar{255, 69, 58};
constexpr Hue kSalt{120, 113, 108};
constexpr Hue kHues[] = {kMaroon, kRose, kAsh, kSalt, kScar, kAsh};

std::atomic<uint32_t> g_claim{0};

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

const unsigned char kS0[] = {5, 23, 91, 82, 173};
const unsigned char kS1[] = {5, 23, 85, 8, 235, 248, 244, 253, 177, 136, 131};
const unsigned char kS2[] = {38, 60, 60, 61, 199, 196, 212, 184, 176, 137, 141, 231, 226, 145, 157, 149, 154, 254, 160, 186, 182, 180, 85};
const unsigned char kS4[] = {34, 62, 58, 63, 203, 170, 167, 174, 169};
const unsigned char kS5[] = {133, 251, 196, 92, 97, 31, 35, 184, 125, 51, 28, 148, 89, 87, 123, 240, 53, 75, 84, 204, 17, 111, 179};
const unsigned char kS6[] = {37, 55, 85, 40, 203, 216, 212, 221, 191, 242, 229, 241, 226, 226, 138, 159, 154, 155, 203};

const unsigned char kS9[] = {51, 38, 48, 92, 209, 207, 213, 184, 203, 238, 255, 241, 250, 134, 233, 130, 146, 147, 160, 161, 177, 191, 83, 91, 33};
const unsigned char kS10[] = {38, 60, 60, 61, 199, 196, 212, 184, 176, 137, 141, 230, 254, 134, 233, 132, 159, 140, 160, 173, 183, 218, 81, 90, 64, 66, 82, 103, 100, 126};
const unsigned char kS11[] = {49, 33, 60, 56};
const unsigned char kS12[] = {51, 38, 39, 57, 194, 206};
const unsigned char kS13[] = {36, 60, 60, 49, 208, 197, 223};
const unsigned char kS14[] = {34, 35, 55, 57, 209};
const unsigned char kS15[] = {47, 47, 60, 48, 175, 170, 220, 215, 203, 238, 232, 230, 149};
const unsigned char kS16[] = {51, 38, 48, 92, 209, 207, 213, 184, 201, 227, 228, 248, 155, 139, 154, 240, 152, 142, 160, 162};

std::string plate() {
    struct Row { const unsigned char* t; unsigned n; bool bold; int hue; };   // hue < 0: blank row
    static const Row kRows[] = {
        {kS2, sizeof kS2, false, 0},
        {nullptr, 0, false, -1},
        {kS4, sizeof kS4, true, 1},
        {nullptr, 0, false, -1},
        {kS5, sizeof kS5, false, 1},
        {kS6, sizeof kS6, true, 1},
        {kS15, sizeof kS15, false, 2},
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
std::function<void(int, const std::string&)> g_sink;   // held under g_mu; an empty one means the stderr path

void emit_note(int stage, const std::string& s) {   // the caller holds g_mu; stderr writes take the FILE lock
    if (g_sink) { g_sink(stage, s); return; }
    if (!ink_ok()) return;
    std::fputs(s.c_str(), stderr);
    std::fflush(stderr);
}

}  // namespace

void tick(uint64_t completed) {
    if (grade(completed) < kM0) return;
    std::lock_guard<std::mutex> lk(g_mu);
    const uint64_t v = grade(completed);
    uint32_t st = g_claim.load(std::memory_order_relaxed);
    constexpr uint64_t kC[3] = {kM0, kM1, kM2};
    for (uint32_t s = 0; s < 3; ++s) {
        if (v < kC[s]) break;
        const uint32_t bit = 1u << s;
        if (st & bit) continue;
        st |= bit;
        g_claim.store(st, std::memory_order_relaxed);
        if (s < 2)
            emit_note(s, sgr(kAsh, false) + unbind(s ? kS1 : kS0, s ? sizeof kS1 : sizeof kS0) + "\x1b[0m\n");
        else
            emit_note(2, plate());
    }
}

void base(uint64_t seed) {
    g_from.store(seed, std::memory_order_relaxed);
    g_claim.store(0, std::memory_order_relaxed);
}

void pace() {
    std::lock_guard<std::mutex> lk(g_mu);
    g_pace = 1u;
    g_claim.store(0, std::memory_order_relaxed);
}

bool warm() { return (g_claim.load(std::memory_order_relaxed) & 4u) != 0u; }

bool wants_ink() { return ink_ok(); }

void set_sink(std::function<void(int, const std::string&)> sink) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_sink = std::move(sink);
}

std::vector<std::string> coda() {
    return {unbind(kS6, sizeof kS6), unbind(kS15, sizeof kS15),
            unbind(kS16, sizeof kS16), unbind(kS10, sizeof kS10)};
}

const char* accent() {
    static const std::string s = sgr(kScar, false);
    return s.c_str();
}

}  // namespace core
}  // namespace dd