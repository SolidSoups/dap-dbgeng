#include "debugger/debugger_session.h"

#include "debugger/debugger_session_internal.h"

namespace dap_dbgeng::debugger
{
namespace
{
// Loads the engine's own dbghelp.dll, so the engine binds to it rather than to
// the older copy in System32 (see the constructor). Returns null when there is
// nothing to load, which only costs the features needing the matched pair.
HMODULE load_engine_dbghelp(const std::filesystem::path &engine_directory)
{
    std::error_code error;
    const std::filesystem::path source = engine_directory / "dbghelp.dll";
    if (!std::filesystem::exists(source, error))
    {
        return nullptr;
    }

    // Deliberately no fallback to a copy staged elsewhere: when this directory
    // denies loading (a packaged Store WinDbg does), the engine cannot load its
    // own dbghelp either, so a copy we could load would not change what the
    // engine binds to - it would only hide that remote debugging will not work.
    return ::LoadLibraryW(source.wstring().c_str());
}

// The narrow output callback gets text in the system's ANSI code page (Windows-1252 on a Western European
// install), while DAP carries UTF-8. Unreal sends every log line to an attached debugger, and the "ø" in a Danish
// audio device name arrived as the lone byte 0xF8. Text that can't be converted is passed on unchanged;
// frame_message then replaces the bad bytes
std::string ansi_to_utf8(const char *text)
{
    const std::string_view view(text);
    if (std::all_of(view.begin(), view.end(), [](char c) { return static_cast<unsigned char>(c) < 0x80; }))
    {
        return std::string(view);
    }
    const int view_length = static_cast<int>(view.size());
    const int wide_length = ::MultiByteToWideChar(CP_ACP, 0, view.data(), view_length, nullptr, 0);
    if (wide_length <= 0)
    {
        return std::string(view);
    }
    std::wstring wide(static_cast<std::size_t>(wide_length), L'\0');
    ::MultiByteToWideChar(CP_ACP, 0, view.data(), view_length, wide.data(), wide_length);
    const int length = ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), wide_length, nullptr, 0, nullptr, nullptr);
    if (length <= 0)
    {
        return std::string(view);
    }
    std::string out(static_cast<std::size_t>(length), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), wide_length, out.data(), length, nullptr, nullptr);
    return out;
}
} // namespace

// ---------------------------------------------------------------------------
// COM event-callback sink.
// ---------------------------------------------------------------------------
class debugger_session::event_callbacks : public IDebugEventCallbacks
{
  public:
    explicit event_callbacks(debugger_session *owner) : owner_(owner)
    {
    }

