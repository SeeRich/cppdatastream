#pragma once

#include "detail/tree.hpp"
#include "detail/unit.hpp"
#include "queue.hpp"
#include "stage.hpp"

#include <algorithm>
#include <atomic>
#include <concepts>
#include <cstdint>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(__linux__) || defined(__APPLE__)
    #include <pthread.h>
#endif

namespace cppdatastream {

class Pipeline;

/// @brief Handle to a stage in a Pipeline. Cheap to copy.
template <typename S>
class Node
{
public:
    using Object = S;
    using In = typename S::In;
    using Out = typename detail::StageTraits<S>::Out;

    /// @brief Identifies the node in a Snapshot.
    [[nodiscard]] NodeId id() const noexcept { return _id; }

private:
    friend class Pipeline;

    explicit Node(NodeId id) : _id(id) {}

    NodeId _id;
};

/// @brief Handle to a source in a Pipeline. Cheap to copy.
template <typename S>
class SourceNode
{
public:
    using Object = S;
    using Out = typename S::Out;

    /// @brief Identifies the node in a Snapshot.
    [[nodiscard]] NodeId id() const noexcept { return _id; }

private:
    friend class Pipeline;

    explicit SourceNode(NodeId id) : _id(id) {}

    NodeId _id;
};

/// @brief Lets application threads push blocks into a pipeline. Destroying it ends its stream.
template <typename T>
class Inlet
{
public:
    using Out = T;

    Inlet(Inlet&&) noexcept = default;

    /// Ends the stream of the inlet that is overwritten.
    Inlet& operator=(Inlet&& other) noexcept
    {
        if(this != &other) {
            finish();
            _id = other._id;
            _unit = std::move(other._unit);
            _core = std::move(other._core);
        }
        return *this;
    }

    ~Inlet() { finish(); }

    /// @brief Identifies the node in a Snapshot.
    [[nodiscard]] NodeId id() const noexcept { return _id; }

    /// @brief Sends a value or a Block. Returns false once the pipeline has stopped or the inlet has ended.
    ///
    /// Waits while a queue is full. Nothing empties the queues before start().
    [[nodiscard]] bool push(Block<T> block)
    {
        if(!_unit || _core->stopped->load(std::memory_order_acquire))
            return false;
        bool pushed = false;
        _unit->withSlot([&](detail::Body& body, detail::State& state) {
            auto& inlet = static_cast<detail::InletBody<T>&>(body);
            auto failure = _core->runHere(_unit->name, [&] { inlet.push(std::move(block)); });
            pushed = !failure;
            if(failure) {
                _core->giveUp(body, std::move(*failure));
                state = detail::State::Ended;
            }
        });
        if(!pushed)
            _core->event();
        return pushed;
    }

    /// @brief Ends the stream.
    void finish()
    {
        if(_unit)
            finish(*_unit, *_core);
    }

private:
    friend class Pipeline;

    Inlet(std::shared_ptr<detail::Unit> unit, std::shared_ptr<detail::Core> core)
        : _id(unit->root), _unit(std::move(unit)), _core(std::move(core))
    {}

    static void finish(detail::Unit& unit, detail::Core& core);

    NodeId _id;
    std::shared_ptr<detail::Unit> _unit;
    std::shared_ptr<detail::Core> _core;
};

/// @brief Thrown when an edit is refused. The graph is unchanged.
class EditError : public std::logic_error
{
public:
    enum class Reason
    {
        /// Removed, or part of another pipeline.
        UnknownNode,
        /// They are connected already, or would be twice.
        AlreadyConnected,
        /// There is no such connection.
        NotConnected,
        /// It would close a loop.
        Cycle,
        /// An inline stage can have only one upstream.
        InlineFanIn,
        /// The new stage already has connections.
        NotFresh,
        /// The neighbours have different types. Use replace() or disconnect().
        TypeMismatch,
        /// The stream of the node has ended.
        Ended,
        /// Stage code cannot edit or wait for its own pipeline.
        CalledFromStage,
    };

    [[nodiscard]] Reason reason() const noexcept { return _reason; }

private:
    friend class Pipeline;

    EditError(Reason reason, const std::string& message) : std::logic_error(message), _reason(reason) {}

    Reason _reason;
};

/// @brief Thrown by Pipeline::wait() when a source or stage threw.
class PipelineError : public std::runtime_error
{
public:
    /// @brief The name of the stage that failed.
    [[nodiscard]] const std::string& stage() const noexcept { return _stage; }

    /// @brief What it threw.
    [[nodiscard]] const std::exception_ptr& cause() const noexcept { return _cause; }

private:
    friend class Pipeline;

