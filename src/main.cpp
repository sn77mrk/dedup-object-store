// dedupstore: command line front end for ds::Store.
#include <fstream>
#include <iostream>
#include <thread>
#include <atomic>
#include <mutex>
#include <cstdlib>

#include "store.hpp"

using namespace ds;
namespace fs = std::filesystem;

static int usage() {
    std::cerr <<
        "usage: dedupstore --root DIR [--fsync] <command>\n"
        "  put KEY FILE|-          store FILE (or stdin) under KEY, print JSON with dedup numbers\n"
        "  put-dir DIR [-j N]      store every file below DIR (key = path relative to DIR), N threads\n"
        "  get KEY FILE|-          write the object to FILE (or stdout)\n"
        "  stat KEY                print TSV: key size sha256 mtime chunks\n"
        "  rm KEY                  remove the object (space is reclaimed by gc)\n"
        "  ls [PREFIX]             list TSV lines: encoded-key size sha256 mtime chunks\n"
        "  stats                   store totals as JSON (logical vs physical bytes)\n"
        "  verify [-j N]           re-hash every chunk with N threads; exit 2 if damage is found\n"
        "  gc                      delete chunks no object refers to\n";
    return 64;
}

static std::string json_str(const std::string& s) {
    std::string o = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += char(c); }
        else if (c < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); o += b; }
        else o += char(c);
    }
    return o + "\"";
}

int main(int argc, char** argv) {
    std::vector<std::string> a(argv + 1, argv + argc);
    fs::path root; StoreOptions opt;
    std::vector<std::string> rest;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i] == "--root" && i + 1 < a.size()) root = a[++i];
        else if (a[i] == "--fsync") opt.fsync = true;
        else rest.push_back(a[i]);
    }
    if (root.empty() || rest.empty()) return usage();
    const std::string cmd = rest[0];
    unsigned jobs = 1;
    for (size_t i = 1; i + 1 < rest.size(); ++i)
        if (rest[i] == "-j") { jobs = unsigned(std::max(1, std::atoi(rest[i + 1].c_str()))); rest.erase(rest.begin() + long(i), rest.begin() + long(i) + 2); break; }

    try {
        Store st(root, opt);
        if (cmd == "put" && rest.size() == 3) {
            PutResult r;
            if (rest[2] == "-") r = st.put(rest[1], std::cin);
            else { std::ifstream f(rest[2], std::ios::binary); if (!f) { std::cerr << "cannot open " << rest[2] << "\n"; return 1; } r = st.put(rest[1], f); }
            std::cout << "{\"logical_bytes\":" << r.logical_bytes << ",\"new_bytes\":" << r.new_bytes << ",\"chunks_total\":" << r.chunks_total
                      << ",\"chunks_new\":" << r.chunks_new << ",\"sha256\":\"" << r.sha256 << "\"}\n";
        } else if (cmd == "put-dir" && rest.size() == 2) {
            fs::path dir = rest[1];
            std::vector<fs::path> files;
            for (auto& e : fs::recursive_directory_iterator(dir)) if (e.is_regular_file()) files.push_back(e.path());
            std::atomic<size_t> next{0};
            std::mutex mu; PutResult total; std::string err;
            auto worker = [&] {
                for (size_t i; (i = next.fetch_add(1)) < files.size();) {
                    try {
                        std::ifstream f(files[i], std::ios::binary);
                        PutResult r = st.put(fs::relative(files[i], dir).generic_string(), f);
                        std::lock_guard<std::mutex> g(mu);
                        total.logical_bytes += r.logical_bytes; total.new_bytes += r.new_bytes;
                        total.chunks_total += r.chunks_total; total.chunks_new += r.chunks_new;
                    } catch (const std::exception& e) { std::lock_guard<std::mutex> g(mu); err = e.what(); }
                }
            };
            std::vector<std::thread> pool;
            for (unsigned t = 1; t < jobs; ++t) pool.emplace_back(worker);
            worker();
            for (auto& t : pool) t.join();
            if (!err.empty()) { std::cerr << "error: " << err << "\n"; return 1; }
            std::cout << "{\"files\":" << files.size() << ",\"logical_bytes\":" << total.logical_bytes << ",\"new_bytes\":" << total.new_bytes
                      << ",\"chunks_total\":" << total.chunks_total << ",\"chunks_new\":" << total.chunks_new << "}\n";
        } else if (cmd == "get" && rest.size() == 3) {
            if (rest[2] == "-") { std::ios::sync_with_stdio(false); st.get(rest[1], std::cout); std::cout.flush(); }
            else { std::ofstream f(rest[2], std::ios::binary | std::ios::trunc); st.get(rest[1], f); }
        } else if (cmd == "stat" && rest.size() == 2) {
            ObjectInfo i = st.stat(rest[1]);
            std::cout << Store::encode_key(i.key) << '\t' << i.size << '\t' << i.sha256 << '\t' << i.mtime << '\t' << i.chunks << '\n';
        } else if (cmd == "rm" && rest.size() == 2) {
            if (!st.remove(rest[1])) { std::cerr << "no such key\n"; return 1; }
        } else if (cmd == "ls" && rest.size() <= 2) {
            for (auto& i : st.list(rest.size() == 2 ? rest[1] : ""))
                std::cout << Store::encode_key(i.key) << '\t' << i.size << '\t' << i.sha256 << '\t' << i.mtime << '\t' << i.chunks << '\n';
        } else if (cmd == "stats" && rest.size() == 1) {
            StoreStats s = st.stats();
            std::cout << "{\"objects\":" << s.objects << ",\"logical_bytes\":" << s.logical_bytes << ",\"chunks\":" << s.chunks
                      << ",\"physical_bytes\":" << s.physical_bytes << ",\"dedup_ratio\":" << s.dedup_ratio() << "}\n";
        } else if (cmd == "verify" && rest.size() == 1) {
            VerifyReport r = st.verify(jobs);
            std::cout << "{\"ok\":" << (r.ok() ? "true" : "false") << ",\"chunks_checked\":" << r.chunks_checked << ",\"manifests_checked\":"
                      << r.manifests_checked << ",\"corrupt_chunks\":[";
            for (size_t i = 0; i < r.corrupt_chunks.size(); ++i) std::cout << (i ? "," : "") << json_str(r.corrupt_chunks[i]);
            std::cout << "],\"missing_chunks\":[";
            for (size_t i = 0; i < r.missing_chunks.size(); ++i) std::cout << (i ? "," : "") << json_str(r.missing_chunks[i]);
            std::cout << "]}\n";
            return r.ok() ? 0 : 2;
        } else if (cmd == "gc" && rest.size() == 1) {
            GcReport r = st.gc();
            std::cout << "{\"chunks_removed\":" << r.chunks_removed << ",\"bytes_freed\":" << r.bytes_freed << ",\"chunks_kept\":" << r.chunks_kept << "}\n";
        } else return usage();
    } catch (const NotFound& e) { std::cerr << "not found: " << e.what() << "\n"; return 3; }
    catch (const Corrupt& e) { std::cerr << "corrupt: " << e.what() << "\n"; return 2; }
    catch (const std::exception& e) { std::cerr << "error: " << e.what() << "\n"; return 1; }
    return 0;
}
