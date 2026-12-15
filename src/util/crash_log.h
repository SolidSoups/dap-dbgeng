// When the adapter itself crashes: a log line with the exception and the stack, and
// a small dump in %TEMP%. A dead adapter ends the program it was attached to, so one
// occurrence has to be enough to find the cause.

#pragma once

namespace dap_dbgeng::util
{
void install_crash_log();
} // namespace dap_dbgeng::util