    explicit PipelineError(const detail::Failure& failure)
        : std::runtime_error("stage '" + failure.stage + "' failed: " + describe(failure.cause)),
          _stage(failure.stage),
          _cause(failure.cause)
    {}

    static std::string describe(const std::exception_ptr& cause)
    {
        try {
            std::rethrow_exception(cause);
        } catch(const std::exception& e) {
            return e.what();
        } catch(...) {
            return "unknown exception";
        }
    }

    std::string _stage;
    std::exception_ptr _cause;
};

/// @brief The state of a queue in a Snapshot.
struct QueueInfo
{
    /// Blocks waiting or being processed.
    std::size_t queued{0};
    /// The most it can hold.
    std::size_t capacity{0};
    /// Whether it drops blocks when it is full.
    bool lossy{false};
    /// Blocks dropped so far.
    std::uint64_t dropped{0};
};

/// @brief One connection in a Snapshot.
struct EdgeInfo
{
    /// The downstream stage.
    NodeId to{0};
    /// Empty if the downstream stage runs inline.
    std::optional<QueueInfo> queue;
};

/// @brief One source, stage or inlet in a Snapshot.
struct NodeInfo
{
    /// Same as id() of its handle.
    NodeId id{0};
    /// The name it was added with.
    std::string name;
    /// The node whose thread it runs on. Itself, unless it runs inline.
    NodeId thread{0};
    /// Blocks received so far.
    std::uint64_t blocksIn{0};
    /// Blocks pushed so far.
    std::uint64_t blocksOut{0};
    /// Where its blocks go.
    std::vector<EdgeInfo> edges;
};

/// @brief The graph at one moment. `<<` prints it.
struct Snapshot
{
    /// In the order they were added.
    std::vector<NodeInfo> nodes;

    /// @brief Finds a node by its id. Null if it is not in the graph.
    [[nodiscard]] const NodeInfo* node(NodeId id) const
    {
        const auto found =
            std::find_if(nodes.begin(), nodes.end(), [id](const NodeInfo& node) { return node.id == id; });
        return found == nodes.end() ? nullptr : &*found;
    }

    friend std::ostream& operator<<(std::ostream& os, const Snapshot& snapshot)
    {
        for(const auto& node : snapshot.nodes) {
            os << node.name << ": in " << node.blocksIn << " out " << node.blocksOut;
            if(node.thread != node.id)
                os << " (inline on " << snapshot.node(node.thread)->name << ")";
            os << '\n';
            for(const auto& edge : node.edges) {
                os << "  -> " << snapshot.node(edge.to)->name;
                if(edge.queue) {
                    os << " [" << edge.queue->queued << '/' << edge.queue->capacity << ']';
                    if(edge.queue->dropped > 0)
                        os << " dropped " << edge.queue->dropped;
                }
                os << '\n';
            }
        }
        return os;
    }
};

/// @brief A graph of sources and stages, and the threads that run it.
///
/// Any thread can edit it while it runs, except its own stage code. Edits take effect between two blocks and
/// never lose, duplicate or reorder any. Destroying it stops it and waits for its threads.
class Pipeline
{
public:
    Pipeline() = default;
    Pipeline(const Pipeline&) = delete;
    Pipeline& operator=(const Pipeline&) = delete;

    ~Pipeline()
    {
        stop();
        if(!detail::StageCode::of(*_core)) {
            join();
            return;
        }
        for(auto& thread : _threads) thread.handle.detach();
    }

    /// @brief Adds a source with its own thread. In a running pipeline it starts when it is connected.
    template <typename S>
    SourceNode<S> source(std::string name, S source)
    {
        static_assert(Source<S>, "not a Source: it needs `using Out = ...;` and `Flow produce(Output<Out>&)`");
        const auto id = nextId();
        auto counters = std::make_shared<detail::Counters>();
        auto body = std::make_unique<detail::SourceBody<S>>(id, name, std::move(source), counters, _core->stopped);
        add(id, std::move(name), Kind::Source, std::move(body), std::move(counters));
        return SourceNode<S>(id);
    }

    /// @brief Adds a stage with its own thread. It can have several upstreams.
    template <typename S>
    Node<S> stage(std::string name, S stage)
    {
        return addStage(std::move(name), std::move(stage), Kind::Stage);
    }

    /// @brief Adds a stage that its upstream calls directly, without a thread or queue. It can have one upstream.
    template <typename S>
    Node<S> inlineStage(std::string name, S stage)
    {
        return addStage(std::move(name), std::move(stage), Kind::Inline);
    }

