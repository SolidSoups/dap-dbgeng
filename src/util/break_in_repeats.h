#pragma once

#include <cstdint>
#include <map>
#include <utility>
#include <vector>

namespace dap_dbgeng::util
{
// Hits that come again and again while a break-in is on its way.
//
// To stop a running target the adapter has Windows start a thread in it. Until that thread has reached its int3, a
// thread the engine resumes from a breakpoint runs into the same int3 again, every time: one hit was printed up to
// 2,115 times, and a hit count of 60 was reached after 0 to 10 passes (2026-12-16). Nothing tells such a hit from a real
// one in a loop that leaves every register the same, so the first that looks alike is let through. A real loop never had
// time for two in one break-in (413 tried). Docs: docs/unreal/development.md.
class break_in_repeats
{
  public:
    struct hit
    {
        std::uint32_t thread = 0;
        std::uint32_t breakpoint = 0; // several can share an address, and the engine reports each
        std::uint64_t address = 0;
        std::vector<std::uint64_t> registers;
    };

    // break_in: which one is on its way, 0 for none. True: the same hit once more, don't count or report it.
    bool should_drop(const hit &now, std::uint64_t break_in)
    {
        state &s = threads_[now.thread];
        if (s.address != now.address || s.registers != now.registers)
        {
            s = state{now.address, now.registers, {}};
        }
        const auto [entry, first] = s.seen.try_emplace(now.breakpoint, count{break_in, 0});
        count &before = entry->second;
        if (first || break_in == 0)
        {
            before = count{break_in, 0};
            return false;
        }
        if (before.break_in != break_in)
        {
            before = count{break_in, 0};
        }
        if (++before.alike <= kLetThrough)
        {
            return false;
        }
        ++dropped_;
        return true;
    }

    // The user saw a stop of this thread, or moves it: its next hit is a new one.
    void forget(std::uint32_t thread)
    {
        threads_.erase(thread);
    }

    void forget_all()
    {
        threads_.clear();
    }

    int take_dropped()
    {
        return std::exchange(dropped_, 0);
    }

  private:
    static constexpr int kLetThrough = 1;
    struct count
    {
        std::uint64_t break_in = 0;
        int alike = 0; // hits like the one before, during this break-in
    };
    struct state
    {
        std::uint64_t address = 0;
        std::vector<std::uint64_t> registers;
        std::map<std::uint32_t, count> seen; // by breakpoint
    };
    std::map<std::uint32_t, state> threads_;
    int dropped_ = 0;
};
} // namespace dap_dbgeng::util
