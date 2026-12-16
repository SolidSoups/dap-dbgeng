// Logpoint expressions that call functions: finds the function, checks and converts
// the arguments, makes the call (debugger_session_calls.cpp) and formats the result.
//
// A wrong answer is worse than an error: whatever isn't certain is refused, with
// the reason in the log line.

#include "debugger/debugger_session.h"

#include "debugger/debugger_session_internal.h"
#include "debugger/inlined_rules.h"
#include "debugger/pdb_symbols.h"
#include "util/call_expression.h"

namespace dap_dbgeng::debugger
{
namespace
{
using util::call_expression;
using util::call_step;
using value_kind = typed_value::kind_t;
using type_kind = pdb_type::kind_t;

// Ends the evaluation with the text to print.
struct call_failure
{
    std::string text;
    bool permanent = false; // the next hit would fail the same way
    bool crashed = false;
};

[[noreturn]] void refuse(const std::string &why)
{
    throw call_failure{"<error: " + why + ">", true};
}

// Like refuse, for a reason that can be gone at the next hit: a null pointer.
[[noreturn]] void fail(const std::string &why)
{
    throw call_failure{"<error: " + why + ">"};
}

double as_double(const typed_value &v)
{
    if (v.kind == value_kind::floating)
    {
        double out = 0;
        std::memcpy(&out, &v.bits, sizeof(out));
        return out;
    }
    return v.is_signed ? static_cast<double>(static_cast<std::int64_t>(v.bits)) : static_cast<double>(v.bits);
}

std::uint64_t double_bits(double number)
{
    std::uint64_t bits = 0;
    std::memcpy(&bits, &number, sizeof(bits));
    return bits;
}

// The low bytes of a register as a value of that size.
std::uint64_t extend(std::uint64_t bits, std::uint32_t size, bool is_signed)
{
    if (size == 0 || size >= 8)
    {
        return bits;
    }
    const int shift = 64 - static_cast<int>(size) * 8;
    return is_signed ? static_cast<std::uint64_t>(static_cast<std::int64_t>(bits << shift) >> shift)
                     : (bits << shift) >> shift;
}

bool fits(const typed_value &v, std::uint32_t size, bool is_signed)
{
    const bool negative = v.is_signed && static_cast<std::int64_t>(v.bits) < 0;
    if (extend(v.bits, size, is_signed) != v.bits)
    {
        return false;
    }
    return is_signed ? negative || static_cast<std::int64_t>(v.bits) >= 0 : !negative;
}

// Methods every object, array or string has in the data model. Expressions that only
// call these keep working when the C++ side can't be looked up.
bool is_model_method(const std::string &name)
{
    static const std::set<std::string> names = {
        "Aggregate",      "All",           "AllNonError", "Any",     "Average",   "Concat",       "Contains",
        "Count",          "Distinct",      "Except",      "First",   "FirstNonError", "Flatten",  "GroupBy",
        "Intersect",      "Join",          "Last",        "LastNonError", "Max",  "MaxWhere",     "Min",
        "MinWhere",       "OrderBy",       "OrderByDescending", "Reverse", "Select", "SequenceEqual", "Single",
        "Skip",           "SkipWhile",     "Sum",         "Take",    "TakeWhile", "ToDisplayString", "Union",
        "Where",          "Zip",           "Length",      "StartsWith", "EndsWith", "IndexOf",    "Substring",
        "ToUpper",        "ToLower",       "PadLeft",     "PadRight"};
    return names.count(name) != 0;
}

// true, false, nullptr and plain numbers, without asking the evaluator.
std::optional<typed_value> literal(const std::string &text)
{
    typed_value v;
    if (text == "true" || text == "false")
    {
        v.kind = value_kind::boolean;
        v.size = 1;
        v.bits = text == "true" ? 1 : 0;
        return v;
    }
    if (text == "nullptr" || text == "NULL")
    {
        v.kind = value_kind::pointer;
        v.size = 8;
        return v;
    }
    static const std::regex integer(R"(([-+]?)\s*(0[xX][0-9a-fA-F]+|[0-9]+)([uUlL]*))");
    static const std::regex floating(R"([-+]?\s*([0-9]+\.[0-9]*|\.[0-9]+|[0-9]+(?=[eE]))([eE][-+]?[0-9]+)?([fF]?))");
    std::smatch m;
    if (std::regex_match(text, m, integer))
    {
        const std::string digits = m[2];
        const bool hex = digits.size() > 1 && (digits[1] == 'x' || digits[1] == 'X');
        if (!hex && digits.size() > 1 && digits[0] == '0')
        {
            refuse("octal numbers aren't supported: " + text);
        }
        errno = 0;
        const std::uint64_t magnitude = std::strtoull(digits.c_str(), nullptr, hex ? 16 : 10);
        if (errno != 0)
        {
            refuse("the number is too big: " + text);
        }
        const bool negative = m[1] == "-";
        std::string suffix = m[3];
        const bool is_unsigned = suffix.find_first_of("uU") != std::string::npos;
        if (negative && (is_unsigned || magnitude > 0x8000000000000000ull))
        {
            refuse("the number is out of range: " + text);
        }
        v.kind = value_kind::integer;
        v.bits = negative ? 0 - magnitude : magnitude;
        v.is_signed = negative || (!is_unsigned && magnitude <= 0x7FFFFFFFFFFFFFFFull);
        v.size = fits(v, 4, v.is_signed) ? 4 : 8;
        v.type = v.size == 4 ? (v.is_signed ? "int" : "unsigned int") : (v.is_signed ? "int64" : "uint64");
        return v;
    }
    if (std::regex_match(text, m, floating))
    {
        std::string digits = text;
        std::erase_if(digits, [](char c) { return c == ' ' || c == 'f' || c == 'F'; });
        v.kind = value_kind::floating;
        v.size = m[3].length() != 0 ? 4 : 8;
        const double number = std::strtod(digits.c_str(), nullptr);
        v.bits = double_bits(v.size == 4 ? static_cast<double>(static_cast<float>(number)) : number);
        v.type = v.size == 4 ? "float" : "double";
        return v;
    }
    return std::nullopt;
}

std::string describe(const typed_value &v)
{
    switch (v.kind)
    {
    case value_kind::boolean:
        return "bool";
    case value_kind::pointer:
        return v.type.empty() ? "nullptr" : v.type + "*";
    case value_kind::other:
        return "an unsupported type";
    default:
        return v.type.empty() ? "a number" : v.type;
    }
}

typed_value to_typed(const pdb_type &type)
{
    typed_value v;
    v.type = type.name;
    v.module = type.module;
    v.size = type.size;
    v.is_signed = type.is_signed;
    switch (type.kind)
    {
    case type_kind::boolean:
        v.kind = value_kind::boolean;
        break;
    case type_kind::integer:
        v.kind = value_kind::integer;
        break;
    case type_kind::floating:
        v.kind = value_kind::floating;
        break;
    case type_kind::enumeration:
        v.kind = value_kind::enumeration;
        break;
    case type_kind::record:
        v.kind = value_kind::record;
        break;
    case type_kind::pointer:
        v.kind = value_kind::pointer;
        v.points_at_record = type.target->kind == type_kind::record;
        v.type = v.points_at_record ? type.target->name : type.target->text();
        if (v.type.rfind("const ", 0) == 0)
        {
            v.type.erase(0, 6);
        }
        break;
    default:
        break;
    }
    return v;
}
} // namespace

class debugger_session::call_interpreter
{
  public:
    call_interpreter(debugger_session &session, const call_expression &expression, std::string key)
        : session_(session), symbols_(session.call_symbols()), e_(expression), key_(std::move(key)),
          rules_(symbols_, [this](std::uint64_t address, std::uint32_t size) {
              return session_.read_memory(address, size);
          })
    {
    }

