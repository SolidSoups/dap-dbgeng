#include "debugger/debugger_session.h"

#include "debugger/debugger_session_internal.h"

#include <spdlog/spdlog.h>

#include <chrono>


namespace dap_dbgeng::debugger
{
// ---------------------------------------------------------------------------
// Detach / terminate
// ---------------------------------------------------------------------------
void debugger_session::detach_current_process()
{
    throw_if_disposed();
    detach_all_processes();
}

void debugger_session::detach_all_processes()
{
    throw_if_disposed();
    // Drop every breakpoint before letting the target go: a hardware
    // watchpoint left in the debug registers outlives the detach and freezes
    // the process when it fires with no debugger attached. `bc *` alone is
    // not enough - once a watchpoint has fired, the SDK dbgeng leaves the
    // debug registers armed in the thread contexts, so zero them on every
    // thread as well. Best effort.
    try
    {
        clear_all_breakpoints();
        if (!is_kernel_)
        {
            execute_command_with_output("~*e r dr7=0; r dr0=0; r dr1=0; r dr2=0; r dr3=0; r dr6=0",
                                        /*suppress_output_events=*/true);
        }
    }
    catch (...)
    {
    }
    if (!is_kernel_ && !adapter_breakpoint_addresses_.empty())
    {
        drain_late_hits_before_detach();
    }
    terminate_debuggee_on_dispose_ = false;
    try
    {
        check_hr(client_->DetachProcesses(), "Could not detach processes");
    }
    catch (...)
    {
        terminate_debuggee_on_dispose_ = true;
        throw;
    }
}

// A thread that executed one of our int3s just before `bc *` has its exception
// queued in the kernel. Detaching completes a queued event with no debugger:
// an int3 is then unhandled and the target dies (the editor's exit code 3,
// 2026-12-15). So before detaching, run the target until it has been quiet for
// 200 ms (capped at 2 s): queued late hits are continued as handled by the
// Exception callback, and anything that still stops it during the drain (the
// disconnect's own break-in, a real int3 from the user's code) is logged and
// continued too. Detaching at such a stop killed target_i3 in 3 of 6 runs; the
// user asked to detach, and the target surviving wins. Then detach from the
// running target (alive in every measured run).
void debugger_session::drain_late_hits_before_detach()
{
    const auto start = std::chrono::steady_clock::now();
    try
    {
        for (int round = 1;; ++round)
        {
            last_exception_.reset();
            execute_debugger_command("g", "Could not resume for the detach drain");
            const HRESULT hr = control_->WaitForEvent(DEBUG_WAIT_DEFAULT, 200);
            if (hr == S_FALSE)
            {
                // Keep the engine's status in step with the running target (see wait_for_event).
                (void)control_->SetExecutionStatus(DEBUG_STATUS_GO);
                spdlog::info("detach drain: quiet for 200 ms after {} round(s); detaching", round);
                return;
            }
            const auto last = last_exception_;
            spdlog::info("detach drain: round {} stopped by {} (WaitForEvent {:#x}); continuing it", round,
                         last ? fmt::format("exception {:#x} at {:#x}", last->code, last->address)
                              : std::string("a break"),
                         static_cast<std::uint32_t>(hr));
            if (FAILED(hr) || std::chrono::steady_clock::now() - start > std::chrono::seconds(2))
            {
                spdlog::info("detach drain: gave up after {} round(s); detaching anyway", round);
                return;
            }
        }
    }
    catch (...)
    {
        spdlog::info("detach drain: failed; detaching anyway");
    }
}

void debugger_session::terminate_current_process()
{
    throw_if_disposed();
    client_->EndSession(DEBUG_END_ACTIVE_TERMINATE);
    terminate_debuggee_on_dispose_ = false;
}

// ---------------------------------------------------------------------------
// Command execution + output capture
// ---------------------------------------------------------------------------
std::string debugger_session::execute_command_with_output(const std::string &command, bool suppress_output_events)
{
    throw_if_disposed();
    throw_if_null_or_whitespace(command, "command");

    begin_output_capture(suppress_output_events);
    try
    {
        execute_debugger_command(command, fmt::format("Could not execute debugger command '{}'", command));
        return end_output_capture();
    }
    catch (...)
    {
        discard_output_capture();
        throw;
    }
}

void debugger_session::execute_debugger_command(const std::string &command, const std::string &message)
{
    throw_if_disposed();
    check_hr(control_->Execute(DEBUG_OUTCTL_THIS_CLIENT, command.c_str(), DEBUG_EXECUTE_DEFAULT), message);
}

void debugger_session::begin_output_capture(bool suppress_output_events)
{
    std::lock_guard<std::mutex> lock(output_capture_sync_);
    if (output_capture_ != nullptr)
    {
        throw std::runtime_error("A debugger output capture is already in progress.");
    }
    output_capture_ = std::make_unique<std::string>();
    suppress_captured_output_forwarding_ = suppress_output_events;
}

std::string debugger_session::end_output_capture()
{
    std::lock_guard<std::mutex> lock(output_capture_sync_);
    std::string output = output_capture_ ? trim_end(*output_capture_) : std::string();
    output_capture_.reset();
    suppress_captured_output_forwarding_ = false;
    return output;
}

void debugger_session::discard_output_capture()
{
    std::lock_guard<std::mutex> lock(output_capture_sync_);
    output_capture_.reset();
    suppress_captured_output_forwarding_ = false;
}

void debugger_session::handle_output_received(const std::string &text)
{
    bool should_forward = true;
    {
        std::lock_guard<std::mutex> lock(output_capture_sync_);
        if (output_capture_ != nullptr)
        {
            output_capture_->append(text);
        }
        should_forward = output_capture_ == nullptr || !suppress_captured_output_forwarding_;
    }

    if (should_forward && on_output_received)
    {
        on_output_received(text);
    }
}
} // namespace dap_dbgeng::debugger
