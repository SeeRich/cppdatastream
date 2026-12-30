/// What a pipeline does to its process. CTest runs each test in a process of its own.
#if defined(__linux__)

    #include "support.hpp"

    #include <catch2/catch_test_macros.hpp>
    #include <catch2/matchers/catch_matchers_string.hpp>

    #include <pthread.h>
    #include <filesystem>
    #include <fstream>

namespace {

/// A number from a /proc/.../status file.
long statusOf(const std::filesystem::path& process, const std::string& key)
{
    std::ifstream status(process / "status");
    for(std::string line; std::getline(status, line);)
        if(line.starts_with(key + ":"))
            return std::stol(line.substr(key.size() + 1));
    return 0;
}

/// How often a thread of this process has gone to sleep. One that polls does that all the time.
long sleeps()
{
    long sum = 0;
    for(const auto& task : std::filesystem::directory_iterator("/proc/self/task"))
        sum += statusOf(task.path(), "voluntary_ctxt_switches");
    return sum;
}

}  // namespace

TEST_CASE("a quiet pipeline sleeps")
{
    const Within limit(20s);
    Pipeline p;
    auto input = p.inlet<u64>("in");
    auto previous = p.stage("s0", Hold{});
    p.connect(input, previous);
    for(int i = 1; i < 8; ++i) {
        const auto next = p.stage("s" + std::to_string(i), Hold{});
        p.connect(previous, next);
        previous = next;
    }
    p.start();
    CHECK(input.push(1));
    std::this_thread::sleep_for(200ms);
    const auto before = sleeps();
    std::this_thread::sleep_for(500ms);
    CHECK(sleeps() < before + 10);  // this thread sleeps, too
}

TEST_CASE("removed stages leave nothing behind")
{
    // Threads that nobody joins are gone from /proc, but their stacks (8 MB each) are not.
    const auto megabytes = [] { return statusOf("/proc/self", "VmSize") / 1024; };
    const Within limit(60s);
    Pipeline p;
    auto input = p.inlet<u64>("in");
    const auto sink = p.stage("sink", Collect{});
    p.connect(input, sink);
    p.start();
    const auto edit = [&] {
        const auto extra = p.stage("extra", Hold{});
        p.insert(input, extra, sink);
        REQUIRE(input.push(1));
        p.remove(extra);
    };
    for(int i = 0; i < 50; ++i) edit();
    const auto before = megabytes();
    for(int i = 0; i < 500; ++i) edit();
    CHECK(megabytes() < before + 1000);
}

    #if defined(__GLIBC__)
TEST_CASE("a thread that cannot start is a failure of its stage")
{
    /// Makes every new thread ask for more stack than the address space has room for.
    struct HugeStacks
    {
        pthread_attr_t before{};

        HugeStacks()
        {
            pthread_getattr_default_np(&before);
            pthread_attr_t huge;
            pthread_attr_init(&huge);
            pthread_attr_setstacksize(&huge, std::size_t{1} << 46U);
            REQUIRE(pthread_setattr_default_np(&huge) == 0);
        }

        ~HugeStacks() { pthread_setattr_default_np(&before); }
    };
    const Within limit(20s);
    const HugeStacks hugeStacks;
    {
        Pipeline p;
        auto input = p.inlet<u64>("in");
        const auto src = p.source("src", Numbers{});
        const auto middle = p.stage("middle", Hold{});
        p.connect(src, middle);
        p.connect(input, middle);
        p.connect(middle, p.stage("sink", Collect{}));
        p.start();
        CHECK_THROWS_WITH(p.wait(), Catch::Matchers::StartsWith("stage 'src' failed: its thread did not start"));
        CHECK_FALSE(input.push(1));
    }
    // Nor does one that is added later.
    Pipeline p;
    p.start();
    p.stage("late", Hold{});
    CHECK(failedStage(p) == "late");
}
    #endif

#endif
