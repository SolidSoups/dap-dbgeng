#include "debugger/debugger_session.h"

#include "debugger/debugger_session_internal.h"

#include "util/call_stub.h"
#include "util/stray_break.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>

// Runs a function in the target on the thread stopped at a breakpoint, for
// logpoints and conditions. Design, measurements and dead ends: the call engine
// sections of notes/unreal-neovim/debugger-dbgeng.md in the windows-nvim config.
namespace dap_dbgeng::debugger
{
namespace
{
namespace stub = util::call_stub;
using steady = std::chrono::steady_clock;

// Other threads stay frozen this long, then run: the function may need a lock one
// of them holds.
constexpr int kCallFreezeMs = 100;
// Total time for the calls of one logpoint line, freeze included. Then the call is left running.
constexpr int kCallLimitMs = 5000;
// How often the wait looks at the clock and at a pause, edit or disconnect.
constexpr int kCallSliceMs = 50;
// The limit while a step of another thread waits: that thread stays frozen for the whole call.
constexpr int kCallLimitDuringStepMs = 1000;
constexpr std::size_t kMaxCallSlots = 8;

constexpr std::uint32_t kInt3 = 0x80000003u;
constexpr std::uint32_t kCppException = 0xE06D7363u;
constexpr std::uint32_t kThreadName = 0x406D1388u;

// Not in the Windows SDK; Windows 11. A thread suspended through a state-change
// object resumes when the object's handle is closed, also when this process dies.
using nt_create_thread_state_change = LONG(NTAPI *)(PHANDLE, ACCESS_MASK, void *, HANDLE, ULONG64);
using nt_change_thread_state = LONG(NTAPI *)(HANDLE, HANDLE, ULONG, void *, SIZE_T, ULONG64);

template <class F> F ntdll_function(const char *name)
{
    return reinterpret_cast<F>(reinterpret_cast<void *>(::GetProcAddress(::GetModuleHandleA("ntdll.dll"), name)));
}

struct frozen_threads
{
    std::vector<HANDLE> states;

    frozen_threads() = default;
    frozen_threads(const frozen_threads &) = delete;
    frozen_threads &operator=(const frozen_threads &) = delete;
    ~frozen_threads()
    {
        thaw();
    }

    void freeze(const std::vector<ULONG> &thread_ids, ULONG except)
    {
        static const auto create = ntdll_function<nt_create_thread_state_change>("NtCreateThreadStateChange");
        static const auto change = ntdll_function<nt_change_thread_state>("NtChangeThreadState");
        for (const ULONG id : thread_ids)
        {
            const HANDLE thread = id == except ? nullptr : ::OpenThread(THREAD_ALL_ACCESS, FALSE, id);
            if (thread == nullptr)
            {
                continue;
            }
            HANDLE state = nullptr;
            if (create(&state, MAXIMUM_ALLOWED, nullptr, thread, 0) >= 0)
            {
                if (change(state, thread, /*suspend*/ 0, nullptr, 0, 0) >= 0)
                {
                    states.push_back(state);
                }
                else
                {
                    ::CloseHandle(state);
                }
            }
            ::CloseHandle(thread);
        }
    }

    void thaw()
    {
        for (const HANDLE state : states)
        {
            ::CloseHandle(state);
        }
        states.clear();
    }
};

std::string exception_name(std::uint32_t code)
{
    switch (code)
    {
    case 0xC0000005u:
        return "access violation";
    case kInt3:
        return "__debugbreak, ensure or check";
    case 0xC0000094u:
        return "division by zero";
    case 0xC00000FDu:
        return "stack overflow";
    case 0xC0000409u:
        return "fast fail";
    default:
        return fmt::format("exception {:#x}", code);
    }
}
} // namespace

// Why WaitForEvent returned during a call.
enum class debugger_session::call_stop
{
    none,
    returned,      // the stub's int3
    second_chance, // an exception the stub could not catch (fast fail)
    our_break_in,  // the break-in sent to take the target back
    look,          // a callback saw the deadline or a claim: check them
    surfaced,      // a stop the user must see; already reported
};

struct debugger_session::call_slot
{
    std::uint64_t page = 0;
    bool registered = false; // the target knows the page's unwind data
    DWORD thread = 0;
    bool in_use = false;
    std::string key;
    std::vector<unsigned char> storage;
    CONTEXT *saved = nullptr; // inside storage, with the extended (ymm) state
    steady::time_point started;
};

struct debugger_session::call_state
{
    std::optional<std::string> refusal; // set: calls can't work on this target
    HANDLE process = nullptr;
    IDebugAdvanced *advanced = nullptr;
    std::vector<std::unique_ptr<call_slot>> slots;

