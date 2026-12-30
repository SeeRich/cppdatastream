#pragma once

#include "block.hpp"
#include "detail/signal.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

namespace cppdatastream {

namespace detail {
struct Ring;
}

/// @brief Settings of the queue between two threads. By default it blocks and holds 64 blocks; the maximum is 2^24.
class Queue
{
public:
    Queue() = default;

    /// @brief The upstream waits while `capacity` blocks are queued.
    static Queue blocking(std::size_t capacity) { return {capacity, false}; }

    /// @brief New blocks are dropped and counted while `capacity` are queued. For displays.
    static Queue lossy(std::size_t capacity) { return {capacity, true}; }

private:
    friend class Pipeline;
    friend struct detail::Ring;

    Queue(std::size_t capacity, bool lossy) : _capacity(std::max<std::size_t>(capacity, 1)), _lossy(lossy) {}

    std::size_t _capacity{64};
    bool _lossy{false};
};

namespace detail {

/// Blocks handed over at a time while the stage is fast. Each hand-over costs cache misses.
inline constexpr std::size_t BatchSize = 16;

// Not std::hardware_destructive_interference_size, which may change with compiler flags.
inline constexpr std::size_t CacheLine = 64;

/// @brief Why a queue was closed.
enum class End : std::uint8_t
{
    /// Still open.
    None,
    /// The stream ended.
    Finished,
    /// An edit removed the edge. The stream goes on elsewhere.
    Detached,
};

/// @brief The state of a queue with one producer and one consumer.
///
/// Separate from the blocks, because the view for snapshots keeps it alive.
struct Ring
{
    explicit Ring(Queue queue)
        : capacity(checked(queue._capacity)), lossy(queue._lossy), mask(std::bit_ceil(capacity) - 1)
    {}

    const std::size_t capacity;
    const bool lossy;
    const std::size_t mask;
    std::atomic<End> end{End::None};
    std::atomic<bool> receiverGone{false};

    /// Blocks pushed. Written by the producer only.
    alignas(CacheLine) std::atomic<std::uint64_t> tail{0};
    std::atomic<std::uint64_t> dropped{0};

    /// Blocks taken. Written by the consumer only.
    alignas(CacheLine) std::atomic<std::uint64_t> head{0};

    /// Wakes the producer when there is room.
    alignas(CacheLine) Signal room;

    std::size_t queued() const
    {
        const auto taken = head.load(std::memory_order_relaxed);
        const auto pushed = tail.load(std::memory_order_relaxed);
        return pushed < taken ? 0 : std::min<std::size_t>(pushed - taken, capacity);
    }

private:
    static std::size_t checked(std::size_t capacity)
    {
        constexpr std::size_t Max = std::size_t{1} << 24;
        if(capacity > Max)
            throw std::length_error("a queue holds at most " + std::to_string(Max) + " blocks");
        return capacity;
    }
};

/// @brief The blocks in a Ring. Freed once both ends are gone.
template <typename T>
struct Slot
{
    Block<T> block{BlockAccess::empty<T>()};
};

template <typename T>
using Slots = std::shared_ptr<Slot<T>[]>;

/// @brief The producer's end.
template <typename T>
class Tx
{
public:
    /// `data` wakes the consumer.
    Tx(std::shared_ptr<Ring> ring, Slots<T> slots, std::shared_ptr<Signal> data)
        : _ring(std::move(ring)),
          _slots(std::move(slots)),
          _data(std::move(data)),
          _group(std::min(BatchSize, _ring->capacity))
    {}

    Tx(Tx&&) noexcept = default;

    Tx& operator=(Tx&& other) noexcept
    {
        if(this != &other) {
            close(End::Finished);
            _ring = std::move(other._ring);
            _slots = std::move(other._slots);
            _data = std::move(other._data);
            _group = other._group;
            _tail = other._tail;
            _handedOver = other._handedOver;
            _flushed = other._flushed;
            _head = other._head;
        }
        return *this;
    }

    ~Tx() { close(End::Finished); }

    /// @brief Queues a block. If the queue is full, waits or drops it. The consumer may not notice before flush().
    void push(Block<T>&& block)
    {
        if(_tail - _head >= _ring->capacity && !makeRoom())
            return;
        _slots.get()[_tail & _ring->mask].block = std::move(block);
        if(++_tail - _handedOver < _group)
            return;
        if(_ring->lossy)
            flush();  // a sleeping consumer would miss the blocks that no longer fit
        else
            handOver();
    }