    // IUnknown -------------------------------------------------------------
    STDMETHOD(QueryInterface)(REFIID iid, void **out) override
    {
        if (out == nullptr)
        {
            return E_POINTER;
        }
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IDebugEventCallbacks))
        {
            *out = static_cast<IDebugEventCallbacks *>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHOD_(ULONG, AddRef)() override
    {
        return ++ref_count_;
    }
    STDMETHOD_(ULONG, Release)() override
    {
        const ULONG count = --ref_count_;
        if (count == 0)
        {
            delete this;
        }
        return count;
    }

    // IDebugEventCallbacks -------------------------------------------------
    STDMETHOD(GetInterestMask)(PULONG mask) override
    {
        *mask = DEBUG_EVENT_BREAKPOINT | DEBUG_EVENT_CHANGE_ENGINE_STATE | DEBUG_EVENT_CREATE_PROCESS |
                DEBUG_EVENT_CREATE_THREAD | DEBUG_EVENT_EXCEPTION | DEBUG_EVENT_EXIT_PROCESS | DEBUG_EVENT_EXIT_THREAD |
                DEBUG_EVENT_SESSION_STATUS | DEBUG_EVENT_SYSTEM_ERROR;
        return S_OK;
    }

    STDMETHOD(Breakpoint)(PDEBUG_BREAKPOINT bp) override
    {
        owner_->last_event_swallowed_ = false;
        owner_->event_seen_ = true;
        owner_->note_event();
        ULONG64 offset = 0;
        if (bp != nullptr && SUCCEEDED(bp->GetOffset(&offset)) && offset != 0)
        {
            owner_->adapter_breakpoint_addresses_.insert(offset);
        }
        ULONG own_id = DEBUG_ANY_ID;
        if (bp != nullptr)
        {
            (void)bp->GetId(&own_id);
        }
        if (const auto for_step = owner_->handle_breakpoint_for_step(own_id, offset))
        {
            return *for_step;
        }
        if (owner_->is_repeated_hit(offset) || owner_->is_held_by_break_in(own_id))
        {
            return owner_->continue_repeated_hit();
        }
        const std::uint32_t id = owner_->get_last_breakpoint_id();
        if (const auto during_call = owner_->handle_breakpoint_for_calls(id, offset))
        {
            return *during_call;
        }
        if (owner_->on_breakpoint_hit)
        {
            owner_->on_breakpoint_hit(id);
        }
        return DEBUG_STATUS_BREAK;
    }

    STDMETHOD(Exception)(PEXCEPTION_RECORD64 exception, ULONG first_chance) override
    {
        if (exception == nullptr)
        {
            return DEBUG_STATUS_NO_CHANGE;
        }
        owner_->last_event_swallowed_ = false;
        owner_->event_seen_ = true;
        owner_->note_event();
        if (const auto for_call = owner_->handle_exception_for_calls(exception->ExceptionCode,
                                                                     exception->ExceptionAddress, first_chance != 0))
        {
            return *for_call;
        }
        // A first-chance C++ EH exception (0xE06D7363) stops only when the
        // 'cpp' filter is enabled; returning BREAK here would override the
        // engine's sxd disposition and stop on every locally caught throw.
        if (first_chance != 0 && exception->ExceptionCode == 0xE06D7363u && !owner_->cpp_first_chance_break_)
        {
            return owner_->pass_exception_on(*exception, DEBUG_STATUS_NO_CHANGE);
        }
        // 0x406D1388 is the MSVC thread-naming exception: a program raises it to
        // tell an attached debugger a thread's name and catches it itself. Unreal
        // does this for every thread it creates, so starting PIE stopped in
        // KERNELBASE!RaiseException. Pass it to the program's own handler, as
        // Visual Studio does.
        if (first_chance != 0 && exception->ExceptionCode == 0x406D1388u)
        {
            return owner_->pass_exception_on(*exception, DEBUG_STATUS_GO_NOT_HANDLED);
        }
        // Remember the event so an exceptionInfo request can describe the
        // stop. Set on the dispatcher thread (inside WaitForEvent), read
        // there too via dispatcher-marshaled calls; resuming clears it.
        // A break instruction that isn't a live breakpoint: a late hit on a
        // removed adapter breakpoint, an extra engine break-in, or the user's own
        // int3. Only the first two may be continued (util/stray_break.h).
        if (first_chance != 0 && exception->ExceptionCode == 0x80000003u && !owner_->is_kernel_ &&
            owner_->handle_stray_int3(exception->ExceptionAddress) && !owner_->drain_over_.load())
        {
            owner_->last_event_swallowed_ = true;
            owner_->swallowed_address_ = exception->ExceptionAddress;
            owner_->swallowed_code_ = exception->ExceptionCode;
            return owner_->continue_swallowed_int3();
        }
        owner_->last_exception_ =
            last_exception_info{exception->ExceptionCode, exception->ExceptionAddress, first_chance != 0};
        if (owner_->on_exception_hit)
        {
            owner_->on_exception_hit(static_cast<int>(exception->ExceptionCode));
        }
        return DEBUG_STATUS_BREAK;
    }

    STDMETHOD(CreateThread)(ULONG64 handle, ULONG64 data_offset, ULONG64 start_offset) override
    {
        (void)handle;
        (void)data_offset;
        (void)start_offset;
        owner_->note_event();
        if (owner_->on_thread_started)
        {
            owner_->on_thread_started();
        }
        return DEBUG_STATUS_NO_CHANGE;
    }

    STDMETHOD(ExitThread)(ULONG exit_code) override
    {
        (void)exit_code;
        owner_->note_event();
        if (ULONG thread = 0; SUCCEEDED(owner_->system_objects_->GetCurrentThreadSystemId(&thread)))
        {
            owner_->forget_repeated_hit(thread);
        }
        if (owner_->on_thread_exited)
        {
            owner_->on_thread_exited();
        }
        return DEBUG_STATUS_NO_CHANGE;
    }

    STDMETHOD(CreateProcess)
    (ULONG64 image_file_handle, ULONG64 handle, ULONG64 base_offset, ULONG module_size, PCSTR module_name,
     PCSTR image_name, ULONG check_sum, ULONG time_date_stamp, ULONG64 initial_thread_handle,
     ULONG64 thread_data_offset, ULONG64 start_offset) override
    {
        (void)image_file_handle;
        (void)handle;
        (void)base_offset;
        (void)module_size;
        (void)module_name;
        (void)image_name;
        (void)check_sum;
        (void)time_date_stamp;
        (void)initial_thread_handle;
        (void)thread_data_offset;
        (void)start_offset;
        return DEBUG_STATUS_BREAK;
    }

    STDMETHOD(ExitProcess)(ULONG exit_code) override
    {
        owner_->note_process_exit_for_calls();
        if (owner_->on_process_exited)
        {
            owner_->on_process_exited(static_cast<int>(exit_code));
        }
        return DEBUG_STATUS_NO_CHANGE;
    }

    STDMETHOD(LoadModule)
    (ULONG64 image_file_handle, ULONG64 base_offset, ULONG module_size, PCSTR module_name, PCSTR image_name,
     ULONG check_sum, ULONG time_date_stamp) override
    {
        (void)image_file_handle;
        (void)base_offset;
        (void)module_size;
        (void)module_name;
        (void)image_name;
        (void)check_sum;
        (void)time_date_stamp;
        owner_->note_modules_changed();
        return DEBUG_STATUS_NO_CHANGE;
    }

    STDMETHOD(UnloadModule)(PCSTR image_base_name, ULONG64 base_offset) override
    {
        (void)image_base_name;
        (void)base_offset;
        owner_->note_modules_changed();
        return DEBUG_STATUS_NO_CHANGE;
    }

    STDMETHOD(SystemError)(ULONG error, ULONG level) override
    {
        (void)level;
        if (owner_->on_exception_hit)
        {
            owner_->on_exception_hit(static_cast<int>(error));
        }
        return DEBUG_STATUS_NO_CHANGE;
    }

    STDMETHOD(SessionStatus)(ULONG status) override
    {
        if (status == DEBUG_SESSION_END_SESSION_ACTIVE_TERMINATE || status == DEBUG_SESSION_END_SESSION_ACTIVE_DETACH ||
            status == DEBUG_SESSION_END_SESSION_PASSIVE)
        {
            if (owner_->on_session_ended)
            {
                owner_->on_session_ended();
            }
        }
        return DEBUG_STATUS_NO_CHANGE;
    }

    STDMETHOD(ChangeDebuggeeState)(ULONG flags, ULONG64 argument) override
    {
        (void)flags;
        (void)argument;
        return DEBUG_STATUS_NO_CHANGE;
    }

    STDMETHOD(ChangeEngineState)(ULONG flags, ULONG64 argument) override
    {
        if (flags == DEBUG_CES_EXECUTION_STATUS && argument == kStatusBreak)
        {
            // The engine can stop on an int3 the Exception callback continued (an
            // engine break-in while more interrupts are outstanding). Reporting
            // nothing left the target stopped while the client thought it ran:
            // wait_for_event resumes it, and picks a pending step up again. A
            // step that can't be picked up is shown as a stop.
            if (owner_->is_step_unfinished())
            {
                owner_->step_stop_ = step_stop::unfinished;
            }
            if (std::exchange(owner_->stopping_on_repeat_, false))
            {
                owner_->stopped_on_swallowed_int3_ = true;
                return DEBUG_STATUS_NO_CHANGE;
            }
            if (owner_->step_stop_ != step_stop::none)
            {
                return DEBUG_STATUS_NO_CHANGE; // the pending step's own breakpoint: wait_for_event goes on with it
            }
            if (owner_->last_event_swallowed_)
            {
                owner_->last_event_swallowed_ = false;
                if (owner_->is_last_event_swallowed())
                {
                    if (!owner_->stepping_ || owner_->step_)
                    {
                        owner_->stopped_on_swallowed_int3_ = true;
                        return DEBUG_STATUS_NO_CHANGE;
                    }
                    if (owner_->on_exception_hit)
                    {
                        owner_->on_exception_hit(static_cast<int>(0x80000003u));
                    }
                }
            }
            if (owner_->is_silent_call_stop())
            {
                return DEBUG_STATUS_NO_CHANGE;
            }
            if (owner_->on_break_hit)
            {
                owner_->on_break_hit();
            }
        }
        else if (flags == DEBUG_CES_EXECUTION_STATUS && argument == kStatusNoDebuggee)
        {
            if (owner_->on_session_ended)
            {
                owner_->on_session_ended();
            }
        }
        return DEBUG_STATUS_NO_CHANGE;
    }

    STDMETHOD(ChangeSymbolState)(ULONG flags, ULONG64 argument) override
    {
        (void)flags;
        (void)argument;
        return DEBUG_STATUS_NO_CHANGE;
    }

  private:
    debugger_session *owner_;
    std::atomic<ULONG> ref_count_{1};
};

