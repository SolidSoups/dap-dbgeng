#pragma once

#include "debugger/debugger_types.h"
#include "util/break_in_repeats.h"
#include "util/step_plan.h"
#include <map>
#include <set>

struct IModelObject;

namespace dap_dbgeng::util
{
struct call_expression;
}

namespace dap_dbgeng::debugger
{
class pdb_symbols;

// The adapter's hard memory limit (DAPDBGENG_MEMORY_CAP_MB, default 5120),
// enforced with a job object in main.cpp.
std::uint64_t memory_hard_limit_bytes();

// Direct dbgeng.h COM wrapper around a single debug-engine session, calling
// IDebugClient5 / IDebugControl7 / IDebugSymbols3 / IDebugSystemObjects /
// IDebugRegisters2 / IDebugDataSpaces4 / IDebugSymbolGroup2 / IDebugBreakpoint
// directly.
//
// Threading: dbgeng has thread affinity. Every method (except interrupt(),
// see debugger_session_break_in.cpp) must be called
// from the single dbgeng worker thread that constructed the session.
class debugger_session
{
  public:
    // Constructs the engine. enginePath may be a directory or a path to
    // dbgeng.dll; the containing directory's dbgeng.dll is LoadLibrary'd first so
    // the engine and its peers resolve, then DebugCreate(IDebugClient) is called.
    explicit debugger_session(const std::string &engine_path);
    ~debugger_session();

    debugger_session(const debugger_session &) = delete;
    debugger_session &operator=(const debugger_session &) = delete;

    // Event callbacks. Raised from the dbgeng callbacks.
    std::function<void(std::uint32_t)> on_breakpoint_hit;
    std::function<void(int)> on_exception_hit;
    std::function<void()> on_break_hit;
    std::function<void(int)> on_process_exited;
    std::function<void()> on_session_ended;
    std::function<void()> on_thread_started;
    std::function<void()> on_thread_exited;
    std::function<void(const std::string &)> on_output_received;
    // True while a pause or breakpoint update waits for the target to stop.
    // Asked from the Exception callback for an engine break-in (util/stray_break.h).
    std::function<bool()> is_stop_wanted;
    // Off: stray int3s (late hits, extra engine break-ins) are only classified
    // and logged. On: they are continued as handled (util::should_swallow_int3).
    bool swallow_stray_int3s = false;

    // Process server (dbgsrv) -------------------------------------------------
    void connect_process_server(const std::string &connection_string);

    // Enumerate running processes via the engine. With no process server connected
    // this lists local processes; after connect_process_server it lists processes
    // on the remote (dbgsrv) host. Used by the adapter's --list-processes mode.
    std::vector<process_info> list_processes();
    std::uint64_t process_server_handle() const;

    // Targets -----------------------------------------------------------------
    void launch(const std::string &executable_path, std::optional<std::string> arguments = std::nullopt,
                std::optional<std::string> working_directory = std::nullopt);
    // Create the process on a dbgsrv process server host. Paths (program, cwd)
    // are paths on that host.
    void launch_remote(const std::string &connection_string, const std::string &executable_path,
                       std::optional<std::string> arguments = std::nullopt,
                       std::optional<std::string> working_directory = std::nullopt);
    // Attach through whatever process server is currently connected; with none
    // connected (the default) this attaches to a local process. The attach-by-name
    // flow uses this after connecting the server itself to resolve the pid there.
    void attach(int process_id);
    void attach_remote(const std::string &connection_string, int process_id);
    void attach_kernel(const std::string &connection_string);
    void open_dump_file(const std::string &dump_file_path);
    // Resolve a pid from an executable basename (e.g. "myservice.exe"), locally
    // or on the connected process server. Empty when no such process exists.
    std::optional<std::uint32_t> try_find_process_id_by_executable_name(const std::string &executable_name);

    // Execution ---------------------------------------------------------------
    void continue_();
    // Resumes after a stop the user doesn't see and keeps a pending step alive (debugger_session_step.cpp). Returns
    // true when that step is complete: the target stays stopped and the caller reports it.
    bool resume_silently(bool breakpoints_changed = false);
    // The user sees a stop: a pending step is over.
    void end_step();
    bool is_step_pending() const
    {
        return step_.has_value();
    }
    void step_into();
    void step_over();
    void step_out();
    void enable_instruction_stepping();
    void interrupt();
    void wait_for_event(std::uint32_t timeout = INFINITE);

