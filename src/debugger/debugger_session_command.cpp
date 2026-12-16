#include "debugger/debugger_session.h"

#include "debugger/debugger_session_internal.h"

#include <condition_variable>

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
    if (detached_)
    {
        return;
    }
    if (detach_without_engine())
    {
        detached_ = true;
        terminate_debuggee_on_dispose_ = false;
        resume_target_left_suspended();
        return;
    }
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
    if (!is_kernel_ && (!adapter_breakpoint_addresses_.empty() || interrupt_sent_tick_.load() != 0))
    {
        drain_late_hits_before_detach();
    }
    terminate_debuggee_on_dispose_ = false;
    try
    {
        const std::lock_guard<std::mutex> lock(engine_resume_gate_); // the detach resumes the target
        check_hr(client_->DetachProcesses(), "Could not detach processes");
    }
    catch (...)
    {
        terminate_debuggee_on_dispose_ = !detach_debuggee_on_dispose_; // an attached program outlives us
        throw;
    }
    detached_ = true;
    resume_target_left_suspended();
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
    using clock = std::chrono::steady_clock;
    constexpr auto kQuiet = std::chrono::milliseconds(200);
    constexpr auto kLimit = std::chrono::seconds(2);
    // WaitForEvent's own timeout starts again with every debug event, and an editor sends debug output, thread and
    // exception events all the time: one event every 16 ms kept this waiting forever. So quiet means no int3 and no
    // stop, measured here, and at the limit the wait is ended from outside, with the target running.
    std::mutex gate;
    std::condition_variable ended;
    bool done = false;
    std::thread limit([&]() {
        std::unique_lock<std::mutex> lock(gate);
        if (!ended.wait_for(lock, kLimit, [&]() { return done; }))
        {
            // Not SetInterrupt, see debugger_session_break_in.cpp. The Exception callback stops at any int3 now.
            drain_over_.store(true);
            try
            {
                send_break_in();
            }
            catch (const std::exception &exception)
            {
                spdlog::warn("detach drain: {}", exception.what());
            }
        }
    });
    const auto start = clock::now();
    auto last_stop = start;
    int stops = 0;
    try
    {
        execute_debugger_command("g", "Could not resume for the detach drain");
        for (;;)
        {
            last_exception_.reset();
            last_event_swallowed_ = false;
            const HRESULT hr = wait_in_engine(DEBUG_WAIT_DEFAULT, 10);
            const auto now = clock::now();
            if ((hr == S_OK && drain_over_.load()) || (hr == S_FALSE && now - start > kLimit))
            {
                const bool int3 = hr == S_OK && last_exception_ && last_exception_->code == 0x80000003u;
                (void)control_->SetExecutionStatus(int3 ? DEBUG_STATUS_GO_HANDLED : DEBUG_STATUS_GO);
                spdlog::info("detach drain: still {} stops after 2 s; detaching anyway", stops);
                break;
            }
            if (FAILED(hr))
            {
                spdlog::info("detach drain: WaitForEvent {:#x}; detaching anyway", static_cast<std::uint32_t>(hr));
                break;
            }
            if (last_event_swallowed_ || hr == S_OK)
            {
                last_stop = now;
            }
            if (hr == S_OK)
            {
                ++stops;
                const auto last = last_exception_;
                spdlog::info("detach drain: stopped by {}; continuing it",
                             last ? fmt::format("exception {:#x} at {:#x}", last->code, last->address)
                                  : std::string("a break"));
                execute_debugger_command("g", "Could not resume for the detach drain");
                continue;
            }
            // Keep the engine's status in step with the running target (see wait_for_event).
            (void)control_->SetExecutionStatus(DEBUG_STATUS_GO);
            if (now - last_stop > kQuiet && interrupt_sent_tick_.load() == 0) // no break-in still on its way
            {
                spdlog::info("detach drain: quiet for 200 ms after {} stop(s); detaching", stops);
                break;
            }
        }
    }
    catch (...)
    {
        spdlog::info("detach drain: failed; detaching anyway");
    }
    {
        std::lock_guard<std::mutex> lock(gate);
        done = true;
    }
    ended.notify_one();
    limit.join();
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