    call_text run()
    {
        call_text out;
        try
        {
            out.is_plain = !evaluate(out.text);
        }
        catch (const call_failure &failure)
        {
            out.text = failure.text;
            out.permanent = failure.permanent;
            out.crashed = failure.crashed;
        }
        catch (const std::exception &exception)
        {
            // The evaluator's own text is sometimes an "<error: ...>" already.
            const std::string why = exception.what();
            out.text = why.starts_with("<error: ") ? why : fmt::format("<error: {}>", why);
        }
        out.skipped_hits = skipped_hits_;
        return out;
    }

  private:
    debugger_session &session_;
    pdb_symbols &symbols_;
    const call_expression &e_;
    const std::string key_;
    inlined_rules rules_;
    pdb_scope scope_;
    int skipped_hits_ = 0;

    // False: no C++ function is called, today's evaluator handles it.
    bool evaluate(std::string &text)
    {
        const bool only_model_methods =
            std::all_of(e_.called_names.begin(), e_.called_names.end(), [](const std::string &n) { return is_model_method(n); });
        if (const std::string why = symbols_.unavailable(); !why.empty())
        {
            return only_model_methods ? false : throw call_failure{"<error: " + why + ">", true};
        }
        try
        {
            if (!session_.is_at_hit())
            {
                fail("an earlier call is still running");
            }
            scope_ = symbols_.scope_at(session_.hit_address_);
        }
        catch (const std::runtime_error &error)
        {
            if (only_model_methods)
            {
                return false;
            }
            refuse(error.what());
        }
        if (e_.shape == call_expression::kind::unsupported)
        {
            if (only_model_methods)
            {
                return false;
            }
            refuse(e_.reason);
        }

        typed_value value;
        std::size_t next = 0;
        if (e_.object.empty())
        {
            const std::string &name = e_.steps[0].name;
            if (own_functions(name).empty() && symbols_.free_functions(scope_.module, name).empty() &&
                symbols_.is_type_name(scope_.module, name))
            {
                return false; // a conversion: uint8(x)
            }
        }
        else
        {
            check_names(e_.object);
            value = evaluate_text(e_.object);
            if (!has_function(value, e_.steps[0]))
            {
                if (session_.has_model_method(e_.object, e_.steps[0].name))
                {
                    return false;
                }
                refuse(fmt::format("no function {} in {}", e_.steps[0].name, describe(value)));
            }
        }

        // Before any call: a typo on the right must not cost a side effect on the left.
        std::optional<typed_value> operand;
        if (!e_.comparison.empty())
        {
            operand = plain_value(e_.operand);
        }
        if (e_.object.empty())
        {
            value = call_by_name(e_.steps[0]);
            next = 1;
        }
        for (; next < e_.steps.size(); ++next)
        {
            const call_step &step = e_.steps[next];
            if (value.kind == value_kind::other && value.type == "void")
            {
                refuse(e_.steps[next - 1].name + " returns nothing");
            }
            value = step.is_call ? call_member(value, step) : read_field(value, step);
        }

        if (operand)
        {
            text = compare(value, *operand) ? "true" : "false";
        }
        else if (e_.negate)
        {
            if (value.kind != value_kind::boolean && value.kind != value_kind::integer &&
                value.kind != value_kind::pointer)
            {
                refuse("! needs a bool, a number or a pointer, not " + describe(value));
            }
            text = value.bits == 0 ? "true" : "false";
        }
        else
        {
            text = format(value);
        }
        return true;
    }

