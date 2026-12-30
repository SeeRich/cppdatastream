#pragma once

#include <atomic>
#include <cstdint>
#include <thread>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    #include <intrin.h>
#endif

namespace cppdatastream::detail {

inline void cpuRelax() noexcept
{
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    _mm_pause();
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield");
#endif
}

/// @brief Lets one thread sleep until others make progress, without lost wakeups.
///
/// Whoever makes the condition true first publishes it and then calls notify(). The waiter
/// announces itself in `_state` and then checks the condition once more before it sleeps. Each
/// side has a sequentially consistent fence between its write and its read, so at least one of them
/// sees the other: either the waiter sees the condition, or the notifier sees the sleeper. That is
/// why sleeping needs no timeout.
class Signal
{
public:
    /// @brief Wakes the waiter if it is asleep. Call it after publishing the change.
    void notify() noexcept
    {
        fence();
        notifyAfterFence();
    }

    /// @brief Like notify(), for a caller that has published several changes and then issued one
    /// fence() for all of them. The fence is most of the cost.
    void notifyAfterFence() noexcept
    {
        if(_state.load(std::memory_order_relaxed) == Asleep)
            wake();
    }

    static void fence() noexcept
    {
#if defined(__GNUC__) && !defined(__clang__)
    #pragma GCC diagnostic push
    #pragma GCC diagnostic ignored "-Wtsan"  // it does not model fences, and finds nothing wrong here
#endif
        std::atomic_thread_fence(std::memory_order_seq_cst);
#if defined(__GNUC__) && !defined(__clang__)
    #pragma GCC diagnostic pop
#endif
    }

    /// @brief Returns once `ready()` is true. Spins briefly first, then sleeps between checks.
    template <typename Ready>
    void waitUntil(Ready&& ready)
    {
        for(int step = 0; step < SpinSteps; ++step) {
            if(ready())
                return;
            if(step < PauseSteps) {
                for(int i = 0; i < (1 << step); ++i) cpuRelax();
            } else {
                std::this_thread::yield();
            }
        }
        while(true) {
            _state.store(Asleep, std::memory_order_relaxed);
            fence();
            if(ready()) {
                _state.store(Awake, std::memory_order_relaxed);
                return;
            }
            _state.wait(Asleep, std::memory_order_acquire);
        }
    }

private:
    void wake() noexcept
    {
        if(_state.exchange(Awake, std::memory_order_acq_rel) == Asleep)
            _state.notify_one();
    }

    static constexpr std::uint32_t Awake = 0;
    static constexpr std::uint32_t Asleep = 1;
    static constexpr int PauseSteps = 7;
    static constexpr int SpinSteps = 11;

    std::atomic<std::uint32_t> _state{Awake};
};

}  // namespace cppdatastream::detail