    /// @brief Adds an entry point for blocks from application threads. Connect it like a source.
    template <typename T>
    [[nodiscard]] Inlet<T> inlet(std::string name)
    {
        const auto id = nextId();
        auto counters = std::make_shared<detail::Counters>();
        auto body = std::make_unique<detail::InletBody<T>>(id, name, counters);
        return Inlet<T>(add(id, std::move(name), Kind::Inlet, std::move(body), std::move(counters)), _core);
    }

    /// @brief Sends the blocks of `from` to `to`, too. The queue is ignored if `to` runs inline.
    template <typename From, typename To>
        requires std::same_as<typename From::Out, typename To::In>
    void connect(const From& from, const To& to, Queue queue = {})
    {
        Edit edit(*this);
        check(from.id());
        check(to.id());
        if(connected(from.id(), to.id()))
            refuse(Reason::AlreadyConnected, quote(from.id()) + " and " + quote(to.id()) + " are already connected");
        if(reaches(to.id(), from.id()))
            refuse(Reason::Cycle, "connecting " + quote(from.id()) + " to " + quote(to.id()) + " would close a loop");
        if(entry(to.id()).kind == Kind::Inline && !upstreams(to.id()).empty())
            refuseInlineFanIn(to.id());
        {
            auto upstream = pause(from.id());
            auto target = pause(to.id());
            attach<typename From::Out>(upstream, from.id(), entry(from.id()).edges.size(), to.id(), target, queue);
        }
        // A source added while the pipeline runs starts now, when its blocks have somewhere to go.
        const auto unit = entry(from.id()).unit;
        if(_started && unit->state() == State::New && entry(unit->root).kind == Kind::Source)
            spawn(unit);
    }

    /// @brief Removes a connection. Blocks already queued still arrive.
    template <typename From, typename To>
        requires std::same_as<typename From::Out, typename To::In>
    void disconnect(const From& from, const To& to)
    {
        Edit edit(*this);
        checkConnected(from.id(), to.id());
        auto upstream = pauseEnded(from.id());
        release(takeEdge<typename From::Out>(upstream, from.id(), to.id()).edge);
    }

    /// @brief Puts an unconnected stage between two connected nodes. Keeps the settings of the queue.
    template <typename From, typename S, typename To>
        requires std::same_as<typename From::Out, typename Node<S>::In> &&
                 std::same_as<typename From::Out, typename Node<S>::Out> &&
                 std::same_as<typename From::Out, typename To::In>
    void insert(const From& from, const Node<S>& stage, const To& to)
    {
        using T = typename From::Out;
        Edit edit(*this);
        checkConnected(from.id(), to.id());
        checkFresh(stage.id());
        auto upstream = pause(from.id());
        auto target = pause(stage.id());
        auto taken = takeEdge<T>(upstream, from.id(), to.id());
        const auto queue = taken.entry.options();
        splice<T>(target, stage.id(), 0, single(std::move(taken.edge)), {std::move(taken.entry)});
        attach<T>(upstream, from.id(), taken.index, stage.id(), target, queue);
    }

    /// @brief Takes a stage out, connects its neighbours to each other, and returns it.
    ///
    /// Before that, the calling thread lets it process what is queued for it.
    template <typename S>
    S remove(const Node<S>& stage)
    {
        using In = typename Node<S>::In;
        const auto id = stage.id();
        Edit edit(*this);
        check(id);
        const auto from = upstreams(id);
        if(!from.empty())
            checkBridge(from, id, std::is_same_v<In, typename Node<S>::Out>);
        auto paused = pauseAll(from);
        auto extracted = extract<S>(paused, pauseBehind(from, id), id);
        if(extracted.gaps.empty()) {
            for(auto& edge : extracted.edges) release(std::move(edge));
        } else if constexpr(std::is_same_v<In, typename Node<S>::Out>) {
            bridge(paused, extracted.gaps, std::move(extracted.edges), std::move(extracted.entries));
        }
        // Last, because a move constructor may throw.
        return std::move(*extracted.stage);
    }

    /// @brief Takes a source out and returns it. The stages behind it wait for a new upstream.
    template <typename S>
    S remove(const SourceNode<S>& source)
    {
        Edit edit(*this);
        const auto body = extractFirst<typename S::Out>(source.id());
        return std::move(*static_cast<S*>(body->tree().object(source.id())));
    }

    /// @brief Takes an inlet out, like a source. It accepts no more blocks.
    template <typename T>
    void remove(const Inlet<T>& inlet)
    {
        Edit edit(*this);
        extractFirst<T>(inlet.id());
    }

