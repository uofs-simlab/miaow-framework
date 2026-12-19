#include <cstdlib>
#include <memory>
#include <stdexcept>

#include <pmix.h>

#include "pmix.hpp"

namespace miaow::core {

static void check_pmix(pmix_status_t status, const char* operation) {
    if (status != PMIX_SUCCESS) {
        throw std::runtime_error(std::string(operation) + ": " + PMIx_Error_string(status));
    }
}

static auto get_value(const pmix_proc_t& process, const char* key) {
    pmix_value_t* value = nullptr;
    check_pmix(PMIx_Get(&process, key, nullptr, 0, &value), key);
    auto release = [](pmix_value_t* p) { PMIx_Value_free(p, 1); };
    return std::unique_ptr<pmix_value_t, decltype(release)>(value);
}

PmixSession::PmixSession() {
    if (!std::getenv("PMIX_NAMESPACE")) {
        return;
    }

    pmix_proc_t process{};
    check_pmix(PMIx_Init(&process, nullptr, 0), "PMIx_Init");
    try {
        namespace_ = process.nspace;
        rank_ = process.rank;
        hostname_ = get_value(process, PMIX_HOSTNAME)->data.string;
        process.rank = PMIX_RANK_WILDCARD;
        process_count_ = get_value(process, PMIX_JOB_SIZE)->data.uint32;
        // Bind the address clients use. A wildcard IPv6 port can already be
        // occupied by a different service on IPv4 loopback.
        if (get_value(process, PMIX_LOCAL_SIZE)->data.uint32 == process_count_) {
            listen_address_ = "127.0.0.1";
        }
    } catch (const std::exception& exception) {
        abort(exception.what());
        PMIx_Finalize(nullptr, 0);
        throw;
    }
}

PmixSession::~PmixSession() {
    if (!namespace_.empty()) {
        PMIx_Finalize(nullptr, 0);
    }
}

std::pair<std::string, std::uint16_t>
PmixSession::exchange_endpoint(std::uint16_t port) const {
    // PMIx already supplies the coordinator hostname. Only its CAF port is dynamic.
    constexpr const char* key = "miaow.coordinator.port";
    if (rank_ == 0) {
        pmix_value_t value{};
        value.type = PMIX_UINT16;
        value.data.uint16 = port;
        check_pmix(PMIx_Put(PMIX_GLOBAL, key, &value), "PMIx_Put");
        check_pmix(PMIx_Commit(), "PMIx_Commit");
    }

    // Collect the port on every node before workers connect.
    pmix_info_t collect{};
    bool enabled = true;
    check_pmix(PMIx_Info_load(&collect, PMIX_COLLECT_DATA, &enabled, PMIX_BOOL),
               "PMIx_Info_load");
    check_pmix(PMIx_Fence(nullptr, 0, &collect, 1), "PMIx_Fence");
    if (rank_ == 0) {
        return {hostname_, port};
    }

    pmix_proc_t coordinator{};
    PMIx_Load_procid(&coordinator, namespace_.c_str(), 0);
    std::string host = listen_address_ ? listen_address_
                                       : get_value(coordinator, PMIX_HOSTNAME)->data.string;
    return {host, get_value(coordinator, key)->data.uint16};
}

void PmixSession::abort(const std::string& reason) {
    PMIx_Abort(EXIT_FAILURE, reason.c_str(), nullptr, 0);
}

} // namespace miaow::core