    // Every name has to be one the evaluator finds at once, and at a known place.
    void check_names(const std::string &text)
    {
        for (const std::string &name : util::root_names(text))
        {
            if (symbols_.is_visible_name(name, scope_))
            {
                continue;
            }
            if (name == "this" ? !scope_.class_name.empty() : scope_.gone.count(name) != 0)
            {
                refuse(name + " isn't available here, the code is optimized");
            }
            refuse("no " + name + " here");
        }
    }

    // The evaluator finds a bare member name too, but only after 50 ms of searching.
    typed_value evaluate_text(const std::string &text)
    {
        return session_.evaluate_typed(util::spell_out_this(text, [this](const std::string &name) {
            return name != "this" && scope_.locals.count(name) == 0 && scope_.locals.count("this") != 0 &&
                   symbols_.field(scope_.module, scope_.class_name, name).has_value();
        }));
    }

    // Text without a call in it.
    typed_value plain_value(const std::string &text)
    {
        if (const auto simple = literal(text))
        {
            return *simple;
        }
        // Enum::Value
        static const std::regex qualified(R"((?:::)?([A-Za-z_]\w*(?:::\w+)*)::([A-Za-z_]\w*))");
        std::smatch m;
        if (std::regex_match(text, m, qualified))
        {
            const std::string name = m[1];
            const std::uint64_t module = enum_module(name);
            if (module != 0)
            {
                const auto number = symbols_.enumerator(module, name, m[2]);
                if (!number)
                {
                    refuse(fmt::format("no {} in {}", m[2].str(), name));
                }
                typed_value v = to_typed(*symbols_.enumeration(module, name));
                v.bits = static_cast<std::uint64_t>(*number);
                return v;
            }
        }
        check_names(text);
        typed_value v = evaluate_text(text);
        if (v.kind == value_kind::other)
        {
            refuse("can't use the value of " + text);
        }
        return v;
    }

    std::uint64_t enum_module(const std::string &name)
    {
        return symbols_.enumeration(scope_.module, name) ? scope_.module : 0;
    }

    // "TObjectPtr<AActor>" -> "AActor", or empty.
    static std::string object_ptr_target(const std::string &type)
    {
        const std::string prefix = "TObjectPtr<";
        if (type.rfind(prefix, 0) != 0 || type.back() != '>')
        {
            return {};
        }
        std::string target = type.substr(prefix.size(), type.size() - prefix.size() - 1);
        while (!target.empty() && target.back() == ' ')
        {
            target.pop_back();
        }
        return target.rfind("const ", 0) == 0 ? target.substr(6) : target;
    }

    template <class T> T read(std::uint64_t address, const std::string &what)
    {
        const std::vector<unsigned char> bytes = session_.read_memory(address, sizeof(T));
        if (bytes.size() != sizeof(T))
        {
            fail(what + " can't be read");
        }
        T out{};
        std::memcpy(&out, bytes.data(), sizeof(T));
        return out;
    }

    // A TObjectPtr as the pointer it holds; anything else unchanged.
    typed_value unwrap(const typed_value &v)
    {
        const std::string target = v.kind == value_kind::record ? object_ptr_target(v.type) : std::string();
        if (target.empty() || v.address == 0 || v.size != 8)
        {
            return v;
        }
        typed_value out;
        out.kind = value_kind::pointer;
        out.type = target;
        out.module = v.module;
        out.size = 8;
        out.points_at_record = true;
        out.address = v.address;
        out.bits = read<std::uint64_t>(v.address, v.type);
        if ((out.bits & 1) != 0)
        {
            fail("the object isn't loaded yet (unresolved TObjectPtr)");
        }
        return out;
    }

    struct object_ref
    {
        std::string type;
        std::uint64_t module = 0; // that has the whole class
        std::uint64_t address = 0;
    };

    // What a step works on, without looking at the object itself.
    object_ref target_of(const typed_value &from, const call_step &step)
    {
        const bool arrow = step.by == call_step::link::arrow;
        const typed_value v = arrow ? unwrap(from) : from;
        object_ref out;
        if (arrow)
        {
            if (v.kind != value_kind::pointer || !v.points_at_record)
            {
                refuse(fmt::format("-> needs a pointer, {} isn't one{}", describe(v),
                                   v.kind == value_kind::record ? " (only TObjectPtr is looked into)" : ""));
            }
            out.address = v.bits;
        }
        else
        {
            if (v.kind != value_kind::record)
            {
                refuse(v.kind == value_kind::pointer ? "use -> on a pointer" : describe(v) + " has no members");
            }
            out.address = v.address;
        }
        out.type = v.type;
        out.module = symbols_.defining_module(v.module != 0 ? v.module : scope_.module, v.type);
        if (out.module == 0)
        {
            refuse("the PDBs don't describe " + v.type);
        }
        return out;
    }

