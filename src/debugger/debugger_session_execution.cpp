#include "debugger/debugger_session.h"

#include "debugger/debugger_session_internal.h"

#include "util/stray_break.h"

#include <spdlog/spdlog.h>

namespace dap_dbgeng::debugger
{
// ---------------------------------------------------------------------------
// Execution
// ---------------------------------------------------------------------------
void debugger_session::continue_()
{
    // Resuming invalidates the captured exception; exceptionInfo must never
    // describe a previous stop.
    end_step();
    last_exception_.reset();
    stepping_ = false;
    const bool handled = std::exchange(resume_handled_, false);
    execute_debugger_command(handled ? "gh" : "g", "Could not continue execution");
}

void debugger_session::step_into()
{
    begin_step(util::step_kind::into);
    execute_debugger_command("t", "Could not step into");
}

void debugger_session::step_over()
{
    begin_step(util::step_kind::over);
    execute_debugger_command("p", "Could not step over");
}

void debugger_session::step_out()
{
    begin_step(util::step_kind::out);
    execute_debugger_command("gu", "Could not step out");
}

void debugger_session::enable_instruction_stepping()
{
    throw_if_disposed();
    execute_debugger_command("l-t", "Could not enable instruction stepping");
}

void debugger_session::interrupt()
{
    throw_if_disposed();
    // The one cross-thread-safe engine call: request an active interrupt (the
    // programmatic equivalent of Ctrl+Break). Works for user-mode and kernel.
    interrupt_sent_tick_.store(::GetTickCount64()); // before the call: the break-in clears it
    check_hr(control_->SetInterrupt(DEBUG_INTERRUPT_ACTIVE), "Could not interrupt target");
    const int sent = interrupts_sent_.fetch_add(1) + 1;
    spdlog::info("interrupt {} sent, waiting for events: {}", sent, in_wait_for_event_.load());
}

bool debugger_session::handle_stray_int3(std::uint64_t address)
{
    util::int3_facts facts;
    facts.was_adapter_breakpoint = adapter_breakpoint_addresses_.count(address) != 0;

    ULONG count = 0;
    if (SUCCEEDED(control_->GetNumberBreakpoints(&count)))
    {
        for (ULONG i = 0; i < count && !facts.is_live_breakpoint; ++i)
        {
            IDebugBreakpoint *bp = nullptr; // borrowed, not released
            ULONG64 offset = 0;
            ULONG flags = 0;
            if (SUCCEEDED(control_->GetBreakpointByIndex(i, &bp)) && bp != nullptr &&
                SUCCEEDED(bp->GetOffset(&offset)) && SUCCEEDED(bp->GetFlags(&flags)) &&
                (flags & DEBUG_BREAKPOINT_ENABLED) != 0 && offset == address)
            {
                facts.is_live_breakpoint = true;
            }
        }
    }

    unsigned char byte = 0;
    ULONG read = 0;
    const bool byte_ok = SUCCEEDED(data_spaces_->ReadVirtual(address, &byte, 1, &read)) && read == 1;
    facts.byte_is_int3 = byte_ok && byte == 0xCC;

    if (dbg_break_point_offset_ == 0)
    {
        ULONG64 offset = 0;
        if (SUCCEEDED(symbols_->GetOffsetByName("ntdll!DbgBreakPoint", &offset)))
        {
            dbg_break_point_offset_ = offset;
        }
    }
    facts.at_dbg_break_point = dbg_break_point_offset_ != 0 && address == dbg_break_point_offset_;

    ULONG64 rip = 0;
    ULONG64 rsp = 0;
    (void)registers_->GetInstructionOffset(&rip);
    (void)registers_->GetStackOffset(&rsp);
    std::string return_symbol;
    ULONG64 return_address = 0;
    if (rsp != 0 && SUCCEEDED(data_spaces_->ReadVirtual(rsp, &return_address, sizeof(return_address), &read)) &&
        read == sizeof(return_address))
    {
        char name[256] = {};
        ULONG name_size = 0;
        ULONG64 displacement = 0;
        if (SUCCEEDED(symbols_->GetNameByOffset(return_address, name, sizeof(name), &name_size, &displacement)))
        {
            return_symbol = name;
        }
    }
    facts.from_remote_breakin = return_symbol.find("DbgUiRemoteBreakin") != std::string::npos;
    // The first engine break-in of a session is the attach itself: always a stop.
    const bool first_break_in = facts.at_dbg_break_point && facts.from_remote_breakin && !first_break_in_seen_;
    if (first_break_in)
    {
        first_break_in_seen_ = true;
    }
    facts.stop_wanted = first_break_in || is_call_break_in_wanted() || (is_stop_wanted && is_stop_wanted());

    ULONG tid = 0;
    (void)system_objects_->GetCurrentThreadSystemId(&tid);
    const util::int3_kind kind = util::classify_int3(facts);
    last_int3_was_break_in_ = kind == util::int3_kind::engine_break_in;
    if (last_int3_was_break_in_)
    {
        interrupt_sent_tick_.store(0);
    }
    const bool swallow = swallow_stray_int3s && util::should_swallow_int3(facts);
    spdlog::info("int3 {} tid {:#x} at {:#x} rip{:+d} byte {} live={} adapter_bp={} ret={} stop_wanted={} "
                 "interrupts_sent={} -> {}",
                 util::to_string(kind), tid, address, static_cast<long long>(rip - address),
                 byte_ok ? fmt::format("{:#04x}", byte) : std::string("?"), facts.is_live_breakpoint,
                 facts.was_adapter_breakpoint, return_symbol.empty() ? std::string("?") : return_symbol,
                 facts.stop_wanted, interrupts_sent_.load(), swallow ? "continue (handled)" : "stop");
    return swallow;
}

// The engine's filter for 0x80000003 ("bpe") breaks on every int3, also when the
// Exception callback answers GO_HANDLED: a swallowed late hit or break-in left the
// target stopped while the client was told nothing (measured 2026-12-15: 19 of 25
// late hits; 0 of 60 with the filter off). The callback answers BREAK for every
// int3 that must stop, so nothing else depends on the filter.
void debugger_session::leave_int3_to_the_callback()
{
    if (!is_kernel_)
    {
        execute_debugger_command("sxd bpe", "Could not turn off the engine's int3 filter");
    }
}

// What the Exception callback answers for an int3 that is continued. While the engine steps it stops instead, and
// wait_for_event picks the step up again: continuing from the callback makes the engine drop its step without a word.
unsigned long debugger_session::continue_swallowed_int3() const
{
    return step_ && step_->engine_steps ? DEBUG_STATUS_BREAK : DEBUG_STATUS_GO_HANDLED;
}

// The same for an exception the program handles itself: it gets it as before, a hidden stop later. Without this another
// thread's C++ exceptions and thread names lost 33 of 200 steps.
unsigned long debugger_session::pass_exception_on(const EXCEPTION_RECORD64 &exception, unsigned long answer)
{
    if (!step_ || !step_->engine_steps || is_call_active())
    {
        return answer;
    }
    last_event_swallowed_ = true;
    swallowed_address_ = exception.ExceptionAddress;
    swallowed_code_ = exception.ExceptionCode;
    return DEBUG_STATUS_BREAK;
}

bool debugger_session::is_last_event_swallowed()
{
    ULONG type = 0;
    ULONG process = 0;
    ULONG thread = 0;
    DEBUG_LAST_EVENT_INFO_EXCEPTION info{};
    ULONG used = 0;
    return SUCCEEDED(control_->GetLastEventInformation(&type, &process, &thread, &info, sizeof(info), &used, nullptr, 0,
                                                       nullptr)) &&
           type == DEBUG_EVENT_EXCEPTION && info.ExceptionRecord.ExceptionCode == swallowed_code_ &&
           info.ExceptionRecord.ExceptionAddress == swallowed_address_;
}

void debugger_session::wait_for_event(std::uint32_t timeout)
{
    throw_if_disposed();
    HRESULT hr = S_OK;
    for (;;)
    {
        stopped_on_swallowed_int3_ = false;
        step_stop_ = step_stop::none;
        event_seen_ = false;
        in_wait_for_event_.store(true);
        hr = control_->WaitForEvent(kWaitDefaultFlags, timeout);
        in_wait_for_event_.store(false);
        if (hr == S_OK && step_ && (step_stop_ != step_stop::none || (stopped_on_swallowed_int3_ && step_->engine_steps)))
        {
            bool done = false;
            if (step_stop_ != step_stop::none)
            {
                done = finish_or_repeat_step();
            }
            else
            {
                resume_handled_ = std::exchange(swallowed_code_, 0u) == 0x80000003u;
                done = resume_silently();
            }
            if (!done)
            {
                continue;
            }
            if (on_break_hit)
            {
                on_break_hit();
            }
            break;
        }
        if (hr != S_OK || !stopped_on_swallowed_int3_)
        {
            break;
        }
        // An interrupt sent in this gap can get lost; the watchdog resends it.
        spdlog::info("the engine stopped on an int3 that was continued; resuming");
        check_hr(control_->SetExecutionStatus(DEBUG_STATUS_GO_HANDLED), "Could not resume after a stray int3");
    }
    if (step_end_wanted_)
    {
        end_step();
    }
    // Detach instead of kill when the adapter exits. Without this, an adapter
    // crash or forced kill takes the target process down with it. Fails
    // harmlessly before the first process exists; dbgeng owns its own debug
    // object, so kernel32's DebugSetProcessKillOnExit does not cover it.
    (void)client_->AddProcessOptions(DEBUG_PROCESS_DETACH_ON_EXIT);
    if (FAILED(hr))
    {
        ULONG status = 0;
        (void)control_->GetExecutionStatus(&status);
        spdlog::warn("WaitForEvent failed: {:#x}, engine status {}", static_cast<std::uint32_t>(hr), status);
    }
    check_hr(hr, "WaitForEvent failed");
    if (hr == S_FALSE)
    {
        // Timed out: the target still runs, but the engine's status is now BREAK
        // and a SetInterrupt would never arrive (8 of 8 lost, 2026-12-15).
        check_hr(control_->SetExecutionStatus(DEBUG_STATUS_GO), "Could not keep waiting after a timeout");
    }
}
} // namespace dap_dbgeng::debugger
