// src/know/engineering.cpp — impl of dd/know/engineering.hpp.
#include "dd/know/engineering.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>

#include "dd/know/text.hpp"

namespace dd {
namespace know {

namespace {

constexpr size_t MAX_PATHS = 4;
constexpr size_t MAX_SYMBOLS = 6;
constexpr size_t MAX_BINARIES = 4;
constexpr size_t MAX_WORKSPACE = 200;
constexpr size_t MAX_PLAN = 400;

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string cut(std::string s, size_t n) {
    if (s.size() <= n) return s;
    return s.substr(0, n);
}

std::string join(const std::vector<std::string>& v) {
    std::string s;
    for (const auto& x : v) s += (s.empty() ? "" : " ") + x;
    return s;
}

bool has(const std::vector<std::string>& v, const std::string& x) {
    return std::find(v.begin(), v.end(), x) != v.end();
}

void push_bounded(std::vector<std::string>& v, const std::string& x, size_t cap) {
    if (x.empty() || v.size() >= cap || has(v, x)) return;
    v.push_back(x);
}

// a token that names a file: it has a directory, or it carries a source extension
bool looks_like_path(const std::string& t) {
    if (t.size() < 4 || t.find(' ') != std::string::npos) return false;
    const size_t slash = t.rfind('/');
    if (slash != std::string::npos) {
        const std::string last = t.substr(slash + 1);
        return !last.empty() && last.find('.') != std::string::npos;
    }
    static const char* exts[] = {".cpp", ".hpp", ".c", ".h", ".py", ".rs", ".go", ".yaml", ".yml",
                                 ".toml", ".json", ".md", ".gguf", ".so", ".a", ".o"};
    for (const char* e : exts)
        if (t.size() > strlen(e) && t.compare(t.size() - strlen(e), strlen(e), e) == 0) return true;
    return false;
}

// a token that names a thing in code: an identifier carrying a case or an underscore, which plain
// prose does not. "STRING", "gguf_vtype", "VType" are symbols; "the" and "parser" are not.
bool looks_like_symbol(const std::string& t) {
    if (t.size() < 3 || t.size() > 40) return false;
    if (!std::isalpha(static_cast<unsigned char>(t[0])) && t[0] != '_') return false;
    bool underscore = false, internal_cap = false, all_lower = true;
    for (size_t i = 0; i < t.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(t[i]);
        if (c == '_') underscore = true;
        else if (!std::isalnum(c)) return false;
        else if (std::isupper(c)) { if (i > 0) internal_cap = true; }
        else all_lower = false;
    }
    if (!underscore && !internal_cap && !all_lower) return false;   // "Parser" is a word, not a symbol
    const std::string folded = lower(t);
    if (is_stopword(folded) || is_generic_path_word(folded)) return false;
    return true;
}

// split on whitespace and the punctuation a path or a symbol would not contain
std::vector<std::string> tokens_of(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    for (const char c : s) {
        if (std::isspace(static_cast<unsigned char>(c)) || c == ',' || c == ';' || c == '"' ||
            c == '\'' || c == '(' || c == ')' || c == '[' || c == ']' || c == ':' || c == '=' ||
            c == '<' || c == '>' || c == '|' || c == '&') {
            if (!cur.empty()) { out.push_back(cur); cur.clear(); }
            continue;
        }
        cur += c;
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

// the directory a path lives in, relative to the workspace when it is under it
std::string subsystem_of(const std::string& workspace, const std::string& path) {
    std::string p = path;
    while (!p.empty() && p.front() == '/') p.erase(p.begin());
    if (!workspace.empty()) {
        std::string w = workspace;
        while (!w.empty() && w.back() == '/') w.pop_back();
        if (p.rfind(w + "/", 0) == 0) p = p.substr(w.size() + 1);
    }
    const size_t slash = p.rfind('/');
    if (slash == std::string::npos) return std::string();
    return cut(p.substr(0, slash), 120);
}

bool any_cue(const std::string& hay, const char* const* cues, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (hay.find(cues[i]) != std::string::npos) return true;
    return false;
}

}  // namespace

bool engineering_task(const std::string& text) {
    const std::string t = lower(text);
    static const char* cues[] = {"compile", "compiler", "build", "linker", "link", "parse", "parser",
                                 "gguf", "ggml", "safetensors", "tokeniz", "enum", "format", "header",
                                 "binary", "protocol", "handshake", "schema", "spec", "abi", "struct",
                                 "sizeof", "offset", "align", "endianness", "reinterpret", "vtable",
                                 "symbol", "segfault", "core dump", "assert", "traceback", "exception",
                                 "runtime", "cmake", "makefile", "cargo", "gcc", "clang",
                                 "lldb", "gdb", "strace", "objdump", "readelf", "nm ", "patch",
                                 "diff", "merge conflict", "regression", "test suite", "unittest"};
    constexpr size_t N = sizeof(cues) / sizeof(cues[0]);
    return any_cue(t, cues, N);
}

bool engineering_failure(const CallRecord& call) {
    const std::string e = lower(call.error);
    if (e.empty()) return false;
    static const char* contract[] = {"error:", "undefined reference", "unresolved", "no member",
                                     "no such field", "expected", "unexpected", "invalid", "mismatch",
                                     "cannot parse", "parse", "syntax", "type", "cast", "align",
                                     "offset", "sizeof", "enum", "magic", "header", "format",
                                     "protocol", "handshake", "version", "abi", "schema", "spec",
                                     "contract", "assert", "segfault", "sigsegv", "exception",
                                     "traceback", "compile", "link", "undefined symbol", "ld:",
                                     "collect2", "make:", "cargo", "gcc", "clang", "failed to read",
                                     "truncated", "corrupt", "unsupported", "incompatible",
                                     "does not match", "out of range", "overflow", "underflow"};
    constexpr size_t NC = sizeof(contract) / sizeof(contract[0]);
    if (!any_cue(e, contract, NC)) return false;
    // an environment failure is not a contract failure: a missing file, a refused permission, a
    // dead socket. Those are fixed by looking, not by retrieving.
    static const char* env[] = {"no such file or directory", "permission denied", "connection refused",
                                "connection reset", "timed out", "timeout", "disk quota", "no space left",
                                "command not found", "not in path", "broken pipe", "host is down",
                                "name or service not known", "temporary failure in name resolution"};
    constexpr size_t NE = sizeof(env) / sizeof(env[0]);
    if (any_cue(e, env, NE)) {
        // ... unless it also carries a contract cue that the environment cannot explain
        static const char* hard[] = {"undefined reference", "no member", "expected", "parse",
                                     "magic", "enum", "abi", "schema", "assert", "segfault"};
        constexpr size_t NH = sizeof(hard) / sizeof(hard[0]);
        return any_cue(e, hard, NH);
    }
    return true;
}

EngineeringQuery from_turn(const TurnStarted& t) {
    EngineeringQuery q;
    q.workspace = cut(t.workspace, MAX_WORKSPACE);
    q.plan = cut(t.plan, MAX_PLAN);
    const std::string& asked = t.anchored.empty() ? t.text : t.anchored;
    for (const auto& tok : tokens_of(asked)) {
        if (looks_like_path(tok)) push_bounded(q.paths, tok, MAX_PATHS);
        else if (looks_like_symbol(tok)) push_bounded(q.symbols, tok, MAX_SYMBOLS);
    }
    if (!q.paths.empty()) q.subsystem = subsystem_of(q.workspace, q.paths.front());
    return q;
}

EngineeringQuery from_failure(const CallRecord& call, const EngineeringQuery& base) {
    EngineeringQuery q = base;
    q.tool = call.tool;
    q.error = cut(call.error, 300);
    for (const auto& b : call.binaries) push_bounded(q.binaries, b, MAX_BINARIES);
    for (const auto& p : call.paths) push_bounded(q.paths, p, MAX_PATHS);
    for (const auto& tok : tokens_of(call.error))
        if (looks_like_symbol(tok)) push_bounded(q.symbols, tok, MAX_SYMBOLS);
    if (q.subsystem.empty() && !q.paths.empty()) q.subsystem = subsystem_of(q.workspace, q.paths.front());
    return q;
}

std::string render(const EngineeringQuery& q, size_t max_chars) {
    std::string s;
    auto add = [&](const char* label, const std::string& v) {
        if (v.empty() || s.size() >= max_chars) return;
        if (!s.empty()) s += "\n";
        s += std::string(label) + ": " + v;
    };
    add("repository", q.workspace);
    add("subsystem", q.subsystem);
    add("files", join(q.paths));
    add("symbols", join(q.symbols));
    add("programs", join(q.binaries));
    add("ledger", q.plan);
    if (q.has_failure()) add("failed", q.tool.empty() ? q.error : q.tool + ": " + q.error);
    return cut(s, max_chars);
}

std::string EvidenceUse::summary() const {
    std::string s;
    auto add = [&](const char* label, int n) {
        if (n <= 0) return;
        if (!s.empty()) s += ", ";
        s += std::to_string(n) + " " + label;
    };
    add("offered", offered);
    add("opened", opened);
    add("relevant", relevant);
    add("stale", stale);
    add("conflicting", conflicting);
    add("used", used);
    return s;
}

}  // namespace know
}  // namespace dd