    bool has_function(const typed_value &v, const call_step &step)
    {
        const typed_value object = unwrap_type(v, step);
        if (object.kind != value_kind::record && !(object.kind == value_kind::pointer && object.points_at_record))
        {
            return false;
        }
        const std::uint64_t module =
            symbols_.defining_module(object.module != 0 ? object.module : scope_.module, object.type);
        return module != 0 && !symbols_.member_functions(module, object.type, step.name).empty();
    }

    static typed_value unwrap_type(typed_value v, const call_step &step)
    {
        const std::string target = v.kind == value_kind::record ? object_ptr_target(v.type) : std::string();
        if (step.by == call_step::link::arrow && !target.empty())
        {
            v.kind = value_kind::pointer;
            v.points_at_record = true;
            v.type = target;
        }
        return v;
    }

    // The memory is there, and a class with virtual functions has its table.
    void check_object(const object_ref &object)
    {
        if (object.address == 0)
        {
            fail(object.type + " pointer is null");
        }
        const std::uint32_t size = symbols_.record_size(object.module, object.type);
        (void)read<unsigned char>(object.address, object.type);
        if (size > 1)
        {
            (void)read<unsigned char>(object.address + size - 1, object.type);
        }
        if (symbols_.has_vtable(object.module, object.type) &&
            !symbols_.is_vtable(read<std::uint64_t>(object.address, object.type)).value_or(true))
        {
            fail("there is no valid " + object.type + " at that address");
        }
    }

    typed_value read_field(const typed_value &from, const call_step &step)
    {
        const object_ref object = target_of(from, step);
        const auto found = symbols_.field(object.module, object.type, step.name);
        if (!found)
        {
            refuse(fmt::format("no {} in {}", step.name, object.type));
        }
        if (found->is_bit_field)
        {
            refuse(step.name + " is a bit field, that isn't supported after a call");
        }
        check_object(object);
        return load(found->type, object.address + static_cast<std::uint64_t>(found->offset), step.name);
    }

    // A value of `type` in the target's memory.
    typed_value load(const pdb_type &type, std::uint64_t address, const std::string &what)
    {
        if (type.kind == type_kind::reference)
        {
            return load(*type.target, read<std::uint64_t>(address, what), what);
        }
        typed_value v = to_typed(type);
        v.address = address;
        if (v.kind == value_kind::other)
        {
            refuse(what + " has an unsupported type");
        }
        if (v.kind == value_kind::record)
        {
            return v;
        }
        const std::vector<unsigned char> bytes = session_.read_memory(address, type.size);
        if (address == 0 || type.size > 8 || bytes.size() != type.size)
        {
            fail(what + " can't be read");
        }
        std::memcpy(&v.bits, bytes.data(), bytes.size());
        return finish(v);
    }

    // Raw little-endian bytes in `bits` -> the form typed_value keeps.
    static typed_value finish(typed_value v)
    {
        switch (v.kind)
        {
        case value_kind::boolean:
            v.bits = (v.bits & 0xFF) != 0 ? 1 : 0; // only the low byte of a register counts
            break;
        case value_kind::floating:
            if (v.size == 4)
            {
                float number = 0;
                std::memcpy(&number, &v.bits, sizeof(number));
                v.bits = double_bits(number);
            }
            break;
        default:
            v.bits = extend(v.bits, v.size, v.is_signed);
            break;
        }
        return v;
    }

    // The functions with that name in the class of the code at the breakpoint.
    std::vector<pdb_function> own_functions(const std::string &name)
    {
        if (scope_.class_name.empty() || name.find("::") != std::string::npos)
        {
            return {};
        }
        const std::uint64_t module = symbols_.defining_module(scope_.module, scope_.class_name);
        return module != 0 ? symbols_.member_functions(module, scope_.class_name, name) : std::vector<pdb_function>{};
    }

    // Func(args), Class::Static(args), or a member of the class we are in.
    typed_value call_by_name(const call_step &step)
    {
        const std::string &name = step.name;
        if (const std::vector<pdb_function> members = own_functions(name); !members.empty())
        {
            const std::uint64_t module = symbols_.defining_module(scope_.module, scope_.class_name);
            return call(members, step, object_ref{scope_.class_name, module, 0}, true);
        }
        if (const auto valid = is_valid_object(step))
        {
            return *valid;
        }
        // As C++ does: the function's own namespaces first, from the inside out.
        std::string outer = scope_.function.find('<') == std::string::npos ? scope_.function : std::string();
        do
        {
            const std::size_t colon = outer.rfind("::");
            outer = colon == std::string::npos ? std::string() : outer.substr(0, colon);
            const std::string full = outer.empty() ? name : outer + "::" + name;
            const std::vector<pdb_function> found = symbols_.free_functions(scope_.module, full);
            if (!found.empty())
            {
                return call(found, step, {}, false);
            }
            const std::vector<pdb_function> members = static_members(full, !outer.empty());
            if (!members.empty())
            {
                return call(members, step, {}, false);
            }
        } while (!outer.empty());
        refuse("no function " + name);
    }