    /// @brief Puts an unconnected stage in the place of `old`. Otherwise like remove().
    template <typename A, typename B>
        requires std::same_as<typename Node<A>::In, typename Node<B>::In> &&
                 std::same_as<typename Node<A>::Out, typename Node<B>::Out>
    A replace(const Node<A>& old, const Node<B>& next)
    {
        Edit edit(*this);
        check(old.id());
        checkFresh(next.id());
        if(old.id() == next.id())
            refuse(Reason::NotFresh, "a stage cannot replace itself");
        const auto from = upstreams(old.id());
        if(from.size() > 1 && entry(next.id()).kind == Kind::Inline)
            refuseInlineFanIn(next.id());

        auto target = pause(next.id());
        auto paused = pauseAll(from);
        auto own = pauseBehind(from, old.id());
        if(entry(old.id()).unit->state() == State::Ended)
            refuseEnded(old.id());
        auto extracted = extract<A>(paused, std::move(own), old.id());
        splice<typename Node<A>::Out>(target, next.id(), 0, std::move(extracted.edges), std::move(extracted.entries));
        for(const auto& gap : extracted.gaps)
            attach<typename Node<A>::In>(find(paused, gap.from), gap.from, gap.index, next.id(), target, gap.queue);
        return std::move(*extracted.stage);
    }

    /// @brief Calls `f` with a source or stage between two blocks, to read or change its state. Works at any time.
    template <typename N, typename F>
    auto with(const N& node, F&& f)
    {
        const auto lock = lockGraph();
        check(node.id());
        auto paused = pauseEnded(node.id());
        auto& object = *static_cast<typename N::Object*>(paused.body().tree().object(node.id()));
        const detail::StageCode marker(*_core);
        return std::invoke(std::forward<F>(f), object);
    }

    /// @brief Starts all threads. A pipeline runs only once.
    void start()
    {
        const auto lock = lockGraph();
        if(std::exchange(_started, true))
            return;
        for(const auto& [id, entry] : _nodes)
            if(entry.kind == Kind::Source || entry.kind == Kind::Stage)
                spawn(entry.unit);
    }

    /// @brief Asks all sources to stop, and returns at once. Blocks in the pipeline are still processed.
    void stop() { _core->stop(); }

    /// @brief Waits until every stream has ended. Throws PipelineError if a stage threw.
    void wait()
    {
        if(detail::StageCode::of(*_core))
            refuse(Reason::CalledFromStage, "stage code cannot wait for its pipeline");
        join();
        if(const auto failure = _core->failure())
            throw PipelineError(*failure);
    }

    /// @brief The graph with its current counters. Never waits, and stage code can call it.
    [[nodiscard]] Snapshot snapshot() const
    {
        std::lock_guard lock(_viewMutex);
        Snapshot snapshot;
        for(const auto& [id, entry] : _view) {
            NodeInfo node;
            node.id = id;
            node.name = entry.name;
            node.thread = entry.unit->root;
            node.blocksIn = entry.counters->received.load(std::memory_order_relaxed);
            node.blocksOut = entry.counters->pushed.load(std::memory_order_relaxed);
            for(const auto& edge : entry.edges) {
                std::optional<QueueInfo> queue;
                if(edge.queue)
                    queue = QueueInfo{edge.queue->queued(),
                                      edge.queue->capacity,
                                      edge.queue->lossy,
                                      edge.queue->dropped.load(std::memory_order_relaxed)};
                node.edges.push_back({edge.to, queue});
            }
            snapshot.nodes.push_back(std::move(node));
        }
        return snapshot;
    }

private:
    using Paused = detail::Paused;
    using Reason = EditError::Reason;
    using State = detail::State;
    using Unit = detail::Unit;

    template <typename T>
    friend class Inlet;

    enum class Kind
    {
        Source,
        Inlet,
        /// Has its own thread.
        Stage,
        /// Runs on the thread of its upstream.
        Inline,
    };

    struct EdgeEntry
    {
        NodeId to{0};
        /// Null if the downstream stage runs inline.
        std::shared_ptr<detail::Ring> queue;

        /// The settings of the queue, or the default if there is none.
        Queue options() const { return queue ? Queue(queue->capacity, queue->lossy) : Queue(); }
    };

    struct Entry
    {
        std::string name;
        Kind kind{Kind::Source};
        /// Has this node in its tree.
        std::shared_ptr<Unit> unit;
        std::shared_ptr<detail::Counters> counters;
        /// In the same order as the node's own edges.
        std::vector<EdgeEntry> edges;
    };

    struct Thread
    {
        std::shared_ptr<Unit> unit;
        std::thread handle;
    };