    // Function calls (debugger_session_calls.cpp) -----------------------------
    // Runs a function on the current thread, which must be stopped at one of the
    // adapter's breakpoints, and returns with the target stopped and the thread as
    // it was. A call that takes too long is left running; its thread is restored
    // when it returns. Wait loop only, never from an engine callback.
    call_result call_function(const std::string &key, std::uint64_t address,
                              const std::vector<call_argument> &arguments);
    // An earlier call with this key was left running and hasn't returned.
    bool is_call_running(const std::string &key) const;
    // Before evaluating a breakpoint hit: forgets the previous hit's surfaced stop.
    void begin_hit_evaluation();
    // A call in this hit ended with a stop of another thread that the user must see
    // (already reported): don't resume.
    bool call_surfaced_stop() const;
    // Asked during a call: a pause, breakpoint update or disconnect wants the target.
    std::function<bool()> is_call_abandon_wanted;
    // Asked during a call: the breakpoint has no condition, hit count or log message.
    std::function<bool(std::uint32_t)> is_plain_breakpoint;
    // Evaluates a logpoint expression that calls functions (debugger_session_call_expression.cpp).
    call_text evaluate_call(const util::call_expression &expression, const std::string &key);
    // The first name the evaluator would search every module's symbols for, if any.
    std::optional<std::string> name_out_of_sight(const std::string &expression);
    // A module was loaded or unloaded since the last time this was asked.
    bool take_modules_changed();
    // The address of a symbol ("module!name"), 0 if unknown.
    std::uint64_t try_get_symbol_offset(const std::string &name);

    // Breakpoints -------------------------------------------------------------
    std::uint32_t set_breakpoint(const std::string &file_path, int line);
    std::vector<source_breakpoint_result> set_source_breakpoints(const std::string &file_path,
                                                                 const std::vector<int> &lines);
    std::vector<source_breakpoint_result> set_source_breakpoints(
        const std::string &file_path, const std::vector<source_breakpoint_spec> &breakpoints);
    // Function-name breakpoints ("bu name"). Each call replaces the previous
    // set, mirroring DAP setFunctionBreakpoints semantics. Results are in
    // request order; verified means the engine accepted the location.
    std::vector<source_breakpoint_result> set_function_breakpoints(const std::vector<std::string> &names);
    // Instruction (address) breakpoints ("bp <address>"). Replaces the previous set.
    std::vector<source_breakpoint_result> set_instruction_breakpoints(const std::vector<std::uint64_t> &addresses);
    // Data (hardware) breakpoints ("ba [r|w]<size> <address>"). Replaces the previous set.
    std::vector<source_breakpoint_result> set_data_breakpoints(const std::vector<data_breakpoint_spec> &breakpoints);
    // Break on first-chance C++ exceptions (sxe/sxd e06d7363).
    void set_cpp_first_chance_break(bool enabled);
    std::vector<breakpoint_state> get_breakpoint_states();
    void clear_all_breakpoints();

    // Stack / vars ------------------------------------------------------------
    std::vector<stack_frame_info> get_stack_trace(int max_frames = 128);
    stack_trace_details get_stack_trace_details(int max_frames = 128);
    std::vector<named_value_info> get_locals(std::uint32_t frame_number);
    // Locals for a frame as a tree, with struct/class members expanded (up to a
    // depth and node-count cap). Used by the scopes/variables handlers to render
    // expandable locals; get_locals stays the flat form used by setVariable.
    std::vector<variable_node> get_locals_tree(std::uint32_t frame_number);
    // Assigns a local or a nested struct field, named by its in-scope expression
    // (e.g. "t.origin.x"), through the engine's symbol group - the native write
    // counterpart of get_locals_tree's reads. Returns the field's refreshed
    // value/type. Throws if the expression cannot be resolved or assigned.
    variable_node set_local_value(std::uint32_t frame_number, const std::string &expression, const std::string &value);
    // Reads a frame-scoped expression (e.g. "t.origin.x") through the scope
    // symbol group - the read counterpart of set_local_value.
    variable_node get_local_value(std::uint32_t frame_number, const std::string &expression);
    // Resolves an in-scope expression (e.g. "watched" or "t.origin.x") to its
    // absolute address and byte size, for data breakpoints and memory views.
    // Throws if the expression cannot be resolved or has no address.
    std::pair<std::uint64_t, std::uint32_t> get_symbol_address(std::uint32_t frame_number,
                                                               const std::string &expression);
    std::vector<named_value_info> get_registers(std::uint32_t frame_number);
    std::optional<source_location> try_get_frame_source(std::uint64_t instruction_offset);

