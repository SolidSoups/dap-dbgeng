// Unit tests for the stray int3 classifier (util/stray_break.h): which
// 0x80000003 exceptions the adapter continues and which stop.
#include <gtest/gtest.h>

#include "util/stray_break.h"

namespace
{
using dap_dbgeng::util::classify_int3;
using dap_dbgeng::util::int3_facts;
using dap_dbgeng::util::int3_kind;
using dap_dbgeng::util::should_swallow_int3;

int3_facts late_hit()
{
    int3_facts f;
    f.was_adapter_breakpoint = true;
    f.byte_is_int3 = false; // the original instruction is back
    return f;
}

int3_facts break_in()
{
    int3_facts f;
    f.at_dbg_break_point = true;
    f.from_remote_breakin = true;
    f.byte_is_int3 = true;
    return f;
}

TEST(StrayBreak, LateHitOnRemovedBreakpointIsContinued)
{
    EXPECT_EQ(classify_int3(late_hit()), int3_kind::late_hit);
    EXPECT_TRUE(should_swallow_int3(late_hit()));
}

TEST(StrayBreak, LateHitIsContinuedEvenWhileAStopIsWanted)
{
    int3_facts f = late_hit();
    f.stop_wanted = true; // a pause's own break-in still comes; this hit is not it
    EXPECT_TRUE(should_swallow_int3(f));
}

TEST(StrayBreak, ReAddedBreakpointIsANormalHit)
{
    int3_facts f = late_hit();
    f.is_live_breakpoint = true; // removed, then set again at the same address
    EXPECT_EQ(classify_int3(f), int3_kind::live_breakpoint);
    EXPECT_FALSE(should_swallow_int3(f));
}

TEST(StrayBreak, Int3StillInMemoryAtAnOldAddressStops)
{
    int3_facts f = late_hit();
    f.byte_is_int3 = true; // a real int3 sits there now: not ours to hide
    EXPECT_EQ(classify_int3(f), int3_kind::user_int3);
    EXPECT_FALSE(should_swallow_int3(f));
}

TEST(StrayBreak, UserDebugBreakAlwaysStops)
{
    int3_facts f;
    f.byte_is_int3 = true; // __debugbreak, ensure(), check()
    EXPECT_EQ(classify_int3(f), int3_kind::user_int3);
    EXPECT_FALSE(should_swallow_int3(f));
    f.stop_wanted = true;
    EXPECT_FALSE(should_swallow_int3(f));
}

TEST(StrayBreak, WantedEngineBreakInStops)
{
    int3_facts f = break_in();
    f.stop_wanted = true; // pause, update, attach or the detach drain waits for it
    EXPECT_EQ(classify_int3(f), int3_kind::engine_break_in);
    EXPECT_FALSE(should_swallow_int3(f));
}

TEST(StrayBreak, ExtraEngineBreakInIsContinued)
{
    EXPECT_EQ(classify_int3(break_in()), int3_kind::engine_break_in);
    EXPECT_TRUE(should_swallow_int3(break_in()));
}

TEST(StrayBreak, DbgBreakPointWithoutRemoteBreakinStops)
{
    int3_facts f = break_in();
    f.from_remote_breakin = false; // a user's own call to DbgBreakPoint()
    EXPECT_EQ(classify_int3(f), int3_kind::user_int3);
    EXPECT_FALSE(should_swallow_int3(f));
}
} // namespace
