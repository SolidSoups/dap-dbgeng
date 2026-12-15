#include "service/dap_server.h"

#include "util/call_expression.h"
#include "util/debugger_session_dap_factory.h"

#include <spdlog/spdlog.h>

// Function calls in logpoints: what one prints, and when it isn't made. The engine
// that makes them is debugger/debugger_session_calls.cpp.
namespace dap_dbgeng::service
{
namespace
{
template <class T> T from_bits(std::uint64_t bits)
{
    T value{};
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

template <class T> std::uint64_t to_bits(T value)
{
    std::uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(value));
    return bits;
}

std::string one_line(std::string text)
{
    std::replace_if(text.begin(), text.end(), [](char c) { return c == '\r' || c == '\n'; }, ' ');
    return text;
}
} // namespace

std::string dap_server::call_for_logpoint(debugger::debugger_session &session, int breakpoint_id,
                                          const std::string &expression, std::uint64_t address,
                                          const std::vector<debugger::call_argument> &arguments,
                                          const std::string &returns)
{
    const std::pair<int, std::string> key(breakpoint_id, expression);
    if (crashed_calls_.count(key) != 0)
    {
        return "<call disabled: crashed earlier>";
    }
    if (session.is_call_running(expression))
    {
        return "<call skipped: earlier call still running>";
    }

    const debugger::call_result result = session.call_function(expression, address, arguments);
    report_skipped_hits(result.skipped_hits);
    switch (result.status)
    {
    case debugger::call_status::returned:
        if (returns == "void")
        {
            return "(void)";
        }
        if (returns == "f64")
        {
            return fmt::format("{}", from_bits<double>(result.xmm0));
        }
        if (returns == "f32")
        {
            return fmt::format("{}", from_bits<float>(result.xmm0));
        }
        if (returns == "ptr")
        {
            return fmt::format("{:#x}", result.rax);
        }
        if (returns == "i64")
        {
            return fmt::format("{}", static_cast<std::int64_t>(result.rax));
        }
        return fmt::format("{}", static_cast<std::int32_t>(result.rax));
    case debugger::call_status::threw:
        return "<call failed: C++ exception>";
    case debugger::call_status::crashed:
        crashed_calls_.insert(key);
        return one_line(fmt::format("<call failed: {}>", result.error));
    case debugger::call_status::still_running:
        return "<call failed: still running>";
    case debugger::call_status::interrupted:
        return "<call failed: interrupted>";
    case debugger::call_status::refused:
        break;
    }
    return one_line(fmt::format("<call failed: {}>", result.error));
}

std::optional<std::string> dap_server::evaluate_logpoint_call(debugger::debugger_session &session, int breakpoint_id,
                                                              const std::string &expression)
{
    const std::pair<int, std::string> key(breakpoint_id, expression);
    if (crashed_calls_.count(key) != 0)
    {
        return "<call disabled: crashed earlier>";
    }
    if (const auto failed = failed_expressions_.find(key); failed != failed_expressions_.end())
    {
        return failed->second;
    }
    if (session.is_call_running(expression))
    {
        return "<call skipped: earlier call still running>";
    }
    debugger::call_text result = session.evaluate_call(util::parse_call_expression(expression), expression);
    report_skipped_hits(result.skipped_hits);
    if (result.is_plain)
    {
        return std::nullopt;
    }
    if (result.crashed)
    {
        crashed_calls_.insert(key);
    }
    if (result.permanent)
    {
        failed_expressions_[key] = result.text;
    }
    return result.text;
}

std::string dap_server::evaluate_logpoint_value(debugger::debugger_session &session, int breakpoint_id,
                                                const std::string &expression)
{
    const std::pair<int, std::string> key(breakpoint_id, expression);
    if (const auto failed = failed_expressions_.find(key); failed != failed_expressions_.end())
    {
        return failed->second;
    }
    std::optional<std::string> unknown;
    if (evaluated_expressions_.insert(key).second)
    {
        unknown = session.name_out_of_sight(expression);
        if (unknown)
        {
            send_console_line(
                fmt::format("Logpoint: looking for {} in every module, this can take a while.", *unknown));
        }
    }
    try
    {
        // Data model first, so natvis applies ({Name} of an FString prints its text).
        return session.model_available() ? session.evaluate_model(0, expression).value
                                         : session.get_local_value(0, expression).value;
    }
    catch (const std::exception &)
    {
    }
    try
    {
        return session.get_local_value(0, expression).value;
    }
    catch (const std::exception &)
    {
        const std::string text = fmt::format("<error: {}>", expression);
        if (unknown)
        {
            failed_expressions_[key] = text;
        }
        return text;
    }
}

void dap_server::report_skipped_hits(int skipped)
{
    skipped_hits_unreported_ += skipped;
    const auto now = std::chrono::steady_clock::now();
    if (skipped_hits_unreported_ == 0 || now - skipped_hits_reported_at_ < std::chrono::seconds(1))
    {
        return;
    }
    send_console_line(fmt::format("Logpoint: {} breakpoint hit{} passed while a function call ran.",
                                  skipped_hits_unreported_, skipped_hits_unreported_ == 1 ? "" : "s"));
    skipped_hits_unreported_ = 0;
    skipped_hits_reported_at_ = now;
}

void dap_server::send_console_line(const std::string &text)
{
    queue_session_event(nlohmann::json(util::debugger_session_dap_factory::create_output_event(text + "\n")));
}

std::string dap_server::run_test_call(debugger::debugger_session &session, int breakpoint_id,
                                      const std::string &expression)
{
    try
    {
        std::istringstream words(expression);
        std::string word;
        std::string function;
        std::string returns;
        words >> word >> function >> returns; // "$call"
        const std::uint64_t address = session.try_get_symbol_offset(function);
        if (address == 0)
        {
            return fmt::format("<call failed: no function {}>", function);
        }
        std::vector<debugger::call_argument> arguments;
        while (words >> word)
        {
            const std::string value = word.size() > 2 ? word.substr(2) : std::string();
            switch (word[0])
            {
            case 'd':
                arguments.push_back({to_bits(std::stod(value)), true});
                break;
            case 'f':
                arguments.push_back({to_bits(std::stof(value)), true});
                break;
            case 'p':
                arguments.push_back({session.try_get_symbol_offset(value), false});
                break;
            default:
                arguments.push_back({static_cast<std::uint64_t>(std::stoll(value, nullptr, 0)), false});
                break;
            }
        }
        return call_for_logpoint(session, breakpoint_id, expression, address, arguments, returns);
    }
    catch (const std::exception &exception)
    {
        return one_line(fmt::format("<call failed: {}>", exception.what()));
    }
}
} // namespace dap_dbgeng::service
