#pragma once

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "miaow.hpp"

namespace miaow::core {

class PmixSession {
  public:
    PmixSession(const PmixSession&) = delete;
    PmixSession& operator=(const PmixSession&) = delete;
    ProcessRank rank_{0};
    std::size_t process_count_{1};
    std::string hostname_;
    const char* listen_address_{nullptr};

#ifdef MIAOW_USE_PMIX
    PmixSession();
    ~PmixSession();

    std::pair<std::string, std::uint16_t> exchange_endpoint(std::uint16_t port) const;
    void watch_children(const caf::actor& manager);
    void stop_watching();
    void spawn(const std::vector<std::string>& command, std::uint64_t id) const;
    void terminate(const std::string& job_namespace, std::uint64_t id) const;
    static void abort(const std::string& reason);

  private:
    std::string namespace_;
    std::string child_host_;
    caf::actor manager_;
    int handler_{-1};
#else
    PmixSession() = default;
    std::pair<std::string, std::uint16_t> exchange_endpoint(std::uint16_t) const {
        throw std::runtime_error("Process registration requires MIAOW_USE_PMIX");
    }
    void watch_children(const caf::actor&) {}
    void stop_watching() {}
    void spawn(const std::vector<std::string>&, std::uint64_t) const {
        throw std::runtime_error("Process creation requires MIAOW_USE_PMIX");
    }
    void terminate(const std::string&, std::uint64_t) const {}
    static void abort(const std::string&) {}
#endif
};

} // namespace miaow::core
