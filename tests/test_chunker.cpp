#include <gtest/gtest.h>

#include <random>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "chunker.hpp"
#include "sha256.hpp"

using namespace ds;

namespace {
std::string random_bytes(size_t n, unsigned seed) {
    std::mt19937_64 rng(seed);
    std::string s(n, '\0');
    for (auto& c : s) c = char(rng());
    return s;
}
std::vector<std::string> split_all(const Chunker& c, const std::string& data) {
    std::istringstream in(data);
    std::vector<std::string> out;
    c.split(in, [&](const uint8_t* p, size_t n) { out.emplace_back(reinterpret_cast<const char*>(p), n); });
    return out;
}
}  // namespace

TEST(Chunker, ChunksReassembleToTheInput) {
    Chunker c;
    std::string data = random_bytes(3 * 1000 * 1000 + 17, 1);
    std::string joined;
    for (auto& ch : split_all(c, data)) joined += ch;
    EXPECT_EQ(joined, data);
}

TEST(Chunker, SizesRespectMinAndMax) {
    ChunkerParams p;
    Chunker c(p);
    auto chunks = split_all(c, random_bytes(4 * 1000 * 1000, 2));
    for (size_t i = 0; i < chunks.size(); ++i) {
        EXPECT_LE(chunks[i].size(), p.max_size);
        if (i + 1 < chunks.size()) { EXPECT_GE(chunks[i].size(), p.min_size); }  // only the last chunk may be short
    }
}

TEST(Chunker, AverageSizeIsNearTarget) {
    Chunker c;
    std::string data = random_bytes(16 * 1000 * 1000, 3);
    auto chunks = split_all(c, data);
    double avg = double(data.size()) / double(chunks.size());
    EXPECT_GT(avg, 4 * 1024);
    EXPECT_LT(avg, 16 * 1024);
}

TEST(Chunker, DeterministicAcrossRuns) {
    Chunker c1, c2;
    std::string data = random_bytes(1000000, 4);
    EXPECT_EQ(split_all(c1, data), split_all(c2, data));
}

TEST(Chunker, EmptyAndTinyInputs) {
    Chunker c;
    EXPECT_TRUE(split_all(c, "").empty());
    auto one = split_all(c, "hello");
    ASSERT_EQ(one.size(), 1u);
    EXPECT_EQ(one[0], "hello");
}

TEST(Chunker, InsertionAtFrontKeepsMostChunks) {
    // The whole point of content-defined chunking: a fixed-size chunker would share ~0% here.
    Chunker c;
    std::string a = random_bytes(4 * 1000 * 1000, 5);
    std::string b = "INSERTED-PREFIX-OF-SOME-BYTES" + a;
    auto hashes = [&](const std::string& d) {
        std::set<std::string> s;
        for (auto& ch : split_all(c, d)) s.insert(Sha256::hash_hex(ch.data(), ch.size()));
        return s;
    };
    auto ha = hashes(a), hb = hashes(b);
    size_t shared = 0;
    for (auto& h : ha) shared += hb.count(h);
    EXPECT_GT(double(shared) / double(ha.size()), 0.95);
}

TEST(Chunker, RejectsInvalidParameters) {
    ChunkerParams p; p.avg_size = 3000;
    EXPECT_THROW(Chunker{p}, std::invalid_argument);
    ChunkerParams q; q.min_size = 16 * 1024;  // min >= avg
    EXPECT_THROW(Chunker{q}, std::invalid_argument);
}