    /// Locks the graph for an edit. Then updates the view and wakes wait(), which may be done now.
    class Edit
    {
    public:
        explicit Edit(Pipeline& pipeline) : _pipeline(pipeline), _lock(pipeline.lockGraph()) {}

        Edit(const Edit&) = delete;
        Edit& operator=(const Edit&) = delete;

        ~Edit()
        {
            auto nodes = _pipeline._nodes;
            {
                std::lock_guard view(_pipeline._viewMutex);
                _pipeline._view.swap(nodes);
            }
            _lock.unlock();
            _pipeline._core->event();
        }

    private:
        Pipeline& _pipeline;
        std::unique_lock<std::mutex> _lock;
    };

    template <typename T>
    struct TakenEdge
    {
        std::size_t index{0};
        detail::Edge<T> edge;
        EdgeEntry entry;
    };

    /// Where an edge was taken out, to put another in its place.
    struct Gap
    {
        NodeId from{0};
        std::size_t index{0};
        Queue queue;
    };

    /// A stage taken out of the graph.
    template <typename S>
    struct Extracted
    {
        std::unique_ptr<detail::Body> body;
        /// Points into the body.
        S* stage{nullptr};
        std::vector<detail::Edge<typename Node<S>::Out>> edges;
        std::vector<EdgeEntry> entries;
        std::vector<Gap> gaps;
    };

    [[noreturn]] static void refuse(Reason reason, const std::string& message) { throw EditError(reason, message); }

    [[noreturn]] void refuseInlineFanIn(NodeId id) const
    {
        refuse(Reason::InlineFanIn, quote(id) + " runs inline and can have only one upstream");
    }

    [[noreturn]] void refuseEnded(NodeId id) const
    {
        refuse(Reason::Ended, "the stream of " + quote(id) + " has already ended");
    }

    static NodeId nextId()
    {
        static std::atomic<NodeId> next{1};
        return next.fetch_add(1, std::memory_order_relaxed);
    }

    std::unique_lock<std::mutex> lockGraph()
    {
        if(detail::StageCode::of(*_core))
            refuse(Reason::CalledFromStage, "stage code cannot edit its pipeline");
        return std::unique_lock(_mutex);
    }

    template <typename S>
    Node<S> addStage(std::string name, S stage, Kind kind)
    {
        static_assert(Stage<S>,
                      "not a Stage: it needs `using In = ...;` and `process(Block<In>)`, or also "
                      "`using Out = ...;` and `process(Block<In>, Output<Out>&)`");
        const auto id = nextId();
        auto counters = std::make_shared<detail::Counters>();
        auto node = std::make_unique<detail::StageNode<S>>(id, name, std::move(stage), counters);
        auto body = std::make_unique<detail::StageBody<S>>(std::move(node));
        add(id, std::move(name), kind, std::move(body), std::move(counters));
        return Node<S>(id);
    }

    std::shared_ptr<Unit> add(NodeId id,
                              std::string name,
                              Kind kind,
                              std::unique_ptr<detail::Body> body,
                              std::shared_ptr<detail::Counters> counters)
    {
        Edit edit(*this);
        auto unit = std::make_shared<Unit>(id, name, std::move(body));
        if(kind == Kind::Inlet)
            unit->setState(State::Running);
        _nodes.emplace(id, Entry{std::move(name), kind, unit, std::move(counters), {}});
        if(_started && kind == Kind::Stage)
            spawn(unit);
        return unit;
    }

    Entry& entry(NodeId id) { return _nodes.at(id); }

    const Entry& entry(NodeId id) const { return _nodes.at(id); }

    std::string quote(NodeId id) const { return "'" + entry(id).name + "'"; }

    void check(NodeId id) const
    {
        if(!_nodes.contains(id))
            refuse(Reason::UnknownNode, "the node is not part of this pipeline");
    }

    bool connected(NodeId from, NodeId to) const
    {
        const auto& edges = entry(from).edges;
        return std::any_of(edges.begin(), edges.end(), [to](const EdgeEntry& edge) { return edge.to == to; });
    }

    void checkConnected(NodeId from, NodeId to) const
    {
        check(from);
        check(to);
        if(!connected(from, to))
            refuse(Reason::NotConnected, quote(from) + " and " + quote(to) + " are not connected");
    }

    void checkFresh(NodeId id) const
    {
        check(id);
        if(!entry(id).edges.empty() || !upstreams(id).empty())
            refuse(Reason::NotFresh, quote(id) + " already has connections");
    }

