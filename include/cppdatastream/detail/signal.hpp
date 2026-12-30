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
/// The notifier publishes a change, then looks for a sleeper. The waiter announces its sleep, then looks for the
/// change. Fences in between make sure that at least one sees the other, so no timeout is needed.
class Signal
{
public:
    /// @brief Wakes the waiter if it is asleep. Call it after publishing the change.
    void notify() noexcept
    {
        fence();
        notifyAfterFence();
    }

    /// @brief notify() without the fence, which several changes can share. It is most of the cost.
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

    /// @brief Returns once `ready()` is true. Spins briefly before it sleeps.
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