    // Unreal's IsValid(const UObject*), unless there is a copy to call.
    std::optional<typed_value> is_valid_object(const call_step &step)
    {
        if ((step.name != "IsValid" && step.name != "::IsValid") || step.arguments.size() != 1)
        {
            return std::nullopt;
        }
        for (const pdb_function &f : symbols_.free_functions(scope_.module, "IsValid"))
        {
            if (f.parameters.size() == 1 && f.parameters[0].kind == type_kind::pointer &&
                f.parameters[0].target->name == "UObject")
            {
                return std::nullopt;
            }
        }
        const typed_value object = unwrap(plain_value(step.arguments[0]));
        if (object.kind != value_kind::pointer || !object.points_at_record)
        {
            return std::nullopt;
        }
        const std::uint64_t module = object.module != 0 ? object.module : scope_.module;
        if (symbols_.defining_module(module, object.type) == 0)
        {
            refuse("the PDBs don't describe " + object.type);
        }
        if (!symbols_.base_offset(symbols_.defining_module(module, object.type), object.type, "UObjectBase"))
        {
            return std::nullopt;
        }
        const auto valid = rules_.is_valid(module, object.type, object.bits);
        if (!valid)
        {
            refuse("IsValid is inlined here, no copy to call");
        }
        typed_value v;
        v.kind = value_kind::boolean;
        v.type = "bool";
        v.size = 1;
        v.bits = *valid ? 1 : 0;
        return v;
    }

    // "Class::Function" without an object. Empty: there is no such class. In a guess
    // (an enclosing scope put in front) a class without the function isn't an error.
    std::vector<pdb_function> static_members(const std::string &name, bool is_guess)
    {
        int depth = 0;
        for (std::size_t i = name.size(); i-- > 1;)
        {
            depth += name[i] == '>' ? 1 : (name[i] == '<' ? -1 : 0);
            if (depth != 0 || name[i] != ':' || name[i - 1] != ':')
            {
                continue;
            }
            const std::string owner = name.substr(0, i - 1);
            const std::string member = name.substr(i + 1);
            const std::uint64_t module = symbols_.defining_module(scope_.module, owner);
            if (module == 0)
            {
                return {};
            }
            std::vector<pdb_function> members = symbols_.member_functions(module, owner, member);
            if (members.empty())
            {
                if (is_guess)
                {
                    return {};
                }
                refuse(fmt::format("no function {} in {}", member, owner));
            }
            if (std::none_of(members.begin(), members.end(), [](const pdb_function &f) { return f.is_static; }))
            {
                refuse(member + " isn't static, it needs an object");
            }
            return members;
        }
        return {};
    }

    // Where a variable is: the evaluator only says so for structs.
    std::uint64_t place_of(const std::string &text)
    {
        try
        {
            const typed_value pointer = literal(text) ? typed_value{} : evaluate_text("&(" + text + ")");
            return pointer.kind == value_kind::pointer ? pointer.bits : 0;
        }
        catch (const std::exception &)
        {
            return 0; // in a register, or not a variable
        }
    }

    typed_value call_member(const typed_value &from, const call_step &step)
    {
        const object_ref object = target_of(from, step);
        const std::vector<pdb_function> found = symbols_.member_functions(object.module, object.type, step.name);
        if (found.empty())
        {
            refuse(fmt::format("no function {} in {}", step.name, object.type));
        }
        return call(found, step, object, false);
    }

    struct conversion
    {
        bool possible = false;
        bool exact = false;
        call_argument argument;
        std::string problem;
    };

