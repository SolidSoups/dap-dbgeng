import os
p=os.path.expanduser('~/src/dap-dbgeng/src/debugger/debugger_session_memory_guard.cpp')
s=open(p,encoding='utf-8',newline='').read(); c='\r\n' in s; s=s.replace('\r\n','\n')
x='        std::uint64_t last_abort = 0;\n'
assert s.count(x)==1
s=s.replace(x,x+'''        std::thread([this]() { // TEST HAMMER, not for commit
            char every[16]{}, pid[16]{};
            GetEnvironmentVariableA("HAMMER_MS", every, 16);
            GetEnvironmentVariableA("HAMMER_PID", pid, 16);
            const int ms = std::atoi(every);
            HANDLE h = std::atoi(pid) != 0 ? ::OpenProcess(PROCESS_ALL_ACCESS, FALSE, std::atoi(pid)) : nullptr;
            int n = 0;
            while (ms != 0 && !memory_watchdog_stop_.load())
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                if (in_wait_for_event_.load())
                {
                    if (h != nullptr) { (void)::DebugBreakProcess(h); }
                    else { (void)control_->SetInterrupt(DEBUG_INTERRUPT_ACTIVE); }
                    if (++n % 100 == 0) { spdlog::info("hammer: {} break-ins", n); }
                }
            }
        }).detach();
''')
open(p,'w',encoding='utf-8',newline='').write(s.replace('\n','\r\n') if c else s)
