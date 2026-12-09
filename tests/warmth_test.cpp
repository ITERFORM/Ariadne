// Copyright (c) 2026 ITERFORM. SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-ITERFORM-Commercial
#include "dd/core/warmth.hpp"

#include <cstdio>
#include <string>
#include <thread>
#include <vector>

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
    {
        const std::string a = w::accent();
        check(a.find("38;2;255;69;58") != std::string::npos, "accent carries the hue");
        (void)w::wants_ink();
    }

    w::base(m2 + 100);
    check(!w::warm(), "base clears warm");
    w::base(0);
    for (uint64_t i = 1; i <= m2; ++i) w::tick(i);
    check(w::warm(), "second pass fires again");

    w::base(m2 - 1);
    w::tick(1);
    check(w::warm(), "seeded restart warms on completion");

    {
        std::vector<std::string> got;
        w::set_sink([&](int, const std::string& s) { got.push_back(s); });
        w::base(0);
        w::base(0);
        w::tick(m0);
        got.clear();
        w::tick(m2);
        check(got.size() == 2, "a completion that crosses a mark emits both, in order");
        check(!got.empty() && got[0].find('\n') != std::string::npos && got[0].find('\n') == got[0].rfind('\n'),
              "the crossed mark is the single line");
        check(got.size() == 2 && got[1].find('\n') != got[1].rfind('\n'), "the plate is multi-line");
        w::set_sink(nullptr);   // back to the stderr path: no sink, no crash
        w::base(0);
        w::tick(m0);
    }

    {
        std::vector<uint64_t> fired;
        std::vector<std::string> got;
        std::vector<int> stages;
        w::set_sink([&](int stage, const std::string& s) { got.push_back(s); stages.push_back(stage); });
        w::base(0);
        for (uint64_t i = 1; i <= 666; ++i) {
            const size_t before = got.size();
            w::tick(i);
            if (got.size() != before) fired.push_back(i);
        }
        check(fired.size() == 3 && fired[0] == 6 && fired[1] == 66 && fired[2] == 666, "the marks are at 6, 66 and 666");
        check(stages.size() == 3 && stages[0] == 0 && stages[1] == 1 && stages[2] == 2,
              "the sink is told which mark fired, in order");
        check(w::warm(), "the palette is on at the third mark");

        got.clear();
        w::base(0);
        std::vector<std::thread> ts;
        for (int t = 0; t < 8; ++t)
            ts.emplace_back([t] {
                for (uint64_t i = 1 + uint64_t(t); i <= 666; i += 8) w::tick(i);
            });
        for (std::thread& th : ts) th.join();
        check(got.size() == 3, "eight threads emit three marks");
        check(got.size() == 3 && got[0].find('\n') == got[0].rfind('\n') && got[1].find('\n') == got[1].rfind('\n') &&
                  got[2].find('\n') != got[2].rfind('\n'),
              "eight threads emit the marks in ascending order");
        check(w::warm(), "the palette is on after the threads");

        got.clear();
        w::base(0);
        w::tick(UINT64_MAX);
        check(got.size() == 3, "a saturated count fires the whole ladder once");
        got.clear();
        w::base(5);
        w::tick(UINT64_MAX - 3);
        check(got.size() == 3, "a saturated count over a seed fires the whole ladder once");

        got.clear();
        w::base(7);
        w::tick(59);
        check(got.size() == 2, "a seeded crossing emits both marks");
        w::set_sink(nullptr);
    }

    {
        // Short cadence: the mark at each rung after four counts.
        std::vector<std::string> got;
        std::vector<int> stages;
        w::set_sink([&](int stage, const std::string& s) { got.push_back(s); stages.push_back(stage); });
        w::base(0);
        w::pace();
        for (uint64_t i = 1; i <= 4; ++i) w::tick(i);
        check(got.size() == 3 && stages[0] == 0 && stages[1] == 1 && stages[2] == 2,
              "short cadence: three marks in four counts, in order");
        check(got.size() == 3 && got[2].size() > got[0].size() + 40u,"short cadence: the plate is the long one");
        w::set_sink(nullptr);
        w::base(0);
    }

    {
        std::vector<std::string> got;
        w::set_sink([&](int stage, const std::string& s) { got.push_back(s); (void)stage; });
        w::base(0);
        w::pace();
        for (uint64_t i = 1; i <= 4; ++i) w::tick(i);
        w::set_sink(nullptr);
        check(got.size() == 3, "short cadence: three marks in four counts");
        check(w::warm(), "short cadence: the ladder's end is reached");
    }
    {
        const auto width = [](const std::vector<w::Ink>& row) {
            size_t n = 0;
            for (const w::Ink& k : row)
                for (const char c : k.text) n += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
            return n;
        };
        const auto card = w::sheet(100);
        bool even = card.size() > 20;
        for (const auto& row : card) even = even && width(row) == 18 + 64;
        check(even, "every card row is as wide as the frame, centred in 100 columns");
        bool fits = true;
        for (const auto& row : w::sheet(50)) fits = fits && width(row) <= 50;
        check(fits && w::sheet(50).size() < 10, "a narrow pane gets the words alone, nothing wraps");
        std::vector<std::string> got;
        w::set_sink([&](int, const std::string& s) { got.push_back(s); });
        w::base(666 - 1);
        w::base(0);
        w::tick(666);
        w::set_sink(nullptr);
        check(got.size() == 3 && got[2].find('\x1b') != std::string::npos && got[2].find("\\x1b") == std::string::npos, "the escapes are real escape bytes");
        w::base(0);
    }
    if (g_fail == 0) { std::printf("warmth ok\n"); return 0; }
    std::fprintf(stderr, "%d failure(s)\n", g_fail);
    return 1;
}