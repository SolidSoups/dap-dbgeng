#include "service/dap_server.h"

#include "util/debugger_session_dap_factory.h"

namespace dap_dbgeng::service
{
namespace factory = util::debugger_session_dap_factory;

// ---- Callback-driven event queueing ----------------------------------------

void dap_server::queue_thread_event(protocol::ThreadEventBodyReason reason)
{
    const std::optional<int> thread_id = try_get_current_thread_id();
    if (!thread_id.has_value())
    {
        return;
    }

    nlohmann::json message = nlohmann::json(factory::create_thread_event(reason, *thread_id));
    if (is_execution_running_.load() || has_pending_stopped_event())
    {
        std::lock_guard<std::mutex> lock(pending_thread_events_gate_);
        pending_thread_events_.push_back(std::move(message));
        return;
    }

    queue_session_event(std::move(message));
}

void dap_server::queue_session_termination(int exit_code)
{
    is_execution_running_.store(false);
    session_stop_or_exit_observed_.store(true);
    flush_pending_thread_events();
    queue_session_event(nlohmann::json(factory::create_exited_event(exit_code)));
    queue_session_event(nlohmann::json(protocol::TerminatedEvent{}));
    dispose_debugger_session();
    should_exit_ = true;
}

void dap_server::queue_session_ended()
{
    is_execution_running_.store(false);
    session_stop_or_exit_observed_.store(true);
    if (debugger_session_ == nullptr)
    {
        return;
    }
    flush_pending_thread_events();
    queue_session_event(nlohmann::json(protocol::TerminatedEvent{}));
    dispose_debugger_session();
    should_exit_ = true;
}

void dap_server::flush_pending_thread_events()
{
    std::deque<nlohmann::json> events;
    {
        std::lock_guard<std::mutex> lock(pending_thread_events_gate_);
        if (pending_thread_events_.empty())
        {
            return;
        }
        events.swap(pending_thread_events_);
    }
    for (auto &message : events)
    {
        queue_session_event(std::move(message));
    }
}

void dap_server::queue_session_event(nlohmann::json message)
{
    send(std::move(message));
}

// ---- Wait-for-session-event loop -------------------------------------------

void dap_server::start_waiting_for_session_event(debugger::debugger_session &session)
{
    std::lock_guard<std::mutex> lock(session_event_wait_gate_);
    if (wait_loop_active_)
    {
        return;
    }
    if (wait_for_session_event_thread_.joinable())
    {
        wait_for_session_event_thread_.join();
    }
    session_stop_or_exit_observed_.store(false);
    wait_loop_active_ = true;
    debugger::debugger_session *raw = &session;
    wait_for_session_event_thread_ = std::thread([this, raw]() { wait_for_session_event_loop(raw); });
}

void dap_server::wait_for_session_event_loop(debugger::debugger_session *session)
{
    try
    {
        while (debugger_session_.get() == session && !session_stop_or_exit_observed_.load())
        {
            const bool detached = dispatcher_.invoke([session]() {
                if (!session->is_detached())
                {
                    session->wait_for_event();
                }
                return session->is_detached();
            });
            if (detached)
            {
                break; // a disconnect got in between: there is nothing to wait for
            }
            // A conditional/hit-count/logpoint hit broke in silently: decide it
            // here, out of the engine's callback; if it resumed, keep waiting.
            if (try_handle_pending_hit_and_resume(*session))
            {
                continue;
            }
            if (session_stop_or_exit_observed_.load())
            {
                restore_source_line_stepping_if_needed(*session);
            }
        }
    }
    catch (const std::exception &exception)
    {
        if (debugger_session_.get() == session)
        {
            const std::string reason =
                util::debugger_session_dispatcher::unwrap_failure_message(exception, exception.what());
            spdlog::error("Failed while waiting for a debugger session event: {}", reason);
            if (!session->is_kernel())
            {
                give_up_on_target(*session, reason);
            }
        }
    }

    // If the engine reported session-end inside its own callback, dispose_debugger_session
    // parked the engine here rather than tearing it down re-entrantly. Now that
    // wait_for_event has unwound, destroy it on the dispatcher thread (off the
    // callback stack) so the COM teardown is safe.
    drain_pending_disposed_session();

    {
        std::lock_guard<std::mutex> lock(session_event_wait_gate_);
        wait_loop_active_ = false;
    }
    restore_source_line_stepping_after_stop_ = false;
}

// The engine can't wait for the target any more. Left like that the target stays suspended and the client waits forever,
// so say it and let the target go. The client answers the terminated event with a disconnect, which ends the adapter.
void dap_server::give_up_on_target(debugger::debugger_session &session, const std::string &reason)
{
    wait_failed_.store(true);
    std::string outcome = "It was detached and keeps running; attach again to go on.";
    try
    {
        dispatcher_.invoke([&]() {
            session.detach_current_process();
            return 0;
        });
    }
    catch (const std::exception &exception)
    {
        spdlog::error("Could not detach after the failed wait: {}", exception.what());
        outcome = "Detaching failed too; it is let go when the adapter exits.";
    }
    is_execution_running_.store(false);
    clear_pending_stopped_event();
    send_console_line(fmt::format("The debugger lost the target ({}). {}", reason, outcome));
    queue_session_event(nlohmann::json(protocol::TerminatedEvent{}));
}

void dap_server::drain_pending_disposed_session()
{
    std::unique_ptr<debugger::debugger_session> owned = std::move(pending_disposed_session_);
    pending_disposed_session_ = nullptr;
    if (owned == nullptr)
    {
        return;
    }

    try
    {
        dispatcher_.invoke([&]() {
            owned.reset();
            return 0;
        });
    }
    catch (const std::exception &)
    {
        // Best effort: the engine may already be gone.
    }
}

void dap_server::join_wait_loop()
{
    std::thread thread_to_join;
    {
        std::lock_guard<std::mutex> lock(session_event_wait_gate_);
        thread_to_join = std::move(wait_for_session_event_thread_);
    }
    if (thread_to_join.joinable())
    {
        thread_to_join.join();
    }

    // Safety net: if a re-entrant teardown parked a session but the wait loop did
    // not drain it (e.g. it had already exited), destroy it now off the callback.
    drain_pending_disposed_session();
}
} // namespace dap_dbgeng::service
