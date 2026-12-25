#include "n64_runtime/os_scheduler.hpp"
#include "n64_runtime/runtime_core.hpp"
#include <format>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifdef _WIN32
#include <windows.h>
#else
#define _byteswap_ulong __builtin_bswap32
#endif

namespace n64_rt {

OsScheduler::~OsScheduler() {
    for (auto& t : threads_) {
        if (t && t->fiber) {
            DeleteFiber(t->fiber);
            t->fiber = nullptr;
        }
    }
}

void OsScheduler::ensure_scheduler_fiber() {
    if (scheduler_fiber_) return;
    if (IsThreadAFiber()) {
        scheduler_fiber_ = GetCurrentFiber();
        owns_scheduler_fiber_ = false;
    } else {
        scheduler_fiber_ = ConvertThreadToFiber(nullptr);
        owns_scheduler_fiber_ = true;
    }
}

void OsScheduler::register_thread(uint32_t thread_vaddr, uint32_t entry_vaddr, uint32_t arg_a0, uint32_t stack_top, int32_t prio) {
    for (auto& t : threads_) {
        if (t->os_thread_vaddr == thread_vaddr) {
            if (t->fiber) {
                DeleteFiber(t->fiber);
                t->fiber = nullptr;
            }
            t->entry_vaddr = entry_vaddr;
            t->arg_a0 = arg_a0;
            t->stack_top = stack_top;
            t->priority = prio;
            t->started = false;
            t->finished = false;
            t->wait_mq = 0;
            t->saved_call_depth = 0;
            t->saved_mainproc_loop = false;
            return;
        }
    }
    auto mt = std::make_unique<ManagedThread>();
    mt->os_thread_vaddr = thread_vaddr;
    mt->entry_vaddr = entry_vaddr;
    mt->arg_a0 = arg_a0;
    mt->stack_top = stack_top;
    mt->priority = prio;
    threads_.push_back(std::move(mt));
}

void OsScheduler::start_thread(uint32_t thread_vaddr) {
    for (auto& t : threads_) {
        if (t->os_thread_vaddr == thread_vaddr) {
            t->started = true;
        }
    }
}

void OsScheduler::set_thread_priority(uint32_t thread_vaddr, int32_t prio) {
    if (thread_vaddr == 0) {
        if (active_thread_) active_thread_->priority = prio;
        return;
    }
    for (auto& t : threads_) {
        if (t->os_thread_vaddr == thread_vaddr) {
            t->priority = prio;
            return;
        }
    }
}

void OsScheduler::set_event_mesg(uint32_t event_id, uint32_t mq_vaddr, uint32_t msg) {
    if (event_id == 10 || event_id == 7) { vi_mq_vaddr_ = mq_vaddr; vi_msg_ = msg; }
    else if (event_id == 8) { pi_mq_vaddr_ = mq_vaddr; pi_msg_ = msg; }
}

void OsScheduler::block_current(uint32_t mq) {
    if (!active_thread_ || !scheduler_fiber_) return;
    static int blk_logs = 0;
    if (++blk_logs <= 200) { if (active_thread_->rt) active_thread_->rt->log_trace(std::format("[SCHED_BLOCK] th={:#010x} mq={:#010x}", active_thread_->os_thread_vaddr, mq)); }
    active_thread_->wait_mq = mq;
    if (active_thread_->rt) {
        const auto& cs = active_thread_->rt->call_stack_;
        const size_t n = cs.size() < 16 ? cs.size() : 16;
        active_thread_->wait_call_stack.assign(cs.end() - static_cast<std::ptrdiff_t>(n), cs.end());
    }
    SwitchToFiber(scheduler_fiber_);
}

void OsScheduler::yield_current() {
    if (!active_thread_ || !scheduler_fiber_) return;
    static int yld_logs = 0;
    if (++yld_logs <= 200) { if (active_thread_->rt) { std::string cs; if (active_thread_->os_thread_vaddr == 0x80020668u) { const auto& v = active_thread_->rt->call_stack_; for (size_t i = v.size() > 14 ? v.size() - 14 : 0; i < v.size(); ++i) cs += std::format("{:#010x} ", v[i]); } active_thread_->rt->log_trace(std::format("[SCHED_YIELD] th={:#010x} stack=[{}]", active_thread_->os_thread_vaddr, cs)); } }
    active_thread_->ran_this_tick = true;
    SwitchToFiber(scheduler_fiber_);
}

void __stdcall OsScheduler::fiber_entry(void* param) {
    auto* t = static_cast<ManagedThread*>(param);
    RuntimeEnvironment& rt = *t->rt;

    CpuContext thread_ctx{};
    thread_ctx.rdram = rt.cpu().rdram;
    thread_ctx.r[4] = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(t->arg_a0)));
    if (t->stack_top != 0) {
        thread_ctx.r[29] = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(t->stack_top)));
    } else {
        thread_ctx.r[29] = 0xFFFFFFFF803FFFF0ull;
    }

    rt.log_trace(std::format("[FIBER] th={:#010x} entry={:#010x} start_sp={:#010x}", t->os_thread_vaddr, t->entry_vaddr, uint32_t(thread_ctx.r[29])));
    rt.call_vaddr(thread_ctx, t->entry_vaddr);
    t->finished = true;
    t->wait_mq = 0;

    // Never return off the end of a Win32 fiber; switch cleanly back to scheduler fiber
    while (true) {
        rt.yield_from_finished_fiber();
    }
}

