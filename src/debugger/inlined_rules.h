// Unreal's small helpers (Num(), IsValid(), ...) are inlined everywhere, so there is no function to call. For a few of them
// this does what the engine's code does, with the fields read from memory: no call, no thread switch.
//
// A rule needs every field it uses, by name and type from the PDB. One missing: no answer, and the caller says the function
// is inlined. A container or handle that is built differently (compact sets, remote objects, packed object items) ends there.
// Written against UE 5.8.

#pragma once

#include "debugger/debugger_types.h"
#include "debugger/pdb_symbols.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace dap_dbgeng::debugger
{
class inlined_rules
{
  public:
    using memory_reader = std::function<std::vector<unsigned char>(std::uint64_t, std::uint32_t)>;

    inlined_rules(pdb_symbols &symbols, memory_reader read) : symbols_(symbols), read_(std::move(read)) {}

    // The result of `f` on the object at `self`, as its raw value, or nothing if there is no rule for it.
    // Throws std::runtime_error when the memory makes no sense: never a guess.
    std::optional<std::uint64_t> member(const pdb_function &f, std::uint64_t self,
                                        const std::vector<call_argument> &arguments);

    // IsValid(const UObject*). `type` is the pointer's class, `module` one that describes it.
    std::optional<bool> is_valid(std::uint64_t module, const std::string &type, std::uint64_t object);

  private:
    struct place
    {
        pdb_type type;
        std::uint64_t address = 0;
    };
    // The engine's table of objects: what IsValid needs, found before anything is read.
    struct object_table
    {
        place chunks, count;
        std::int64_t flags = 0, object = 0, serial = 0, index = 0;
        std::uint32_t item_size = 0;
        std::uint32_t invalid_flags = 0;
    };
    struct item
    {
        bool is_valid = false;
        std::uint64_t object = 0;
        std::int32_t serial = 0;
    };

    std::optional<place> find(std::uint64_t module, const std::string &record, std::uint64_t address,
                              const std::vector<std::string> &path);
    std::optional<place> integer(std::uint64_t module, const std::string &record, std::uint64_t address,
                                 const std::vector<std::string> &path);
    std::optional<object_table> find_object_table(std::uint64_t module);
    std::int64_t number(const place &at);
    std::int64_t count_at(const place &at, const std::string &what);
    std::uint64_t pointer_at(std::uint64_t address, const std::string &what);
    std::uint64_t bytes_at(std::uint64_t address, std::uint32_t size, const std::string &what);
    item item_at(const object_table &table, std::int64_t index);

    pdb_symbols &symbols_;
    memory_reader read_;
};
} // namespace dap_dbgeng::debugger
