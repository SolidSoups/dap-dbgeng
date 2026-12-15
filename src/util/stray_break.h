#pragma once

#include <string_view>

namespace dap_dbgeng::util
{
// Classifies a 0x80000003 (break instruction) exception that reached the
// adapter's Exception callback. dbgeng reports a hit on one of its live
// breakpoints as a Breakpoint event, so an int3 that arrives as an exception is
// one of:
//   late_hit        a thread executed one of the adapter's int3s, but the event
//                   was still queued when the breakpoint was removed. The byte
//                   there is the original instruction again. Continued as
//                   handled it reruns that instruction; left unhandled after a
//                   detach it kills the target (editor crash, 2026-12-15).
//   engine_break_in the thread dbgeng's SetInterrupt injects
//                   (ntdll!DbgUiRemoteBreakin -> ntdll!DbgBreakPoint).
//   live_breakpoint an int3 at a live adapter breakpoint (not expected here).
//   user_int3       anything else: __debugbreak, ensure(), check(), DebugBreak().
//                   Always a real stop.
struct int3_facts
{
    bool is_live_breakpoint = false;     // the address is a breakpoint the engine has now
    bool was_adapter_breakpoint = false; // the adapter had a breakpoint there during this attach
    bool byte_is_int3 = false;           // the byte at the address is 0xCC now
    bool at_dbg_break_point = false;     // the address is ntdll!DbgBreakPoint
    bool from_remote_breakin = false;    // the return address is in ntdll!DbgUiRemoteBreakin
    bool stop_wanted = false;            // a pause or breakpoint update is waiting for a stop
};

enum class int3_kind
{
    live_breakpoint,
    late_hit,
    engine_break_in,
    user_int3,
};

constexpr int3_kind classify_int3(const int3_facts &f)
{
    // A live breakpoint wins over the removed set: an address removed and then
    // set again is a normal hit.
    if (f.is_live_breakpoint)
    {
        return int3_kind::live_breakpoint;
    }
    if (f.was_adapter_breakpoint && !f.byte_is_int3)
    {
        return int3_kind::late_hit;
    }
    if (f.at_dbg_break_point && f.from_remote_breakin)
    {
        return int3_kind::engine_break_in;
    }
    return int3_kind::user_int3;
}

// True when the adapter continues the event as handled instead of stopping.
// A late hit is never a stop the user asked for. An engine break-in is swallowed
// only when no pause, update or attach is waiting for one (the simple rule:
// counting outstanding interrupts wasn't needed, see debugger-dbgeng.md).
constexpr bool should_swallow_int3(const int3_facts &f)
{
    switch (classify_int3(f))
    {
    case int3_kind::late_hit:
        return true;
    case int3_kind::engine_break_in:
        return !f.stop_wanted;
    case int3_kind::live_breakpoint:
    case int3_kind::user_int3:
        return false;
    }
    return false;
}

constexpr std::string_view to_string(int3_kind kind)
{
    switch (kind)
    {
    case int3_kind::live_breakpoint:
        return "live-breakpoint";
    case int3_kind::late_hit:
        return "late-hit";
    case int3_kind::engine_break_in:
        return "engine-break-in";
    case int3_kind::user_int3:
        return "user-int3";
    }
    return "?";
}
} // namespace dap_dbgeng::util
