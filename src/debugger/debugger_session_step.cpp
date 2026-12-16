// Finishes a step that a breakpoint hit without a stop interrupted.
//
// The engine forgets its step (p, t, gu) at every break, and a logpoint or a false condition is a break. So the step is
// remembered here, and when such a hit comes in while the engine's step is under way, a one-shot breakpoint for the
// stepping thread is put where the step can be picked up. See docs/unreal/development.md.
#include "debugger/debugger_session.h"

#include "debugger/debugger_session_internal.h"

#include <spdlog/spdlog.h>

namespace dap_dbgeng::debugger
{
namespace
{
// Far from the numbers the engine hands out, so it never takes over the number of a removed user breakpoint.
constexpr ULONG kStepBreakpointId = 60000;
} // namespace

std::uint64_t debugger_session::stack_pointer() const
{
    ULONG64 value = 0;
    (void)registers_->GetStackOffset(&value);
    return value;
}

std::uint64_t debugger_session::instruction_pointer() const
{
    ULONG64 value = 0;
    (void)registers_->GetInstructionOffset(&value);
    return value;
}

std::vector<std::uint64_t> debugger_session::general_registers() const
{
    std::vector<std::uint64_t> values;
    for (const char *name : {"rax", "rbx", "rcx", "rdx", "rsi", "rdi", "rbp", "rsp", "r8", "r9", "r10", "r11", "r12",
                             "r13", "r14", "r15"})
    {
        ULONG index = 0;
        DEBUG_VALUE value = {};
        if (SUCCEEDED(registers_->GetIndexByName(name, &index)) && SUCCEEDED(registers_->GetValue(index, &value)))
        {
            values.push_back(value.I64);
        }
    }
    return values;
}

std::pair<std::string, std::uint32_t> debugger_session::line_at(std::uint64_t address) const
{
    char file[MAX_PATH] = {};
    ULONG line = 0;
    if (FAILED(symbols_->GetLineByOffset(address, &line, file, sizeof(file), nullptr, nullptr)))
    {
        return {};
    }
    return {file, line};
}

std::vector<DEBUG_STACK_FRAME> debugger_session::walk_stack(std::uint64_t instruction, std::uint32_t most) const
{
    std::vector<DEBUG_STACK_FRAME> frames(most);
    ULONG filled = 0;
    if (FAILED(control_->GetStackTrace(0, 0, instruction, frames.data(), most, &filled)))
    {
        filled = 0;
    }
    frames.resize(filled);
    return frames;
}

// An enabled code breakpoint of the user's at this address.
bool debugger_session::is_user_breakpoint_at(std::uint64_t address) const
{
    ULONG count = 0;
    (void)control_->GetNumberBreakpoints(&count);
    for (ULONG i = 0; i < count; ++i)
    {
        IDebugBreakpoint *bp = nullptr; // borrowed, not released
        ULONG id = 0;
        ULONG flags = 0;
        ULONG type = 0;
        ULONG processor = 0;
        ULONG64 offset = 0;
        if (SUCCEEDED(control_->GetBreakpointByIndex(i, &bp)) && bp != nullptr && SUCCEEDED(bp->GetId(&id)) &&
            id != kStepBreakpointId && SUCCEEDED(bp->GetType(&type, &processor)) && type == DEBUG_BREAKPOINT_CODE &&
            SUCCEEDED(bp->GetFlags(&flags)) && (flags & DEBUG_BREAKPOINT_ENABLED) != 0 &&
            SUCCEEDED(bp->GetOffset(&offset)) && offset == address)
        {
            return true;
        }
    }
    return false;
}

// Called with the thread still where the user steps it from.
void debugger_session::begin_step(util::step_kind kind)
{
    end_step();
    last_exception_.reset();
    stepping_ = true;
    if (is_kernel_)
    {
        return;
    }
    pending_step s;
    s.kind = kind;
    s.command = kind == util::step_kind::into ? "t" : kind == util::step_kind::over ? "p" : "gu";
    const std::vector<DEBUG_STACK_FRAME> frames = walk_stack(0, 3);
    if (FAILED(system_objects_->GetCurrentThreadId(&s.engine_thread)) ||
        FAILED(system_objects_->GetCurrentThreadSystemId(&s.thread)) || frames.empty())
    {
        return;
    }
    forget_repeated_hit(s.thread);
    start_hits_over();
    // The stack pointer the caller has after the return: the same for the whole life of the frame, another one for
    // every level of a recursion.
    s.frame = frames.size() > 1 ? frames[1].StackOffset : 0;
    s.return_address = frames[0].ReturnOffset;
    s.address = instruction_pointer();
    s.stack = stack_pointer();
    s.line = line_at(s.address);
    s.registers = general_registers();
    ULONG level = 0;
    s.by_instruction =
        s.line.second == 0 || (SUCCEEDED(control_->GetCodeLevel(&level)) && level == DEBUG_LEVEL_ASSEMBLY);
    s.engine_steps = true;
    step_ = std::move(s);
}

void debugger_session::remove_step_breakpoint()
{
    IDebugBreakpoint *bp = nullptr;
    if (SUCCEEDED(control_->GetBreakpointById(kStepBreakpointId, &bp)) && bp != nullptr)
    {
        (void)control_->RemoveBreakpoint(bp);
    }
}

// A stop the user sees, or a new command: nothing is left to pick up.
void debugger_session::end_step()
{
    if (in_wait_for_event_.load())
    {
        step_end_wanted_ = true; // inside an engine callback: done once the wait has returned
        return;
    }
    step_end_wanted_ = false;
    if (!step_)
    {
        return;
    }
    const pending_step s = *std::exchange(step_, std::nullopt);
    remove_step_breakpoint();
    ULONG current = 0;
    if (!s.engine_steps || FAILED(system_objects_->GetCurrentThreadId(&current)) || current == s.engine_thread)
    {
        return;
    }
    // Another thread's stop cut the engine's step short. The thread may already have run into the engine's own hidden
    // breakpoint; its event comes after that one is gone and must count as a late hit.
    if (SUCCEEDED(system_objects_->SetCurrentThreadId(s.engine_thread)))
    {
        const std::uint64_t at = instruction_pointer();
        const std::optional<std::uint64_t> really = true_instruction_at(at);
        if (really && *really != at)
        {
            adapter_breakpoint_addresses_.insert(*really);
        }
        (void)system_objects_->SetCurrentThreadId(current);
    }
}

void debugger_session::lose_step(const char *why)
{
    spdlog::info("step lost: {}", why);
    end_step();
    if (on_output_received)
    {
        on_output_received("step lost, press pause\n");
    }
}

std::optional<std::uint64_t> debugger_session::true_instruction_at(std::uint64_t address) const
{
    ULONG64 start = 0;
    ULONG64 base = 0;
    IMAGE_RUNTIME_FUNCTION_ENTRY entry = {};
    ULONG size = 0;
    if (SUCCEEDED(symbols_->GetFunctionEntryByOffset(address, 0, &entry, sizeof(entry), &size)) &&
        size == sizeof(entry) && SUCCEEDED(symbols_->GetModuleByOffset(address, 0, nullptr, &base)))
    {
        start = base + entry.BeginAddress;
    }
    else
    {
        // A leaf function has no unwind data.
        char name[512] = {};
        ULONG64 into = 0;
        if (FAILED(symbols_->GetNameByOffset(address, name, sizeof(name), nullptr, &into)) || into > 0x1000)
        {
            return std::nullopt;
        }
        start = address - into;
    }
    if (start > address)
    {
        return std::nullopt;
    }
    return util::true_instruction(start, address, [this](std::uint64_t at) -> std::uint64_t {
        char text[512];
        ULONG64 next = 0;
        return SUCCEEDED(control_->Disassemble(at, 0, text, sizeof(text), nullptr, &next)) ? next : 0;
    });
}

// Step in goes through linker stubs (a jmp to the function), which have no source.
std::uint64_t debugger_session::follow_jumps(std::uint64_t address) const
{
    for (int i = 0; i < 4; ++i)
    {
        unsigned char code[6] = {};
        ULONG read = 0;
        std::int32_t distance = 0;
        if (FAILED(data_spaces_->ReadVirtual(address, code, sizeof(code), &read)) || read != sizeof(code))
        {
            break;
        }
        if (code[0] == 0xE9)
        {
            std::memcpy(&distance, code + 1, sizeof(distance));
            address += 5 + static_cast<std::int64_t>(distance);
        }
        else if (code[0] == 0xFF && code[1] == 0x25)
        {
            std::memcpy(&distance, code + 2, sizeof(distance));
            ULONG64 target = 0;
            if (FAILED(data_spaces_->ReadVirtual(address + 6 + static_cast<std::int64_t>(distance), &target,
                                                 sizeof(target), &read)) ||
                read != sizeof(target))
            {
                break;
            }
            address = target;
        }
        else
        {
            break;
        }
    }
    return address;
}

// Asked first by the Breakpoint callback. Empty: not about the step, handle the hit as usual.
std::optional<unsigned long> debugger_session::handle_breakpoint_for_step(std::uint32_t breakpoint_id,
                                                                          std::uint64_t address)
{
    ULONG thread = 0;
    if (!step_ || FAILED(system_objects_->GetCurrentThreadSystemId(&thread)) || thread != step_->thread)
    {
        // Set for the stepping thread only, so anything else is a leftover: the target must not stop on it.
        return breakpoint_id == kStepBreakpointId ? std::optional<unsigned long>(DEBUG_STATUS_GO) : std::nullopt;
    }
    pending_step &s = *step_;
    const std::uint64_t stack = stack_pointer();
    spdlog::debug("step {}: hit of breakpoint {} at {:#x} on its thread, start {:#x}, unmoved {}, same registers {}",
                  s.command, breakpoint_id, address, s.address, s.unmoved, general_registers() == s.registers);
    if (breakpoint_id == kStepBreakpointId)
    {
        if (stack < s.least_stack || is_call_active())
        {
            return DEBUG_STATUS_GO; // an inner level of a recursion
        }
        step_stop_ = step_stop::picked_up;
    }
    else if (s.unmoved && address == s.address && stack == s.stack && s.start_repeats_left > 0 &&
             general_registers() == s.registers)
    {
        if (is_call_active())
        {
            return DEBUG_STATUS_GO; // the thread is frozen; the step is picked up again after the call
        }
        --s.start_repeats_left;
        step_stop_ = step_stop::at_start; // the breakpoint the step starts from, reported once more
    }
    else
    {
        if (s.kind == util::step_kind::out && s.engine_steps && address == s.return_address && stack >= s.frame &&
            !is_user_breakpoint_at(address))
        {
            return DEBUG_STATUS_BREAK; // the engine's own breakpoint for gu: the step is done, and reported as a step
        }
        return std::nullopt;
    }
    return DEBUG_STATUS_BREAK;
}

// The engine called a step over a line complete in the middle of that line. It does so now and then, one instruction on,
// when the step before ended at a breakpoint of ours (5 of 88 steps in the editor).
bool debugger_session::is_step_unfinished() const
{
    ULONG thread = 0;
    return step_ && step_->engine_steps && !event_seen_ && !is_call_active() && step_->kind != util::step_kind::out &&
           !step_->by_instruction && SUCCEEDED(system_objects_->GetCurrentThreadSystemId(&thread)) &&
           thread == step_->thread && stack_pointer() == step_->stack && instruction_pointer() != step_->address &&
           line_at(instruction_pointer()) == step_->line;
}

// The engine stopped at a breakpoint of the step itself. Returns true when the step is done.
bool debugger_session::finish_or_repeat_step()
{
    const step_stop stop = std::exchange(step_stop_, step_stop::none);
    if (stop == step_stop::at_start)
    {
        if (step_->kind == util::step_kind::out && !step_->engine_steps)
        {
            execute_debugger_command("g", "Could not continue the step"); // its breakpoint is at the return already
            return false;
        }
    }
    else if (stop == step_stop::unfinished)
    {
        spdlog::debug("step {}: ended on its own line at {:#x}, issued again", step_->command, instruction_pointer());
    }
    else if (step_->done_there || (!step_->by_instruction && line_at(instruction_pointer()) != step_->line))
    {
        // The return address of a call that returns nothing is the next line already.
        return true;
    }
    repeat_step();
    return false;
}

void debugger_session::repeat_step()
{
    remove_step_breakpoint();
    step_->engine_steps = true;
    stepping_ = true;
    execute_debugger_command(step_->command, "Could not continue the step");
}

// Resumes after a stop the user doesn't see. Returns true when a pending step turns out to be complete: the target then
// stays stopped, on the stepping thread, and the caller reports it.
bool debugger_session::resume_silently(bool breakpoints_changed)
{
    last_exception_.reset();
    // Plain `g` leaves an exception to the program, unless it is an int3.
    const char *go = std::exchange(resume_handled_, false) ? "gh" : "g";
    if (step_)
    {
        ULONG event_thread = 0;
        check_hr(system_objects_->GetCurrentThreadId(&event_thread), "Could not read the current thread");
        const pending_step &s = *step_;
        const bool at_awaited_breakpoint = s.on_user_breakpoint && event_thread == s.engine_thread &&
                                           instruction_pointer() == s.pickup && stack_pointer() >= s.least_stack;
        // While the engine doesn't step, the breakpoint that picks the step up stays good.
        if (s.engine_steps || s.call_returned || breakpoints_changed || at_awaited_breakpoint)
        {
            switch (plan_pickup(event_thread))
            {
            case pickup_result::finished:
                return true;
            case pickup_result::repeated:
                return false;
            case pickup_result::waiting:
                break;
            }
        }
    }
    stepping_ = step_.has_value();
    execute_debugger_command(go, "Could not continue execution");
    return false;
}

debugger_session::pickup_result debugger_session::plan_pickup(std::uint32_t event_thread)
{
    pending_step &s = *step_;
    remove_step_breakpoint();
    s.on_user_breakpoint = false;
    const auto give_up = [&](const char *why) {
        (void)system_objects_->SetCurrentThreadId(event_thread);
        lose_step(why);
        return pickup_result::waiting;
    };
    if (s.call_returned || is_call_left_on(s.thread))
    {
        return give_up("a logpoint's function call was left running on its thread");
    }
    if (FAILED(system_objects_->SetCurrentThreadId(s.engine_thread)))
    {
        return give_up("its thread has ended");
    }
    s.engine_steps = false;
    const std::uint64_t read = instruction_pointer();
    const std::uint64_t stack = stack_pointer();
    const bool is_event = event_thread == s.engine_thread;
    const std::optional<std::uint64_t> really = is_event ? std::optional(read) : true_instruction_at(read);
    const std::uint64_t here = really.value_or(read);

    util::step_facts facts;
    facts.kind = s.kind;
    facts.returned = s.frame != 0 && stack >= s.frame && stack - s.frame < 0x100000;
    std::vector<DEBUG_STACK_FRAME> frames;
    for (const std::uint32_t most : {64u, 1024u})
    {
        if (s.frame == 0 || facts.returned || facts.depth >= 0)
        {
            break;
        }
        frames = walk_stack(here, most);
        for (std::size_t i = 0; i + 1 < frames.size() && facts.depth < 0; ++i)
        {
            if (frames[i + 1].StackOffset == s.frame)
            {
                facts.depth = static_cast<int>(i);
            }
        }
    }
    facts.on_start_line = s.by_instruction ? here == s.address && stack == s.stack : line_at(here) == s.line;
    const std::size_t depth = static_cast<std::size_t>(std::max(facts.depth, 0));
    std::uint64_t entered = 0; // step in: where the thread will be once it is through a linker stub
    if (depth > 0 && s.kind == util::step_kind::into)
    {
        facts.callee_has_source = s.by_instruction || line_at(frames[depth - 1].InstructionOffset).second != 0;
        if (!facts.callee_has_source && depth == 1)
        {
            const std::uint64_t target = follow_jumps(here);
            entered = target != here && line_at(target).second != 0 ? target : 0;
        }
    }
    s.unmoved = here == s.address && stack == s.stack && general_registers() == s.registers;

    const util::step_pickup pickup = util::plan_step(facts);
    s.pickup = here;
    s.least_stack = stack;
    s.done_there = true;
    switch (pickup)
    {
    case util::step_pickup::lost:
        return give_up("the frame it started in isn't on the stack");
    case util::step_pickup::done_here:
        break;
    case util::step_pickup::again_here:
        s.done_there = false;
        break;
    case util::step_pickup::again_in_frame:
        if (entered != 0)
        {
            s.pickup = entered;
            break;
        }
        s.pickup = frames[depth - 1].ReturnOffset;
        s.least_stack = frames[depth].StackOffset;
        s.done_there = s.by_instruction;
        break;
    case util::step_pickup::done_in_callee:
        s.pickup = frames[depth - 2].ReturnOffset;
        s.least_stack = frames[depth - 1].StackOffset;
        break;
    case util::step_pickup::done_in_caller:
        s.pickup = s.return_address;
        s.least_stack = s.frame;
        break;
    }
    spdlog::debug("step {}: thread {:#x} {} calls deep at {:#x}{}, plan {}, pick up at {:#x}, done there {}", s.command,
                  s.thread, facts.depth, here, here == read ? "" : " (queued int3)", static_cast<int>(pickup), s.pickup,
                  s.done_there);
    if (s.pickup == 0)
    {
        return give_up("no return address");
    }
    if (s.pickup == here)
    {
        if (is_event)
        {
            // Stopped right there: no breakpoint needed.
            if (s.done_there)
            {
                return pickup_result::finished;
            }
            repeat_step();
            return pickup_result::repeated;
        }
        if (!really)
        {
            return give_up("its thread isn't at the start of an instruction");
        }
    }
    adapter_breakpoint_addresses_.insert(s.pickup);
    // A breakpoint of the user's there brings the thread back itself, and keeps its own condition and message. A second
    // one under a thread that stands on the first corrupted the thread (2026-12-16).
    s.on_user_breakpoint = is_user_breakpoint_at(s.pickup);
    if (!s.on_user_breakpoint)
    {
        IDebugBreakpoint *bp = nullptr;
        if (FAILED(control_->AddBreakpoint(DEBUG_BREAKPOINT_CODE, kStepBreakpointId, &bp)) || bp == nullptr ||
            FAILED(bp->SetOffset(s.pickup)) || FAILED(bp->SetMatchThreadId(s.engine_thread)) ||
            FAILED(bp->AddFlags(DEBUG_BREAKPOINT_ENABLED)))
        {
            return give_up("the engine refused the breakpoint");
        }
    }
    (void)system_objects_->SetCurrentThreadId(event_thread);
    return pickup_result::waiting;
}
} // namespace dap_dbgeng::debugger