    conversion convert(const typed_value &given, const pdb_type &wanted)
    {
        conversion out;
        const auto accept = [&out](std::uint64_t bits, bool exact, bool is_float = false) {
            out.possible = true;
            out.exact = exact;
            out.argument = call_argument{bits, is_float};
        };
        const auto out_of_range = [&] {
            out.problem = fmt::format("the number doesn't fit in {}", wanted.text());
        };
        out.problem = fmt::format("can't pass {} as {}", describe(given), wanted.text());
        const typed_value v = wanted.kind == type_kind::pointer ? unwrap(given) : given;
        switch (wanted.kind)
        {
        case type_kind::boolean:
            if (v.kind == value_kind::boolean)
            {
                accept(v.bits, true);
            }
            break;
        case type_kind::integer:
            if (v.kind == value_kind::integer)
            {
                if (!fits(v, wanted.size, wanted.is_signed))
                {
                    out_of_range();
                    break;
                }
                accept(v.bits, v.size == wanted.size && v.is_signed == wanted.is_signed);
            }
            break;
        case type_kind::enumeration:
            if (v.kind == value_kind::enumeration && v.type == wanted.name)
            {
                accept(v.bits, true);
            }
            break;
        case type_kind::floating:
            if (v.kind == value_kind::floating || v.kind == value_kind::integer)
            {
                const double number = as_double(v);
                if (v.kind == value_kind::integer &&
                    std::abs(number) > (wanted.size == 4 ? 16777216.0 : 9007199254740992.0))
                {
                    out_of_range();
                    break;
                }
                std::uint64_t bits = double_bits(number);
                if (wanted.size == 4)
                {
                    const float narrowed = static_cast<float>(number);
                    if (std::isinf(narrowed) && !std::isinf(number))
                    {
                        out_of_range();
                        break;
                    }
                    bits = 0;
                    std::memcpy(&bits, &narrowed, sizeof(narrowed));
                }
                accept(bits, v.kind == value_kind::floating && v.size == wanted.size, true);
            }
            break;
        case type_kind::pointer:
            if (v.kind == value_kind::pointer)
            {
                convert_address(v.bits, v, v.type.empty(), *wanted.target, accept);
            }
            else if (v.kind == value_kind::integer && v.bits == 0 && v.address == 0)
            {
                accept(0, false);
            }
            break;
        case type_kind::reference:
            if (v.address == 0)
            {
                out.problem = fmt::format("{} needs a variable", wanted.text());
            }
            else if (v.kind == value_kind::record && wanted.target->kind == type_kind::record)
            {
                convert_address(v.address, v, false, *wanted.target, accept);
            }
            else if (v.kind != value_kind::record && v.kind != value_kind::pointer && v.size == wanted.target->size &&
                     to_typed(*wanted.target).kind == v.kind && v.is_signed == wanted.target->is_signed &&
                     (v.kind != value_kind::enumeration || v.type == wanted.target->name))
            {
                accept(v.address, true);
            }
            break;
        case type_kind::record:
            out.problem = wanted.name + " by value isn't supported";
            break;
        default:
            out.problem = wanted.text() + " isn't supported";
            break;
        }
        return out;
    }

    template <class F>
    void convert_address(std::uint64_t address, const typed_value &v, bool is_nullptr, const pdb_type &wanted, F accept)
    {
        if (is_nullptr)
        {
            accept(address, false);
            return;
        }
        if (wanted.kind == type_kind::nothing)
        {
            accept(address, false);
            return;
        }
        if (wanted.kind != type_kind::record)
        {
            std::string name = wanted.text();
            if (name.rfind("const ", 0) == 0)
            {
                name.erase(0, 6);
            }
            if (!v.points_at_record && wanted.kind != type_kind::other && v.type == name)
            {
                accept(address, true);
            }
            return;
        }
        if (v.kind == value_kind::pointer && !v.points_at_record)
        {
            return;
        }
        if (v.type == wanted.name)
        {
            accept(address, true);
            return;
        }
        const std::uint64_t module = symbols_.defining_module(v.module != 0 ? v.module : scope_.module, v.type);
        const auto offset = module != 0 ? symbols_.base_offset(module, v.type, wanted.name) : std::nullopt;
        if (offset)
        {
            accept(address == 0 ? 0 : address + static_cast<std::uint64_t>(*offset), false);
        }
    }

    static std::string list(const std::vector<pdb_function> &functions)
    {
        std::string out;
        for (const pdb_function &f : functions)
        {
            out += (out.empty() ? "" : "; ") + f.text();
        }
        return out;
    }

