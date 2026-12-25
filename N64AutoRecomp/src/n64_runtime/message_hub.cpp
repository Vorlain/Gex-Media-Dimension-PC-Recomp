#include "n64_runtime/message_hub.hpp"
#include "n64_runtime/runtime_core.hpp"
#include "n64_runtime/os_events.hpp"
#include "n64_runtime/os_scheduler.hpp"
#include <format>

namespace n64_rt {

namespace {
inline uint32_t rd32_be(const uint8_t* p, uint32_t off) noexcept {
    return (uint32_t(p[off]) << 24) | (uint32_t(p[off + 1]) << 16) |
           (uint32_t(p[off + 2]) << 8) | uint32_t(p[off + 3]);
}
inline void wr32_be(uint8_t* p, uint32_t off, uint32_t v) noexcept {
    p[off]     = uint8_t(v >> 24);
    p[off + 1] = uint8_t(v >> 16);
    p[off + 2] = uint8_t(v >> 8);
    p[off + 3] = uint8_t(v);
}

// Universal N64 F3DEX/F3DEX2 Display List Finder:
// Locates active gDPFullSync (0xE9000000) + gSPEndDisplayList (0xB8000000 / 0xDF000000)
// in RDRAM and walks back to the start of the display list buffer.
uint32_t find_active_f3d_dl(const uint8_t* rdram, size_t rdram_size, uint32_t& out_size) noexcept {
    const uint32_t scan_end = static_cast<uint32_t>(std::min<size_t>(rdram_size, 0x00800000u));
    uint32_t best_addr = 0;
    uint32_t best_size = 0;
    for (uint32_t off = 0x00040000u; off + 8u <= scan_end; off += 4u) {
        const uint32_t w0 = rd32_be(rdram, off);
        const uint32_t w1 = rd32_be(rdram, off + 4u);
        if ((w0 == 0xB8000000u || w0 == 0xDF000000u) && w1 == 0x00000000u) {
            uint32_t start = off;
            const uint32_t min_off = (off > 0x10000u) ? (off - 0x10000u) : 0x00040000u;
            while (start >= min_off + 8u) {
                const uint32_t pw0 = rd32_be(rdram, start - 8u);
                const uint32_t pw1 = rd32_be(rdram, start - 4u);
                if (pw0 == 0 && pw1 == 0) break;
                if (pw0 == 0xB8000000u || pw0 == 0xDF000000u) break;
                start -= 8u;
            }
            if (off + 8u > start + 16u) {
                const uint32_t sz = (off + 8u) - start;
                if (sz > best_size) {
                    best_size = sz;
                    best_addr = 0x80000000u | start;
                }
            }
        }
    }
    out_size = best_size;
    return best_addr;
}
} // namespace

void MessageHub::reset() {
    queues_.clear();
}

void MessageHub::create_queue(uint8_t* rdram, size_t rdram_size, uint32_t mq_vaddr, uint32_t msg_buf_vaddr, uint32_t count) {
    const uint32_t phys = mq_vaddr & 0x1FFFFFFFu;
    if (mq_vaddr < 0x80000400u || mq_vaddr >= 0x80800000u || phys + 0x18 > rdram_size) return;
    wr32_be(rdram, phys + 0x00, 0);
    wr32_be(rdram, phys + 0x04, 0);
    wr32_be(rdram, phys + 0x08, 0);
    wr32_be(rdram, phys + 0x0C, 0);
    wr32_be(rdram, phys + 0x10, count);
    wr32_be(rdram, phys + 0x14, msg_buf_vaddr);
    auto& q = queues_[mq_vaddr];
    q.mq_vaddr = mq_vaddr;
    q.capacity = count;
    q.buf_vaddr = msg_buf_vaddr;
}

void MessageHub::set_event_mesg(OsEventManager& events, OsScheduler& sched, uint32_t event_id, uint32_t mq_vaddr, uint32_t msg) {
    events.register_event(event_id, mq_vaddr, msg);
    sched.set_event_mesg(event_id, mq_vaddr, msg);
    auto& q = queues_[mq_vaddr];
    q.mq_vaddr = mq_vaddr;
    q.bound_event = static_cast<int32_t>(event_id);
}

int32_t MessageHub::send_mesg(RuntimeEnvironment& rt, uint8_t* rdram, size_t rdram_size, OsScheduler& sched,
                              uint32_t mq_vaddr, uint32_t msg, uint32_t flags, bool jam) {
    const uint32_t phys = mq_vaddr & 0x1FFFFFFFu;
    if (mq_vaddr < 0x80000400u || mq_vaddr >= 0x80800000u || phys + 0x18 > rdram_size) return -1;

    uint32_t valid_count = rd32_be(rdram, phys + 0x08);
    uint32_t first       = rd32_be(rdram, phys + 0x0C);
    uint32_t msg_count   = rd32_be(rdram, phys + 0x10);
    uint32_t buf_vaddr   = rd32_be(rdram, phys + 0x14);

    if (msg_count == 0) return -1;

    int guard = 0;
    while (valid_count >= msg_count) {
        if ((flags & 1u) == 0 || ++guard > 512) {
            return -1; // OS_MESG_NOBLOCK full
        }
        sched.yield_current();
        valid_count = rd32_be(rdram, phys + 0x08);
        first       = rd32_be(rdram, phys + 0x0C);
        msg_count   = rd32_be(rdram, phys + 0x10);
        buf_vaddr   = rd32_be(rdram, phys + 0x14);
    }

    uint32_t slot = 0;
    if (jam) {
        first = (first == 0) ? (msg_count - 1u) : (first - 1u);
        slot = first;
        wr32_be(rdram, phys + 0x0C, first);
    } else {
        slot = (first + valid_count) % msg_count;
    }

    const uint32_t buf_phys = (buf_vaddr & 0x1FFFFFFFu) + slot * 4u;
    if (buf_phys + 4u <= rdram_size) {
        wr32_be(rdram, buf_phys, msg);
    }
    wr32_be(rdram, phys + 0x08, valid_count + 1u);

    auto& q = queues_[mq_vaddr];
    q.mq_vaddr = mq_vaddr;
    q.capacity = msg_count;
    q.buf_vaddr = buf_vaddr;
    q.send_count++;
    q.last_msg = msg;

    sched.yield_current();
    return 0;
}

int32_t MessageHub::recv_mesg(RuntimeEnvironment& rt, uint8_t* rdram, size_t rdram_size, OsScheduler& sched,
                              uint32_t mq_vaddr, uint32_t msg_ptr_vaddr, uint32_t flags) {
    const uint32_t phys = mq_vaddr & 0x1FFFFFFFu;
    if (mq_vaddr < 0x80000400u || mq_vaddr >= 0x80800000u || phys + 0x18 > rdram_size) return -1;

    uint32_t valid_count = rd32_be(rdram, phys + 0x08);
    uint32_t first       = rd32_be(rdram, phys + 0x0C);
    uint32_t msg_count   = rd32_be(rdram, phys + 0x10);
    uint32_t buf_vaddr   = rd32_be(rdram, phys + 0x14);

    if (valid_count == 0) {
        if ((flags & 1u) == 0) {
            return -1; // OS_MESG_NOBLOCK empty
        }
        while (valid_count == 0) {
            sched.block_current(mq_vaddr);
            valid_count = rd32_be(rdram, phys + 0x08);
            first       = rd32_be(rdram, phys + 0x0C);
            msg_count   = rd32_be(rdram, phys + 0x10);
            buf_vaddr   = rd32_be(rdram, phys + 0x14);
        }
    }

    uint32_t msg = 0;
    if (msg_count > 0) {
        const uint32_t buf_phys = (buf_vaddr & 0x1FFFFFFFu) + (first % msg_count) * 4u;
        if (buf_phys + 4u <= rdram_size) {
            msg = rd32_be(rdram, buf_phys);
        }
        wr32_be(rdram, phys + 0x0C, (first + 1u) % msg_count);
    }
    wr32_be(rdram, phys + 0x08, valid_count - 1u);

    if (msg_ptr_vaddr != 0) {
        const uint32_t dst_phys = msg_ptr_vaddr & 0x1FFFFFFFu;
        if (dst_phys + 4u <= rdram_size) {
            wr32_be(rdram, dst_phys, msg);
        }
    }

    auto& q = queues_[mq_vaddr];
    q.mq_vaddr = mq_vaddr;
    q.recv_count++;
    return 0;
}

void MessageHub::on_vi_frame(RuntimeEnvironment& rt, uint8_t* rdram, size_t rdram_size, OsScheduler& sched) {
    if (!rdram || rdram_size < 0x00400000u) return;

    // NBME double-buffer / F3DEX1 display list globals.
    constexpr uint32_t kFbIndex   = 0x002a5388u; // 0 or 1 (mirror at 0x0029f5e0)
    constexpr uint32_t kActiveFb  = 0x002a538cu; // color framebuffer base
    constexpr uint32_t kDlEndBase = 0x002a5380u; // per-buffer DL end pointer
    constexpr uint32_t kFb0       = 0x0014c8d0u;
    constexpr uint32_t kFbStride  = 0x00027000u;
    constexpr uint32_t kDlOffset  = 0x00024000u; // DL buffer inside each framebuffer slot

    if (rd32_be(rdram, 0x0029f600u) >= 2u && (rd32_be(rdram, 0x002ac5d0u) & 0x0090u) != 0u) {
        wr32_be(rdram, 0x002ac5d0u, rd32_be(rdram, 0x002ac5d0u) & ~0x0090u);
    }
    uint32_t fb_idx = rd32_be(rdram, kFbIndex) & 1u;
    uint32_t fb_phys = rd32_be(rdram, kActiveFb) & 0x1FFFFFFFu;
    if (fb_phys < 0x400u || fb_phys + kDlOffset + 16u > rdram_size) {
        fb_phys = kFb0 + fb_idx * kFbStride;
    }
    if (fb_phys + kDlOffset + 16u > rdram_size) return;

    const uint32_t dl_start = fb_phys + kDlOffset;
    uint32_t dl_end = rd32_be(rdram, kDlEndBase + fb_idx * 4u) & 0x1FFFFFFFu;
    static uint32_t dbg_vi = 0;
    const bool dbg = (dbg_vi++ % 60u) == 0u;
    if (dbg) rt.log_trace(std::format("[VIHOOK] fb_idx={} fb={:#010x} dl_start={:#010x} raw_end={:#010x} writeptr={:#010x} flag={:#010x} f600={:#010x} c5d0={:#010x}",
        fb_idx, fb_phys, dl_start, dl_end, rd32_be(rdram, 0x002a5390u), rd32_be(rdram, 0x0029f5e8u), rd32_be(rdram, 0x0029f600u), rd32_be(rdram, 0x002ac5d0u)));
    if (dl_end <= dl_start || dl_end > dl_start + 0x4000u || dl_end > rdram_size) {
        // Fallback: find the gSPEndDisplayList terminator written by func_80226E84.
        dl_end = 0;
        const uint32_t limit = std::min<uint32_t>(static_cast<uint32_t>(rdram_size), dl_start + 0x4000u);
        for (uint32_t p = dl_start; p + 8u <= limit; p += 8u) {
            const uint32_t w0 = rd32_be(rdram, p);
            const uint32_t w1 = rd32_be(rdram, p + 4u);
            if ((w0 == 0xB8000000u || w0 == 0xDF000000u) && w1 == 0u) { dl_end = p + 8u; break; }
        }
    }
    if (dl_end <= dl_start + 8u) { if (dbg) rt.log_trace("[VIHOOK] skip: dl_end invalid"); return; } // Display list not built yet.

    const uint32_t dl_size = dl_end - dl_start;
    if (dbg) rt.log_trace(std::format("[VIHOOK] submit start={:#010x} end={:#010x} size={} first={:#010x} {:#010x}",
        dl_start, dl_end, dl_size, rd32_be(rdram, dl_start), rd32_be(rdram, dl_start + 4u)));
    constexpr uint32_t kScratchTaskPhys = 0x00000380u;
    wr32_be(rdram, kScratchTaskPhys + 0x00u, 1u);                        // M_GFXTASK
    wr32_be(rdram, kScratchTaskPhys + 0x30u, 0x80000000u | dl_start);   // data_ptr
    wr32_be(rdram, kScratchTaskPhys + 0x34u, dl_size);                  // data_size
    wr32_be(rdram, kScratchTaskPhys + 0x44u, 0x80000000u | fb_phys);    // active color framebuffer

    const uint64_t saved_a0 = rt.cpu().r[4];
    rt.cpu().r[4] = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(0x80000380u)));
    rt.handle_libultra_hook(rt.cpu(), "osSpTaskStartGo", 0);
    rt.cpu().r[4] = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(0x80000000u | fb_phys)));
    rt.handle_libultra_hook(rt.cpu(), "osViSwapBuffer", 0);
    rt.cpu().r[4] = saved_a0;

    // Replenish the double-buffer free-token queues and the 60Hz client queue.
    send_mesg(rt, rdram, rdram_size, sched, 0x802a5348u, 0, 0, false);
    send_mesg(rt, rdram, rdram_size, sched, 0x802a53a0u, 0, 0, false);
    send_mesg(rt, rdram, rdram_size, sched, 0x802a8938u, 0, 0, false);
}

std::string MessageHub::format_stall_summary(uint32_t wait_mq) const {
    const auto it = queues_.find(wait_mq);
    if (it == queues_.end()) {
        return std::format("mq={:#010x} (unregistered)", wait_mq);
    }
    const auto& q = it->second;
    return std::format("mq={:#010x} cap={} sends={} recvs={} last_msg={:#010x} event={}",
                       q.mq_vaddr, q.capacity, q.send_count, q.recv_count, q.last_msg, q.bound_event);
}

} // namespace n64_rt
