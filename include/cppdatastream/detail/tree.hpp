#pragma once

#include "../stage.hpp"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <exception>
#include <memory>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

/// The nodes that run on one thread: a source or threaded stage plus the inline stages below it.
///
/// The tree owns its nodes, so a block passes from a stage to an inline stage by a virtual call:
/// no lock and no lookup. Edits reach into a paused tree by NodeId. They get untyped pointers back
/// and cast them to the type in the handle, which is the type the node was created with.

namespace cppdatastream::detail {

/// A stage that takes longer than this per block hands on each result at once.
inline constexpr std::chrono::microseconds Slow{1};

/// @brief A stage that threw.
struct Failure
{
    std::string stage;
    std::exception_ptr cause;
};

/// @brief Counters of one node, readable from any thread.
struct Counters
{
    std::atomic<std::uint64_t> received{0};
    std::atomic<std::uint64_t> pushed{0};
};

struct Body;

/// @brief Type-independent access to a node and everything inline below it.
struct Tree
{
    virtual ~Tree() = default;
    /// The object (the source or stage itself) of the node with this id, or null.
    virtual void* object(NodeId id) = 0;
    /// The Output of the node with this id, or null.
    virtual void* output(NodeId id) = 0;
    /// Makes downstream threads notice everything pushed so far.
    virtual void flush() = 0;
    /// Runs the idle() hooks.
    virtual void idle() = 0;
    /// Runs the root's own finish() hook, unless it is done. The stream goes on for what comes after.
    virtual void finishOwn() = 0;
    /// Ends the stream here and for whatever comes after.
    virtual void finish() = 0;
    /// Ends every outgoing queue. No hook runs, now or later.
    virtual void close() = 0;
    /// True once the stream of the root has ended.
    virtual bool isDone() const = 0;
};

/// @brief A Tree whose root takes blocks of `T`.
template <typename T>
struct Receiver : Tree
{
    virtual void receive(Block<T>&& block) = 0;
    /// Makes this inline stage, which `self` owns, the root of a tree of its own.
    virtual std::unique_ptr<Body> intoBody(std::unique_ptr<Receiver<T>> self) = 0;
};

template <typename T>
void Edge<T>::push(Block<T>&& block)
{
    if(auto* tx = std::get_if<Tx<T>>(&link))
        tx->push(std::move(block));
    else if(auto* node = std::get_if<InlineLink<T>>(&link))
        (*node)->receive(std::move(block));
}

template <typename T>
void Edge<T>::finish()
{
    if(auto* node = std::get_if<InlineLink<T>>(&link))
        (*node)->finish();
    else
        close(End::Finished);
}

struct OutputAccess
{
    template <typename T>
    static std::vector<Edge<T>>& edges(Output<T>& out)
    {
        return out._edges;
    }

    template <typename T>
    static std::uint64_t pushed(const Output<T>& out)
    {
        return out._pushed;
    }

    template <typename T>
    static std::exception_ptr takeFailure(Output<T>& out)
    {
        return std::exchange(out._failure, nullptr);
    }

    template <typename T>
    static bool failed(const Output<T>& out)
    {
        return out._failure != nullptr;
    }
};

template <typename S>
concept HasFinish = std::is_member_function_pointer_v<decltype(&S::finish)>;

template <typename S>
concept HasIdle = std::is_member_function_pointer_v<decltype(&S::idle)>;

/// @brief One source, stage or inlet. `Base` is Tree or Receiver<In>.
template <typename Base, typename Object, typename Out>
class TreeNode : public Base
{
public:
    TreeNode(NodeId id, std::string name, Object object, std::shared_ptr<Counters> counters)
        : _object(std::move(object)), _id(id), _name(std::move(name)), _counters(std::move(counters))
    {}

    void* object(NodeId id) override
    {
        return id == _id ? &_object : searchInline([id](Tree& node) { return node.object(id); });
    }

    void* output(NodeId id) override
    {
        return id == _id ? &_out : searchInline([id](Tree& node) { return node.output(id); });
    }

    void flush() override
    {
        _counters->received.store(_received, std::memory_order_relaxed);
        _counters->pushed.store(OutputAccess::pushed(_out), std::memory_order_relaxed);
        bool news = false;
        for(auto& edge : edges()) {
            if(auto* tx = std::get_if<Tx<Out>>(&edge.link))
                news |= tx->publish();
            else if(auto* node = std::get_if<InlineLink<Out>>(&edge.link))
                (*node)->flush();
        }
        if(news) {
            // One for all queues, because it costs more than the rest of this function.
            Signal::fence();
            for(auto& edge : edges())
                if(auto* tx = std::get_if<Tx<Out>>(&edge.link))
                    tx->wake();
        }
    }

