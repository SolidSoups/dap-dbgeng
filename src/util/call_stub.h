// The machine code a stopped thread runs to call a function for the debugger.
// Its page holds, from offset 0:
//
//   sub rsp, 28h              entered with a machine frame (rip, cs, eflags, rsp,
//   call [fn]                 ss of the stopped thread) on top of the stack, so a
//   rax, xmm0 -> slots        debugger can unwind through it to the real callers
//   state = returned
//   threw: state = threw      an exception nobody caught inside the call ends here
//   if PEB.BeingDebugged int3 the adapter sees this and restores the thread
//   NtContinue(saved)         no debugger (any more): the thread restores itself
//
// The call and the int3 each sit in a __try/__except(1) (ntdll's
// __C_specific_handler), so nothing unwinds into the stopped frames and the int3
// is harmless if the debugger leaves just before it.

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace dap_dbgeng::util::call_stub
{
constexpr std::size_t page_size = 0x4000;
constexpr std::size_t code_end = 0x51;
constexpr std::size_t int3_offset = 0x40;
constexpr std::size_t context_operand = 0x44; // rel32 of `lea rcx,[saved context]`
constexpr std::size_t context_operand_end = 0x48;
constexpr std::size_t unwind_info = 0x200;
constexpr std::size_t runtime_function = 0x240;
constexpr std::size_t handler_thunk = 0x260;
constexpr std::size_t function_slot = 0x300;
constexpr std::size_t result_slots = 0x308; // rax, xmm0 low half, state
constexpr std::size_t continue_slot = 0x320;
constexpr std::size_t context_area = 0x400; // 64-byte aligned copy of the saved context

constexpr std::uint64_t state_returned = 1;
constexpr std::uint64_t state_threw = 2;

// The page up to context_area. The addresses are those in the target; ntdll is
// at the same address in every process.
inline std::vector<unsigned char> build(std::uint64_t c_specific_handler, std::uint64_t nt_continue)
{
    std::vector<unsigned char> p(context_area, 0xCC);
    const auto u32 = [&p](std::size_t at, std::uint32_t v) { std::memcpy(&p[at], &v, sizeof(v)); };
    const auto u64 = [&p](std::size_t at, std::uint64_t v) { std::memcpy(&p[at], &v, sizeof(v)); };
    // rip-relative operand at `at` of an instruction that ends at `end`
    const auto rel = [&u32](std::size_t at, std::size_t end, std::size_t target) {
        u32(at, static_cast<std::uint32_t>(target - end));
    };
    const unsigned char code[code_end] = {
        0x48, 0x83, 0xEC, 0x28,                      // 00 sub rsp,28h
        0xFF, 0x15, 0, 0, 0, 0,                      // 04 call [function_slot]
        0x90,                                        // 0a nop (return address inside the scope)
        0x48, 0x89, 0x05, 0, 0, 0, 0,                // 0b mov [rax slot],rax
        0xF2, 0x0F, 0x11, 0x05, 0, 0, 0, 0,          // 12 movsd [xmm0 slot],xmm0
        0xC7, 0x05, 0, 0, 0, 0, 1, 0, 0, 0,          // 1a mov [state],returned
        0xEB, 0x0A,                                  // 24 jmp 30
        0xC7, 0x05, 0, 0, 0, 0, 2, 0, 0, 0,          // 26 mov [state],threw
        0x65, 0x4C, 0x8B, 0x14, 0x25, 0x60, 0, 0, 0, // 30 mov r10,gs:[60h]
        0x41, 0x80, 0x7A, 0x02, 0,                   // 39 cmp byte [r10+2],0
        0x74, 0x01,                                  // 3e je 41
        0xCC,                                        // 40 int3
        0x48, 0x8D, 0x0D, 0, 0, 0, 0,                // 41 lea rcx,[saved context]
        0x33, 0xD2,                                  // 48 xor edx,edx
        0xFF, 0x15, 0, 0, 0, 0,                      // 4a call [continue_slot]
        0xCC,                                        // 50
    };
    std::memcpy(p.data(), code, sizeof(code));
    rel(0x06, 0x0A, function_slot);
    rel(0x0E, 0x12, result_slots);
    rel(0x16, 0x1A, result_slots + 8);
    rel(0x1C, 0x24, result_slots + 16);
    rel(0x28, 0x30, result_slots + 16);
    rel(context_operand, context_operand_end, context_area);
    rel(0x4C, 0x50, continue_slot);

    // UNWIND_INFO: version 1, exception + unwind handler, prolog 4 bytes, 2 codes:
    // at 4 "alloc 28h", at 0 "machine frame without error code".
    const unsigned char unwind[8] = {0x19, 0x04, 0x02, 0x00, 0x04, 0x42, 0x00, 0x0A};
    std::memcpy(&p[unwind_info], unwind, sizeof(unwind));
    u32(unwind_info + 8, static_cast<std::uint32_t>(handler_thunk));
    u32(unwind_info + 12, 2); // scope count; each: begin, end, filter (1 = always handle), target
    const std::uint32_t scopes[8] = {0x04, 0x0B, 1, 0x26, 0x40, 0x41, 1, 0x41};
    std::memcpy(&p[unwind_info + 16], scopes, sizeof(scopes));
    u32(runtime_function, 0);
    u32(runtime_function + 4, static_cast<std::uint32_t>(code_end));
    u32(runtime_function + 8, static_cast<std::uint32_t>(unwind_info));
    p[handler_thunk] = 0xFF; // jmp [rip+0]
    p[handler_thunk + 1] = 0x25;
    u32(handler_thunk + 2, 0);
    u64(handler_thunk + 6, c_specific_handler);

    std::memset(&p[function_slot], 0, context_area - function_slot);
    u64(continue_slot, nt_continue);
    return p;
}

// Where the stub's machine frame goes: below the stopped thread's stack, 8 mod
// 16 so that the function is entered with the alignment the x64 ABI wants.
constexpr std::uint64_t machine_frame_address(std::uint64_t rsp)
{
    return ((rsp - 256 - 40) & ~0xFull) - 8;
}
} // namespace dap_dbgeng::util::call_stub
