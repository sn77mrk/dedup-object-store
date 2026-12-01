#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <thread>

#include "store.hpp"

using namespace ds;
namespace fs = std::filesystem;

namespace {
std::string random_bytes(size_t n, unsigned seed) {
    std::mt19937_64 rng(seed);
    std::string s(n, '\0');
    for (auto& c : s) c = char(rng());
    return s;
}

struct TempDir {
    fs::path path;
    TempDir() {
        static std::atomic<int> n{0};
        path = fs::temp_directory_path() / ("dedup-test-" + std::to_string(::getpid()) + "-" + std::to_string(n++));
        fs::remove_all(path);
        fs::create_directories(path);
    }
    ~TempDir() { std::error_code ec; fs::remove_all(path, ec); }
};

PutResult put(Store& s, const std::string& key, const std::string& data) {
    std::istringstream in(data);
    return s.put(key, in);
}
std::string get(const Store& s, const std::string& key) {
    std::ostringstream out;
    s.get(key, out);
    return out.str();
}
fs::path any_chunk(const fs::path& root) {
    for (auto& d : fs::directory_iterator(root / "chunks"))
        for (auto& c : fs::directory_iterator(d.path())) return c.path();
    return {};
}
}  // namespace

TEST(Store, PutGetRoundTrip) {
    TempDir t; Store s(t.path);
    std::string data = random_bytes(1'500'000, 1);
    auto r = put(s, "photos/a.bin", data);
    EXPECT_EQ(r.logical_bytes, data.size());
    EXPECT_EQ(r.chunks_new, r.chunks_total);
    EXPECT_EQ(get(s, "photos/a.bin"), data);
}

TEST(Store, EmptyObject) {
    TempDir t; Store s(t.path);
    put(s, "empty", "");
    EXPECT_EQ(get(s, "empty"), "");
    EXPECT_EQ(s.stat("empty").size, 0u);
}

TEST(Store, SecondIdenticalObjectStoresNoNewBytes) {
    TempDir t; Store s(t.path);
    std::string data = random_bytes(2'000'000, 2);
    put(s, "one", data);
    auto r = put(s, "two", data);
    EXPECT_EQ(r.new_bytes, 0u);
    EXPECT_EQ(r.chunks_new, 0u);
    auto st = s.stats();
    EXPECT_EQ(st.objects, 2u);
    EXPECT_NEAR(st.dedup_ratio(), 2.0, 0.001);
}

TEST(Store, ShiftedCopyDeduplicatesAcrossInsertion) {
    TempDir t; Store s(t.path);
    std::string data = random_bytes(3'000'000, 3);
    put(s, "orig", data);
    auto r = put(s, "shifted", "a few bytes in front" + data);
    EXPECT_LT(r.new_bytes, data.size() / 20);  // < 5% of the data is new
    EXPECT_EQ(get(s, "shifted"), "a few bytes in front" + data);
}

TEST(Store, OverwriteReplacesContent) {
    TempDir t; Store s(t.path);
    put(s, "k", "first version");
    put(s, "k", "second");
    EXPECT_EQ(get(s, "k"), "second");
    EXPECT_EQ(s.list().size(), 1u);
}

TEST(Store, MissingKeyThrowsNotFound) {
    TempDir t; Store s(t.path);
    std::ostringstream out;
    EXPECT_THROW(s.get("nope", out), NotFound);
    EXPECT_THROW(s.stat("nope"), NotFound);
    EXPECT_FALSE(s.remove("nope"));
}

TEST(Store, ListFiltersByPrefixAndSorts) {
    TempDir t; Store s(t.path);
    for (auto k : {"logs/b", "logs/a", "img/x", "logs/c"}) put(s, k, k);
    auto l = s.list("logs/");
    ASSERT_EQ(l.size(), 3u);
    EXPECT_EQ(l[0].key, "logs/a");
    EXPECT_EQ(l[2].key, "logs/c");
}

TEST(Store, KeysWithSpecialCharactersRoundTrip) {
    TempDir t; Store s(t.path);
    std::string key = "dir/with space/ünï\ncode\t%.txt";
    EXPECT_EQ(Store::decode_key(Store::encode_key(key)), key);
    put(s, key, "x");
    ASSERT_EQ(s.list().size(), 1u);
    EXPECT_EQ(s.list()[0].key, key);
    EXPECT_EQ(get(s, key), "x");
}

