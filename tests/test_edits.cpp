/// Changing the graph while blocks flow. The stream must stay complete and in order.

#include "support.hpp"

#include <catch2/catch_test_macros.hpp>

#include <tuple>

namespace {

/// Names and connections, without the counters.
std::string shape(const Pipeline& p)
{
    std::string text;
    const auto snapshot = p.snapshot();
    for(const auto& node : snapshot.nodes) {
        text += node.name + "@" + snapshot.node(node.thread)->name + ":";
        for(const auto& edge : node.edges) text += snapshot.node(edge.to)->name + ",";
        text += "\n";
    }
    return text;
}

}  // namespace

TEST_CASE("insert, replace and remove lose nothing")
{
    const Within limit(100s);
    Pipeline p;
    const auto src = p.source("src", Numbers{});
    const auto first = p.inlineStage("first", Hold{});
    InOrder check;
    const auto count = check.count;
    const auto sink = p.stage("sink", std::move(check));
    p.connect(src, first);
    p.connect(first, sink, Queue::blocking(8));
    p.start();
    for(std::size_t round = 0; round < 400; ++round) {
        const auto a = add(p, "a", round % 2 == 0, Hold{round % 5});
        p.insert(first, a, sink);
        const auto b = add(p, "b", round % 4 < 2, Hold{round % 3});
        p.insert(a, b, sink);
        if(round % 7 == 0)
            REQUIRE(progress(*count));
        const auto c = add(p, "c", round % 8 < 4, Hold{2});
        REQUIRE(p.replace(a, c).hold == round % 5);
        REQUIRE(p.remove(c).held.empty());
        p.remove(b);
    }
    CHECK(progress(*count));
    p.stop();
    p.wait();
    CHECK(*count == p.snapshot().nodes[0].blocksOut);
}

TEST_CASE("taps see a gapless stretch")
{
    const Within limit(60s);
    Pipeline p;
    const auto src = p.source("src", Numbers{});
    const auto sink = p.stage("sink", InOrder{});
    p.connect(src, sink);
    p.start();
    for(int round = 0; round < 200; ++round) {
        const auto tap = add(p, "tap", round % 2 == 1, Collect{});
        p.connect(src, tap);
        while(p.with(tap, [](const Collect& t) { return t.seen.size(); }) < 10) std::this_thread::yield();
        if(round % 3 == 0)
            p.disconnect(src, tap);
        const auto seen = p.remove(tap).seen;
        REQUIRE(seen == range(seen.front(), seen.size()));
    }
    p.stop();
    p.wait();
}

TEST_CASE("a stage with several upstreams can be replaced and removed")
{
    const Within limit(60s);
    for(int round = 0; round < 100; ++round) {
        struct TwoInOrder
        {
            using In = u64;
            std::shared_ptr<std::atomic<u64>> counts[2]{std::make_shared<std::atomic<u64>>(0),
                                                        std::make_shared<std::atomic<u64>>(0)};
            u64 next[2]{0, 0};

            void process(Block<u64> x)
            {
                const auto from = *x & 1;
                if(*x >> 1 != next[from])
                    throw std::logic_error("out of order");
                *counts[from] = ++next[from];
            }
        };
        Pipeline p;
        const auto a = p.source("a", Numbers{});
        const auto b = p.source("b", Numbers{});
        const auto tagA = p.stage("tagA", map<u64>([](Block<u64> x) { return *x << 1; }));
        const auto tagB = p.inlineStage("tagB", map<u64>([](Block<u64> x) { return *x << 1 | 1; }));
        p.connect(a, tagA);
        p.connect(b, tagB);
        TwoInOrder check;
        const auto countA = check.counts[0];
        const auto countB = check.counts[1];
        const auto sink = p.stage("sink", std::move(check));
        auto middle = p.stage("middle", Hold{3});
        p.connect(tagA, middle);
        p.connect(tagB, middle);
        p.connect(middle, sink, Queue::blocking(4));
        p.start();
        for(int i = 0; i < 5; ++i) {
            REQUIRE(progress(*countA));
            const auto next = p.stage("middle", Hold{1});
            p.replace(middle, next);
            middle = next;
        }
        p.remove(middle);
        REQUIRE(progress(*countA));
        REQUIRE(progress(*countB));
        p.disconnect(tagA, sink);
        p.disconnect(tagB, sink);
        p.stop();
        p.wait();
    }
}