    // Picks the overload, checks everything, then calls.
    typed_value call(const std::vector<pdb_function> &functions, const call_step &step, object_ref object,
                     bool is_own_member)
    {
        std::vector<typed_value> arguments;
        for (const std::string &text : step.arguments)
        {
            typed_value value = plain_value(text);
            const std::size_t i = arguments.size();
            if (value.address == 0 && std::any_of(functions.begin(), functions.end(), [i](const pdb_function &f) {
                    return i < f.parameters.size() && f.parameters[i].kind == type_kind::reference;
                }))
            {
                value.address = place_of(text);
            }
            arguments.push_back(std::move(value));
        }

        struct candidate
        {
            const pdb_function *function;
            std::vector<call_argument> arguments;
            bool exact = true;
        };
        std::vector<candidate> fitting;
        std::string problem;
        bool count_matches = false;
        for (const pdb_function &f : functions)
        {
            if (f.is_variadic || f.parameters.size() != arguments.size())
            {
                continue;
            }
            count_matches = true;
            candidate c{&f, {}};
            bool possible = true;
            for (std::size_t i = 0; i < arguments.size() && possible; ++i)
            {
                const conversion one = convert(arguments[i], f.parameters[i]);
                possible = one.possible;
                c.exact = c.exact && one.exact;
                c.arguments.push_back(one.argument);
                if (!possible)
                {
                    problem = fmt::format("argument {}: {}", i + 1, one.problem);
                }
            }
            if (possible)
            {
                fitting.push_back(std::move(c));
            }
        }
        if (!count_matches)
        {
            if (functions.size() == 1)
            {
                const std::size_t count = functions[0].parameters.size();
                refuse(functions[0].is_variadic
                           ? step.name + " takes a variable number of arguments"
                           : fmt::format("{} needs {} argument{}, {} given (default arguments count too)", step.name,
                                         count, count == 1 ? "" : "s", arguments.size()));
            }
            refuse(fmt::format("no {} with {} arguments: {}", step.name, arguments.size(), list(functions)));
        }
        if (fitting.empty())
        {
            if (functions.size() > 1)
            {
                problem += ": " + list(functions);
            }
            // The value of an argument can be what doesn't fit, so ask again next time.
            fail(problem);
        }
        if (std::any_of(fitting.begin(), fitting.end(), [](const candidate &c) { return c.exact; }))
        {
            std::erase_if(fitting, [](const candidate &c) { return !c.exact; });
        }
        if (fitting.size() == 2 && fitting[0].function->is_const != fitting[1].function->is_const &&
            std::equal(fitting[0].function->parameters.begin(), fitting[0].function->parameters.end(),
                       fitting[1].function->parameters.begin(),
                       [](const pdb_type &a, const pdb_type &b) { return a.text() == b.text(); }))
        {
            std::erase_if(fitting, [](const candidate &c) { return !c.function->is_const; });
        }
        if (fitting.size() != 1)
        {
            std::vector<pdb_function> left;
            for (const candidate &c : fitting)
            {
                left.push_back(*c.function);
            }
            refuse(fmt::format("{} is ambiguous: {}", step.name, list(left)));
        }

        const pdb_function &f = *fitting[0].function;
        if (!f.is_supported)
        {
            refuse(step.name + " has an unsupported calling convention");
        }
        const pdb_type &returns = f.returns;
        if (returns.kind == type_kind::record)
        {
            refuse(fmt::format("{} returns {} by value, that isn't supported", step.name, returns.name));
        }
        if (returns.kind == type_kind::other)
        {
            refuse(step.name + " returns an unsupported type");
        }

        std::uint64_t address = f.address;
        std::vector<call_argument> slots;
        if (!f.class_name.empty() && !f.is_static)
        {
            if (is_own_member)
            {
                check_names("this");
                const typed_value self = session_.evaluate_typed("this");
                if (self.kind != value_kind::pointer || self.type != object.type)
                {
                    refuse("this isn't available here");
                }
                object.address = self.bits;
            }
            else if (object.type.empty())
            {
                refuse(step.name + " isn't static, it needs an object");
            }
            if (!f.is_virtual && address == 0)
            {
                check_object(object);
                if (const auto bits = rules_.member(f, object.address + static_cast<std::uint64_t>(f.this_offset),
                                                    fitting[0].arguments))
                {
                    typed_value v = to_typed(returns);
                    v.bits = *bits;
                    return finish(v);
                }
                refuse(step.name + " is inlined here, no copy to call");
            }
            check_object(object);
            const std::uint64_t self = object.address + static_cast<std::uint64_t>(f.this_offset);
            if (f.is_virtual)
            {
                address = virtual_target(self, f);
            }
            slots.push_back({self});
        }
        else if (address == 0)
        {
            refuse(step.name + " is inlined here, no copy to call");
        }
        slots.insert(slots.end(), fitting[0].arguments.begin(), fitting[0].arguments.end());
        if (slots.size() > 4)
        {
            refuse(step.name + " takes too many arguments (4 at most, the object included)");
        }
        return perform(step, address, slots, returns);
    }

    std::uint64_t virtual_target(std::uint64_t self, const pdb_function &f)
    {
        const std::string what = f.name + "'s virtual table";
        const std::uint64_t table = read<std::uint64_t>(self, what);
        if (!symbols_.is_vtable(table).value_or(true))
        {
            fail("there is no valid " + f.class_name + " at that address");
        }
        const std::uint64_t target = read<std::uint64_t>(table + f.slot, what);
        MEMORY_BASIC_INFORMATION64 info{};
        const DWORD executable = PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
        if (symbols_.module_at(target) == 0 || FAILED(session_.data_spaces_->QueryVirtual(target, &info)) ||
            (info.Protect & executable) == 0)
        {
            fail(what + " doesn't point at code");
        }
        std::uint64_t code = target;
        if (read<unsigned char>(code, what) == 0xE9) // the linker's jump table
        {
            code += 5 + static_cast<std::uint64_t>(static_cast<std::int64_t>(read<std::int32_t>(code + 1, what)));
        }
        if (symbols_.public_name_at(code).find("purecall") != std::string::npos)
        {
            fail(f.name + " has no implementation in this object");
        }
        return target;
    }

    typed_value perform(const call_step &step, std::uint64_t address, const std::vector<call_argument> &slots,
                        const pdb_type &returns)
    {
        const call_result result = session_.call_function(key_, address, slots);
        skipped_hits_ += result.skipped_hits;
        const auto failed = [](std::string why, bool crashed = false) {
            std::replace_if(why.begin(), why.end(), [](char c) { return c == '\r' || c == '\n'; }, ' ');
            return call_failure{"<call failed: " + why + ">", false, crashed};
        };
        switch (result.status)
        {
        case call_status::returned:
            break;
        case call_status::threw:
            throw failed("C++ exception");
        case call_status::crashed:
            throw failed(result.error, true);
        case call_status::still_running:
            throw failed("still running");
        case call_status::interrupted:
            throw failed("interrupted");
        case call_status::refused:
            throw failed(result.error);
        }
        if (returns.kind == type_kind::nothing)
        {
            typed_value nothing;
            nothing.type = "void";
            return nothing;
        }
        if (returns.kind == type_kind::reference)
        {
            return load(*returns.target, result.rax, step.name + "'s result");
        }
        typed_value v = to_typed(returns);
        v.bits = returns.kind == type_kind::floating ? result.xmm0 : result.rax;
        return finish(v);
    }

