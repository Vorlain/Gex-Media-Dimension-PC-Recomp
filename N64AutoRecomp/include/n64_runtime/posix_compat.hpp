#pragma once
#ifndef _WIN32
#include <ucontext.h>
#include <cstdint>
#include <cstdlib>
#include <vector>

#ifndef __stdcall
#define __stdcall
#endif
#ifndef WINAPI
#define WINAPI
#endif
#ifndef _byteswap_ulong
#define _byteswap_ulong __builtin_bswap32
#endif
#ifndef _byteswap_uint64
#define _byteswap_uint64 __builtin_bswap64
#endif

struct N64PosixFiber {
    ucontext_t ctx{};
    std::vector<char> stack;
    void (__stdcall *fn)(void*) = nullptr;
    void* arg = nullptr;
    bool is_main = false;
};

inline thread_local N64PosixFiber* g_n64_cur_fiber = nullptr;
inline thread_local N64PosixFiber* g_n64_main_fiber = nullptr;

inline void n64_posix_fiber_trampoline(uintptr_t ptr) {
    auto* f = reinterpret_cast<N64PosixFiber*>(ptr);
    if (f && f->fn) f->fn(f->arg);
}

inline void* ConvertThreadToFiber(void*) {
    if (!g_n64_main_fiber) {
        g_n64_main_fiber = new N64PosixFiber();
        g_n64_main_fiber->is_main = true;
        getcontext(&g_n64_main_fiber->ctx);
        g_n64_cur_fiber = g_n64_main_fiber;
    }
    return g_n64_main_fiber;
}

inline void* GetCurrentFiber() {
    if (!g_n64_cur_fiber) ConvertThreadToFiber(nullptr);
    return g_n64_cur_fiber;
}

inline bool IsThreadAFiber() {
    return g_n64_cur_fiber != nullptr;
}

inline void* CreateFiber(size_t stack_sz, void (__stdcall *fn)(void*), void* arg) {
    if (!g_n64_cur_fiber) ConvertThreadToFiber(nullptr);
    auto* f = new N64PosixFiber();
    f->stack.resize(stack_sz ? stack_sz : 0x100000u);
    f->fn = fn;
    f->arg = arg;
    getcontext(&f->ctx);
    f->ctx.uc_stack.ss_sp = f->stack.data();
    f->ctx.uc_stack.ss_size = f->stack.size();
    f->ctx.uc_link = g_n64_main_fiber ? &g_n64_main_fiber->ctx : nullptr;
    makecontext(&f->ctx, reinterpret_cast<void(*)()>(n64_posix_fiber_trampoline), 1, reinterpret_cast<uintptr_t>(f));
    return f;
}

inline void SwitchToFiber(void* target) {
    if (!target) return;
    if (!g_n64_cur_fiber) ConvertThreadToFiber(nullptr);
    N64PosixFiber* prev = g_n64_cur_fiber;
    N64PosixFiber* next = static_cast<N64PosixFiber*>(target);
    if (prev == next) return;
    g_n64_cur_fiber = next;
    swapcontext(&prev->ctx, &next->ctx);
}

inline void DeleteFiber(void* target) {
    auto* f = static_cast<N64PosixFiber*>(target);
    if (f && !f->is_main && f != g_n64_cur_fiber) delete f;
}
#endif
