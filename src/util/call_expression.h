// Splits a logpoint expression that calls a function into its parts:
//
//   [!] object.Method(args)->Other().Field [== operand]
//
// Only the shape is checked here. Whether a name is a C++ function, a data-model
// method (`.Count()`) or nothing at all is decided by whoever knows the symbols.

#pragma once

#include <functional>
#include <string>
#include <vector>

namespace dap_dbgeng::util
{
// `.Name(args)`, `->Name(args)`, `.Field` or `->Field`. The first step has no
// separator when the expression starts with a function name.
struct call_step
{
    enum class link
    {
        none,
        dot,
        arrow
    };
    link by = link::none;
    std::string name; // may be qualified and templated; spelled the way a PDB does
    bool is_call = false;
    std::vector<std::string> arguments;
};

struct call_expression
{
    enum class kind
    {
        plain,       // no function call in it
        call,        // the shape above
        unsupported, // calls something, in a shape that isn't supported; see `reason`
    };
    kind shape = kind::plain;
    std::string reason;
    // The names of everything that looks like a call, in order.
    std::vector<std::string> called_names;

    bool negate = false;
    std::string object; // plain text before the first step; empty for Func() and Class::Static()
    std::vector<call_step> steps;
    std::string comparison; // == != < <= > >=, or empty
    std::string operand;
};

call_expression parse_call_expression(const std::string &text);

// Names in plain text that have to be looked up: not members after `.` or `->`,
// not numbers, keywords or string contents. "Module!name" comes back whole.
std::vector<std::string> root_names(const std::string &text);

// Puts "this->" before every root name that `is_member` accepts.
std::string spell_out_this(const std::string &text, const std::function<bool(const std::string &)> &is_member);

// "TArray<int, Foo<32>>" -> "TArray<int,Foo<32> >"
std::string pdb_spelling(const std::string &name);
} // namespace dap_dbgeng::util
