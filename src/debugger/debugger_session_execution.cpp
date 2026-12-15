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
    stepping_ = false;
    const bool handled = std::exchange(resume_handled_, false);
    execute_debugger_command(handled ? "gh" : "g", "Could not continue execution");
}

void debugger_session::step_into()
{
    last_exception_.reset();
    stepping_ = true;
    execute_debugger_command("t", "Could not step into");
}

void debugger_session::step_over()
{
    last_exception_.reset();
    stepping_ = true;
    execute_debugger_command("p", "Could not step over");
}

void debugger_session::step_out()
{
    last_exception_.reset();
    stepping_ = true;
    execute_debugger_command("gu", "Could not step out");
}

void debugger_session::enable_instruction_stepping()
{
    throw_if_disposed();
    execute_debugger_command("l-t", "Could not enable instruction stepping");
}

namespace
{
constexpr std::int64_t kWaitSettleUs = 5000;

std::int64_t now_us()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
} // namespace

void debugger_session::interrupt()
{
    throw_if_disposed();
    // dbgeng crashes now and then (a null read inside WaitForEvent, dbgeng.dll+0x6f37e)
    // when SetInterrupt arrives while WaitForEvent is still starting up: about 1 in 5000
    // breakpoint edits right after each other (2026-12-15). Let the wait settle first.
    for (int i = 0; i < 50 && std::this_thread::get_id() != wait_thread_.load(); ++i)
    {
        const std::int64_t started = wait_started_us_.load();
        if (started != 0 && now_us() - started >= kWaitSettleUs)
        {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    // The one cross-thread-safe engine call: request an active interrupt (the
    // programmatic equivalent of Ctrl+Break). Works for user-mode and kernel.
    interrupt_sent_tick_.store(::GetTickCount64()); // before the call: the break-in clears it
    // E_UNEXPECTED now and then, in the moment the engine resumes the target or handles
    // an event (1 in some 200 fast breakpoint edits, 2026-12-15).
    HRESULT hr = control_->SetInterrupt(DEBUG_INTERRUPT_ACTIVE);
    for (int i = 0; hr == E_UNEXPECTED && i < 20; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        hr = control_->SetInterrupt(DEBUG_INTERRUPT_ACTIVE);
        spdlog::info("interrupt refused by the engine, tried again: {:#x}", static_cast<std::uint32_t>(hr));
    }
    if (FAILED(hr))
    {
        interrupt_sent_tick_.store(0);
    }
    check_hr(hr, "Could not interrupt target");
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

bool debugger_session::is_last_event_swallowed_int3()
{
    ULONG type = 0;
    ULONG process = 0;
    ULONG thread = 0;
    DEBUG_LAST_EVENT_INFO_EXCEPTION info{};
    ULONG used = 0;
    return SUCCEEDED(control_->GetLastEventInformation(&type, &process, &thread, &info, sizeof(info), &used, nullptr, 0,
                                                       nullptr)) &&
           type == DEBUG_EVENT_EXCEPTION && info.ExceptionRecord.ExceptionCode == 0x80000003u &&
           info.ExceptionRecord.ExceptionAddress == swallowed_address_;
}

void debugger_session::wait_for_event(std::uint32_t timeout)
{
    throw_if_disposed();
    HRESULT hr = S_OK;
    for (;;)
    {
        stopped_on_swallowed_int3_ = false;
        in_wait_for_event_.store(true);
        wait_thread_.store(std::this_thread::get_id());
        wait_started_us_.store(now_us());
        hr = control_->WaitForEvent(kWaitDefaultFlags, timeout);
        wait_started_us_.store(0);
        in_wait_for_event_.store(false);
        if (hr != S_OK || !stopped_on_swallowed_int3_)
        {
            break;
        }
        // An interrupt sent in this gap can get lost; the watchdog resends it.
        spdlog::info("the engine stopped on an int3 that was continued; resuming");
        check_hr(control_->SetExecutionStatus(DEBUG_STATUS_GO_HANDLED), "Could not resume after a stray int3");
    }
    // Detach instead of kill when the adapter exits. Without this, an adapter
    // crash or forced kill takes the target process down with it. Fails
    // harmlessly before the first process exists; dbgeng owns its own debug
    // object, so kernel32's DebugSetProcessKillOnExit does not cover it.
    (void)client_->AddProcessOptions(DEBUG_PROCESS_DETACH_ON_EXIT);
    check_hr(hr, "WaitForEvent failed");
    if (hr == S_FALSE)
    {
        // Timed out: the target still runs, but the engine's status is now BREAK
        // and a SetInterrupt would never arrive (8 of 8 lost, 2026-12-15).
        check_hr(control_->SetExecutionStatus(DEBUG_STATUS_GO), "Could not keep waiting after a timeout");
    }
}
} // namespace dap_dbgeng::debugger
