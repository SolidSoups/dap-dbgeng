// Tries ways to keep a step alive across breakpoint hits that don't stop, straight on dbgeng (no adapter).
// usage: stepprobe <pid> <engine|naive|anchor|switch> <over|in|out|recurse> <none|other|inside> <steps> [ms between]
// engine: what the adapter does today, "g" after the hit. naive: switch back to the stepping thread and step again.
// anchor: a one-shot breakpoint for that thread where the step can be picked up, then the step again.
#include <windows.h>
#include <dbgeng.h>
#include <stdio.h>
#include <stdlib.h>
#include <map>
#include <string>
#pragma comment(lib, "dbgeng.lib")
#pragma comment(lib, "ole32.lib")

static IDebugClient *client;
static IDebugControl4 *control;
static IDebugSymbols3 *symbols;
static IDebugSystemObjects *objects;
static IDebugRegisters *registers;
static IDebugDataSpaces *memory;
static bool verbose;

enum
{
    START = 0,
    SILENT = 1,
    ANCHOR = 2
};
static ULONG ids[3] = {DEBUG_ANY_ID, DEBUG_ANY_ID, DEBUG_ANY_ID};
static bool hit[3];
static ULONG64 start_address, silent_address;
static bool repeated_now, note_cycles_wanted;
static long queued, repeats, last_count = -1;
static ULONG64 counter_address;
static long stray, silent_hits, replans, anchors, wrong_frame, doubles;

struct callbacks : DebugBaseEventCallbacks
{
    STDMETHOD_(ULONG, AddRef)() { return 1; }
    STDMETHOD_(ULONG, Release)() { return 1; }
    STDMETHOD(GetInterestMask)(PULONG mask)
    {
        *mask = DEBUG_EVENT_BREAKPOINT | DEBUG_EVENT_EXCEPTION;
        return S_OK;
    }
    STDMETHOD(Breakpoint)(PDEBUG_BREAKPOINT bp)
    {
        ULONG id = 0;
        bp->GetId(&id);
        for (int i = 0; i < 3; ++i)
            if (ids[i] == id)
                hit[i] = true;
        if (hit[1] && counter_address)
        {
            // With one noise thread the program counts on between two real hits of its line.
            long count = 0;
            memory->ReadVirtual(counter_address, &count, 4, nullptr);
            repeats += count == last_count;
            repeated_now = count == last_count;
            note_cycles_wanted = true;
            last_count = count;
        }
        return DEBUG_STATUS_BREAK;
    }
    STDMETHOD(Exception)(PEXCEPTION_RECORD64 e, ULONG)
    {
        if (e->ExceptionCode == 0x80000003)
        {
            ++stray;
            if (verbose)
                printf("      int3 at %llx\n", e->ExceptionAddress);
            return DEBUG_STATUS_GO_HANDLED;
        }
        return DEBUG_STATUS_NO_CHANGE;
    }
} events;

static void run(const char *command)
{
    const HRESULT hr = control->Execute(DEBUG_OUTCTL_IGNORE, command, DEBUG_EXECUTE_NOT_LOGGED);
    if (FAILED(hr))
        printf("      '%s' failed %lx\n", command, hr);
}

static ULONG current()
{
    ULONG id = 0;
    objects->GetCurrentThreadId(&id);
    return id;
}

static ULONG64 rip()
{
    ULONG64 v = 0;
    registers->GetInstructionOffset(&v);
    return v;
}

static ULONG64 rsp()
{
    ULONG64 v = 0;
    registers->GetStackOffset(&v);
    return v;
}

static ULONG line_at(ULONG64 address)
{
    ULONG line = 0;
    symbols->GetLineByOffset(address, &line, nullptr, 0, nullptr, nullptr);
    return line;
}

static ULONG64 address_of(ULONG line)
{
    ULONG64 address = 0;
    if (FAILED(symbols->GetOffsetByLine(line, "steps.cpp", &address)))
        printf("no line %lu\n", line);
    return address;
}

