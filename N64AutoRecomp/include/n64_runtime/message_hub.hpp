#pragma once
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace n64_rt {

class RuntimeEnvironment;
class OsScheduler;
class OsEventManager;
struct CpuContext;

struct QueueStats {
    uint32_t mq_vaddr = 0;
    uint32_t capacity = 0;
    uint32_t buf_vaddr = 0;
    uint32_t send_count = 0;
    uint32_t recv_count = 0;
    uint32_t last_msg = 0;
    int32_t bound_event = -1;
};

class MessageHub {
public:
    void reset();
    void create_queue(uint8_t* rdram, size_t rdram_size, uint32_t mq_vaddr, uint32_t msg_buf_vaddr, uint32_t count);
    void set_event_mesg(OsEventManager& events, OsScheduler& sched, uint32_t event_id, uint32_t mq_vaddr, uint32_t msg);

    // Returns 0 on success, -1 if non-blocking and full/empty
    int32_t send_mesg(RuntimeEnvironment& rt, uint8_t* rdram, size_t rdram_size, OsScheduler& sched,
                      uint32_t mq_vaddr, uint32_t msg, uint32_t flags, bool jam = false);
    int32_t recv_mesg(RuntimeEnvironment& rt, uint8_t* rdram, size_t rdram_size, OsScheduler& sched,
                      uint32_t mq_vaddr, uint32_t msg_ptr_vaddr, uint32_t flags);

    [[nodiscard]] const std::unordered_map<uint32_t, QueueStats>& queues() const noexcept { return queues_; }
    [[nodiscard]] void on_vi_frame(RuntimeEnvironment& rt, uint8_t* rdram, size_t rdram_size, OsScheduler& sched);
    std::string format_stall_summary(uint32_t wait_mq) const;

private:
    std::unordered_map<uint32_t, QueueStats> queues_;
};

} // namespace n64_rt
