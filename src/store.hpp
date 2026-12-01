// Content-addressed, deduplicating object store on a plain POSIX file system.
//
// Layout under <root>:
//   chunks/ab/<sha256-hex>   immutable chunk files, named by the SHA-256 of their content
//   objects/<sha256(key)>    manifests: key, size, whole-object SHA-256, ordered chunk list
//   tmp/                     in-flight writes; files are fsync'd (optional) and renamed atomically
//   .lock                    flock(2): put/rm/get take a shared lock, gc takes an exclusive lock
#pragma once
#include <cstdint>
#include <filesystem>
#include <istream>
#include <ostream>
#include <string>
#include <vector>

#include "chunker.hpp"

namespace ds {

struct StoreOptions {
    bool fsync = false;          // fsync chunk and manifest files before the atomic rename
    ChunkerParams chunking;      // must stay the same for the lifetime of a store to keep dedup effective
};

struct PutResult {
    uint64_t logical_bytes = 0;  // size of the object
    uint64_t new_bytes = 0;      // bytes that were not in the store yet
    uint64_t chunks_total = 0;
    uint64_t chunks_new = 0;
    std::string sha256;          // whole-object digest
};

struct ObjectInfo {
    std::string key;
    uint64_t size = 0;
    std::string sha256;
    int64_t mtime = 0;           // unix seconds
    uint64_t chunks = 0;
};

struct StoreStats {
    uint64_t objects = 0, logical_bytes = 0, chunks = 0, physical_bytes = 0;
    double dedup_ratio() const { return physical_bytes ? double(logical_bytes) / double(physical_bytes) : 1.0; }
};

struct VerifyReport {
    uint64_t chunks_checked = 0, manifests_checked = 0;
    std::vector<std::string> corrupt_chunks;    // content does not match its name
    std::vector<std::string> missing_chunks;    // referenced by a manifest but absent
    bool ok() const { return corrupt_chunks.empty() && missing_chunks.empty(); }
};

struct GcReport {
    uint64_t chunks_removed = 0, bytes_freed = 0, chunks_kept = 0;
};

class StoreError : public std::runtime_error { using std::runtime_error::runtime_error; };
class NotFound : public StoreError { using StoreError::StoreError; };
class Corrupt : public StoreError { using StoreError::StoreError; };

class Store {
public:
    explicit Store(std::filesystem::path root, StoreOptions opt = {});
    PutResult put(const std::string& key, std::istream& in);       // replaces an existing object atomically
    void get(const std::string& key, std::ostream& out) const;     // verifies every chunk hash while streaming
    bool remove(const std::string& key);                           // drops the manifest; chunks stay until gc()
    bool exists(const std::string& key) const;
    ObjectInfo stat(const std::string& key) const;                 // throws NotFound
    std::vector<ObjectInfo> list(const std::string& prefix = "") const;
    StoreStats stats() const;
    VerifyReport verify(unsigned jobs = 1) const;                  // re-hashes every chunk, jobs threads
    GcReport gc();                                                 // mark & sweep; exclusive lock

    static std::string encode_key(const std::string& key);         // percent-encoding, newline-safe
    static std::string decode_key(const std::string& enc);

private:
    std::filesystem::path chunk_path(const std::string& hex) const;
    std::filesystem::path manifest_path(const std::string& key) const;
    std::filesystem::path tmp_path() const;
    void write_file_atomic(const std::filesystem::path& dst, const void* data, size_t len) const;
    ObjectInfo read_manifest(const std::filesystem::path& p, std::vector<std::pair<std::string, uint32_t>>* chunks) const;

    std::filesystem::path root_;
    StoreOptions opt_;
    Chunker chunker_;
};

}  // namespace ds
