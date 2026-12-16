#include "debugger/debugger_session.h"

#include "debugger/debugger_session_internal.h"

#include <tlhelp32.h>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <stdexcept>
#include <thread>

// Stopping a running target, and getting it going again when the engine left it suspended.
//
// dbgeng keeps "every thread is suspended" in a bit of its global g_EngStatus. The thread in WaitForEvent changes that
// variable without a lock, and so does SetInterrupt, the call documented as safe from any thread. When a breakpoint hit
// falls between SetInterrupt's read and its write, the bit is lost: the engine never resumes the target again, and a
// detach leaves every thread suspended (an Unreal editor froze that way, 2026-12-16). So nothing here calls the engine
// while WaitForEvent runs: Windows' own DebugBreakProcess does what SetInterrupt does, without that write.
namespace dap_dbgeng::debugger
{
namespace
{
constexpr DWORD kTargetAccess = PROCESS_CREATE_THREAD | PROCESS_VM_OPERATION | PROCESS_VM_READ | PROCESS_VM_WRITE |
                                PROCESS_QUERY_INFORMATION | PROCESS_SUSPEND_RESUME | SYNCHRONIZE;
constexpr int kProcessDebugObjectHandle = 30; // PROCESSINFOCLASS
constexpr int kThreadSuspendCount = 35; // THREADINFOCLASS, Windows 8.1 and later

using nt_query_information_process = LONG(NTAPI *)(HANDLE, int, void *, ULONG, ULONG *);
using nt_remove_process_debug = LONG(NTAPI *)(HANDLE, HANDLE);
using nt_query_information_thread = LONG(NTAPI *)(HANDLE, int, void *, ULONG, ULONG *);

std::vector<DWORD> thread_ids_of(DWORD process_id)
{
    std::vector<DWORD> ids;
    const HANDLE snapshot = ::CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
    {
        return ids;
    }
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = ::Thread32First(snapshot, &entry); more; more = ::Thread32Next(snapshot, &entry))
    {
        if (entry.th32OwnerProcessID == process_id)
        {
            ids.push_back(entry.th32ThreadID);
        }
    }
    ::CloseHandle(snapshot);
    return ids;
}

// -1 when the thread is gone or can't be read.
int suspend_count(HANDLE thread)
{
    static const auto query = reinterpret_cast<nt_query_information_thread>(
        ::GetProcAddress(::GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread"));
    ULONG count = 0;
    if (query == nullptr || query(thread, kThreadSuspendCount, &count, sizeof(count), nullptr) < 0)
    {
        return -1;
    }
    return static_cast<int>(count);
}

int suspend_count(DWORD process_id, DWORD thread_id)
{
    const HANDLE thread = ::OpenThread(THREAD_QUERY_INFORMATION, FALSE, thread_id);
    if (thread == nullptr)
    {
        return -1;
    }
    const int count = ::GetProcessIdOfThread(thread) == process_id ? suspend_count(thread) : -1;
    ::CloseHandle(thread);
    return count;
}

// A step the engine never finished. With no debugger left, the flag would raise 0x80000004 and end the program.
bool clear_step_flag(HANDLE thread)
{
    CONTEXT context{};
    context.ContextFlags = CONTEXT_CONTROL;
    if (!::GetThreadContext(thread, &context) || (context.EFlags & 0x100) == 0)
    {
        return false;
    }
    context.EFlags &= ~0x100u;
    context.ContextFlags = CONTEXT_CONTROL;
    return ::SetThreadContext(thread, &context) != 0;
}
} // namespace

// Called at the first stop. The handle is held until the end, so the process id can't go to another program.
void debugger_session::remember_target()
{
    ULONG process_id = 0;
    if (is_kernel_ || process_server_handle_ != 0 || target_process_.load() != nullptr ||
        FAILED(system_objects_->GetCurrentProcessSystemId(&process_id)) || process_id == 0)
    {
        return;
    }
    const HANDLE process = ::OpenProcess(kTargetAccess, FALSE, process_id);
    if (process == nullptr)
    {
        spdlog::warn("no handle to process {} (error {}): pausing goes through the engine", process_id,
                     ::GetLastError());
        return;
    }
    first_threads_ = thread_ids_of(process_id);
    target_process_.store(process);
}

void debugger_session::forget_target()
{
    if (const HANDLE process = target_process_.exchange(nullptr); process != nullptr)
    {
        ::CloseHandle(process);
    }
}

// The only way to stop a running target. Any thread.
void debugger_session::send_break_in()
{
    if (const HANDLE process = target_process_.load(); process != nullptr)
    {
        break_ins_out_.fetch_add(1); // before the call: it can arrive at once
        if (!::DebugBreakProcess(process))
        {
            break_in_arrived(); // it never will
            throw std::runtime_error(
                fmt::format("Could not interrupt target: DebugBreakProcess error {}", ::GetLastError()));
        }
        return;
    }
    // Kernel and remote targets: the engine is the only way to reach them.
    check_hr(control_->SetInterrupt(DEBUG_INTERRUPT_ACTIVE), "Could not interrupt target");
}

// The break-in that can still hold hits back, 0 for none. One that got lost must not count for ever.
std::uint64_t debugger_session::break_in_on_its_way() const
{
    constexpr std::uint64_t kGivenUpAfterMs = 1000; // 25 to 50 ms in the editor; a longer wait would cost real hits
    const std::uint64_t sent = break_in_tick_.load();
    return break_ins_out_.load() > 0 && ::GetTickCount64() - sent < kGivenUpAfterMs ? sent : 0;
}

void debugger_session::break_in_arrived()
{
    int out = break_ins_out_.load();
    while (out > 0 && !break_ins_out_.compare_exchange_weak(out, out - 1))
    {
    }
}

void debugger_session::interrupt()
{
    if (break_in_on_its_way() == 0)
    {
        break_ins_out_.store(0);
    }
    break_in_tick_.store(::GetTickCount64());
    break_ins_resent_.store(0);
    interrupt_sent_tick_.store(::GetTickCount64()); // before the call: the break-in clears it
    try
    {
        send_break_in();
    }
    catch (...)
    {
        interrupt_sent_tick_.store(0);
        throw;
    }
    const int sent = interrupts_sent_.fetch_add(1) + 1;
    spdlog::info("interrupt {} sent, waiting for events: {}", sent, in_wait_for_event_.load());
}

// Watchdog thread. A break-in that hasn't arrived after 500 ms is sent once more; an extra one is continued when
// nothing waits for a stop (util/stray_break.h). A target whose threads are all stuck in the loader never runs the
// break-in thread. The engine can suspend such a target from outside, so after 3 s ask it, but only when no event has
// come for a second: without events the engine's thread isn't writing the variable described above.
void debugger_session::resend_lost_interrupt()
{
    constexpr std::uint64_t kLostAfterMs = 500;
    constexpr std::uint64_t kStuckAfterMs = 3000;
    constexpr std::uint64_t kQuietMs = 1000;
    const std::uint64_t sent = interrupt_sent_tick_.load();
    const std::uint64_t now = ::GetTickCount64();
    if (sent == 0 || !in_wait_for_event_.load() || is_kernel_ || now - sent < kLostAfterMs)
    {
        return;
    }
    if (break_ins_resent_.load() == 0)
    {
        break_ins_resent_.store(1);
        std::string failure = "ok";
        try
        {
            send_break_in();
        }
        catch (const std::exception &exception)
        {
            failure = exception.what();
        }
        spdlog::warn("no break-in {} ms after an interrupt; sent another ({})", now - sent, failure);
    }
    else if (break_ins_resent_.load() == 1 && now - sent >= kStuckAfterMs && now - last_event_tick_.load() >= kQuietMs)
    {
        break_ins_resent_.store(2);
        const HRESULT hr = control_->SetInterrupt(DEBUG_INTERRUPT_ACTIVE);
        spdlog::warn("no break-in after {} ms and no events; asked the engine ({:#x})", now - sent,
                     static_cast<std::uint32_t>(hr));
    }
}

// The one place that enters WaitForEvent. The gate keeps the memory guard from touching the engine's status from its
// own thread once the engine may resume the target.
HRESULT debugger_session::wait_in_engine(unsigned long flags, unsigned long timeout)
{
    {
        std::lock_guard<std::mutex> lock(engine_resume_gate_);
        in_wait_for_event_.store(true);
    }
    const HRESULT hr = control_->WaitForEvent(flags, timeout);
    in_wait_for_event_.store(false);
    last_event_tick_.store(::GetTickCount64());
    return hr;
}

// After a failed WaitForEvent the engine can have thrown its target away while Windows still has us as the debugger. It
// can't detach then (its `g` crashes), so end the debugging without it.
bool debugger_session::detach_without_engine()
{
    ULONG status = 0;
    const HANDLE process = target_process_.load();
    if (process == nullptr || FAILED(control_->GetExecutionStatus(&status)) || status != DEBUG_STATUS_NO_DEBUGGEE)
    {
        return false;
    }
    const HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
    const auto query =
        reinterpret_cast<nt_query_information_process>(::GetProcAddress(ntdll, "NtQueryInformationProcess"));
    const auto remove = reinterpret_cast<nt_remove_process_debug>(::GetProcAddress(ntdll, "NtRemoveProcessDebug"));
    HANDLE debug_object = nullptr;
    LONG result = 0;
    if (query != nullptr && remove != nullptr &&
        query(process, kProcessDebugObjectHandle, &debug_object, sizeof(debug_object), nullptr) >= 0)
    {
        result = remove(process, debug_object);
        ::CloseHandle(debug_object);
    }
    spdlog::warn("the engine has no target any more; detached without it ({:#x})", static_cast<std::uint32_t>(result));
    return true;
}

// After the detach: a program can't suspend all its own threads and go on running, so when every thread it had at the
// attach stays suspended, the engine left it that way. Takes one suspend off each thread; one the program had suspended
// itself keeps its own.
void debugger_session::resume_target_left_suspended()
{
    const HANDLE process = target_process_.load();
    if (process == nullptr || std::exchange(suspend_checked_, true))
    {
        return;
    }
    const DWORD process_id = ::GetProcessId(process);
    const auto all_suspended = [&]() {
        int seen = 0;
        for (const DWORD id : first_threads_)
        {
            const int count = suspend_count(process_id, id);
            if (count == 0)
            {
                return false;
            }
            seen += count > 0 ? 1 : 0;
        }
        return seen > 0;
    };
    for (int look = 0; look < 11; ++look) // 200 ms
    {
        if (look != 0)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (::WaitForSingleObject(process, 0) == WAIT_OBJECT_0 || !all_suspended())
        {
            return;
        }
    }
    BOOL debugged = TRUE;
    if (!::CheckRemoteDebuggerPresent(process, &debugged) || debugged)
    {
        spdlog::warn("the target is suspended but still has a debugger; left alone");
        return;
    }
    int resumed = 0;
    int steps_cleared = 0;
    for (const DWORD id : thread_ids_of(process_id))
    {
        const HANDLE thread = ::OpenThread(
            THREAD_QUERY_INFORMATION | THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, id);
        if (thread == nullptr)
        {
            continue;
        }
        if (::GetProcessIdOfThread(thread) == process_id && suspend_count(thread) > 0)
        {
            steps_cleared += clear_step_flag(thread) ? 1 : 0;
            resumed += ::ResumeThread(thread) != static_cast<DWORD>(-1) ? 1 : 0;
        }
        ::CloseHandle(thread);
    }
    spdlog::warn("the engine left the target suspended after the detach: resumed {} threads, cleared {} pending steps",
                 resumed, steps_cleared);
}
} // namespace dap_dbgeng::debugger