TEST(Store, RemoveThenGcFreesOnlyUnsharedChunks) {
    TempDir t; Store s(t.path);
    std::string shared = random_bytes(1'000'000, 4), only_a = random_bytes(500'000, 5);
    put(s, "a", shared + only_a);
    put(s, "b", shared);
    uint64_t before = s.stats().physical_bytes;
    EXPECT_TRUE(s.remove("a"));
    EXPECT_EQ(s.stats().physical_bytes, before);          // remove alone frees nothing
    auto g = s.gc();
    EXPECT_GT(g.chunks_removed, 0u);
    EXPECT_GT(g.bytes_freed, 400'000u);
    EXPECT_EQ(get(s, "b"), shared);                       // shared chunks survived
    EXPECT_TRUE(s.verify().ok());
}

TEST(Store, VerifyDetectsCorruptedChunk) {
    TempDir t; Store s(t.path);
    put(s, "a", random_bytes(300'000, 6));
    EXPECT_TRUE(s.verify(2).ok());
    fs::path c = any_chunk(t.path);
    {
        std::fstream f(c, std::ios::in | std::ios::out | std::ios::binary);
        char b; f.read(&b, 1); f.seekp(0); b ^= 0x01; f.write(&b, 1);   // flip one bit
    }
    auto rep = s.verify(4);
    EXPECT_FALSE(rep.ok());
    ASSERT_EQ(rep.corrupt_chunks.size(), 1u);
    EXPECT_EQ(rep.corrupt_chunks[0], c.filename().string());
}

TEST(Store, GetRefusesCorruptedData) {
    TempDir t; Store s(t.path);
    put(s, "a", random_bytes(100'000, 7));
    fs::path c = any_chunk(t.path);
    { std::ofstream f(c, std::ios::binary | std::ios::trunc); f << "garbage"; }
    std::ostringstream out;
    EXPECT_THROW(s.get("a", out), Corrupt);
}

TEST(Store, VerifyReportsMissingChunk) {
    TempDir t; Store s(t.path);
    put(s, "a", random_bytes(100'000, 8));
    fs::remove(any_chunk(t.path));
    auto rep = s.verify();
    EXPECT_FALSE(rep.ok());
    EXPECT_FALSE(rep.missing_chunks.empty());
}

TEST(Store, ConcurrentPutsOfOverlappingDataStayConsistent) {
    TempDir t; Store s(t.path);
    std::string base = random_bytes(2'000'000, 9);
    std::vector<std::thread> threads;
    for (int i = 0; i < 8; ++i)
        threads.emplace_back([&, i] { put(s, "obj" + std::to_string(i), base + "tail" + std::to_string(i)); });
    for (auto& th : threads) th.join();
    for (int i = 0; i < 8; ++i) EXPECT_EQ(get(s, "obj" + std::to_string(i)), base + "tail" + std::to_string(i));
    EXPECT_TRUE(s.verify(4).ok());
    EXPECT_GT(s.stats().dedup_ratio(), 6.0);   // 8 near-identical objects stored about once
}

TEST(Store, GcIsSafeWhileWritersRun) {
    TempDir t; Store s(t.path);
    std::atomic<bool> stop{false};
    std::thread writer([&] {
        for (int i = 0; i < 40; ++i) put(s, "w" + std::to_string(i), random_bytes(200'000, 100 + unsigned(i)));
        stop = true;
    });
    while (!stop) {  // exclusive lock makes gc wait for in-flight puts instead of deleting their new chunks
        s.gc();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    writer.join();
    for (int i = 0; i < 40; ++i) EXPECT_EQ(get(s, "w" + std::to_string(i)), random_bytes(200'000, 100 + unsigned(i)));
}

TEST(Store, NoTempFilesLeftBehind) {
    TempDir t; Store s(t.path);
    put(s, "a", random_bytes(100'000, 10));
    EXPECT_TRUE(fs::is_empty(t.path / "tmp"));
}
