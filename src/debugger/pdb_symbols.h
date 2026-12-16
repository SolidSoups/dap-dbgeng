// What a call from a logpoint has to know and dbgeng doesn't tell: a function's
// return and parameter types, const, virtual slots, base class offsets, and
// members that only exist inlined. Read from the PDBs with Microsoft's DIA
// (msdia140.dll, copied next to the adapter by the build).
//
// A PDB is only used if its GUID and age match the module in the target's memory.

#pragma once

#include "debugger/debugger_types.h"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace dap_dbgeng::debugger
{
struct pdb_type
{
    enum class kind_t
    {
        other, // arrays, function types, member pointers: not supported
        nothing,
        boolean,
        integer,
        floating,
        enumeration,
        pointer,
        reference,
        record, // struct, class or union
    };
    kind_t kind = kind_t::other;
    std::uint32_t size = 0;
    bool is_signed = false;
    bool is_const = false;
    std::string name; // of a record, enum or base type
    std::uint64_t module = 0;
    std::shared_ptr<pdb_type> target; // pointer or reference

    std::string text() const; // "const FVector&"
    bool same_as(const pdb_type &other) const; // ignores const
};

struct pdb_function
{
    std::string name;       // without the class
    std::string class_name; // empty for a free function
    std::uint64_t module = 0;
    std::uint64_t address = 0; // 0: no copy found, it was inlined everywhere
    pdb_type returns;
    std::vector<pdb_type> parameters;
    bool is_static = false;
    bool is_const = false;
    bool is_variadic = false;
    bool is_supported = true; // false: a calling convention we can't follow
    bool is_virtual = false;
    std::int64_t this_offset = 0; // from the object to the base `this` points at
    std::uint32_t slot = 0;       // byte offset in that base's vtable

    std::string text() const; // "Foo::Bar(int,float) const"
};

struct pdb_field
{
    std::int64_t offset = 0;
    pdb_type type;
    bool is_bit_field = false;
};

// The names that code at an address can see.
struct pdb_scope
{
    std::uint64_t module = 0;
    std::string function; // qualified
    std::string class_name;
    std::set<std::string> locals; // with a known location at this address
    std::set<std::string> gone;   // optimized away or not in scope of the registers anymore
};

class pdb_symbols
{
  public:
    using memory_reader = std::function<std::vector<unsigned char>(std::uint64_t, std::uint32_t)>;
    using module_lister = std::function<std::vector<module_info>()>;

    pdb_symbols(memory_reader read, module_lister modules);
    ~pdb_symbols();
    pdb_symbols(const pdb_symbols &) = delete;
    pdb_symbols &operator=(const pdb_symbols &) = delete;

    // A module came or went (a Live Coding patch, for example).
    void modules_changed();

    // Why nothing here works, or empty.
    std::string unavailable();

    pdb_scope scope_at(std::uint64_t address);
    // Whether the evaluator will find `name` without searching every module.
    bool is_visible_name(const std::string &name, const pdb_scope &scope);
    // A class, enum or typedef: `Name(x)` is then a conversion, not a call.
    bool is_type_name(std::uint64_t module, const std::string &name);
    // Whether `address` is right after a virtual table's symbol, "Foo::`vftable'".
    // Empty when its module has no symbols to tell.
    std::optional<bool> is_vtable(std::uint64_t address);

    // Throws std::runtime_error when the module has no matching PDB.
    // The module itself or one it imports that has the whole record, or 0.
    std::uint64_t defining_module(std::uint64_t module, const std::string &name);
    std::uint32_t record_size(std::uint64_t module, const std::string &name);
    // All overloads of a member, from the first class that declares the name.
    std::vector<pdb_function> member_functions(std::uint64_t module, const std::string &record,
                                               const std::string &name);
    std::vector<pdb_function> free_functions(std::uint64_t module, const std::string &name);
    std::optional<pdb_field> field(std::uint64_t module, const std::string &record, const std::string &name);
    // The address of a global variable in the module or one it imports, or 0. `home` becomes the module that has it.
    std::uint64_t global_variable(std::uint64_t module, const std::string &name, std::uint64_t &home);
    // The offset of `base` in `record`, if it is one (0 for the record itself).
    std::optional<std::int64_t> base_offset(std::uint64_t module, const std::string &record, const std::string &base);
    bool has_vtable(std::uint64_t module, const std::string &record);

    std::optional<std::int64_t> enumerator(std::uint64_t module, const std::string &enumeration,
                                           const std::string &name);
    std::string enumerator_name(std::uint64_t module, const std::string &enumeration, std::int64_t value);
    std::optional<pdb_type> enumeration(std::uint64_t module, const std::string &name);

    // The module at an address, its base or 0.
    std::uint64_t module_at(std::uint64_t address);
    // "Foo::Bar" of the public symbol exactly at an address, undecorated.
    std::string public_name_at(std::uint64_t address);

  private:
    struct state;
    std::unique_ptr<state> state_;
};
} // namespace dap_dbgeng::debugger
