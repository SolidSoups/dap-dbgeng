#include "debugger/debugger_session.h"

#include "debugger/debugger_session_internal.h"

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
