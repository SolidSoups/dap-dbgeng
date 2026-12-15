#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace dap_dbgeng::debugger
{
// A resolved source position (file path + 1-based line).
struct source_location
{
    std::string path;
    int line = 0;
};

// A single disassembled instruction.
struct disassembled_instruction_info
{
    std::uint64_t address = 0;
    std::string instruction;
    std::optional<std::string> instruction_bytes;
    std::optional<std::string> symbol;
    std::optional<source_location> source;
    bool is_invalid = false;
};

// A name/value pair for scopes and variables.
struct named_value_info
{
    std::string name;
    std::string value;
};

// A local variable as a tree node, so structured values (structs, classes,
// nested aggregates) can be expanded. `children` is populated up to a depth cap
// during enumeration; `is_expandable` is set when the engine reports children we
// did not inline (depth/budget cap reached), so a client can still show the
// expand affordance. Leaf scalars have no children and is_expandable == false.
struct variable_node
{
    std::string name;
    std::string value;
    std::string type;
    bool is_expandable = false;
    // Absolute address and byte size when the symbol has one (0 when
    // enregistered or unknown); feeds memoryReference and data breakpoints.
    std::uint64_t address = 0;
    std::uint32_t size = 0;
    std::vector<variable_node> children;
};

// A value read through the debugger data model (the engine behind `dx`), so
// natvis visualizers apply: FString shows its text, TArray its elements.
// `handle` is nonzero when the value has children; pass it to
// debugger_session::get_model_children while the target is still stopped.
struct model_value
{
    std::string name;
    std::string value;
    std::string type;
    std::uint64_t handle = 0;
    std::uint64_t address = 0;
    std::uint32_t size = 0;
};

// A loaded module as reported by the engine.
struct module_info
{
    std::string name;
    std::string image_path;
    std::uint64_t base = 0;
    std::uint32_t size = 0;
    std::string symbol_status;
};

// The most recent exception event (set by the engine callback while the
// debuggee is stopped on an exception).
struct last_exception_info
{
    std::uint32_t code = 0;
    std::uint64_t address = 0;
    bool first_chance = false;
};

// One requested data (hardware) breakpoint: an address, a byte size (1/2/4/8),
// and whether it also breaks on reads.
struct data_breakpoint_spec
{
    std::uint64_t address = 0;
    std::uint32_t size = 0;
    bool break_on_read = false;
};

// A single stack frame.
struct stack_frame_info
{
    std::uint32_t frame_number = 0;
    std::uint64_t instruction_offset = 0;
    std::optional<std::string> name;
    std::optional<source_location> source;
};

// A stack trace plus the total frame count for paging.
struct stack_trace_details
{
    std::vector<stack_frame_info> frames;
    int total_frames = 0;
};

// A requested source breakpoint (line + optional condition).
struct source_breakpoint_spec
{
    int line = 0;
    std::optional<std::string> condition;
};

// The result of configuring a single source breakpoint.
struct source_breakpoint_result
{
    std::optional<int> id;
    int line = 0;
    bool verified = false;
    std::optional<std::string> message;
};

// A breakpoint's engine id, whether it is resolved (bound to an address), and
// its offset.
struct breakpoint_state
{
    int id = 0;
    bool resolved = false;
    std::uint64_t offset = 0;
};

// A value of an expression with its type taken apart, for function calls.
struct typed_value
{
    enum class kind_t
    {
        other,
        boolean,
        integer,
        floating,
        enumeration,
        pointer,
        record
    };
    kind_t kind = kind_t::other;
    std::string type;         // C++ name; for a pointer, of what it points at
    std::uint64_t module = 0; // base of the module that type comes from, if known
    std::uint64_t address = 0; // 0: the value isn't in the target's memory
    std::uint32_t size = 0;
    bool is_signed = false;
    bool points_at_record = false;
    std::uint64_t bits = 0; // integers sign-extended; floating: a double
};

// What a logpoint expression with a call in it came to.
struct call_text
{
    bool is_plain = false; // no C++ call after all: evaluate it as before
    bool crashed = false;  // don't make this call again
    bool permanent = false; // would fail the same way at every hit
    int skipped_hits = 0;
    std::string text;
};

// An argument of a function call in the target: an integer or pointer, or the bits
// of a float or double.
struct call_argument
{
    std::uint64_t bits = 0;
    bool is_float = false;
};

enum class call_status
{
    returned,
    threw,         // a C++ exception the function didn't catch
    crashed,       // access violation, __debugbreak, ...: locks it held stay held
    still_running, // over the time limit; left running
    interrupted,   // a pause, breakpoint update or another thread's stop; left running
    refused,       // not started, see error
};

struct call_result
{
    call_status status = call_status::refused;
    std::uint64_t rax = 0;
    std::uint64_t xmm0 = 0; // low half
    std::string error;
    int skipped_hits = 0; // breakpoint hits passed over during the call
};

// A running process as reported by the engine (locally or over a process server).
struct process_info
{
    std::uint32_t system_id = 0;
    std::string name;
    std::string description;
};
} // namespace dap_dbgeng::debugger
