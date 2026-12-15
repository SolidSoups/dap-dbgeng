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
    last_exception_.reset();
    execute_debugger_command("g", "Could not continue execution");
}

void debugger_session::step_into()
{
    last_exception_.reset();
    execute_debugger_command("t", "Could not step into");
}

void debugger_session::step_over()
{
    last_exception_.reset();
    execute_debugger_command("p", "Could not step over");
}

void debugger_session::step_out()
{
    last_exception_.reset();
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
    check_hr(control_->SetInterrupt(DEBUG_INTERRUPT_ACTIVE), "Could not interrupt target");
    interrupts_sent_.fetch_add(1);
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
    facts.stop_wanted = first_break_in || (is_stop_wanted && is_stop_wanted());

    ULONG tid = 0;
    (void)system_objects_->GetCurrentThreadSystemId(&tid);
    const util::int3_kind kind = util::classify_int3(facts);
    const bool swallow = swallow_stray_int3s && util::should_swallow_int3(facts);
    spdlog::info("int3 {} tid {:#x} at {:#x} rip{:+d} byte {} live={} adapter_bp={} ret={} stop_wanted={} "
                 "interrupts_sent={} -> {}",
                 util::to_string(kind), tid, address, static_cast<long long>(rip - address),
                 byte_ok ? fmt::format("{:#04x}", byte) : std::string("?"), facts.is_live_breakpoint,
                 facts.was_adapter_breakpoint, return_symbol.empty() ? std::string("?") : return_symbol,
                 facts.stop_wanted, interrupts_sent_.load(), swallow ? "continue (handled)" : "stop");
    return swallow;
}

void debugger_session::wait_for_event(std::uint32_t timeout)
{
    throw_if_disposed();
    in_wait_for_event_.store(true);
    const HRESULT hr = control_->WaitForEvent(kWaitDefaultFlags, timeout);
    in_wait_for_event_.store(false);
    // Detach instead of kill when the adapter exits. Without this, an adapter
    // crash or forced kill takes the target process down with it. Fails
    // harmlessly before the first process exists; dbgeng owns its own debug
    // object, so kernel32's DebugSetProcessKillOnExit does not cover it.
    (void)client_->AddProcessOptions(DEBUG_PROCESS_DETACH_ON_EXIT);
    check_hr(hr, "WaitForEvent failed");
}
} // namespace dap_dbgeng::debugger
