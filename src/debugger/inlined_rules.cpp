#include "debugger/inlined_rules.h"

#include <fmt/format.h>

#include <cstring>
#include <stdexcept>

namespace dap_dbgeng::debugger
{
namespace
{
using type_kind = pdb_type::kind_t;

bool is_template(const std::string &type, const char *name)
{
    return type.rfind(std::string(name) + "<", 0) == 0;
}

// FChunkedFixedUObjectArray::NumElementsPerChunk, which the PDB doesn't give. item_at() notices if it is wrong.
constexpr std::int64_t kItemsPerChunk = 64 * 1024;
} // namespace

std::optional<inlined_rules::place> inlined_rules::find(std::uint64_t module, const std::string &record,
                                                        std::uint64_t address, const std::vector<std::string> &path)
{
    place at;
    at.type.kind = type_kind::record;
    at.type.name = record;
    at.type.module = module;
    at.address = address;
    for (const std::string &name : path)
    {
        if (at.type.kind != type_kind::record)
        {
            return std::nullopt;
        }
        const std::uint64_t owner = symbols_.defining_module(at.type.module, at.type.name);
        const auto field = owner != 0 ? symbols_.field(owner, at.type.name, name) : std::nullopt;
        if (!field || field->is_bit_field)
        {
            return std::nullopt;
        }
        at.address += static_cast<std::uint64_t>(field->offset);
        at.type = field->type;
        if (at.type.module == 0)
        {
            at.type.module = owner;
        }
    }
    return at;
}

std::optional<inlined_rules::place> inlined_rules::integer(std::uint64_t module, const std::string &record,
                                                           std::uint64_t address, const std::vector<std::string> &path)
{
    const auto at = find(module, record, address, path);
    return at && at->type.kind == type_kind::integer && (at->type.size == 4 || at->type.size == 8) ? at : std::nullopt;
}

std::uint64_t inlined_rules::bytes_at(std::uint64_t address, std::uint32_t size, const std::string &what)
{
    const std::vector<unsigned char> bytes = read_(address, size);
    if (address == 0 || bytes.size() != size || size > 8)
    {
        throw std::runtime_error(what + " can't be read");
    }
    std::uint64_t out = 0;
    std::memcpy(&out, bytes.data(), size);
    return out;
}

std::int64_t inlined_rules::number(const place &at)
{
    const std::uint64_t bits = bytes_at(at.address, at.type.size, "the object");
    return at.type.size == 4 ? static_cast<std::int32_t>(bits) : static_cast<std::int64_t>(bits);
}

std::int64_t inlined_rules::count_at(const place &at, const std::string &what)
{
    const std::int64_t count = number(at);
    if (count < 0)
    {
        throw std::runtime_error("there is no valid " + what + " at that address");
    }
    return count;
}

std::uint64_t inlined_rules::pointer_at(std::uint64_t address, const std::string &what)
{
    return bytes_at(address, 8, what);
}

std::optional<inlined_rules::object_table> inlined_rules::find_object_table(std::uint64_t module)
{
    std::uint64_t home = 0;
    const std::uint64_t array = symbols_.global_variable(module, "GUObjectArray", home);
    if (array == 0)
    {
        return std::nullopt;
    }
    object_table out;
    const auto chunks = find(home, "FUObjectArray", array, {"ObjObjects", "Objects"});
    const auto count = integer(home, "FUObjectArray", array, {"ObjObjects", "NumElements"});
    const auto flags = integer(home, "FUObjectItem", 0, {"FlagsAndRefCount"});
    const auto object = find(home, "FUObjectItem", 0, {"Object"});
    const auto serial = integer(home, "FUObjectItem", 0, {"SerialNumber"});
    const auto index = integer(home, "UObjectBase", 0, {"InternalIndex"});
    const auto garbage = symbols_.enumerator(home, "EInternalObjectFlags", "Garbage");
    const auto unreachable = symbols_.enumerator(home, "EInternalObjectFlags", "Unreachable");
    const auto is_pointer = [](const std::optional<place> &p) { return p && p->type.kind == type_kind::pointer; };
    if (!is_pointer(chunks) || chunks->type.target->kind != type_kind::pointer || !count || !flags ||
        flags->type.size != 8 || !is_pointer(object) || !serial || serial->type.size != 4 || !index ||
        index->type.size != 4 || !garbage || !unreachable)
    {
        return std::nullopt;
    }
    out.chunks = *chunks;
    out.count = *count;
    out.flags = static_cast<std::int64_t>(flags->address);
    out.object = static_cast<std::int64_t>(object->address);
    out.serial = static_cast<std::int64_t>(serial->address);
    out.index = static_cast<std::int64_t>(index->address);
    out.item_size = symbols_.record_size(home, "FUObjectItem");
    out.invalid_flags = static_cast<std::uint32_t>(*garbage) | static_cast<std::uint32_t>(*unreachable);
    return out.item_size != 0 ? std::optional(out) : std::nullopt;
}

// GUObjectArray.IndexToObject(index), and whether the item says what the engine's IsValid asks.
inlined_rules::item inlined_rules::item_at(const object_table &table, std::int64_t index)
{
    const std::string what = "the engine's object table";
    if (index < 0 || index >= number(table.count))
    {
        throw std::runtime_error("there is no valid object there (index out of range)");
    }
    const std::uint64_t chunks = pointer_at(table.chunks.address, what);
    const std::uint64_t chunk =
        pointer_at(chunks + static_cast<std::uint64_t>(index / kItemsPerChunk) * 8, what);
    if (chunk == 0)
    {
        throw std::runtime_error("there is no valid object there (no such part of the object table)");
    }
    const std::uint64_t at = chunk + static_cast<std::uint64_t>(index % kItemsPerChunk) * table.item_size;
    item out;
    const std::uint64_t flags = bytes_at(at + static_cast<std::uint64_t>(table.flags), 8, what);
    out.is_valid = (static_cast<std::uint32_t>(flags >> 32) & table.invalid_flags) == 0;
    out.object = pointer_at(at + static_cast<std::uint64_t>(table.object), what);
    out.serial =
        static_cast<std::int32_t>(bytes_at(at + static_cast<std::uint64_t>(table.serial), 4, what));
    // The object knows its index: if they disagree we are looking at the wrong item.
    if (out.object != 0 &&
        static_cast<std::int32_t>(bytes_at(out.object + static_cast<std::uint64_t>(table.index), 4, "the object")) !=
            index)
    {
        throw std::runtime_error("there is no valid object there (it isn't in the object table)");
    }
    return out;
}

std::optional<bool> inlined_rules::is_valid(std::uint64_t module, const std::string &type, std::uint64_t object)
{
    const std::uint64_t owner = symbols_.defining_module(module, type);
    const auto base = owner != 0 ? symbols_.base_offset(owner, type, "UObjectBase") : std::nullopt;
    const auto table = base ? find_object_table(module) : std::nullopt;
    if (!table)
    {
        return std::nullopt;
    }
    if (object == 0)
    {
        return false;
    }
    const std::uint64_t self = object + static_cast<std::uint64_t>(*base);
    const auto index = static_cast<std::int32_t>(
        bytes_at(self + static_cast<std::uint64_t>(table->index), 4, "there is no valid object there, it"));
    const item found = item_at(*table, index);
    if (found.object != self)
    {
        throw std::runtime_error("there is no valid object there (it isn't in the object table)");
    }
    return found.is_valid;
}

std::optional<std::uint64_t> inlined_rules::member(const pdb_function &f, std::uint64_t self,
                                                   const std::vector<call_argument> &arguments)
{
    const std::string &type = f.class_name;
    const bool plain = arguments.empty();
    const bool is_num = plain && f.name == "Num";
    const bool is_empty = plain && f.name == "IsEmpty";
    if (is_template(type, "TArray"))
    {
        const bool is_index = f.name == "IsValidIndex" && arguments.size() == 1;
        const auto num = integer(f.module, type, self, {"ArrayNum"});
        if (!num || !(is_num || is_empty || is_index))
        {
            return std::nullopt;
        }
        const std::int64_t count = count_at(*num, "TArray");
        const auto index = is_index ? static_cast<std::int64_t>(arguments[0].bits) : 0;
        return is_num ? static_cast<std::uint64_t>(count) : is_empty ? count == 0 : index >= 0 && index < count;
    }
    if (type == "FString")
    {
        const auto num = integer(f.module, type, self, {"Data", "ArrayNum"});
        if (!num || !(is_empty || (plain && f.name == "Len")))
        {
            return std::nullopt;
        }
        const std::int64_t count = count_at(*num, "FString"); // with the closing zero
        return is_empty ? count <= 1 : static_cast<std::uint64_t>(count > 0 ? count - 1 : 0);
    }
    const bool is_map = is_template(type, "TMapBase") || is_template(type, "TMap");
    if (is_map || is_template(type, "TSet"))
    {
        std::vector<std::string> path{"Elements"};
        if (is_map)
        {
            path.insert(path.begin(), "Pairs");
        }
        std::vector<std::string> data = path, free = path;
        data.insert(data.end(), {"Data", "ArrayNum"});
        free.push_back("NumFreeIndices");
        const auto num = integer(f.module, type, self, data);
        const auto removed = integer(f.module, type, self, free);
        if (!num || !removed || !(is_num || is_empty))
        {
            return std::nullopt;
        }
        const std::string what = is_map ? "TMap" : "TSet";
        const std::int64_t count = count_at(*num, what) - count_at(*removed, what);
        if (count < 0)
        {
            throw std::runtime_error("there is no valid " + what + " at that address");
        }
        return is_num ? static_cast<std::uint64_t>(count) : count == 0;
    }
    if (is_template(type, "TWeakObjectPtr") && plain && (f.name == "IsValid" || f.name == "Get"))
    {
        const auto index = integer(f.module, type, self, {"WeakPtr", "ObjectIndex"});
        const auto serial = integer(f.module, type, self, {"WeakPtr", "ObjectSerialNumber"});
        const auto table = index && serial ? find_object_table(f.module) : std::nullopt;
        if (!table || find(f.module, type, self, {"WeakPtr", "ObjectRemoteId"}))
        {
            return std::nullopt;
        }
        if (f.name == "Get" && (f.returns.kind != type_kind::pointer || f.returns.target->kind != type_kind::record))
        {
            return std::nullopt;
        }
        const std::int64_t wanted = number(*serial);
        const std::int64_t at = number(*index);
        if (wanted == 0 || at < 0)
        {
            return 0; // never set, or reset
        }
        const item found = item_at(*table, at);
        const bool valid = found.object != 0 && found.serial == wanted && found.is_valid;
        return f.name == "IsValid" ? static_cast<std::uint64_t>(valid) : valid ? found.object : 0;
    }
    if (is_template(type, "TObjectPtr") && plain && f.name == "Get" && f.returns.kind == type_kind::pointer)
    {
        const auto handle = integer(f.module, type, self, {"ObjectPtr", "Handle", "PointerOrRef"});
        if (!handle || handle->type.size != 8)
        {
            return std::nullopt;
        }
        const auto pointer = static_cast<std::uint64_t>(number(*handle));
        if ((pointer & 1) != 0)
        {
            throw std::runtime_error("the object isn't loaded yet (unresolved TObjectPtr)");
        }
        return pointer;
    }
    return std::nullopt;
}
} // namespace dap_dbgeng::debugger
