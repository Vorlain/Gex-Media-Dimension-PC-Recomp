#include "n64_runtime/os_events.hpp"
#include "n64_runtime/runtime_core.hpp"
#include <format>

namespace n64_rt {

void OsEventManager::register_event(uint32_t event_id, uint32_t mq_vaddr, uint32_t msg) {
    events_[event_id] = RegisteredEvent{mq_vaddr, msg};
}

bool OsEventManager::post_mesg_to_queue(uint8_t* rdram, size_t rdram_size, uint32_t mq_vaddr, uint32_t msg) const {
    if (!rdram || mq_vaddr == 0) return false;
    const uint32_t phys = mq_vaddr & 0x1FFFFFFFu;
    if (phys + 0x18 > rdram_size) return false;

    const auto rd32 = [&](uint32_t p) -> uint32_t {
        return (uint32_t(rdram[p]) << 24) | (uint32_t(rdram[p + 1]) << 16) |
               (uint32_t(rdram[p + 2]) << 8) | uint32_t(rdram[p + 3]);
    };
    const auto wr32 = [&](uint32_t p, uint32_t v) {
        rdram[p] = (v >> 24) & 0xFF; rdram[p + 1] = (v >> 16) & 0xFF;
        rdram[p + 2] = (v >> 8) & 0xFF; rdram[p + 3] = v & 0xFF;
    };

    const uint32_t valid_count = rd32(phys + 0x08);
    const uint32_t first       = rd32(phys + 0x0C);
    const uint32_t msg_count   = rd32(phys + 0x10);
    const uint32_t msg_array   = rd32(phys + 0x14) & 0x1FFFFFFFu;

    if (msg_count == 0 || valid_count >= msg_count || msg_array == 0) return false;

    const uint32_t slot = (first + valid_count) % msg_count;
    const uint32_t slot_phys = msg_array + slot * 4;
    if (slot_phys + 4 > rdram_size) return false;

    wr32(slot_phys, msg);
    wr32(phys + 0x08, valid_count + 1);
    return true;
}

bool OsEventManager::trigger_event(RuntimeEnvironment& rt, uint32_t event_id) {
    auto it = events_.find(event_id);
    if (it == events_.end()) return false;
    const bool ok = post_mesg_to_queue(rt.cpu().rdram, RuntimeEnvironment::kRdramSize, it->second.mq_vaddr, it->second.msg);
    if (rt.post380_) {
        static int ev_logs = 0;
        if (ev_logs++ < 3000) rt.log_trace(std::format("[EVENT380] id={} mq={:#010x} msg={:#010x} ok={}", event_id, it->second.mq_vaddr, it->second.msg, ok));
    }
    return ok;
}

} // namespace n64_rt
