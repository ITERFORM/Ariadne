// src/core/history.cpp — parse harness.jsonl into a browsable session & step index.
#include "dd/core/history.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <unordered_map>

#include "dd/core/json.hpp"

namespace dd {
namespace core {

namespace {

std::string fmt_clock(double ts) {
    if (ts <= 0.0) return "--:--:--";
    const std::time_t sec = static_cast<std::time_t>(ts);
    std::tm tm{};
    ::localtime_r(&sec, &tm);
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
    return buf;
}

std::string fmt_datetime(double ts) {
    if (ts <= 0.0) return "----/--/-- --:--";
    const std::time_t sec = static_cast<std::time_t>(ts);
    std::tm tm{};
    ::localtime_r(&sec, &tm);
    char buf[80];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec);
    return buf;
}

std::string fmt_dur(double ms) {
    if (ms <= 0.0) return "";
    char buf[32];
    if (ms < 1000.0) std::snprintf(buf, sizeof(buf), "%.0fms", ms);
    else if (ms < 60000.0) std::snprintf(buf, sizeof(buf), "%.1fs", ms / 1000.0);
    else std::snprintf(buf, sizeof(buf), "%.1fm", ms / 60000.0);
    return buf;
}

std::string fmt_tok_short(long n) {
    char buf[32];
    if (n >= 1000000) std::snprintf(buf, sizeof(buf), "%.1fM", static_cast<double>(n) / 1e6);
    else if (n >= 1000) std::snprintf(buf, sizeof(buf), "%.1fk", static_cast<double>(n) / 1e3);
    else std::snprintf(buf, sizeof(buf), "%ld", n);
    return buf;
}

std::string one_line(const std::string& s, std::size_t max_len = 120) {
    std::string out;
    out.reserve(std::min(s.size(), max_len + 4));
    bool prev_sp = false;
    for (char c : s) {
        const bool sp = (c == '\n' || c == '\r' || c == '\t' || c == ' ');
        if (sp) {
            if (!out.empty() && !prev_sp) out.push_back(' ');
            prev_sp = true;
        } else if (static_cast<unsigned char>(c) >= 0x20) {
            out.push_back(c);
            prev_sp = false;
        }
        if (out.size() >= max_len) break;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    if (s.size() > max_len && out.size() >= max_len) out += "…";
    return out;
}

std::string str_at(const Json& o, const char* k) {
    const Json* v = json_get(o, k);
    if (!v || v->type != Json::Str) return {};
    return v->str;
}

double num_at(const Json& o, const char* k, double def = 0.0) {
    const Json* v = json_get(o, k);
    if (!v || v->type != Json::Num || !std::isfinite(v->num)) return def;
    return v->num;
}

bool has_bool(const Json& o, const char* k, bool& out) {
    const Json* v = json_get(o, k);
    if (!v || v->type != Json::Bool) return false;
    out = v->b;
    return true;
}

std::string json_scalar_str(const Json& v) {
    switch (v.type) {
        case Json::Null: return "null";
        case Json::Bool: return v.b ? "true" : "false";
        case Json::Str: return v.str;
        case Json::Num: {
            if (std::isfinite(v.num) && v.num == std::floor(v.num) &&
                std::fabs(v.num) < 9e15) {
                return std::to_string(static_cast<long long>(v.num));
            }
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%.2f", v.num);
            return buf;
        }
        case Json::Arr:
        case Json::Obj:
            return json_dump(v);
    }
    return {};
}

bool is_envelope_key(const std::string& k) {
    return k == "t" || k == "lvl" || k == "cat" || k == "ev" ||
           k == "pid" || k == "tid" || k == "session";
}

std::string build_headline(const HistoryStep& st, const Json& o) {
    const std::string dur = fmt_dur(st.ms);
    if (st.cat == "agent" && st.ev == "turn.start") {
        const std::string pr = one_line(str_at(o, "prompt"), 88);
        std::string h = "turn #" + std::to_string(st.turn) + " start";
        if (!pr.empty()) h += " · \"" + pr + "\"";
        else if (const double bytes = num_at(o, "in_bytes"); bytes > 0)
            h += " · " + std::to_string(static_cast<long long>(bytes)) + "B prompt";
        return h;
    }
    if (st.cat == "agent" && st.ev == "turn.end") {
        const long iters = static_cast<long>(num_at(o, "iterations"));
        bool cut = false;
        has_bool(o, "cut", cut);
        std::string h = "turn #" + std::to_string(st.turn) + (cut ? " interrupted" : " done");
        if (iters > 0) h += " · " + std::to_string(iters) + " call" + (iters == 1 ? "" : "s");
        if (!dur.empty()) h += " · " + dur;
        const std::string rep = one_line(str_at(o, "reply"), 64);
        if (!rep.empty()) h += " · " + rep;
        return h;
    }
    if (st.cat == "agent" && st.ev == "turn.throw") {
        return "turn #" + std::to_string(st.turn) + " threw" + (dur.empty() ? "" : " · " + dur);
    }
    if (st.cat == "tool" && st.ev == "call") {
        const std::string name = str_at(o, "name");
        const std::string why = one_line(str_at(o, "why"), 52);
        std::string h = "tool " + (name.empty() ? "?" : name);
        if (!dur.empty()) h += " · " + dur;
        h += st.ok ? " · ok" : " · FAIL";
        if (!why.empty()) h += " — " + why;
        return h;
    }
    if (st.cat == "wire" && st.ev == "done") {
        const long status = static_cast<long>(num_at(o, "status"));
        std::string h = "wire " + (status > 0 ? std::to_string(status) : std::string("ok"));
        if (st.in_tokens > 0) {
            h += " · " + fmt_tok_short(st.in_tokens) + " in";
            if (st.cached_tokens > 0) {
                const int pct = static_cast<int>(100.0 * static_cast<double>(st.cached_tokens) /
                                                 static_cast<double>(st.in_tokens) + 0.5);
                h += " (" + std::to_string(pct) + "% cached)";
            }
        }
        if (st.out_tokens > 0) h += " · " + fmt_tok_short(st.out_tokens) + " out";
        if (!dur.empty()) h += " · " + dur;
        return h;
    }
    if (st.cat == "wire" && st.ev == "send") {
        const long msgs = static_cast<long>(num_at(o, "messages"));
        const long tools = static_cast<long>(num_at(o, "tools"));
        return "wire send · " + std::to_string(msgs) + " msgs · " + std::to_string(tools) + " tools";
    }
    if (st.cat == "wire" && (st.ev == "fail" || st.ev == "cut")) {
        const long status = static_cast<long>(num_at(o, "status"));
        const std::string why = one_line(str_at(o, "why"), 60);
        std::string h = "wire " + st.ev + (status > 0 ? " (" + std::to_string(status) + ")" : "");
        if (!why.empty()) h += " · " + why;
        return h;
    }
    if (st.cat == "delegate") {
        const std::string goal = one_line(str_at(o, "goal"), 60);
        const std::string status = str_at(o, "status");
        std::string h = "delegate " + st.ev;
        if (!status.empty()) h += " · " + status;
        if (!dur.empty()) h += " · " + dur;
        if (!goal.empty()) h += " — " + goal;
        return h;
    }
    if (st.cat == "execution") {
        const std::string reason = one_line(str_at(o, "reason"), 72);
        std::string h = "fabric " + st.ev;
        if (!reason.empty()) h += " · " + reason;
        return h;
    }

    std::string h = st.cat + "." + st.ev;
    if (const std::string name = str_at(o, "name"); !name.empty()) h += " " + name;
    if (const std::string why = one_line(str_at(o, "why"), 64); !why.empty()) h += " · " + why;
    if (!dur.empty()) h += " · " + dur;
    return h;
}

void ingest_file(const std::filesystem::path& path,
                 const HistoryLoadOptions& opt,
                 std::vector<SessionHistory>& sessions,
                 std::unordered_map<std::string, std::size_t>& by_id,
                 HistoryIndex& out) {
    std::ifstream in(path);
    if (!in.is_open()) return;

    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        ++out.total_lines;

        Json o;
        try {
            o = json_parse(line);
        } catch (...) {
            ++out.malformed_lines;
            continue;
        }
        if (o.type != Json::Obj) {
            ++out.malformed_lines;
            continue;
        }

        std::string sid = str_at(o, "session");
        if (sid.empty()) {
            const long long pid = static_cast<long long>(num_at(o, "pid", 0.0));
            sid = pid > 0 ? ("pid-" + std::to_string(pid)) : "untagged";
        }

        std::size_t idx = 0;
        auto it = by_id.find(sid);
        if (it == by_id.end()) {
            idx = sessions.size();
            by_id.emplace(sid, idx);
            SessionHistory sh;
            sh.id = sid;
            sessions.push_back(std::move(sh));
        } else {
            idx = it->second;
        }

        SessionHistory& sh = sessions[idx];
        const double ts = num_at(o, "t", 0.0);
        if (ts > 0.0) {
            if (sh.start_t <= 0.0 || ts < sh.start_t) {
                sh.start_t = ts;
                sh.started_at = fmt_datetime(ts);
            }
            if (ts > sh.end_t) sh.end_t = ts;
        }
        if (const std::string m = str_at(o, "model"); !m.empty() && sh.model.empty())
            sh.model = m;

        HistoryStep st;
        st.t = ts;
        st.clock = fmt_clock(ts);
        st.lvl = str_at(o, "lvl");
        st.cat = str_at(o, "cat");
        st.ev = str_at(o, "ev");
        st.ms = num_at(o, "ms", 0.0);
        st.raw_json = line;

        bool ok_val = true;
        if (has_bool(o, "ok", ok_val)) st.ok = ok_val;
        st.is_error = (st.lvl == "error") || !st.ok ||
                      st.ev == "fail" || st.ev == "turn.throw" ||
                      st.ev == "fabric.refused";
        st.is_warn = !st.is_error && (st.lvl == "warn" || st.ev == "cut" || st.ev == "fabric.declined");

        // Advance turn counter on turn.start; stamp current turn onto every step.
        if (st.cat == "agent" && st.ev == "turn.start") ++sh.turns;
        st.turn = sh.turns;

        // Aggregate tokens and counters.
        if (st.cat == "wire" && st.ev == "done") {
            ++sh.llm_calls;
            st.in_tokens = static_cast<long>(std::max(0.0, num_at(o, "prompt_tokens")));
            st.out_tokens = static_cast<long>(std::max(0.0, num_at(o, "completion_tokens")));
            st.cached_tokens = static_cast<long>(std::max(0.0, num_at(o, "cached_tokens")));
            sh.in_tokens += st.in_tokens;
            sh.out_tokens += st.out_tokens;
            sh.cached_tokens += st.cached_tokens;
        } else if (st.cat == "tool" && st.ev == "call") {
            ++sh.tool_calls;
        } else if (st.cat == "delegate" && st.ev == "child.start") {
            ++sh.delegates;
        } else if (st.cat == "delegate" && st.ev == "child.end") {
            st.in_tokens = static_cast<long>(std::max(0.0, num_at(o, "in_tokens")));
            st.out_tokens = static_cast<long>(std::max(0.0, num_at(o, "out_tokens")));
        } else if (st.cat == "execution") {
            ++sh.fabric_events;
        }
        if (st.is_error) ++sh.errors;

        // Structured fields for detail view (preserve JSON insertion order).
        for (const auto& [k, sp] : o.obj) {
            if (!sp || is_envelope_key(k)) continue;
            const std::string val = json_scalar_str(*sp);
            if (!val.empty()) st.fields.push_back({k, val});
        }

        st.headline = build_headline(st, o);

        if (sh.preview.empty()) {
            if (const std::string pr = one_line(str_at(o, "prompt"), 96); !pr.empty())
                sh.preview = pr;
            else if (const std::string gl = one_line(str_at(o, "goal"), 96); !gl.empty())
                sh.preview = gl;
            else if (st.cat == "tool" && st.ev == "call")
                sh.preview = one_line(st.headline, 96);
        }

        if (!sh.steps.empty() && ts > 0.0 && sh.steps.back().t > 0.0 && ts >= sh.steps.back().t) {
            st.delta_ms = (ts - sh.steps.back().t) * 1000.0;
        }
        st.seq = static_cast<int>(sh.steps.size()) + 1;

        if (opt.max_steps_per_session > 0 && sh.steps.size() >= opt.max_steps_per_session) {
            // Sliding cap: keep newest steps while preserving accurate sequence numbers.
            const std::size_t drop = sh.steps.size() - opt.max_steps_per_session + 1;
            sh.steps.erase(sh.steps.begin(), sh.steps.begin() + static_cast<std::ptrdiff_t>(drop));
        }
        sh.steps.push_back(std::move(st));
    }
}

}  // namespace

HistoryIndex load_session_history(const std::string& log_path, const HistoryLoadOptions& opt) {
    HistoryIndex out;
    out.source_path = log_path;
    if (log_path.empty()) return out;

    namespace fs = std::filesystem;
    std::vector<SessionHistory> sessions;
    std::unordered_map<std::string, std::size_t> by_id;

    std::error_code ec;
    const fs::path live(log_path);
    const fs::path prev(log_path + ".1");

    if (opt.include_rotated && fs::exists(prev, ec) && fs::is_regular_file(prev, ec))
        ingest_file(prev, opt, sessions, by_id, out);
    if (fs::exists(live, ec) && fs::is_regular_file(live, ec))
        ingest_file(live, opt, sessions, by_id, out);

    // Fill fallback preview for sessions that had no prompt/goal records.
    for (auto& s : sessions) {
        if (s.preview.empty() && !s.steps.empty()) s.preview = one_line(s.steps.front().headline, 96);
        if (s.started_at.empty()) s.started_at = fmt_datetime(s.start_t);
    }

    // Sort newest sessions first by last activity timestamp, breaking ties by id.
    std::stable_sort(sessions.begin(), sessions.end(), [](const SessionHistory& a, const SessionHistory& b) {
        if (a.end_t != b.end_t) return a.end_t > b.end_t;
        return a.id > b.id;
    });

    if (opt.max_sessions > 0 && sessions.size() > opt.max_sessions)
        sessions.resize(opt.max_sessions);

    out.sessions = std::move(sessions);
    return out;
}

}  // namespace core
}  // namespace dd