std::vector<ManagedThread> OsScheduler::threads() const {
    std::vector<ManagedThread> out;
    out.reserve(threads_.size());
    for (const auto& t : threads_) out.push_back(*t);
    return out;
}

void OsScheduler::dispatch_next(RuntimeEnvironment& rt, CpuContext& ctx) {
    ensure_scheduler_fiber();
    if (!scheduler_fiber_) return;

    for (auto& t : threads_) {
        t->ran_this_tick = false;
    }

    const auto mq_has_messages = [&](uint32_t mq_vaddr) -> bool {
        if (!ctx.rdram || mq_vaddr == 0) return false;
        const uint32_t phys = (mq_vaddr & 0x1FFFFFFFu) + 0x08u;
        if (phys + 4 > RuntimeEnvironment::kRdramSize) return false;
        const uint32_t valid = (uint32_t(ctx.rdram[phys]) << 24) |
                               (uint32_t(ctx.rdram[phys + 1]) << 16) |
                               (uint32_t(ctx.rdram[phys + 2]) << 8) |
                               uint32_t(ctx.rdram[phys + 3]);
        return valid > 0;
    };

    // Cooperative dispatch loop: wake threads whose wait_mq received messages and run highest priority first
    for (int step = 0; step < 256; ++step) {
        for (auto& t : threads_) {
            if (!t->started && ctx.rdram) {
                const uint32_t phys = (t->os_thread_vaddr + 0x10u) & 0x1FFFFFFFu;
                if (phys + 2 <= RuntimeEnvironment::kRdramSize) {
                    const uint16_t st = (uint16_t(ctx.rdram[phys]) << 8) | uint16_t(ctx.rdram[phys + 1]);
                    if (st == 2 || st == 4) t->started = true;
                }
            }
            if (t->wait_mq != 0 && mq_has_messages(t->wait_mq)) {
                t->wait_mq = 0;
                t->wait_call_stack.clear();
                t->ran_this_tick = false;
            }
        }

        ManagedThread* best = nullptr;
        for (auto& t : threads_) {
            if (!t->started || t->finished || t->entry_vaddr == 0) continue;
            if (t->wait_mq != 0) continue;
            if (t->priority <= 0 && t->ran_cycle) continue; // Supervisor idle thread (prio 0 after osSetThreadPri(0,0))
            if (t->ran_this_tick) continue;
            if (!best || t->priority > best->priority) {
                best = t.get();
            }
        }
        if (!best) {
            if (rt.has_pending_audio()) {
                rt.flush_pending_audio();
                continue;
            }
            break;
        }

        if (!best->fiber) {
            best->rt = &rt;
            best->fiber = CreateFiber(2 * 1024 * 1024, &OsScheduler::fiber_entry, best);
            if (!best->fiber) {
                best->finished = true;
                continue;
            }
            rt.log_trace(std::format("[SCHED_RUN] Launching fiber for thread {:#010x} -> entry {:#010x} (prio {})",
                                     best->os_thread_vaddr, best->entry_vaddr, best->priority));
        }

        best->ran_cycle = true;
        ManagedThread* prev_active = active_thread_;
        const int prev_depth = rt.swap_call_depth(best->saved_call_depth);
        const bool prev_mp = rt.swap_mainproc_loop(best->saved_mainproc_loop);

        active_thread_ = best;
        rt.set_current_thread_prio(best->priority);
        if (ctx.rdram) {
            const uint32_t run_ptr = 0x00079570u; // __osRunningThread in Gex 64
            ctx.rdram[run_ptr + 0] = uint8_t((best->os_thread_vaddr >> 24) & 0xFF);
            ctx.rdram[run_ptr + 1] = uint8_t((best->os_thread_vaddr >> 16) & 0xFF);
            ctx.rdram[run_ptr + 2] = uint8_t((best->os_thread_vaddr >> 8) & 0xFF);
            ctx.rdram[run_ptr + 3] = uint8_t(best->os_thread_vaddr & 0xFF);
        }
        static int sw_logs = 0;
        if (++sw_logs <= 2000) rt.log_trace(std::format("[SCHED_SW] -> th={:#010x} prio={} entry={:#010x} wait={:#010x}", best->os_thread_vaddr, best->priority, best->entry_vaddr, best->wait_mq));
        SwitchToFiber(best->fiber);
        if (sw_logs <= 2000) rt.log_trace(std::format("[SCHED_BACK] <- th={:#010x} finished={} wait={:#010x}", best->os_thread_vaddr, best->finished, best->wait_mq));
        rt.flush_pending_gfx();

        best->saved_call_depth = rt.swap_call_depth(prev_depth);
        best->saved_mainproc_loop = rt.swap_mainproc_loop(prev_mp);
        active_thread_ = prev_active;
    }
}

} // namespace n64_rt

