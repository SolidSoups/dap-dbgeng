#include "service/dap_server.h"

namespace dap_dbgeng::service
{
void dap_server::handle_scopes_request(const protocol::ScopesRequest &request)
{
    const int frame_id = request.arguments.frame_id;
    if (frame_id <= 0)
    {
        send_error_response(request.seq, request.command, "The scopes request requires a positive frameId.");
        return;
    }

    const auto context_it = frame_contexts_.find(frame_id);
    if (context_it == frame_contexts_.end())
    {
        send_error_response(
            request.seq, request.command,
            fmt::format("Unknown frame id '{}'. Request stackTrace again for the current stop.", frame_id));
        return;
    }
    const frame_context context = context_it->second;

    using named_values = std::vector<debugger::named_value_info>;
    using variable_tree = std::vector<debugger::variable_node>;
    using model_values = std::vector<debugger::model_value>;

    // Locals through the data model (natvis applied, children read lazily);
    // the symbol-group tree only when the data model is unavailable or fails.
    struct scope_values
    {
        std::optional<model_values> model_locals;
        variable_tree locals;
        named_values registers;
    };
    scope_values values = read_session_data_or_default<>(
        [this, &context](debugger::debugger_session &session) {
            scope_values result;
            result.model_locals = dispatcher_.invoke([&]() -> std::optional<model_values> {
                if (!session.model_available())
                {
                    return std::nullopt;
                }
                try
                {
                    return session.get_model_locals(context.frame_number);
                }
                catch (const std::exception &exception)
                {
                    spdlog::warn("Data model locals failed, using symbol groups: {}", exception.what());
                    return std::nullopt;
                }
            });
            if (!result.model_locals.has_value())
            {
                result.locals = dispatcher_.invoke([&]() { return session.get_locals_tree(context.frame_number); });
            }
            result.registers = dispatcher_.invoke([&]() { return session.get_registers(context.frame_number); });
            return result;
        },
        scope_values{});

    const named_values &registers = values.registers;

    std::vector<protocol::Variable> local_variables;
    if (values.model_locals.has_value())
    {
        local_variables.reserve(values.model_locals->size());
        for (const auto &value : *values.model_locals)
        {
            local_variables.push_back(create_model_variable(value, context, std::string{}));
        }
    }
    else
    {
        local_variables.reserve(values.locals.size());
        for (const auto &value : values.locals)
        {
            local_variables.push_back(build_variable_tree(value, context, std::string{}));
        }
    }
    std::vector<protocol::Variable> register_variables;
    register_variables.reserve(registers.size());
    for (const auto &value : registers)
    {
        register_variables.push_back(create_variable(value));
    }

    protocol::Scope locals_scope =
        create_scope("Locals", protocol::ScopePresentationHint::Locals,
                     create_variables_reference(context, variable_container_kind::locals, local_variables),
                     static_cast<int>(local_variables.size()), context.source);
    protocol::Scope registers_scope =
        create_scope("Registers", protocol::ScopePresentationHint::Registers,
                     create_variables_reference(context, variable_container_kind::registers, register_variables),
                     static_cast<int>(registers.size()), std::nullopt);

    // A scope with nothing to read (Locals in a frame without symbols, such as
    // KERNELBASE!RaiseException) gets variablesReference 0, and clients such as
    // nvim-dap-view request it anyway and show an error. Leave it out instead.
    protocol::ScopesResponse response;
    if (locals_scope.variables_reference != 0)
    {
        response.body.scopes.push_back(std::move(locals_scope));
    }
    if (registers_scope.variables_reference != 0)
    {
        response.body.scopes.push_back(std::move(registers_scope));
    }
    send_response(request.seq, request.command, std::move(response));
}
} // namespace dap_dbgeng::service
