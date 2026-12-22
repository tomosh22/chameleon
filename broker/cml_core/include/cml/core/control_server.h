#pragma once

// Broker side of the control protocol (cml_ipc/control.h, docs/wp/WP-13.md).
//
// WP-13 implemented `status` (capabilities: ["status"]) and answered every other command with a proper
// CML5402 diagnostic. WP-12 adds reload / wait / set-option / subscribe (and the diag / patch_applied / log
// events) when the context has a ReloadService; without one the broker still offers `status` only.
//
// handle_control_line() is portable and unit-testable without pipes; ControlServer (Windows)
// serves it on a named pipe with a thread per connection.

#include <atomic>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "cml/core/exception_service.h"
#include "cml/core/license_gate.h"
#include "cml/core/process_registry.h"
#include "cml/core/reload_service.h"
#include "cml/ipc/control.h"

namespace cml::core {

struct ControlContext {
    std::string version;                         // broker version string for `status`
    const ProcessRegistry* registry = nullptr;   // may be null (no processes)
    // Health of the control accept loop (ControlServer sets it); null = healthy. Reported by `status`.
    const std::atomic<bool>* pipe_healthy = nullptr;
    // WP-12: the reload pipeline behind reload / wait / set-option / subscribe (null: status only).
    ReloadService* service = nullptr;
    // WP-20: crash -> patch -> continue (`exception-action`, `exceptions`; capability "exceptions"). Null: not provided.
    ExceptionService* exceptions = nullptr;
    // ADR-0050: reported by `status` when this build enforces licences. Null: not reported.
    LicenseGate* license = nullptr;
    // Set per connection by the server: subscribes the connection to the given events (empty = all). Null
    // (handle_control_line used without a connection): `subscribe` is answered with an empty subscription.
    std::function<void(const std::set<std::string>& events)> subscribe;
    // Set per connection by the server (WP-34): true once the client that sent the request in progress has disconnected (or the broker
    // is stopping). A `restart` that holds a new process resumes it at once. Null: the client never "goes away" (unit tests set it).
    std::function<bool()> client_gone;
};

// The capabilities this broker provides. A command is only available when its capability is here.
std::vector<std::string> broker_capabilities();                              // status only (WP-13)
std::vector<std::string> broker_capabilities(const ControlContext& context);  // + reload, wait, set-option, subscribe, diag-events

// `status` is bounded: modules per process (enabled ones first) and the total size of the response
// (about 75% of the 1 MiB line limit). When anything is left out the result has "truncated": true and
// the affected processes "modules_truncated": true. `status` never fails because of size.
inline constexpr std::size_t kMaxStatusModulesPerProcess = 2000;
inline constexpr std::size_t kStatusByteBudget = ipc::kMaxControlLineBytes / 4 * 3;

ipc::ControlResponse handle_control_request(const ipc::ControlRequest& request, const ControlContext& context);

// One request line in, one response line out (no newlines). Never fails: a line that is not JSON
// or not a valid request is answered with a CML5400 / CML5401 diagnostic response, so the
// connection stays usable.
std::string handle_control_line(std::string_view line, const ControlContext& context);

// A response as the one line the connection sends (the answer to an oversized response is a CML5403 diagnostic).
std::string encode_control_response(const ipc::ControlResponse& response);

}  // namespace cml::core

#if defined(_WIN32)

#include <atomic>
#include <memory>
#include <thread>

#include "cml/ipc/pipe.h"

namespace cml::core {

class ControlServer {
public:
    ControlServer(std::string name, ControlContext context_in);
    ~ControlServer();
    ControlServer(const ControlServer&) = delete;
    ControlServer& operator=(const ControlServer&) = delete;

    // Creates the pipe (CML5207 when the name is already served, CML5208 for a bad name) and starts
    // serving on background threads. `context.registry` must outlive the server.
    Result<void> start();

    // Any thread, idempotent: stops accepting, closes every connection and joins all threads.
    void stop() noexcept;

    const std::string& pipe_name() const noexcept { return pipe_name_; }

    // False while the accept loop is recovering from a failure (also reported by `status`).
    bool healthy() const noexcept { return healthy_.load(); }

    // Test hook: the next `count` accept attempts (in any ControlServer) fail as if the OS had.
    static void set_accept_failures_for_testing(int count);

private:
    struct Connection;
    void accept_loop();
    void serve(Connection& connection);

    std::string pipe_name_;
    ControlContext context_;
    ipc::PipeServer pipe_;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> healthy_{true};
    std::thread accept_thread_;
    std::vector<std::unique_ptr<Connection>> connections_;  // touched by the accept thread only (and stop() after joining it)
    bool started_ = false;
};

}  // namespace cml::core

#endif  // _WIN32
