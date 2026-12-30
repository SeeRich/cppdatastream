#pragma once

#include "block.hpp"
#include "queue.hpp"

#include <concepts>
#include <cstdint>
#include <exception>
#include <memory>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace cppdatastream {

/// @brief Returned by produce(): call it again, or end the stream.
enum class Flow
{
    Continue,
    End,
};

template <typename T>
class Output;

/// @brief Identifies a source, stage or inlet. Unique within the process.
using NodeId = std::uint64_t;

namespace detail {

template <typename T>
struct Receiver;

/// An edge to a stage on the same thread.
template <typename T>
using InlineLink = std::unique_ptr<Receiver<T>>;

/// An edge whose stream has ended.
struct ClosedLink
{};

template <typename T>
struct Edge
{
    NodeId to{0};
    std::variant<ClosedLink, InlineLink<T>, Tx<T>> link;

    void push(Block<T>&& block);

    /// Ends the stream for what comes after this edge.
    void finish();

    /// Closes a queue. Leaves other links alone.
    void close(End end)
    {
        if(auto* tx = std::get_if<Tx<T>>(&link)) {
            tx->close(end);
            link.template emplace<ClosedLink>();
        }
    }
};

struct OutputAccess;

/// The output of a stage that only consumes.
struct NoOutput
{};

template <typename S>
struct StageTraits
{
    using In = typename S::In;
    using Out = NoOutput;
};

template <typename S>
    requires requires { typename S::Out; }
struct StageTraits<S>
{
    using In = typename S::In;
    using Out = typename S::Out;
};

}  // namespace detail

/// @brief Where a source or stage pushes its blocks. Every connected stage gets each one.
template <typename T>
class Output
{
public:
    Output() = default;
    Output(const Output&) = delete;
    Output& operator=(const Output&) = delete;

    /// @brief Sends a value or a Block downstream. Waits while a queue is full.
    void push(Block<T> block)
    {
        ++_pushed;
        if(_edges.empty() || _failure)
            return;
        try {
            const auto last = _edges.size() - 1;
            if(last > 0) {
                detail::BlockAccess::addRefs(block, last);
                std::size_t handedOut = 0;
                try {
                    for(; handedOut < last;) _edges[handedOut++].push(detail::BlockAccess::adopt(block));
                } catch(...) {
                    for(; handedOut < last; ++handedOut) std::ignore = detail::BlockAccess::adopt(block);
                    throw;
                }
            }
            // The last one gets our handle, so that a single consumer can write without a copy.
            _edges[last].push(std::move(block));
        } catch(...) {
            // An inline stage below failed, not the one that is pushing.
            _failure = std::current_exception();
        }
    }

private:
    friend struct detail::OutputAccess;

    std::vector<detail::Edge<T>> _edges;
    std::uint64_t _pushed{0};
    std::exception_ptr _failure;
};

/// @brief Produces blocks on its own thread.
///
/// - `produce(out)` pushes any number of blocks. It is called until it returns Flow::End. It may block, but for
///   100 ms at most, because stops and edits wait for it.
/// - `finish(out)` or `finish()`, optional, is called once at the end.
template <typename S>
concept Source = std::move_constructible<S> && requires(S& source, Output<typename S::Out>& out) {
    { source.produce(out) } -> std::same_as<Flow>;
};

/// @brief Processes blocks.
///
/// - `process(block, out)` handles one block and pushes any number. Without an `Out` type: `process(block)`.
/// - `finish(out)` or `finish()`, optional, is called once at the end, to push what is left.
/// - `idle(out)` or `idle()`, optional, is called when the stream pauses, to push work in flight. Inline stages
///   below an Inlet do not get this call.
template <typename S>
concept Stage = std::move_constructible<S> &&
                (requires(S& stage, Block<typename S::In> block, Output<typename S::Out>& out) {
                    stage.process(std::move(block), out);
                } || requires(S& stage, Block<typename S::In> block) { stage.process(std::move(block)); });

namespace detail {

template <typename T, typename F>
struct SourceFn
{
    using Out = T;
    F f;

    Flow produce(Output<T>& out) { return f(out); }
};

}  // namespace detail

/// @brief Makes a Source of `T` from a function like produce().
template <typename T, typename F>
    requires std::is_invocable_r_v<Flow, F&, Output<T>&>
detail::SourceFn<T, std::decay_t<F>> source(F&& f)
{
    return {std::forward<F>(f)};
}

namespace detail {

template <typename T>
struct Unwrap
{
    using Type = T;
};

template <typename T>
struct Unwrap<Block<T>>
{
    using Type = T;
};

template <typename T, typename F>
struct Map
{
    using In = T;
    using Out = typename Unwrap<std::decay_t<std::invoke_result_t<F&, Block<T>>>>::Type;
    F f;

    void process(Block<In> block, Output<Out>& out) { out.push(f(std::move(block))); }
};

template <typename T, typename F>
struct Sink
{
    using In = T;
    F f;

    void process(Block<In> block) { f(std::move(block)); }
};

}  // namespace detail

/// @brief Makes a Stage from a function that turns a block into a new value or block.
template <typename T, typename F>
    requires std::invocable<F&, Block<T>>
detail::Map<T, std::decay_t<F>> map(F&& f)
{
    return {std::forward<F>(f)};
}

/// @brief Makes a Stage from a function that only consumes blocks.
template <typename T, typename F>
    requires std::invocable<F&, Block<T>>
detail::Sink<T, std::decay_t<F>> sink(F&& f)
{
    return {std::forward<F>(f)};
}

}  // namespace cppdatastream
