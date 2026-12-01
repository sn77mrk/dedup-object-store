// Content-defined chunking (FastCDC-style, gear hash with normalised cut points).
// Cut points depend on the content, not on absolute offsets, so inserting bytes at
// the start of a file only changes the chunks around the edit -> deduplication survives shifts.
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <istream>

namespace ds {

struct ChunkerParams {
    size_t min_size = 2 * 1024;
    size_t avg_size = 8 * 1024;   // must be a power of two
    size_t max_size = 64 * 1024;
};

class Chunker {
public:
    explicit Chunker(ChunkerParams p = {});
    // Length of the next chunk at the start of [data, data+n). Returns n if the data is short.
    size_t cut(const uint8_t* data, size_t n) const;
    // Streams `in` and calls `fn(chunk_ptr, chunk_len)` for every chunk, in order.
    void split(std::istream& in, const std::function<void(const uint8_t*, size_t)>& fn) const;
    const ChunkerParams& params() const { return p_; }

private:
    ChunkerParams p_;
    uint64_t mask_small_, mask_large_;  // stricter mask before avg_size, looser after
};

}  // namespace ds
