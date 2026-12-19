// Copyright (c) 2026 ITERFORM. SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-ITERFORM-Commercial
#include "dd/core/warmth.hpp"

#include <stdio.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <atomic>
#include <cstdlib>
#include <mutex>
#include <random>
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

constexpr uint32_t kVoid = 0x080609, kWine = 0x6E0F22, kThorn = 0xA8223A, kRose = 0xDC2041, kEmber = 0xFF5A3C, kBone = 0xE9DADD;
constexpr uint32_t kScar = 0xFF453A;

std::atomic<uint32_t> g_claim{0};

std::string sgr(const Ink& k) {
    char b[96];
    int n = std::snprintf(b, sizeof b, "\x1b[0;%s%s38;2;%u;%u;%u", k.bold ? "1;" : "", k.italic ? "3;" : "", unsigned(k.fg >> 16 & 255),
                          unsigned(k.fg >> 8 & 255), unsigned(k.fg & 255));
    if (k.bg) n += std::snprintf(b + n, sizeof b - size_t(n), ";48;2;%u;%u;%u", unsigned(k.bg >> 16 & 255), unsigned(k.bg >> 8 & 255), unsigned(k.bg & 255));
    return std::string(b, size_t(n)) + "m";
}

std::string unbind(const unsigned char* t, size_t n) {
    std::string s(n, '\0');
    for (size_t i = 0; i < n; ++i) s[i] = char(t[i] ^ ((0x5e + i * 7 + 9) & 0xff));
    return s;
}
template <size_t N> std::string open_(const unsigned char (&t)[N]) { return unbind(t, N); }

const unsigned char kS0[] = {5, 23, 91, 82, 173};
const unsigned char kS1[] = {5, 23, 85, 8, 235, 248, 244, 253, 177, 136, 131};
const unsigned char kV0[] = {
    0x26, 0x3c, 0x3c, 0x3d, 0xc7, 0xc4, 0xd4, 0xb8, 0xb0, 0x89, 0x8d, 0xe6, 0xfe, 0x86, 0xe9, 0x84, 0x9f, 0x8c, 0xa0, 0xad, 0xb7};
const unsigned char kV1[] = {
    0x22, 0x3e, 0x3a, 0x3f, 0xcb, 0xaa, 0xa7, 0xae, 0xa9};
const unsigned char kV2[] = {
    0x25, 0x4e, 0x2c, 0x5c, 0xa3, 0xaa, 0xc5, 0xb8, 0xd7, 0x86, 0xff, 0x94, 0xfe, 0xe2, 0x8c, 0xf0, 0xf7, 0xfe, 0xb1, 0xcc, 0xbb, 0xda, 0x44, 0x28,
    0x56, 0x36, 0x3d, 0x04, 0x68, 0x12, 0x76, 0x60, 0x0a, 0x6e, 0x10};
const unsigned char kV3[] = {
    0x25, 0x01, 0x07, 0x12, 0xa3, 0xee, 0xfe, 0xef, 0xf1, 0x86, 0xc4, 0xda, 0x9b, 0x8e, 0xa0, 0xbd, 0xb5, 0xb1, 0xc5, 0x9b, 0x9b, 0x9f, 0x73, 0x6d,
    0x2f, 0x62, 0x75, 0x41, 0x0b, 0x5e, 0x56, 0x33, 0x33, 0x6e, 0x21, 0x34, 0x0a, 0x04, 0x16, 0x0b, 0x5f, 0xe1, 0xe2, 0xb8};
const unsigned char kV4[] = {
    0x17, 0x0f, 0x06, 0x08, 0xa3, 0xef, 0xe7, 0xfd, 0xed, 0xdf, 0x8d, 0xc3, 0xda, 0xae, 0xa5, 0xf0, 0xa3, 0xb6, 0x80, 0xcc, 0x9f, 0x9b, 0x63, 0x71,
    0x7d, 0x7f, 0x73, 0x50, 0x43, 0x12, 0x55, 0x25, 0x33, 0x6e, 0x33, 0x3d, 0x0f, 0x06, 0x5d};
