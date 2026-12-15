#include "util/call_expression.h"

#include <optional>
#include <set>

namespace dap_dbgeng::util
{
namespace
{
constexpr std::size_t kMaxCalls = 4;

bool is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool starts_name(char c)
{
    return std::isalpha(static_cast<unsigned char>(c)) != 0 || c == '_';
}

bool in_name(char c)
{
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
}

std::string trim(const std::string &text)
{
    std::size_t first = 0;
    std::size_t last = text.size();
    while (first < last && is_space(text[first]))
    {
        ++first;
    }
    while (last > first && is_space(text[last - 1]))
    {
        --last;
    }
    return text.substr(first, last - first);
}

std::size_t skip_spaces(const std::string &s, std::size_t i)
{
    while (i < s.size() && is_space(s[i]))
    {
        ++i;
    }
    return i;
}

// Past a string or character literal that starts at `i`; npos if it never ends.
std::size_t skip_literal(const std::string &s, std::size_t i)
{
    const char quote = s[i];
    for (++i; i < s.size(); ++i)
    {
        if (s[i] == '\\')
        {
            ++i;
        }
        else if (s[i] == quote)
        {
            return i + 1;
        }
    }
    return std::string::npos;
}

// Past a number, so that its suffix or exponent isn't taken for a name.
std::size_t skip_number(const std::string &s, std::size_t i)
{
    while (i < s.size() && (in_name(s[i]) || s[i] == '.' || s[i] == '`' || s[i] == '\'' ||
                            ((s[i] == '+' || s[i] == '-') && (s[i - 1] == 'e' || s[i - 1] == 'E') &&
                             s.find('x') == std::string::npos)))
    {
        ++i;
    }
    return i;
}

// Past the bracket that closes the one at `i`; npos if there is none.
std::size_t skip_group(const std::string &s, std::size_t i)
{
    std::string open;
    while (i < s.size())
    {
        const char c = s[i];
        if (c == '"' || c == '\'')
        {
            i = skip_literal(s, i);
            if (i == std::string::npos)
            {
                return i;
            }
            continue;
        }
        if (c == '(' || c == '[' || c == '{')
        {
            open += c == '(' ? ')' : (c == '[' ? ']' : '}');
        }
        else if (c == ')' || c == ']' || c == '}')
        {
            if (open.empty() || open.back() != c)
            {
                return std::string::npos;
            }
            open.pop_back();
            if (open.empty())
            {
                return i + 1;
            }
        }
        ++i;
    }
    return std::string::npos;
}

// Past `<...>` at `i` if it can only be template arguments: balanced, made of
// characters that types are made of, and followed by `::` or `(`.
std::size_t skip_template_arguments(const std::string &s, std::size_t i)
{
    int depth = 0;
    for (std::size_t k = i; k < s.size(); ++k)
    {
        const char c = s[k];
        if (c == '<')
        {
            ++depth;
        }
        else if (c == '>')
        {
            if (--depth == 0)
            {
                const std::size_t next = skip_spaces(s, k + 1);
                const bool is_template = next < s.size() && (s[next] == '(' || s.compare(next, 2, "::") == 0);
                return is_template ? k + 1 : i;
            }
        }
        else if (!in_name(c) && !is_space(c) && c != ',' && c != ':' && c != '*' && c != '&')
        {
            return i;
        }
    }
    return i;
}

// Past a (qualified, templated, "module!"-prefixed) name at `i`; `i` if there is none.
std::size_t skip_name(const std::string &s, std::size_t i)
{
    const std::size_t start = i;
    if (s.compare(i, 2, "::") == 0)
    {
        i += 2;
    }
    for (;;)
    {
        if (i >= s.size() || !starts_name(s[i]))
        {
            return i == start || !in_name(s[i - 1]) ? start : i;
        }
        while (i < s.size() && in_name(s[i]))
        {
            ++i;
        }
        if (i < s.size() && s[i] == '<')
        {
            i = skip_template_arguments(s, i);
        }
        if (s.compare(i, 2, "::") == 0)
        {
            i += 2;
            continue;
        }
        if (i + 1 < s.size() && s[i] == '!' && s[i + 1] != '=')
        {
            ++i;
            continue;
        }
        return i;
    }
}

// Words that take parentheses without being a function.
bool is_keyword(const std::string &name)
{
    static const std::set<std::string> words = {
        "sizeof", "alignof", "decltype", "typeid",   "__typeof", "int",    "char",   "bool",   "float", "double", "long",
        "short",  "signed",  "unsigned", "wchar_t",  "__int64",  "void",   "auto",   "and",    "or",    "not",    "const",
        "struct", "class",   "enum",     "char8_t",  "char16_t", "char32_t", "true", "false",  "nullptr", "volatile"};
    return words.count(name) != 0 || name.rfind("static_cast", 0) == 0 || name.rfind("reinterpret_cast", 0) == 0 ||
           name.rfind("const_cast", 0) == 0 || name.rfind("dynamic_cast", 0) == 0;
}

struct name_use
{
    std::string name;
    bool is_call = false;
    bool is_member = false; // after `.` or `->`
    std::size_t at = 0;
};

std::vector<name_use> names_in(const std::string &s)
{
    std::vector<name_use> out;
    std::size_t i = 0;
    bool member = false;
    while (i < s.size())
    {
        const char c = s[i];
        if (is_space(c))
        {
            ++i;
            continue;
        }
        if (c == '"' || c == '\'')
        {
            i = skip_literal(s, i);
            if (i == std::string::npos)
            {
                break;
            }
            member = false;
            continue;
        }
        if (std::isdigit(static_cast<unsigned char>(c)) != 0)
        {
            i = skip_number(s, i + 1);
            member = false;
            continue;
        }
        if (c == '$' || c == '@')
        {
            // A debugger variable or register: one name, sigils included.
            const std::size_t start = i;
            while (i < s.size() && (in_name(s[i]) || s[i] == '$' || s[i] == '@'))
            {
                ++i;
            }
            out.push_back({s.substr(start, i - start), false, member, start});
            member = false;
            continue;
        }
        const std::size_t end = skip_name(s, i);
        if (end != i)
        {
            const std::string name = s.substr(i, end - i);
            const std::size_t next = skip_spaces(s, end);
            if (!is_keyword(name))
            {
                out.push_back({name, next < s.size() && s[next] == '(', member, i});
            }
            i = end;
            member = false;
            continue;
        }
        member = c == '.' || s.compare(i, 2, "->") == 0;
        i += member && c != '.' ? 2 : 1;
    }
    return out;
}

std::vector<std::string> split_arguments(const std::string &text)
{
    std::vector<std::string> out;
    std::size_t start = 0;
    std::size_t i = 0;
    while (i < text.size())
    {
        const char c = text[i];
        if (c == '"' || c == '\'')
        {
            i = skip_literal(text, i);
        }
        else if (c == '(' || c == '[' || c == '{')
        {
            i = skip_group(text, i);
        }
        else
        {
            if (c == ',')
            {
                out.push_back(trim(text.substr(start, i - start)));
                start = i + 1;
            }
            ++i;
        }
        if (i == std::string::npos)
        {
            break;
        }
    }
    const std::string last = trim(text.substr(start));
    if (!last.empty() || !out.empty())
    {
        out.push_back(last);
    }
    return out;
}

bool calls_something(const std::string &text)
{
    const std::vector<name_use> names = names_in(text);
    return std::any_of(names.begin(), names.end(), [](const name_use &use) { return use.is_call; });
}

std::optional<std::string> parse_shape(const std::string &s, call_expression &out)
{
    std::size_t i = skip_spaces(s, 0);
    if (s[i] == '!')
    {
        out.negate = true;
        i = skip_spaces(s, i + 1);
    }
    if (i < s.size() && std::string("*&-+~!").find(s[i]) != std::string::npos)
    {
        return "only ! can stand before a call";
    }

    const std::size_t object_start = i;
    if (i < s.size() && s[i] == '(')
    {
        i = skip_group(s, i);
        if (i == std::string::npos)
        {
            return "unbalanced brackets";
        }
        const std::size_t next = skip_spaces(s, i);
        if (next >= s.size() || (s[next] != '.' && s.compare(next, 2, "->") != 0 && s[next] != '['))
        {
            return "put a cast and what it casts in brackets: ((Type*)Value)->Call()";
        }
    }

    bool in_object = true; // still in the plain part before the first call
    call_step step;
    std::size_t step_start = i;
    for (;;)
    {
        i = skip_spaces(s, i);
        if (i < s.size() && s[i] == '[')
        {
            if (!in_object)
            {
                return "[ ] after a call isn't supported";
            }
            const std::size_t end = skip_group(s, i);
            if (end == std::string::npos)
            {
                return "unbalanced brackets";
            }
            if (calls_something(s.substr(i, end - i)))
            {
                return "a call inside [ ] isn't supported";
            }
            i = end;
            continue;
        }
        step_start = i;
        step = {};
        if (i < s.size() && s[i] == '.')
        {
            step.by = call_step::link::dot;
            i = skip_spaces(s, i + 1);
        }
        else if (s.compare(i, 2, "->") == 0)
        {
            step.by = call_step::link::arrow;
            i = skip_spaces(s, i + 2);
        }
        else if (i != object_start)
        {
            break; // the chain is over
        }

        const std::size_t end = i < s.size() ? skip_name(s, i) : i;
        if (end == i)
        {
            return "only functions, members and one comparison are supported";
        }
        step.name = pdb_spelling(s.substr(i, end - i));
        i = skip_spaces(s, end);
        if (i < s.size() && s[i] == '(' && !is_keyword(step.name))
        {
            const std::size_t close = skip_group(s, i);
            if (close == std::string::npos)
            {
                return "unbalanced brackets";
            }
            step.is_call = true;
            step.arguments = split_arguments(s.substr(i + 1, close - i - 2));
            for (const std::string &argument : step.arguments)
            {
                if (argument.empty())
                {
                    return "an argument is missing";
                }
                if (calls_something(argument))
                {
                    return "a call as an argument isn't supported";
                }
            }
            i = close;
            if (in_object)
            {
                out.object = trim(s.substr(object_start, step_start - object_start));
                in_object = false;
            }
            out.steps.push_back(step);
        }
        else if (!in_object)
        {
            out.steps.push_back(step);
        }
    }

    const auto calls = std::count_if(out.steps.begin(), out.steps.end(), [](const call_step &x) { return x.is_call; });
    if (calls > static_cast<std::ptrdiff_t>(kMaxCalls))
    {
        return "more than 4 calls in one expression";
    }
    if (i < s.size())
    {
        for (const char *op : {"==", "!=", "<=", ">=", "<", ">"})
        {
            if (s.compare(i, std::strlen(op), op) == 0)
            {
                out.comparison = op;
                break;
            }
        }
        if (out.comparison.empty() || in_object)
        {
            return in_object ? "put the call on the left of the comparison" : "only one comparison is supported after a call";
        }
        out.operand = trim(s.substr(i + out.comparison.size()));
        if (out.operand.empty())
        {
            return "nothing to compare with";
        }
        if (calls_something(out.operand))
        {
            return "a call on both sides isn't supported";
        }
        std::size_t k = 0;
        while (k < out.operand.size())
        {
            const char c = out.operand[k];
            if (c == '"' || c == '\'')
            {
                k = skip_literal(out.operand, k);
                if (k == std::string::npos)
                {
                    return "unbalanced quotes";
                }
                continue;
            }
            const bool arrow = c == '-' && out.operand.compare(k, 2, "->") == 0;
            if (arrow)
            {
                k += 2;
                continue;
            }
            if (std::string("&|=<>?").find(c) != std::string::npos)
            {
                return "only one comparison is supported after a call";
            }
            ++k;
        }
        if (out.negate)
        {
            return "use either ! or a comparison";
        }
    }
    return in_object ? std::optional<std::string>("this kind of call isn't supported") : std::nullopt;
}
} // namespace

std::string pdb_spelling(const std::string &name)
{
    std::string out;
    for (std::size_t i = 0; i < name.size(); ++i)
    {
        const char c = name[i];
        if (is_space(c))
        {
            // Kept only between two words: "unsigned char"
            const std::size_t next = skip_spaces(name, i);
            if (!out.empty() && in_name(out.back()) && next < name.size() && in_name(name[next]))
            {
                out += ' ';
            }
            i = next - 1;
            continue;
        }
        if (c == '>' && !out.empty() && out.back() == '>')
        {
            out += ' ';
        }
        out += c;
    }
    return out.rfind("::", 0) == 0 ? out.substr(2) : out;
}

std::vector<std::string> root_names(const std::string &text)
{
    std::vector<std::string> out;
    for (const name_use &use : names_in(text))
    {
        if (!use.is_member)
        {
            out.push_back(use.name);
        }
    }
    return out;
}

std::string spell_out_this(const std::string &text, const std::function<bool(const std::string &)> &is_member)
{
    std::string out = text;
    const std::vector<name_use> names = names_in(text);
    for (auto use = names.rbegin(); use != names.rend(); ++use)
    {
        if (!use->is_member && !use->is_call && is_member(use->name))
        {
            out.insert(use->at, "this->");
        }
    }
    return out;
}

call_expression parse_call_expression(const std::string &text)
{
    call_expression out;
    const std::size_t first = skip_spaces(text, 0);
    if (first >= text.size() || text[first] == '@' || text[first] == '$')
    {
        return out; // the debugger's own objects: @$curprocess.Threads.Count()
    }
    for (const name_use &use : names_in(text))
    {
        if (use.is_call)
        {
            out.called_names.push_back(pdb_spelling(use.name));
        }
    }
    if (out.called_names.empty())
    {
        return out;
    }
    const std::optional<std::string> problem = parse_shape(text, out);
    out.shape = problem ? call_expression::kind::unsupported : call_expression::kind::call;
    out.reason = problem.value_or("");
    return out;
}
} // namespace dap_dbgeng::util
