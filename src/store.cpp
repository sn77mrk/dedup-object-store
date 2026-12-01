#include "store.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <unordered_set>

#include "sha256.hpp"

namespace fs = std::filesystem;

namespace ds {
namespace {

// RAII flock(2) on <root>/.lock
class FileLock {
public:
    FileLock(const fs::path& p, bool exclusive) {
        fd_ = ::open(p.c_str(), O_CREAT | O_RDWR, 0644);
        if (fd_ < 0) throw StoreError("cannot open lock file " + p.string());
        if (::flock(fd_, exclusive ? LOCK_EX : LOCK_SH) != 0) { ::close(fd_); throw StoreError("flock failed"); }
    }
    ~FileLock() { if (fd_ >= 0) { ::flock(fd_, LOCK_UN); ::close(fd_); } }
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;
private:
    int fd_;
};

std::atomic<uint64_t> g_tmp_counter{0};

bool is_hex64(const std::string& s) {
    return s.size() == 64 && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

std::string read_all(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) throw NotFound("cannot open " + p.string());
    std::ostringstream ss; ss << f.rdbuf();
    return ss.str();
}

}  // namespace

std::string Store::encode_key(const std::string& key) {
    static const char* hx = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : key) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-' || c == '/')
            out += char(c);
        else { out += '%'; out += hx[c >> 4]; out += hx[c & 15]; }
    }
    return out;
}

std::string Store::decode_key(const std::string& enc) {
    std::string out;
    auto val = [](char c) { return c <= '9' ? c - '0' : (c | 32) - 'a' + 10; };
    for (size_t i = 0; i < enc.size(); ++i) {
        if (enc[i] == '%' && i + 2 < enc.size() + 0 && std::isxdigit((unsigned char)enc[i + 1]) && std::isxdigit((unsigned char)enc[i + 2])) {
            out += char(val(enc[i + 1]) * 16 + val(enc[i + 2])); i += 2;
        } else out += enc[i];
    }
    return out;
}

Store::Store(fs::path root, StoreOptions opt) : root_(std::move(root)), opt_(opt), chunker_(opt.chunking) {
    for (const char* d : {"chunks", "objects", "tmp"}) fs::create_directories(root_ / d);
}

fs::path Store::chunk_path(const std::string& hex) const { return root_ / "chunks" / hex.substr(0, 2) / hex; }
fs::path Store::manifest_path(const std::string& key) const {
    return root_ / "objects" / Sha256::hash_hex(key.data(), key.size());
}
fs::path Store::tmp_path() const {
    std::ostringstream n;
    n << "w-" << ::getpid() << "-" << std::hash<std::thread::id>{}(std::this_thread::get_id()) << "-" << g_tmp_counter++;
    return root_ / "tmp" / n.str();
}

void Store::write_file_atomic(const fs::path& dst, const void* data, size_t len) const {
    fs::path tmp = tmp_path();
    int fd = ::open(tmp.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd < 0) throw StoreError("cannot create " + tmp.string());
    const char* p = static_cast<const char*>(data);
    size_t left = len;
    while (left > 0) {
        ssize_t w = ::write(fd, p, left);
        if (w < 0) { ::close(fd); fs::remove(tmp); throw StoreError("write failed: " + tmp.string()); }
        p += w; left -= size_t(w);
    }
    if (opt_.fsync && ::fsync(fd) != 0) { ::close(fd); fs::remove(tmp); throw StoreError("fsync failed"); }
    ::close(fd);
    fs::create_directories(dst.parent_path());
    fs::rename(tmp, dst);  // atomic on POSIX: readers see the old file or the complete new one
}

PutResult Store::put(const std::string& key, std::istream& in) {
    FileLock lock(root_ / ".lock", false);
    PutResult r;
    Sha256 whole;
    std::vector<std::pair<std::string, uint32_t>> chunks;
    chunker_.split(in, [&](const uint8_t* p, size_t n) {
        std::string hex = Sha256::hash_hex(p, n);
        whole.update(p, n);
        r.logical_bytes += n; r.chunks_total++;
        fs::path cp = chunk_path(hex);
        if (!fs::exists(cp)) {
            write_file_atomic(cp, p, n);
            r.chunks_new++; r.new_bytes += n;
        }
        chunks.emplace_back(hex, uint32_t(n));
    });
    r.sha256 = Sha256::hex(whole.finish());

    std::ostringstream m;
    m << "DSM1\nkey " << encode_key(key) << "\nsize " << r.logical_bytes << "\nsha256 " << r.sha256 << "\nmtime "
      << std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count()
      << "\nchunks " << chunks.size() << "\n";
    for (auto& [hex, len] : chunks) m << hex << ' ' << len << '\n';
    std::string s = m.str();
    write_file_atomic(manifest_path(key), s.data(), s.size());  // manifest last: object appears only when complete
    return r;
}

ObjectInfo Store::read_manifest(const fs::path& p, std::vector<std::pair<std::string, uint32_t>>* chunks) const {
    std::istringstream in(read_all(p));
    std::string line;
    ObjectInfo info;
    if (!std::getline(in, line) || line != "DSM1") throw Corrupt("bad manifest header: " + p.string());
    uint64_t declared = 0;
    while (std::getline(in, line)) {
        if (line.rfind("key ", 0) == 0) info.key = decode_key(line.substr(4));
        else if (line.rfind("size ", 0) == 0) info.size = std::stoull(line.substr(5));
        else if (line.rfind("sha256 ", 0) == 0) info.sha256 = line.substr(7);
        else if (line.rfind("mtime ", 0) == 0) info.mtime = std::stoll(line.substr(6));
        else if (line.rfind("chunks ", 0) == 0) { declared = std::stoull(line.substr(7)); break; }
    }
    uint64_t n = 0, total = 0;
    while (std::getline(in, line)) {
        std::istringstream ls(line);
        std::string hex; uint64_t len = 0;
        if (!(ls >> hex >> len) || !is_hex64(hex)) throw Corrupt("bad chunk line in " + p.string());
        if (chunks) chunks->emplace_back(hex, uint32_t(len));
        total += len; ++n;
    }
    if (n != declared || total != info.size) throw Corrupt("manifest inconsistent: " + p.string());
    info.chunks = n;
    return info;
}