static ULONG add_breakpoint(ULONG64 address, ULONG thread = DEBUG_ANY_ID)
{
    IDebugBreakpoint *bp = nullptr;
    ULONG id = DEBUG_ANY_ID;
    control->AddBreakpoint(DEBUG_BREAKPOINT_CODE, DEBUG_ANY_ID, &bp);
    bp->SetOffset(address);
    if (thread != DEBUG_ANY_ID)
        bp->SetMatchThreadId(thread);
    bp->AddFlags(DEBUG_BREAKPOINT_ENABLED);
    bp->GetId(&id);
    return id;
}

static void remove_anchor()
{
    IDebugBreakpoint *bp = nullptr;
    if (ids[ANCHOR] != DEBUG_ANY_ID && SUCCEEDED(control->GetBreakpointById(ids[ANCHOR], &bp)))
        control->RemoveBreakpoint(bp);
    ids[ANCHOR] = DEBUG_ANY_ID;
}

static long read_long(const char *name)
{
    ULONG64 address = 0;
    long value = 0;
    symbols->GetOffsetByName(name, &address);
    memory->ReadVirtual(address, &value, 4, nullptr);
    return value;
}

static void note_cycles(bool repeated);
static void study();

// Waits for one stop; what it was is in hit[].
static bool wait(ULONG timeout = 5000)
{
    hit[0] = hit[1] = hit[2] = false;
    const HRESULT hr = control->WaitForEvent(0, timeout);
    if (hr != S_OK)
    {
        printf("      wait %lx\n", hr);
        return false;
    }
    if (note_cycles_wanted)
        note_cycles(repeated_now);
    note_cycles_wanted = false;
    if (getenv("STUDY"))
        study();
    return true;
}

// For `recurse`: the start breakpoint as if it had the condition Level == 3.
static bool is_outermost()
{
    DEBUG_STACK_FRAME f[2] = {};
    char name[256] = "";
    control->GetStackTrace(0, 0, 0, f, 2, nullptr);
    symbols->GetNameByOffset(f[1].InstructionOffset, name, sizeof(name), nullptr, nullptr);
    return strstr(name, "Walk") != nullptr;
}

// How a repeated hit differs from a real one: processor cycles since the thread's last hit.
static std::map<ULONG, ULONG64> cycles;
static std::map<ULONG, std::string> last_registers;
static long same_registers[2];
static ULONG64 most_repeat, least_real = ~0ull;

