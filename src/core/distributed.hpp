#pragma once

#include <vector>

#include <caf/actor.hpp>
#include <caf/actor_system.hpp>

#include "pmix.hpp"

namespace miaow::core {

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
    caf::actor process_manager_actor_;

    // Rank zero retains every process manager, including its own at index zero
    std::vector<caf::actor> process_manager_actors_;

    void connect(caf::actor_system& system);
    int wait_for_shutdown(caf::actor_system& system);
    void shutdown(caf::actor_system& system);
#else
    ProcessRank rank() const {
        return 0;
    }

    std::size_t process_count() const {
        return 1;
    }

    static void abort(const std::string&) {}
    void connect(caf::actor_system&) {}
    int wait_for_shutdown(caf::actor_system&) {
        return 0;
    }
    void shutdown(caf::actor_system&) {}
#endif
};

} // namespace miaow::core
