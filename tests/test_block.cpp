#include "support.hpp"

#include <catch2/catch_test_macros.hpp>

TEST_CASE("makeMut writes in place only for a single handle")
{
    Block<std::vector<int>> block(std::vector<int>(1000, 1));
    const auto* data = block->data();
    block.makeMut()[0] = 2;
    CHECK(block->data() == data);

    const Block<std::vector<int>> other = block;
    CHECK(&*other == &*block);
    block.makeMut()[0] = 3;
    CHECK(block->data() != data);
    CHECK((*block)[0] == 3);
    CHECK((*other)[0] == 2);
}

TEST_CASE("a payload that can only be moved can be taken out of its last handle")
{
    Block block(std::make_unique<int>(7));
    auto reader = block;
    CHECK_FALSE(std::move(block).tryTake().has_value());
    REQUIRE(**block == 7);  // NOLINT(bugprone-use-after-move): it keeps the handle then
    reader = std::move(block);
    const auto value = std::move(reader).tryTake();
    REQUIRE(value.has_value());
    CHECK(**value == 7);
}

TEST_CASE("a block can be made from 0 and nullptr")
{
    CHECK(*Block<double>(0) == 0.0);
    CHECK(*Block<std::shared_ptr<int>>(nullptr) == nullptr);
}