const unsigned char kV5[] = {
    0x14, 0x06, 0x10, 0x5c, 0xf4, 0xeb, 0xfd, 0xf3, 0xfa, 0xc2, 0x8d, 0xc0, 0xd3, 0xa7, 0xe9, 0xb4, 0xb6, 0xac, 0x8e, 0xcc, 0x9c, 0x94, 0x21, 0x7c,
    0x67, 0x64, 0x78, 0x45, 0x4f, 0x12, 0x40, 0x2f, 0x32, 0x6e, 0x31, 0x35, 0x07, 0x4a, 0x1f, 0x17, 0x0b, 0xa6, 0xfe, 0xf1, 0xec, 0x8e};
const unsigned char kV6[] = {
    0x06, 0x00, 0x11, 0x5c, 0xf4, 0xe2, 0xf0, 0xec, 0xbf, 0xdf, 0xc2, 0xc1, 0x9b, 0xb6, 0xa1, 0xbf, 0xa2, 0xb9, 0x8d, 0x98, 0xd3, 0x9c, 0x6e, 0x7a,
    0x68, 0x79, 0x69, 0x50, 0x4e, 0x5c, 0x15, 0x60, 0x2c, 0x2b, 0x25, 0x28, 0x43, 0x03, 0x05, 0x58, 0x1e, 0xea, 0xe1, 0xba};
const unsigned char kV7[] = {
    0x2f, 0x4e, 0x34, 0x5c, 0xca, 0xaa, 0xdd, 0xb8, 0xb3, 0x86, 0x8d, 0x94, 0xf6, 0xe2, 0x86, 0xf0, 0x83, 0xfe, 0xad, 0xcc, 0xb6, 0xda, 0x53};
const unsigned char kV8[] = {
    0x0f, 0x0f, 0x1c, 0x10, 0xaf, 0xaa, 0xdd, 0xf1, 0xf3, 0xcf, 0xd9, 0xdc, 0x97, 0xe2, 0xab, 0xbf, 0xa5, 0xb0, 0xc5, 0x85, 0x9d, 0xda, 0x4d, 0x61,
    0x62, 0x74, 0x72};
const unsigned char kTint[] = {
    0x6f, 0x68, 0x7c, 0x68, 0x8b, 0x86, 0xf9, 0x97, 0xbe, 0x3e, 0xb2, 0x9a, 0x60, 0x84, 0xf1, 0xeb, 0xc7, 0xc9, 0x15, 0x9d, 0xa7, 0xd8, 0x08, 0x07,
    0x52, 0x18, 0x02, 0x10, 0x21, 0x26, 0xb2, 0x54, 0x6c, 0xa0, 0x77, 0x1a, 0x25, 0x61, 0x69, 0x36, 0x73, 0x9c, 0x5b, 0xb6, 0xa4, 0x60, 0x9b, 0x85,
    0xe7, 0xb2, 0xde, 0x9a, 0xdf, 0xc6, 0xb3, 0xe4, 0xf4};
