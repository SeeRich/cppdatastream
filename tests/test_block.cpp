#include "support.hpp"

#include <catch2/catch_test_macros.hpp>

TEST_CASE("makeMut writes in place only for a single handle")
{
    Block<std::vector<int>> block(std::vector<int>(1000, 1));
    const auto* data = block->data();
    block.makeMut()[0] = 2;
    CHECK(block->data() == data);

    const Block<std::vector<int>> other = block;
    CHECK(other.sameAs(block));
    block.makeMut()[0] = 3;
    CHECK(block->data() != data);
    CHECK((*block)[0] == 3);
    CHECK((*other)[0] == 2);
}

TEST_CASE("take moves the data out when it can")
{
    Block<std::vector<int>> block(std::vector<int>(1000, 1));
    const auto* data = block->data();
    const auto copy = block;
    CHECK(std::move(block).take().data() != data);
    CHECK_FALSE(static_cast<bool>(block));

    auto last = copy;
    CHECK(copy->data() == data);
    CHECK(std::move(last).take().data() != data);
    CHECK(copy.unique());
}

TEST_CASE("a block can hold a type that is neither copyable nor movable")
{
    struct Pinned
    {
        explicit Pinned(int v) : value(v) {}

        Pinned(const Pinned&) = delete;
        Pinned& operator=(const Pinned&) = delete;
        int value;
    };
    const auto block = Block<Pinned>::make(7);
    const auto other = block;
    CHECK(other->value == 7);
}

TEST_CASE("a payload that can only be moved can be taken out of its last handle")
{
    auto block = Block<std::unique_ptr<int>>::make(std::make_unique<int>(7));
    auto reader = block;
    CHECK_FALSE(std::move(block).tryTake().has_value());
    REQUIRE(block);  // NOLINT(bugprone-use-after-move): it keeps the handle then
    reader = std::move(block);
    const auto value = std::move(reader).tryTake();
    REQUIRE(value.has_value());
    CHECK(**value == 7);
    CHECK_FALSE(static_cast<bool>(reader));  // NOLINT(bugprone-use-after-move)
}

TEST_CASE("a block can be made from 0 and nullptr")
{
    CHECK(*Block<double>(0) == 0.0);
    CHECK(*Block<std::shared_ptr<int>>(nullptr) == nullptr);
}
