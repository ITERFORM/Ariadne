// tests/core_history_test.cpp — verifies harness.jsonl session history parser:
// multi-session grouping, rotated .1 merging, malformed line tolerance, token
// & KV cache hit aggregation, turn/delta numbering, and bounded step caps.
#include "dd/core/history.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace dd::core;

static int failures = 0;
#define CHECK(cond, msg)                                                               \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            std::cerr << "FAIL (" << __LINE__ << "): " << (msg) << "\n";               \
            ++failures;                                                                \
        }                                                                              \
    } while (0)

int main() {
    const char* env = std::getenv("DD_TEST_TMP");
    fs::path dir = ((env && *env) ? fs::path(env) : fs::path("build/tmp")) /
                   ("history_test_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);

    // 1. Missing file returns cleanly
    {
        const HistoryIndex idx = load_session_history((dir / "absent.jsonl").string());
        CHECK(idx.sessions.empty() && idx.total_lines == 0 && idx.malformed_lines == 0,
              "missing harness.jsonl returns empty index");
    }

    // 2. Rotated .1 + live .jsonl, multi-session ordering, tokens/cache%, malformed lines
    {
        const fs::path prev = dir / "harness.jsonl.1";
        const fs::path live = dir / "harness.jsonl";

        {
            std::ofstream out(prev);
            out << R"({"t":1790000100.0,"lvl":"info","cat":"agent","ev":"turn.start","pid":10,"tid":11,"session":"dd-older","model":"qwen-coder","prompt":"inspect build"})" << "\n";
            out << R"({"t":1790000101.25,"lvl":"debug","cat":"tool","ev":"call","pid":10,"tid":11,"session":"dd-older","name":"read_file","ms":12.5,"ok":true,"why":"read Makefile"})" << "\n";
            out << R"({"t":1790000102.0,"lvl":"debug","cat":"wire","ev":"done","pid":10,"tid":11,"session":"dd-older","status":200,"ms":750,"prompt_tokens":10000,"cached_tokens":9500,"completion_tokens":200})" << "\n";
            out << R"({"t":1790000102.5,"lvl":"info","cat":"agent","ev":"turn.end","pid":10,"tid":11,"session":"dd-older","ms":2500,"iterations":1,"reply":"Makefile checked"})" << "\n";
        }
        {
            std::ofstream out(live);
            // Session dd-older continues across rotation!
            out << R"({"t":1790000110.0,"lvl":"info","cat":"agent","ev":"turn.start","pid":10,"tid":11,"session":"dd-older","model":"qwen-coder","prompt":"second turn"})" << "\n";
            out << R"({"t":1790000111.0,"lvl":"error","cat":"tool","ev":"call","pid":10,"tid":11,"session":"dd-older","name":"run_terminal","ms":44,"ok":false,"why":"run tests"})" << "\n";
            // Newer session dd-newest
            out << R"({"t":1790000500.0,"lvl":"info","cat":"agent","ev":"turn.start","pid":20,"tid":21,"session":"dd-newest","model":"deepseek-v4","prompt":"fix scheduler"})" << "\n";
            out << R"({"t":1790000501.0,"lvl":"debug","cat":"wire","ev":"done","pid":20,"tid":21,"session":"dd-newest","status":200,"ms":900,"prompt_tokens":20000,"cached_tokens":19200,"completion_tokens":350})" << "\n";
            out << R"({"t":1790000501.5,"lvl":"info","cat":"delegate","ev":"child.start","pid":20,"tid":22,"session":"dd-newest","task":0,"goal":"audit journal"})" << "\n";
            out << R"({"t":1790000502.0,"lvl":"info","cat":"execution","ev":"fabric.declined","pid":20,"tid":21,"session":"dd-newest","reason":"tool unclassified"})" << "\n";
            out << "{partial truncated json line\n";
            out << "42\n";
            // Untagged pre-session line falls back to pid-99
            out << R"({"t":1790000010.0,"lvl":"warn","cat":"harness","ev":"boot","pid":99,"why":"missing pod"})" << "\n";
        }

        const HistoryIndex idx = load_session_history(live.string());
        CHECK(idx.total_lines == 13, "all 13 lines counted across .1 + live");
        CHECK(idx.malformed_lines == 2, "truncated json and non-object line counted as malformed");
        CHECK(idx.sessions.size() == 3, "3 distinct sessions indexed");

        if (idx.sessions.size() == 3) {
            // Newest first
            CHECK(idx.sessions[0].id == "dd-newest", "newest session sorted first");
            CHECK(idx.sessions[1].id == "dd-older", "older session sorted second");
            CHECK(idx.sessions[2].id == "pid-99", "untagged record grouped under pid-99");

            const SessionHistory& s0 = idx.sessions[0];
            CHECK(s0.model == "deepseek-v4", "model extracted");
            CHECK(s0.turns == 1 && s0.llm_calls == 1 && s0.delegates == 1 && s0.fabric_events == 1,
                  "session counters accurate");
            CHECK(s0.cache_pct() == 96, "KV cache hit % computed (19200/20000 = 96%)");
            CHECK(s0.preview == "fix scheduler", "preview extracted from first prompt");
            CHECK(s0.steps.size() == 4, "4 chronological steps in dd-newest");
            CHECK(s0.steps[1].delta_ms > 999.0 && s0.steps[1].delta_ms < 1001.0, "step delta_ms accurate");
            CHECK(s0.steps[3].is_warn && !s0.steps[3].is_error, "fabric.declined marked warning");

            const SessionHistory& s1 = idx.sessions[1];
            CHECK(s1.steps.size() == 6, "dd-older merged 4 rotated + 2 live steps chronologically");
            CHECK(s1.turns == 2 && s1.tool_calls == 2 && s1.errors == 1, "dd-older counters merged");
            CHECK(s1.steps[0].turn == 1 && s1.steps[4].turn == 2 && s1.steps[5].turn == 2,
                  "turn numbers track across rotation");
            CHECK(s1.steps[5].is_error && !s1.steps[5].ok, "failed tool call flagged as error");
            CHECK(s1.cache_pct() == 95, "dd-older KV cache hit % is 95%");
        }
    }

    // 3. Sliding step cap keeps newest steps without unbounded growth
    {
        const fs::path capped = dir / "capped.jsonl";
        {
            std::ofstream out(capped);
            for (int i = 1; i <= 20; ++i) {
                out << R"({"t":)" << (1790001000 + i)
                    << R"(,"lvl":"debug","cat":"tool","ev":"call","session":"dd-cap","name":"t)" << i
                    << R"(","ok":true})" << "\n";
            }
        }
        HistoryLoadOptions opt;
        opt.max_steps_per_session = 5;
        const HistoryIndex idx = load_session_history(capped.string(), opt);
        CHECK(idx.sessions.size() == 1 && idx.sessions[0].steps.size() == 5,
              "max_steps_per_session bounds stored steps to 5");
        if (idx.sessions.size() == 1 && idx.sessions[0].steps.size() == 5) {
            CHECK(idx.sessions[0].steps.back().headline.find("t20") != std::string::npos,
                  "newest step preserved under sliding cap");
        }
    }

    fs::remove_all(dir, ec);
    if (failures > 0) {
        std::cerr << failures << " failure(s)\n";
        return 1;
    }
    std::cout << "core_history_test: all checks passed\n";
    return 0;
}