    /// Refuses if the upstreams of a stage cannot be connected to its downstreams.
    void checkBridge(const std::vector<NodeId>& from, NodeId id, bool sameType) const
    {
        for(const auto& edge : entry(id).edges) {
            if(!sameType)
                refuse(Reason::TypeMismatch, "removing " + quote(id) + " would connect neighbours of different types");
            if(from.size() > 1 && !edge.queue)
                refuseInlineFanIn(edge.to);
            for(const auto upstream : from)
                if(connected(upstream, edge.to))
                    refuse(Reason::AlreadyConnected,
                           quote(upstream) + " and " + quote(edge.to) + " are already connected");
        }
    }

    std::vector<NodeId> upstreams(NodeId id) const
    {
        std::vector<NodeId> found;
        for(const auto& [from, entry] : _nodes)
            if(connected(from, id))
                found.push_back(from);
        return found;
    }

    bool reaches(NodeId from, NodeId to) const
    {
        std::set<NodeId> seen;
        std::vector<NodeId> next{from};
        while(!next.empty()) {
            const auto id = next.back();
            next.pop_back();
            if(id == to)
                return true;
            if(seen.insert(id).second)
                for(const auto& edge : entry(id).edges) next.push_back(edge.to);
        }
        return false;
    }

    /// Pauses the unit of a node. Refuses if its stream has ended.
    Paused pause(NodeId id)
    {
        auto paused = pauseEnded(id);
        if(paused.unit()->state() == State::Ended)
            refuseEnded(id);
        return paused;
    }

    /// Like pause(), but accepts a stream that has ended.
    Paused pauseEnded(NodeId id) { return Paused(entry(id).unit); }

    /// Pauses the units of these nodes, upstream first: a unit cannot finish its batch if a paused one below it
    /// has a full queue.
    std::vector<Paused> pauseAll(const std::vector<NodeId>& ids)
    {
        std::vector<NodeId> roots;
        for(const auto id : ids) roots.push_back(entry(id).unit->root);
        std::sort(roots.begin(), roots.end());
        roots.erase(std::unique(roots.begin(), roots.end()), roots.end());
        std::vector<Paused> paused;
        while(!roots.empty()) {
            const auto first = std::find_if(roots.begin(), roots.end(), [&](NodeId root) {
                return std::none_of(
                    roots.begin(), roots.end(), [&](NodeId other) { return other != root && reaches(other, root); });
            });
            paused.push_back(pauseEnded(*first));
            roots.erase(first);
        }
        return paused;
    }

    /// Pauses a stage after its upstreams. Nothing if it is inline, and so paused with them.
    std::optional<Paused> pauseBehind(const std::vector<NodeId>& upstreams, NodeId id)
    {
        if(entry(id).kind == Kind::Inline && !upstreams.empty())
            return std::nullopt;
        return pauseEnded(id);
    }

    /// The paused unit of a node.
    Paused& find(std::vector<Paused>& paused, NodeId id)
    {
        const auto& unit = entry(id).unit;
        return *std::find_if(paused.begin(), paused.end(), [&](const Paused& p) { return p.unit() == unit; });
    }

    void spawn(const std::shared_ptr<Unit>& unit)
    {
        // Join the threads of removed stages, to free their stacks.
        for(auto thread = _threads.begin(); thread != _threads.end();) {
            if(thread->unit->state() == State::Ended) {
                thread->handle.join();
                thread = _threads.erase(thread);
            } else {
                ++thread;
            }
        }
        unit->setState(State::Running);
        try {
            std::thread thread([unit, core = _core] {
#if defined(__linux__)
                pthread_setname_np(pthread_self(), unit->name.substr(0, 15).c_str());
#elif defined(__APPLE__)
                pthread_setname_np(unit->name.c_str());
#endif
                unit->run(*core);
            });
            _threads.push_back({unit, std::move(thread)});
        } catch(const std::system_error& error) {
            const auto cause = std::runtime_error(std::string("its thread did not start: ") + error.what());
            unit->withSlot([&](detail::Body& body, State& state) {
                _core->giveUp(body, {unit->name, std::make_exception_ptr(cause)});
                state = State::Ended;
            });
            _core->event();
        }
    }

    template <typename T>
    static std::vector<detail::Edge<T>>& edgesOf(detail::Body& body, NodeId id)
    {
        return detail::OutputAccess::edges(*static_cast<Output<T>*>(body.tree().output(id)));
    }

    template <typename T>
    static std::vector<detail::Edge<T>> single(detail::Edge<T> edge)
    {
        std::vector<detail::Edge<T>> edges;
        edges.push_back(std::move(edge));
        return edges;
    }

    /// Moves a node and the inline stages below it to `unit`.
    void rehost(NodeId id, const std::shared_ptr<Unit>& unit)
    {
        entry(id).unit = unit;
        for(const auto& edge : entry(id).edges)
            if(!edge.queue)
                rehost(edge.to, unit);
    }

