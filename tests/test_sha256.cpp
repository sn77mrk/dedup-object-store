#include <gtest/gtest.h>

#include <string>

#include "sha256.hpp"

using ds::Sha256;

TEST(Sha256, EmptyString) {
    EXPECT_EQ(Sha256::hash_hex("", 0), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
}

TEST(Sha256, Abc) {
    EXPECT_EQ(Sha256::hash_hex("abc", 3), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

TEST(Sha256, TwoBlockMessage) {
    std::string m = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    EXPECT_EQ(Sha256::hash_hex(m.data(), m.size()), "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
}

TEST(Sha256, MillionAs) {
    std::string m(1000000, 'a');
    EXPECT_EQ(Sha256::hash_hex(m.data(), m.size()), "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST(Sha256, StreamingEqualsOneShot) {
    std::string m(100000, 'x');
    for (size_t i = 0; i < m.size(); ++i) m[i] = char('a' + (i * 7) % 26);
    Sha256 s;
    size_t pos = 0, step = 1;
    while (pos < m.size()) {  // feed irregular piece sizes to exercise the internal buffer
        size_t n = std::min(step, m.size() - pos);
        s.update(m.data() + pos, n);
        pos += n; step = step * 3 % 211 + 1;
    }
    EXPECT_EQ(Sha256::hex(s.finish()), Sha256::hash_hex(m.data(), m.size()));
}
