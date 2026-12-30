// src/tools/desktop_tools.cpp — native desktop ToolEntry factory (11 verbs).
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

// Forward a generic desktop verb, enforcing action budget for mutating verbs
// and never echoing secret text.
std::function<std::string(const Json&)> make_verb_handler(desktop::DesktopRuntimeClient& client,
                                                          std::string method,
                                                          bool mutating) {
    return [&client, method = std::move(method), mutating](const Json& args) -> std::string {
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
        return ok_envelope(r);
    };
}

// Snapshot handler: keeps metadata JSON clean and embeds the PNG payload as a
// standard [[IMAGE <sha256> image/png <base64>]] marker inside a JSON field so
// the string stays valid JSON BOTH before and after core::extract_tool_images()
// lifts the pixels into Message::images.
std::function<std::string(const Json&)> make_snapshot_handler(desktop::DesktopRuntimeClient& client) {
    return [&client](const Json& args) -> std::string {
        const desktop::CallResult r =
            client.call("desktop_snapshot", args.type == Json::Obj ? args : json_obj());
        if (!r.ok) return error_envelope(r.code, r.error);

        Json o = core::json_deep_copy(r.data);
        if (o.type != Json::Obj) o = json_obj();
        obj_set(o, "ok", json_bool(true));
        if (!json_get(o, "revision")) obj_set(o, "revision", json_num(static_cast<double>(r.revision)));

        if (!r.binary.empty()) {
            if (!has_png_magic(r.binary)) {
                return error_envelope(desktop::ErrorCode::ProtocolError,
                                      "desktop_snapshot binary attachment is not a valid PNG");
            }
            const std::string raw_str(reinterpret_cast<const char*>(r.binary.data()), r.binary.size());
            const std::string digest = core::sha256_hex(raw_str);
            const std::string b64 = b64_encode_bytes(r.binary);
            Json img = json_obj();
            obj_set(img, "mime", json_str("image/png"));
            obj_set(img, "bytes", json_num(static_cast<double>(r.binary.size())));
            obj_set(img, "sha256", json_str(digest));
            obj_set(img, "payload", json_str("[[IMAGE " + digest + " image/png " + b64 + "]]"));
            obj_set(o, "image", std::move(img));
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
            "Observe Ariadne's isolated desktop: refresh the i3 window tree and capture a real PNG screenshot delivered to vision as an image part. Returns revision, capture_id, windows, and focus for grounded clicks/scrolls.",
            {}),
        read_contract(),
        make_snapshot_handler(client));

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

    // 5. desktop_click (freshness-grounded)
    add("desktop_click",
        make_schema(
            "Click inside a window at window-relative offsets (dx, dy) via native XTEST. Requires fresh capture_id and revision from desktop_snapshot plus exactly one of window_id or title.",
            {{"window_id", jsp(int_prop("window id from desktop_snapshot"))},
             {"title", jsp(str_prop("unique window title substring"))},
             {"dx", jsp(int_prop("window-relative x offset in pixels"))},
             {"dy", jsp(int_prop("window-relative y offset in pixels"))},
             {"right", jsp(bool_prop("true for right-click"))},
             {"double_click", jsp(bool_prop("true for double-click"))},
             {"capture_id", jsp(int_prop("capture_id from latest desktop_snapshot"))},
             {"revision", jsp(int_prop("revision from latest desktop_snapshot"))}},
            {"dx", "dy", "capture_id", "revision"}),
        write_contract(),
        make_verb_handler(client, "desktop_click", true));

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

    // 8. desktop_scroll (freshness-grounded)
    add("desktop_scroll",
        make_schema(
            "Scroll inside a window (clicks > 0 down, < 0 up). Requires fresh capture_id and revision from desktop_snapshot plus window_id or title.",
            {{"window_id", jsp(int_prop("window id from desktop_snapshot"))},
             {"title", jsp(str_prop("unique window title substring"))},
             {"dx", jsp(int_prop("optional window-relative x offset"))},
             {"dy", jsp(int_prop("optional window-relative y offset"))},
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

    // 11. desktop_clipboard_set
    add("desktop_clipboard_set",
        make_schema(
            "Set CLIPBOARD/PRIMARY inside Ariadne's isolated desktop to the given UTF-8 text (isolated from the host clipboard).",
            {{"text", jsp(str_prop("UTF-8 clipboard text"))}},
            {"text"}),
        write_contract(),
        make_verb_handler(client, "desktop_clipboard_set", true));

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
