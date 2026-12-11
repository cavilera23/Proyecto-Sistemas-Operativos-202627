#pragma once

#include "model.hpp"
#include <pthread.h>

namespace sim {
struct MonitorSnapshot {
    static constexpr std::size_t replacement_limit = 8;

    Tick clock = 0, busy_ticks = 0, quantum = 2;
    Policy policy = Policy::RR;
    std::map<int, PCB> processes;
    std::vector<Segment> history;
    bool active = false;
    int milliseconds = 1000;
    std::array<Frame, MMU::frame_count> frames{};
    ReplacementPolicy replacement_policy = ReplacementPolicy::FIFO;
    std::vector<MemoryEvent> replacements;
};

class Runtime {
public:
    Runtime();
    ~Runtime();
    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    void launch();
    void shutdown();
    void join();
    int create(const std::string& name, Tick burst, std::int64_t size_kb, int priority = 3);
    std::size_t load(const std::vector<WorkloadEntry>& entries);
    void set_policy(Policy policy, Tick quantum);
    void set_replacement_policy(ReplacementPolicy policy);
    void set_speed(int milliseconds);
    void start();
    void pause();
    Model snapshot() const;
    MonitorSnapshot monitor_snapshot() const;
    std::string error() const;

private:
    mutable pthread_mutex_t mutex_;
    pthread_cond_t condition_;
    pthread_t engine_{};
    bool launched_ = false;
    bool active_ = false;
    bool stopping_ = false;
    int speed_ = 1000;
    std::uint64_t generation_ = 0;
    std::string error_;
    Model model_;

    static void* entry(void* context);
    void run();
};
} // namespace sim
