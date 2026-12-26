#pragma once

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>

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
    static void abort(const std::string& reason);

  private:
    std::string namespace_;
#else
    PmixSession() = default;
    std::pair<std::string, std::uint16_t> exchange_endpoint(std::uint16_t) const {
        throw std::runtime_error("Process registration requires MIAOW_USE_PMIX");
    }
    static void abort(const std::string&) {}
#endif
};

} // namespace miaow::core
