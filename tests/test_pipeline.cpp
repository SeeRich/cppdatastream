/// Building, running, ending and failing.

#include "support.hpp"

#include <catch2/catch_test_macros.hpp>

#include <limits>

TEST_CASE("every consumer gets every block in order")
{
    const Within limit(60s);
    for(const bool isInline : {false, true}) {
        Pipeline p;
        const auto src = p.source("src", Numbers{50'000});
        std::vector<Node<Collect>> sinks;
        for(int i = 0; i < 4; ++i) {
            const auto name = "sink" + std::to_string(i);
            sinks.push_back(add(p, name, isInline, Collect{}));
            p.connect(src, sinks.back(), Queue::blocking(7));
        }
        p.start();
        p.wait();
        for(const auto& sink : sinks) {
            const auto result = p.with(sink, [](const Collect& s) { return s; });
            CHECK(result.seen == range(0, 50'000));
            CHECK(result.finished == 1);
        }
    }
}

TEST_CASE("fan-in keeps the order of each upstream")
{
    const Within limit(60s);
    Pipeline p;
    const auto a = p.source("a", Numbers{20'000});
    const auto b = p.source("b", Numbers{30'000});
    const auto odd = p.inlineStage("odd", map<u64>([](Block<u64> x) { return *x * 2 + 1; }));
    const auto even = p.inlineStage("even", map<u64>([](Block<u64> x) { return *x * 2; }));
    const auto sink = p.stage("sink", Collect{});
    p.connect(a, odd);
    p.connect(b, even);
    p.connect(odd, sink);
    p.connect(even, sink);
    p.start();
    p.wait();
    const auto result = p.with(sink, [](const Collect& s) { return s; });
    std::vector<u64> odds, evens;
    for(const auto x : result.seen) (x % 2 == 1 ? odds : evens).push_back(x / 2);
    CHECK(odds == range(0, 20'000));
    CHECK(evens == range(0, 30'000));
    CHECK(result.finished == 1);
}

TEST_CASE("a single consumer modifies in place, fan-out copies")
{
    const Within limit(20s);
    using Bytes = std::vector<unsigned char>;
    Pipeline p;
    auto input = p.inlet<Bytes>("in");
    const auto bump = p.stage("bump", map<Bytes>([](Block<Bytes> b) {
                                  b.makeMut()[0] += 1;
                                  return b;
                              }));
    Channel<std::pair<const unsigned char*, int>> bumped;
    const auto out =
        p.stage("sink", sink<Bytes>([bumped](Block<Bytes> b) mutable { bumped.send({b->data(), (*b)[0]}); }));
    p.connect(input, bump);
    p.connect(bump, out);
    p.start();

    Bytes data(4096, 1);
    const auto* address = data.data();
    CHECK(input.push(std::move(data)));
    CHECK(bumped.receive() == std::pair{address, 2});

    Channel<int> read;
    const auto reader = p.stage("reader", sink<Bytes>([read](Block<Bytes> b) mutable {
                                    std::this_thread::sleep_for(20ms);
                                    read.send((*b)[0]);
                                }));
    p.connect(input, reader);
    CHECK(input.push(Bytes(4096, 1)));
    CHECK(bumped.receive()->second == 2);
    CHECK(read.receive() == 1);
    input.finish();
    p.wait();
}

TEST_CASE("every block is destroyed exactly once")
{
    const Within limit(30s);
    struct Tracked
    {
        explicit Tracked(std::shared_ptr<std::atomic<int>> c) : count(std::move(c)) {}

        Tracked(const Tracked&) = delete;
        Tracked& operator=(const Tracked&) = delete;

        ~Tracked() { ++*count; }

        std::shared_ptr<std::atomic<int>> count;
    };
    const auto destroyed = std::make_shared<std::atomic<int>>(0);
    Pipeline p;
    auto input = p.inlet<Tracked>("in");
    for(int i = 0; i < 3; ++i)
        p.connect(input, p.stage("sink", sink<Tracked>([](Block<Tracked>) {})), Queue::blocking(4));
    p.start();
    for(int i = 0; i < 10'000; ++i) REQUIRE(input.push(Block<Tracked>::make(destroyed)));
    input.finish();
    p.wait();
    CHECK(*destroyed == 10'000);
}

TEST_CASE("a lossy queue never holds the pipeline up")
{
    const Within limit(20s);
    Pipeline p;
    const auto src = p.source("src", Numbers{5'000});
    const auto fast = p.stage("fast", Collect{});
    std::atomic<bool> released{false};
    const auto slow = p.stage("slow", sink<u64>([&](Block<u64>) { released.wait(false); }));
    p.connect(src, fast);
    p.connect(src, slow, Queue::lossy(4));
    p.start();
    while(p.with(fast, [](const Collect& s) { return s.finished; }) == 0) std::this_thread::sleep_for(1ms);
    released = true;
    released.notify_all();
    p.wait();
    CHECK(p.with(fast, [](const Collect& s) { return s.seen.size(); }) == 5'000);
    const auto snapshot = p.snapshot();
    const auto dropped = snapshot.nodes[0].edges[1].queue->dropped;
    CHECK(dropped > 0);
    CHECK(snapshot.nodes[2].blocksIn + dropped == 5'000);
}

TEST_CASE("stop drains what is in flight")
{
    const Within limit(20s);
    Pipeline p;
    const auto src = p.source("src", Numbers{});
    const auto sink = p.stage("sink", Collect{});
    p.connect(src, sink);
    p.start();
    std::this_thread::sleep_for(20ms);
    p.stop();
    p.wait();
    const auto seen = p.with(sink, [](const Collect& s) { return s.seen; });
    CHECK_FALSE(seen.empty());
    CHECK(seen == range(0, p.snapshot().nodes[0].blocksOut));
}

namespace {

enum class Hook
{
    Process,
    Idle,
    Finish,
};

/// Throws in one of its hooks.
struct Broken
{
    using In = u64;
    using Out = u64;
    Hook hook;
    std::shared_ptr<std::atomic<int>> finished = std::make_shared<std::atomic<int>>(0);

    void process(Block<u64> x, Output<u64>& out) const
    {
        if(*x == 100)
            fail(Hook::Process);
        out.push(std::move(x));
    }

    void idle() const { fail(Hook::Idle); }

    void finish() const
    {
        ++*finished;
        fail(Hook::Finish);
    }

    void fail(Hook here) const
    {
        if(here == hook)
            throw std::runtime_error("boom");
    }
};

}  // namespace

/// Whatever a stage does wrong, and whichever thread it runs on: the error carries its name, the
/// pipeline stops, the stages behind it still get to the end of their stream, and the broken stage is
/// left alone.
TEST_CASE("a failing stage stops the pipeline and is named")
{
    const Within limit(60s);
    for(const auto hook : {Hook::Process, Hook::Idle, Hook::Finish}) {
        for(const auto& [isInline, fromInlet] : {std::pair{false, false}, {true, false}, {true, true}}) {
            if(fromInlet && hook == Hook::Idle)
                continue;  // never called there
            INFO("hook " << static_cast<int>(hook) << " inline " << isInline << " inlet " << fromInlet);
            std::shared_ptr<std::atomic<int>> finished;
            {
                Pipeline p;
                Broken broken{hook};
                finished = broken.finished;
                const auto bad = add(p, "bad", isInline, std::move(broken));
                const auto after = p.inlineStage("after", Hold{});
                const auto sink = p.stage("sink", Collect{});
                p.connect(bad, after);
                p.connect(after, sink);
                if(fromInlet) {
                    auto input = p.inlet<u64>("in");
                    p.connect(input, bad);
                    p.start();
                    while(input.push(1) && hook == Hook::Process) std::ignore = input.push(100);
                    if(hook == Hook::Process)
                        CHECK_FALSE(input.push(1));
                } else {
                    // Pushes nothing now and then, which is a pause for the stages inline below it.
                    const auto src = p.source("src", source<u64>([hook, n = u64{0}](Output<u64>& out) mutable {
                                                  if(++n % 2 == 0)
                                                      out.push(n / 2 - 1);
                                                  return hook == Hook::Finish && n > 500 ? Flow::End : Flow::Continue;
                                              }));
                    p.connect(src, bad, Queue::blocking(2));
                    p.start();
                }
                try {
                    p.wait();
                    FAIL("wait() did not throw");
                } catch(const PipelineError& error) {
                    CHECK(std::string(error.what()) == "stage 'bad' failed: boom");
                    CHECK(error.stage() == "bad");
                    CHECK_THROWS_AS(std::rethrow_exception(error.cause()), std::runtime_error);
                }
                const auto result = p.remove(sink);
                CHECK(result.finished == 1);
                if(hook == Hook::Process && !fromInlet)
                    CHECK(result.seen == range(0, 100));
            }
            CHECK(*finished == (hook == Hook::Finish ? 1 : 0));
        }
    }
}

TEST_CASE("the first failure is kept")
{
    const Within limit(20s);
    Pipeline p;
    const auto src = p.source("src", Numbers{});
    p.connect(src, p.stage("first", Broken{Hook::Process}));
    p.connect(src, p.stage("second", Broken{Hook::Finish}));
    p.start();
    CHECK(failedStage(p) == "first");
}

TEST_CASE("a failing stage releases a thread that waits for it")
{
    const Within limit(20s);
    Pipeline p;
    const auto src = p.source("src", Numbers{});
    const auto bad = p.stage("bad", sink<u64>([](Block<u64>) {
                                 std::this_thread::sleep_for(20ms);  // the queue is full by now
                                 throw std::runtime_error("boom");
                             }));
    p.connect(src, bad, Queue::blocking(2));
    p.start();
    CHECK(failedStage(p) == "bad");
}

TEST_CASE("idle runs when the stream pauses")
{
    const Within limit(30s);
    Channel<u64> arrived;
    const auto out = sink<u64>([arrived](Block<u64> x) mutable { arrived.send(*x); });
    {
        // Below a stage with a thread.
        Pipeline p;
        auto input = p.inlet<u64>("in");
        const auto outer = p.stage("outer", Hold{1, true});
        const auto inner = p.inlineStage("inner", Hold{1, true});
        p.connect(input, outer);
        p.connect(outer, inner);
        p.connect(inner, p.stage("out", out));
        p.start();
        for(u64 i = 0; i < 100; ++i) {
            REQUIRE(input.push(i));
            REQUIRE(arrived.receive() == i);
        }
    }
    {
        // Below a source whose produce() times out, like that of a socket.
        Pipeline p;
        Channel<u64> feed;
        const auto src = p.source("src", source<u64>([feed](Output<u64>& to) mutable {
                                      if(const auto x = feed.receive(1ms))
                                          to.push(*x);
                                      return Flow::Continue;
                                  }));
        const auto hold = p.inlineStage("hold", Hold{1, true});
        p.connect(src, hold);
        p.connect(hold, p.inlineStage("out", out));
        p.start();
        for(u64 i = 0; i < 20; ++i) {
            feed.send(i);
            REQUIRE(arrived.receive() == i);
        }
    }
}

/// Blocks travel in groups, but no block may wait for others to make a group.
TEST_CASE("blocks do not wait for company")
{
    const Within limit(20s);
    {
        // For a source that takes long to make the next one.
        Pipeline p;
        Channel<u64> feed;
        const auto src = p.source("src", source<u64>([feed](Output<u64>& to) mutable {
                                      const auto x = feed.receive();
                                      to.push(x.value());
                                      return *x < 19 ? Flow::Continue : Flow::End;
                                  }));
        Channel<u64> arrived;
        p.connect(src, p.stage("out", sink<u64>([arrived](Block<u64> x) mutable { arrived.send(*x); })));
        p.start();
        for(u64 i = 0; i < 20; ++i) {
            feed.send(i);
            REQUIRE(arrived.receive() == i);
        }
        p.wait();
    }
    {
        // For a slow stage with a full queue. Its first few results may come in a group.
        Pipeline p;
        auto input = p.inlet<u64>("in");
        std::atomic<u64> made{0};
        const auto slow = p.stage("slow", map<u64>([&](Block<u64> x) {
                                      std::this_thread::sleep_for(1ms);
                                      ++made;
                                      return x;
                                  }));
        std::vector<u64> behind;
        p.connect(input, slow);
        p.connect(slow, p.stage("out", sink<u64>([&](Block<u64> x) { behind.push_back(made - *x); })));
        for(u64 i = 0; i < 64; ++i) REQUIRE(input.push(i));
        p.start();
        input.finish();
        p.wait();
        REQUIRE(behind.size() == 64);
        std::sort(behind.begin() + 32, behind.end());
        CHECK(behind[48] <= 3);
    }
}

TEST_CASE("upstreams take turns")
{
    const Within limit(20s);
    Pipeline p;
    const auto end = p.stage("sink", Collect{20us});
    for(u64 i = 0; i < 2; ++i) {
        const auto src = p.source("src", Numbers{});
        const auto tag = p.inlineStage("tag", map<u64>([i](Block<u64>) { return i; }));
        p.connect(src, tag);
        p.connect(tag, end);
    }
    p.start();
    CHECK(until([&] { return p.with(end, [](const Collect& s) { return s.seen.size(); }) > 500; }));
    p.stop();
    p.wait();
    const auto seen = p.remove(end).seen;
    CHECK(std::accumulate(seen.begin(), seen.end(), u64{0}) > 100);  // from the second one
}

TEST_CASE("a source can push what it still holds at the end")
{
    struct Last
    {
        using Out = u64;

        Flow produce(Output<u64>& out) const
        {
            if(!out.isConnected())
                throw std::logic_error("not connected");
            out.push(1);
            return Flow::End;
        }

        void finish(Output<u64>& out) const { out.push(2); }
    };
    const Within limit(20s);
    Pipeline p;
    const auto src = p.source("src", Last{});
    const auto sink = p.stage("sink", Collect{});
    p.connect(src, sink);
    p.start();
    p.wait();
    CHECK(p.remove(sink).seen == range(1, 2));
}

TEST_CASE("a stage can tell whether anybody listens")
{
    struct Probe : Hold
    {
        std::vector<bool> connected{};

        void process(Block<u64> x, Output<u64>& out)
        {
            connected.push_back(out.isConnected());
            Hold::process(std::move(x), out);
        }
    };
    const Within limit(20s);
    Pipeline p;
    auto input = p.inlet<u64>("in");
    const auto probe = p.inlineStage("probe", Probe{});
    const auto sink = p.stage("sink", Collect{});
    p.connect(input, probe);
    p.start();
    CHECK(input.push(0));
    p.connect(probe, sink);
    CHECK(input.push(1));
    p.disconnect(probe, sink);
    CHECK(input.push(2));
    input.finish();
    p.wait();
    CHECK(p.remove(probe).connected == std::vector<bool>{false, true, false});
    CHECK(p.remove(sink).seen == std::vector<u64>{1});
}

/// A hook with a signature nobody calls would be a silent mistake.
TEST_CASE("hooks may leave out the output")
{
    struct Source : Numbers
    {
        int finished{0};

        void finish() { ++finished; }
    };
    struct Middle
    {
        using In = u64;
        using Out = u64;
        std::atomic<int> idled{0};
        int finished{0};

        Middle() = default;
        Middle(Middle&& other) noexcept : idled(other.idled.load()), finished(other.finished) {}

        static void process(Block<u64> x, Output<u64>& out) { out.push(std::move(x)); }

        void idle() { ++idled; }

        void finish() { ++finished; }
    };
    struct Last : Collect
    {
        int idled{0};

        void idle() { ++idled; }
    };
    const Within limit(20s);
    Pipeline p;
    const auto src = p.source("src", Source{{3}});
    auto keepOpen = p.inlet<u64>("keepOpen");
    const auto middle = p.stage("middle", Middle{});
    const auto last = p.stage("last", Last{});
    p.connect(src, middle);
    p.connect(keepOpen, middle);
    p.connect(middle, last);
    p.start();
    CHECK(until([&] { return p.with(last, [](const Last& s) { return s.seen.size() == 3 && s.idled > 0; }); }));
    keepOpen.finish();
    p.wait();
    CHECK(p.remove(src).finished == 1);
    const auto end = p.remove(middle);
    CHECK(end.finished == 1);
    CHECK(end.idled > 0);
    CHECK(p.remove(last).finished == 1);
}

TEST_CASE("a snapshot shows queues and can be matched to handles")
{
    const Within limit(20s);
    Pipeline p;
    auto input = p.inlet<u64>("in");
    std::atomic<bool> released{false};
    const auto stuck = p.stage("same name", sink<u64>([&](Block<u64>) { released.wait(false); }));
    const auto other = p.stage("same name", Collect{});
    p.connect(input, stuck, Queue::blocking(5));
    p.connect(input, other, Queue::lossy(7));
    p.start();
    // The one the stage is working on counts, too.
    for(u64 i = 0; i < 5; ++i) REQUIRE(input.push(i));
    const auto snapshot = p.snapshot();
    const auto& edges = snapshot.node(input.id())->edges;
    REQUIRE(edges.size() == 2);
    CHECK(edges[0].to == stuck.id());
    CHECK(edges[0].queue->queued == 5);
    CHECK(edges[0].queue->capacity == 5);
    CHECK_FALSE(edges[0].queue->lossy);
    CHECK(edges[1].to == other.id());
    CHECK(edges[1].queue->capacity == 7);
    CHECK(edges[1].queue->lossy);
    CHECK(until([&] { return p.snapshot().node(other.id())->blocksIn == 5; }));

    // The queue is full, so the next push has to wait.
    std::atomic<bool> pushed{false};
    std::thread pushing([&] { pushed = input.push(5); });
    std::this_thread::sleep_for(20ms);
    CHECK_FALSE(pushed);
    released = true;
    released.notify_all();
    pushing.join();
    CHECK(pushed);
    input.finish();
    p.wait();
    CHECK(p.snapshot().node(stuck.id())->blocksIn == 6);
}

/// A reader that keeps up loses nothing just because the source takes long in one call.
TEST_CASE("a lossy queue wakes its reader while the source is busy")
{
    const Within limit(60s);
    Pipeline p;
    InOrder check;
    const auto count = check.count;
    const auto src = p.source("src", source<u64>([&, count](Output<u64>& out) {
                                  for(u64 i = 0; i < 80;) {
                                      std::this_thread::sleep_for(1ms);  // the reader has fallen asleep
                                      for(int filled = 0; filled < 4; ++filled) out.push(i++);
                                      const auto taken = [&] {
                                          return *count == i && p.snapshot().nodes[0].edges[0].queue->queued == 0;
                                      };
                                      if(!until(taken))
                                          throw std::runtime_error("the reader sleeps");
                                  }
                                  return Flow::End;
                              }));
    p.connect(src, p.stage("sink", std::move(check)), Queue::lossy(4));
    p.start();
    p.wait();
    CHECK(*count == 80);
}

TEST_CASE("odd queue capacities do no harm")
{
    const Within limit(20s);
    Pipeline p;
    const auto src = p.source("src", Numbers{1'000});
    const auto sink = p.stage("sink", Collect{});
    const auto unlimited = std::numeric_limits<std::size_t>::max();
    CHECK_THROWS_AS(p.connect(src, sink, Queue::blocking(unlimited)), std::length_error);
    p.connect(src, sink, Queue{.capacity = 0});
    p.start();
    p.wait();
    CHECK(p.remove(sink).seen == range(0, 1'000));
}

TEST_CASE("stage code cannot edit or wait but can stop")
{
    const Within limit(20s);
    Pipeline p;
    const auto src = p.source("src", Numbers{});
    const auto end = p.stage("sink", Collect{});
    p.connect(src, end);
    Channel<std::optional<EditError::Reason>> refused;
    const auto probe =
        p.stage("probe", sink<u64>([&, refused](Block<u64> x) mutable {
                    if(*x > 0)
                        return;
                    refused.send(refusal([&] { p.with(end, [](Collect&) {}); }));
                    refused.send(refusal([&] { p.wait(); }));
                    // Not by way of another pipeline either.
                    Pipeline other;
                    const auto node = other.stage("other", Collect{});
                    other.with(node, [&](Collect&) { refused.send(refusal([&] { p.with(end, [](Collect&) {}); })); });
                    p.stop();
                }));
    p.connect(src, probe);
    p.start();
    for(int i = 0; i < 3; ++i) CHECK(refused.receive() == EditError::Reason::CalledFromStage);
    p.wait();
}

/// Edits and snapshots in every combination that could wait for itself.
TEST_CASE("a snapshot never waits")
{
    const Within limit(30s);
    Pipeline p;
    const auto src = p.source("src", Numbers{});
    const auto monitor = p.stage("monitor", map<u64>([&](Block<u64> x) {
                                     if(p.snapshot().nodes.size() < 3)
                                         throw std::logic_error("nodes are missing");
                                     return x;
                                 }));
    const auto sink = p.stage("sink", Collect{});
    p.connect(src, monitor);
    p.connect(monitor, sink);
    p.start();
    for(int i = 0; i < 300; ++i) {
        REQUIRE(p.with(monitor, [&](auto&) { return p.snapshot().nodes.size(); }) == 3);
        const auto extra = p.stage("extra", Hold{});
        p.insert(monitor, extra, sink);
        p.remove(extra);
    }
    p.stop();
    p.wait();
}

TEST_CASE("stage code can use another pipeline")
{
    /// Squares numbers in a pipeline of its own.
    struct Nested
    {
        using In = u64;
        using Out = u64;

        static void process(Block<u64> x, Output<u64>& out)
        {
            Pipeline p;
            auto input = p.inlet<u64>("in");
            const auto square = p.inlineStage("square", map<u64>([](Block<u64> y) { return *y * *y; }));
            const auto sink = p.stage("sink", Collect{100us});
            p.connect(input, square);
            p.connect(square, sink);
            p.start();
            if(!input.push(std::move(x)))
                throw std::logic_error("stopped");
            p.with(sink, [](Collect&) {});
            input.finish();
            p.wait();
            out.push(p.remove(sink).seen.at(0));
        }
    };
    const Within limit(20s);
    Pipeline p;
    const auto src = p.source("src", Numbers{20});
    const auto nested = p.stage("nested", Nested{});
    const auto sink = p.stage("sink", Collect{});
    p.connect(src, nested);
    p.connect(nested, sink);
    p.start();
    p.wait();
    auto squares = range(0, 20);
    for(auto& x : squares) x *= x;
    CHECK(p.remove(sink).seen == squares);
}

TEST_CASE("destroying a pipeline in the stage code of another waits for it")
{
    const Within limit(20s);
    std::atomic<bool> busy{false};
    auto inner = std::make_shared<Pipeline>();
    auto input = inner->inlet<u64>("in");
    inner->connect(input, inner->stage("busy", sink<u64>([&](Block<u64>) {
                                           busy = true;
                                           std::this_thread::sleep_for(20ms);
                                           busy = false;
                                       })));
    inner->start();
    CHECK(input.push(1));
    REQUIRE(until([&] { return busy.load(); }));

    Pipeline p;
    auto go = p.inlet<u64>("go");
    p.connect(go, p.stage("owner", sink<u64>([&](Block<u64>) {
                              inner.reset();
                              if(busy)
                                  throw std::logic_error("still busy");
                          })));
    p.start();
    CHECK(go.push(1));
    go.finish();
    p.wait();
}

TEST_CASE("destroying a running pipeline stops it")
{
    const Within limit(20s);
    std::optional<Inlet<u64>> input;
    {
        Pipeline p;
        const auto src = p.source("src", Numbers{});
        const auto sink = p.stage("sink", Collect{});
        p.connect(src, sink);
        input.emplace(p.inlet<u64>("in"));
        p.connect(*input, sink);
        p.start();
        CHECK(input->push(1));
    }
    CHECK_FALSE(input->push(2));
}