    void idle() override
    {
        if(!_done) {
            if constexpr(requires { _object.idle(_out); })
                hook([&] { _object.idle(_out); });
            else if constexpr(requires { _object.idle(); })
                hook([&] { _object.idle(); });
            else
                static_assert(!HasIdle<Object>, "idle() has to take nothing or an Output<Out>&");
        }
        forEachInline([](Tree& node) { node.idle(); });
    }

    void finishOwn() override
    {
        if(!std::exchange(_done, true)) {
            if constexpr(requires { _object.finish(_out); })
                hook([&] { _object.finish(_out); });
            else if constexpr(requires { _object.finish(); })
                hook([&] { _object.finish(); });
            else
                static_assert(!HasFinish<Object>, "finish() has to take nothing or an Output<Out>&");
        }
        flush();
    }

    void finish() override
    {
        finishOwn();
        for(auto& edge : edges()) edge.finish();
    }

    void close() override
    {
        _done = true;
        flush();
        for(auto& edge : edges()) {
            if(auto* node = std::get_if<InlineLink<Out>>(&edge.link))
                (*node)->close();
            else
                edge.close(End::Finished);
        }
    }

    bool isDone() const override { return _done; }

    std::vector<Edge<Out>>& edges() { return OutputAccess::edges(_out); }

    Object& object() { return _object; }

protected:
    /// Runs a hook. Turns whatever it throws, and failures of inline stages below, into a Failure.
    template <typename F>
    auto hook(F&& f)
    {
        try {
            if constexpr(std::is_void_v<decltype(f())>) {
                f();
                rethrowInlineFailure();
            } else {
                auto result = f();
                rethrowInlineFailure();
                return result;
            }
        } catch(const Failure&) {
            throw;  // from an inline stage, which has put its own name on it
        } catch(...) {
            throw Failure{_name, std::current_exception()};
        }
    }

    void rethrowInlineFailure()
    {
        if(OutputAccess::failed(_out)) [[unlikely]]
            std::rethrow_exception(OutputAccess::takeFailure(_out));
    }

    template <typename F>
    void forEachInline(F&& f)
    {
        for(auto& edge : edges())
            if(auto* node = std::get_if<InlineLink<Out>>(&edge.link))
                f(**node);
    }

    template <typename F>
    void* searchInline(F&& f)
    {
        void* found = nullptr;
        forEachInline([&](Tree& node) {
            if(!found)
                found = f(node);
        });
        return found;
    }

    Object _object;
    Output<Out> _out;
    std::uint64_t _received{0};
    /// finish() has run, or something failed. No hook is called any more, wherever edits move this node.
    bool _done{false};

private:
    NodeId _id;
    std::string _name;
    std::shared_ptr<Counters> _counters;
};

/// What a call to Body::step() achieved.
enum class Step
{
    /// It did something; call it again.
    Progress,
    /// There is nothing to do until isReady().
    Idle,
    /// The stream ended and every hook has run.
    Ended,
};

/// @brief Everything one thread owns: a tree and, for stages, its input queues.
struct Body
{
    virtual ~Body() = default;
    virtual Tree& tree() = 0;
    /// Does one batch of work.
    virtual Step step() = 0;
    /// True if step() has something to do.
    virtual bool isReady() const = 0;
    /// Discards what is queued for this body.
    virtual void dropInputs() {}

    /// Adds an input queue: moves from an Rx of this stage's input type.
    virtual void addInput(void* /*rx*/) { assert(false && "only stages have inputs"); }

    /// Says that nobody will connect another input: the stage ends when those it has are empty.
    virtual void end() { assert(false && "only stages have inputs"); }

    /// Gives up the tree of a stage: a Receiver of its input type that the caller must delete.
    virtual void* releaseReceiver()
    {
        assert(false && "only stages run inline");
        return nullptr;
    }
};

template <typename S>
class SourceNode final : public TreeNode<Tree, S, typename S::Out>
{
    static_assert(!HasIdle<S>, "only stages have idle(): a source can do in produce() what it likes");

public:
    using TreeNode<Tree, S, typename S::Out>::TreeNode;

    Flow produce()
    {
        return this->hook([&] { return this->_object.produce(this->_out); });
    }

    std::uint64_t pushed() const { return OutputAccess::pushed(this->_out); }
};

template <typename S>
struct SourceBody final : Body
{
    SourceBody(NodeId id,
               std::string name,
               S source,
               std::shared_ptr<Counters> counters,
               std::shared_ptr<std::atomic<bool>> stopFlag)
        : node(id, std::move(name), std::move(source), std::move(counters)), stop(std::move(stopFlag))
    {}

    Tree& tree() override { return node; }

    Step step() override
    {
        const auto pushed = node.pushed();
        if(!stop->load(std::memory_order_relaxed) && node.produce() == Flow::Continue) {
            if(node.pushed() == pushed)
                node.idle();  // a pause in the stream
            node.flush();
            return Step::Progress;
        }
        node.finish();
        return Step::Ended;
    }