// ---------------------------------------------------------------------------
// COM output-callback sink.
// ---------------------------------------------------------------------------
class debugger_session::output_callbacks : public IDebugOutputCallbacks
{
  public:
    explicit output_callbacks(debugger_session *owner) : owner_(owner)
    {
    }

    STDMETHOD(QueryInterface)(REFIID iid, void **out) override
    {
        if (out == nullptr)
        {
            return E_POINTER;
        }
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IDebugOutputCallbacks))
        {
            *out = static_cast<IDebugOutputCallbacks *>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHOD_(ULONG, AddRef)() override
    {
        return ++ref_count_;
    }
    STDMETHOD_(ULONG, Release)() override
    {
        const ULONG count = --ref_count_;
        if (count == 0)
        {
            delete this;
        }
        return count;
    }

    STDMETHOD(Output)(ULONG mask, PCSTR text) override
    {
        (void)mask;
        if (text != nullptr && text[0] != '\0')
        {
            owner_->handle_output_received(ansi_to_utf8(text));
        }
        return S_OK;
    }

  private:
    debugger_session *owner_;
    std::atomic<ULONG> ref_count_{1};
};

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------
debugger_session::debugger_session(const std::string &engine_path)
{
    throw_if_null_or_whitespace(engine_path, "enginePath");
    const std::string dbgeng_directory = get_dbgeng_directory(engine_path);

    // Load the engine's own dbghelp.dll first, by full path. dbgeng loads
    // dbghelp by name at runtime, and the loader finds System32's copy (older
    // than the engine, and not matched to it) unless a dbghelp is already
    // loaded or sits next to our executable. A mismatched dbghelp does not fail
    // loudly: local debugging still works, while connecting to a process server
    // fails with ERROR_SERVER_DISABLED. Loading it here binds the name to the
    // engine's own copy for the life of the process. Adjusting the loader's
    // search path instead is not an option - the packaged (Store) WinDbg stops
    // loading at all once SetDllDirectory or SetDefaultDllDirectories is used.
    dbghelp_module_ = load_engine_dbghelp(std::filesystem::path(dbgeng_directory));

    // Load the engine's dbgeng.dll from the resolved directory so the engine and
    // its peers (dbghelp, symsrv, ...) resolve from the same location.
    const std::filesystem::path dll = std::filesystem::path(dbgeng_directory) / "dbgeng.dll";
    dbgeng_module_ = ::LoadLibraryW(dll.wstring().c_str());
    if (dbgeng_module_ == nullptr)
    {
        // Fall back to the system loader (in case the path was a bare directory
        // without dbgeng.dll but the engine is otherwise discoverable on PATH).
        dbgeng_module_ = ::LoadLibraryW(L"dbgeng.dll");
    }
    if (dbgeng_module_ == nullptr)
    {
        throw std::runtime_error(fmt::format("Could not load dbgeng.dll from '{}'.", dbgeng_directory));
    }

    using debug_create_t = HRESULT(WINAPI *)(REFIID, PVOID *);
    auto debug_create =
        reinterpret_cast<debug_create_t>(reinterpret_cast<void *>(::GetProcAddress(dbgeng_module_, "DebugCreate")));
    if (debug_create == nullptr)
    {
        throw std::runtime_error("Could not resolve DebugCreate in dbgeng.dll.");
    }

    IDebugClient *base_client = nullptr;
    check_hr(debug_create(__uuidof(IDebugClient), reinterpret_cast<PVOID *>(&base_client)),
             "Could not create the debug engine client");

    // QueryInterface the specific interface versions we drive.
    HRESULT hr = base_client->QueryInterface(__uuidof(IDebugClient5), reinterpret_cast<PVOID *>(&client_));
    if (SUCCEEDED(hr))
    {
        hr = base_client->QueryInterface(__uuidof(IDebugControl7), reinterpret_cast<PVOID *>(&control_));
    }
    if (SUCCEEDED(hr))
    {
        hr = base_client->QueryInterface(__uuidof(IDebugSymbols3), reinterpret_cast<PVOID *>(&symbols_));
    }
    if (SUCCEEDED(hr))
    {
        hr = base_client->QueryInterface(__uuidof(IDebugSystemObjects), reinterpret_cast<PVOID *>(&system_objects_));
    }
    if (SUCCEEDED(hr))
    {
        hr = base_client->QueryInterface(__uuidof(IDebugRegisters2), reinterpret_cast<PVOID *>(&registers_));
    }
    if (SUCCEEDED(hr))
    {
        hr = base_client->QueryInterface(__uuidof(IDebugDataSpaces4), reinterpret_cast<PVOID *>(&data_spaces_));
    }
    base_client->Release();
    check_hr(hr, "Could not query the debug engine interfaces");

    event_callbacks_ = new event_callbacks(this);   // ref count starts at 1
    output_callbacks_ = new output_callbacks(this); // ref count starts at 1

    wire_events();
    start_memory_guard();
}

