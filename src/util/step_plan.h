#pragma once

#include <cstdint>
#include <optional>

namespace dap_dbgeng::util
{
// Where a step is picked up again after a breakpoint hit that didn't stop (a logpoint, a false condition) made the
// engine forget it. Only the decision; debugger_session_step.cpp collects the facts and acts on it.
enum class step_kind
{
    into,
    over,
    out,
};

struct step_facts
{
    step_kind kind = step_kind::over;
    // How many calls the thread is inside the frame the step started in: 0 = in it, -1 = not on the stack.
    int depth = -1;
    bool returned = false;          // the stack pointer is above that frame: it has returned
    bool on_start_line = false;     // the thread's instruction still belongs to the line the step started on
    bool callee_has_source = false; // depth > 0: the function called from the start frame has source lines
};

enum class step_pickup
{
    lost,           // unknown: never put a breakpoint on a guess
    done_here,      // the step is complete where the thread is
    again_here,     // issue the step again from where the thread is
    again_in_frame, // run to the return into the start frame, then issue the step again
    done_in_callee, // step in, already deeper than the entered function: stop at the return into that one
    done_in_caller, // step out: stop at the return into the caller
};

constexpr step_pickup plan_step(const step_facts &f)
{
    if (f.depth < 0)
    {
        return f.returned ? step_pickup::done_here : step_pickup::lost;
    }
    if (f.kind == step_kind::out)
    {
        return step_pickup::done_in_caller;
    }
    if (f.depth == 0)
    {
        return f.on_start_line ? step_pickup::again_here : step_pickup::done_here;
    }
    if (f.kind == step_kind::into && f.callee_has_source)
    {
        return f.depth == 1 ? step_pickup::done_here : step_pickup::done_in_callee;
    }
    return step_pickup::again_in_frame;
}

// The address a thread really is at. A thread that ran into an int3 whose event is still queued reads one past it, in
// the middle of an instruction; a breakpoint put there corrupts the thread. `next` gives the address after the
// instruction at an address, or 0. Empty: neither address starts an instruction, so nothing may be put there.
template <typename Next>
std::optional<std::uint64_t> true_instruction(std::uint64_t function_start, std::uint64_t address, Next next)
{
    std::uint64_t at = function_start;
    std::uint64_t previous = 0;
    while (at != 0 && at < address)
    {
        previous = at;
        at = next(at);
    }
    if (at == address)
    {
        return address;
    }
    if (at != 0 && previous == address - 1)
    {
        return previous;
    }
    return std::nullopt;
}
} // namespace dap_dbgeng::util
