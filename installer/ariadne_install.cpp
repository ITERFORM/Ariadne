// ariadne-install — a sidegag that brings the whole tree.
//
// It does one thing worth writing down: it compiles itself, then compiles the harness.
// This TU is built by a bare `g++` with nothing else in the tree built, then re-execs
// itself, so the compiler invocation that produces ariadne is the one ariadne's own build runs.
//
// Deliberately absent: toolchain probes, a suite gate, a doc audit, an import step, a
// captured-output pipe. If libcurl or OpenMP is missing `make` says so in the language of
// the failure that actually matters; a probe that repeats that in advance is a line the
// installer would only paraphrase. Refusing two bad homes stays, because that is an
// invariant `make` does not check, not a report.
//
//   build/ariadne-install                            # into $HOME/ariadne
//   build/ariadne-install --home DIR                 # into DIR — DIR owns config.yaml
//
// All three products always land: ariadne, ariadne-agent and ariadne-skills. A home missing
// the agent or the skill catalogue CLI is a half-install, and the tree that builds it is the
// same tree either way. --agent and --cli are still accepted, and now do nothing.
//
// Exit codes: 0 installed, 2 bad arguments, 3 build or install failed.

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

constexpr const char* VERSION = "3";
constexpr int EXIT_OK = 0;
constexpr int EXIT_USAGE = 2;
constexpr int EXIT_FAILED = 3;

// stdio inherited, so a compile reports as it happens. Nothing is captured: there is no
// probe left here whose answer would be compared.
int passthru(const std::string& cmd) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        execl("/bin/sh", "sh", "-c", cmd.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

void say(const std::string& s) {
    std::printf("%s\n", s.c_str());
    std::fflush(stdout);
}

struct Opts {
    fs::path root;      // the repo: holds Makefile and installer/ariadne_install.cpp
    fs::path home;      // the install: owns config.yaml, state/, logs/
    bool agent = false; // accepted, no effect: all three products install now
    bool cli = false;   // accepted, no effect: all three products install now
    bool booted = false;
    bool self_check = false;
};

bool parse(int argc, char** argv, Opts& o, std::string& err) {
    std::string home, root;
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        auto value = [&](std::string& dst) {
            if (i + 1 >= argc) { err = a + " needs a value"; return false; }
            dst = argv[++i];
            return true;
        };
        if (a == "--home") { if (!value(home)) return false; }
        else if (a == "--root") { if (!value(root)) return false; }
        else if (a == "--agent") o.agent = true;
        else if (a == "--cli") o.cli = true;
        else if (a == "--booted") o.booted = true;
        else if (a == "--self-check") o.self_check = true;
        else if (a == "--help" || a == "-h") { o.self_check = true; return true; }
        else { err = "unknown argument: " + a; return false; }
    }
    if (home.empty()) {
        const char* h = std::getenv("HOME");
        if (!h || *h == '\0') { err = "--home DIR, or HOME set"; return false; }
        home = std::string(h) + "/ariadne";
    }
    o.home = fs::path(home);
    o.root = root.empty() ? fs::current_path() : fs::path(root);
    return true;
}

// ariadne refuses two kinds of folder as its home and the sidegag mirrors it, because `make`
// never checks it: make's output is not an install, and ~/.daedalus belongs to the Python
// harness — sharing it makes two installs fight over one config.yaml.
bool home_refusable(const fs::path& home, std::string* why) {
    const std::string leaf = home.filename().string();
    if (leaf == "build" || leaf == "out" || leaf == "obj") {
        if (why) *why = "a folder named '" + leaf + "' is make's output, not an install";
        return true;
    }
    const char* h = std::getenv("HOME");
    if (h && home == fs::path(h) / ".daedalus") {
        if (why) *why = "~/.daedalus belongs to the Python Daedalus; ariadne lives somewhere else";
        return true;
    }
    return false;
}

