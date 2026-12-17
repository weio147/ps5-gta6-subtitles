#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace gamesub {

/**
 * Lock-free Single-Producer Single-Consumer ring buffer for float PCM samples.
 * Pre-allocated at construction; zero heap allocations on push/pop.
 */
class SpscRingBuffer {
public:
    explicit SpscRingBuffer(size_t min_capacity) {
        size_t cap = 1;
        while (cap < min_capacity) cap <<= 1;
        mask_ = cap - 1;
        buf_.assign(cap, 0.0f);
    }

    size_t capacity() const noexcept { return buf_.size(); }

    void resize(size_t min_capacity) {
        size_t cap = 1;
        while (cap < min_capacity) cap <<= 1;
        mask_ = cap - 1;
        buf_.assign(cap, 0.0f);
        write_idx_.store(0, std::memory_order_relaxed);
        read_idx_.store(0, std::memory_order_relaxed);
    }

    size_t available_read() const noexcept {
        const size_t w = write_idx_.load(std::memory_order_acquire);
        const size_t r = read_idx_.load(std::memory_order_relaxed);
        return w - r;
    }

    size_t available_write() const noexcept {
        const size_t w = write_idx_.load(std::memory_order_relaxed);
        const size_t r = read_idx_.load(std::memory_order_acquire);
        return buf_.size() - (w - r);
    }

    /** Push up to `count` samples; returns number actually written (drops oldest if full? No, returns written). */
    size_t push(const float* data, size_t count) noexcept {
        const size_t w = write_idx_.load(std::memory_order_relaxed);
        const size_t r = read_idx_.load(std::memory_order_acquire);
        const size_t free_space = buf_.size() - (w - r);
        const size_t to_write = count < free_space ? count : free_space;
        if (to_write == 0) return 0;

        const size_t pos = w & mask_;
        const size_t first = buf_.size() - pos;
        if (to_write <= first) {
            std::memcpy(&buf_[pos], data, to_write * sizeof(float));
        } else {
            std::memcpy(&buf_[pos], data, first * sizeof(float));
            std::memcpy(&buf_[0], data + first, (to_write - first) * sizeof(float));
        }
        write_idx_.store(w + to_write, std::memory_order_release);
        return to_write;
    }

    /** Pop up to `count` samples into `dst`; returns number actually read. */
    size_t pop(float* dst, size_t count) noexcept {
        const size_t w = write_idx_.load(std::memory_order_acquire);
        const size_t r = read_idx_.load(std::memory_order_relaxed);
        const size_t avail = w - r;
        const size_t to_read = count < avail ? count : avail;
        if (to_read == 0) return 0;

        const size_t pos = r & mask_;
        const size_t first = buf_.size() - pos;
        if (to_read <= first) {
            std::memcpy(dst, &buf_[pos], to_read * sizeof(float));
        } else {
            std::memcpy(dst, &buf_[pos], first * sizeof(float));
            std::memcpy(dst + first, &buf_[0], (to_read - first) * sizeof(float));
        }
        read_idx_.store(r + to_read, std::memory_order_release);
        return to_read;
    }

    void clear() noexcept {
        const size_t w = write_idx_.load(std::memory_order_acquire);
        read_idx_.store(w, std::memory_order_release);
    }

private:
    std::vector<float> buf_;
    size_t mask_ = 0;
    alignas(64) std::atomic<size_t> write_idx_{0};
    alignas(64) std::atomic<size_t> read_idx_{0};
};

} // namespace gamesub
