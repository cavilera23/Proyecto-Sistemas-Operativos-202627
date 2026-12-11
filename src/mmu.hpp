#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <random>
#include <span>
#include <vector>

namespace sim {
struct Frame {
    struct Occupant {
        int pid;
        std::size_t page;
    };

    std::optional<Occupant> occupant;
};

struct PageTableEntry {
    std::optional<std::size_t> frame;
    std::optional<std::int64_t> load_tick;
    std::optional<std::int64_t> last_access_tick;

    bool present() const { return frame.has_value(); }
};

struct PageTable {
    std::int64_t size_kb;
    std::vector<PageTableEntry> pages;
    std::vector<std::size_t> references;
};

enum class ReplacementPolicy { FIFO, LRU };
enum class AccessOutcome { Hit, Fault, Deferred };

struct AccessResult {
    AccessOutcome outcome;
    std::size_t page;
    std::optional<std::size_t> frame;
    std::optional<std::size_t> victim_page;
};

class MMU {
public:
    static constexpr int ram_kb = 64;
    static constexpr int page_kb = 8;
    static constexpr std::size_t frame_count = ram_kb / page_kb;
    static constexpr std::size_t max_frames_per_process = 3;

    // Una secuencia explícita permite probar el modelo sin depender del azar.
    void register_process(int pid, std::int64_t size_kb, std::int64_t burst,
                          std::optional<std::span<const std::size_t>> references = std::nullopt);
    AccessResult access(int pid, std::int64_t reference_index, std::int64_t tick);
    bool can_access(int pid) const;
    void release_frames(int pid);
    ReplacementPolicy replacement_policy() const { return policy_; }
    void set_replacement_policy(ReplacementPolicy policy) { policy_ = policy; }
    const std::array<Frame, frame_count>& frames() const { return frames_; }
    const PageTable* page_table(int pid) const;

private:
    std::array<Frame, frame_count> frames_{};
    std::map<int, PageTable> tables_;
    ReplacementPolicy policy_ = ReplacementPolicy::FIFO;
    std::mt19937 random_{std::random_device{}()};
};
} // namespace sim
