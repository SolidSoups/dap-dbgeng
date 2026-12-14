#include "dap/dap_server.h"

namespace dap_dbgeng
{
std::string frame_message(const nlohmann::json &message)
{
    // Engine text (output, symbol names, command results) can hold bytes that aren't UTF-8, and a strict dump
    // throws on them. This runs on the writer thread, which has no handler: the throw ended the adapter, and the
    // breakpoints it had written stayed in the target and crashed it at the next hit. Invalid bytes become U+FFFD
    const std::string body = message.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    return fmt::format("Content-Length: {}\r\n\r\n{}", body.size(), body);
}
} // namespace dap_dbgeng
