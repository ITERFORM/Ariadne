// src/context/endpoint.cpp — impl of dd/context/endpoint.hpp.
#include "dd/context/endpoint.hpp"

#include "dd/net/http.hpp"

#include <arpa/inet.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <thread>

namespace dd {
namespace context {

using core::Json;

namespace {

const char* const kLadder[] = {"off", "low", "medium", "high", "xhigh", "max", "ultra"};

double num(const Json& o, const char* k) {
    const Json* v = core::json_get(o, k);
    return v && v->type == Json::Num ? v->num : 0.0;
}

// scheme://[user@]host[:port]/path -> host, lowercased, brackets off an IPv6 literal. "" when there is none.
std::string url_host(const std::string& url) {
    size_t b = url.find("://");
    b = b == std::string::npos ? 0 : b + 3;
    size_t e = url.find_first_of("/?#", b);
    std::string auth = url.substr(b, e == std::string::npos ? std::string::npos : e - b);
    if (const size_t at = auth.rfind('@'); at != std::string::npos) auth.erase(0, at + 1);
    std::string host;
    if (!auth.empty() && auth[0] == '[') {
        const size_t close = auth.find(']');
        host = auth.substr(1, close == std::string::npos ? std::string::npos : close - 1);
    } else {
        host = auth.substr(0, auth.find(':'));
    }
    for (auto& c : host) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return host;
}

bool ends_with(const std::string& s, const char* suffix) {
    const size_t n = std::strlen(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

// What a llama-server or Strata /props carries; false: this is some other server.
bool answers_like_llama(const net::Response& p, ServerInfo& out) {
    if (!p.ok()) return false;
    try {
        const Json j = core::json_parse(p.body);
        out.reachable = true;
        if (const Json* g = core::json_get(j, "default_generation_settings"); g && g->type == Json::Obj)
            out.n_ctx = static_cast<long>(num(*g, "n_ctx"));
        if (out.n_ctx <= 0) out.n_ctx = static_cast<long>(num(j, "n_ctx"));
        if (const Json* t = core::json_get(j, "chat_template"); t && t->type == Json::Str) out.chat_template = t->str;
        if (const Json* bi = core::json_get(j, "build_info"); bi && bi->type == Json::Str) out.build = bi->str;
        out.strata = out.build.rfind("Strata", 0) == 0;
        if (const Json* ts = core::json_get(j, "total_slots"); ts && ts->type == Json::Num && ts->num >= 1)
            out.slots = static_cast<int>(ts->num);
        // Limbo's /props additions (both optional; llama-server and Strata never send them):
        // "vision" says whether THIS boot decodes image parts, "pool" is the shared KV arena
        // across every slot — the watermarks scale their thresholds from it.
        if (const Json* v = core::json_get(j, "vision"); v && v->type == Json::Bool) { out.vision = v->b; out.vision_known = true; }
        if (const Json* p = core::json_get(j, "pool"); p && p->type == Json::Obj) {
            if (const Json* pos = core::json_get(*p, "positions"); pos && pos->type == Json::Num && pos->num > 0)
                out.pool_positions = static_cast<long>(pos->num);
            if (const Json* fr = core::json_get(*p, "free_positions"); fr && fr->type == Json::Num && fr->num >= 0)
                out.pool_free = static_cast<long>(fr->num);
        }
        auto clean_model_name = [](std::string s) {
            if (const size_t sl = s.find_last_of("/\\"); sl != std::string::npos) s = s.substr(sl + 1);
            if (s.size() > 5 && s.compare(s.size() - 5, 5, ".gguf") == 0) s.resize(s.size() - 5);
            if (const size_t of = s.rfind("-of-"); of != std::string::npos && of >= 6 && s[of - 6] == '-') s.resize(of - 6);
            return s;
        };
        if (const Json* mp = core::json_get(j, "model_path"); mp && mp->type == Json::Str && !mp->str.empty())
            out.model = clean_model_name(mp->str);
        if (out.model.empty()) {
            if (const Json* ma = core::json_get(j, "model_alias"); ma && ma->type == Json::Str && !ma->str.empty())
                out.model = clean_model_name(ma->str);
        }
    } catch (...) {
        return false;
    }
    return out.n_ctx > 0 || !out.build.empty();
}

}  // namespace

HostKind classify_host(const std::string& base_url) {
    const std::string host = url_host(base_url);
    if (host.empty()) return HostKind::Remote;
    if (host == "localhost" || ends_with(host, ".localhost")) return HostKind::Loopback;
    if (ends_with(host, ".local")) return HostKind::Private;
    in_addr a4{};
    if (::inet_pton(AF_INET, host.c_str(), &a4) == 1) {
        const uint32_t ip = ntohl(a4.s_addr);
        if ((ip >> 24) == 127) return HostKind::Loopback;
        if ((ip >> 24) == 10 || (ip >> 20) == 0xAC1 || (ip >> 16) == 0xC0A8 || (ip >> 16) == 0xA9FE) return HostKind::Private;
        return HostKind::Remote;
    }
    in6_addr a6{};
    if (::inet_pton(AF_INET6, host.c_str(), &a6) == 1) {
        static const unsigned char kLoop[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
        if (std::memcmp(a6.s6_addr, kLoop, 16) == 0) return HostKind::Loopback;
        if ((a6.s6_addr[0] & 0xFE) == 0xFC) return HostKind::Private;   // fc00::/7
    }
    return HostKind::Remote;
}

Endpoint::Endpoint(std::string base_url) : base_url_(std::move(base_url)) {
    http_get = [](const std::string& url, long timeout_ms) { return net::get(url, timeout_ms); };
    http_post = [](const std::string& url, const std::string& body, long timeout_ms) { return net::post(url, body, timeout_ms); };
    std::string b = base_url_;
    while (!b.empty() && b.back() == '/') b.pop_back();
    if (b.size() >= 3 && b.compare(b.size() - 3, 3, "/v1") == 0) b.resize(b.size() - 3);
    switch (classify_host(base_url_)) {
        case HostKind::Loopback: root_ = b; break;
        case HostKind::Private: candidate_ = b; break;
        case HostKind::Remote: break;
    }
    info_.local = !root_.empty();
}

const ServerInfo& Endpoint::probe() {
    if (root_.empty() && candidate_.empty()) return info_;
    bool fresh = true;   // did /props answer THIS probe? stale numbers must not feed the pool snapshot
    if (root_.empty()) {   // a LAN box is a llama-server only when it says so
        ServerInfo found;
        if (!answers_like_llama(http_get(candidate_ + "/props", 3000), found)) return info_;
        info_ = found;
        root_ = candidate_;
        info_.local = true;
    } else {
        fresh = answers_like_llama(http_get(root_ + "/props", 3000), info_);
    }
    if (info_.reachable && info_.model.empty()) {
        const net::Response mp = http_get(root_ + "/v1/models", 3000);
        if (mp.ok()) {
            try {
                const Json mj = core::json_parse(mp.body);
                if (const Json* data = core::json_get(mj, "data"); data && data->type == Json::Arr && !data->arr.empty()) {
                    if (const Json* id = data->arr[0] ? core::json_get(*data->arr[0], "id") : nullptr; id && id->type == Json::Str && !id->str.empty())
                        info_.model = id->str;
                }
            } catch (...) {}
        }
    }
    const auto s = slots();
    if (!s.empty()) info_.slots = static_cast<int>(s.size());
    // The clamp runs on every probe: a server restarted with a different --slots must not
    // leave main_ pinned above the new layout (the sidekick has to fit in another slot).
    main_ = std::min(main_.load(), std::max(0, info_.slots - 1));
    // The pool as of this probe: what it holds, what is free, and every slot's share of it —
    // one moment's truth for the watermarks to scale from. A stale /props leaves nothing.
    pool_ = PoolSnapshot{};
    if (fresh && info_.pool_positions > 0 && info_.slots > 1 && !info_.strata) {
        pool_.positions = info_.pool_positions;
        pool_.free = info_.pool_free;
        pool_.live = true;
        for (const auto& sl : s) pool_.slots.emplace_back(sl.id, sl.tokens);
    }
    return info_;
}

int Endpoint::main_slot() const { return std::min(main_.load(), std::max(0, info_.slots - 1)); }

int Endpoint::sidekick_slot() const {
    if (info_.slots < 2) return 0;
    return main_slot() != 0 ? 0 : 1;
}

void Endpoint::promote(int slot) {
    if (slot >= 0 && slot < info_.slots) main_ = slot;
}

std::vector<Endpoint::Slot> Endpoint::slots() const {
    std::vector<Slot> out;
    if (root_.empty()) return out;
    const net::Response r = http_get(root_ + "/slots", 1500);
    if (!r.ok()) return out;
    try {
        const Json j = core::json_parse(r.body);
        if (j.type != Json::Arr) return out;
        for (const auto& sp : j.arr) {
            if (!sp || sp->type != Json::Obj) continue;
            Slot s;
            s.id = static_cast<int>(num(*sp, "id"));
            s.tokens = static_cast<long>(num(*sp, "n_prompt_tokens"));
            if (s.tokens <= 0) s.tokens = static_cast<long>(num(*sp, "n_past"));
            if (const Json* b = core::json_get(*sp, "is_processing"); b && b->type == Json::Bool) s.busy = b->b;
            out.push_back(s);
        }
    } catch (...) {
    }
    return out;
}

long Endpoint::pool_tokens(long main_tokens) const {
    if (!multi_slot() || info_.strata) return main_tokens;  // strata: slots are separate sessions, one shared pool never exists
    const int side = sidekick_slot();
    if (pool_.live)
        for (const auto& sl : pool_.slots) if (sl.first == side) return main_tokens + sl.second;
    for (const auto& s : slots())
        if (s.id == side) return main_tokens + s.tokens;
    return main_tokens;
}

bool Endpoint::erase(int slot) const {
    if (root_.empty()) return false;
    return http_post(root_ + "/slots/" + std::to_string(slot) + "?action=erase", "{}", 5000).ok();
}

void Endpoint::drop_parked() const {
    if (!single_sequence()) return;
    std::thread([url = root_ + "/v1/cache/drop_parked"] { net::post(url, "{}", 35000); }).detach();
}

void Endpoint::shape(Json& body, int slot, bool thinking) const {
    if (root_.empty()) return;   // a remote API gets the OpenAI fields only
    core::obj_set(body, "n_cache_reuse", core::json_num(256));   // a spliced middle is relocated, not re-read
    if (!single_sequence() && slot >= 0) core::obj_set(body, "id_slot", core::json_num(slot));
    if (thinking && thinking_budget > 0) {
        // llama-server reads it as thinking_budget_tokens; Strata knows only this name
        core::obj_set(body, "reasoning_budget_tokens", core::json_num(thinking_budget));
        core::obj_set(body, "reasoning_budget_message", core::json_str(kThinkingBudgetMessage));
    }
    if (!preserve_thinking) {
        // MazeMaker holds soaked reasoning across turns: ask the server's chat template not to
        // keep prior turns' <think> blocks in the prompt (unless the operator set it in model.extra).
        Json kw = core::json_obj();
        if (const Json* existing = core::json_get(body, "chat_template_kwargs"); existing && existing->type == Json::Obj)
            kw = *existing;
        if (!core::json_get(kw, "preserve_thinking"))
            core::obj_set(kw, "preserve_thinking", core::json_bool(false));
        core::obj_set(body, "chat_template_kwargs", std::move(kw));
    }
}

std::vector<std::string> Endpoint::efforts() const {
    std::vector<std::string> out;
    const std::string& t = info_.chat_template;
    if (!info_.reachable || t.empty()) {
        for (const char* e : kLadder) out.emplace_back(e);
        return out;
    }
    const bool levels = t.find("reasoning_effort") != std::string::npos;
    if (!levels && t.find("enable_thinking") == std::string::npos) return out;   // no switch at all
    out.emplace_back("off");
    for (int i = 1; i < 7; ++i) {
        const std::string e = kLadder[i];
        if (!levels ? i <= 3 : t.find("'" + e + "'") != std::string::npos || t.find("\"" + e + "\"") != std::string::npos)
            out.push_back(e);
    }
    return out;
}

}  // namespace context
}  // namespace dd