    // Threads -----------------------------------------------------------------
    std::vector<std::uint32_t> get_thread_ids();
    std::uint32_t get_current_thread_id();
    void set_current_thread(std::uint32_t system_thread_id);

    // Symbols / source --------------------------------------------------------
    void set_symbol_path(const std::vector<std::string> &symbol_paths);
    void set_source_path(const std::vector<std::string> &source_paths);
    void enable_source_line_support();
    void enable_source_line_stepping();
    void reload_symbols(std::optional<std::string> module_name = std::nullopt);

    // Memory ------------------------------------------------------------------
    std::vector<disassembled_instruction_info> disassemble(std::uint64_t memory_address, int instruction_offset,
                                                           int instruction_count, bool resolve_symbols);
    // Reads up to `count` bytes of debuggee virtual memory; the result may be
    // shorter when the range is partially unreadable.
    std::vector<unsigned char> read_memory(std::uint64_t address, std::uint32_t count);
    // Writes bytes to debuggee virtual memory; returns the bytes written.
    std::uint32_t write_memory(std::uint64_t address, const std::vector<unsigned char> &bytes);

    // Modules -------------------------------------------------------------------
    std::vector<module_info> get_modules();
    std::string guess_owning_module(const std::string &source_path);

    // Data model (debugger_session_model.cpp) -------------------------------------
    // Values read the way `dx` reads them, with natvis applied. All calls run on
    // the dispatcher thread; handles stay valid until invalidate_model_handles().
    bool model_available();
    std::vector<model_value> get_model_locals(std::uint32_t frame_number);
    model_value evaluate_model(std::uint32_t frame_number, const std::string &expression);
    std::vector<model_value> get_model_children(std::uint64_t handle);
    // Thread-safe: marks every handle stale; they are released on the next
    // data model call (which runs on the dispatcher thread).
    void invalidate_model_handles();


    // The last exception event observed, if any (valid while stopped on it).
    std::optional<last_exception_info> get_last_exception() const
    {
        return last_exception_;
    }

    // Command -----------------------------------------------------------------
    std::string execute_command_with_output(const std::string &command, bool suppress_output_events = false);

    // Detach / terminate ------------------------------------------------------
    void detach_current_process();
    void detach_all_processes();
    void terminate_current_process();

    // Props -------------------------------------------------------------------
    // Dispatcher thread only.
    bool is_detached() const
    {
        return detached_;
    }
    bool is_kernel() const
    {
        return is_kernel_;
    }

    // Test helpers. ----------------------------------------------------------
    static bool try_parse_breakpoint_id(const std::string &description, std::uint32_t &breakpoint_id);
    static int get_stack_trace_fetch_count(int total_frames, int max_frames);

  private:
    // COM event-callback shim, raises the std::function members.
    class event_callbacks;
    // COM output-callback shim, routes text into the capture buffer / forwards.
    class output_callbacks;

    void evaluate_object(std::uint32_t frame_number, const std::string &expression, IModelObject **out);
    typed_value evaluate_typed(const std::string &expression);
    std::string object_text(std::uint64_t module, const std::string &type, std::uint64_t address);
    bool has_model_method(const std::string &object, const std::string &name);
    pdb_symbols &call_symbols();
    class call_interpreter;
    std::shared_ptr<pdb_symbols> call_symbols_;
    std::atomic<bool> modules_changed_{false};
    // The thread and instruction are still those of the last breakpoint hit.
    bool is_at_hit() const;

