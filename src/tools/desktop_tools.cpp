// src/tools/desktop_tools.cpp — native desktop ToolEntry factory (17 verbs).
#include "dd/tools/desktop_tools.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "dd/core/json.hpp"
#include "dd/core/sha256.hpp"
#include "dd/tools/contract.hpp"

namespace dd {
namespace tools {

namespace {

using core::Json;
using core::JsonSP;
using core::json_arr;
using core::json_bool;
using core::json_get;
using core::json_num;
using core::json_obj;
using core::json_str;
using core::obj_set;

JsonSP jsp(Json v) { return std::make_shared<Json>(std::move(v)); }

Json str_prop(const std::string& desc) {
    return json_obj({{"type", jsp(json_str("string"))}, {"description", jsp(json_str(desc))}});
}

Json int_prop(const std::string& desc) {
    return json_obj({{"type", jsp(json_str("integer"))}, {"description", jsp(json_str(desc))}});
}

Json num_prop(const std::string& desc) {
    return json_obj({{"type", jsp(json_str("number"))}, {"description", jsp(json_str(desc))}});
}

Json bool_prop(const std::string& desc) {
    return json_obj({{"type", jsp(json_str("boolean"))}, {"description", jsp(json_str(desc))}});
}

Json str_array_prop(const std::string& desc) {
    return json_obj({
        {"type", jsp(json_str("array"))},
        {"items", jsp(json_obj({{"type", jsp(json_str("string"))}}))},
        {"description", jsp(json_str(desc))},
    });
}

Json make_schema(const std::string& desc,
                 std::vector<std::pair<std::string, JsonSP>> props,
                 std::vector<std::string> req = {}) {
    Json req_arr = json_arr();
    for (const auto& r : req) core::arr_push(req_arr, json_str(r));
    Json params = json_obj({
        {"type", jsp(json_str("object"))},
        {"properties", jsp(json_obj(std::move(props)))},
        {"required", jsp(std::move(req_arr))},
        {"additionalProperties", jsp(json_bool(false))},
    });
    return json_obj({{"description", jsp(json_str(desc))}, {"parameters", jsp(std::move(params))}});
}

std::string b64_encode_bytes(const std::vector<std::uint8_t>& raw) {
    static const char* kAlpha = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((raw.size() + 2) / 3) * 4);
    for (std::size_t i = 0; i < raw.size(); i += 3) {
        const unsigned b0 = raw[i];
        const unsigned b1 = (i + 1 < raw.size()) ? raw[i + 1] : 0u;
        const unsigned b2 = (i + 2 < raw.size()) ? raw[i + 2] : 0u;
        const unsigned n = (b0 << 16) | (b1 << 8) | b2;
        out.push_back(kAlpha[(n >> 18) & 63u]);
        out.push_back(kAlpha[(n >> 12) & 63u]);
        out.push_back((i + 1 < raw.size()) ? kAlpha[(n >> 6) & 63u] : '=');
        out.push_back((i + 2 < raw.size()) ? kAlpha[n & 63u] : '=');
    }
    return out;
}

bool has_png_magic(const std::vector<std::uint8_t>& raw) noexcept {
    static const std::uint8_t kMagic[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    return raw.size() >= 8 && std::memcmp(raw.data(), kMagic, 8) == 0;
}

std::string error_envelope(desktop::ErrorCode code, const std::string& msg) {
    Json o = json_obj();
    obj_set(o, "ok", json_bool(false));
    obj_set(o, "error_code", json_str(desktop::error_code_name(code)));
    obj_set(o, "error", json_str(msg));
    return core::json_dump(o);
}

// Attach a binary PNG frame payload as a standard
// [[IMAGE <sha256> image/png <base64>]] marker inside a JSON field so the
// serialized tool output stays valid JSON BOTH before and after
// core::extract_tool_images() lifts the pixels into Message::images.
bool attach_png_image(Json& o, const std::vector<std::uint8_t>& bin,
                      const std::string& method, std::string& err,
                      std::string* digest_out = nullptr) {
    if (bin.empty()) return true;
    if (!has_png_magic(bin)) {
        err = method + " binary attachment is not a valid PNG";
        return false;
    }
    const std::string raw_str(reinterpret_cast<const char*>(bin.data()), bin.size());
    const std::string digest = core::sha256_hex(raw_str);
    const std::string b64 = b64_encode_bytes(bin);
    Json img = json_obj();
    obj_set(img, "mime", json_str("image/png"));
    obj_set(img, "bytes", json_num(static_cast<double>(bin.size())));
    obj_set(img, "sha256", json_str(digest));
    obj_set(img, "payload", json_str("[[IMAGE " + digest + " image/png " + b64 + "]]"));
    obj_set(o, "image", std::move(img));
    if (digest_out) *digest_out = digest;
    return true;
}

std::int64_t json_int_or(const Json& o, const char* key, std::int64_t fallback = 0) {
    const Json* v = json_get(o, key);
    return (v && v->type == Json::Num) ? static_cast<std::int64_t>(v->num) : fallback;
}

bool json_bool_or(const Json& o, const char* key, bool fallback = false) {
    const Json* v = json_get(o, key);
    return (v && v->type == Json::Bool) ? v->b : fallback;
}

std::string json_str_or(const Json& o, const char* key, const char* fallback = "") {
    const Json* v = json_get(o, key);
    return (v && v->type == Json::Str) ? v->str : std::string(fallback);
}

bool is_grounded_coord_method(const std::string& method) {
    return method == "desktop_click" || method == "desktop_drag" || method == "desktop_scroll";
}

// Refresh (capture_id, revision) silently from desktopd when perceiver has none yet
// or when an internal capture bumped desktopd's counter.
bool refresh_grounding(desktop::DesktopRuntimeClient& client, DesktopPerceiver& perceiver) {
    const desktop::CallResult snap = client.call("desktop_snapshot", json_obj(), 2500);
    if (!snap.ok) return false;
    const std::int64_t cid = json_int_or(snap.data, "capture_id", 0);
    perceiver.record_frame("", snap.revision, cid);
    return cid > 0;
}

// Stamp live (capture_id, revision) from perceiver onto coordinate actions when omitted
// or older than what the harness already observed — eliminating self-inflicted stale
// capture_id errors between chained clicks/drags.
void stamp_grounding(desktop::DesktopRuntimeClient& client, DesktopPerceiver* perceiver,
                     const std::string& method, Json& wire_args) {
    if (!perceiver || !is_grounded_coord_method(method) || wire_args.type != Json::Obj) return;
    if (perceiver->last_capture_id <= 0) {
        (void)refresh_grounding(client, *perceiver);
    }
    if (perceiver->last_capture_id > 0) {
        const std::int64_t given_cid = json_int_or(wire_args, "capture_id", 0);
        if (given_cid <= 0 || given_cid < perceiver->last_capture_id) {
            obj_set(wire_args, "capture_id", json_num(static_cast<double>(perceiver->last_capture_id)));
            if (perceiver->last_revision > 0) {
                obj_set(wire_args, "revision", json_num(static_cast<double>(perceiver->last_revision)));
            }
        }
    }
}

// Dispatch one coordinate/GUI verb, retrying ONCE after a silent grounding refresh if
// perceiver is active and desktopd rejected only due to a drifted capture_id.
desktop::CallResult call_with_grounding(desktop::DesktopRuntimeClient& client, DesktopPerceiver* perceiver,
                                        const std::string& method, Json& wire_args) {
    stamp_grounding(client, perceiver, method, wire_args);
    desktop::CallResult r = client.call(method, wire_args);
    if (!r.ok && perceiver && is_grounded_coord_method(method) &&
        (r.code == desktop::ErrorCode::StaleSession || r.code == desktop::ErrorCode::VerificationFailed ||
         r.error.find("capture_id") != std::string::npos)) {
        if (refresh_grounding(client, *perceiver)) {
            obj_set(wire_args, "capture_id", json_num(static_cast<double>(perceiver->last_capture_id)));
            if (perceiver->last_revision > 0) {
                obj_set(wire_args, "revision", json_num(static_cast<double>(perceiver->last_revision)));
            }
            r = client.call(method, wire_args);
        }
    }
    if (r.ok && perceiver) {
        perceiver->record_frame("", r.revision, json_int_or(r.data, "capture_id", 0));
    }
    return r;
}

// Observe screen after a mutating action or sequence: wait for pixel change, optionally
// let animations/bot replies settle briefly, and attach the fresh PNG (or gridded PNG on miss).
void attach_post_action_observation(desktop::DesktopRuntimeClient& client, DesktopPerceiver* perceiver,
                                    const std::string& method, Json& o, std::uint64_t base_rev,
                                    int observe_ms, int settle_ms, bool want_grid, bool allow_auto_grid) {
    if (observe_ms <= 0) return;
    Json dreq = json_obj();
    obj_set(dreq, "timeout_ms", json_num(static_cast<double>(observe_ms)));
    obj_set(dreq, "poll_ms", json_num(80.0));
    obj_set(dreq, "include_png", json_bool(true));
    const desktop::CallResult obs = client.call("desktop_detect_change", dreq, observe_ms + 3000);
    if (!obs.ok) return;

    const bool changed = json_bool_or(obs.data, "changed", false);
    obj_set(o, "changed", json_bool(changed));
    if (const Json* ratio = json_get(obs.data, "change_ratio"))
        obj_set(o, "change_ratio", core::json_deep_copy(*ratio));
    if (const Json* cp = json_get(obs.data, "changed_pixels"))
        obj_set(o, "changed_pixels", core::json_deep_copy(*cp));
    if (const Json* bbox = json_get(obs.data, "bbox"))
        obj_set(o, "bbox", core::json_deep_copy(*bbox));

    const std::vector<std::uint8_t>* frame_bin = &obs.binary;
    std::uint64_t fresh_rev = obs.revision ? obs.revision : base_rev;
    std::int64_t fresh_cid = json_int_or(obs.data, "capture_id", json_int_or(o, "capture_id", 0));

    // If the UI changed quickly and caller requested settle_ms, let fast animations / opponent
    // responses land before snapping the returned frame.
    desktop::CallResult extra_obs;
    if (changed && settle_ms > 0 && !want_grid) {
        std::this_thread::sleep_for(std::chrono::milliseconds(std::clamp(settle_ms, 50, 2000)));
        extra_obs = client.call("desktop_snapshot", json_obj(), 3000);
        if (extra_obs.ok && !extra_obs.binary.empty()) {
            frame_bin = &extra_obs.binary;
            if (extra_obs.revision) fresh_rev = extra_obs.revision;
            if (const std::int64_t scid = json_int_or(extra_obs.data, "capture_id", 0); scid > 0)
                fresh_cid = scid;
        }
    }

    desktop::CallResult grid_obs;
    if ((allow_auto_grid && !changed) || want_grid) {
        Json greq = json_obj();
        obj_set(greq, "grid", json_bool(true));
        obj_set(greq, "grid_step", json_num(100.0));
        grid_obs = client.call("desktop_screenshot", greq, 3000);
        if (grid_obs.ok && !grid_obs.binary.empty()) {
            frame_bin = &grid_obs.binary;
            if (grid_obs.revision) fresh_rev = grid_obs.revision;
            if (const std::int64_t gcid = json_int_or(grid_obs.data, "capture_id", 0); gcid > 0)
                fresh_cid = gcid;
            obj_set(o, "grid", json_bool(true));
        }
    }

    obj_set(o, "revision", json_num(static_cast<double>(fresh_rev)));
    if (fresh_cid > 0) obj_set(o, "capture_id", json_num(static_cast<double>(fresh_cid)));
    if (perceiver) perceiver->record_frame("", fresh_rev, fresh_cid);

    if (frame_bin && !frame_bin->empty() && has_png_magic(*frame_bin)) {
        std::string perr, digest;
        if (attach_png_image(o, *frame_bin, method, perr, &digest) && perceiver && !digest.empty()) {
            perceiver->record_frame(digest, fresh_rev, fresh_cid);
        }
    }
}

// Forward a generic desktop verb, enforcing action budget for mutating verbs,
// optionally lifting binary PNG attachments into multimodal image markers,
// optionally auto-observing mutating GUI actions (1-round-trip action -> live
// diff + fresh capture_id + PNG frame, with auto-grid on miss), and never
// echoing secret text.
std::function<std::string(const Json&)> make_verb_handler(desktop::DesktopRuntimeClient& client,
                                                          std::string method,
                                                          bool mutating,
                                                          bool may_attach_png = false,
                                                          int default_observe_ms = 0,
                                                          DesktopPerceiver* perceiver = nullptr) {
    return [&client, method = std::move(method), mutating, may_attach_png, default_observe_ms,
            perceiver](const Json& args) -> std::string {
        if (mutating) {
            std::string berr;
            if (!client.consume_action_budget(&berr))
                return error_envelope(desktop::ErrorCode::Rejected, berr);
        }

        // Extract harness-side observation options (`observe_ms`, `grid`) before
        // forwarding strict daemon params to desktopd.
        int observe_ms = default_observe_ms;
        bool want_grid = false;
        Json wire_args = args.type == Json::Obj ? core::json_deep_copy(args) : json_obj();
        if (default_observe_ms > 0 && wire_args.type == Json::Obj) {
            if (const Json* om = json_get(wire_args, "observe_ms"); om && om->type == Json::Num) {
                observe_ms = std::clamp(static_cast<int>(om->num), 0, 15000);
            }
            if (const Json* gr = json_get(wire_args, "grid"); gr && gr->type == Json::Bool) {
                want_grid = gr->b;
            }
            std::erase_if(wire_args.obj, [](const auto& kv) {
                return kv.first == "observe_ms" || kv.first == "grid";
            });
        }

        const desktop::CallResult r = call_with_grounding(client, perceiver, method, wire_args);
        if (!r.ok) return error_envelope(r.code, r.error);

        // Secret typing: strip any accidental echoed text from the reply envelope.
        if (method == "desktop_type") {
            const Json* sec = json_get(args, "secret");
            if (sec && sec->type == Json::Bool && sec->b) {
                Json safe = json_obj();
                obj_set(safe, "ok", json_bool(true));
                obj_set(safe, "revision", json_num(static_cast<double>(r.revision)));
                obj_set(safe, "redacted", json_bool(true));
                if (const Json* len = json_get(r.data, "length"); len && len->type == Json::Num)
                    obj_set(safe, "length", *len);
                return core::json_dump(safe);
            }
        }

        Json o = core::json_deep_copy(r.data);
        if (o.type != Json::Obj) o = json_obj();
        obj_set(o, "ok", json_bool(true));
        if (!json_get(o, "revision")) obj_set(o, "revision", json_num(static_cast<double>(r.revision)));

        // Direct PNG attachment (desktop_snapshot / desktop_screenshot / desktop_detect_change / desktop_wait_for_element).
        if (may_attach_png && !r.binary.empty()) {
            std::string perr, digest;
            if (!attach_png_image(o, r.binary, method, perr, &digest))
                return error_envelope(desktop::ErrorCode::ProtocolError, perr);
            if (perceiver && !digest.empty()) {
                perceiver->record_frame(digest, r.revision, json_int_or(o, "capture_id", 0));
            }
            return core::json_dump(o);
        }

        if (default_observe_ms > 0 && observe_ms > 0) {
            const bool allow_grid = (method == "desktop_click" || method == "desktop_drag");
            attach_post_action_observation(client, perceiver, method, o, r.revision, observe_ms, 0,
                                           want_grid, allow_grid);
        }
        return core::json_dump(o);
    };
}

// Atomic multi-step GUI sequence handler (`desktop_act`): executes a planned sequence of
// click/drag/type/key/scroll/wait/focus/launch steps back-to-back in one tool call,
// automatically carrying fresh (capture_id, revision) between steps, then observes ONCE
// at the end and returns the settled live PNG frame.
std::function<std::string(const Json&)> make_act_handler(desktop::DesktopRuntimeClient& client,
                                                         DesktopPerceiver* perceiver) {
    return [&client, perceiver](const Json& args) -> std::string {
        const Json* steps = json_get(args, "steps");
        if (!steps || steps->type != Json::Arr || steps->arr.empty())
            return error_envelope(desktop::ErrorCode::InvalidRequest, "desktop_act requires a non-empty 'steps' array");
        if (steps->arr.size() > 16)
            return error_envelope(desktop::ErrorCode::InvalidRequest, "desktop_act accepts at most 16 steps");

        const int observe_ms = std::clamp(static_cast<int>(json_int_or(args, "observe_ms", 1500)), 0, 15000);
        const int settle_ms = std::clamp(static_cast<int>(json_int_or(args, "settle_ms", 250)), 0, 2000);
        const bool want_grid = json_bool_or(args, "grid", false);

        // Local grounding tracker when perceiver is null (e.g. unit tests) so chained steps
        // inside desktop_act still carry fresh capture_id/revision cleanly.
        DesktopPerceiver local_perc;
        DesktopPerceiver* perc = perceiver ? perceiver : &local_perc;

        Json results = json_arr();
        std::uint64_t last_rev = perc->last_revision;
        int executed = 0;

        for (std::size_t i = 0; i < steps->arr.size(); ++i) {
            const JsonSP& sp = steps->arr[i];
            if (!sp || sp->type != Json::Obj) {
                return error_envelope(desktop::ErrorCode::InvalidRequest,
                                      "desktop_act step " + std::to_string(i) + " must be an object");
            }
            const std::string action = json_str_or(*sp, "action");
            if (action == "wait") {
                const int ms = std::clamp(static_cast<int>(json_int_or(*sp, "ms", 150)), 1, 5000);
                std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                Json sr = json_obj();
                obj_set(sr, "step", json_num(static_cast<double>(i)));
                obj_set(sr, "action", json_str("wait"));
                obj_set(sr, "ok", json_bool(true));
                core::arr_push(results, std::move(sr));
                ++executed;
                continue;
            }

            std::string method;
            if (action == "click") method = "desktop_click";
            else if (action == "drag") method = "desktop_drag";
            else if (action == "type") method = "desktop_type";
            else if (action == "key") method = "desktop_key";
            else if (action == "scroll") method = "desktop_scroll";
            else if (action == "focus") method = "desktop_focus";
            else if (action == "launch") method = "desktop_launch";
            else {
                return error_envelope(desktop::ErrorCode::InvalidRequest,
                                      "desktop_act unknown step action '" + action + "'");
            }

            std::string berr;
            if (!client.consume_action_budget(&berr))
                return error_envelope(desktop::ErrorCode::Rejected, berr);

            const int wait_after = std::clamp(static_cast<int>(json_int_or(*sp, "wait_ms", 80)), 0, 5000);
            Json wire = core::json_deep_copy(*sp);
            std::erase_if(wire.obj, [](const auto& kv) {
                return kv.first == "action" || kv.first == "wait_ms";
            });

            const desktop::CallResult r = call_with_grounding(client, perc, method, wire);
            if (!r.ok) {
                Json fail = json_obj();
                obj_set(fail, "ok", json_bool(false));
                obj_set(fail, "error_code", json_str(desktop::error_code_name(r.code)));
                obj_set(fail, "error", json_str("step " + std::to_string(i) + " (" + action + "): " + r.error));
                obj_set(fail, "steps_executed", json_num(static_cast<double>(executed)));
                obj_set(fail, "results", std::move(results));
                return core::json_dump(fail);
            }
            if (r.revision) last_rev = r.revision;
            ++executed;

            Json sr = json_obj();
            obj_set(sr, "step", json_num(static_cast<double>(i)));
            obj_set(sr, "action", json_str(action));
            obj_set(sr, "ok", json_bool(true));
            core::arr_push(results, std::move(sr));

            if (wait_after > 0 && i + 1 < steps->arr.size()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(wait_after));
            }
        }

        Json o = json_obj();
        obj_set(o, "ok", json_bool(true));
        obj_set(o, "steps_executed", json_num(static_cast<double>(executed)));
        obj_set(o, "results", std::move(results));
        obj_set(o, "revision", json_num(static_cast<double>(last_rev)));
        if (perc->last_capture_id > 0)
            obj_set(o, "capture_id", json_num(static_cast<double>(perc->last_capture_id)));

        if (observe_ms > 0) {
            attach_post_action_observation(client, perc, "desktop_act", o, last_rev, observe_ms, settle_ms,
                                           want_grid, true);
        }
        return core::json_dump(o);
    };
}

ToolContract read_contract() {
    ToolContract c;
    c.effect = Effect::Read;
    c.retry = Retry::Safe;
    c.parallel = Parallel::Safe;
    return c;
}

ToolContract write_contract() {
    ToolContract c;
    c.effect = Effect::ExternalWrite;
    c.retry = Retry::Never;
    c.parallel = Parallel::Exclusive;
    return c;
}

}  // namespace

void DesktopPerceiver::record_frame(const std::string& sha256, std::uint64_t rev, std::int64_t capture_id) {
    if (!sha256.empty()) last_image_sha256 = sha256;
    if (rev > 0) last_revision = rev;
    if (capture_id > 0) last_capture_id = capture_id;
}

void DesktopPerceiver::perceive_turn(desktop::DesktopRuntimeClient& client, core::Message& um,
                                     bool server_has_vision) {
    // Prefer the warm frame the poller keeps fresh; fall back to a live snapshot when the
    // watcher is absent or has not captured yet (daemon still booting, or watcher disabled).
    int sw = 0, sh = 0, app_count = 0;
    std::int64_t cid = 0;
    std::uint64_t rev = 0;
    std::string focused, win_lines, sha;
    std::vector<std::uint8_t> png;

    if (watcher && watcher->has_frame()) {
        const auto read = watcher->latest();
        if (read) {
            const desktop::WarmFrame& f = *read;
            sw = f.screen_width;
            sh = f.screen_height;
            cid = f.capture_id;
            rev = f.revision;
            focused = f.focused_window_title;
            win_lines = f.window_lines;
            app_count = f.app_count;
            sha = f.sha256_hex;
            png = f.png;
        }
    }
    if (sha.empty() && png.empty()) {
        // No warm frame yet: pay the round-trip once, as before.
        const desktop::CallResult r = client.call("desktop_snapshot", json_obj(), 2500);
        if (!r.ok) return;
        sw = json_int_or(r.data, "screen_width", 0);
        sh = json_int_or(r.data, "screen_height", 0);
        cid = json_int_or(r.data, "capture_id", 0);
        rev = r.revision;
        focused = json_str_or(r.data, "focused_window_title");
        if (focused.empty()) focused = json_str_or(r.data, "focus");
        if (const Json* wins = json_get(r.data, "windows"); wins && wins->type == Json::Arr) {
            for (const auto& wp : wins->arr) {
                if (!wp || wp->type != Json::Obj) continue;
                const std::string title = json_str_or(*wp, "title");
                if (title.find("i3bar") != std::string::npos) continue;
                const bool vis = json_bool_or(*wp, "visible", true);
                if (!vis) continue;
                ++app_count;
                const std::int64_t wid = json_int_or(*wp, "id", 0);
                const bool foc = json_bool_or(*wp, "focused", false);
                const std::int64_t wx = json_int_or(*wp, "x", 0);
                const std::int64_t wy = json_int_or(*wp, "y", 0);
                const std::int64_t ww = json_int_or(*wp, "width", 0);
                const std::int64_t wh = json_int_or(*wp, "height", 0);
                win_lines += "- id=" + std::to_string(wid) + (foc ? " [FOCUSED] \"" : " \"") + title +
                             "\" (" + std::to_string(wx) + "," + std::to_string(wy) + " " +
                             std::to_string(ww) + "x" + std::to_string(wh) + ")\n";
            }
        }
        if (!r.binary.empty() && has_png_magic(r.binary)) {
            png = r.binary;
            const std::string raw_str(reinterpret_cast<const char*>(r.binary.data()), r.binary.size());
            sha = core::sha256_hex(raw_str);
        }
    }
    if (app_count == 0 && !focused.empty() && focused.find("i3bar") == std::string::npos) {
        app_count = 1;
        win_lines += "- [FOCUSED] \"" + focused + "\"\n";
    }

    const std::string state_sig = std::to_string(sw) + "x" + std::to_string(sh) + "|" + focused + "|" + win_lines;
    const bool state_changed = !observed_once || state_sig != last_state_sig;
    const bool frame_changed = !sha.empty() && sha != last_image_sha256;

    std::string block;
    if (state_changed || frame_changed) {
        block = "\n\n<desktop-live screen=\"" + std::to_string(sw) + "x" + std::to_string(sh) +
                "\" revision=\"" + std::to_string(rev) + "\" capture_id=\"" + std::to_string(cid) +
                "\" apps=\"" + std::to_string(app_count) + "\"";
        if (!focused.empty()) block += " focused=\"" + focused + "\"";
        block += ">\n";
        if (app_count == 0) {
            block += "(no application windows open; use desktop_launch to start one)\n";
        } else {
            block += win_lines;
        }
        block += "</desktop-live>";
    } else {
        block = "\n\n<desktop-live unchanged=\"true\" screen=\"" + std::to_string(sw) + "x" + std::to_string(sh) +
                "\" revision=\"" + std::to_string(rev) + "\" capture_id=\"" + std::to_string(cid) +
                "\" apps=\"" + std::to_string(app_count) + "\"/>";
    }
    um.content += block;

    // Attach the live PNG frame on Turn 1 (when any app is open) and whenever the screen changed,
    // without re-sending duplicate frames across unchanged coding/chat turns.
    if (server_has_vision && app_count > 0 && frame_changed) {
        core::ImageRef ir;
        ir.digest = sha;
        ir.mime = "image/png";
        ir.b64 = b64_encode_bytes(png);
        um.images.push_back(std::move(ir));
    }

    if (!sha.empty()) last_image_sha256 = sha;
    last_state_sig = state_sig;
    last_revision = rev;
    last_capture_id = cid;
    observed_once = true;
}

std::vector<ToolEntry> make_desktop_tool_entries(desktop::DesktopRuntimeClient& client,
                                                 DesktopPerceiver* perceiver) {
    std::vector<ToolEntry> out;
    auto add = [&](const char* name, Json schema, ToolContract contract,
                   std::function<std::string(const Json&)> handler) {
        ToolEntry e;
        e.name = name;
        e.toolset = "desktop";
        e.schema = std::move(schema);
        e.contract = contract;
        e.handler = std::move(handler);
        out.push_back(std::move(e));
    };

    // 1. desktop_status (read-only)
    add("desktop_status",
        make_schema(
            "Read-only status of Ariadne's isolated Podman desktop: revision, window count, focused window, capture backend, and app catalog summary. (Note: <desktop-live> already gives current windows, capture_id, and revision at turn start.)",
            {}),
        read_contract(),
        make_verb_handler(client, "desktop_status", false, false, 0, perceiver));

    // 2. desktop_snapshot (read-only + multimodal PNG transport)
    add("desktop_snapshot",
        make_schema(
            "Observe Ariadne's isolated desktop: refresh the i3 window tree and capture a real PNG screenshot delivered to vision. Only needed if you explicitly want a fresh full-screen capture outside an action; <desktop-live> and mutating desktop_* actions already attach live frames.",
            {}),
        read_contract(),
        make_verb_handler(client, "desktop_snapshot", false, true, 0, perceiver));

    // 3. desktop_launch (allowlisted app catalog only)
    add("desktop_launch",
        make_schema(
            "Launch an allowlisted graphical application inside Ariadne's isolated desktop by catalog app_id (fixed daemon argv, no shell). Automatically observes and returns the updated screen frame + fresh capture_id/revision.",
            {{"app_id", jsp(str_prop("catalog application id to launch"))},
             {"observe_ms", jsp(int_prop("ms to wait for UI change after launch (default 1500, 0 to skip)"))}},
            {"app_id"}),
        write_contract(),
        make_verb_handler(client, "desktop_launch", true, false, 1500, perceiver));

    // 4. desktop_focus
    add("desktop_focus",
        make_schema(
            "Focus a window on Ariadne's isolated desktop. Provide window_id or title substring. Automatically returns the updated screen frame + fresh capture_id/revision.",
            {{"window_id", jsp(int_prop("X11/i3 window id from <desktop-live> or desktop_snapshot"))},
             {"title", jsp(str_prop("unique window title substring"))},
             {"observe_ms", jsp(int_prop("ms to wait for UI change after focus (default 800, 0 to skip)"))}},
            {}),
        write_contract(),
        make_verb_handler(client, "desktop_focus", true, false, 800, perceiver));

    // 5. desktop_click (freshness-grounded; 1-round-trip auto-observe + auto-grid on miss)
    add("desktop_click",
        make_schema(
            "Click via native XTEST at screen-absolute (x, y) OR window-relative (window_id|title + dx, dy). capture_id/revision are tracked automatically by the harness. Automatically observes the UI response and returns changed, bbox, fresh capture_id/revision, and the new live PNG frame (auto-attaching a labeled coordinate grid if changed=false or grid=true). For multi-click moves (e.g. click-from then click-to), prefer desktop_act.",
            {{"window_id", jsp(int_prop("window id (window-relative mode)"))},
             {"title", jsp(str_prop("unique window title substring (window-relative mode)"))},
             {"dx", jsp(int_prop("window-relative x offset in pixels"))},
             {"dy", jsp(int_prop("window-relative y offset in pixels"))},
             {"x", jsp(int_prop("screen-absolute x coordinate in pixels"))},
             {"y", jsp(int_prop("screen-absolute y coordinate in pixels"))},
             {"right", jsp(bool_prop("true for right-click"))},
             {"double_click", jsp(bool_prop("true for double-click"))},
             {"capture_id", jsp(int_prop("optional capture_id (auto-filled from live state when omitted)"))},
             {"revision", jsp(int_prop("optional revision (auto-filled from live state when omitted)"))},
             {"observe_ms", jsp(int_prop("ms to wait for screen change after click (default 1200, 0 to skip)"))},
             {"grid", jsp(bool_prop("true to overlay yellow screen-coordinate grid on the returned frame"))}},
            {}),
        write_contract(),
        make_verb_handler(client, "desktop_click", true, false, 1200, perceiver));

    // 6. desktop_drag (freshness-grounded smooth drag-and-drop; 1-round-trip auto-observe + auto-grid on miss)
    add("desktop_drag",
        make_schema(
            "Drag-and-drop via smooth interpolated XTEST motion (e.g. chess pieces, sliders, files) at screen-absolute (x1, y1, x2, y2) OR window-relative (window_id|title + dx1, dy1, dx2, dy2). capture_id/revision are tracked automatically. Automatically observes the UI response and returns changed, bbox, fresh capture_id/revision, and the new live PNG frame (auto-attaching a labeled coordinate grid if changed=false or grid=true).",
            {{"window_id", jsp(int_prop("window id (window-relative mode)"))},
             {"title", jsp(str_prop("unique window title substring (window-relative mode)"))},
             {"x1", jsp(int_prop("screen-absolute start x"))},
             {"y1", jsp(int_prop("screen-absolute start y"))},
             {"x2", jsp(int_prop("screen-absolute end x"))},
             {"y2", jsp(int_prop("screen-absolute end y"))},
             {"dx1", jsp(int_prop("window-relative start x offset"))},
             {"dy1", jsp(int_prop("window-relative start y offset"))},
             {"dx2", jsp(int_prop("window-relative end x offset"))},
             {"dy2", jsp(int_prop("window-relative end y offset"))},
             {"steps", jsp(int_prop("interpolation steps (2..60, default 12)"))},
             {"duration_ms", jsp(int_prop("total drag duration in ms (40..3000, default 220)"))},
             {"right", jsp(bool_prop("true to drag with right mouse button"))},
             {"capture_id", jsp(int_prop("optional capture_id (auto-filled from live state when omitted)"))},
             {"revision", jsp(int_prop("optional revision (auto-filled from live state when omitted)"))},
             {"observe_ms", jsp(int_prop("ms to wait for screen change after drag (default 1200, 0 to skip)"))},
             {"grid", jsp(bool_prop("true to overlay yellow screen-coordinate grid on the returned frame"))}},
            {}),
        write_contract(),
        make_verb_handler(client, "desktop_drag", true, false, 1200, perceiver));

    // 7. desktop_act (multi-step atomic GUI sequence -> single settled observation)
    {
        Json step_item = json_obj({
            {"type", jsp(json_str("object"))},
            {"properties", jsp(json_obj({
                {"action", jsp(str_prop("click | drag | type | key | scroll | wait | focus | launch"))},
                {"x", jsp(int_prop("screen x (click/scroll)"))},
                {"y", jsp(int_prop("screen y (click/scroll)"))},
                {"x1", jsp(int_prop("drag start x"))},
                {"y1", jsp(int_prop("drag start y"))},
                {"x2", jsp(int_prop("drag end x"))},
                {"y2", jsp(int_prop("drag end y"))},
                {"text", jsp(str_prop("text to type (action=type)"))},
                {"keys", jsp(str_array_prop("X11 keysym chord (action=key)"))},
                {"clicks", jsp(int_prop("scroll notches (action=scroll)"))},
                {"app_id", jsp(str_prop("catalog app_id (action=launch)"))},
                {"title", jsp(str_prop("window title substring (focus/relative)"))},
                {"window_id", jsp(int_prop("window id (focus/relative)"))},
                {"ms", jsp(int_prop("wait duration in ms (action=wait)"))},
                {"wait_ms", jsp(int_prop("delay after this step before next step (default 80 ms)"))},
                {"right", jsp(bool_prop("right mouse button"))},
                {"double_click", jsp(bool_prop("double-click"))},
            }))},
            {"required", jsp(json_arr({jsp(json_str("action"))}))},
        });
        Json steps_prop = json_obj({
            {"type", jsp(json_str("array"))},
            {"items", jsp(std::move(step_item))},
            {"description", jsp(json_str("ordered sequence of 1..16 GUI actions to run atomically in one turn"))},
        });
        add("desktop_act",
            make_schema(
                "Execute a planned multi-step GUI sequence atomically in ONE call (e.g. click-from + click-to chess move, click + type + Return, drag + confirm) with automatic capture_id/revision tracking between steps, then observe ONCE at the end (wait for UI/opponent response + settle) and return the new live PNG frame.",
                {{"steps", jsp(std::move(steps_prop))},
                 {"observe_ms", jsp(int_prop("ms to wait for UI/opponent change after final step (default 1500, 0 to skip)"))},
                 {"settle_ms", jsp(int_prop("ms to let animations/opponent reply settle after first change before final capture (default 250)"))},
                 {"grid", jsp(bool_prop("true to overlay yellow coordinate grid on the returned frame"))}},
                {"steps"}),
            write_contract(),
            make_act_handler(client, perceiver));
    }

    // 7. desktop_type
    add("desktop_type",
        make_schema(
            "Type UTF-8 text into the currently focused window on Ariadne's isolated desktop. Set secret=true for sensitive text (never logged or echoed). Non-secret typing automatically returns the updated screen frame.",
            {{"text", jsp(str_prop("UTF-8 text to type"))},
             {"secret", jsp(bool_prop("true to redact payload from logs and replies"))},
             {"observe_ms", jsp(int_prop("ms to wait for UI change after typing (default 600, 0 to skip)"))}},
            {"text"}),
        write_contract(),
        make_verb_handler(client, "desktop_type", true, false, 600, perceiver));

    // 8. desktop_key
    add("desktop_key",
        make_schema(
            "Send a native XTEST key chord (keysym names, e.g. [\"ctrl\",\"s\"], [\"Return\"]). All keys are released before returning. Automatically returns the updated screen frame + fresh capture_id/revision.",
            {{"keys", jsp(str_array_prop("ordered list of X11 keysym names"))},
             {"observe_ms", jsp(int_prop("ms to wait for UI change after key chord (default 600, 0 to skip)"))}},
            {"keys"}),
        write_contract(),
        make_verb_handler(client, "desktop_key", true, false, 600, perceiver));

    // 9. desktop_scroll (freshness-grounded; dual screen-absolute or window-relative)
    add("desktop_scroll",
        make_schema(
            "Scroll at screen-absolute (x, y) OR window-relative (window_id|title + optional dx, dy). clicks > 0 down, < 0 up. Automatically returns the updated screen frame + fresh capture_id/revision.",
            {{"window_id", jsp(int_prop("window id"))},
             {"title", jsp(str_prop("unique window title substring"))},
             {"dx", jsp(int_prop("optional window-relative x offset"))},
             {"dy", jsp(int_prop("optional window-relative y offset"))},
             {"x", jsp(int_prop("optional screen-absolute x coordinate"))},
             {"y", jsp(int_prop("optional screen-absolute y coordinate"))},
             {"clicks", jsp(int_prop("scroll notches (>0 down, <0 up)"))},
             {"capture_id", jsp(int_prop("optional capture_id (auto-filled from live state when omitted)"))},
             {"revision", jsp(int_prop("optional revision (auto-filled from live state when omitted)"))},
             {"observe_ms", jsp(int_prop("ms to wait for UI change after scroll (default 600, 0 to skip)"))}},
            {"clicks"}),
        write_contract(),
        make_verb_handler(client, "desktop_scroll", true, false, 600, perceiver));

    // 10. desktop_wait (read-only)
    add("desktop_wait",
        make_schema(
            "Wait up to timeout_ms (max 30000) for a window matching title to appear (gone=false) or disappear (gone=true).",
            {{"title", jsp(str_prop("window title substring to wait for"))},
             {"gone", jsp(bool_prop("true to wait until window closes"))},
             {"timeout_ms", jsp(int_prop("bounded wait in milliseconds (1..30000)"))}},
            {"title"}),
        read_contract(),
        make_verb_handler(client, "desktop_wait", false, false, 0, perceiver));

    // 11. desktop_close
    add("desktop_close",
        make_schema(
            "Close a window politely via i3 WM close request (protected windows are refused by desktopd). Provide window_id or title.",
            {{"window_id", jsp(int_prop("window id"))},
             {"title", jsp(str_prop("unique window title substring"))},
             {"observe_ms", jsp(int_prop("ms to wait for UI change after close (default 800, 0 to skip)"))}},
            {}),
        write_contract(),
        make_verb_handler(client, "desktop_close", true, false, 800, perceiver));

    // 12. desktop_clipboard_set
    add("desktop_clipboard_set",
        make_schema(
            "Set CLIPBOARD/PRIMARY inside Ariadne's isolated desktop to the given UTF-8 text (isolated from the host clipboard).",
            {{"text", jsp(str_prop("UTF-8 clipboard text"))}},
            {"text"}),
        write_contract(),
        make_verb_handler(client, "desktop_clipboard_set", true, false, 0, perceiver));

    // 13. desktop_screenshot (read-only + multimodal PNG; crop/window + optional coordinate grid)
    add("desktop_screenshot",
        make_schema(
            "High-precision PNG screenshot of a screen region (x, y, width, height), a single window (window_id|title), or full screen, with optional labeled screen-coordinate grid overlay (grid=true, grid_step=100) for exact click/drag targeting. Bumps capture_id.",
            {{"x", jsp(int_prop("optional crop origin x in screen pixels"))},
             {"y", jsp(int_prop("optional crop origin y in screen pixels"))},
             {"width", jsp(int_prop("optional crop width in pixels"))},
             {"height", jsp(int_prop("optional crop height in pixels"))},
             {"window_id", jsp(int_prop("optional window id to crop to"))},
             {"title", jsp(str_prop("optional window title substring to crop to"))},
             {"grid", jsp(bool_prop("true to draw a labeled screen-coordinate grid overlay"))},
             {"grid_step", jsp(int_prop("grid spacing in pixels (20..500, default 100)"))}},
            {}),
        read_contract(),
        make_verb_handler(client, "desktop_screenshot", false, true, 0, perceiver));

    // 14. desktop_detect_change (read-only fast pixel-diff + optional bounded wait + optional PNG)
    add("desktop_detect_change",
        make_schema(
            "Detect visual pixel changes vs the last captured frame (instant when timeout_ms=0, or wait/poll up to timeout_ms <= 30000 for an opponent/UI response). Returns changed, ratio, changed_pixels, tight changed bbox, and optional PNG when include_png=true.",
            {{"x", jsp(int_prop("optional ROI origin x"))},
             {"y", jsp(int_prop("optional ROI origin y"))},
             {"width", jsp(int_prop("optional ROI width"))},
             {"height", jsp(int_prop("optional ROI height"))},
             {"window_id", jsp(int_prop("optional window id ROI"))},
             {"title", jsp(str_prop("optional window title substring ROI"))},
             {"threshold", jsp(num_prop("fraction of changed pixels required (0.0..1.0, default 0.002)"))},
             {"pixel_delta", jsp(int_prop("per-channel RGB delta threshold (1..255, default 12)"))},
             {"timeout_ms", jsp(int_prop("bounded wait in ms (0=instant, max 30000)"))},
             {"poll_ms", jsp(int_prop("poll interval in ms (30..1000, default 100)"))},
             {"include_png", jsp(bool_prop("true to attach the new PNG screenshot"))}},
            {}),
        read_contract(),
        make_verb_handler(client, "desktop_detect_change", false, true, 0, perceiver));

    // 15. desktop_extract (read-only clipboard or OCR region text extraction)
    add("desktop_extract",
        make_schema(
            "Extract text from the isolated desktop's X11 clipboard (mode='clipboard', default) or from a screen region / window via OCR (mode='ocr' + optional x, y, width, height or window_id/title).",
            {{"mode", jsp(str_prop("'clipboard' (default) or 'ocr'"))},
             {"x", jsp(int_prop("optional OCR crop origin x"))},
             {"y", jsp(int_prop("optional OCR crop origin y"))},
             {"width", jsp(int_prop("optional OCR crop width"))},
             {"height", jsp(int_prop("optional OCR crop height"))},
             {"window_id", jsp(int_prop("optional window id to OCR"))},
             {"title", jsp(str_prop("optional window title substring to OCR"))},
             {"psm", jsp(int_prop("tesseract page segmentation mode (3..13, default 6)"))},
             {"timeout_ms", jsp(int_prop("timeout in ms (100..15000)"))}},
            {}),
        read_contract(),
        make_verb_handler(client, "desktop_extract", false, false, 0, perceiver));

    // 16. desktop_find (read-only OCR text search or native ARGB hex color-cluster finder)
    add("desktop_find",
        make_schema(
            "Locate UI elements on screen by OCR text substring (query) OR native ARGB hex color cluster (color='#RRGGBB'). Returns screen-coordinate bounding boxes (x, y, width, height) and click centers (center_x, center_y).",
            {{"query", jsp(str_prop("case-insensitive OCR text substring to locate"))},
             {"color", jsp(str_prop("hex RGB color '#RRGGBB' to locate via native pixel clustering"))},
             {"tolerance", jsp(int_prop("per-channel color tolerance (0..255, default 16)"))},
             {"min_pixels", jsp(int_prop("minimum pixels in a color cluster (default 25)"))},
             {"max_matches", jsp(int_prop("maximum matches to return (1..64, default 16)"))},
             {"x", jsp(int_prop("optional search ROI x"))},
             {"y", jsp(int_prop("optional search ROI y"))},
             {"width", jsp(int_prop("optional search ROI width"))},
             {"height", jsp(int_prop("optional search ROI height"))},
             {"window_id", jsp(int_prop("optional search window id"))},
             {"title", jsp(str_prop("optional search window title substring"))}},
            {}),
        read_contract(),
        make_verb_handler(client, "desktop_find", false, false, 0, perceiver));

    // 17. desktop_wait_for_element (read-only bounded poll for OCR text or color match)
    add("desktop_wait_for_element",
        make_schema(
            "Wait up to timeout_ms (max 30000) for a UI element matching OCR text (query) or hex color (color='#RRGGBB') to appear (gone=false) or disappear (gone=true). Optional include_png=true attaches the matched screenshot.",
            {{"query", jsp(str_prop("case-insensitive OCR text substring to wait for"))},
             {"color", jsp(str_prop("hex RGB color '#RRGGBB' to wait for"))},
             {"tolerance", jsp(int_prop("per-channel color tolerance (0..255, default 16)"))},
             {"min_pixels", jsp(int_prop("minimum pixels in a color cluster (default 25)"))},
             {"max_matches", jsp(int_prop("maximum matches to return (1..64, default 16)"))},
             {"x", jsp(int_prop("optional search ROI x"))},
             {"y", jsp(int_prop("optional search ROI y"))},
             {"width", jsp(int_prop("optional search ROI width"))},
             {"height", jsp(int_prop("optional search ROI height"))},
             {"window_id", jsp(int_prop("optional search window id"))},
             {"title", jsp(str_prop("optional search window title substring"))},
             {"gone", jsp(bool_prop("true to wait until the element disappears"))},
             {"timeout_ms", jsp(int_prop("bounded wait in ms (100..30000, default 5000)"))},
             {"poll_ms", jsp(int_prop("poll interval in ms (50..2000, default 250)"))},
             {"include_png", jsp(bool_prop("true to attach the PNG screenshot when satisfied"))}},
            {}),
        read_contract(),
        make_verb_handler(client, "desktop_wait_for_element", false, true, 0, perceiver));

    return out;
}

DesktopBoot init_desktop_tools(const core::Config& cfg, int health_timeout_ms) {
    DesktopBoot boot;
    boot.config_ok = desktop::load_desktop_config(cfg, boot.cfg, &boot.error);
    boot.client = std::make_unique<desktop::DesktopRuntimeClient>(boot.cfg);
    if (!boot.config_ok || !boot.cfg.enabled) return boot;
    if (boot.client->health_check(&boot.summary, health_timeout_ms)) {
        boot.ready = true;
        boot.perceiver = std::make_shared<DesktopPerceiver>();
        // Start the warm-frame poller so perceive_turn() reads a fresh frame instead of paying
        // a capture round-trip every turn. The watcher owns its own client connection.
        boot.watcher = std::make_unique<desktop::DesktopFrameWatcher>(boot.cfg);
        boot.watcher->start();
        boot.perceiver->watcher = boot.watcher.get();
        boot.tools = make_desktop_tool_entries(*boot.client, boot.perceiver.get());
    }
    return boot;
}

DesktopBoot boot_and_register_desktop(const core::Config& cfg,
                                      const std::function<void(ToolEntry&)>& add_fn,
                                      std::vector<std::string>& sources,
                                      std::vector<std::string>& boot_errors,
                                      const std::function<void(const std::string&)>& progress,
                                      int health_timeout_ms) {
    DesktopBoot boot = init_desktop_tools(cfg, health_timeout_ms);
    if (!boot.config_ok) {
        boot_errors.push_back("desktop config: " + boot.error);
    } else if (boot.ready) {
        for (auto& dt : boot.tools) add_fn(dt);
        sources.push_back("desktop  " + std::to_string(boot.tools.size()));
        if (progress) progress("desktop ready (" + boot.summary + ")");
    } else if (boot.cfg.enabled) {
        boot_errors.push_back("desktop enabled but unavailable (" + boot.summary + ") — desktop tools omitted");
    }
    return boot;
}

std::string safe_tool_log_args(const std::string& tool_name, const core::Json& args) {
    if (tool_name == "desktop_type") {
        if (const Json* sec = json_get(args, "secret"); sec && sec->type == Json::Bool && sec->b)
            return R"({"secret":true,"text":"[redacted]"})";
    }
    return core::json_dump(args);
}

}  // namespace tools
}  // namespace dd
