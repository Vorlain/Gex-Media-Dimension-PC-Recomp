#pragma once

#include <cstdint>
#include <unordered_map>

namespace n64_rt {

class RuntimeEnvironment;

struct RegisteredEvent {
    uint32_t mq_vaddr = 0;
    uint32_t msg = 0;
};

class OsEventManager {
public:
    void register_event(uint32_t event_id, uint32_t mq_vaddr, uint32_t msg);
    bool post_mesg_to_queue(uint8_t* rdram, size_t rdram_size, uint32_t mq_vaddr, uint32_t msg) const;
    bool trigger_event(RuntimeEnvironment& rt, uint32_t event_id);

    [[nodiscard]] const std::unordered_map<uint32_t, RegisteredEvent>& events() const noexcept { return events_; }

private:
    std::unordered_map<uint32_t, RegisteredEvent> events_;
};

} // namespace n64_rt