    /// @brief Makes the consumer notice everything pushed so far.
    void flush()
    {
        if(publish())
            _data->notify();
    }

    /// @brief First half of flush(). After `true`, Signal::fence() and wake() must follow. Queues can share the fence.
    bool publish()
    {
        if(_flushed == _tail)
            return false;
        handOver();
        _flushed = _tail;
        return true;
    }

    /// @brief Second half of flush().
    void wake() { _data->notifyAfterFence(); }

    /// @brief Closes the queue. Blocks already in it still arrive.
    void close(End end)
    {
        if(!_ring)
            return;
        handOver();
        _ring->end.store(end, std::memory_order_release);
        _data->notify();
        _ring.reset();
        _slots.reset();
    }

private:
    /// Makes everything pushed so far visible to the consumer.
    void handOver()
    {
        _ring->tail.store(_tail, std::memory_order_release);
        _handedOver = _tail;
    }

    /// Waits for room. False if the block should be discarded.
    bool makeRoom()
    {
        const auto capacity = _ring->capacity;
        const auto hasRoom = [&] {
            _head = _ring->head.load(std::memory_order_acquire);
            return _tail - _head < capacity;
        };
        if(hasRoom())
            return true;
        if(_ring->lossy) {
            flush();
            _ring->dropped.store(_ring->dropped.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
            return false;
        }
        // The consumer may be asleep, unaware of the queued blocks.
        flush();
        const auto gone = [&] { return _ring->receiverGone.load(std::memory_order_acquire); };
        _ring->room.waitUntil([&] { return hasRoom() || gone(); });
        return _tail - _head < capacity;
    }

    std::shared_ptr<Ring> _ring;
    Slots<T> _slots;
    std::shared_ptr<Signal> _data;
    /// Blocks to hand over at a time.
    std::size_t _group;
    std::uint64_t _tail{0};
    std::uint64_t _handedOver{0};
    std::uint64_t _flushed{0};
    /// The consumer's last known position. Looking costs a cache miss.
    std::uint64_t _head{0};
};

/// @brief The consumer's end.
template <typename T>
class Rx
{
public:
    Rx(std::shared_ptr<Ring> ring, Slots<T> slots) : _ring(std::move(ring)), _slots(std::move(slots)) {}

    Rx(Rx&&) noexcept = default;
    Rx& operator=(Rx&&) noexcept = default;

    ~Rx()
    {
        if(_ring) {
            _ring->receiverGone.store(true, std::memory_order_release);
            _ring->room.notify();
        }
    }

    /// @brief Calls `f` with up to `max` blocks. Returns how many there were.
    template <typename F>
    std::size_t drain(std::size_t max, F&& f)
    {
        // Not only when the known blocks run out, or a closed queue might not get empty.
        if(_tail - _head < max)
            _tail = _ring->tail.load(std::memory_order_acquire);
        const auto count = std::min<std::uint64_t>(_tail - _head, max);
        if(count == 0)
            return 0;
        // Also runs when `f` throws.
        struct Release
        {
            Rx& rx;

            ~Release()
            {
                rx._ring->head.store(rx._head, std::memory_order_release);
                rx._ring->room.notify();
            }
        } release{*this};

        for(std::uint64_t i = 0; i < count; ++i) f(std::move(_slots.get()[_head++ & _ring->mask].block));
        return count;
    }

    /// @brief True if nothing more will be added. Blocks may still be queued.
    [[nodiscard]] bool isClosed() const { return _ring->end.load(std::memory_order_acquire) != End::None; }

    /// @brief True if there are blocks to take or an end to handle.
    [[nodiscard]] bool isReady() const { return isClosed() || !isEmpty(); }

    /// @brief Why the queue was closed, once it is empty.
    [[nodiscard]] End ended() const
    {
        // Read before isEmpty(), because it is stored after the last push.
        const auto end = _ring->end.load(std::memory_order_acquire);
        return end != End::None && isEmpty() ? end : End::None;
    }

private:
    [[nodiscard]] bool isEmpty() const { return _ring->tail.load(std::memory_order_acquire) == _head; }

    std::shared_ptr<Ring> _ring;
    Slots<T> _slots;
    std::uint64_t _head{0};
    /// The producer's last known position.
    std::uint64_t _tail{0};
};

}  // namespace detail

}  // namespace cppdatastream