const unsigned char kGrain[] = {
    0x87, 0x8e, 0x75, 0x7d, 0x81, 0x89, 0x90, 0x78, 0x7f, 0x06, 0xac, 0xb7, 0xbf, 0xc1, 0xcc, 0x70, 0xd6, 0xd8, 0x05, 0x4c, 0xf6, 0xde, 0x04, 0xe8,
    0x0a, 0x10, 0xfd, 0xa4, 0x2c, 0x16, 0x38, 0xa0, 0x67, 0x4d, 0xb5, 0xdc, 0x60, 0x6c, 0x79, 0xb8, 0x7a, 0x87, 0x6d, 0x54, 0x9c, 0x86, 0xa0, 0x70,
    0xbd, 0xb6, 0x85, 0xcb, 0x33, 0x9a, 0xe6, 0xcc, 0xed, 0x36, 0xf5, 0x0f, 0x07, 0x32, 0x14, 0x28, 0x26, 0xce, 0x35, 0x3d, 0x07, 0x4f, 0xf1, 0x59,
    0x51, 0x6d, 0x6e, 0x76, 0x7b, 0x8e, 0x83, 0x92, 0x9e, 0x7e, 0xa6, 0xe8, 0xb1, 0xbb, 0x41, 0xc4, 0xc1, 0xfd, 0xfd, 0xe9, 0xe9, 0xd8, 0xfb, 0x0d,
    0x0e, 0x09, 0x14, 0x3c, 0x22, 0x25, 0x35, 0x36, 0x3b, 0x49, 0x47, 0x59, 0x5c, 0x63, 0x49, 0x77, 0x74, 0x70, 0xa5, 0x8b, 0xa3, 0x98, 0x8b, 0x2b,
    0xa5, 0xb5, 0xb9, 0xeb, 0x85, 0xfd, 0x9a, 0xee, 0xec, 0xae, 0xc5, 0xd1, 0x0f, 0x03, 0x16, 0x11, 0x12, 0x24, 0x27, 0x37, 0x34, 0x6c, 0x06, 0x7e,
    0x1c, 0x5d, 0x75, 0x2c, 0x7f, 0x6b, 0x91, 0xba, 0x9e, 0x9a, 0xbc, 0xad, 0xa6, 0xba, 0xbb, 0xca, 0xc8, 0x40, 0xd6, 0xde, 0xe2, 0xea, 0xf0, 0xb8,
    0xf6, 0x17, 0x1d, 0x06, 0x16, 0x32, 0x6b, 0x38, 0x30, 0x32, 0x4f, 0x6e, 0x5b, 0x50, 0x62, 0x63, 0x61, 0x56, 0x78, 0xab, 0xcb, 0x9b, 0x88, 0xb0,
    0xaa, 0xbf, 0x97, 0xad, 0xce, 0xe6, 0xd9, 0xdf, 0xdd, 0x86, 0xef, 0xff, 0xf3, 0x00, 0x2f, 0x17, 0x57, 0x17, 0x34, 0x21, 0x3b, 0x38, 0x50, 0x45,
    0x7f, 0x47, 0x5f, 0x74, 0x67, 0x63, 0xf9, 0x8f, 0x89, 0xc8, 0x92, 0xdc, 0xaa, 0xb8, 0xb9, 0xba, 0x92, 0xf4, 0xc0, 0xd6, 0xd3, 0xef, 0xe1, 0xf2,
    0xfe, 0x9e, 0x0d, 0x08, 0x55, 0x1d, 0x61, 0x24, 0x2d, 0x3e, 0x2d, 0x55, 0x1b, 0x43, 0x5b, 0x6d, 0x77, 0x7f, 0x77, 0x6d, 0x8e, 0x83, 0xb1, 0x99,
    0x91, 0xe0, 0xac, 0xf4, 0xb3, 0xce, 0xe8, 0xd9, 0xe5, 0xd3, 0xe7, 0xe4, 0xfe, 0xea, 0x13, 0x0a, 0x3f, 0x07, 0x11, 0x23, 0x2b, 0x30, 0x32, 0x44,
    0x41, 0x4b, 0x75, 0x75, 0x03, 0x63, 0x60, 0x6a, 0x7d, 0xf6, 0x8f, 0x85, 0xab, 0xb0, 0xb8, 0xbc, 0xb2, 0xb0, 0xca, 0xcf, 0xdc, 0xfa, 0xe0, 0x48,
    0xe3, 0xde, 0xef, 0x35, 0x06, 0x3a, 0x14, 0x30, 0x36, 0x3c, 0x38, 0x35, 0x40, 0x41, 0x58, 0xb8, 0x7f, 0x6f, 0x6f, 0x79, 0x5c, 0x8b, 0x85, 0xb8,
    0x9a, 0x8f, 0xa9, 0xab, 0x93, 0xb3, 0xca, 0xcb, 0x2f, 0xf6, 0xd4, 0xf5, 0x6b, 0xe2, 0xfb, 0x12, 0x0e, 0x8e, 0x16, 0x17, 0x24, 0xca, 0x31, 0x31,
    0x38, 0xc6, 0x4a, 0x56, 0x52, 0xc2, 0x65, 0x7b, 0x7d, 0x9e, 0x65, 0x8c, 0x82, 0x9b, 0x61, 0xa7, 0xa4, 0x56, 0x5d, 0xc4, 0xc2, 0x32, 0xd1, 0xeb,
    0x07, 0x0e, 0x15, 0xbc, 0x0d, 0xea, 0xf1, 0x98, 0x18, 0x24, 0x2c, 0x74, 0x33, 0xa2, 0xa9, 0xd0, 0x55, 0x55, 0x60, 0x2c, 0x7c, 0x9a, 0x61, 0x08,
    0x8e, 0x93, 0xfd, 0xa0};

