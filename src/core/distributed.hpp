#pragma once

#include <atomic>
#include <chrono>
#include <vector>

#include <caf/actor.hpp>
#include <caf/actor_system.hpp>

#include "pmix.hpp"

namespace miaow::core {

inline constexpr std::chrono::seconds registration_timeout{60};

struct DistributedRuntime {
#ifdef MIAOW_USE_PMIX
    ProcessRank rank() const {
        return session_.rank_;
    }

    std::size_t process_count() const {
        return session_.process_count_;
    }

    static void abort(const std::string& reason) {
        PmixSession::abort(reason);
    }

    PmixSession session_;

    void connect(caf::actor_system& system, const caf::actor& manager);
#else
    ProcessRank rank() const {
        return 0;
    }

    std::size_t process_count() const {
        return 1;
    }

    static void abort(const std::string&) {}
    void connect(caf::actor_system&, const caf::actor&) {}
#endif

    // Only jobs on the coordinator draw from the shared round-robin sequence.
    mutable std::atomic<std::size_t> next_process_rank_{0};
    mutable std::atomic<std::uint64_t> next_launch_id_{1};
    std::uint16_t subprocess_port_{0};

    // Rank zero retains every process manager, including its own at index zero
    std::vector<caf::actor> process_manager_actors_;
    std::vector<std::pair<std::string, std::uint16_t>> endpoints_;
};

} // namespace miaow::core
