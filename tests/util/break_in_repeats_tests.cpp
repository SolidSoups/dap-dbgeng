#include "util/break_in_repeats.h"

#include <gtest/gtest.h>

using dap_dbgeng::util::break_in_repeats;

namespace
{
const break_in_repeats::hit kHit{1, 7, 0x1000, {1, 2, 3}};
}

TEST(BreakInRepeats, DropsNothingWithoutABreakIn)
{
    break_in_repeats repeats;
    for (int i = 0; i < 5; ++i)
    {
        EXPECT_FALSE(repeats.should_drop(kHit, 0));
    }
}

TEST(BreakInRepeats, LetsOneThroughThenDrops)
{
    break_in_repeats repeats;
    EXPECT_FALSE(repeats.should_drop(kHit, 0));
    EXPECT_FALSE(repeats.should_drop(kHit, 5));
    EXPECT_TRUE(repeats.should_drop(kHit, 5));
    EXPECT_TRUE(repeats.should_drop(kHit, 5));
    EXPECT_EQ(repeats.take_dropped(), 2);
    EXPECT_EQ(repeats.take_dropped(), 0);
}

TEST(BreakInRepeats, EndsWithTheBreakIn)
{
    break_in_repeats repeats;
    for (int i = 0; i < 4; ++i)
    {
        repeats.should_drop(kHit, 5);
    }
    EXPECT_FALSE(repeats.should_drop(kHit, 0)); // arrived, failed or given up
    EXPECT_FALSE(repeats.should_drop(kHit, 0));
    EXPECT_FALSE(repeats.should_drop(kHit, 9)); // the next one starts over
    EXPECT_TRUE(repeats.should_drop(kHit, 9));
}

TEST(BreakInRepeats, AnotherAddressOrRegistersStartOver)
{
    for (const break_in_repeats::hit other : {break_in_repeats::hit{1, 7, 0x2000, {1, 2, 3}}, {1, 7, 0x1000, {1, 2, 4}}})
    {
        break_in_repeats repeats;
        repeats.should_drop(kHit, 5);
        repeats.should_drop(kHit, 5);
        EXPECT_FALSE(repeats.should_drop(other, 5));
        EXPECT_FALSE(repeats.should_drop(kHit, 5));
        EXPECT_FALSE(repeats.should_drop(kHit, 5));
        EXPECT_TRUE(repeats.should_drop(kHit, 5));
    }
}

TEST(BreakInRepeats, ThreadsAreApart)
{
    break_in_repeats repeats;
    break_in_repeats::hit other = kHit;
    other.thread = 2;
    for (int i = 0; i < 2; ++i)
    {
        EXPECT_FALSE(repeats.should_drop(kHit, 5));
        EXPECT_FALSE(repeats.should_drop(other, 5));
    }
    repeats.forget(1); // the user saw a stop of this one
    EXPECT_FALSE(repeats.should_drop(kHit, 5));
    EXPECT_TRUE(repeats.should_drop(other, 5));
    repeats.forget_all();
    EXPECT_FALSE(repeats.should_drop(other, 5));
}

TEST(BreakInRepeats, BreakpointsAtOneAddressAreApart)
{
    break_in_repeats repeats;
    for (std::uint32_t id = 1; id <= 4; ++id)
    {
        EXPECT_FALSE(repeats.should_drop({1, id, 0x1000, {1}}, 5));
    }
}