void Store::get(const std::string& key, std::ostream& out) const {
    FileLock lock(root_ / ".lock", false);
    fs::path mp = manifest_path(key);
    if (!fs::exists(mp)) throw NotFound("no such key: " + key);
    std::vector<std::pair<std::string, uint32_t>> chunks;
    read_manifest(mp, &chunks);
    for (auto& [hex, len] : chunks) {
        std::string data = read_all(chunk_path(hex));
        if (data.size() != len || Sha256::hash_hex(data.data(), data.size()) != hex)
            throw Corrupt("chunk " + hex + " is corrupt");
        out.write(data.data(), std::streamsize(data.size()));
    }
    if (!out) throw StoreError("output stream failed");
}

bool Store::remove(const std::string& key) {
    FileLock lock(root_ / ".lock", false);
    std::error_code ec;
    return fs::remove(manifest_path(key), ec);
}

bool Store::exists(const std::string& key) const { return fs::exists(manifest_path(key)); }

ObjectInfo Store::stat(const std::string& key) const {
    fs::path mp = manifest_path(key);
    if (!fs::exists(mp)) throw NotFound("no such key: " + key);
    return read_manifest(mp, nullptr);
}

std::vector<ObjectInfo> Store::list(const std::string& prefix) const {
    std::vector<ObjectInfo> out;
    for (auto& e : fs::directory_iterator(root_ / "objects")) {
        ObjectInfo i = read_manifest(e.path(), nullptr);
        if (i.key.compare(0, prefix.size(), prefix) == 0) out.push_back(std::move(i));
    }
    std::sort(out.begin(), out.end(), [](auto& a, auto& b) { return a.key < b.key; });
    return out;
}

StoreStats Store::stats() const {
    StoreStats s;
    for (auto& e : fs::directory_iterator(root_ / "objects")) { s.objects++; s.logical_bytes += read_manifest(e.path(), nullptr).size; }
    for (auto& d : fs::directory_iterator(root_ / "chunks"))
        for (auto& c : fs::directory_iterator(d.path())) { s.chunks++; s.physical_bytes += fs::file_size(c.path()); }
    return s;
}

VerifyReport Store::verify(unsigned jobs) const {
    FileLock lock(root_ / ".lock", false);
    VerifyReport rep;
    std::vector<fs::path> files;
    for (auto& d : fs::directory_iterator(root_ / "chunks"))
        for (auto& c : fs::directory_iterator(d.path())) files.push_back(c.path());
    std::sort(files.begin(), files.end());

    // Workers claim files with an atomic index; results are merged under a mutex.
    std::atomic<size_t> next{0};
    std::mutex mu;
    auto worker = [&] {
        std::vector<std::string> bad;
        uint64_t checked = 0;
        for (size_t i; (i = next.fetch_add(1)) < files.size();) {
            ++checked;
            std::string name = files[i].filename().string();
            try {
                std::string data = read_all(files[i]);
                if (Sha256::hash_hex(data.data(), data.size()) != name) bad.push_back(name);
            } catch (const std::exception&) { bad.push_back(name); }
        }
        std::lock_guard<std::mutex> g(mu);
        rep.chunks_checked += checked;
        rep.corrupt_chunks.insert(rep.corrupt_chunks.end(), bad.begin(), bad.end());
    };
    unsigned n = std::max(1u, jobs);
    std::vector<std::thread> pool;
    for (unsigned t = 1; t < n; ++t) pool.emplace_back(worker);
    worker();
    for (auto& t : pool) t.join();
    std::sort(rep.corrupt_chunks.begin(), rep.corrupt_chunks.end());

    for (auto& e : fs::directory_iterator(root_ / "objects")) {
        std::vector<std::pair<std::string, uint32_t>> chunks;
        try { read_manifest(e.path(), &chunks); } catch (const Corrupt&) { rep.missing_chunks.push_back("manifest:" + e.path().filename().string()); continue; }
        rep.manifests_checked++;
        for (auto& [hex, len] : chunks)
            if (!fs::exists(chunk_path(hex))) rep.missing_chunks.push_back(hex);
    }
    std::sort(rep.missing_chunks.begin(), rep.missing_chunks.end());
    rep.missing_chunks.erase(std::unique(rep.missing_chunks.begin(), rep.missing_chunks.end()), rep.missing_chunks.end());
    return rep;
}

GcReport Store::gc() {
    FileLock lock(root_ / ".lock", true);  // blocks until no put/get/rm is running
    std::unordered_set<std::string> live;
    for (auto& e : fs::directory_iterator(root_ / "objects")) {
        std::vector<std::pair<std::string, uint32_t>> chunks;
        read_manifest(e.path(), &chunks);
        for (auto& c : chunks) live.insert(c.first);
    }
    GcReport r;
    for (auto& d : fs::directory_iterator(root_ / "chunks")) {
        for (auto& c : fs::directory_iterator(d.path())) {
            if (live.count(c.path().filename().string())) { r.chunks_kept++; continue; }
            r.bytes_freed += fs::file_size(c.path());
            fs::remove(c.path());
            r.chunks_removed++;
        }
    }
    for (auto& t : fs::directory_iterator(root_ / "tmp")) fs::remove(t.path());  // leftovers of crashed writers
    return r;
}

}  // namespace ds