    bool isReady() const override { return true; }

    SourceNode<S> node;
    std::shared_ptr<std::atomic<bool>> stop;
};

template <typename S>
class StageNode final : public TreeNode<Receiver<typename S::In>, S, typename StageTraits<S>::Out>
{
public:
    using In = typename S::In;
    using TreeNode<Receiver<In>, S, typename StageTraits<S>::Out>::TreeNode;

    void receive(Block<In>&& block) override
    {
        if(this->_done)
            return;  // its stream has ended, or it has failed
        ++this->_received;
        this->hook([&] {
            if constexpr(requires { this->_object.process(std::move(block), this->_out); })
                this->_object.process(std::move(block), this->_out);
            else
                this->_object.process(std::move(block));
        });
    }

    std::unique_ptr<Body> intoBody(std::unique_ptr<Receiver<In>> self) override;
};

template <typename S>
class StageBody final : public Body
{
public:
    using In = typename S::In;

    explicit StageBody(std::unique_ptr<StageNode<S>> root) : node(std::move(root)) {}

    Tree& tree() override { return *node; }

    Step step() override
    {
        const auto receive = [this](Block<In> block) { node->receive(std::move(block)); };
        const auto start = std::chrono::steady_clock::now();
        std::size_t taken = 0;
        // Ended inputs first, one after the other, oldest first: after an edit, what was sent before
        // it comes before what is sent after it, even if that takes another way.
        for(auto& input : _inputs)
            if(taken == 0 && input.isClosed())
                taken = input.drain(_batch, receive);
        if(taken == 0) {
            ++_turn;
            for(std::size_t i = 0; i < _inputs.size(); ++i)
                taken += _inputs[(_turn + i) % _inputs.size()].drain(_batch, receive);
        }
        if(taken > 0) {
            node->flush();
            const bool slow = std::chrono::steady_clock::now() - start > Slow * taken;
            _batch = slow ? 1 : BatchSize;
            return Step::Progress;
        }
        std::erase_if(_inputs, [this](const Rx<In>& input) {
            const auto end = input.ended();
            _finished |= end == End::Finished;
            return end != End::None;
        });
        if(_inputs.empty() && _finished) {
            node->finish();
            return Step::Ended;
        }
        node->idle();
        node->flush();
        return Step::Idle;
    }

    bool isReady() const override
    {
        return std::any_of(_inputs.begin(), _inputs.end(), [](const Rx<In>& input) { return input.isReady(); });
    }

    void dropInputs() override { _inputs.clear(); }

    void addInput(void* rx) override { _inputs.push_back(std::move(*static_cast<Rx<In>*>(rx))); }

    void end() override { _finished = true; }

    void* releaseReceiver() override { return static_cast<Receiver<In>*>(node.release()); }

    /// @brief Processes everything that is queued and drops the inputs, which have all been closed.
    void drain()
    {
        for(auto& input : std::exchange(_inputs, {}))
            input.drain(static_cast<std::size_t>(-1), [this](Block<In> block) { node->receive(std::move(block)); });
    }

    std::unique_ptr<StageNode<S>> node;

private:
    /// Oldest first.
    std::vector<Rx<In>> _inputs;
    /// The input whose turn it is.
    std::size_t _turn{0};
    /// Blocks to take from an input before the next one gets its turn and results are handed on.
    std::size_t _batch{BatchSize};
    /// This stage ends with its last input, because the stream of an input has ended (rather than
    /// having been disconnected) or because there will be no more inputs.
    bool _finished{false};
};

template <typename S>
std::unique_ptr<Body> StageNode<S>::intoBody(std::unique_ptr<Receiver<In>> self)
{
    assert(self.get() == this);
    std::ignore = self.release();
    return std::make_unique<StageBody<S>>(std::unique_ptr<StageNode<S>>(this));
}

struct InletObject
{};

/// @brief The body behind an Inlet. No thread runs it: pushes run on the caller's.
template <typename T>
struct InletBody final : Body
{
    struct Node final : TreeNode<Tree, InletObject, T>
    {
        using TreeNode<Tree, InletObject, T>::TreeNode;

        void push(Block<T> block)
        {
            this->hook([&] { this->_out.push(std::move(block)); });
        }
    };

    InletBody(NodeId id, std::string name, std::shared_ptr<Counters> counters)
        : node(id, std::move(name), InletObject{}, std::move(counters))
    {}

    void push(Block<T> block)
    {
        node.push(std::move(block));
        node.flush();
    }

    Tree& tree() override { return node; }

    Step step() override { return Step::Idle; }

    bool isReady() const override { return false; }

    Node node;
};

}  // namespace cppdatastream::detail