TEST_CASE("a disconnected stage waits for a new upstream")
{
    const Within limit(20s);
    Pipeline p;
    auto first = p.inlet<u64>("first");
    const auto sink = p.stage("sink", Collect{});
    p.connect(first, sink);
    p.start();
    CHECK(first.push(1));
    p.disconnect(first, sink);
    CHECK(first.push(2));  // goes nowhere
    first.finish();
    auto second = p.inlet<u64>("second");
    p.connect(second, sink);
    CHECK(second.push(3));
    second.finish();
    p.wait();
    CHECK(p.with(sink, [](const Collect& s) { return s.seen; }) == std::vector<u64>{1, 3});
}

TEST_CASE("sources and stages can be added to a running pipeline")
{
    const Within limit(20s);
    Pipeline p;
    auto keepOpen = p.inlet<u64>("keepOpen");
    const auto sink = p.stage("sink", InOrder{});
    p.start();
    const auto src = p.source("src", Numbers{1'000});
    std::this_thread::sleep_for(5ms);
    p.connect(src, sink);
    keepOpen.finish();
    p.wait();
    CHECK(p.with(sink, [](const InOrder& s) { return s.next; }) == 1'000);
}

TEST_CASE("refused edits change nothing")
{
    using enum EditError::Reason;
    const Within limit(20s);
    Pipeline p;
    const auto src = p.source("src", Numbers{});
    const auto a = p.stage("a", Hold{});
    const auto b = p.inlineStage("b", Hold{});
    const auto text = p.stage("text", map<u64>([](Block<u64> x) { return std::to_string(*x); }));
    const auto end = p.stage("end", sink<std::string>([](Block<std::string>) {}));
    InOrder check;
    const auto count = check.count;
    const auto last = p.stage("sink", std::move(check));
    p.connect(src, a);
    p.connect(a, b);
    p.connect(b, last);
    p.connect(a, text);
    p.connect(text, end);
    p.start();
    const auto before = shape(p);
    CHECK(refusal([&] { p.connect(b, a); }) == Cycle);
    CHECK(refusal([&] { p.connect(a, a); }) == Cycle);
    CHECK(refusal([&] { p.connect(src, b); }) == InlineFanIn);
    CHECK(refusal([&] { p.connect(src, a); }) == AlreadyConnected);
    CHECK(refusal([&] { p.disconnect(src, b); }) == NotConnected);
    CHECK(refusal([&] { p.insert(a, a, b); }) == NotFresh);
    CHECK(refusal([&] { p.replace(a, b); }) == NotFresh);
    CHECK(refusal([&] { p.replace(a, a); }) == NotFresh);
    CHECK(refusal([&] { p.remove(text); }) == TypeMismatch);
    Pipeline other;
    CHECK(refusal([&] { other.connect(src, a); }) == UnknownNode);
    CHECK(shape(p) == before);
    CHECK(progress(*count));
    p.stop();
    p.wait();
    const auto late = p.stage("late", Hold{});
    CHECK(refusal([&] { p.connect(a, late); }) == Ended);
    // Results can still be taken out after the end.
    CHECK(p.remove(last).next > 0);
}

TEST_CASE("an exception in with() does not hurt the stage")
{
    const Within limit(20s);
    Pipeline p;
    const auto src = p.source("src", Numbers{});
    InOrder check;
    const auto count = check.count;
    const auto sink = p.stage("sink", std::move(check));
    p.connect(src, sink);
    p.start();
    CHECK_THROWS_AS(p.with(sink, [](InOrder&) { throw std::runtime_error("on purpose"); }), std::runtime_error);
    CHECK(progress(*count));
    p.stop();
    p.wait();
}

TEST_CASE("edits race with the end of the stream")
{
    const Within limit(100s);
    for(u64 round = 0; round < 300; ++round) {
        Pipeline p;
        const auto src = p.source("src", Numbers{round * 3 + 1});
        const auto sink = p.stage("sink", InOrder{});
        p.connect(src, sink, Queue::blocking(2));
        p.start();
        std::exception_ptr failure;
        std::thread waiter([&] {
            try {
                p.wait();
            } catch(...) {
                failure = std::current_exception();
            }
        });
        std::atomic<bool> done{false};
        std::thread reader([&] {
            while(!done) p.with(sink, [](const InOrder& s) { return s.next; });
        });
        for(int i = 0; i < 20; ++i) {
            const auto hold = add(p, "hold", i % 2 == 1, Hold{2});
            const auto reason = refusal([&] { p.insert(src, hold, sink); });
            if(reason) {
                CHECK(reason == EditError::Reason::Ended);
                break;
            }
            p.remove(hold);
        }
        done = true;
        reader.join();
        waiter.join();
        if(failure)
            std::rethrow_exception(failure);
        REQUIRE(p.with(sink, [](const InOrder& s) { return s.next; }) == round * 3 + 1);
    }
}

/// With several upstreams, removing a stage gives each a new queue to the next stage. What was sent
/// before the edit is still in the old one and has to arrive first.
TEST_CASE("blocks sent before an edit arrive before those sent after it")
{
    const Within limit(20s);
    Pipeline p;
    auto a = p.inlet<u64>("a");
    auto b = p.inlet<u64>("b");
    const auto middle = p.stage("middle", Hold{});
    const auto slow = p.stage("slow", Collect{500us});
    p.connect(a, middle);
    p.connect(b, middle);
    p.connect(middle, slow, Queue::blocking(60));
    p.start();
    for(u64 i = 0; i < 60; ++i) REQUIRE(b.push(i));
    p.remove(middle);
    for(u64 i = 60; i < 100; ++i) REQUIRE(b.push(i));
    a.finish();
    b.finish();
    p.wait();
    CHECK(p.with(slow, [](const Collect& s) { return s.seen; }) == range(0, 100));
}

TEST_CASE("a fan-in stage can be edited after an upstream has ended")
{
    const Within limit(60s);
    for(int round = 0; round < 200; ++round) {
        Pipeline p;
        const auto ending = p.source("ending", Numbers{1010, 1000});
        auto live = p.inlet<u64>("live");
        const auto middle = p.stage("middle", Hold{1});
        const auto sink = p.stage("sink", Collect{});
        p.connect(ending, middle);
        p.connect(live, middle);
        p.connect(middle, sink);
        p.start();
        for(u64 i = 0; i < 10; ++i) REQUIRE(live.push(i));
        std::this_thread::sleep_for(std::chrono::microseconds(round * 2));  // sometimes long enough to end
        if(round % 2 == 0)
            p.remove(middle);
        else
            p.replace(middle, p.stage("other", Hold{1}));
        for(u64 i = 10; i < 100; ++i) REQUIRE(live.push(i));
        live.finish();
        p.wait();
        const auto result = p.remove(sink);
        std::vector<u64> a, b;
        for(const auto x : result.seen) (x < 1000 ? a : b).push_back(x);
        REQUIRE(a == range(0, 100));
        REQUIRE(b == range(1000, 10));
        REQUIRE(result.finished == 1);
    }
}

/// The source has ended, but `slow` still has a queue full of blocks. The stages behind it must not see
/// the end of the stream before they have received everything, including what the new stage pushes in its
/// finish().
TEST_CASE("a stage can be replaced or removed while it works off an ended stream")
{
    struct Slow : Hold
    {
        void process(Block<u64> x, Output<u64>& out)
        {
            std::this_thread::sleep_for(200us);
            Hold::process(std::move(x), out);
        }
    };
    const Within limit(60s);
    for(unsigned round = 0; round < 16; ++round) {
        INFO("round " << round);
        const bool replace = round & 1U, isInline = round & 2U, inlineSink = round & 4U, more = round & 8U;
        Pipeline p;
        const auto src = p.source("src", Numbers{50});
        const auto slow = p.stage("slow", Slow{{2}});
        const auto sink = add(p, "sink", inlineSink, Collect{});
        p.connect(src, slow);
        p.connect(slow, sink);
        p.start();
        REQUIRE(until([&] { return p.snapshot().node(src.id())->blocksOut == 50; }));
        std::this_thread::sleep_for(1ms);
        u64 expected = 50;
        if(replace) {
            const auto next = add(p, "next", isInline, Hold{3});
            p.replace(slow, next);
            // The new stage may go on with another stream, if it is quick enough.
            auto input = p.inlet<u64>("in");
            if(more && !refusal([&] { p.connect(input, next); })) {
                for(; expected < 60; ++expected) REQUIRE(input.push(expected));
            }
            input.finish();
            p.wait();
            CHECK(p.with(next, [](const Hold& h) { return h.finished == 1 && h.held.empty(); }));
        } else {
            CHECK(p.remove(slow).finished == 1);
            p.wait();
        }
        const auto result = p.remove(sink);
        CHECK(result.seen == range(0, expected));
        CHECK(result.finished == 1);
    }
}

TEST_CASE("a stage whose stream has ended takes no part in another")
{
    using enum EditError::Reason;
    const Within limit(20s);
    for(const bool isInline : {false, true}) {
        Pipeline p;
        const auto first = p.source("first", Numbers{5});
        auto second = p.inlet<u64>("second");
        const auto gain = add(p, "gain", isInline, Hold{});
        const auto sink = p.stage("sink", Collect{});
        p.connect(first, gain);
        p.connect(gain, sink);
        p.connect(second, sink);
        p.start();
        REQUIRE(until([&] { return p.with(gain, [](const Hold& s) { return s.finished; }) == 1; }));
        CHECK(refusal([&] { p.replace(gain, p.stage("spare", Hold{})); }) == Ended);
        p.disconnect(first, gain);
        CHECK(refusal([&] { p.connect(second, gain); }) == Ended);
        CHECK(second.push(5));
        second.finish();
        p.wait();
        CHECK(p.remove(gain).finished == 1);
        const auto result = p.remove(sink);
        CHECK(result.seen == range(0, 6));
        CHECK(result.finished == 1);
    }
}

/// An inline stage that is put behind an ended stream finishes there and then. If that fails, the stages
/// after it still have to end.
TEST_CASE("a stage that fails to finish behind an ended stream fails the pipeline")
{
    struct BadEnd : Hold
    {
        static void finish(Output<u64>&) { throw std::runtime_error("no end"); }
    };
    const Within limit(20s);
    Pipeline p;
    const auto src = p.source("src", Numbers{20});
    const auto slow = p.stage("slow", map<u64>([](Block<u64> x) {
                                  std::this_thread::sleep_for(1ms);
                                  return x;
                              }));
    const auto sink = p.stage("sink", Collect{});
    p.connect(src, slow);
    p.connect(slow, sink);
    p.start();
    REQUIRE(until([&] { return p.snapshot().node(src.id())->blocksOut == 20; }));
    std::this_thread::sleep_for(1ms);
    p.replace(slow, p.inlineStage("bad", BadEnd{}));
    CHECK(failedStage(p) == "bad");
    CHECK(p.remove(sink).seen == range(0, 20));
}

/// remove() works off the queue on the calling thread. A failure there has to end the pipeline like any
/// other, also if the source has already ended and will not pass on the end of the stream.
TEST_CASE("a stage that fails while it is removed fails the pipeline")
{
    const Within limit(20s);
    for(const bool replace : {false, true}) {
        for(const bool live : {false, true}) {
            Pipeline p;
            const auto src = p.source("src", Numbers{20});
            auto keepOpen = p.inlet<u64>("keepOpen");
            const auto bad = p.stage("bad", map<u64>([](Block<u64> x) {
                                         if(*x == 15)
                                             throw std::runtime_error("boom");
                                         std::this_thread::sleep_for(1ms);
                                         return x;
                                     }));
            const auto sink = p.stage("sink", Collect{});
            p.connect(src, bad);
            if(live)
                p.connect(keepOpen, bad);
            p.connect(bad, sink);
            p.start();
            REQUIRE(until([&] { return p.snapshot().node(src.id())->blocksOut == 20; }));
            if(replace) {
                // Refused if it has already failed by itself.
                const auto reason = refusal([&] { p.replace(bad, p.stage("next", Hold{})); });
                CHECK(reason.value_or(EditError::Reason::Ended) == EditError::Reason::Ended);
            } else {
                p.remove(bad);
            }
            keepOpen.finish();
            CHECK(failedStage(p) == "bad");
            const auto result = p.remove(sink);
            CHECK(result.seen == range(0, 15));
            CHECK(result.finished == 1);
        }
    }
}

/// `bad` runs inline behind the stage to remove, fails while that one works off its queue, and then
/// belongs to a thread that still has blocks for it. It must not get them.
TEST_CASE("a failed inline stage is left alone wherever it moves")
{
    struct Bad
    {
        using In = u64;
        bool failed{false};
        int callsAfterwards{0};

        void process(Block<u64> x)
        {
            callsAfterwards += failed;
            failed |= *x == 5;
            if(failed)
                throw std::runtime_error("boom");
        }

        void finish() { ++callsAfterwards; }
    };
    const Within limit(20s);
    for(int round = 0; round < 5; ++round) {
        Pipeline p;
        auto input = p.inlet<u64>("in");
        const auto first = p.stage("first", Hold{});
        std::atomic<bool> go{false};
        const auto gate = p.stage("gate", map<u64>([&](Block<u64> x) {
                                      go.wait(false);
                                      return x;
                                  }));
        const auto bad = p.inlineStage("bad", Bad{});
        p.connect(input, first);
        p.connect(first, gate, Queue::blocking(16));
        p.connect(gate, bad);
        p.start();
        for(u64 i = 0; i < 60; ++i) REQUIRE(input.push(i));  // more than fits into the queue of `gate`
        std::thread edit([&] { p.remove(gate); });
        std::this_thread::sleep_for(20ms);
        go = true;
        go.notify_all();
        edit.join();
        input.finish();
        CHECK(failedStage(p) == "bad");
        CHECK(p.remove(bad).callsAfterwards == 0);
    }
}

/// Two ways lead from `src` to `middle`. Pausing them in the wrong order would leave `src` waiting for
/// room in the queue of a paused stage.
TEST_CASE("a stage behind a diamond can be edited")
{
    const Within limit(60s);
    Pipeline p;
    const auto src = p.source("src", Numbers{});
    // Added in this order, so that ids do not happen to have the right one.
    auto middle = p.stage("middle", Hold{});
    const auto long_ = p.stage("long", Hold{});
    const auto short_ = p.stage("short", Hold{});
    std::atomic<u64> count{0};
    const auto end = p.stage("sink", sink<u64>([&](Block<u64>) { ++count; }));
    const auto queue = Queue::blocking(1);
    p.connect(src, short_, queue);
    p.connect(short_, long_, queue);
    p.connect(long_, middle, queue);
    p.connect(short_, middle, queue);
    p.connect(middle, end, queue);
    p.start();
    for(int round = 0; round < 200; ++round) {
        const auto next = p.stage("middle", Hold{});
        p.replace(middle, next);
        middle = next;
        REQUIRE(progress(count));
    }
    p.remove(middle);
    CHECK(progress(count));
    p.stop();
    p.wait();
}

TEST_CASE("edits that would give an inline stage several upstreams are refused")
{
    using enum EditError::Reason;
    Pipeline p;
    const auto a = p.source("a", Numbers{});
    const auto b = p.source("b", Numbers{});
    const auto middle = p.stage("middle", Hold{});
    const auto last = p.inlineStage("last", Collect{});
    p.connect(a, middle);
    p.connect(b, middle);
    p.connect(middle, last);
    CHECK(refusal([&] { p.remove(middle); }) == InlineFanIn);
    CHECK(refusal([&] { p.replace(middle, p.inlineStage("next", Hold{})); }) == InlineFanIn);
    // Nor may a removal connect two stages twice.
    const auto around = p.stage("around", Collect{});
    const auto between = p.stage("between", Hold{});
    p.connect(a, around);
    p.connect(a, between);
    p.connect(between, around);
    CHECK(refusal([&] { p.remove(between); }) == AlreadyConnected);
}

TEST_CASE("edits keep the order and the queues of connections")
{
    /// The name of a downstream, the capacity of the queue, and whether it is lossy.
    using Edge = std::tuple<std::string, std::size_t, bool>;
    const Within limit(20s);
    Pipeline p;
    auto input = p.inlet<u64>("in");
    const auto a = p.stage("a", Collect{});
    const auto b = p.stage("b", Collect{});
    const auto c = p.stage("c", Collect{});
    p.connect(input, a, Queue::blocking(3));
    p.connect(input, b, Queue::lossy(5));
    p.connect(input, c, Queue::blocking(7));
    const auto edges = [&](NodeId id) {
        std::vector<Edge> found;
        const auto snapshot = p.snapshot();
        for(const auto& edge : snapshot.node(id)->edges)
            found.emplace_back(snapshot.node(edge.to)->name, edge.queue->capacity, edge.queue->lossy);
        return found;
    };
    const auto before = edges(input.id());
    REQUIRE(before == std::vector<Edge>{{"a", 3, false}, {"b", 5, true}, {"c", 7, false}});

    // A monitor on a lossy queue still cannot hold up the stream with a stage in front of it.
    const auto slow = p.stage("slow", Hold{});
    p.insert(input, slow, b);
    CHECK(edges(input.id()).at(1) == Edge{"slow", 5, true});
    CHECK(edges(slow.id()) == std::vector<Edge>{{"b", 5, true}});
    const auto other = p.stage("other", Hold{});
    p.replace(slow, other);
    CHECK(edges(input.id()).at(1) == Edge{"other", 5, true});
    p.remove(other);
    CHECK(edges(input.id()) == before);

    // Nor when the stage that was connected through the lossy queue goes away.
    const auto first = p.stage("first", Hold{});
    const auto last = p.stage("last", Collect{});
    p.connect(input, first, Queue::lossy(9));
    p.connect(first, last, Queue::blocking(2));
    p.remove(first);
    CHECK(edges(input.id()).at(3) == Edge{"last", 2, true});

    // With several upstreams, each gets a queue like the one it replaces.
    auto second = p.inlet<u64>("in2");
    const auto middle = p.stage("middle", Hold{});
    const auto end = p.stage("end", Collect{});
    p.connect(input, middle);
    p.connect(second, middle, Queue::lossy(4));
    p.connect(middle, end, Queue::blocking(6));
    p.remove(middle);
    CHECK(edges(input.id()).at(4) == Edge{"end", 6, false});
    CHECK(edges(second.id()) == std::vector<Edge>{{"end", 6, true}});

    p.start();
    CHECK(second.push(1));
    input.finish();
    second.finish();
    p.wait();
    CHECK(p.remove(end).seen == std::vector<u64>{1});
}

TEST_CASE("sources and inlets can be removed")
{
    /// Pushes numbers until it is taken out, and one more then.
    struct Tone : Numbers
    {
        void finish(Output<u64>& out) const { out.push(next); }
    };
    const Within limit(20s);
    for(const bool isInline : {false, true}) {
        Pipeline p;
        const auto tone = p.source("tone", Tone{});
        const auto pass = add(p, "pass", isInline, Hold{});
        InOrder check;
        const auto count = check.count;
        const auto sink = p.stage("sink", std::move(check));
        p.connect(tone, pass);
        p.connect(pass, sink);
        auto keepOpen = p.inlet<u64>("keepOpen");
        p.start();
        REQUIRE(progress(*count));
        const auto next = p.remove(tone).next;
        CHECK(until([&] { return *count == next + 1; }));
        CHECK(refusal([&] { p.remove(tone); }) == EditError::Reason::UnknownNode);

        // The stages behind it wait for whatever comes next.
        auto input = p.inlet<u64>("in");
        p.connect(input, pass);
        CHECK(input.push(next + 1));
        p.remove(input);
        CHECK_FALSE(input.push(0));
        CHECK(until([&] { return *count == next + 2; }));
        keepOpen.finish();
        CHECK(p.snapshot().nodes.size() == 3);
        p.wait();
        CHECK(p.remove(sink).next == next + 2);
    }
}

/// An inlet that is overwritten or moved, for example by std::vector::erase(), stays what it was.
TEST_CASE("inlets can be moved")
{
    const Within limit(20s);
    Pipeline p;
    std::vector<Inlet<u64>> inputs;
    for(int i = 0; i < 3; ++i) inputs.push_back(p.inlet<u64>("in" + std::to_string(i)));
    const auto last = inputs[2].id();
    inputs.erase(inputs.begin());
    CHECK(inputs[1].id() == last);
    const auto sink = p.stage("sink", Collect{});
    p.connect(inputs[1], sink);
    p.start();
    CHECK(inputs[1].push(1));
    CHECK(p.snapshot().node(last)->blocksOut == 1);
    inputs[0] = std::move(inputs[1]);  // ends the stream of the one it overwrites
    CHECK(inputs[0].push(2));
    CHECK_FALSE(inputs[1].push(3));  // NOLINT(bugprone-use-after-move)
    inputs[0].finish();
    p.wait();
    CHECK(p.remove(sink).seen == std::vector<u64>{1, 2});
}

/// If a stage cannot be moved out, it is lost, but the pipeline goes on without it.
TEST_CASE("a move constructor that throws does not hurt the pipeline")
{
    struct Stuck : Hold
    {
        std::shared_ptr<bool> armed = std::make_shared<bool>(false);

        Stuck() = default;

        Stuck(Stuck&& other) : Hold(std::move(other)), armed(other.armed)  // NOLINT(*-noexcept-move-constructor)
        {
            if(*armed)
                throw std::runtime_error("stuck");
        }
    };
    const Within limit(20s);
    for(const bool replace : {false, true}) {
        Pipeline p;
        auto input = p.inlet<u64>("in");
        Stuck stage;
        const auto armed = stage.armed;
        const auto stuck = p.stage("stuck", std::move(stage));
        const auto sink = p.stage("sink", Collect{});
        p.connect(input, stuck);
        p.connect(stuck, sink);
        p.start();
        CHECK(input.push(0));
        *armed = true;
        if(replace)
            CHECK_THROWS_AS(p.replace(stuck, p.stage("next", Hold{})), std::runtime_error);
        else
            CHECK_THROWS_AS(p.remove(stuck), std::runtime_error);
        CHECK(p.snapshot().node(stuck.id()) == nullptr);
        CHECK(input.push(1));
        input.finish();
        p.wait();
        CHECK(p.remove(sink).seen == range(0, 2));
    }
}

TEST_CASE("blocks queued for a disconnected stage still arrive when the pipeline ends")
{
    const Within limit(20s);
    Pipeline p;
    auto input = p.inlet<u64>("in");
    const auto sink = p.stage("sink", Collect{500us});
    p.connect(input, sink);
    p.start();
    for(u64 i = 0; i < 50; ++i) REQUIRE(input.push(i));
    p.disconnect(input, sink);
    input.finish();
    p.wait();
    const auto result = p.remove(sink);
    CHECK(result.seen == range(0, 50));
    CHECK(result.finished == 1);
}

TEST_CASE("a disconnected inline stage does not keep the pipeline running")
{
    const Within limit(20s);
    Pipeline p;
    auto input = p.inlet<u64>("in");
    const auto hold = p.inlineStage("hold", Hold{3});
    const auto sink = p.stage("sink", Collect{});
    p.connect(input, hold);
    p.connect(hold, sink);
    p.start();
    for(u64 i = 0; i < 10; ++i) REQUIRE(input.push(i));
    p.disconnect(input, hold);
    input.finish();
    p.wait();
    CHECK(p.remove(sink).seen == range(0, 10));
}

TEST_CASE("stage code can drop the last reference to the pipeline")
{
    struct Owner
    {
        using In = u64;
        std::shared_ptr<Pipeline> pipeline;
        Channel<int> finished;

        void process(Block<u64>) { pipeline.reset(); }

        void finish() { finished.send(1); }
    };
    const Within limit(20s);
    auto p = std::make_shared<Pipeline>();
    auto input = p->inlet<u64>("in");
    Channel<int> finished;
    p->connect(input, p->stage("owner", Owner{p, finished}));
    p->start();
    p.reset();
    CHECK(input.push(1));
    input.finish();
    CHECK(finished.receive() == 1);
}
