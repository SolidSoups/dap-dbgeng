#include "service/dap_server.h"

#include "util/string_utils.h"

#include "util/windbg_command_classifier.h"

namespace dap_dbgeng::service
{
void dap_server::handle_evaluate_request(const protocol::EvaluateRequest &request)
{
    const protocol::EvaluateArguments &arguments = request.arguments;
    const std::string &expression = arguments.expression;

    if (expression.empty() || util::is_blank(expression))
    {
        send_error_response(request.seq, request.command, "The evaluate request requires a non-empty expression.");
        return;
    }
    if (arguments.column.has_value() && !arguments.line.has_value())
    {
        send_error_response(request.seq, request.command,
                            "The evaluate request requires line when column is provided.");
        return;
    }
    if (arguments.line.has_value() && !arguments.source.has_value())
    {
        send_error_response(request.seq, request.command,
                            "The evaluate request requires source when line is provided.");
        return;
    }

    std::optional<frame_context> context;
    if (arguments.frame_id.has_value())
    {
        const int frame_id = *arguments.frame_id;
        if (frame_id <= 0)
        {
            send_error_response(request.seq, request.command,
                                "The evaluate request requires a positive frameId when frameId is provided.");
            return;
        }
        const auto it = frame_contexts_.find(frame_id);
        if (it == frame_contexts_.end())
        {
            send_error_response(
                request.seq, request.command,
                fmt::format("Unknown frame id '{}'. Request stackTrace again for the current stop.", frame_id));
            return;
        }
        context = it->second;
    }

    const bool is_hover = arguments.context == protocol::EvaluateArgumentsContext::Hover;
    if (is_hover && !context.has_value())
    {
        // Hover needs a frame to resolve names in.
        send_error_response(request.seq, request.command, "Hover evaluation requires a frameId.");
        return;
    }

    if (is_execution_running_.load())
    {
        send_error_response(
            request.seq, request.command,
            "The debuggee is currently running. Wait until execution stops before evaluating commands.");
        return;
    }

    // Hover, watch and clipboard are C++ expressions: read them through the data
    // model first, so natvis applies (FString text, TArray elements) and the
    // result can be expanded. Hover never falls back to command execution:
    // hovering a word like "g" or "bc" must not run it as an engine command.
    const bool expression_context = context.has_value() &&
                                    (is_hover || arguments.context == protocol::EvaluateArgumentsContext::Watch ||
                                     arguments.context == protocol::EvaluateArgumentsContext::Clipboard);
    std::string model_error;
    if (expression_context)
    {
        debugger::debugger_session &model_session = require_debugger_session();
        try
        {
            const std::optional<debugger::model_value> value =
                dispatcher_.invoke([&]() -> std::optional<debugger::model_value> {
                    if (!model_session.model_available())
                    {
                        return std::nullopt;
                    }
                    const std::uint32_t original_thread_id = model_session.get_current_thread_id();
                    model_session.set_current_thread(static_cast<std::uint32_t>(context->thread_id));
                    try
                    {
                        debugger::model_value result = model_session.evaluate_model(context->frame_number, expression);
                        model_session.set_current_thread(original_thread_id);
                        return result;
                    }
                    catch (...)
                    {
                        model_session.set_current_thread(original_thread_id);
                        throw;
                    }
                });
            if (value.has_value())
            {
                const frame_context frame{context->thread_id, context->frame_number, std::nullopt};
                const protocol::Variable variable = create_model_variable(*value, frame, std::string{});
                protocol::EvaluateResponse response;
                response.body.result = value->value.empty() ? "(no value)" : value->value;
                if (!value->type.empty())
                {
                    response.body.type = value->type;
                }
                response.body.variables_reference = variable.variables_reference;
                response.body.memory_reference = variable.memory_reference;
                send_response(request.seq, request.command, std::move(response));
                return;
            }
        }
        catch (const std::exception &exception)
        {
            if (is_hover)
            {
                send_error_response(
                    request.seq, request.command,
                    util::debugger_session_dispatcher::unwrap_failure_message(exception, exception.what()));
                return;
            }
            // Watch / clipboard: fall through to the symbol-group path.
            model_error = util::debugger_session_dispatcher::unwrap_failure_message(exception, exception.what());
        }
        if (is_hover)
        {
            send_error_response(request.seq, request.command, "The debugger data model is not available for hover.");
            return;
        }
    }

    if (util::windbg_command_classifier::is_execution_control_command(expression))
    {
        send_error_response(request.seq, request.command,
                            "Execution-control WinDbg commands are not supported in evaluate. Use the DAP continue "
                            "and stepping requests instead.");
        return;
    }

    // Watch and clipboard entries are C++ expressions ("t.origin.x"), resolved
    // through the frame's scope symbol group like setExpression; everything
    // else (Debug Console) stays a raw engine command. A watch never falls back
    // to running its text as a command: a watch of "bc *" cleared every
    // breakpoint. Engine commands belong in the Debug Console (repl).
    const bool is_watch_or_clipboard = arguments.context == protocol::EvaluateArgumentsContext::Watch ||
                                       arguments.context == protocol::EvaluateArgumentsContext::Clipboard;
    const bool prefer_expression = context.has_value() && is_watch_or_clipboard;
    if (is_watch_or_clipboard && !context.has_value())
    {
        send_error_response(request.seq, request.command, "Watch evaluation requires a frameId.");
        return;
    }

    debugger::debugger_session &session = require_debugger_session();
    try
    {
        const std::string result = dispatcher_.invoke([&]() -> std::string {
            if (!context.has_value())
            {
                return session.execute_command_with_output(expression, /*suppress_output_events=*/true);
            }
            const std::uint32_t original_thread_id = session.get_current_thread_id();
            try
            {
                session.set_current_thread(static_cast<std::uint32_t>(context->thread_id));
                std::string output;
                bool resolved = false;
                if (prefer_expression)
                {
                    try
                    {
                        output = session.get_local_value(context->frame_number, expression).value;
                        resolved = true;
                    }
                    catch (const std::exception &)
                    {
                        throw std::runtime_error(model_error.empty()
                                                     ? fmt::format("Could not evaluate '{}'.", expression)
                                                     : model_error);
                    }
                }
                if (!resolved)
                {
                    const std::string command = create_evaluate_command(expression, context->frame_number);
                    output = session.execute_command_with_output(command, /*suppress_output_events=*/true);
                }
                session.set_current_thread(original_thread_id);
                return output;
            }
            catch (...)
            {
                session.set_current_thread(original_thread_id);
                throw;
            }
        });

        protocol::EvaluateResponse response;
        response.body.result = (result.empty() || util::is_blank(result)) ? "(no output)" : result;
        response.body.variables_reference = 0;
        send_response(request.seq, request.command, std::move(response));
    }
    catch (const std::exception &exception)
    {
        send_error_response(request.seq, request.command,
                            util::debugger_session_dispatcher::unwrap_failure_message(exception, exception.what()));
    }
}
} // namespace dap_dbgeng::service
