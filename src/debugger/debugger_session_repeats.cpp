// Tells a breakpoint hit the engine reports twice from a real one.
//
// To resume a thread from a breakpoint the engine takes the int3 away and steps the thread over it. If another thread's
// event comes first, the thread hasn't moved, the int3 is put back, and the thread runs into it once more. That shows at
// the first event after the resume: the thread is still at the breakpoint, with the same registers. A thread that came
// round a loop has normally run into the int3 again by then and reads one byte past it, also when the loop leaves every
// register the same. (It could be caught in the one instant before that; not seen in the tests, see repeats.py.)
//
// Not covered: the thread's own hit is the first event after its resume, with the same registers. A loop that counts in
// memory only looks exactly like that, so such a repeat is reported: better a line twice than a line lost.
#include "debugger/debugger_session.h"

#include "debugger/debugger_session_internal.h"

#include <spdlog/spdlog.h>

namespace dap_dbgeng::debugger
{
namespace
{
// Straight from Windows: switching the engine's current thread inside a callback isn't safe. Empty if unreadable.
std::vector<std::uint64_t> registers_of(ULONG thread_id, std::uint64_t &instruction)
{
    alignas(16) CONTEXT context = {};
    context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    const HANDLE thread = ::OpenThread(THREAD_GET_CONTEXT, FALSE, thread_id);
    const bool ok = thread != nullptr && ::GetThreadContext(thread, &context) != FALSE;
    if (thread != nullptr)
    {
        ::CloseHandle(thread);
    }
    if (!ok)
    {
        return {};
    }
    instruction = context.Rip;
    return {context.Rax, context.Rbx, context.Rcx, context.Rdx, context.Rsi, context.Rdi, context.Rbp, context.Rsp,
            context.R8,  context.R9,  context.R10, context.R11, context.R12, context.R13, context.R14, context.R15};
}
} // namespace

// At every event: has the thread that was resumed from a breakpoint left it?
void debugger_session::note_event()
{
    last_event_tick_.store(::GetTickCount64());
    if (!resumed_hit_)
    {
        return;
    }
    const thread_hit hit = *std::exchange(resumed_hit_, std::nullopt);
    ULONG event_thread = 0;
    std::uint64_t instruction = 0;
    if (FAILED(system_objects_->GetCurrentThreadSystemId(&event_thread)) || event_thread == hit.thread)
    {
        return;
    }
    const std::vector<std::uint64_t> registers = registers_of(hit.thread, instruction);
    if (instruction == hit.address && registers == hit.registers)
    {
        hits_to_come_again_[hit.thread] = hit;
    }
}

// The thread will leave its breakpoint another way: its next hit is a real one.
void debugger_session::forget_repeated_hit(ULONG thread)
{
    hits_to_come_again_.erase(thread);
    break_in_repeats_.forget(thread);
    if (resumed_hit_ && resumed_hit_->thread == thread)
    {
        resumed_hit_.reset();
    }
}

void debugger_session::forget_repeated_hits()
{
    hits_to_come_again_.clear();
    break_in_repeats_.forget_all();
    resumed_hit_.reset();
}

bool debugger_session::is_repeated_hit(std::uint64_t address)
{
    ULONG thread = 0;
    if (is_kernel_ || process_server_handle_ != 0 || FAILED(system_objects_->GetCurrentThreadSystemId(&thread)))
    {
        return false;
    }
    thread_hit hit{thread, address, general_registers()};
    const auto expected = hits_to_come_again_.find(thread);
    const bool repeated = expected != hits_to_come_again_.end() && expected->second.address == address &&
                          expected->second.registers == hit.registers;
    if (expected != hits_to_come_again_.end())
    {
        hits_to_come_again_.erase(expected);
    }
    resumed_hit_ = std::move(hit);
    if (repeated)
    {
        spdlog::debug("hit of thread {:#x} at {:#x} reported twice; continued", thread, address);
    }
    return repeated;
}

bool debugger_session::is_held_by_break_in(std::uint32_t breakpoint_id)
{
    if (!resumed_hit_) // this hit, as is_repeated_hit noted it; not for kernel and remote targets
    {
        return false;
    }
    const std::uint64_t break_in = break_in_on_its_way();
    if (break_in == 0)
    {
        log_dropped_hits();
    }
    return break_in_repeats_.should_drop({resumed_hit_->thread, breakpoint_id, resumed_hit_->address, resumed_hit_->registers}, break_in);
}

// The user saw a stop and goes on: every hit from here on is a new one. A break-in that got lost, or the second of a resent
// pair, no longer counts; when it arrives after all, the count stays at 0.
void debugger_session::start_hits_over()
{
    break_in_repeats_.forget_all();
    break_ins_out_.store(0);
}

void debugger_session::log_dropped_hits()
{
    if (const int dropped = break_in_repeats_.take_dropped(); dropped > 0)
    {
        spdlog::debug("{} repeated hits dropped while a break-in was on its way", dropped);
    }
}

// While the engine steps another thread, going on from the callback would lose the step.
unsigned long debugger_session::continue_repeated_hit()
{
    if (!step_ || !step_->engine_steps || is_call_active())
    {
        return DEBUG_STATUS_GO;
    }
    stopping_on_repeat_ = true;
    swallowed_code_ = 0; // resume with a plain `g`
    return DEBUG_STATUS_BREAK;
}
} // namespace dap_dbgeng::debugger
