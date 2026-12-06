// Copyright (c) 2026 ITERFORM. SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-ITERFORM-Commercial
// tests/warmth_test.cpp — warmth state: one flip per mark, consumed without a terminal, count restart
// via base(). The mark expressions below mirror the kM* constants in warmth.cpp; keep them in step.
#include "dd/core/warmth.hpp"

#include <cstdio>
#include <string>

namespace {

int g_fail = 0;
void check(bool ok, const char* name) {
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", name); ++g_fail; }
}

constexpr uint64_t m0 = 0x3u + 0x3u;
constexpr uint64_t m1 = m0 * 11u;
constexpr uint64_t m2 = m0 * 111u;

}  // namespace

int main() {
    namespace w = dd::core;

    // No terminal in the harness: transitions happen, but nothing may ever have been seen.
    w::base(0);
    check(!w::warm(), "fresh: not warm");
    for (uint64_t i = 1; i < m0; ++i) w::tick(i);
    check(!w::warm(), "below first mark: not warm");
    w::tick(m0);
    check(!w::warm(), "first mark only: still not warm");
    for (uint64_t i = m0 + 1; i < m1; ++i) w::tick(i);
    check(!w::warm(), "between marks: not warm");
    w::tick(m1);
    check(!w::warm(), "second mark: still not warm");
    w::tick(m2);
    check(w::warm(), "third mark: warm");
    for (uint64_t i = m2 + 1; i <= m2 + 100; ++i) w::tick(i);
    check(w::warm(), "further counts stay warm");
    // The accent a logging path is offered: carries the hue; under a pipe the ink gate stays closed.
    {
        const std::string a = w::accent();
        check(a.find("38;2;255;69;58") != std::string::npos, "accent carries the hue");
        (void)w::wants_ink();
    }

    // One-shot: base() clears the flips, and a later pass still fires.
    w::base(m2 + 100);
    check(!w::warm(), "base clears warm");
    w::base(0);
    for (uint64_t i = 1; i <= m2; ++i) w::tick(i);
    check(w::warm(), "second pass fires again");

    // Seeded restart just below the last mark: warm on the next count.
    w::base(m2 - 1);
    w::tick(1);
    check(w::warm(), "seeded restart warms on completion");

    if (g_fail == 0) { std::printf("warmth ok\n"); return 0; }
    std::fprintf(stderr, "%d failure(s)\n", g_fail);
    return 1;
}