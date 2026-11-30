#include "fh6/ring_buffer.hpp"

#include <algorithm>
#include <bit>
#include <cstring>

namespace fh6 {

std::size_t RingBuffer::round_pow2(std::size_t n) noexcept {
    if (n < 4096) n = 4096;
    return std::bit_ceil(n);
}

RingBuffer::RingBuffer(std::size_t capacity_bytes)
    : data_{std::make_unique<std::byte[]>(round_pow2(capacity_bytes))},
      capacity_{round_pow2(capacity_bytes)}, mask_{capacity_ - 1} {}

std::size_t RingBuffer::readable() const noexcept {
    if (hold_.load(std::memory_order_acquire)) return 0;
    return write_pos_.load(std::memory_order_acquire) - read_pos_.load(std::memory_order_acquire);
}

std::size_t RingBuffer::writable() const noexcept {
    return capacity_ -
           (write_pos_.load(std::memory_order_acquire) - read_pos_.load(std::memory_order_acquire));
}

std::size_t RingBuffer::write(const void* src, std::size_t n) noexcept {
    if (!src || n == 0) return 0;
    const auto w     = write_pos_.load(std::memory_order_relaxed);
    const auto r     = read_pos_.load(std::memory_order_acquire);
    const auto space = capacity_ - (w - r);
    if (space < n) return 0;

    const auto off  = w & mask_;
    const auto tail = std::min(n, capacity_ - off);
    std::memcpy(data_.get() + off, src, tail);
    if (tail < n) std::memcpy(data_.get(), static_cast<const std::byte*>(src) + tail, n - tail);

    write_pos_.store(w + n, std::memory_order_release);
    return n;
}

std::size_t RingBuffer::read(void* dst, std::size_t n) noexcept {
    if (!dst || n == 0) return 0;
    if (hold_.load(std::memory_order_acquire)) return 0;

    const auto r     = read_pos_.load(std::memory_order_relaxed);
    const auto w     = write_pos_.load(std::memory_order_acquire);
    const auto avail = w - r;
    if (avail == 0) return 0;
    if (n > avail) n = avail;

    const auto off  = r & mask_;
    const auto tail = std::min(n, capacity_ - off);
    std::memcpy(dst, data_.get() + off, tail);
    if (tail < n) std::memcpy(static_cast<std::byte*>(dst) + tail, data_.get(), n - tail);

    // CAS instead of a plain store: drain() may have advanced read_pos_ from
    // another thread while we were copying, and a blind store would move the
    // cursor backwards and replay discarded audio. If drain() won, the bytes
    // just copied are at most one chunk of stale audio; they still play, but
    // the cursor stays where drain() put it.
    auto expected = r;
    read_pos_.compare_exchange_strong(expected, r + n, std::memory_order_acq_rel,
                                      std::memory_order_acquire);
    return n;
}

void RingBuffer::drain() noexcept {
    // Forward-only: the consumer may already be past the write position loaded
    // here (it can consume anything published before this call returns).
    const auto w = write_pos_.load(std::memory_order_acquire);
    auto r       = read_pos_.load(std::memory_order_acquire);
    while (r < w && !read_pos_.compare_exchange_weak(r, w, std::memory_order_acq_rel,
                                                     std::memory_order_acquire)) {
    }
}

} // namespace fh6
