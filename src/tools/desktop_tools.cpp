// src/tools/desktop_tools.cpp — native desktop ToolEntry factory (17 verbs).
#include "dd/tools/desktop_tools.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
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

std::string ok_envelope(const desktop::CallResult& r) {
    Json o = core::json_deep_copy(r.data);
    if (o.type != Json::Obj) o = json_obj();
    obj_set(o, "ok", json_bool(true));
    if (!json_get(o, "revision")) obj_set(o, "revision", json_num(static_cast<double>(r.revision)));
    return core::json_dump(o);
}

// Attach a binary PNG frame payload as a standard
// [[IMAGE <sha256> image/png <base64>]] marker inside a JSON field so the
// serialized tool output stays valid JSON BOTH before and after
// core::extract_tool_images() lifts the pixels into Message::images.
bool attach_png_image(Json& o, const std::vector<std::uint8_t>& bin,
                      const std::string& method, std::string& err) {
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
    return true;
}

// Forward a generic desktop verb, enforcing action budget for mutating verbs,
// optionally lifting binary PNG attachments into multimodal image markers,
// and never echoing secret text.
std::function<std::string(const Json&)> make_verb_handler(desktop::DesktopRuntimeClient& client,
                                                          std::string method,
                                                          bool mutating,
                                                          bool may_attach_png = false) {
    return [&client, method = std::move(method), mutating, may_attach_png](const Json& args) -> std::string {
        if (mutating) {
            std::string berr;
            if (!client.consume_action_budget(&berr))
                return error_envelope(desktop::ErrorCode::Rejected, berr);
        }
        const desktop::CallResult r = client.call(method, args.type == Json::Obj ? args : json_obj());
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
        if (may_attach_png && !r.binary.empty()) {
            Json o = core::json_deep_copy(r.data);
            if (o.type != Json::Obj) o = json_obj();
            obj_set(o, "ok", json_bool(true));
            if (!json_get(o, "revision")) obj_set(o, "revision", json_num(static_cast<double>(r.revision)));
            std::string perr;
            if (!attach_png_image(o, r.binary, method, perr))
                return error_envelope(desktop::ErrorCode::ProtocolError, perr);
            return core::json_dump(o);
        }
        return ok_envelope(r);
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

std::vector<ToolEntry> make_desktop_tool_entries(desktop::DesktopRuntimeClient& client) {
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
            "Read-only status of Ariadne's isolated Podman desktop: revision, window count, focused window, capture backend, and app catalog summary.",
            {}),
        read_contract(),
        make_verb_handler(client, "desktop_status", false));

    // 2. desktop_snapshot (read-only + multimodal PNG transport)
    add("desktop_snapshot",
        make_schema(
            "Observe Ariadne's isolated desktop: refresh the i3 window tree and capture a real PNG screenshot delivered to vision as an image part. Returns revision, capture_id, screen_width, screen_height, windows, and focus for grounded clicks/drags/scrolls. For pixel-accurate clicking or dragging (boards, buttons, canvases), call desktop_screenshot(grid=true) to see exact labeled screen coordinates instead of guessing.",
            {}),
        read_contract(),
        make_verb_handler(client, "desktop_snapshot", false, true));

    // 3. desktop_launch (allowlisted app catalog only)
    add("desktop_launch",
        make_schema(
            "Launch an allowlisted graphical application inside Ariadne's isolated desktop by catalog app_id (fixed daemon argv, no shell).",
            {{"app_id", jsp(str_prop("catalog application id to launch"))}},
            {"app_id"}),
        write_contract(),
        make_verb_handler(client, "desktop_launch", true));

    // 4. desktop_focus
    add("desktop_focus",
        make_schema(
            "Focus a window on Ariadne's isolated desktop. Provide exactly one of window_id (from desktop_snapshot) or title (unique substring).",
            {{"window_id", jsp(int_prop("X11/i3 window id from desktop_snapshot"))},
             {"title", jsp(str_prop("unique window title substring"))}}),
        write_contract(),
        make_verb_handler(client, "desktop_focus", true));

    // 5. desktop_click (freshness-grounded; dual screen-absolute or window-relative)
    add("desktop_click",
        make_schema(
            "Click via native XTEST at EITHER screen-absolute coordinates (x, y from desktop_screenshot(grid=true) or desktop_find) OR window-relative offsets (window_id|title + dx, dy). Requires fresh capture_id and revision. Reply includes exact root_x, root_y clicked; use desktop_detect_change to verify the UI responded.",
            {{"window_id", jsp(int_prop("window id from desktop_snapshot (window-relative mode)"))},
             {"title", jsp(str_prop("unique window title substring (window-relative mode)"))},
             {"dx", jsp(int_prop("window-relative x offset in pixels"))},
             {"dy", jsp(int_prop("window-relative y offset in pixels"))},
             {"x", jsp(int_prop("screen-absolute x coordinate in pixels (matches screenshot pixels)"))},
             {"y", jsp(int_prop("screen-absolute y coordinate in pixels (matches screenshot pixels)"))},
             {"right", jsp(bool_prop("true for right-click"))},
             {"double_click", jsp(bool_prop("true for double-click"))},
             {"capture_id", jsp(int_prop("capture_id from latest desktop_snapshot/desktop_screenshot"))},
             {"revision", jsp(int_prop("revision from latest desktop_snapshot/desktop_screenshot"))}},
            {"capture_id", "revision"}),
        write_contract(),
        make_verb_handler(client, "desktop_click", true));

    // 6. desktop_drag (freshness-grounded smooth drag-and-drop)
    add("desktop_drag",
        make_schema(
            "Drag-and-drop via smooth interpolated XTEST pointer motion (e.g. chess pieces, sliders, files). Provide EITHER screen coordinates (x1, y1, x2, y2 from desktop_screenshot(grid=true)) OR window-relative offsets (window_id|title + dx1, dy1, dx2, dy2). Requires fresh capture_id and revision; verify the move landed with desktop_detect_change.",
            {{"window_id", jsp(int_prop("window id from desktop_snapshot (window-relative mode)"))},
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
             {"capture_id", jsp(int_prop("capture_id from latest desktop_snapshot/desktop_screenshot"))},
             {"revision", jsp(int_prop("revision from latest desktop_snapshot/desktop_screenshot"))}},
            {"capture_id", "revision"}),
        write_contract(),
        make_verb_handler(client, "desktop_drag", true));

    // 6. desktop_type
    add("desktop_type",
        make_schema(
            "Type UTF-8 text into the currently focused window on Ariadne's isolated desktop. Set secret=true for sensitive text (never logged or echoed).",
            {{"text", jsp(str_prop("UTF-8 text to type"))},
             {"secret", jsp(bool_prop("true to redact payload from logs and replies"))}},
            {"text"}),
        write_contract(),
        make_verb_handler(client, "desktop_type", true));

    // 7. desktop_key
    add("desktop_key",
        make_schema(
            "Send a native XTEST key chord (keysym names, e.g. [\"ctrl\",\"s\"], [\"Return\"]). All keys are released before returning.",
            {{"keys", jsp(str_array_prop("ordered list of X11 keysym names"))}},
            {"keys"}),
        write_contract(),
        make_verb_handler(client, "desktop_key", true));

    // 9. desktop_scroll (freshness-grounded; dual screen-absolute or window-relative)
    add("desktop_scroll",
        make_schema(
            "Scroll at screen-absolute (x, y) OR window-relative (window_id|title + optional dx, dy). clicks > 0 down, < 0 up. Requires fresh capture_id and revision.",
            {{"window_id", jsp(int_prop("window id from desktop_snapshot"))},
             {"title", jsp(str_prop("unique window title substring"))},
             {"dx", jsp(int_prop("optional window-relative x offset"))},
             {"dy", jsp(int_prop("optional window-relative y offset"))},
             {"x", jsp(int_prop("optional screen-absolute x coordinate"))},
             {"y", jsp(int_prop("optional screen-absolute y coordinate"))},
             {"clicks", jsp(int_prop("scroll notches (>0 down, <0 up)"))},
             {"capture_id", jsp(int_prop("capture_id from latest desktop_snapshot"))},
             {"revision", jsp(int_prop("revision from latest desktop_snapshot"))}},
            {"clicks", "capture_id", "revision"}),
        write_contract(),
        make_verb_handler(client, "desktop_scroll", true));

    // 9. desktop_wait (read-only)
    add("desktop_wait",
        make_schema(
            "Wait up to timeout_ms (max 30000) for a window matching title to appear (gone=false) or disappear (gone=true).",
            {{"title", jsp(str_prop("window title substring to wait for"))},
             {"gone", jsp(bool_prop("true to wait until window closes"))},
             {"timeout_ms", jsp(int_prop("bounded wait in milliseconds (1..30000)"))}},
            {"title"}),
        read_contract(),
        make_verb_handler(client, "desktop_wait", false));

    // 10. desktop_close
    add("desktop_close",
        make_schema(
            "Close a window politely via i3 WM close request (protected windows are refused by desktopd). Provide window_id or title.",
            {{"window_id", jsp(int_prop("window id from desktop_snapshot"))},
             {"title", jsp(str_prop("unique window title substring"))}}),
        write_contract(),
        make_verb_handler(client, "desktop_close", true));

    // 12. desktop_clipboard_set
    add("desktop_clipboard_set",
        make_schema(
            "Set CLIPBOARD/PRIMARY inside Ariadne's isolated desktop to the given UTF-8 text (isolated from the host clipboard).",
            {{"text", jsp(str_prop("UTF-8 clipboard text"))}},
            {"text"}),
        write_contract(),
        make_verb_handler(client, "desktop_clipboard_set", true));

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
        make_verb_handler(client, "desktop_screenshot", false, true));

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
        make_verb_handler(client, "desktop_detect_change", false, true));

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
        make_verb_handler(client, "desktop_extract", false));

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
        make_verb_handler(client, "desktop_find", false));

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
        make_verb_handler(client, "desktop_wait_for_element", false, true));

    return out;
}

DesktopBoot init_desktop_tools(const core::Config& cfg, int health_timeout_ms) {
    DesktopBoot boot;
    boot.config_ok = desktop::load_desktop_config(cfg, boot.cfg, &boot.error);
    boot.client = std::make_unique<desktop::DesktopRuntimeClient>(boot.cfg);
    if (!boot.config_ok || !boot.cfg.enabled) return boot;
    if (boot.client->health_check(&boot.summary, health_timeout_ms)) {
        boot.ready = true;
        boot.tools = make_desktop_tool_entries(*boot.client);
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