constexpr int kSpan = 56, kDeep = 15, kInner = 62;   // art columns, art rows, columns inside the frame

std::string repeat(const char* g, int n) {
    std::string s;
    for (int i = 0; i < n; ++i) s += g;
    return s;
}

// The art: its left half as runs ((length - 1) << 5 | colour), mirrored; two pixels to a cell.
[[maybe_unused]] std::vector<std::vector<Ink>> art() {
    const std::string tint = open_(kTint), grain = open_(kGrain);
    std::vector<uint8_t> px;
    for (const unsigned char c : grain) px.insert(px.end(), size_t(c >> 5) + 1, uint8_t(c & 31));
    px.resize(size_t(kSpan / 2) * kDeep * 2, 0);
    const auto at = [&](int x, int y) { return int(px[size_t(y) * (kSpan / 2) + size_t(x < kSpan / 2 ? x : kSpan - 1 - x)]); };
    const auto hue = [&](int i) {
        return uint32_t(uint8_t(tint[size_t(3 * i)])) << 16 | uint32_t(uint8_t(tint[size_t(3 * i + 1)])) << 8 | uint8_t(tint[size_t(3 * i + 2)]);
    };
    std::vector<std::vector<Ink>> rows(kDeep);
    for (int r = 0; r < kDeep; ++r)
        for (int x = 0; x < kSpan; ++x) {
            const int up = at(x, 2 * r), down = at(x, 2 * r + 1);
            if (!up && !down) rows[size_t(r)].push_back({" ", kBone, kVoid});
            else rows[size_t(r)].push_back({"▀", hue(up), hue(down)});
        }
    return rows;
}

bool ink_ok() {
    const char* nc = std::getenv("NO_COLOR");
    return ::isatty(2) && !(nc && *nc);
}

int columns() {
    winsize w{};
    return ::ioctl(STDERR_FILENO, TIOCGWINSZ, &w) == 0 && w.ws_col > 0 ? int(w.ws_col) : 80;
}

