#pragma once

#ifdef MIAOW_USE_PMIX
#include <vector>

#include <caf/actor.hpp>
#include <caf/actor_system.hpp>

#include "pmix.hpp"
#endif

namespace miaow::core {

struct DistributedRuntime {
#ifdef MIAOW_USE_PMIX
    PmixSession session_;
    caf::actor process_manager_actor_;

    // Rank zero retains every process manager, including its own at index zero
    std::vector<caf::actor> process_manager_actors_;

    void connect(caf::actor_system& system,
                 const std::shared_ptr<const TaskExecutorRegistry>& registry,
                 const RuntimeOptions& options,
                 const caf::actor& subprocess_registration_actor,
                 std::uint16_t subprocess_registration_port);
    int wait_for_shutdown(caf::actor_system& system);
    void shutdown(caf::actor_system& system);
#endif
};

} // namespace miaow::core