    std::string format(const typed_value &v)
    {
        switch (v.kind)
        {
        case value_kind::boolean:
            return v.bits != 0 ? "true" : "false";
        case value_kind::integer:
            return v.is_signed ? fmt::format("{}", static_cast<std::int64_t>(v.bits)) : fmt::format("{}", v.bits);
        case value_kind::floating:
            return v.size == 4 ? fmt::format("{}", static_cast<float>(as_double(v))) : fmt::format("{}", as_double(v));
        case value_kind::enumeration:
        {
            // As the data model prints an enum: "Crawler (0x2)", and a number without a name.
            const std::string number =
                v.is_signed ? std::to_string(static_cast<std::int64_t>(v.bits)) : std::to_string(v.bits);
            const std::string name =
                symbols_.enumerator_name(v.module, v.type, static_cast<std::int64_t>(v.bits));
            return name.empty() ? number : fmt::format("{} ({:#x})", name, extend(v.bits, v.size, false));
        }
        case value_kind::pointer:
            return v.bits == 0 ? "nullptr" : fmt::format("0x{:016x} {}*", v.bits, v.type);
        case value_kind::record:
        {
            const std::string text = session_.object_text(v.module, v.type, v.address);
            return text.empty() || text == "{...}" ? fmt::format("0x{:016x} {}", v.address, v.type) : text;
        }
        case value_kind::other:
            break;
        }
        return v.type == "void" ? "(void)" : "<error: unsupported type>";
    }

    bool compare(const typed_value &left_side, const typed_value &right_side)
    {
        const typed_value a = unwrap(left_side);
        const typed_value b = unwrap(right_side);
        const auto is_number = [](const typed_value &v) {
            return v.kind == value_kind::integer || v.kind == value_kind::floating;
        };
        int order = 0;
        if (is_number(a) && is_number(b) && (a.kind == value_kind::floating || b.kind == value_kind::floating))
        {
            const double x = as_double(a);
            const double y = as_double(b);
            if (std::isnan(x) || std::isnan(y))
            {
                return e_.comparison == "!=";
            }
            order = x < y ? -1 : (x > y ? 1 : 0);
        }
        else if ((is_number(a) && is_number(b)) ||
                 (a.kind == value_kind::enumeration && b.kind == value_kind::enumeration && a.type == b.type) ||
                 (a.kind == value_kind::enumeration && b.kind == value_kind::integer) ||
                 (a.kind == value_kind::integer && b.kind == value_kind::enumeration))
        {
            // By value, not by C++'s unsigned conversion: -1 is less than 1u here.
            const bool a_negative = a.is_signed && static_cast<std::int64_t>(a.bits) < 0;
            const bool b_negative = b.is_signed && static_cast<std::int64_t>(b.bits) < 0;
            if (a_negative != b_negative)
            {
                order = a_negative ? -1 : 1;
            }
            else
            {
                order = a.bits < b.bits ? -1 : (a.bits > b.bits ? 1 : 0);
            }
        }
        else if ((a.kind == value_kind::boolean && b.kind == value_kind::boolean) ||
                 (a.kind == value_kind::pointer &&
                  (b.type.empty() || a.type == b.type) && (b.kind == value_kind::pointer)))
        {
            if (e_.comparison != "==" && e_.comparison != "!=")
            {
                refuse("only == and != work on " + describe(a));
            }
            order = a.bits == b.bits ? 0 : 1;
        }
        else
        {
            refuse(fmt::format("can't compare {} with {}", describe(a), describe(b)));
        }
        return e_.comparison == "==" ? order == 0
               : e_.comparison == "!=" ? order != 0
               : e_.comparison == "<"  ? order < 0
               : e_.comparison == "<=" ? order <= 0
               : e_.comparison == ">"  ? order > 0
                                       : order >= 0;
    }
};

pdb_symbols &debugger_session::call_symbols()
{
    if (call_symbols_ == nullptr)
    {
        call_symbols_ = std::make_shared<pdb_symbols>(
            [this](std::uint64_t address, std::uint32_t count) { return read_memory(address, count); },
            [this]() { return get_modules(); });
    }
    return *call_symbols_;
}

void debugger_session::note_modules_changed()
{
    modules_changed_.store(true);
    if (call_symbols_ != nullptr)
    {
        call_symbols_->modules_changed();
    }
}

bool debugger_session::take_modules_changed()
{
    return modules_changed_.exchange(false);
}

call_text debugger_session::evaluate_call(const util::call_expression &expression, const std::string &key)
{
    throw_if_disposed();
    return call_interpreter(*this, expression, key).run();
}

std::optional<std::string> debugger_session::name_out_of_sight(const std::string &expression)
{
    throw_if_disposed();
    try
    {
        pdb_symbols &symbols = call_symbols();
        if (!symbols.unavailable().empty() || !is_at_hit())
        {
            return std::nullopt;
        }
        const pdb_scope scope = symbols.scope_at(hit_address_);
        for (const std::string &name : util::root_names(expression))
        {
            if (!symbols.is_visible_name(name, scope))
            {
                return name;
            }
        }
    }
    catch (const std::exception &)
    {
        // No matching PDB: can't tell.
    }
    return std::nullopt;
}
} // namespace dap_dbgeng::debugger