    /// Inserts existing edges into those of `from`, which is paused.
    template <typename T>
    void splice(Paused& upstream,
                NodeId from,
                std::size_t index,
                std::vector<detail::Edge<T>> edges,
                std::vector<EdgeEntry> entries)
    {
        for(const auto& edge : entries)
            if(!edge.queue)
                rehost(edge.to, upstream.unit());
        const auto at = static_cast<std::ptrdiff_t>(index);
        auto& to = edgesOf<T>(upstream.body(), from);
        to.insert(to.begin() + at, std::make_move_iterator(edges.begin()), std::make_move_iterator(edges.end()));
        auto& toEntries = entry(from).edges;
        toEntries.insert(toEntries.begin() + at, entries.begin(), entries.end());
        if(upstream.unit()->state() == State::Ended)
            _core->finish(upstream.unit()->name, upstream.body());  // its thread is gone
    }

    /// Connects two paused nodes. `index` is the position among the edges of `from`.
    template <typename T>
    void attach(Paused& upstream, NodeId from, std::size_t index, NodeId to, Paused& target, Queue options)
    {
        detail::Edge<T> edge{to, detail::ClosedLink{}};
        EdgeEntry edgeEntry{to, nullptr};
        if(entry(to).kind == Kind::Inline) {
            auto body = target.retire();
            edge.link = detail::InlineLink<T>(static_cast<detail::Receiver<T>*>(body->releaseReceiver()));
        } else {
            edgeEntry.queue = std::make_shared<detail::Ring>(options);
            const detail::Slots<T> slots(new detail::Slot<T>[edgeEntry.queue->mask + 1]);
            detail::Rx<T> rx(edgeEntry.queue, slots);
            if(target.unit()->state() != State::Ended)
                target.body().addInput(&rx);
            // Otherwise `rx` closes here, and what is sent gets discarded.
            edge.link = detail::Tx<T>(edgeEntry.queue, slots, target.unit()->signal);
        }
        splice<T>(upstream, from, index, single(std::move(edge)), {std::move(edgeEntry)});
    }

    /// Takes the edge to `to` out of `from`, which is paused.
    template <typename T>
    TakenEdge<T> takeEdge(Paused& upstream, NodeId from, NodeId to)
    {
        auto& entries = entry(from).edges;
        const auto found =
            std::find_if(entries.begin(), entries.end(), [to](const EdgeEntry& edge) { return edge.to == to; });
        const auto index = found - entries.begin();
        // Both lists have the same order.
        auto& edges = edgesOf<T>(upstream.body(), from);
        TakenEdge<T> taken{static_cast<std::size_t>(index), std::move(edges[static_cast<std::size_t>(index)]), *found};
        edges.erase(edges.begin() + index);
        entries.erase(found);
        return taken;
    }

    /// Lets go of an edge: closes its queue, or gives its inline stage a unit of its own.
    template <typename T>
    void release(detail::Edge<T> edge)
    {
        edge.close(detail::End::Detached);
        if(auto* link = std::get_if<detail::InlineLink<T>>(&edge.link)) {
            auto& node = **link;
            const bool done = node.isDone();
            const auto unit = std::make_shared<Unit>(edge.to, entry(edge.to).name, node.intoBody(std::move(*link)));
            if(done)
                unit->setState(State::Ended);
            rehost(edge.to, unit);
        }
    }

    /// Takes a stage out of the graph after it has processed its queues. It is paused first, or it would take
    /// the loss of its inputs for the end of the stream.
    template <typename S>
    Extracted<S> extract(std::vector<Paused>& paused, std::optional<Paused> own, NodeId id)
    {
        using In = typename Node<S>::In;
        std::vector<Gap> gaps;
        std::unique_ptr<detail::Body> body;
        if(own)
            body = own->retire();
        own.reset();
        for(const auto from : upstreams(id)) {
            auto taken = takeEdge<In>(find(paused, from), from, id);
            gaps.push_back({from, taken.index, taken.entry.options()});
            taken.edge.close(detail::End::Detached);
            if(auto* link = std::get_if<detail::InlineLink<In>>(&taken.edge.link)) {
                auto& node = **link;
                body = node.intoBody(std::move(*link));
            }
        }
        auto& stageBody = static_cast<detail::StageBody<S>&>(*body);
        auto failure = _core->runHere(entry(id).name, [&] {
            stageBody.drain();
            stageBody.node->finishOwn();
        });
        if(failure)
            _core->giveUp(stageBody, std::move(*failure));
        auto entries = std::move(entry(id).edges);
        _nodes.erase(id);
        auto& node = *stageBody.node;
        return {std::move(body), &node.object(), std::move(node.edges()), std::move(entries), std::move(gaps)};
    }

