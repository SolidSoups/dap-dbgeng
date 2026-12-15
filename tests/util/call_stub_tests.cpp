#include "util/call_stub.h"

#include <gtest/gtest.h>

// Runs the real stub on a second thread of this process, with no debugger: what
// happens when the adapter leaves while a call is in flight. The thread must finish
// the call, put itself back and go on as if nothing happened.
namespace
{
namespace stub = dap_dbgeng::util::call_stub;

int add(int a, int b)
{
    return a + b;
}

double half(double value)
{
    return value / 2;
}

struct counts_destructor
{
    static inline std::atomic<int> count{0};
    ~counts_destructor()
    {
        ++count;
    }
};

int throws_cpp(int value)
{
    counts_destructor guard;
    if (value != 0)
    {
        throw value;
    }
    return value;
}

int writes_to(int *address)
{
    *address = 1;
    return 0;
}

int breaks()
{
    __debugbreak();
    return 0;
}

class CallStub : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        const HMODULE ntdll = ::GetModuleHandleA("ntdll.dll");
        const auto address_of = [&](const char *name) {
            return reinterpret_cast<std::uint64_t>(::GetProcAddress(ntdll, name));
        };
        page_ = static_cast<unsigned char *>(
            ::VirtualAlloc(nullptr, stub::page_size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        ASSERT_NE(page_, nullptr);
        const auto bytes = stub::build(address_of("__C_specific_handler"), address_of("NtContinue"));
        std::memcpy(page_, bytes.data(), bytes.size());
        ASSERT_TRUE(::RtlAddFunctionTable(reinterpret_cast<PRUNTIME_FUNCTION>(page_ + stub::runtime_function), 1,
                                          reinterpret_cast<DWORD64>(page_)));
        worker_ = std::thread([this] {
            volatile double in_register = 1.0;
            while (!stop_.load())
            {
                in_register = in_register * 1.0000001;
                turns_.fetch_add(1);
            }
            healthy_ = in_register >= 1.0;
        });
        while (turns_.load() == 0)
        {
            std::this_thread::yield();
        }
    }

    void TearDown() override
    {
        stop_ = true;
        worker_.join();
        EXPECT_TRUE(healthy_);
        ::RtlDeleteFunctionTable(reinterpret_cast<PRUNTIME_FUNCTION>(page_ + stub::runtime_function));
        ::VirtualFree(page_, 0, MEM_RELEASE);
    }

    std::uint64_t result(int index) const
    {
        std::uint64_t value = 0;
        std::memcpy(&value, page_ + stub::result_slots + index * 8, sizeof(value));
        return value;
    }

    void call(const void *function, std::uint64_t rcx, std::uint64_t rdx = 0, double xmm0 = 0)
    {
        const HANDLE thread = worker_.native_handle();
        ASSERT_NE(::SuspendThread(thread), static_cast<DWORD>(-1));
        alignas(64) CONTEXT saved{};
        saved.ContextFlags = CONTEXT_ALL;
        ASSERT_TRUE(::GetThreadContext(thread, &saved));
        std::memcpy(page_ + stub::context_area, &saved, sizeof(saved));
        std::memcpy(page_ + stub::function_slot, &function, sizeof(function));
        std::memset(page_ + stub::result_slots, 0, 24);
        const std::uint64_t frame = stub::machine_frame_address(saved.Rsp);
        const std::uint64_t machine_frame[5] = {saved.Rip, saved.SegCs, saved.EFlags, saved.Rsp, saved.SegSs};
        std::memcpy(reinterpret_cast<void *>(frame), machine_frame, sizeof(machine_frame));
        CONTEXT entry = saved;
        entry.Rip = reinterpret_cast<std::uint64_t>(page_);
        entry.Rsp = frame;
        entry.Rcx = rcx;
        entry.Rdx = rdx;
        std::memcpy(&entry.Xmm0.Low, &xmm0, sizeof(xmm0));
        ASSERT_TRUE(::SetThreadContext(thread, &entry));
        const long long before = turns_.load();
        ::ResumeThread(thread);
        for (int i = 0; i < 2000 && turns_.load() < before + 1000; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        EXPECT_GE(turns_.load(), before + 1000) << "the thread never came back";
    }

    unsigned char *page_ = nullptr;
    std::thread worker_;
    std::atomic<bool> stop_{false};
    std::atomic<long long> turns_{0};
    bool healthy_ = false;
};
} // namespace

TEST_F(CallStub, ReturnsAnInteger)
{
    call(reinterpret_cast<const void *>(&add), 40, 2);
    EXPECT_EQ(result(2), stub::state_returned);
    EXPECT_EQ(static_cast<int>(result(0)), 42);
}

TEST_F(CallStub, ReturnsADouble)
{
    call(reinterpret_cast<const void *>(&half), 0, 0, 5.0);
    double value = 0;
    const std::uint64_t bits = result(1);
    std::memcpy(&value, &bits, sizeof(value));
    EXPECT_EQ(result(2), stub::state_returned);
    EXPECT_EQ(value, 2.5);
}

TEST_F(CallStub, CatchesACppExceptionAndRunsDestructors)
{
    const int before = counts_destructor::count.load();
    call(reinterpret_cast<const void *>(&throws_cpp), 1);
    EXPECT_EQ(result(2), stub::state_threw);
    EXPECT_EQ(counts_destructor::count.load(), before + 1);
}

TEST_F(CallStub, CatchesAnAccessViolation)
{
    call(reinterpret_cast<const void *>(&writes_to), 0);
    EXPECT_EQ(result(2), stub::state_threw);
}

TEST_F(CallStub, CatchesADebugBreak)
{
    call(reinterpret_cast<const void *>(&breaks), 0);
    EXPECT_EQ(result(2), stub::state_threw);
}

// The debugger leaves between the stub's BeingDebugged check and its int3.
TEST_F(CallStub, SurvivesItsOwnInt3WithoutADebugger)
{
    page_[0x3E] = 0x90; // je -> nop nop: always run the int3
    page_[0x3F] = 0x90;
    call(reinterpret_cast<const void *>(&add), 1, 2);
    EXPECT_EQ(result(2), stub::state_returned);
    EXPECT_EQ(static_cast<int>(result(0)), 3);
}
