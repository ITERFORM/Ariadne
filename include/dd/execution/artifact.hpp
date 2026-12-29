// W5 — the artifact store: where a run's large outputs live, so they never
// have to. A journal record carries metadata and a hash reference (masterplan
// §7.4); the bytes themselves live here, addressed by the SHA-256 of their exact
// content. Two runs that produce the same bytes produce the same id, so the
// store dedupes for free and a reference is also a proof of integrity.
//
// Layout: <dir>/<id[0..2]>/<id> holds the raw bytes, written whole-or-absent
// (temp file, fsync, rename). <dir>/<id[0..2]>/<id>.meta holds the record as
// JSON. Retrieval re-hashes what it read and refuses a blob that does not hash
// to its id, so a torn or substituted blob is never served as the artifact.
#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

namespace dd {
namespace execution {

// The metadata that travels with an artifact. id and size are filled in by the
// store (id is the content hash, size the byte count); the rest is the producer's.
struct ArtifactRecord {
    std::string id;                 // SHA-256 hex of the exact bytes
    std::uint64_t size = 0;
    std::string media_type;         // hint: "text/plain", "application/json", ...
    std::string task_id;            // producing task
    std::string node_id;            // producing node (empty for task-level output)
    std::string locator;            // workspace-relative or managed-storage path
    std::string source_revision;    // the revision that produced it
    std::string retention;          // retention class
    bool sensitive = false;
};

// What the caller supplies to put(); id and size are derived from the bytes.
struct ArtifactMeta {
    std::string media_type;
    std::string task_id;
    std::string node_id;
    std::string locator;
    std::string source_revision;
    std::string retention;
    bool sensitive = false;
};

class ArtifactStore {
public:
    // Opens (creating if needed) the store in dir. err receives the reason on
    // failure. Content-addressed, so concurrent puts of identical bytes are safe.
    static std::unique_ptr<ArtifactStore> open(const std::filesystem::path& dir, std::string* err = nullptr);
    ~ArtifactStore();
    ArtifactStore(const ArtifactStore&) = delete;
    ArtifactStore& operator=(const ArtifactStore&) = delete;

    // Stores bytes and their metadata; out receives the record (id = the hash).
    // True on success. A record whose id is not 64 lowercase hex is refused.
    bool put(std::string_view bytes, const ArtifactMeta& meta, ArtifactRecord& out);

    // Reads the bytes back. False when absent, when the id is malformed, or when
    // the stored blob does not hash to the id (torn or substituted: never served).
    bool get(const std::string& id, std::string& out);

    bool has(const std::string& id) const;
    bool record(const std::string& id, ArtifactRecord& out) const;

    const std::filesystem::path& dir() const { return dir_; }

    // True when s is a well-formed artifact id: 64 lowercase hex characters.
    static bool valid_id(std::string_view s);

private:
    ArtifactStore() = default;
    std::filesystem::path blob_path(const std::string& id) const;
    std::filesystem::path meta_path(const std::string& id) const;

    std::filesystem::path dir_;
};

}  // namespace execution
}  // namespace dd