    enum class call_stop;
    struct call_slot;
    struct call_state;
    std::shared_ptr<call_state> calls_; // shared_ptr: the type stays incomplete here
    call_state &ensure_call_state();
    call_slot *prepare_call_slot(std::string &error);
    call_result run_call(call_slot &slot, const std::string &key, std::uint64_t address,
                         const std::vector<call_argument> &arguments);
    bool restore_called_thread(call_slot &slot);
    std::optional<unsigned long> handle_exception_for_calls(std::uint32_t code, std::uint64_t address,
                                                            bool first_chance);
    std::optional<unsigned long> handle_breakpoint_for_calls(std::uint32_t breakpoint_id, std::uint64_t address);
    bool is_silent_call_stop() const;
    bool is_call_break_in_wanted() const;
    void note_process_exit_for_calls();
    void note_modules_changed();
    bool is_call_stub_address(std::uint64_t address) const;
    // The last reported breakpoint hit: the only place a call may start.
    std::uint32_t hit_thread_ = 0;
    std::uint64_t hit_address_ = 0;
    // The next `g` must mark the last exception as handled.
    bool resume_handled_ = false;
    bool last_int3_was_break_in_ = false;

    void wire_events();
    void execute_debugger_command(const std::string &command, const std::string &message);
    void throw_if_disposed() const;

    void attach_process_native(std::uint64_t process_server_handle, int process_id);
    void disconnect_process_server();

    void set_current_thread_user(std::uint32_t system_thread_id);
    void set_current_thread_kernel(std::uint32_t system_thread_id);

    // Disassemble `count` instructions forward from / backward up to an address using
    // the engine's instruction decoder (IDebugControl::Disassemble), reading the raw
    // bytes via the data spaces interface.
    std::vector<disassembled_instruction_info> disassemble_range(std::uint64_t start_address, int count,
                                                                 bool resolve_symbols);
    std::vector<disassembled_instruction_info> disassemble_backward(std::uint64_t end_address, int count,
                                                                    bool resolve_symbols);
    std::optional<disassembled_instruction_info> disassemble_one(std::uint64_t address, bool resolve_symbols,
                                                                 std::uint64_t &end_offset);
    std::optional<std::string> try_get_frame_name(std::uint64_t instruction_offset);
    bool try_get_symbol_start(std::uint64_t instruction_offset, std::uint64_t &symbol_start);

    std::uint32_t get_last_breakpoint_id();
    std::vector<int> get_configured_breakpoint_ids();
    void clear_source_breakpoints(const std::string &normalized_path);
    // Replace-all helper shared by the function/instruction/data breakpoint
    // setters: clears `tracked_ids`, runs one engine command per breakpoint
    // (id-diffing to learn the new id), and re-fills `tracked_ids`.
    std::vector<source_breakpoint_result> set_command_breakpoints(std::vector<int> &tracked_ids,
                                                                  const std::vector<std::string> &commands,
                                                                  const std::vector<std::string> &failure_labels);

    // Scopes to `frame_number`, opens the scope symbol group, and adds
    // `expression` as a symbol; returns the owned group (caller releases) and
    // fills `symbol_index`. Shared by the local-value and symbol-address paths.
    IDebugSymbolGroup2 *open_scope_symbol_group(std::uint32_t frame_number, const std::string &expression,
                                                ULONG &symbol_index);

    // Output capture.
    void begin_output_capture(bool suppress_output_events);
    std::string end_output_capture();
    void discard_output_capture();
    void handle_output_received(const std::string &text);