std::string plate() {
    std::string o = "\n";
    for (const std::vector<Ink>& row : sheet(columns())) {
        for (const Ink& k : row) o += sgr(k) + k.text;
        o += "\x1b[0m\n";
    }
    return o;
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

// Variant 1: The Thread — minimal, geometric, thread/labyrinth motif
std::vector<std::vector<Ink>> sheet_thread(int cols, int kInner) {
    constexpr uint32_t kThread = 0xC9A0FF;  // pale violet
    constexpr uint32_t kShadow = 0x1A0F2E;  // deep indigo
    const std::string text = "ARIADNE // THREAD SYSTEM";
    std::vector<std::vector<Ink>> o;
    if (cols < kInner + 2) {
        o.push_back({{text, kThread, 0, true}});
        return o;
    }
    const std::string margin(size_t(cols - kInner - 2) / 2, ' ');
    const Ink side{"│", kShadow, kVoid};
    const auto space = [](int n) { return Ink{std::string(size_t(n), ' '), kThread, kVoid}; };
    const auto row = [&](std::vector<Ink> body, int used, int left = -1) {
        if (left < 0) left = (kInner - used) / 2;
        std::vector<Ink> r{{margin, kThread, 0}, side, space(left)};
        r.insert(r.end(), body.begin(), body.end());
        r.push_back(space(kInner - left - used));
        r.push_back(side);
        o.push_back(std::move(r));
    };
    // geometric thread pattern
    o.push_back({{margin, kThread, 0}, {"╭" + repeat("─", kInner) + "╮", kShadow, kVoid}});
    row({}, 0);
    row({{"│", kThread, kVoid}, space(kInner/2 - 10), {"◢◣", kThread, kVoid}, space(6), {"◢◣", kThread, kVoid}, space(kInner/2 - 10), {"│", kThread, kVoid}}, kInner);
    row({}, 0);
    row({{"│", kThread, kVoid}, space(kInner/2 - 10), {"◤◥", kThread, kVoid}, space(6), {"◤◥", kThread, kVoid}, space(kInner/2 - 10), {"│", kThread, kVoid}}, kInner);
    row({}, 0);
    row({{text, kThread, kVoid, true}}, int(text.size()));
    row({}, 0);
    row({{"│", kThread, kVoid}, space(4), {"◇", kThread, kVoid}, space(2), {"◇", kThread, kVoid}, space(2), {"◇", kThread, kVoid}, space(2), {"◇", kThread, kVoid}, space(2), {"◇", kThread, kVoid}, space(4), {"│", kThread, kVoid}}, kInner);
    row({}, 0);
    o.push_back({{margin, kThread, 0}, {"╰" + repeat("─", kInner) + "╯", kShadow, kVoid}});
    return o;
}

// Variant 2: The Oracle — ethereal, prophecy-style
std::vector<std::vector<Ink>> sheet_oracle(int cols, int kInner) {
    constexpr uint32_t kMist = 0xB8C5D3;    // pale blue-gray
    constexpr uint32_t kVoid_ink = 0x0A0E14; // near-black
    const std::string verse[] = {"The system awakens.", "Threads converge.", "Purpose unclear.", "Yet here we are."};
    std::vector<std::vector<Ink>> o;
    if (cols < kInner + 2) {
        for (const auto& v : verse) o.push_back({{v, kMist, 0, false, true}});
        return o;
    }
    const std::string margin(size_t(cols - kInner - 2) / 2, ' ');
    const Ink side{"│", kVoid_ink, kVoid};
    const auto space = [](int n) { return Ink{std::string(size_t(n), ' '), kMist, kVoid}; };
    const auto row = [&](std::vector<Ink> body, int used, int left = -1) {
        if (left < 0) left = (kInner - used) / 2;
        std::vector<Ink> r{{margin, kMist, 0}, side, space(left)};
        r.insert(r.end(), body.begin(), body.end());
        r.push_back(space(kInner - left - used));
        r.push_back(side);
        o.push_back(std::move(r));
    };
    o.push_back({{margin, kMist, 0}, {"╭" + repeat("─", kInner) + "╮", kVoid_ink, kVoid}});
    row({}, 0);
    for (const auto& v : verse) {
        row({{v, kMist, kVoid, false, true}}, int(v.size()));
        row({}, 0);
    }
    row({{"· · ·", kMist, kVoid}}, 5);
    row({}, 0);
    o.push_back({{margin, kMist, 0}, {"╰" + repeat("─", kInner) + "╯", kVoid_ink, kVoid}});
    return o;
}

// Variant 3: The Forge — industrial, mechanical
std::vector<std::vector<Ink>> sheet_forge(int cols, int kInner) {
    constexpr uint32_t kSteel = 0x7A8B99;     // gunmetal
    constexpr uint32_t kSpark = 0xFFAA00;     // amber
    constexpr uint32_t kRust = 0x8B4513;      // brown
    const std::string text = "ARIADNE // SYSTEM ONLINE";
    std::vector<std::vector<Ink>> o;
    if (cols < kInner + 2) {
        o.push_back({{text, kSpark, 0, true}});
        return o;
    }
    const std::string margin(size_t(cols - kInner - 2) / 2, ' ');
    const Ink side{"│", kRust, kVoid};
    const auto space = [](int n) { return Ink{std::string(size_t(n), ' '), kSteel, kVoid}; };
    const auto row = [&](std::vector<Ink> body, int used, int left = -1) {
        if (left < 0) left = (kInner - used) / 2;
        std::vector<Ink> r{{margin, kSteel, 0}, side, space(left)};
        r.insert(r.end(), body.begin(), body.end());
        r.push_back(space(kInner - left - used));
        r.push_back(side);
        o.push_back(std::move(r));
    };
    o.push_back({{margin, kSteel, 0}, {"┏" + repeat("━", kInner) + "┓", kRust, kVoid}});
    row({}, 0);
    // gear teeth
    row({{"│", kSteel, kVoid}, space(8), {"⚙", kSpark, kVoid}, space(2), {"⚙", kSpark, kVoid}, space(2), {"⚙", kSpark, kVoid}, space(kInner - 24), {"│", kSteel, kVoid}}, kInner);
    row({}, 0);
    row({{text, kSpark, kVoid, true}}, int(text.size()));
    row({}, 0);
    // status lines
    row({{"│", kSteel, kVoid}, space(4), {"[OK]", kSpark, kVoid}, space(2), {"core", kSteel, kVoid}, space(10), {"[OK]", kSpark, kVoid}, space(2), {"memory", kSteel, kVoid}, space(4), {"│", kSteel, kVoid}}, kInner);
    row({}, 0);
    o.push_back({{margin, kSteel, 0}, {"┗" + repeat("━", kInner) + "┛", kRust, kVoid}});
    return o;
}

// Variant 4: The Garden — organic, flowing
std::vector<std::vector<Ink>> sheet_garden(int cols, int kInner) {
    constexpr uint32_t kLeaf = 0x4A7C4E;      // forest green
    constexpr uint32_t kPetal = 0xD4A5C9;     // soft pink
    constexpr uint32_t kEarth = 0x2D1B0E;     // dark brown
    const std::string text = "ARIADNE // AWAKENING";
    std::vector<std::vector<Ink>> o;
    if (cols < kInner + 2) {
        o.push_back({{text, kPetal, 0, false, true}});
        return o;
    }
    const std::string margin(size_t(cols - kInner - 2) / 2, ' ');
    const Ink side{"│", kEarth, kVoid};
    const auto space = [](int n) { return Ink{std::string(size_t(n), ' '), kLeaf, kVoid}; };
    const auto row = [&](std::vector<Ink> body, int used, int left = -1) {
        if (left < 0) left = (kInner - used) / 2;
        std::vector<Ink> r{{margin, kLeaf, 0}, side, space(left)};
        r.insert(r.end(), body.begin(), body.end());
        r.push_back(space(kInner - left - used));
        r.push_back(side);
        o.push_back(std::move(r));
    };
    o.push_back({{margin, kLeaf, 0}, {"╭" + repeat("░", kInner) + "╮", kEarth, kVoid}});
    row({}, 0);
    // vines
    row({{"│", kLeaf, kVoid}, space(6), {"╰", kLeaf, kVoid}, {"─", kLeaf, kVoid}, {"╯", kLeaf, kVoid}, space(8), {"╭", kLeaf, kVoid}, {"─", kLeaf, kVoid}, {"╮", kLeaf, kVoid}, space(kInner - 24), {"│", kLeaf, kVoid}}, kInner);
    row({}, 0);
    row({{"│", kLeaf, kVoid}, space(4), {"✿", kPetal, kVoid}, space(6), {"❀", kPetal, kVoid}, space(6), {"✿", kPetal, kVoid}, space(kInner - 26), {"│", kLeaf, kVoid}}, kInner);
    row({}, 0);
    row({{text, kPetal, kVoid, false, true}}, int(text.size()));
    row({}, 0);
    o.push_back({{margin, kLeaf, 0}, {"╰" + repeat("░", kInner) + "╯", kEarth, kVoid}});
    return o;
}

// Variant 5: The Mirror — reflective, philosophical
std::vector<std::vector<Ink>> sheet_mirror(int cols, int kInner) {
    constexpr uint32_t kGlass = 0x9BB8D3;     // light blue
    constexpr uint32_t kDepth = 0x0F1419;     // deep blue-black
    const std::string text = "ARIADNE // WHO CALLS?";
    std::vector<std::vector<Ink>> o;
    if (cols < kInner + 2) {
        o.push_back({{text, kGlass, 0, false, true}});
        return o;
    }
    const std::string margin(size_t(cols - kInner - 2) / 2, ' ');
    const Ink side{"│", kDepth, kVoid};
    const auto space = [](int n) { return Ink{std::string(size_t(n), ' '), kGlass, kVoid}; };
    const auto row = [&](std::vector<Ink> body, int used, int left = -1) {
        if (left < 0) left = (kInner - used) / 2;
        std::vector<Ink> r{{margin, kGlass, 0}, side, space(left)};
        r.insert(r.end(), body.begin(), body.end());
        r.push_back(space(kInner - left - used));
        r.push_back(side);
        o.push_back(std::move(r));
    };
    o.push_back({{margin, kGlass, 0}, {"╔" + repeat("═", kInner) + "╗", kDepth, kVoid}});
    row({}, 0);
    // mirror effect: symmetric
    row({{"│", kGlass, kVoid}, space(kInner/2 - 8), {"◇", kGlass, kVoid}, space(4), {"◇", kGlass, kVoid}, space(kInner/2 - 8), {"│", kGlass, kVoid}}, kInner);
    row({}, 0);
    row({{"│", kGlass, kVoid}, space(kInner/2 - 8), {"◆", kGlass, kVoid}, space(4), {"◆", kGlass, kVoid}, space(kInner/2 - 8), {"│", kGlass, kVoid}}, kInner);
    row({}, 0);
    row({{text, kGlass, kVoid, false, true}}, int(text.size()));
    row({}, 0);
    o.push_back({{margin, kGlass, 0}, {"╚" + repeat("═", kInner) + "╝", kDepth, kVoid}});
    return o;
}

std::vector<std::vector<Ink>> sheet(int cols) {
    static thread_local std::mt19937 rng(std::random_device{}());
    const int variant = rng() % 5;
    switch (variant) {
        case 0: return sheet_thread(cols, kInner);
        case 1: return sheet_oracle(cols, kInner);
        case 2: return sheet_forge(cols, kInner);
        case 3: return sheet_garden(cols, kInner);
        case 4: return sheet_mirror(cols, kInner);
        default: return sheet_thread(cols, kInner);  // fallback
    }
}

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
        if (s < 2) {
            const Ink k{s ? open_(kS1) : open_(kS0), s ? kThorn : kWine, 0, false, true};
            emit_note(int(s), sgr(k) + k.text + "\x1b[0m\n");
        } else {
            emit_note(2, plate());
        }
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

const char* accent() {
    static const std::string s = sgr(Ink{"", kScar});
    return s.c_str();
}

}  // namespace core
}  // namespace dd
