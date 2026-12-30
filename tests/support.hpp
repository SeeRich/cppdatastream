#pragma once

#include <cppdatastream/cppdatastream.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace cppdatastream;
using namespace std::chrono_literals;
using u64 = std::uint64_t;

/// Aborts the test program if a test hangs, so that a deadlock shows up as a failure.
class Within
{
public:
    explicit Within(std::chrono::seconds limit)
        : _thread([this, limit] {
              std::unique_lock lock(_mutex);
              if(!_changed.wait_for(lock, limit, [this] { return _done; })) {
                  std::fprintf(stderr, "still running after %lld s\n", static_cast<long long>(limit.count()));
                  std::abort();
              }
          })
    {}

    ~Within()
    {
        {
            std::lock_guard lock(_mutex);
            _done = true;
        }
        _changed.notify_all();
        _thread.join();
    }

private:
    std::mutex _mutex;
    std::condition_variable _changed;
    bool _done{false};
    std::thread _thread;
};

/// A queue between a stage and the test.
template <typename T>
class Channel
{
public:
    void send(T value)
    {
        {
            std::lock_guard lock(_state->mutex);
            _state->values.push_back(std::move(value));
        }
        _state->changed.notify_all();
    }

    std::optional<T> receive(std::chrono::milliseconds limit = 5s)
    {
        std::unique_lock lock(_state->mutex);
        if(!_state->changed.wait_for(lock, limit, [this] { return !_state->values.empty(); }))
            return std::nullopt;
        T value = std::move(_state->values.front());
        _state->values.pop_front();
        return value;
    }

private:
    struct State
    {
        std::mutex mutex;
        std::condition_variable changed;
        std::deque<T> values;
    };

    std::shared_ptr<State> _state = std::make_shared<State>();
};

/// The numbers from 0 up to `count`, then the end. Without a count, endless.
struct Numbers
{
    using Out = u64;
    u64 count{~u64{0}};
    u64 next{0};

    Flow produce(Output<u64>& out)
    {
        if(next == count)
            return Flow::End;
        out.push(next++);
        return Flow::Continue;
    }
};

struct Collect
{
    using In = u64;
    /// How long it takes per block.
    std::chrono::microseconds delay{0};
    std::vector<u64> seen{};
    int finished{0};

    void process(Block<u64> block)
    {
        if(finished > 0)
            throw std::logic_error("a block after the end");
        if(delay > 0us)
            std::this_thread::sleep_for(delay);
        seen.push_back(*block);
    }

    void finish() { ++finished; }
};

/// Fails the pipeline on a lost, repeated or reordered block.
struct InOrder
{
    using In = u64;
    u64 next{0};
    std::shared_ptr<std::atomic<u64>> count = std::make_shared<std::atomic<u64>>(0);

    void process(Block<u64> block)
    {
        if(*block != next)
            throw std::logic_error("expected " + std::to_string(next) + ", got " + std::to_string(*block));
        count->store(++next, std::memory_order_relaxed);
    }
};

/// Passes blocks on, holding up to `hold` of them back until finish(), or until idle() if it is told to,
/// like a stage with work in flight.
struct Hold
{
    using In = u64;
    using Out = u64;
    std::size_t hold{0};
    bool untilIdle{false};
    std::deque<Block<u64>> held{};
    int finished{0};

    void process(Block<u64> block, Output<u64>& out)
    {
        if(finished > 0)
            throw std::logic_error("a block after the end");
        held.push_back(std::move(block));
        if(held.size() > hold) {
            out.push(std::move(held.front()));
            held.pop_front();
        }
    }

    void idle(Output<u64>& out)
    {
        if(untilIdle)
            release(out);
    }

    void finish(Output<u64>& out)
    {
        ++finished;
        release(out);
    }

private:
    void release(Output<u64>& out)
    {
        for(auto& block : std::exchange(held, {})) out.push(std::move(block));
    }
};

/// Adds a stage with or without a thread of its own.
template <typename S>
Node<S> add(Pipeline& p, const std::string& name, bool isInline, S stage)
{
    return isInline ? p.inlineStage(name, std::move(stage)) : p.stage(name, std::move(stage));
}

inline std::vector<u64> range(u64 first, u64 count)
{
    std::vector<u64> values(count);
    std::iota(values.begin(), values.end(), first);
    return values;
}

/// Waits until something becomes true. False if it does not.
template <typename F>
bool until(F&& condition)
{
    const auto end = std::chrono::steady_clock::now() + 10s;
    while(!condition()) {
        if(std::chrono::steady_clock::now() > end)
            return false;
        std::this_thread::yield();
    }
    return true;
}

/// Waits until the counter moves. False if it does not.
inline bool progress(const std::atomic<u64>& count)
{
    const auto before = count.load(std::memory_order_relaxed);
    return until([&] { return count.load(std::memory_order_relaxed) != before; });
}

/// The name of the stage that made the pipeline fail, or nothing.
inline std::string failedStage(Pipeline& p)
{
    try {
        p.wait();
        return "";
    } catch(const PipelineError& error) {
        return error.stage();
    }
}

/// The reason an edit was refused, if it was.
template <typename F>
std::optional<EditError::Reason> refusal(F&& f)
{
    try {
        f();
        return std::nullopt;
    } catch(const EditError& error) {
        return error.reason();
    }
}