    // A step the user asked for, until it ends (debugger_session_step.cpp).
    struct pending_step
    {
        util::step_kind kind = util::step_kind::over;
        const char *command = "p";
        ULONG thread = 0;
        ULONG engine_thread = 0;
        std::uint64_t frame = 0; // which frame it started in, by its caller's stack pointer
        std::uint64_t return_address = 0;
        std::uint64_t address = 0;
        std::uint64_t stack = 0;
        std::pair<std::string, std::uint32_t> line;
        bool by_instruction = false;
        bool engine_steps = false;  // the engine's own step is under way; a break loses it
        bool call_returned = false; // a logpoint's function call that was left running came back on its thread
        // Where it is picked up after a break:
        std::uint64_t pickup = 0;
        std::uint64_t least_stack = 0; // a lower stack pointer there is an inner level of a recursion
        bool done_there = false;       // else the step is issued again there
        bool on_user_breakpoint = false;
        // The thread may not have run its first instruction yet. The engine can then report the breakpoint it starts
        // from once more, which is no new hit: the registers are the same. Every hit of another thread can cause one
        // (nine in a row in the editor). The limit is for a one-line loop that comes back to its own breakpoint with
        // the same registers.
        bool unmoved = true;
        int start_repeats_left = 100;
        std::vector<std::uint64_t> registers;
    };
    enum class step_stop
    {
        none,
        picked_up,
        at_start,
        unfinished,
    };
    enum class pickup_result
    {
        finished,
        repeated,
        waiting,
    };
    std::optional<pending_step> step_;
    step_stop step_stop_ = step_stop::none; // the last break was the step's own business
    bool step_end_wanted_ = false;
    bool event_seen_ = false; // a breakpoint or exception callback ran during this wait
    void begin_step(util::step_kind kind);
    bool is_step_unfinished() const;
    void lose_step(const char *why);
    void repeat_step();
    bool finish_or_repeat_step();
    pickup_result plan_pickup(std::uint32_t event_thread);
    void remove_step_breakpoint();
    std::optional<unsigned long> handle_breakpoint_for_step(std::uint32_t breakpoint_id, std::uint64_t address);
    unsigned long continue_swallowed_int3() const;
    unsigned long pass_exception_on(const EXCEPTION_RECORD64 &exception, unsigned long answer);
    bool is_user_breakpoint_at(std::uint64_t address) const;
    std::optional<std::uint64_t> true_instruction_at(std::uint64_t address) const;
    std::uint64_t follow_jumps(std::uint64_t address) const;
    std::vector<DEBUG_STACK_FRAME> walk_stack(std::uint64_t instruction, std::uint32_t most) const;
    std::pair<std::string, std::uint32_t> line_at(std::uint64_t address) const;
    std::uint64_t instruction_pointer() const;
    std::vector<std::uint64_t> general_registers() const;
    std::uint64_t stack_pointer() const;
    bool is_call_left_on(std::uint32_t thread) const;
    bool is_call_active() const;

    // A hit the engine reports twice (debugger_session_repeats.cpp).
    struct thread_hit
    {
        ULONG thread = 0;
        std::uint64_t address = 0;
        std::vector<std::uint64_t> registers;
    };
    std::optional<thread_hit> resumed_hit_;         // the last reported hit, until the first event after its resume
    std::map<ULONG, thread_hit> hits_to_come_again_; // by thread: caught before it had left its breakpoint
    void note_event();
    bool is_repeated_hit(std::uint64_t address);
    unsigned long continue_repeated_hit();
    void forget_repeated_hit(ULONG thread);
    void forget_repeated_hits();
    bool stopping_on_repeat_ = false;

    // Hits that repeat while a break-in is on its way (util/break_in_repeats.h). The engine's thread only.
    util::break_in_repeats break_in_repeats_;
    bool is_held_by_break_in(std::uint32_t breakpoint_id); // right after is_repeated_hit
    void log_dropped_hits();
    void start_hits_over();

    // The engine handle (QI'd into every IDebugXxx interface we need).
    HMODULE dbgeng_module_ = nullptr;
    // The engine's own dbghelp, loaded ahead of it so the engine does not bind
    // to the System32 copy (see the constructor).
    HMODULE dbghelp_module_ = nullptr;
    IDebugClient5 *client_ = nullptr;
    IDebugControl7 *control_ = nullptr;
    IDebugSymbols3 *symbols_ = nullptr;
    IDebugSystemObjects *system_objects_ = nullptr;
    IDebugRegisters2 *registers_ = nullptr;
    IDebugDataSpaces4 *data_spaces_ = nullptr;

    event_callbacks *event_callbacks_ = nullptr;
    output_callbacks *output_callbacks_ = nullptr;

    // Data model state (debugger_session_model.cpp). shared_ptr so the type can
    // stay incomplete here; released before the engine in the destructor.
    struct model_state;
    std::shared_ptr<model_state> model_;
    std::atomic<bool> model_handles_stale_{false};
    bool visualizers_attempted_ = false;
    model_state *ensure_model();

    // Memory guard (debugger_session_memory_guard.cpp).
    std::thread memory_watchdog_;
    std::atomic<bool> memory_watchdog_stop_{false};
    std::atomic<bool> in_wait_for_event_{false};
    // When the last interrupt() was sent (GetTickCount64), 0 once its break-in
    // arrived. The watchdog thread resends one that got lost.
    std::atomic<std::uint64_t> interrupt_sent_tick_{0};
    std::atomic<int> break_ins_resent_{0};
    // Break-in threads that haven't reached their int3, and the interrupt they belong to (its tick).
    std::atomic<int> break_ins_out_{0};
    std::atomic<std::uint64_t> break_in_tick_{0};
    std::uint64_t break_in_on_its_way() const;
    void break_in_arrived();
    std::atomic<std::uint64_t> last_event_tick_{0};
    void resend_lost_interrupt();

