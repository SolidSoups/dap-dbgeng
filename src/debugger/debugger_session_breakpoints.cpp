#include "debugger/debugger_session.h"

#include "debugger/debugger_session_internal.h"

namespace dap_dbgeng::debugger
{
namespace
{
// Above this many loaded modules, a source breakpoint whose module can't be
// guessed is left unverified instead of searched for in every module.
constexpr std::size_t kMaxModulesForBareSourceSearch = 64;
} // namespace

// ---------------------------------------------------------------------------
// Breakpoints
// ---------------------------------------------------------------------------
std::uint32_t debugger_session::set_breakpoint(const std::string &file_path, int line)
{
    throw_if_disposed();
    throw_if_null_or_whitespace(file_path, "filePath");
    if (line <= 0)
    {
        throw std::out_of_range("line");
    }

    const auto results = set_source_breakpoints(file_path, std::vector<int>{line});
    if (results.size() != 1 || !results.front().id)
    {
        throw std::runtime_error(fmt::format("Could not set breakpoint at '{}:{}'.", file_path, line));
    }
    return static_cast<std::uint32_t>(*results.front().id);
}

std::vector<source_breakpoint_result> debugger_session::set_source_breakpoints(const std::string &file_path,
                                                                               const std::vector<int> &lines)
{
    std::vector<source_breakpoint_spec> specs;
    specs.reserve(lines.size());
    for (int line : lines)
    {
        specs.push_back(source_breakpoint_spec{line, std::nullopt});
    }
    return set_source_breakpoints(file_path, specs);
}

// Guesses which loaded module a source file was compiled into, from the folder
// names in its path: the deepest folder that equals a module name, or that a
// module name ends with after '_' (Unreal: Runtime/Slate/... is built into
// UnrealEditor-Slate.dll, which the engine names UnrealEditor_Slate). Returns
// "" when nothing matches or no modules are loaded yet, which keeps the old
// unqualified behavior.
std::string debugger_session::guess_owning_module(const std::string &source_path)
{
    std::vector<module_info> modules;
    try
    {
        modules = get_modules();
    }
    catch (const std::exception &)
    {
        return {};
    }
    if (modules.empty())
    {
        return {};
    }

    std::vector<std::string> folders;
    std::string current;
    for (char ch : source_path)
    {
        if (ch == '\\' || ch == '/')
        {
            if (!current.empty())
            {
                folders.push_back(to_upper_invariant(current));
            }
            current.clear();
        }
        else
        {
            current += ch;
        }
    }
    // `current` now holds the file name; only folders are candidates.

    // A module built in a configuration other than the engine's carries it in
    // its file name: a DebugGame editor loads the game module as
    // UnrealEditor-DarkSwarm-Win64-DebugGame.dll, which dbgeng names
    // UnrealEditor_DarkSwarm_Win64_DebugGame. Strip that before matching.
    auto base_name = [](std::string name) {
        static const char *const kConfigSuffixes[] = {"_WIN64_DEBUGGAME", "_WIN64_DEBUG", "_WIN64_DEVELOPMENT",
                                                      "_WIN64_TEST", "_WIN64_SHIPPING"};
        for (const char *suffix : kConfigSuffixes)
        {
            const std::string s(suffix);
            if (name.size() > s.size() && name.compare(name.size() - s.size(), s.size(), s) == 0)
            {
                name.erase(name.size() - s.size());
                break;
            }
        }
        return name;
    };

    for (auto folder = folders.rbegin(); folder != folders.rend(); ++folder)
    {
        const std::string suffix = "_" + *folder;
        for (const module_info &module : modules)
        {
            const std::string name = base_name(to_upper_invariant(module.name));
            if (name == *folder ||
                (name.size() > suffix.size() && name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0))
            {
                return module.name;
            }
        }
    }
    return {};
}

std::vector<source_breakpoint_result> debugger_session::set_source_breakpoints(
    const std::string &file_path, const std::vector<source_breakpoint_spec> &breakpoints)
{
    throw_if_disposed();
    throw_if_null_or_whitespace(file_path, "filePath");

    const std::string normalized_path = get_full_path(file_path);

    // Spec equality is (line, condition ordinal). We dedupe and remember the
    // unique result for each spec by an explicit key.
    auto spec_key = [](const source_breakpoint_spec &s) {
        return fmt::format("{}\x1f{}", s.line, s.condition ? *s.condition : std::string("\x1e"));
    };

    std::map<std::string, source_breakpoint_result> configured_breakpoints;
    std::vector<int> configured_breakpoint_ids;

    execute_command_with_output(".lines -e", /*suppress_output_events=*/true);
    clear_source_breakpoints(normalized_path);

    if (breakpoints.empty())
    {
        return {};
    }

    // A bare `path:line` makes the engine search the line tables of every loaded
    // module, loading each module's symbols to do it: minutes and gigabytes on a
    // target with ~1000 DLLs (an Unreal editor). Name the owning module instead
    // when it can be guessed, and load only its symbols.
    const std::string owning_module = guess_owning_module(normalized_path);
    if (!owning_module.empty())
    {
        execute_command_with_output(fmt::format("ld {}", owning_module), /*suppress_output_events=*/true);
    }

    // No module owns the path (a plugin not loaded yet, a file outside the
    // target). The bare search would still load every module's symbols: on an
    // Unreal editor that ran 4+ minutes to 3.6 GB and blocked every later
    // request. SYMOPT_NO_UNQUALIFIED_LOADS does not cover line lookups. Leave
    // the breakpoint unverified instead; small targets keep the bare search.
    bool skip_bare_search = false;
    if (owning_module.empty())
    {
        try
        {
            skip_bare_search = get_modules().size() > kMaxModulesForBareSourceSearch;
        }
        catch (const std::exception &)
        {
        }
    }

    // Distinct by (line, condition), only lines > 0, preserving first occurrence.
    std::vector<source_breakpoint_spec> distinct;
    {
        std::map<std::string, bool> seen;
        for (const auto &bp : breakpoints)
        {
            if (bp.line <= 0)
            {
                continue;
            }
            const std::string key = spec_key(bp);
            if (seen.find(key) == seen.end())
            {
                seen[key] = true;
                distinct.push_back(bp);
            }
        }
    }

    for (const auto &breakpoint : distinct)
    {
        if (skip_bare_search)
        {
            source_breakpoint_result result;
            result.line = breakpoint.line;
            result.verified = false;
            result.message = "No loaded module matches this file's folders. If its module loads later, set the "
                             "breakpoint again then.";
            configured_breakpoints[spec_key(breakpoint)] = std::move(result);
            continue;
        }
        const std::vector<int> before_ids = get_configured_breakpoint_ids();

        // CreateSourceBreakpointCommand: bu `[module!]path:line`. A condition is not
        // passed to the engine as /w: the adapter evaluates it itself on each hit,
        // in the hit frame (dap_server::try_auto_continue_conditional_breakpoint_hit),
        // and the event callback's DEBUG_STATUS_BREAK overrides /w anyway.
        const std::string source_location_token =
            owning_module.empty() ? fmt::format("`{}:{}`", normalized_path, breakpoint.line)
                                  : fmt::format("`{}!{}:{}`", owning_module, normalized_path, breakpoint.line);
        const std::string command = fmt::format("bu {}", source_location_token);

        execute_command_with_output(command, /*suppress_output_events=*/true);
        const std::vector<int> after_ids = get_configured_breakpoint_ids();

        // newIds = after - before (set difference).
        std::vector<int> new_ids;
        {
            std::set<int> before_set(before_ids.begin(), before_ids.end());
            for (int id : after_ids)
            {
                if (before_set.find(id) == before_set.end())
                {
                    new_ids.push_back(id);
                }
            }
        }

        const std::string key = spec_key(breakpoint);
        if (new_ids.size() == 1)
        {
            configured_breakpoint_ids.push_back(new_ids[0]);
            // Tracked at once, so they can be cleared if a later one throws.
            source_breakpoint_ids_by_path_[to_upper_invariant(normalized_path)] = configured_breakpoint_ids;
            source_breakpoint_result result;
            result.id = new_ids[0];
            result.line = breakpoint.line;
            result.verified = true;
            configured_breakpoints[key] = std::move(result);
        }
        else
        {
            source_breakpoint_result result;
            result.line = breakpoint.line;
            result.verified = false;
            result.message = fmt::format("Unable to resolve breakpoint at '{}:{}'.", normalized_path, breakpoint.line);
            configured_breakpoints[key] = std::move(result);
        }
    }

    source_breakpoint_ids_by_path_[to_upper_invariant(normalized_path)] = configured_breakpoint_ids;

    // Project the original requested order to results.
    std::vector<source_breakpoint_result> output;
    output.reserve(breakpoints.size());
    for (const auto &breakpoint : breakpoints)
    {
        if (breakpoint.line <= 0)
        {
            source_breakpoint_result result;
            result.line = breakpoint.line;
            result.verified = false;
            result.message = "Breakpoint lines must be greater than zero.";
            output.push_back(std::move(result));
            continue;
        }
        output.push_back(configured_breakpoints[spec_key(breakpoint)]);
    }
    return output;
}

std::vector<source_breakpoint_result> debugger_session::set_command_breakpoints(
    std::vector<int> &tracked_ids, const std::vector<std::string> &commands,
    const std::vector<std::string> &failure_labels)
{
    throw_if_disposed();

    // Replace-all semantics: clear this kind's previous set first.
    remember_breakpoint_addresses();
    for (int id : tracked_ids)
    {
        execute_command_with_output(fmt::format("bc {}", id), /*suppress_output_events=*/true);
    }
    tracked_ids.clear();

    std::vector<source_breakpoint_result> results;
    results.reserve(commands.size());
    for (std::size_t i = 0; i < commands.size(); ++i)
    {
        const std::vector<int> before_ids = get_configured_breakpoint_ids();
        try
        {
            execute_command_with_output(commands[i], /*suppress_output_events=*/true);
        }
        catch (const std::exception &)
        {
            // Fall through to the id diff; a rejected command adds no id.
        }
        const std::vector<int> after_ids = get_configured_breakpoint_ids();

        std::vector<int> new_ids;
        {
            std::set<int> before_set(before_ids.begin(), before_ids.end());
            for (int id : after_ids)
            {
                if (before_set.find(id) == before_set.end())
                {
                    new_ids.push_back(id);
                }
            }
        }

        source_breakpoint_result result;
        if (new_ids.size() == 1)
        {
            tracked_ids.push_back(new_ids[0]);
            result.id = new_ids[0];
            result.verified = true;
        }
        else
        {
            result.verified = false;
            result.message = fmt::format("Unable to set breakpoint at '{}'.", failure_labels[i]);
        }
        results.push_back(std::move(result));
    }
    return results;
}

std::vector<source_breakpoint_result> debugger_session::set_function_breakpoints(const std::vector<std::string> &names)
{
    std::vector<std::string> commands;
    std::vector<std::string> labels;
    commands.reserve(names.size());
    labels.reserve(names.size());
    for (const std::string &name : names)
    {
        // bu defers unresolved names until the module loads, matching how
        // function breakpoints are usually set before launch completes.
        commands.push_back(fmt::format("bu {}", name));
        labels.push_back(name);
    }
    return set_command_breakpoints(function_breakpoint_ids_, commands, labels);
}

std::vector<source_breakpoint_result> debugger_session::set_instruction_breakpoints(
    const std::vector<std::uint64_t> &addresses)
{
    std::vector<std::string> commands;
    std::vector<std::string> labels;
    commands.reserve(addresses.size());
    labels.reserve(addresses.size());
    for (std::uint64_t address : addresses)
    {
        commands.push_back(fmt::format("bp 0x{:x}", address));
        labels.push_back(fmt::format("0x{:x}", address));
    }
    return set_command_breakpoints(instruction_breakpoint_ids_, commands, labels);
}

std::vector<source_breakpoint_result> debugger_session::set_data_breakpoints(
    const std::vector<data_breakpoint_spec> &breakpoints)
{
    std::vector<std::string> commands;
    std::vector<std::string> labels;
    commands.reserve(breakpoints.size());
    labels.reserve(breakpoints.size());
    for (const data_breakpoint_spec &spec : breakpoints)
    {
        // ba accepts sizes 1/2/4/8; "r" breaks on read or write, "w" on write.
        commands.push_back(fmt::format("ba {}{} 0x{:x}", spec.break_on_read ? "r" : "w", spec.size, spec.address));
        labels.push_back(fmt::format("0x{:x} ({} bytes)", spec.address, spec.size));
    }
    return set_command_breakpoints(data_breakpoint_ids_, commands, labels);
}

void debugger_session::set_cpp_first_chance_break(bool enabled)
{
    throw_if_disposed();
    // 0xE06D7363 is the MSVC C++ EH exception code; sxe breaks first chance,
    // sxd restores second-chance-only. The mirrored flag keeps the exception
    // callback from overriding the sxd disposition.
    execute_command_with_output(enabled ? "sxe e06d7363" : "sxd e06d7363", /*suppress_output_events=*/true);
    cpp_first_chance_break_ = enabled;
}

std::vector<breakpoint_state> debugger_session::get_breakpoint_states()
{
    throw_if_disposed();

    ULONG count = 0;
    if (FAILED(control_->GetNumberBreakpoints(&count)))
    {
        return {};
    }

    std::vector<breakpoint_state> result;
    result.reserve(count);
    for (ULONG i = 0; i < count; ++i)
    {
        IDebugBreakpoint *bp = nullptr;
        if (FAILED(control_->GetBreakpointByIndex(i, &bp)) || bp == nullptr)
        {
            continue;
        }
        // GetBreakpointByIndex returns an engine-owned (borrowed) pointer; do
        // not Release it.
        ULONG id = 0;
        if (FAILED(bp->GetId(&id)))
        {
            continue;
        }
        ULONG flags = 0;
        bp->GetFlags(&flags);
        ULONG64 offset = 0;
        bp->GetOffset(&offset);

        breakpoint_state state;
        state.id = static_cast<int>(id);
        state.resolved = (flags & kDebugBreakpointDeferred) == 0;
        if (state.resolved && offset != 0)
        {
            adapter_breakpoint_addresses_.insert(offset);
        }
        state.offset = offset;
        result.push_back(state);
    }
    return result;
}

std::vector<int> debugger_session::get_configured_breakpoint_ids()
{
    std::vector<int> ids;
    for (const auto &state : get_breakpoint_states())
    {
        ids.push_back(state.id);
    }
    std::sort(ids.begin(), ids.end());
    return ids;
}

void debugger_session::remember_breakpoint_addresses()
{
    forget_repeated_hits();
    (void)get_breakpoint_states(); // records every resolved offset
}

void debugger_session::clear_all_breakpoints()
{
    throw_if_disposed();
    remember_breakpoint_addresses();
    end_step();
    execute_command_with_output("bc *", /*suppress_output_events=*/true);
}

void debugger_session::clear_source_breakpoints(const std::string &normalized_path)
{
    const std::string key = to_upper_invariant(normalized_path);
    auto it = source_breakpoint_ids_by_path_.find(key);
    if (it == source_breakpoint_ids_by_path_.end())
    {
        return;
    }
    const std::vector<int> ids = it->second;
    source_breakpoint_ids_by_path_.erase(it);
    remember_breakpoint_addresses();
    for (int id : ids)
    {
        execute_command_with_output(fmt::format("bc {}", id), /*suppress_output_events=*/true);
    }
}

// ---------------------------------------------------------------------------
// Last-event breakpoint id parsing
// ---------------------------------------------------------------------------
std::uint32_t debugger_session::get_last_breakpoint_id()
{
    ULONG type = 0;
    ULONG process_id = 0;
    ULONG thread_id = 0;
    ULONG description_used = 0;
    std::vector<char> description(kSymbolBufferBytes);
    const HRESULT hr =
        control_->GetLastEventInformation(&type, &process_id, &thread_id, nullptr, 0, nullptr, description.data(),
                                          static_cast<ULONG>(description.size()), &description_used);
    if (FAILED(hr))
    {
        return 0;
    }
    std::string desc;
    if (description_used > 0)
    {
        std::size_t length = std::min(static_cast<std::size_t>(description_used), description.size());
        if (length > 0 && description[length - 1] == '\0')
        {
            --length;
        }
        desc.assign(description.data(), length);
    }

    std::uint32_t breakpoint_id = 0;
    if (try_parse_breakpoint_id(desc, breakpoint_id))
    {
        return breakpoint_id;
    }
    return 0;
}

bool debugger_session::try_parse_breakpoint_id(const std::string &description, std::uint32_t &breakpoint_id)
{
    breakpoint_id = 0;
    if (trim_both(description).empty())
    {
        return false;
    }
    return try_parse_breakpoint_id_after_token(description, "breakpoint", breakpoint_id) ||
           try_parse_breakpoint_id_after_token(description, "bp", breakpoint_id);
}
} // namespace dap_dbgeng::debugger
