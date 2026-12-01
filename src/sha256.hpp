// Minimal streaming SHA-256 (FIPS 180-4), no external dependencies.
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace ds {

class Sha256 {
public:
    using Digest = std::array<uint8_t, 32>;
    Sha256();
    void update(const void* data, size_t len);
    Digest finish();                       // may be called once
    static std::string hex(const Digest& d);
    static std::string hash_hex(const void* data, size_t len);

private:
    void block(const uint8_t* p);
    uint32_t h_[8];
    uint8_t buf_[64];
    size_t buf_len_ = 0;
    uint64_t total_ = 0;
};

}  // namespace ds