int bootstrap(const Opts& o) {
    std::error_code ec;
    fs::create_directories(o.root / "build", ec);
    say("compiling the sidegag itself");
    const std::string out = (o.root / "build" / "ariadne-install").string();
    const std::string cmd = "g++ -std=c++20 -O2 -Wall -Wextra -Werror -Wshadow -pipe -Iinclude -o " + out +
                            " " + (o.root / "installer" / "ariadne_install.cpp").string();
    if (passthru(cmd) != 0) { say("it does not compile; nothing else is attempted"); return EXIT_FAILED; }
    if (passthru(out + " --self-check") != 0) { say("the freshly built binary does not run"); return EXIT_FAILED; }

    std::string re = out + " --booted --root " + o.root.string() + " --home " + o.home.string();
    if (o.agent) re += " --agent";
    if (o.cli) re += " --cli";
    say("handing the rest to it");
    return passthru(re) == EXIT_OK ? EXIT_OK : EXIT_FAILED;
}

int main(int argc, char** argv) {
    Opts o;
    std::string err;
    if (!parse(argc, argv, o, err)) {
        std::fprintf(stderr, "ariadne-install: %s\n  usage: ariadne-install [--home DIR] [--agent] [--cli]\n", err.c_str());
        return EXIT_USAGE;
    }
    if (o.self_check) { say("ariadne-install " + std::string(VERSION) + " ok"); return EXIT_OK; }
    if (!o.booted) return bootstrap(o);

    std::string why;
    if (home_refusable(o.home, &why)) { say("refusing home: " + why); return EXIT_FAILED; }
    if (!fs::exists(o.root / "Makefile")) { say("no Makefile at " + o.root.string()); return EXIT_FAILED; }

    // The folder has to exist before anything can be installed into it. ariadne's --init may
    // create a home, but it runs after the copy, so an absent DIR fails the copy first —
    // with a message about a file that cannot be created, which is not the real cause.
    std::error_code hc;
    fs::create_directories(o.home, hc);
    if (!fs::exists(o.home, hc)) { say("cannot create " + o.home.string()); return EXIT_FAILED; }

    // All three products, always: ariadne (the harness, and the only binary that can write
    // the reference config — its own --init seeds the home, so an installer holding a second
    // copy of the config would drift the moment ariadne changes one key), ariadne-agent (the
    // running agent) and ariadne-skills (the skill catalogue CLI, which carries the learn
    // machinery). The build is the same tree either way; a subset install is a half-install.
    std::vector<std::string> targets{"ariadne", "ariadne-agent", "ariadne-skills"};

    const std::string root = o.root.string();
    for (const auto& t : targets) {
        say("make build/" + t);
        if (passthru("make -C " + root + " build/" + t) != 0) { say("build failed: " + t); return EXIT_FAILED; }
        if (passthru("install -m 0755 " + (o.root / "build" / t).string() + " " + (o.home / t).string()) != 0) {
            say("could not install " + t);
            return EXIT_FAILED;
        }
        say("  " + t + " -> " + (o.home / t).string());
    }

    say("seeding the home with ariadne's own --init");
    if (passthru((o.root / "build" / "ariadne").string() + " --home " + o.home.string() + " --init >/dev/null 2>&1") != 0) {
        say("--init refused the home");
        return EXIT_FAILED;
    }
    std::error_code ec;
    if (!fs::exists(o.home / "config.yaml", ec)) { say("no config.yaml after --init"); return EXIT_FAILED; }

    // The shipped language defaults are shipped data, not operator content: a home holding no
    // grammar file colours code only with the facts every language shares, and the harness ships
    // its languages as data rather than as a table compiled into it. The copy lands only when the
    // home has none, so the operator's own file still outranks it -- the last file to name a
    // language is the one that wins.
    {
        std::error_code gc;
        const fs::path shipped = o.root / "skills" / "highlight.yaml";
        const fs::path dst = o.home / "skills" / "highlight.yaml";
        if (fs::exists(shipped, gc) && !fs::exists(dst, gc)) {
            fs::create_directories(o.home / "skills", gc);
            if (!gc) {
                fs::copy_file(shipped, dst, fs::copy_options::overwrite_existing, gc);
                if (!gc) say("  highlight.yaml -> " + dst.string());
            }
        }
    }

    // The only proof this claims: the binary that landed runs.
    if (passthru((o.home / "ariadne").string() + " --version") != 0) { say("the installed ariadne does not run"); return EXIT_FAILED; }
    say("installed: " + o.home.string() + " (config.yaml " + std::to_string(fs::file_size(o.home / "config.yaml", ec)) +
        " bytes)");
    say("run it there: " + (o.home / "ariadne").string());
    return EXIT_OK;
}
