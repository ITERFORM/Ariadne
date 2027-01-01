// dd/desktop/frame_watcher.cpp — the warm-frame poller implementation.
#include "dd/desktop/frame_watcher.hpp"

#include "dd/core/sha256.hpp"

#include <algorithm>

namespace dd::desktop {

namespace {

// The snapshot reply fields perceive_turn() reads. Kept in one place so the watcher and the
// perceiver cannot drift apart on field names.
constexpr const char* kFocusedTitle = "focused_window_title";
constexpr const char* kFocus = "focus";
constexpr const char* kScreenW = "screen_width";
constexpr const char* kScreenH = "screen_height";
constexpr const char* kCaptureId = "capture_id";
constexpr const char* kWindows = "windows";
constexpr const char* kTitle = "title";
constexpr const char* kVisible = "visible";
constexpr const char* kId = "id";
constexpr const char* kFocused = "focused";
constexpr const char* kX = "x";
constexpr const char* kY = "y";
constexpr const char* kWidth = "width";
constexpr const char* kHeight = "height";

using core::Json;

bool has_png_magic(const std::vector<std::uint8_t>& b) {
    return b.size() >= 8 && b[0] == 0x89 && b[1] == 'P' && b[2] == 'N' && b[3] == 'G' && b[4] == 0x0D &&
           b[5] == 0x0A && b[6] == 0x1A && b[7] == 0x0A;
}

int json_int_or(const Json& o, const char* key, int fallback) {
    if (const Json* v = core::json_get(o, key)) {
        if (v->type == Json::Num) return static_cast<int>(v->num);
    }
    return fallback;
}

std::int64_t json_int64_or(const Json& o, const char* key, std::int64_t fallback) {
    if (const Json* v = core::json_get(o, key)) {
        if (v->type == Json::Num) return static_cast<std::int64_t>(v->num);
    }
    return fallback;
}

std::string json_str_or(const Json& o, const char* key) {
    if (const Json* v = core::json_get(o, key)) {
        if (v->type == Json::Str) return v->str;
    }
    return {};
}

bool json_bool_or(const Json& o, const char* key, bool fallback) {
    if (const Json* v = core::json_get(o, key)) {
        if (v->type == Json::Bool) return v->b;
    }
    return fallback;
}

}  // namespace

DesktopFrameWatcher::DesktopFrameWatcher(DesktopConfig cfg) : cfg_(std::move(cfg)) {}

DesktopFrameWatcher::~DesktopFrameWatcher() { stop(); }

bool DesktopFrameWatcher::start() {
    bool expected = false;
    if (!running_.compare_exchange_strong(expected, true)) return true;  // already started
    stop_flag_.store(false);
    thread_ = std::thread([this] { run(); });
    return true;
}

void DesktopFrameWatcher::stop() {
    stop_flag_.store(true);
    if (thread_.joinable()) thread_.join();
    running_.store(false);
}

bool DesktopFrameWatcher::has_frame() const { return !cell_.empty(); }

core::SnapCell<WarmFrame>::Read DesktopFrameWatcher::latest() const { return cell_.read(); }

WarmFrame DesktopFrameWatcher::parse_snapshot(const CallResult& r) {
    WarmFrame f;
    f.revision = r.revision;
    f.capture_id = json_int64_or(r.data, kCaptureId, 0);
    f.screen_width = json_int_or(r.data, kScreenW, 0);
    f.screen_height = json_int_or(r.data, kScreenH, 0);
    f.focused_window_title = json_str_or(r.data, kFocusedTitle);
    if (f.focused_window_title.empty()) f.focused_window_title = json_str_or(r.data, kFocus);

    // Mirror perceive_turn()'s window enumeration exactly: skip i3bar, skip invisible, count
    // the rest, render the same "- id=… \"title\" (x,y WxH)" lines.
    if (const Json* wins = core::json_get(r.data, kWindows); wins && wins->type == Json::Arr) {
        for (const auto& wp : wins->arr) {
            if (!wp || wp->type != Json::Obj) continue;
            const std::string title = json_str_or(*wp, kTitle);
            if (title.find("i3bar") != std::string::npos) continue;
            const bool vis = json_bool_or(*wp, kVisible, true);
            if (!vis) continue;
            ++f.app_count;
            const std::int64_t wid = json_int64_or(*wp, kId, 0);
            const bool foc = json_bool_or(*wp, kFocused, false);
            const std::int64_t wx = json_int64_or(*wp, kX, 0);
            const std::int64_t wy = json_int64_or(*wp, kY, 0);
            const std::int64_t ww = json_int64_or(*wp, kWidth, 0);
            const std::int64_t wh = json_int64_or(*wp, kHeight, 0);
            f.window_lines += "- id=" + std::to_string(wid) + (foc ? " [FOCUSED] \"" : " \"") + title + "\" (" +
                              std::to_string(wx) + "," + std::to_string(wy) + " " + std::to_string(ww) + "x" +
                              std::to_string(wh) + ")\n";
        }
    }

    if (!r.binary.empty() && has_png_magic(r.binary)) {
        f.png = r.binary;
        const std::string raw_str(reinterpret_cast<const char*>(r.binary.data()), r.binary.size());
        f.sha256_hex = core::sha256_hex(raw_str);
    }
    f.captured_at = std::chrono::steady_clock::now();
    return f;
}

bool DesktopFrameWatcher::poll_once() {
    // The client is per-call RAII: each call() opens its own AF_UNIX connection, so no
    // persistent connect() is needed (and the client is documented thread-safe).
    DesktopRuntimeClient client(cfg_);
    const CallResult r = client.call("desktop_snapshot", core::json_obj(), 2500);
    if (!r.ok) return false;

    WarmFrame f = parse_snapshot(r);
    cell_.publish(std::make_unique<const WarmFrame>(std::move(f)));
    captured_count_.fetch_add(1, std::memory_order_relaxed);

    {
        std::lock_guard<std::mutex> lk(ring_mu_);
        ring_.push_back(f);
        while (ring_.size() > kRingDepth) ring_.pop_front();
    }
    return true;
}

void DesktopFrameWatcher::run() {
    // Backoff schedule for connect failures: fast at first, then settle to the poll interval.
    constexpr auto kBackoffMin = std::chrono::milliseconds(200);
    constexpr auto kBackoffMax = std::chrono::milliseconds(5000);
    auto backoff = kBackoffMin;

    while (!stop_flag_.load(std::memory_order_relaxed)) {
        DesktopRuntimeClient client(cfg_);
        const CallResult r = client.call("desktop_snapshot", core::json_obj(), 2500);
        if (!r.ok) {
            // Daemon not up yet (or socket gone). Back off and retry.
            std::this_thread::sleep_for(backoff);
            backoff = std::min(backoff * 2, kBackoffMax);
            continue;
        }
        backoff = kBackoffMin;  // connected: reset

        WarmFrame f = parse_snapshot(r);
        cell_.publish(std::make_unique<const WarmFrame>(std::move(f)));
        captured_count_.fetch_add(1, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lk(ring_mu_);
            ring_.push_back(f);
            while (ring_.size() > kRingDepth) ring_.pop_front();
        }

        // Sleep until the next poll, but wake early if stop() is called.
        const auto deadline = std::chrono::steady_clock::now() + interval_;
        while (!stop_flag_.load(std::memory_order_relaxed) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
}

}  // namespace dd::desktop