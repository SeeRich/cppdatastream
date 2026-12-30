#pragma once

#include "signal.hpp"
#include "tree.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace cppdatastream::detail {

class Core;

/// @brief Marks this thread as running stage code of a pipeline. Editing that pipeline from there would
/// wait for itself.
class StageCode
{
public:
    explicit StageCode(const Core& core) : _core(&core), _outer(std::exchange(innermost(), this)) {}

    StageCode(const StageCode&) = delete;
    StageCode& operator=(const StageCode&) = delete;

    ~StageCode() { innermost() = _outer; }

    /// True if this thread is running stage code of this pipeline, maybe by way of another one's.
    static bool of(const Core& core)
    {
        for(const auto* marker = innermost(); marker != nullptr; marker = marker->_outer)
            if(marker->_core == &core)
                return true;
        return false;
    }

private:
    static const StageCode*& innermost()
    {
        thread_local const StageCode* marker = nullptr;
        return marker;
    }

    const Core* _core;
    const StageCode* _outer;
};

/// @brief Runs stage code. Returns what it threw, if anything.
template <typename F>
std::optional<Failure> guarded(const std::string& name, F&& f)
{
    try {
        f();
        return std::nullopt;
    } catch(const Failure& failure) {
        return failure;
    } catch(...) {
        return Failure{name, std::current_exception()};
    }
}

/// @brief State shared by all units of a pipeline.
class Core
{
public:
    /// Tells sources and inlets to end.
    const std::shared_ptr<std::atomic<bool>> stopped = std::make_shared<std::atomic<bool>>(false);

    /// Records that something wait() cares about happened: a unit ended, an edit, a stop.
    void event()
    {
        {
            std::lock_guard lock(_mutex);
            ++_events;
        }
        _changed.notify_all();
    }

    std::uint64_t events()
    {
        std::lock_guard lock(_mutex);
        return _events;
    }

    void waitForEventAfter(std::uint64_t seen)
    {
        std::unique_lock lock(_mutex);
        _changed.wait(lock, [&] { return _events != seen; });
    }

    void stop()
    {
        stopped->store(true, std::memory_order_release);
        event();
    }

    /// Records a failure (the first one is kept) and stops the pipeline.
    void fail(Failure failure)
    {
        {
            std::lock_guard lock(_mutex);
            if(!_failure)
                _failure = std::move(failure);
        }
        stop();
    }

    std::optional<Failure> failure()
    {
        std::lock_guard lock(_mutex);
        return _failure;
    }

    /// Runs stage code on a thread that is not the stage's own.
    template <typename F>
    std::optional<Failure> runHere(const std::string& name, F&& f) const
    {
        const StageCode marker(*this);
        return guarded(name, std::forward<F>(f));
    }

    /// Ends the stream of a body that no thread runs.
    void finish(const std::string& name, Body& body)
    {
        if(auto failure = runHere(name, [&] { body.tree().finish(); }))
            giveUp(body, std::move(*failure));
    }

    /// Ends a body after a failure: runs no more hooks, ends the stream for whatever comes after it, and
    /// drops what is queued for it.
    void giveUp(Body& body, Failure failure)
    {
        fail(std::move(failure));
        const StageCode marker(*this);  // the destructors of blocks are user code, too
        body.tree().close();
        body.dropInputs();
    }

private:
    std::mutex _mutex;
    std::condition_variable _changed;
    std::uint64_t _events{0};
    std::optional<Failure> _failure;
};

enum class State
{
    /// No thread yet.
    New,
    Running,
    /// The stream ended, or the unit was taken out of the pipeline.
    Ended,
};

class Paused;

/// @brief A Body together with the means to run it on a thread and to borrow it back.
///
/// The body sits in the slot whenever its thread is not running it: before the start, after the
/// end, and while an edit has it. That is why building and editing a pipeline are the same code.
class Unit
{
public:
    Unit(NodeId rootId, std::string rootName, std::unique_ptr<Body> body)
        : root(rootId), name(std::move(rootName)), _body(std::move(body))
    {}

