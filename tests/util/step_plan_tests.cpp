#include "util/step_plan.h"

#include <gtest/gtest.h>

#include <map>

using namespace dap_dbgeng::util;

namespace
{
step_facts facts(step_kind kind, int depth, bool on_start_line = false, bool callee_has_source = true)
{
    step_facts f;
    f.kind = kind;
    f.depth = depth;
    f.on_start_line = on_start_line;
    f.callee_has_source = callee_has_source;
    return f;
}

// Instructions at 100 (3 bytes), 103 (1 byte), 104 (5 bytes), 109 (3 bytes).
std::uint64_t next(std::uint64_t at)
{
    const std::map<std::uint64_t, std::uint64_t> code{{100, 103}, {103, 104}, {104, 109}, {109, 112}};
    const auto found = code.find(at);
    return found == code.end() ? 0 : found->second;
}
} // namespace

TEST(StepPlanTests, AFrameThatIsntFoundIsNeverGuessed)
{
    for (const step_kind kind : {step_kind::into, step_kind::over, step_kind::out})
    {
        step_facts f = facts(kind, -1);
        EXPECT_EQ(plan_step(f), step_pickup::lost);
        f.returned = true;
        EXPECT_EQ(plan_step(f), step_pickup::done_here);
    }
}

TEST(StepPlanTests, StepOverComesBackToItsOwnFrame)
{
    EXPECT_EQ(plan_step(facts(step_kind::over, 0, true)), step_pickup::again_here);
    EXPECT_EQ(plan_step(facts(step_kind::over, 0, false)), step_pickup::done_here);
    EXPECT_EQ(plan_step(facts(step_kind::over, 1)), step_pickup::again_in_frame);
    EXPECT_EQ(plan_step(facts(step_kind::over, 7, true)), step_pickup::again_in_frame); // the same line, deeper
}

TEST(StepPlanTests, StepInStaysInTheFunctionItEntered)
{
    EXPECT_EQ(plan_step(facts(step_kind::into, 0, true)), step_pickup::again_here);
    EXPECT_EQ(plan_step(facts(step_kind::into, 1)), step_pickup::done_here);
    EXPECT_EQ(plan_step(facts(step_kind::into, 3)), step_pickup::done_in_callee);
    EXPECT_EQ(plan_step(facts(step_kind::into, 1, false, false)), step_pickup::again_in_frame);
}

TEST(StepPlanTests, StepOutEndsInTheCaller)
{
    EXPECT_EQ(plan_step(facts(step_kind::out, 0, true)), step_pickup::done_in_caller);
    EXPECT_EQ(plan_step(facts(step_kind::out, 2)), step_pickup::done_in_caller);
}

TEST(StepPlanTests, AQueuedInt3IsOneByteBack)
{
    EXPECT_EQ(true_instruction(100, 100, next), 100u);
    EXPECT_EQ(true_instruction(100, 104, next), 104u); // after a one-byte instruction, but a start itself
    EXPECT_EQ(true_instruction(100, 101, next), 100u); // an int3 over the instruction at 100
    EXPECT_EQ(true_instruction(100, 105, next), 104u);
    EXPECT_EQ(true_instruction(100, 102, next), std::nullopt); // neither starts an instruction
    EXPECT_EQ(true_instruction(100, 107, next), std::nullopt);
    EXPECT_EQ(true_instruction(100, 120, next), std::nullopt); // can't be read that far
}