    // Stopping the target, and the engine's lost "suspended" bit (debugger_session_break_in.cpp).
    std::atomic<HANDLE> target_process_{nullptr}; // local user-mode targets only
    std::vector<DWORD> first_threads_;            // the target's threads at the first stop
    bool suspend_checked_ = false;
    bool detached_ = false;
    std::atomic<bool> drain_over_{false}; // the detach drain took too long: stop at the next int3
    std::mutex engine_resume_gate_;       // held to enter WaitForEvent and to detach
    void remember_target();
    void forget_target();
    void send_break_in();
    HRESULT wait_in_engine(unsigned long flags, unsigned long timeout);
    bool detach_without_engine();
    void resume_target_left_suspended();
    const std::thread::id engine_thread_ = std::this_thread::get_id();
    void start_memory_guard();
    void stop_memory_guard();
    void release_stale_model_handles();
    void ensure_visualizers();

    bool disposed_ = false;
    bool terminate_debuggee_on_dispose_ = true;
    // Set for attached processes: dispose detaches instead of terminating.
    bool detach_debuggee_on_dispose_ = false;
    bool is_kernel_ = false;
    std::uint64_t process_server_handle_ = 0;

    std::mutex output_capture_sync_;
    std::unique_ptr<std::string> output_capture_;
    bool suppress_captured_output_forwarding_ = false;

    // Per-path configured breakpoint ids (case-insensitive key), so a new
    // setSourceBreakpoints for a file clears the file's previous breakpoints.
    std::map<std::string, std::vector<int>> source_breakpoint_ids_by_path_;

    // Per-kind configured breakpoint ids, so each replace-all DAP request
    // (setFunctionBreakpoints / setInstructionBreakpoints / setDataBreakpoints)
    // clears only its own previous set.
    std::vector<int> function_breakpoint_ids_;
    std::vector<int> instruction_breakpoint_ids_;
    std::vector<int> data_breakpoint_ids_;

    // Last exception event, captured by the engine callback; cleared whenever
    // execution resumes so exceptionInfo never describes a stale stop.
    std::optional<last_exception_info> last_exception_;
    // Mirrors the sxe/sxd e06d7363 filter so the exception callback lets
    // first-chance C++ exceptions run when the filter is off.
    bool cpp_first_chance_break_ = false;

    // Every code address the adapter had a breakpoint at during this session,
    // recorded whenever breakpoints are listed, hit, or about to be cleared.
    // A 0x80000003 at one of them that is no longer a live breakpoint is a late
    // hit (util/stray_break.h). Dispatcher thread only.
    std::set<std::uint64_t> adapter_breakpoint_addresses_;
    std::uint64_t dbg_break_point_offset_ = 0;
    // Number of break-ins sent; logged with each classified int3.
    std::atomic<int> interrupts_sent_{0};
    // Records the addresses of all live breakpoints (before a `bc`).
    void remember_breakpoint_addresses();
    // Classifies (and logs) a first-chance 0x80000003; returns true to continue
    // it as handled. Called from the Exception callback.
    bool handle_stray_int3(std::uint64_t address);
    // Runs the target briefly before a detach so queued late hits are delivered
    // and continued (debugger_session_command.cpp).
    void drain_late_hits_before_detach();
    // Turns the engine's own int3 filter off, so only the Exception callback
    // decides whether an int3 stops (debugger_session_execution.cpp).
    void leave_int3_to_the_callback();
    // The last Breakpoint/Exception callback continued a stray int3.
    bool last_event_swallowed_ = false;
    std::uint64_t swallowed_address_ = 0;
    std::uint32_t swallowed_code_ = 0;
    // The engine stopped on it anyway; wait_for_event resumes.
    bool stopped_on_swallowed_int3_ = false;
    // The last resume was a step, not `g`.
    bool stepping_ = false;
    // True when the engine's last event is that int3, not a step that ended since.
    bool is_last_event_swallowed();
    // Set by the first engine break-in (the attach's), which always stops.
    bool first_break_in_seen_ = false;
};
} // namespace dap_dbgeng::debugger