    /// The node at the root of the tree. It never changes.
    const NodeId root;
    const std::string name;
    /// The thread of this unit sleeps on this.
    const std::shared_ptr<Signal> signal = std::make_shared<Signal>();

    State state()
    {
        std::lock_guard lock(_mutex);
        return _state;
    }

    void setState(State state)
    {
        std::lock_guard lock(_mutex);
        _state = state;
    }

    /// The thread function.
    void run(Core& core)
    {
        const StageCode marker(core);
        std::unique_ptr<Body> body;
        {
            std::unique_lock lock(_mutex);
            body = resume(lock);
        }
        while(body) {
            if(_pause.load(std::memory_order_relaxed)) {
                std::unique_lock lock(_mutex);
                _body = std::move(body);
                _changed.notify_all();
                body = resume(lock);
                continue;
            }
            auto step = Step::Progress;
            auto failure = guarded(name, [&] { step = body->step(); });
            if(failure) {
                core.giveUp(*body, std::move(*failure));
                step = Step::Ended;
            }
            if(step == Step::Idle) {
                signal->waitUntil([&] { return _pause.load(std::memory_order_acquire) || body->isReady(); });
            } else if(step == Step::Ended) {
                {
                    std::lock_guard lock(_mutex);
                    _body = std::move(body);
                    _state = State::Ended;
                }
                _changed.notify_all();
                core.event();
                return;
            }
        }
    }

    /// Runs `f(body, state)` in place, without taking the body out. For units that no thread runs. Waits
    /// while an edit has the body. Does nothing if the stream has ended.
    template <typename F>
    void withSlot(F&& f)
    {
        std::unique_lock lock(_mutex);
        _changed.wait(lock, [&] { return !_paused; });
        if(_state != State::Ended)
            f(*_body, _state);
    }

private:
    friend class Paused;

    /// Waits until the body is available and takes it. Null if the edit ended this unit.
    std::unique_ptr<Body> resume(std::unique_lock<std::mutex>& lock)
    {
        _changed.wait(lock, [&] { return !_paused; });
        return _state == State::Ended ? nullptr : std::move(_body);
    }

    /// Mirrors `_paused` for a check that costs one relaxed load.
    std::atomic<bool> _pause{false};
    std::mutex _mutex;
    std::condition_variable _changed;
    std::unique_ptr<Body> _body;
    /// Somebody wants the body, or has it.
    bool _paused{false};
    State _state{State::New};
};

/// @brief A body taken out of its Unit. Goes back when this is destroyed.
class Paused
{
public:
    /// Waits for the unit's thread to reach the end of the current batch.
    ///
    /// Callers hold the graph lock, so only one edit asks for a body at a time.
    explicit Paused(std::shared_ptr<Unit> unit) : _unit(std::move(unit))
    {
        std::unique_lock lock(_unit->_mutex);
        _unit->_paused = true;
        if(!_unit->_body) {
            _unit->_pause.store(true, std::memory_order_release);
            _unit->signal->notify();
        }
        _unit->_changed.wait(lock, [&] { return _unit->_body != nullptr; });
        _body = std::move(_unit->_body);
    }

    Paused(Paused&&) noexcept = default;
    Paused& operator=(Paused&&) = delete;

    ~Paused()
    {
        if(!_unit)
            return;
        {
            std::lock_guard lock(_unit->_mutex);
            _unit->_body = std::move(_body);
            _unit->_paused = false;
            _unit->_pause.store(false, std::memory_order_release);
        }
        _unit->_changed.notify_all();
    }

    Body& body() { return *_body; }

    const std::shared_ptr<Unit>& unit() const { return _unit; }

    /// Takes the body for good and ends the unit's thread, if it has one.
    std::unique_ptr<Body> retire()
    {
        _unit->setState(State::Ended);
        return std::move(_body);
    }

private:
    std::shared_ptr<Unit> _unit;
    std::unique_ptr<Body> _body;
};

}  // namespace cppdatastream::detail
