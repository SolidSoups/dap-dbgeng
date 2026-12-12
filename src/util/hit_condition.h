#pragma once

namespace dap_dbgeng::util
{
// A DAP breakpoint hitCondition, Visual Studio style:
//   "5" or "== 5"  stop on the 5th hit only
//   ">= 5", "> 5", "< 5", "<= 5"
//   "% 5"          stop on every 5th hit (5, 10, 15, ...)
// The count includes only hits whose condition (if any) passed.
struct hit_condition
{
    enum class op
    {
        equal,
        greater_equal,
        greater,
        less,
        less_equal,
        multiple_of
    };
    op operation = op::equal;
    std::uint64_t value = 0;

    bool matches(std::uint64_t hit_count) const
    {
        switch (operation)
        {
        case op::equal:
            return hit_count == value;
        case op::greater_equal:
            return hit_count >= value;
        case op::greater:
            return hit_count > value;
        case op::less:
            return hit_count < value;
        case op::less_equal:
            return hit_count <= value;
        case op::multiple_of:
            return value != 0 && hit_count % value == 0;
        }
        return true;
    }
};

// Parses a hitCondition; nullopt when it is not one of the forms above.
inline std::optional<hit_condition> parse_hit_condition(const std::string &text)
{
    std::size_t i = text.find_first_not_of(" \t");
    if (i == std::string::npos)
    {
        return std::nullopt;
    }

    hit_condition result;
    const auto starts = [&](const char *token) { return text.compare(i, std::strlen(token), token) == 0; };
    if (starts(">="))
    {
        result.operation = hit_condition::op::greater_equal;
        i += 2;
    }
    else if (starts("<="))
    {
        result.operation = hit_condition::op::less_equal;
        i += 2;
    }
    else if (starts("=="))
    {
        result.operation = hit_condition::op::equal;
        i += 2;
    }
    else if (starts(">"))
    {
        result.operation = hit_condition::op::greater;
        i += 1;
    }
    else if (starts("<"))
    {
        result.operation = hit_condition::op::less;
        i += 1;
    }
    else if (starts("%"))
    {
        result.operation = hit_condition::op::multiple_of;
        i += 1;
    }
    else if (starts("="))
    {
        result.operation = hit_condition::op::equal;
        i += 1;
    }

    i = text.find_first_not_of(" \t", i);
    if (i == std::string::npos || std::isdigit(static_cast<unsigned char>(text[i])) == 0)
    {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    while (i < text.size() && std::isdigit(static_cast<unsigned char>(text[i])) != 0)
    {
        value = value * 10 + static_cast<std::uint64_t>(text[i] - '0');
        ++i;
    }
    if (text.find_first_not_of(" \t", i) != std::string::npos)
    {
        return std::nullopt;
    }
    if (result.operation == hit_condition::op::multiple_of && value == 0)
    {
        return std::nullopt;
    }
    result.value = value;
    return result;
}
} // namespace dap_dbgeng::util
