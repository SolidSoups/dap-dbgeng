"""Patches a TEST-ONLY thread into the adapter that breaks in every HAMMER_MS ms, from 1.5 s after the attach. Never commit the
result: git checkout src/debugger/debugger_session_memory_guard.cpp after the build. HAMMER_HOW=engine uses SetInterrupt (the old
way, races), anything else the adapter's own interrupt()."""
import os
p = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "src", "debugger", "debugger_session_memory_guard.cpp")
s = open(p, encoding="utf-8", newline="").read()
crlf = "\r\n" in s
s = s.replace("\r\n", "\n")
x = "        std::uint64_t last_abort = 0;\n"
assert s.count(x) == 1
s = s.replace(x, x + """        std::thread([this]() { // TEST HAMMER, not for commit
            char every[16]{}, how[16]{};
            GetEnvironmentVariableA("HAMMER_MS", every, 16);
            GetEnvironmentVariableA("HAMMER_HOW", how, 16);
            const int ms = std::atoi(every);
            int n = 0;
            while (ms != 0 && target_process_.load() == nullptr) { std::this_thread::sleep_for(std::chrono::milliseconds(50)); }
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
            while (ms != 0 && !memory_watchdog_stop_.load())
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                if (!in_wait_for_event_.load()) { continue; }
                try
                {
                    if (how[0] == 'e') { (void)control_->SetInterrupt(DEBUG_INTERRUPT_ACTIVE); }
                    else { interrupt(); }
                    if (++n % 100 == 0) { spdlog::info("hammer: {} break-ins", n); }
                }
                catch (const std::exception &x) { spdlog::warn("hammer: {}", x.what()); }
            }
        }).detach();
""")
open(p, "w", encoding="utf-8", newline="").write(s.replace("\n", "\r\n") if crlf else s)
