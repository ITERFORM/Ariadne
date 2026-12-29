// W5 — the artifact store. See include/dd/execution/artifact.hpp.
#include "dd/execution/artifact.hpp"

#include <cctype>
#include <cstdio>
#include <cstring>

#include <sys/stat.h>
#include <unistd.h>

#include "dd/core/json.hpp"
#include "dd/core/sha256.hpp"
#include "dd/execution/fsutil.hpp"

namespace fs = std::filesystem;

namespace dd {
namespace execution {
namespace {

constexpr std::size_t kIdLen = 64;  // SHA-256 hex

bool is_hex(std::string_view s) {
    for (char c : s) {
        if (!std::isdigit(static_cast<unsigned char>(c)) &&
            !(c >= 'a' && c <= 'f')) {
            return false;
        }
    }
    return true;
}

core::Json record_to_json(const ArtifactRecord& r) {
    core::Json o = core::json_obj();
    core::obj_set(o, "id", core::json_str(r.id));
    core::obj_set(o, "media_type", core::json_str(r.media_type));
    core::obj_set(o, "node_id", core::json_str(r.node_id));
    core::obj_set(o, "locator", core::json_str(r.locator));
    core::obj_set(o, "retention", core::json_str(r.retention));
    core::obj_set(o, "sensitive", core::json_bool(r.sensitive));
    core::obj_set(o, "size", core::json_num(static_cast<double>(r.size)));
    core::obj_set(o, "source_revision", core::json_str(r.source_revision));
    core::obj_set(o, "task_id", core::json_str(r.task_id));
    return o;
}

bool record_from_json(const core::Json& o, ArtifactRecord& r) {
    const core::Json* v;
    if ((v = core::json_get(o, "id")) == nullptr || v->type != core::Json::Str) return false;
    r.id = v->str;
    if ((v = core::json_get(o, "media_type")) == nullptr || v->type != core::Json::Str) return false;
    r.media_type = v->str;
    if ((v = core::json_get(o, "node_id")) == nullptr || v->type != core::Json::Str) return false;
    r.node_id = v->str;
    if ((v = core::json_get(o, "locator")) == nullptr || v->type != core::Json::Str) return false;
    r.locator = v->str;
    if ((v = core::json_get(o, "retention")) == nullptr || v->type != core::Json::Str) return false;
    r.retention = v->str;
    if ((v = core::json_get(o, "sensitive")) == nullptr || v->type != core::Json::Bool) return false;
    r.sensitive = v->b;
    if ((v = core::json_get(o, "size")) == nullptr || v->type != core::Json::Num) return false;
    r.size = static_cast<std::uint64_t>(v->num);
    if ((v = core::json_get(o, "source_revision")) == nullptr || v->type != core::Json::Str) return false;
    r.source_revision = v->str;
    if ((v = core::json_get(o, "task_id")) == nullptr || v->type != core::Json::Str) return false;
    r.task_id = v->str;
    return true;
}

}  // namespace

bool ArtifactStore::valid_id(std::string_view s) {
    return s.size() == kIdLen && is_hex(s);
}

std::unique_ptr<ArtifactStore> ArtifactStore::open(const fs::path& dir, std::string* err) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) {
        if (err) *err = "cannot create " + dir.string() + ": " + ec.message();
        return nullptr;
    }
    auto s = std::unique_ptr<ArtifactStore>(new ArtifactStore);
    s->dir_ = dir;
    return s;
}

ArtifactStore::~ArtifactStore() = default;

fs::path ArtifactStore::blob_path(const std::string& id) const {
    // Shard by the first two hex characters so no single directory holds them all.
    return dir_ / id.substr(0, 2) / id;
}

fs::path ArtifactStore::meta_path(const std::string& id) const {
    return dir_ / id.substr(0, 2) / (id + ".meta");
}

bool ArtifactStore::put(std::string_view bytes, const ArtifactMeta& meta, ArtifactRecord& out) {
    ArtifactRecord r;
    r.id = core::sha256_hex(std::string(bytes));
    r.size = static_cast<std::uint64_t>(bytes.size());
    r.media_type = meta.media_type;
    r.task_id = meta.task_id;
    r.node_id = meta.node_id;
    r.locator = meta.locator;
    r.source_revision = meta.source_revision;
    r.retention = meta.retention;
    r.sensitive = meta.sensitive;

    const fs::path blob = blob_path(r.id);
    std::error_code ec;
    fs::create_directories(blob.parent_path(), ec);
    if (ec) return false;

    // Whole-or-absent: temp file, fsync, rename. The directory is synced so the
    // rename itself survives a crash.
    const fs::path tmp = blob.string() + ".tmp." + std::to_string(static_cast<long>(::getpid()));
    if (!fsx::write_atomic(tmp, blob, bytes)) return false;
    if (!fsx::sync_dir(blob.parent_path())) return false;

    const core::Json meta_json = record_to_json(r);
    const fs::path mtmp = meta_path(r.id).string() + ".tmp." + std::to_string(static_cast<long>(::getpid()));
    if (!fsx::write_atomic(mtmp, meta_path(r.id), core::json_dump(meta_json))) return false;

    out = r;
    return true;
}

bool ArtifactStore::get(const std::string& id, std::string& out) {
    if (!valid_id(id)) return false;
    std::string bytes;
    if (!fsx::read_file(blob_path(id), bytes)) return false;
    // The id is the hash of the exact bytes: re-hash what we read and refuse a
    // blob that does not match, so a torn or substituted file is never served.
    if (core::sha256_hex(bytes) != id) return false;
    out = std::move(bytes);
    return true;
}

bool ArtifactStore::has(const std::string& id) const {
    if (!valid_id(id)) return false;
    std::error_code ec;
    return fs::exists(blob_path(id), ec) && !ec;
}

bool ArtifactStore::record(const std::string& id, ArtifactRecord& out) const {
    if (!valid_id(id)) return false;
    std::string bytes;
    if (!fsx::read_file(meta_path(id), bytes)) return false;
    core::Json o;
    try {
        o = core::json_parse(bytes);
    } catch (...) {
        return false;
    }
    ArtifactRecord r;
    if (!record_from_json(o, r)) return false;
    if (r.id != id) return false;  // the record must describe the artifact asked for
    out = r;
    return true;
}

}  // namespace execution
}  // namespace dd