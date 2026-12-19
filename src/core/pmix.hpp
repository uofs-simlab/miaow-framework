#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

#include "miaow.hpp"

namespace miaow::core {

class PmixSession {
  public:
    PmixSession();
    ~PmixSession();
    PmixSession(const PmixSession&) = delete;
    PmixSession& operator=(const PmixSession&) = delete;

    std::pair<std::string, std::uint16_t> exchange_endpoint(std::uint16_t port) const;
    static void abort(const std::string& reason);

    ProcessRank rank_{0};
    std::size_t process_count_{1};
    std::string hostname_;
    const char* listen_address_{nullptr};

  private:
    std::string namespace_;
};

} // namespace miaow::core