    /// Takes a source or an inlet out of the graph.
    template <typename Out>
    std::unique_ptr<detail::Body> extractFirst(NodeId id)
    {
        check(id);
        auto body = pauseEnded(id).retire();
        if(auto failure = _core->runHere(entry(id).name, [&] { body->tree().finishOwn(); }))
            _core->giveUp(*body, std::move(*failure));
        for(auto& edge : std::exchange(edgesOf<Out>(*body, id), {})) release(std::move(edge));
        _nodes.erase(id);
        return body;
    }

    /// Connects the neighbours of a removed stage.
    template <typename T>
    void bridge(std::vector<Paused>& paused,
                const std::vector<Gap>& gaps,
                std::vector<detail::Edge<T>> edges,
                std::vector<EdgeEntry> entries)
    {
        const bool lossy = std::any_of(gaps.begin(), gaps.end(), [](const Gap& gap) { return gap.queue._lossy; });
        for(std::size_t i = 0; i < edges.size(); ++i) {
            const auto to = entries[i].to;
            const auto queue = entries[i].options();
            if(gaps.size() == 1 && (!entries[i].queue || queue._lossy || !lossy)) {
                const auto& gap = gaps.front();
                splice<T>(find(paused, gap.from),
                          gap.from,
                          gap.index + i,
                          single(std::move(edges[i])),
                          {std::move(entries[i])});
                continue;
            }
            // Upstreams cannot share a queue, and a queue cannot become lossy, so make new ones. The old one
            // closes while the downstream is paused, so it is emptied first.
            auto target = pauseEnded(to);
            for(const auto& gap : gaps)
                attach<T>(find(paused, gap.from),
                          gap.from,
                          gap.index + i,
                          to,
                          target,
                          Queue(queue._capacity, queue._lossy || gap.queue._lossy));
            release(std::move(edges[i]));
        }
    }

    void join()
    {
        while(true) {
            const auto seen = _core->events();
            std::vector<Thread> threads;
            if(settle(threads)) {
                for(auto& thread : threads) thread.handle.join();
                return;
            }
            _core->waitForEventAfter(seen);
        }
    }

    /// Ends what will not end by itself. Once nothing runs, returns true and the threads to join. All under one
    /// lock, because a stage added in between would never end.
    bool settle(std::vector<Thread>& threads)
    {
        std::lock_guard lock(_mutex);
        if(!_started)
            return true;
        const auto running = [this](auto... kinds) {
            std::vector<NodeId> ids;
            for(const auto& [id, entry] : _nodes)
                if(((entry.kind == kinds) || ...) && entry.unit->state() == State::Running)
                    ids.push_back(id);
            return ids;
        };
        if(_core->stopped->load(std::memory_order_acquire))
            for(const auto id : running(Kind::Inlet)) finishWithoutThread(*entry(id).unit, *_core);
        if(running(Kind::Source, Kind::Inlet).empty()) {
            // Nothing will feed a stage without an upstream any more.
            for(const auto& [id, entry] : _nodes) {
                if(!upstreams(id).empty())
                    continue;
                if(entry.kind == Kind::Stage && entry.unit->state() == State::Running)
                    Paused(entry.unit).body().end();
                else if(entry.kind == Kind::Inline && entry.unit->state() == State::New)
                    finishWithoutThread(*entry.unit, *_core);
            }
        }
        if(!running(Kind::Source, Kind::Inlet, Kind::Stage).empty())
            return false;
        threads = std::exchange(_threads, {});
        return true;
    }

    /// Ends a unit without a thread: an inlet, or an unconnected inline stage.
    static void finishWithoutThread(Unit& unit, detail::Core& core)
    {
        unit.withSlot([&](detail::Body& body, State& state) {
            state = State::Ended;
            core.finish(unit.name, body);
        });
        core.event();
    }

    std::shared_ptr<detail::Core> _core = std::make_shared<detail::Core>();
    /// Protects everything below except the view. Held while an edit waits for a stage.
    std::mutex _mutex;
    std::map<NodeId, Entry> _nodes;
    std::vector<Thread> _threads;
    bool _started{false};
    /// Protects the view. Never held for long.
    mutable std::mutex _viewMutex;
    /// The nodes after the last edit.
    std::map<NodeId, Entry> _view;
};

template <typename T>
void Inlet<T>::finish(detail::Unit& unit, detail::Core& core)
{
    Pipeline::finishWithoutThread(unit, core);
}

}  // namespace cppdatastream