    // The call being waited for
    call_slot *active = nullptr;
    call_stop stop = call_stop::none;
    steady::time_point look_at;
    bool break_in_wanted = false;
    std::uint32_t crash_code = 0;
    int skipped_hits = 0;
    std::optional<steady::time_point> line_limit; // set by this hit's first call
    bool surfaced = false; // this hit's silent stop became a stop the user sees

    ~call_state()
    {
        if (process != nullptr)
        {
            ::CloseHandle(process);
        }
        if (advanced != nullptr)
        {
            advanced->Release();
        }
    }
};

debugger_session::call_state &debugger_session::ensure_call_state()
{
    if (calls_ != nullptr)
    {
        return *calls_;
    }
    calls_ = std::make_shared<call_state>();
    call_state &c = *calls_;
    const auto refuse = [&c](std::string why) -> call_state & {
        spdlog::info("function calls refused on this target: {}", why);
        c.refusal = std::move(why);
        return c;
    };
    ULONG pid = 0;
    ULONG debuggee_class = 0;
    ULONG qualifier = 0;
    if (is_kernel_ || process_server_handle_ != 0)
    {
        return refuse("calls need a local process");
    }
    if (FAILED(control_->GetDebuggeeType(&debuggee_class, &qualifier)) || debuggee_class != DEBUG_CLASS_USER_WINDOWS ||
        qualifier != DEBUG_USER_WINDOWS_PROCESS || FAILED(system_objects_->GetCurrentProcessSystemId(&pid)))
    {
        return refuse("calls need a running process, not a dump");
    }
    c.process = ::OpenProcess(PROCESS_VM_OPERATION | PROCESS_VM_READ | PROCESS_VM_WRITE | PROCESS_QUERY_INFORMATION,
                              FALSE, pid);
    if (c.process == nullptr)
    {
        return refuse(fmt::format("can't open the process (error {})", ::GetLastError()));
    }
    if (FAILED(client_->QueryInterface(__uuidof(IDebugAdvanced), reinterpret_cast<void **>(&c.advanced))))
    {
        return refuse("the engine has no IDebugAdvanced");
    }
    BOOL wow64 = FALSE;
    if (!::IsWow64Process(c.process, &wow64) || wow64)
    {
        return refuse("the process isn't 64-bit");
    }
    if (ntdll_function<void *>("NtCreateThreadStateChange") == nullptr ||
        ntdll_function<void *>("NtChangeThreadState") == nullptr)
    {
        return refuse("calls need Windows 11");
    }
    // Windows may refuse a changed instruction pointer on a thread with a shadow stack.
    PROCESS_MITIGATION_USER_SHADOW_STACK_POLICY shadow{};
    if (::GetProcessMitigationPolicy(c.process, ProcessUserShadowStackPolicy, &shadow, sizeof(shadow)) &&
        shadow.EnableUserShadowStack)
    {
        return refuse("the process uses shadow stacks");
    }
    return c;
}

bool debugger_session::is_call_running(const std::string &key) const
{
    return calls_ != nullptr && std::any_of(calls_->slots.begin(), calls_->slots.end(),
                                            [&](const auto &slot) { return slot->in_use && slot->key == key; });
}

void debugger_session::begin_hit_evaluation()
{
    if (calls_ != nullptr)
    {
        calls_->surfaced = false;
        calls_->line_limit.reset();
    }
}

bool debugger_session::call_surfaced_stop() const
{
    return calls_ != nullptr && calls_->surfaced;
}

bool debugger_session::is_call_stub_address(std::uint64_t address) const
{
    return calls_ != nullptr && std::any_of(calls_->slots.begin(), calls_->slots.end(), [&](const auto &slot) {
               return slot->page != 0 && address >= slot->page && address < slot->page + stub::page_size;
           });
}

// True when an engine stop belongs to the call in progress and must not be reported.
bool debugger_session::is_silent_call_stop() const
{
    return calls_ != nullptr && calls_->active != nullptr && calls_->stop != call_stop::surfaced;
}

bool debugger_session::is_call_left_on(std::uint32_t thread) const
{
    return calls_ != nullptr && std::any_of(calls_->slots.begin(), calls_->slots.end(), [&](const auto &slot) {
               return slot->in_use && slot->thread == thread;
           });
}

bool debugger_session::is_call_active() const
{
    return calls_ != nullptr && calls_->active != nullptr;
}

bool debugger_session::is_call_break_in_wanted() const
{
    return calls_ != nullptr && calls_->active != nullptr && calls_->break_in_wanted;
}

void debugger_session::note_process_exit_for_calls()
{
    if (calls_ != nullptr && calls_->active != nullptr)
    {
        calls_->stop = call_stop::surfaced;
    }
}

// Puts the thread back where it was and frees the slot. The slot's thread must
// be the engine's current thread.
bool debugger_session::restore_called_thread(call_slot &slot)
{
    slot.in_use = false;
    // The upper ymm halves only go through Windows, everything else through the
    // engine, which keeps its own copy of a stopped thread's registers.
    bool ok = false;
    if (const HANDLE thread = ::OpenThread(THREAD_SET_CONTEXT | THREAD_GET_CONTEXT, FALSE, slot.thread))
    {
        const DWORD flags = slot.saved->ContextFlags;
        slot.saved->ContextFlags = CONTEXT_XSTATE;
        ok = ::SetThreadContext(thread, slot.saved) != FALSE;
        slot.saved->ContextFlags = flags;
        ::CloseHandle(thread);
    }
    CONTEXT plain = *slot.saved;
    plain.ContextFlags = CONTEXT_ALL;
    ok = SUCCEEDED(calls_->advanced->SetThreadContext(&plain, sizeof(plain))) && ok;
    if (!ok)
    {
        spdlog::error("could not restore thread {:#x} after a function call", slot.thread);
    }
    return ok;
}

// Asked first by the Exception callback. Empty: not about a call, handle it as usual.
std::optional<unsigned long> debugger_session::handle_exception_for_calls(std::uint32_t code, std::uint64_t address,
                                                                          bool first_chance)
{
    if (calls_ == nullptr)
    {
        return std::nullopt;
    }
    call_state &c = *calls_;
    ULONG thread = 0;
    (void)system_objects_->GetCurrentThreadSystemId(&thread);
    if (code == kInt3)
    {
        for (const auto &slot : c.slots)
        {
            if (!slot->in_use || address != slot->page + stub::int3_offset)
            {
                continue;
            }
            if (slot.get() == c.active)
            {
                c.stop = call_stop::returned;
                return DEBUG_STATUS_BREAK;
            }
            // A call that was left running: restore its thread without a stop.
            const bool ok = restore_called_thread(*slot);
            spdlog::info("call '{}' on thread {:#x} returned after {} ms; thread restored: {}", slot->key, thread,
                         std::chrono::duration_cast<std::chrono::milliseconds>(steady::now() - slot->started).count(),
                         ok);
            last_event_swallowed_ = true; // resume if the engine stops on it anyway
            swallowed_address_ = address;
            swallowed_code_ = kInt3;
            if (step_ && step_->thread == thread)
            {
                step_->call_returned = true; // its registers were just replaced: nothing to pick up
                step_->engine_steps = true;
            }
            return c.active == nullptr ? continue_swallowed_int3() : DEBUG_STATUS_GO_HANDLED;
        }
    }
    if (c.active == nullptr)
    {
        return std::nullopt;
    }

    if (thread == c.active->thread)
    {
        if (!first_chance)
        {
            c.crash_code = code;
            c.stop = call_stop::second_chance;
            return DEBUG_STATUS_BREAK;
        }
        // The function's own handlers come first, then the stub's.
        if (code != kThreadName)
        {
            c.crash_code = code;
        }
        return DEBUG_STATUS_GO_NOT_HANDLED;
    }

    // Another thread. Nothing the user would see without the call may get lost.
    if (first_chance && (code == kThreadName || (code == kCppException && !cpp_first_chance_break_)))
    {
        return std::nullopt;
    }
    if (first_chance && code == kInt3)
    {
        if (handle_stray_int3(address))
        {
            last_event_swallowed_ = true;
            swallowed_address_ = address;
            swallowed_code_ = kInt3;
            return DEBUG_STATUS_GO_HANDLED;
        }
        if (last_int3_was_break_in_ && !(is_stop_wanted && is_stop_wanted()))
        {
            c.stop = call_stop::our_break_in;
            return DEBUG_STATUS_BREAK;
        }
    }
    c.stop = call_stop::surfaced;
    return std::nullopt;
}

// Asked first by the Breakpoint callback. Empty: report the hit as usual.
std::optional<unsigned long> debugger_session::handle_breakpoint_for_calls(std::uint32_t breakpoint_id,
                                                                           std::uint64_t address)
{
    ULONG thread = 0;
    (void)system_objects_->GetCurrentThreadSystemId(&thread);
    if (calls_ == nullptr || calls_->active == nullptr)
    {
        hit_thread_ = thread;
        hit_address_ = address;
        return std::nullopt;
    }
    call_state &c = *calls_;
    if (thread != c.active->thread && is_plain_breakpoint && is_plain_breakpoint(breakpoint_id))
    {
        c.stop = call_stop::surfaced; // the call is left running, the user gets this stop
        return std::nullopt;
    }
    // A logpoint or condition can't be evaluated in the middle of a call, and a
    // breakpoint inside the called function isn't a hit the user's code made.
    ++c.skipped_hits;
    if (steady::now() >= c.look_at || (is_call_abandon_wanted && is_call_abandon_wanted()))
    {
        c.stop = call_stop::look;
        return DEBUG_STATUS_BREAK;
    }
    return DEBUG_STATUS_GO;
}

// A slot with its stub page in the target. Registers the page's unwind data by
// calling ntdll!RtlAddFunctionTable through the new slot itself.
debugger_session::call_slot *debugger_session::prepare_call_slot(std::string &error)
{
    call_state &c = *calls_;
    call_slot *slot = nullptr;
    for (const auto &candidate : c.slots)
    {
        if (!candidate->in_use && (slot == nullptr || candidate->registered))
        {
            slot = candidate.get();
        }
    }
    if (slot != nullptr && slot->registered)
    {
        return slot;
    }
    if (slot == nullptr && c.slots.size() >= kMaxCallSlots)
    {
        error = "too many earlier calls are still running";
        return nullptr;
    }
    const auto address_of = [](const char *name) {
        return reinterpret_cast<std::uint64_t>(ntdll_function<void *>(name));
    };
    if (slot == nullptr)
    {
        const std::vector<unsigned char> page =
            stub::build(address_of("__C_specific_handler"), address_of("NtContinue"));
        void *memory =
            ::VirtualAllocEx(c.process, nullptr, stub::page_size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        if (memory == nullptr || !::WriteProcessMemory(c.process, memory, page.data(), page.size(), nullptr))
        {
            error = fmt::format("can't write to the process (error {})", ::GetLastError());
            return nullptr;
        }
        (void)::FlushInstructionCache(c.process, memory, page.size());
        c.slots.push_back(std::make_unique<call_slot>());
        slot = c.slots.back().get();
        slot->page = reinterpret_cast<std::uint64_t>(memory);
    }

    const call_result added = run_call(*slot, "RtlAddFunctionTable", address_of("RtlAddFunctionTable"),
                                       {{slot->page + stub::runtime_function}, {1}, {slot->page}});
    if (added.status == call_status::interrupted || added.status == call_status::still_running)
    {
        error = "interrupted"; // the next hit tries again
        return nullptr;
    }
    if (added.status != call_status::returned || (added.rax & 0xFF) == 0)
    {
        error = "can't register the call stub";
        c.refusal = error; // an unregistered stub can't catch exceptions
        return nullptr;
    }
    slot->registered = true;
    return slot;
}

// Only a thread at one of our breakpoints is known to be in user code, outside
// any system call and at an instruction the engine knows how to step off.
bool debugger_session::is_at_hit() const
{
    ULONG64 rip = 0;
    ULONG thread = 0;
    return SUCCEEDED(registers_->GetInstructionOffset(&rip)) &&
           SUCCEEDED(system_objects_->GetCurrentThreadSystemId(&thread)) && thread == hit_thread_ &&
           rip == hit_address_ && rip != 0;
}

call_result debugger_session::call_function(const std::string &key, std::uint64_t address,
                                            const std::vector<call_argument> &arguments)
{
    throw_if_disposed();
    const auto refuse = [](std::string why) {
        call_result result;
        result.status = call_status::refused;
        result.error = std::move(why);
        return result;
    };
    call_state &c = ensure_call_state();
    if (c.refusal)
    {
        return refuse(*c.refusal);
    }
    if (c.surfaced)
    {
        return refuse("interrupted");
    }
    if (arguments.size() > 4)
    {
        return refuse("more than 4 arguments");
    }
    if (!is_at_hit())
    {
        return refuse("the thread isn't stopped at a breakpoint");
    }
    if (!c.line_limit)
    {
        c.line_limit = steady::now() + std::chrono::milliseconds(kCallLimitMs);
    }
    if (steady::now() >= *c.line_limit)
    {
        return refuse("no time left for this line");
    }
    const ULONG thread = hit_thread_;
    for (const auto &slot : c.slots)
    {
        if (slot->in_use && slot->thread == thread)
        {
            return refuse("an earlier call is still running on this thread");
        }
    }
    std::string error;
    call_slot *slot = prepare_call_slot(error);
    if (slot == nullptr)
    {
        return refuse(c.surfaced ? std::string("interrupted") : error);
    }
    return run_call(*slot, key, address, arguments);
}

call_result debugger_session::run_call(call_slot &slot, const std::string &key, std::uint64_t address,
                                       const std::vector<call_argument> &arguments)
{
    call_state &c = *calls_;
    call_result result;
    result.status = call_status::refused;
    ULONG thread_id = 0;
    check_hr(system_objects_->GetCurrentThreadSystemId(&thread_id), "Could not read the current thread");

    // Save: all registers from the engine, the extended state from Windows.
    const DWORD context_flags = CONTEXT_ALL | CONTEXT_XSTATE;
    DWORD size = 0;
    (void)::InitializeContext(nullptr, context_flags, nullptr, &size);
    slot.storage.assign(static_cast<std::size_t>(size) + 64, 0);
    // The copy in the target is 64-byte aligned; keep the same alignment here.
    unsigned char *aligned = reinterpret_cast<unsigned char *>(
        (reinterpret_cast<std::uintptr_t>(slot.storage.data()) + 63) & ~static_cast<std::uintptr_t>(63));
    bool saved = size != 0 && size + stub::context_area <= stub::page_size &&
                 ::InitializeContext(aligned, context_flags, &slot.saved, &size) &&
                 ::SetXStateFeaturesMask(slot.saved, ::GetEnabledXStateFeatures() & ~3ull);
    if (saved)
    {
        const HANDLE thread = ::OpenThread(THREAD_GET_CONTEXT, FALSE, thread_id);
        saved = thread != nullptr && ::GetThreadContext(thread, slot.saved) != FALSE;
        if (thread != nullptr)
        {
            ::CloseHandle(thread);
        }
    }
    CONTEXT plain{};
    plain.ContextFlags = CONTEXT_ALL;
    if (!saved || FAILED(c.advanced->GetThreadContext(&plain, sizeof(plain))))
    {
        result.error = "can't read the thread's registers";
        return result;
    }
    plain.ContextFlags = CONTEXT_ALL; // the engine returns it without the floating-point part
    plain.EFlags &= ~0x100u; // a leftover single-step flag
    const DWORD saved_flags = slot.saved->ContextFlags;
    std::memcpy(slot.saved, &plain, sizeof(plain));
    slot.saved->ContextFlags = saved_flags;

    // The stub's page: what to call, and the copy a thread without a debugger restores.
    const std::uint32_t context_operand = static_cast<std::uint32_t>(
        stub::context_area + (reinterpret_cast<unsigned char *>(slot.saved) - aligned) - stub::context_operand_end);
    const std::uint64_t no_result[3] = {};
    const std::uint64_t frame_address = stub::machine_frame_address(plain.Rsp);
    const std::uint64_t machine_frame[5] = {plain.Rip, plain.SegCs, plain.EFlags, plain.Rsp, plain.SegSs};
    const auto write = [&c](std::uint64_t to, const void *from, std::size_t bytes) {
        return ::WriteProcessMemory(c.process, reinterpret_cast<void *>(to), from, bytes, nullptr) != FALSE;
    };
    if (!write(slot.page + stub::context_area, aligned, size) ||
        !write(slot.page + stub::context_operand, &context_operand, sizeof(context_operand)) ||
        !write(slot.page + stub::function_slot, &address, sizeof(address)) ||
        !write(slot.page + stub::result_slots, no_result, sizeof(no_result)) ||
        !write(frame_address, machine_frame, sizeof(machine_frame)))
    {
        result.error = fmt::format("can't write to the process (error {})", ::GetLastError());
        return result;
    }

    CONTEXT entry = plain;
    entry.Rip = slot.page;
    entry.Rsp = frame_address;
    entry.EFlags &= ~0x400u; // the x64 ABI wants the direction flag clear
    DWORD64 *const integer[4] = {&entry.Rcx, &entry.Rdx, &entry.R8, &entry.R9};
    M128A *const floating[4] = {&entry.Xmm0, &entry.Xmm1, &entry.Xmm2, &entry.Xmm3};
    for (std::size_t i = 0; i < arguments.size(); ++i)
    {
        if (arguments[i].is_float)
        {
            *floating[i] = M128A{arguments[i].bits, 0};
        }
        else
        {
            *integer[i] = arguments[i].bits;
        }
    }
    check_hr(c.advanced->SetThreadContext(&entry, sizeof(entry)), "Could not start the function call");

    slot.thread = thread_id;
    slot.key = key;
    slot.in_use = true;
    slot.started = steady::now();
    c.active = &slot;
    c.crash_code = 0;
    c.skipped_hits = 0;
    c.break_in_wanted = false;
    stepping_ = false; // a step in progress ended at this hit
    const auto frozen_until = slot.started + std::chrono::milliseconds(kCallFreezeMs);
    auto limit = c.line_limit.value_or(slot.started + std::chrono::milliseconds(kCallLimitMs));
    // A step can't be picked up in the middle of a call. So its thread stays where it is, also when the others are
    // released, and resume_silently plans the step anew from there.
    frozen_threads stepping_thread;
    if (step_)
    {
        remove_step_breakpoint();
        step_->engine_steps = true;
        if (step_->thread != thread_id)
        {
            stepping_thread.freeze({step_->thread}, thread_id);
            limit = (std::min)(limit, slot.started + std::chrono::milliseconds(kCallLimitDuringStepMs));
        }
    }
    c.look_at = (std::min)(frozen_until, limit);
    frozen_threads frozen;
    // The engine's list: a Toolhelp snapshot walks every process and takes 35 ms.
    ULONG thread_count = 0;
    (void)system_objects_->GetNumberThreads(&thread_count);
    std::vector<ULONG> thread_ids(thread_count);
    if (thread_count != 0 && SUCCEEDED(system_objects_->GetThreadIdsByIndex(0, thread_count, nullptr, thread_ids.data())))
    {
        frozen.freeze(thread_ids, thread_id);
    }
    bool thawed = false;

    bool send_break_in = false;
    // Stop waiting for the call: thaw, and take the target back with a break-in, so
    // the caller always gets a stopped target.
    const auto leave_running = [&](call_status status) {
        frozen.thaw();
        thawed = true;
        result.status = status;
        c.break_in_wanted = true;
        send_break_in = true;
    };

    ULONG resume = DEBUG_STATUS_GO;
    for (bool waiting = true; waiting;)
    {
        check_hr(control_->SetExecutionStatus(resume), "Could not resume for the function call");
        resume = DEBUG_STATUS_GO;
        if (std::exchange(send_break_in, false))
        {
            interrupt(); // only now: sent while the engine's status is BREAK it gets lost
        }
        const auto left =
            std::chrono::duration_cast<std::chrono::milliseconds>(c.look_at - steady::now()).count();
        c.stop = call_stop::none;
        stopped_on_swallowed_int3_ = false;
        in_wait_for_event_.store(true);
        const HRESULT hr = control_->WaitForEvent(
            kWaitDefaultFlags, static_cast<ULONG>(std::clamp<long long>(left, 1, kCallSliceMs)));
        in_wait_for_event_.store(false);
        if (FAILED(hr))
        {
            ULONG status = 0;
            (void)control_->GetExecutionStatus(&status);
            spdlog::warn("the wait for call '{}' failed: {:#x}, engine status {}, stop {}", key,
                         static_cast<std::uint32_t>(hr), status, static_cast<int>(c.stop));
            c.stop = call_stop::surfaced; // the process is gone
        }

        switch (hr == S_FALSE ? call_stop::none : c.stop)
        {
        case call_stop::returned:
        {
            std::uint64_t values[3] = {};
            (void)::ReadProcessMemory(c.process, reinterpret_cast<void *>(slot.page + stub::result_slots), values,
                                      sizeof(values), nullptr);
            result.rax = values[0];
            result.xmm0 = values[1];
            result.status = values[2] == stub::state_returned
                                ? call_status::returned
                                : (c.crash_code == kCppException ? call_status::threw : call_status::crashed);
            (void)restore_called_thread(slot);
            waiting = false;
            continue;
        }
        case call_stop::second_chance:
            result.status = call_status::crashed;
            (void)restore_called_thread(slot);
            resume_handled_ = true; // `g` would pass the exception on and end the process
            waiting = false;
            continue;
        case call_stop::our_break_in:
            waiting = false;
            continue;
        case call_stop::surfaced:
            result.status = call_status::interrupted;
            c.surfaced = true;
            waiting = false;
            continue;
        case call_stop::look:
        case call_stop::none:
            break;
        }
        if (stopped_on_swallowed_int3_)
        {
            resume = DEBUG_STATUS_GO_HANDLED;
        }
        if (c.break_in_wanted)
        {
            continue; // the break-in is on its way; a lost one is sent again
        }
        const auto now = steady::now();
        if (is_call_abandon_wanted && is_call_abandon_wanted())
        {
            leave_running(call_status::interrupted);
        }
        else if (now >= limit)
        {
            leave_running(call_status::still_running);
        }
        else if (!thawed && now >= frozen_until)
        {
            frozen.thaw();
            thawed = true;
            c.look_at = limit;
        }
    }
    frozen.thaw();
    c.active = nullptr;
    c.break_in_wanted = false;
    if (step_end_wanted_)
    {
        end_step();
    }
    result.skipped_hits = c.skipped_hits;
    if (result.status == call_status::crashed)
    {
        result.error = exception_name(c.crash_code);
    }
    if (result.status != call_status::returned || result.skipped_hits != 0 || thawed)
    {
        const double ms = std::chrono::duration<double, std::milli>(steady::now() - slot.started).count();
        spdlog::info("call '{}' on thread {:#x}: status {} {} in {:.1f} ms, thawed {}, breakpoint hits skipped {}", key,
                     thread_id, static_cast<int>(result.status), result.error, ms, thawed, result.skipped_hits);
    }
    return result;
}
} // namespace dap_dbgeng::debugger
