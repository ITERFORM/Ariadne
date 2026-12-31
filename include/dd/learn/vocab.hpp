#pragma once
// dd/learn/vocab.hpp — which binaries are mere navigation, not a topic.
//
// The offer audit of 2026-12-31 (~/ariadne/logs/knowledge.jsonl, 8156 offers): flow-* cards named
// after shell utilities took 24% of all offers at 0–5.6% conversion, because terms like grep, echo,
// head, cd match every inspection turn and convert on nothing. A round whose calls are all
// navigation has no topic of its own: LongSuccess lets it ride along with the real work,
// TemplateAuthor will not name a card after it, and the Reviewer holds one that slipped through.
//
// The set is a blocklist of the navigation vocabulary, not an allowlist of tools: an unknown binary
// (limbo, cmake, gh, jq, nvidia-smi …) is always a topic.

#include <cctype>
#include <string>
#include <string_view>
#include <unordered_set>

namespace dd {
namespace learn {

// True for binaries that navigate, inspect or reshape text without doing the task. Case-insensitive.
inline bool is_shell_utility(std::string_view bin) {
    static const std::unordered_set<std::string> kUtilities = {
        // navigation, inspection, process and shell plumbing
        "cd", "dir", "ls", "ll", "la", "pwd", "tree", "find", "locate", "which", "whereis", "stat",
        "file", "du", "df", "lsof", "ps", "top", "htop", "free", "uptime", "uname", "hostname",
        "id", "whoami", "groups", "env", "printenv", "set", "unset", "export", "alias", "unalias",
        "source", "type", "command", "hash", "jobs", "fg", "bg", "wait", "kill", "pkill", "pgrep",
        "nohup", "nice", "renice", "umask", "ulimit", "trap", "time", "timeout", "watch", "sleep",
        "date", "cal", "ncal", "seq", "yes", "true", "false", "test", "expr", "printf", "echo",
        "read", "shift", "local", "declare", "let", "eval", "exec", "exit", "return", "break",
        "continue", "sudo", "doas", "pkexec",
        // text processing
        "grep", "egrep", "fgrep", "rg", "ag", "ack", "head", "tail", "cat", "zcat", "less", "more",
        "most", "sed", "awk", "gawk", "mawk", "cut", "paste", "join", "comm", "split", "sort",
        "uniq", "tr", "tac", "rev", "nl", "wc", "column", "expand", "unexpand", "fmt", "pr", "tee",
        "xargs", "diff", "cmp", "md5sum", "sha1sum", "sha256sum", "b2sum", "base64", "xxd", "od",
        "strings", "hexdump",
        // file plumbing that is not the task
        "touch", "mkdir", "rmdir", "cp", "mv", "rm", "ln", "chmod", "chown", "chgrp",
        // shells: the binary says nothing about the work inside
        "sh", "bash", "zsh", "dash", "ksh", "fish", "csh", "tcsh",
    };
    if (bin.empty() || bin.size() > 47) return false;
    char buf[48];
    for (size_t i = 0; i < bin.size(); ++i)
        buf[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(bin[i])));
    return kUtilities.count(std::string(buf, bin.size())) > 0;
}

}  // namespace learn
}  // namespace dd