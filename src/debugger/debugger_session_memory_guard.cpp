// Keeps the adapter's memory bounded on huge targets (Unreal editor: hundreds
// of modules, multi-gigabyte PDBs).
//
// 1. SYMOPT_NO_UNQUALIFIED_LOADS: a name that does not bind in the frame
//    searches only modules whose symbols are already loaded, instead of
//    loading every module's PDB. "Module!name" still works (it loads Module).
// 2. Soft limit (default 4096 MB, DAPDBGENG_MEMORY_SOFT_MB): a watchdog thread
//    samples private memory; above the limit it aborts the engine operation in
//    progress (a runaway symbol search or load). It fires again only after
//    another 256 MB of growth, so cheap requests keep working above the limit.
//    Symbols are never unloaded: on a live Unreal target, `.reload /u` cannot
//    be undone (modules come back with export symbols only, because Unreal
//    zeroes PE timestamps and the PDB no longer matches).
// 3. Hard limit (default 5120 MB, DAPDBGENG_MEMORY_CAP_MB): a job object on the
//    adapter process, set in main.cpp. Allocations past it fail.

#include "debugger/debugger_session.h"

#include "debugger/debugger_session_internal.h"

#include <psapi.h>

namespace dap_dbgeng::debugger
{
namespace
{
std::uint64_t env_megabytes(const char *name, std::uint64_t fallback)
{
    char *text = nullptr;
    std::size_t length = 0;
    if (_dupenv_s(&text, &length, name) != 0 || text == nullptr)
    {
        return fallback;
    }
    const std::uint64_t value = std::strtoull(text, nullptr, 10);
    std::free(text);
    return value > 0 ? value : fallback;
}

std::uint64_t private_bytes()
{
    PROCESS_MEMORY_COUNTERS_EX counters{};
    counters.cb = sizeof(counters);
    if (!::GetProcessMemoryInfo(::GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&counters),
                                sizeof(counters)))
    {
        return 0;
    }
    return counters.PrivateUsage;
}
} // namespace

std::uint64_t memory_hard_limit_bytes()
{
    return env_megabytes("DAPDBGENG_MEMORY_CAP_MB", 5120) * 1024 * 1024;
}

void debugger_session::start_memory_guard()
{
    (void)symbols_->AddSymbolOptions(SYMOPT_NO_UNQUALIFIED_LOADS);

    const std::uint64_t soft_limit = env_megabytes("DAPDBGENG_MEMORY_SOFT_MB", 4096) * 1024 * 1024;
    memory_watchdog_ = std::thread([this, soft_limit]() {
        std::uint64_t last_abort = 0;
        while (!memory_watchdog_stop_.load())
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            resend_lost_interrupt();
            const std::uint64_t used = private_bytes();
            if (used <= std::max(soft_limit, last_abort + (256ull << 20)))
            {
                continue;
            }
            // While the target runs, the dispatcher sits in WaitForEvent and
            // symbol memory does not grow; interrupting there would end the
            // wait. Only abort work done while stopped.
            const std::lock_guard<std::mutex> lock(engine_resume_gate_); // it can't start waiting meanwhile
            if (in_wait_for_event_.load())
            {
                continue;
            }
            last_abort = used;
            spdlog::warn("Adapter memory {:.2f} GB is over the soft limit {:.2f} GB; aborting the engine operation.",
                         static_cast<double>(used) / (1ull << 30), static_cast<double>(soft_limit) / (1ull << 30));
            (void)control_->SetInterrupt(DEBUG_INTERRUPT_EXIT);
        }
    });
}

void debugger_session::stop_memory_guard()
{
    memory_watchdog_stop_.store(true);
    if (memory_watchdog_.joinable())
    {
        memory_watchdog_.join();
    }
}

} // namespace dap_dbgeng::debugger
