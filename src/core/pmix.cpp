#include <cstdlib>
#include <memory>
#include <stdexcept>

#include <pmix.h>

#include "pmix.hpp"
#include "internal.hpp"

namespace miaow::core {

static void check_pmix(pmix_status_t status, const char* operation) {
    if (status != PMIX_SUCCESS) {
        throw std::runtime_error(std::string(operation) + ": " + PMIx_Error_string(status));
    }
}

static auto get_value(const pmix_proc_t& process, const char* key) {
    pmix_value_t* value = nullptr;
    check_pmix(PMIx_Get(&process, key, nullptr, 0, &value), key);
    auto release = [](pmix_value_t* p) { PMIX_VALUE_RELEASE(p); };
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
    PMIX_INFO_LOAD(&collect, PMIX_COLLECT_DATA, &enabled, PMIX_BOOL);
    check_pmix(PMIx_Fence(nullptr, 0, &collect, 1), "PMIx_Fence");
    if (rank_ == 0) {
        return {hostname_, port};
    }

    pmix_proc_t coordinator{};
    PMIX_LOAD_PROCID(&coordinator, namespace_.c_str(), 0);
    std::string host = listen_address_ ? listen_address_
                                       : get_value(coordinator, PMIX_HOSTNAME)->data.string;
    return {host, get_value(coordinator, key)->data.uint16};
}

// PMIx invokes this on its progress thread. Only the CAF manager touches child state.
static void job_ended(std::size_t, pmix_status_t, const pmix_proc_t* source,
                      pmix_info_t info[], std::size_t count, pmix_info_t*, std::size_t,
                      pmix_event_notification_cbfunc_fn_t done, void* data) {
    const caf::actor* manager = nullptr;
    int status = 0;
    for (std::size_t i = 0; i < count; ++i) {
        if (PMIX_CHECK_KEY(&info[i], PMIX_EVENT_RETURN_OBJECT)) {
            manager = static_cast<caf::actor*>(info[i].value.data.ptr);
        } else if (PMIX_CHECK_KEY(&info[i], PMIX_EVENT_AFFECTED_PROC)) {
            source = info[i].value.data.proc;
        } else if (PMIX_CHECK_KEY(&info[i], PMIX_JOB_TERM_STATUS)) {
            status = info[i].value.data.status;
        }
    }
    if (manager && source) {
        caf::anon_mail(process_exit_atom_v, std::string(source->nspace), status)
            .send(*manager);
    }
    done(PMIX_EVENT_ACTION_COMPLETE, nullptr, 0, nullptr, nullptr, data);
}

void PmixSession::watch_children(const caf::actor& manager) {
    if (hostname_.empty()) {
        return;
    }
    // A bare hostname caps the node at one slot. An allocation-wide upper
    // bound leaves PRRTE's per-node limit from the scheduler in effect.
    pmix_proc_t process{};
    PMIX_LOAD_PROCID(&process, namespace_.c_str(), PMIX_RANK_WILDCARD);
    const std::uint32_t slots = get_value(process, PMIX_UNIV_SIZE)->data.uint32;
    child_host_ = hostname_ + ":" + std::to_string(slots);
    manager_ = manager;
    pmix_info_t info{};
    PMIX_INFO_LOAD(&info, PMIX_EVENT_RETURN_OBJECT, &manager_, PMIX_POINTER);
    pmix_status_t code = PMIX_EVENT_JOB_END;
    handler_ = PMIx_Register_event_handler(&code, 1, &info, 1, job_ended, nullptr, nullptr);
    PMIX_INFO_DESTRUCT(&info);
    if (handler_ < 0) {
        check_pmix(handler_, "PMIx_Register_event_handler");
    }
}

// Stop callbacks before the manager's CAF actor system is destroyed.
void PmixSession::stop_watching() {
    if (handler_ >= 0) {
        PMIx_Deregister_event_handler(handler_, nullptr, nullptr);
        handler_ = -1;
    }
    manager_ = {};
}

// PMIx borrows its inputs until the callback runs. A late completion must not
// keep the process manager alive after shutdown.
void PmixSession::spawn(const std::vector<std::string>& command, std::uint64_t id) const {
    if (namespace_.empty()) {
        throw std::runtime_error("process creation requires a PMIx launcher");
    }
    struct SpawnRequest {
        caf::actor_addr manager;
        std::uint64_t id;
        pmix_app_t app{};
        pmix_info_t job{};

        ~SpawnRequest() {
            PMIX_APP_DESTRUCT(&app);
            PMIX_INFO_DESTRUCT(&job);
        }
    };

    auto request = std::make_unique<SpawnRequest>(manager_.address(), id);
    pmix_app_t& app = request->app;
    PMIX_APP_CONSTRUCT(&app);
    app.cmd = strdup(command.front().c_str());
    app.maxprocs = 1;
    for (const std::string& arg : command) {
        PMIx_Argv_append_nosize(&app.argv, arg.c_str());
    }

    // The child registers over loopback on its launching manager's node.
    app.ninfo = 1;
    PMIX_INFO_CREATE(app.info, app.ninfo);
    PMIX_INFO_LOAD(app.info, PMIX_HOST, child_host_.c_str(), PMIX_STRING);
    bool notify = true;
    PMIX_INFO_LOAD(&request->job, PMIX_NOTIFY_COMPLETION, &notify, PMIX_BOOL);

    auto complete = [](pmix_status_t status, pmix_nspace_t child, void* data) {
        std::unique_ptr<SpawnRequest> launch{static_cast<SpawnRequest*>(data)};
        const std::string error = status == PMIX_SUCCESS ? "" : PMIx_Error_string(status);
        const std::string child_namespace = status == PMIX_SUCCESS ? child : "";
        caf::anon_mail(spawn_result_atom_v, launch->id, child_namespace, error)
            .send(caf::actor_cast<caf::actor>(launch->manager));
    };
    check_pmix(PMIx_Spawn_nb(&request->job, 1, &app, 1, complete, request.get()),
               "PMIx_Spawn_nb");
    request.release();
}

void PmixSession::terminate(const std::string& job_namespace, std::uint64_t id) const {
    struct KillRequest {
        caf::actor_addr manager;
        std::uint64_t id;
        pmix_proc_t target{};
        pmix_info_t directive{};

        ~KillRequest() {
            PMIX_INFO_DESTRUCT(&directive);
        }
    };

    auto request = std::make_unique<KillRequest>(manager_.address(), id);
    PMIX_LOAD_PROCID(&request->target, job_namespace.c_str(), 0);
    bool enabled = true;
    PMIX_INFO_LOAD(&request->directive, PMIX_JOB_CTRL_KILL, &enabled, PMIX_BOOL);

    auto complete = [](pmix_status_t status, pmix_info_t*, std::size_t, void* data,
                       pmix_release_cbfunc_t release, void* results) {
        std::unique_ptr<KillRequest> kill{static_cast<KillRequest*>(data)};
        if (release) {
            release(results);
        }
        const std::string error = status == PMIX_SUCCESS ? "" : PMIx_Error_string(status);
        caf::anon_mail(kill_result_atom_v, kill->id, error)
            .send(caf::actor_cast<caf::actor>(kill->manager));
    };
    const pmix_status_t status =
        PMIx_Job_control_nb(&request->target, 1, &request->directive, 1, complete,
                            request.get());
    if (status == PMIX_OPERATION_SUCCEEDED) {
        // Immediate completion suppresses the callback.
        complete(PMIX_SUCCESS, nullptr, 0, request.release(), nullptr, nullptr);
        return;
    }
    check_pmix(status, "PMIx_Job_control_nb");
    request.release();
}

void PmixSession::abort(const std::string& reason) {
    PMIx_Abort(EXIT_FAILURE, reason.c_str(), nullptr, 0);
}

} // namespace miaow::core
