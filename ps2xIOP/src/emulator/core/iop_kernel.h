#pragma once
#include <functional>

#include "iop_cpu.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>

namespace ps2x::iop::detail
{
    class IopMemory;

    enum class IopThreadState : uint8_t
    {
        Dormant,
        Ready,
        Running,
        Sleep,
        Delay,
        Semaphore,
        EventFlag,
        Mailbox,
        Suspended,
        Dead,
    };

    struct IopThread
    {
        int id = 0;
        IopThreadState state = IopThreadState::Dormant;
        IopCpuState cpu;
        uint32_t entry = 0;
        uint32_t stackBase = 0;
        uint32_t stackSize = 0;
        uint32_t priority = 0x40;
        uint32_t initialPriority = 0x40;
        uint32_t option = 0;
        uint32_t attr = 0;
        uint64_t wakeCycle = 0;
        int waitId = 0;
        uint32_t waitBits = 0;
        uint32_t waitMode = 0;
        uint32_t waitResultAddress = 0;
        bool midRun = false; // LOCAL PATCH: its last time slice ended while it was running (it did not block or yield)
        int wakeupCount = 0;
    };

    class IopKernel
    {
    public:
        explicit IopKernel(IopMemory &memory) noexcept;

        // LOCAL PATCH: code that waits on an event flag outside an IOP thread (an RPC server run inline, a module's
        // start routine) cannot block. Before giving up, the kernel calls this so the emulator can complete DMA
        // transfers that are in flight and run their interrupt handlers (libsd's VoiceTransStatus waits that way).
        void setWaitOutsideThreadHook(std::function<void()> hook) { m_waitOutsideThreadHook = std::move(hook); }

        void reset();

        [[nodiscard]] bool dispatchThreadImport(uint16_t ordinal, IopCpuState &cpu, uint64_t currentCycle);
        [[nodiscard]] bool dispatchSemaphoreImport(uint16_t ordinal, IopCpuState &cpu);
        [[nodiscard]] bool dispatchEventImport(uint16_t ordinal, IopCpuState &cpu);
        [[nodiscard]] bool dispatchMailboxImport(uint16_t ordinal, IopCpuState &cpu);

        [[nodiscard]] int createInternalEventFlag(uint32_t attr, uint32_t option, uint32_t bits);
        [[nodiscard]] bool setInternalEventFlag(int id, uint32_t bits);

        void sleepCurrent(IopCpuState &cpu);
        void delayCurrentUntil(uint64_t wakeCycle, IopCpuState &cpu);

        [[nodiscard]] IopThread *beginNextReady(uint64_t currentCycle);
        [[nodiscard]] uint64_t nextWakeCycle(uint64_t fallback) const;
        void endTimeslice(IopThread &thread, uint32_t returnSentinel);
        void cleanupDeadThreads();
        void terminateThreadsInRange(uint32_t base, uint32_t size);

        [[nodiscard]] size_t threadCount() const noexcept { return m_threads.size(); }

    private:
        std::function<void()> m_waitOutsideThreadHook;
        struct Semaphore
        {
            int id = 0;
            uint32_t attr = 0;
            uint32_t option = 0;
            int current = 0;
            int maximum = 1;
        };

        struct EventFlag
        {
            int id = 0;
            uint32_t bits = 0;
            uint32_t attr = 0;
            uint32_t option = 0;
        };

        struct Mailbox
        {
            int id = 0;
            uint32_t attr = 0;
            uint32_t option = 0;
            std::deque<uint32_t> messages; // guest addresses of iop_message_t
        };

        [[nodiscard]] bool referThreadStatus(int id, uint32_t outputAddress);
        void wakeOneSemaphore(int id);
        [[nodiscard]] static bool eventSatisfied(const EventFlag &event, uint32_t bits, uint32_t mode);
        void wakeEventWaiters(EventFlag &event);
        void enqueueMailboxMessage(Mailbox &mailbox, uint32_t message);

        IopMemory &m_memory;
        std::map<int, IopThread> m_threads;
        std::map<int, Semaphore> m_semaphores;
        std::map<int, EventFlag> m_eventFlags;
        std::map<int, Mailbox> m_mailboxes;
        uint32_t m_nextThreadId = 1;
        uint32_t m_nextSemaphoreId = 1;
        uint32_t m_nextEventFlagId = 1;
        uint32_t m_nextMailboxId = 1;
        IopThread *m_currentThread = nullptr;
        // LOCAL PATCH: the thread whose time slice ended while it could still run (it did not block or yield): it keeps
        // the CPU at the next slice unless a thread of higher priority is ready (-1: none).
        int m_continueThreadId = -1;

    public:
        // LOCAL PATCH: a thread was cut off by the end of a time slice in the middle of its work.
        [[nodiscard]] bool hasMidRunThread() const;
    };
}
