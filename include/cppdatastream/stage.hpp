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

/// @brief Returned by a source's produce(): keep going, or end the stream.
enum class Flow
{
    Continue,
    End,
};

/// @brief The output type of a stage that only consumes.
struct NoOutput
{};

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

/// What is left of an edge once its stream has ended.
struct ClosedLink
{};

template <typename T>
struct Edge
{
    NodeId to;
    std::variant<ClosedLink, InlineLink<T>, Tx<T>> link;

    void push(Block<T>&& block);

    /// Ends the stream for whatever comes after this edge.
    void finish();

    /// Ends a queue. Other links are left alone.
    void close(End end)
    {
        if(auto* tx = std::get_if<Tx<T>>(&link)) {
            tx->close(end);
            link.template emplace<ClosedLink>();
        }
    }
};

struct OutputAccess;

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

/// @brief Where a source or stage pushes its blocks. Every connected downstream stage gets each one.
template <typename T>
class Output
{
public:
    Output() = default;
    Output(const Output&) = delete;
    Output& operator=(const Output&) = delete;

    /// @brief Sends a value or a Block downstream. Waits while a downstream queue is full. With
    /// nothing connected the block is discarded.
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
            // The last one gets our handle, so a single consumer can modify the block for free.
            _edges[last].push(std::move(block));
        } catch(...) {
            // A stage running inline below failed. That is not the pushing stage's problem.
            _failure = std::current_exception();
        }
    }

    /// @brief False when nothing is connected, so a stage can skip work nobody will see.
    [[nodiscard]] bool isConnected() const { return !_edges.empty(); }

private:
    friend struct detail::OutputAccess;

    std::vector<detail::Edge<T>> _edges;
    std::uint64_t _pushed{0};
    std::exception_ptr _failure;
};

/// @brief Something that produces blocks on a thread of its own.
///
/// `produce(out)` pushes zero or more blocks and is called in a loop until it returns Flow::End.
/// It may block, for example on a socket, but should return at least every 100 ms or so (use a
/// timeout): stopping and editing the pipeline take effect between calls.
///
/// Optional: `finish(out)` or `finish()` is called once when the stream ends, the pipeline stops or
/// the source is taken out.
template <typename S>
concept Source = std::move_constructible<S> && requires(S& source, Output<typename S::Out>& out) {
    { source.produce(out) } -> std::same_as<Flow>;
};

/// @brief One processing step.
///
/// `process(block, out)` handles one block and pushes zero or more. A stage that only consumes
/// leaves out `Out` and takes just the block.
///
/// Optional are two more public methods, which take the output or nothing. Neither is called after a
/// stage has failed.
/// - `finish(out)` is called once when the stream ends or the stage is taken out of the pipeline,
///   after the last `process`, to push whatever is left.
/// - `idle(out)` is called when there is nothing left to process for now. Stages that hold work in
///   flight (on a GPU, or in a partial batch) push it here, so a pause in the stream does not leave
///   data stuck. More precisely: before the thread goes to sleep, or, for stages that run inline on a
///   source's thread, when `produce` returns without having pushed anything. A stage that runs inline
///   below an Inlet never gets this call, because nobody can tell when the next push will come. Give a
///   stage that needs it a thread of its own.
template <typename S>
concept Stage = std::move_constructible<S> &&
                (requires(S& stage, Block<typename S::In> block, Output<typename S::Out>& out) {
                    stage.process(std::move(block), out);
                } || requires(S& stage, Block<typename S::In> block) { stage.process(std::move(block)); });

template <typename T, typename F>
struct SourceFn
{
    using Out = T;
    F f;

    Flow produce(Output<T>& out) { return f(out); }
};

/// @brief Makes a Source of `T` from a function called like produce().
template <typename T, typename F>
    requires std::is_invocable_r_v<Flow, F&, Output<T>&>
SourceFn<T, std::decay_t<F>> source(F&& f)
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

}  // namespace detail

template <typename T, typename F>
struct Map
{
    using In = T;
    using Out = typename detail::Unwrap<std::decay_t<std::invoke_result_t<F&, Block<T>>>>::Type;
    F f;

    void process(Block<In> block, Output<Out>& out) { out.push(f(std::move(block))); }
};

/// @brief Makes a Stage from a function that turns each `Block<T>` into one new value or block.
template <typename T, typename F>
    requires std::invocable<F&, Block<T>>
Map<T, std::decay_t<F>> map(F&& f)
{
    return {std::forward<F>(f)};
}

template <typename T, typename F>
struct Sink
{
    using In = T;
    F f;

    void process(Block<In> block) { f(std::move(block)); }
};

/// @brief Makes a consuming Stage from a function that takes a `Block<T>`.
template <typename T, typename F>
    requires std::invocable<F&, Block<T>>
Sink<T, std::decay_t<F>> sink(F&& f)
{
    return {std::forward<F>(f)};
}

}  // namespace cppdatastream
