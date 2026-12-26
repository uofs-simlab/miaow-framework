#include "pmix.hpp"
#include "internal.hpp"

#include <iomanip>
#include <iostream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>

#include <caf/io/middleman.hpp>
#include <caf/scoped_actor.hpp>

namespace miaow {

void Runtime::connect(std::uint16_t parent_port, TaskExecutorId executor) {
    caf::actor_system& system = *actor_system_;
    const caf::actor& manager = process_manager_actor_;
    caf::scoped_actor self{system};
    std::string host = core::subprocess_registration_host;
    std::uint16_t port = 0;
    if (!process_launch_id_) {
        // Rank zero accepts registrations. Higher ranks accept connections
        // from lower ranks, so rank one only ever initiates peer connections.
        if (rank() != 1) {
            const auto published =
                system.middleman().publish(manager, 0, session_->listen_address_);
            if (!published) {
                throw std::runtime_error("Failed to publish process manager: " +
                                         caf::to_string(published.error()));
            }
            port = *published;
        }
        std::tie(host, parent_port) = session_->exchange_endpoint(port);
    }

    // A subprocess registers with its launching process on the same node.
    // Each other non-coordinator process registers with rank zero.
    if (!is_coordinator()) {
        const auto parent = system.middleman().remote_actor(host, parent_port);
        if (!parent) {
            throw std::runtime_error("Failed to connect to parent process manager: " +
                                     caf::to_string(parent.error()));
        }
        const auto result = self->mail(caf::open_atom_v, *parent, port, executor)
                                .request(manager, core::registration_timeout)
                                .receive<caf::pong_atom>();
        if (!result) {
            throw std::runtime_error("Process registration failed: " +
                                     caf::to_string(result.error()));
        }
        return;
    }

    const auto ready = self->mail(caf::open_atom_v)
                           .request(manager, core::registration_timeout)
                           .receive<caf::pong_atom>();
    if (!ready) {
        throw std::runtime_error("Failed to register all processes: " +
                                 caf::to_string(ready.error()));
    }
    system.middleman().unpublish(manager, port);
}

void core::ProcessManager::print_processes() const {
    std::set<std::string> nodes;
    for (const auto& endpoint : endpoints_) {
        nodes.insert(endpoint.first);
    }
    std::ostringstream output;
    output << "MIAOW: " << endpoints_.size() << " processes connected across "
           << nodes.size() << (nodes.size() == 1 ? " node.\n\n" : " nodes.\n\n")
           << std::left << std::setw(19) << "Rank"
           << "Hostname\n"
           << std::setw(19) << "0 (coordinator)" << endpoints_[0].first << '\n';
    for (std::size_t rank = 1; rank < endpoints_.size(); ++rank) {
        output << std::setw(19) << rank << endpoints_[rank].first << '\n';
    }
    std::cout << output.str() << std::flush;
}

} // namespace miaow
