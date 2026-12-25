#pragma once

#include <cstdint>
#include <memory>
#include <vector>

namespace n64_rt {

class RuntimeEnvironment;
struct CpuContext;

struct ManagedThread {
    uint32_t os_thread_vaddr = 0;
    uint32_t entry_vaddr = 0;
    uint32_t arg_a0 = 0;
    uint32_t stack_top = 0;
    int32_t priority = 0;
    bool started = false;
    bool finished = false;
    uint32_t wait_mq = 0;
    std::vector<uint32_t> wait_call_stack;
    bool ran_cycle = false;
    bool ran_this_tick = false;
    void* fiber = nullptr;
    RuntimeEnvironment* rt = nullptr;
    int saved_call_depth = 0;
    bool saved_mainproc_loop = false;
};

class OsScheduler {
public:
    ~OsScheduler();

    void ensure_scheduler_fiber();
    void register_thread(uint32_t thread_vaddr, uint32_t entry_vaddr, uint32_t arg_a0, uint32_t stack_top, int32_t prio);
    void start_thread(uint32_t thread_vaddr);
    void set_thread_priority(uint32_t thread_vaddr, int32_t prio);
    void block_current(uint32_t mq);
    void yield_current();
    void set_event_mesg(uint32_t event_id, uint32_t mq_vaddr, uint32_t msg);

    // Dispatches highest-priority runnable fibers until all threads are waiting on events/queues
    void dispatch_next(RuntimeEnvironment& rt, CpuContext& ctx);

    ManagedThread* active_thread_ = nullptr;

    [[nodiscard]] std::vector<ManagedThread> threads() const;

private:
    static void __stdcall fiber_entry(void* param);

    std::vector<std::unique_ptr<ManagedThread>> threads_;
    void* scheduler_fiber_ = nullptr;
    bool owns_scheduler_fiber_ = false;
    uint32_t vi_mq_vaddr_ = 0;
    uint32_t vi_msg_ = 0;
    uint32_t pi_mq_vaddr_ = 0;
    uint32_t pi_msg_ = 0;
};

} // namespace n64_rt