debugger_session::~debugger_session()
{
    if (disposed_)
    {
        return;
    }

    stop_memory_guard();
    // Model objects belong to the engine; drop them while it is still alive.
    model_.reset();

    if (client_ != nullptr)
    {
        client_->SetEventCallbacks(nullptr);
        client_->SetOutputCallbacks(nullptr);
    }

    if (terminate_debuggee_on_dispose_ && client_ != nullptr)
    {
        client_->EndSession(DEBUG_END_ACTIVE_TERMINATE);
    }
    else if (detach_debuggee_on_dispose_ && client_ != nullptr)
    {
        // Removes breakpoints and resumes the target. Harmless if a disconnect
        // request already detached.
        client_->EndSession(DEBUG_END_ACTIVE_DETACH);
        resume_target_left_suspended();
    }
    forget_target();

    try
    {
        disconnect_process_server();
    }
    catch (const std::exception &)
    {
    }

    calls_.reset(); // holds an engine interface: before the engine is unloaded
    if (event_callbacks_ != nullptr)
    {
        event_callbacks_->Release();
        event_callbacks_ = nullptr;
    }
    if (output_callbacks_ != nullptr)
    {
        output_callbacks_->Release();
        output_callbacks_ = nullptr;
    }

    if (data_spaces_ != nullptr)
    {
        data_spaces_->Release();
        data_spaces_ = nullptr;
    }
    if (registers_ != nullptr)
    {
        registers_->Release();
        registers_ = nullptr;
    }
    if (system_objects_ != nullptr)
    {
        system_objects_->Release();
        system_objects_ = nullptr;
    }
    if (symbols_ != nullptr)
    {
        symbols_->Release();
        symbols_ = nullptr;
    }
    if (control_ != nullptr)
    {
        control_->Release();
        control_ = nullptr;
    }
    if (client_ != nullptr)
    {
        client_->Release();
        client_ = nullptr;
    }

    if (dbgeng_module_ != nullptr)
    {
        ::FreeLibrary(dbgeng_module_);
        dbgeng_module_ = nullptr;
    }

    if (dbghelp_module_ != nullptr)
    {
        ::FreeLibrary(dbghelp_module_);
        dbghelp_module_ = nullptr;
    }

    disposed_ = true;
}

void debugger_session::wire_events()
{
    check_hr(client_->SetEventCallbacks(event_callbacks_), "Could not register event callbacks");
    check_hr(client_->SetOutputCallbacks(output_callbacks_), "Could not register output callbacks");
}

void debugger_session::throw_if_disposed() const
{
    if (disposed_)
    {
        throw std::runtime_error("debugger_session has been disposed.");
    }
    // dbgeng's state is only safe on the thread that waits for events (debugger_session_break_in.cpp).
    if (std::this_thread::get_id() != engine_thread_)
    {
        spdlog::error("an engine call came from another thread than the engine's");
    }
}
} // namespace dap_dbgeng::debugger