static void note_cycles(bool repeated)
{
    ULONG64 handle = 0, now = 0;
    ULONG id = 0;
    objects->GetCurrentThreadSystemId(&id);
    objects->GetCurrentThreadHandle(&handle);
    if (!QueryThreadCycleTime(reinterpret_cast<HANDLE>(handle), &now))
        return;
    std::string all;
    for (const char *name : {"rax", "rbx", "rcx", "rdx", "rsi", "rdi", "rbp", "rsp", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15", "efl"})
    {
        ULONG index = 0;
        DEBUG_VALUE v = {};
        registers->GetIndexByName(name, &index);
        registers->GetValue(index, &v);
        all += std::to_string(v.I64) + " ";
    }
    same_registers[repeated] += last_registers[id] == all;
    last_registers[id] = all;
    if (cycles.count(id))
    {
        const ULONG64 used = now - cycles[id];
        if (repeated && used > most_repeat)
            most_repeat = used;
        if (!repeated && used < least_real)
            least_real = used;
    }
    cycles[id] = now;
}

// What tells a hit that is reported twice from a real one. A hit counts as repeated here when the thread has the very
// registers of its last hit: in steps.exe every real hit has another Count in them.
struct last_hit
{
    ULONG64 address, stack;
    std::string registers;
    bool standing = false; // at the last stop the thread was still on the breakpoint it had reported
};
static std::map<ULONG, last_hit> hits_of;
static ULONG last_event_thread = DEBUG_ANY_ID;
static std::map<std::string, int> tally;

static std::string all_registers()
{
    std::string all;
    for (const char *name : {"rax", "rbx", "rcx", "rdx", "rsi", "rdi", "rbp", "rsp", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15", "rip"})
    {
        ULONG index = 0;
        DEBUG_VALUE v = {};
        registers->GetIndexByName(name, &index);
        registers->GetValue(index, &v);
        all += std::to_string(v.I64) + " ";
    }
    return all;
}

static void study()
{
    const ULONG event = current();
    if (hit[START] || hit[SILENT])
    {
        const std::string now = all_registers();
        const auto found = hits_of.find(event);
        if (found != hits_of.end() && found->second.address == rip())
        {
            bool others = false;
            for (const auto &[id, h] : hits_of)
                others = others || (id != event && h.standing);
            std::string key = found->second.registers == now ? "REPEAT" : "real  ";
            key += found->second.standing ? " stood on it" : " had left it";
            key += last_event_thread == event ? ", own event before" : ", other's event before";
            key += others ? ", another stood" : ", no other stood";
            tally[key]++;
        }
        hits_of[event] = {rip(), rsp(), now, false};
    }
    for (auto &[id, h] : hits_of)
    {
        objects->SetCurrentThreadId(id);
        h.standing = rip() == h.address && rsp() == h.stack;
    }
    objects->SetCurrentThreadId(event);
    last_event_thread = event;
}

struct step
{
    ULONG thread;
    ULONG64 frame; // the stack pointer its caller has after the return: the same for the whole life of the frame
    ULONG line;
    ULONG64 address, stack;
    const char *command;
    bool out;
    ULONG64 return_address;
    // the anchor
    ULONG64 least_stack;
    bool done_there; // the step ends at the anchor, else it is issued again
    bool unmoved;            // caught before its first instruction: the start breakpoint is reported once more
    bool at_user_breakpoint; // the thread stands on a breakpoint that is there anyway: that one brings it back
};

static ULONG walk(DEBUG_STACK_FRAME *frames, ULONG count)
{
    ULONG filled = 0;
    control->GetStackTrace(0, 0, 0, frames, count, &filled);
    return filled;
}

static step begin(const char *command, bool out)
{
    DEBUG_STACK_FRAME f[3] = {};
    walk(f, 3);
    return {current(), f[1].StackOffset, line_at(rip()), rip(), rsp(), command, out, f[0].ReturnOffset, 0, false, true, false};
}

// True if `address` starts an instruction, counted from the start of its function.
static bool is_instruction(ULONG64 address)
{
    ULONG64 into = 0;
    char text[256];
    if (FAILED(symbols->GetNameByOffset(address, text, sizeof(text), nullptr, &into)))
        return true;
    ULONG64 at = address - into;
    while (at < address)
        if (FAILED(control->Disassemble(at, 0, text, sizeof(text), nullptr, &at)))
            return true;
    return at == address;
}

// The thread was caught somewhere in its step. Puts a breakpoint for it where the step goes on.
static void plan(step &s)
{
    ++replans;
    objects->SetCurrentThreadId(s.thread);
    ULONG64 here = rip();
    if (!is_instruction(here) && is_instruction(here - 1))
    {
        // It has run into an int3 whose event is still queued: the instruction pointer is one past it, inside the
        // instruction. The event sets it back.
        ++queued;
        --here;
    }
    DEBUG_STACK_FRAME f[128] = {};
    ULONG n = 0;
    control->GetStackTrace(0, 0, here, f, 128, &n);
    int at = -1;
    for (ULONG i = 0; i + 1 < n && at < 0; ++i)
        if (f[i + 1].StackOffset == s.frame)
            at = static_cast<int>(i);
    ULONG64 where = here;
    s.least_stack = rsp();
    s.unmoved = here == s.address && s.stack == rsp();
    if (at < 0)
        s.done_there = true; // its function has returned
    else if (s.out)
    {
        where = s.return_address;
        s.least_stack = s.frame;
        s.done_there = true;
    }
    else if (at == 0)
        s.done_there = line_at(here) != s.line;
    else
    {
        ULONG64 into = 1;
        char name[256];
        const bool entered = s.command[0] == 't' && line_at(here) != 0 &&
                             SUCCEEDED(symbols->GetNameByOffset(here, name, sizeof(name), nullptr, &into)) && into == 0;
        s.done_there = entered;
        if (!entered)
        {
            where = f[at - 1].ReturnOffset;
            s.least_stack = f[at].StackOffset;
        }
    }
    if (verbose)
        printf("      plan: frame %d, line %lu, anchor line %lu, done there %d\n", at, line_at(here), line_at(where), s.done_there);
    // A second breakpoint under a thread that already stands on one corrupted it (2026-12-16).
    s.at_user_breakpoint = where == here && (where == start_address || where == silent_address);
    if (!s.at_user_breakpoint)
        ids[ANCHOR] = add_breakpoint(where, s.thread);
}

int main(int argc, char **argv)
{
    const std::string mode = argv[2], kind = argv[3], where = argv[4];
    const int steps = atoi(argv[5]);
    const int gap = argc > 6 ? atoi(argv[6]) : 100;
    verbose = getenv("VERBOSE") != nullptr;
    DebugCreate(__uuidof(IDebugClient), (void **)&client);
    client->QueryInterface(__uuidof(IDebugControl4), (void **)&control);
    client->QueryInterface(__uuidof(IDebugSymbols3), (void **)&symbols);
    client->QueryInterface(__uuidof(IDebugSystemObjects), (void **)&objects);
    client->QueryInterface(__uuidof(IDebugRegisters), (void **)&registers);
    client->QueryInterface(__uuidof(IDebugDataSpaces), (void **)&memory);
    client->SetEventCallbacks(&events);
    if (FAILED(client->AttachProcess(0, atoi(argv[1]), DEBUG_ATTACH_DEFAULT)))
        return printf("attach failed\n"), 1;
    control->AddEngineOptions(DEBUG_ENGOPT_INITIAL_BREAK);
    wait();
    client->AddProcessOptions(DEBUG_PROCESS_DETACH_ON_EXIT);
    run("sxd bpe");
    run(".lines -e");
    run("l+t");
    run(".reload /f steps.exe");

    std::map<std::string, ULONG> lines;
    if (FILE *f = fopen("steps.cpp", "r"))
    {
        char text[512];
        for (ULONG n = 1; fgets(text, sizeof(text), f); ++n)
            if (const char *mark = strstr(text, "// "))
                lines[std::string(mark + 3, strcspn(mark + 3, "\r\n"))] = n;
        fclose(f);
    }
    const bool out = kind == "out", recurse = kind == "recurse";
    const ULONG start_line = lines[out ? "INNER LINE" : recurse ? "RECURSE CALL" : "STEP LINE"];
    const ULONG want = out ? start_line : lines[recurse ? "RECURSE AFTER" : "AFTER LINE"];
    start_address = address_of(start_line);
    ids[START] = add_breakpoint(start_address);
    if (where != "none")
    {
        silent_address = address_of(lines[where == "other" ? "NOISE LINE" : "DEEP LINE"]);
        ids[SILENT] = add_breakpoint(silent_address);
    }
    const char *command = kind == "in" ? "t" : out ? "gu" : "p";
    const char *counter = where == "inside" ? "steps!g_deep" : "steps!g_noise";
    const long counted_before = read_long(counter);
    symbols->GetOffsetByName(counter, &counter_address);
    std::map<std::string, int> table;
    double slowest = 0;
    run("g");
    bool at_start = false;
    for (int i = 0; i < steps; ++i)
    {
        while (!at_start)
        {
            if (!wait())
                return printf("never at the start\n"), client->DetachProcesses(), 1;
            if (hit[START] && (!recurse || is_outermost()))
                break;
            silent_hits += hit[SILENT];
            run("g");
        }
        at_start = false;
        Sleep(gap);
        if (mode == "switch")
        {
            // What a user does who picks another thread in the Threads panel and steps it, here one with a queued int3.
            const ULONG stopped = current();
            ULONG count = 0;
            objects->GetNumberThreads(&count);
            for (ULONG t = 0; t < count; ++t)
            {
                ULONG id = 0;
                objects->GetThreadIdsByIndex(t, 1, &id, nullptr);
                objects->SetCurrentThreadId(id);
                ULONG64 into = 0;
                char name[256] = "";
                symbols->GetNameByOffset(rip(), name, sizeof(name), nullptr, &into);
                if (id != stopped && strstr(name, "steps!Noise") && !is_instruction(rip()))
                {
                    ++queued;
                    const ULONG64 before = rip();
                    run(command);
                    wait();
                    if (verbose)
                        printf("      stepped thread %lu from %llx (line %lu), now %llx (line %lu) on thread %lu\n", id, before, line_at(before), rip(), line_at(rip()), current());
                    break;
                }
            }
            table[queued ? "found" : "none yet"]++;
            run("g");
            continue;
        }
        step s = begin(command, out);
        run(command);
        LARGE_INTEGER t0, t1, f;
        QueryPerformanceCounter(&t0);
        std::string result;
        while (result.empty())
        {
            if (!wait())
            {
                result = "hang";
                break;
            }
            const bool mine = current() == s.thread;
            if (hit[START] && recurse && !is_outermost())
            {
                hit[START] = false;
                hit[SILENT] = true;
            }
            else if (hit[SILENT])
                ++silent_hits;
            if (hit[ANCHOR] && mine)
            {
                if (rsp() < s.least_stack)
                {
                    ++wrong_frame; // a deeper level of a recursive function
                    run("g");
                    continue;
                }
                ++anchors;
                remove_anchor();
                if (s.done_there)
                {
                    result = "end";
                    break;
                }
                if (line_at(rip()) != s.line)
                {
                    result = "end";
                    break;
                }
                s.address = rip();
                s.stack = rsp();
                s.unmoved = true;
                run(s.command);
                continue;
            }
            if (hit[START])
            {
                if (mode == "anchor" && mine && s.unmoved && rip() == s.address && rsp() == s.stack)
                {
                    ++doubles; // the engine reported the breakpoint the step starts from once more
                    if (ids[ANCHOR] != DEBUG_ANY_ID)
                    {
                        run("g"); // step out: the anchor is at the return address already
                        continue;
                    }
                    s.at_user_breakpoint = false;
                    run(s.command);
                    continue;
                }
                result = "lost";
                break;
            }
            if (hit[SILENT])
            {
                if (mode == "naive")
                {
                    objects->SetCurrentThreadId(s.thread);
                    run(s.command);
                }
                else if (mode == "anchor" && ids[ANCHOR] == DEBUG_ANY_ID && !s.at_user_breakpoint)
                {
                    const ULONG event = current();
                    plan(s);
                    objects->SetCurrentThreadId(event);
                    run("g");
                }
                else
                    run("g");
                continue;
            }
            result = "end"; // nothing hit: the engine finished its step
        }
        QueryPerformanceCounter(&t1);
        QueryPerformanceFrequency(&f);
        const double ms = (t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart;
        remove_anchor();
        if (result == "hang")
        {
            table[result]++;
            break;
        }
        if (result == "end")
        {
            DEBUG_STACK_FRAME w[3] = {};
            walk(w, 3);
            const ULONG line = line_at(rip());
            bool good = current() == s.thread;
            if (out)
                good = good && rsp() == s.frame && rip() == s.return_address;
            else if (kind == "in")
                good = good && (line == lines["INNER LINE"] || line + 1 == lines["INNER LINE"]);
            else
                good = good && line == want && w[1].StackOffset == s.frame;
            result = good ? "ok" : "wrong: line " + std::to_string(line) + (current() == s.thread ? "" : " other thread");
        }
        table[result]++;
        slowest = ms > slowest ? ms : slowest;
        if (result == "lost")
        {
            at_start = true; // it stands at the start line again
            continue;
        }
        run("g");
    }
    // Stop, compare the silent hits with what the program counted.
    run("bc *");
    const long counted = read_long(counter) - counted_before;
    printf("%-7s %-7s %-6s", mode.c_str(), kind.c_str(), where.c_str());
    for (const auto &[name, count] : table)
        printf("  %s: %d", name.c_str(), count);
    printf("  | hits %ld, program ran the line %ld times, replans %ld, anchors %ld, other level %ld, double starts %ld, stray int3 %ld, queued int3 %ld, same hit twice %ld (most cycles %llu, least of a real hit %llu; same registers: %ld of the repeats, %ld of the others), slowest %.0f ms\n",
           silent_hits, counted, replans, anchors, wrong_frame, doubles, stray, queued, repeats, most_repeat, least_real, same_registers[1], same_registers[0], slowest);
    for (const auto &[key, count] : tally)
        printf("      %-70s %d\n", key.c_str(), count);
    for (int i = 0; i < 20; ++i) // as the adapter: let queued hits out before the detach
    {
        run("g");
        if (control->WaitForEvent(0, 200) == S_FALSE)
            break;
    }
    client->DetachProcesses();
    return 0;
}
