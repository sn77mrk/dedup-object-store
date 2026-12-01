#include "chunker.hpp"

#include <algorithm>
#include <array>
#include <stdexcept>
#include <vector>

namespace ds {
namespace {
std::array<uint64_t, 256> make_gear() {
    std::array<uint64_t, 256> g{};
    uint64_t x = 0x9E3779B97F4A7C15ULL;  // splitmix64, fixed seed -> identical chunking everywhere
    for (auto& v : g) {
        x += 0x9E3779B97F4A7C15ULL;
        uint64_t z = x;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        v = z ^ (z >> 31);
    }
    return g;
}
const std::array<uint64_t, 256> GEAR = make_gear();
uint64_t top_bits_mask(int bits) { return bits <= 0 ? 0 : (~0ULL << (64 - bits)); }
int log2_exact(size_t v) { int n = 0; while ((size_t(1) << n) < v) ++n; return n; }
}  // namespace

Chunker::Chunker(ChunkerParams p) : p_(p) {
    if (p_.avg_size == 0 || (p_.avg_size & (p_.avg_size - 1)) != 0) throw std::invalid_argument("avg_size must be a power of two");
    if (!(p_.min_size >= 64 && p_.min_size < p_.avg_size && p_.avg_size < p_.max_size))
        throw std::invalid_argument("need 64 <= min < avg < max");
    int bits = log2_exact(p_.avg_size);
    mask_small_ = top_bits_mask(bits + 2);  // harder to hit -> fewer tiny chunks
    mask_large_ = top_bits_mask(bits - 2);  // easier to hit -> fewer huge chunks
}

size_t Chunker::cut(const uint8_t* d, size_t n) const {
    if (n <= p_.min_size) return n;
    size_t end = std::min(n, p_.max_size);
    size_t normal = std::min(p_.avg_size, end);
    uint64_t fp = 0;
    size_t i = p_.min_size;
    for (; i < normal; ++i) {
        fp = (fp << 1) + GEAR[d[i]];
        if ((fp & mask_small_) == 0) return i + 1;
    }
    for (; i < end; ++i) {
        fp = (fp << 1) + GEAR[d[i]];
        if ((fp & mask_large_) == 0) return i + 1;
    }
    return end;
}

void Chunker::split(std::istream& in, const std::function<void(const uint8_t*, size_t)>& fn) const {
    std::vector<uint8_t> buf(p_.max_size * 4);
    size_t have = 0, pos = 0;
    bool eof = false;
    while (true) {
        if (!eof && have - pos < p_.max_size) {  // refill: move tail to front, read more
            std::copy(buf.begin() + pos, buf.begin() + have, buf.begin());
            have -= pos; pos = 0;
            in.read(reinterpret_cast<char*>(buf.data() + have), std::streamsize(buf.size() - have));
            have += size_t(in.gcount());
            if (in.eof()) eof = true;
            else if (in.fail()) throw std::runtime_error("read error while chunking");
        }
        if (pos == have) break;
        size_t len = cut(buf.data() + pos, have - pos);
        fn(buf.data() + pos, len);
        pos += len;
    }
}

}  // namespace ds
