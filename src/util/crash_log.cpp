#include "util/crash_log.h"

namespace dap_dbgeng::util
{
namespace
{
std::atomic_flag g_reported = ATOMIC_FLAG_INIT;
wchar_t g_dump_path[MAX_PATH + 64];

// "dbgeng.dll+0x1234". No symbols and no allocation: the heap may be what broke.
void print_address(const char *label, std::uint64_t address)
{
    HMODULE module = nullptr;
    char path[MAX_PATH] = "?";
    if (::GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                             reinterpret_cast<const char *>(address), &module))
    {
        (void)::GetModuleFileNameA(module, path, MAX_PATH);
    }
    const char *name = std::strrchr(path, '\\');
    char line[MAX_PATH + 64];
    const int length =
        std::snprintf(line, sizeof(line), "[crash] %s %s+0x%llx\n", label, name != nullptr ? name + 1 : path,
                      static_cast<unsigned long long>(address - reinterpret_cast<std::uint64_t>(module)));
    DWORD written = 0;
    (void)::WriteFile(::GetStdHandle(STD_ERROR_HANDLE), line, static_cast<DWORD>((std::max)(length, 0)), &written, nullptr);
}

LONG WINAPI report(EXCEPTION_POINTERS *exception)
{
    if (g_reported.test_and_set())
    {
        ::Sleep(5000); // another thread is already writing
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const EXCEPTION_RECORD &record = *exception->ExceptionRecord;
    char label[96];
    std::snprintf(label, sizeof(label), "exception 0x%08lx thread 0x%lx data 0x%llx at", record.ExceptionCode,
                  ::GetCurrentThreadId(),
                  static_cast<unsigned long long>(record.NumberParameters > 1 ? record.ExceptionInformation[1] : 0));
    print_address(label, reinterpret_cast<std::uint64_t>(record.ExceptionAddress));
    const HANDLE file =
        ::CreateFileW(g_dump_path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE)
    {
        MINIDUMP_EXCEPTION_INFORMATION info{::GetCurrentThreadId(), exception, FALSE};
        (void)::MiniDumpWriteDump(::GetCurrentProcess(), ::GetCurrentProcessId(), file, MiniDumpWithIndirectlyReferencedMemory,
                                  &info, nullptr, nullptr);
        ::CloseHandle(file);
    }
    CONTEXT context = *exception->ContextRecord;
    for (int i = 0; i < 40 && context.Rip != 0; ++i)
    {
        print_address("  ", context.Rip);
        DWORD64 base = 0;
        if (RUNTIME_FUNCTION *function = ::RtlLookupFunctionEntry(context.Rip, &base, nullptr))
        {
            void *handler = nullptr;
            DWORD64 frame = 0;
            (void)::RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, context.Rip, function, &context, &handler, &frame, nullptr);
        }
        else
        {
            context.Rip = *reinterpret_cast<DWORD64 *>(context.Rsp);
            context.Rsp += 8;
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
} // namespace

void install_crash_log()
{
    const DWORD length = ::GetTempPathW(MAX_PATH, g_dump_path);
    (void)_snwprintf_s(g_dump_path + length, 64, _TRUNCATE, L"dap-dbgeng-%lu.dmp", ::GetCurrentProcessId());
    (void)::SetUnhandledExceptionFilter(report);
}
} // namespace dap_dbgeng::util
