#pragma once

// Failure injection, broker side (WP-28, ADR-0035; stages and ids in cml/ipc/fault_stages.h).
//
// `FaultInjector` holds which of the broker's pipeline stages are armed. The pipeline asks it at the entry of a stage
// (`hit`); an armed stage fails with its own diagnostic through the stage's normal error path, `count` times, then disarms
// itself. The agent's stages are armed in the agent (ArmFault); `inject_failure` below does both for the control command.
//
// Everything is compiled in under CML_FAULT_INJECTION (CMake option, default ON). Without it `hit` is a constant "no" and
// the commands do not exist (the capability `fault-injection` is not advertised).
//
// WP-44 (ADR-0043):
//   * Persistent arming. `inject-failure {stage, persist:true}` also writes the arming to a small JSON file next to the broker's
//     log (set_state_file; ServerOptions::fault_state_file). A broker that starts with such a file arms those stages again
//     (load_state). The file always mirrors what is armed with persist: a stage that fires, is disarmed at the end of its operation
//     or by {"stage":"none"} leaves it ({"stage":"none"} removes the file). An agent stage is armed in the agent process, which
//     outlives a broker restart by itself; what is persisted for it is the broker's record that the end of its operation must
//     disarm it there.
//   * R-51: the operations with an end-of-operation cleanup (restart, revert, exception-action) take the gate (lock_gate()) while
//     they start, and inject_failure keeps them out from its busy check to its last ArmFault (WP-62: by begin_arming, below), so an
//     arming can never fall between an operation's start and its end. Each operation runs its cleanup (finish_injection) before it
//     lets go of its run lock.
//   * WP-62 (R-70): the gate is never held while a message goes to an agent. inject_failure makes its busy check and its records
//     (and {"stage":"none"} its clearing) under the gate, marks itself as arming (begin_arming) and lets go of the gate before its
//     first ArmFault; until it ends (end_arming), lock_gate() waits, so an operation or another inject-failure still cannot start
//     between the records and the last ArmFault. Nothing that holds the gate takes a link's send lock (AgentLink::send).
//     INVARIANT: never call lock_gate(), inject_failure, or an operation that takes the gate (restart, revert, an exception action,
//     a compile-on-save batch) from code that runs under an AgentLink send lock, that is from inside a link's SendFn. It would
//     wait for an arming whose ArmFault needs that send lock: a hang that no sanitizer reports (the wait is on a condition
//     variable). The broker's only SendFn is a pipe write; the unit tests' scripted agents run their hooks on threads of their own,
//     after the send has returned.
//   * WP-62, the R-51 trade: an operation that starts while an inject-failure command (an arming or {"stage":"none"}) is sending waits
//     for that command's agent round trips. That is what keeps an arming from landing in the middle of an operation, and two commands
//     in their order in every agent (the second waits for the first's mark). It exists only in CML_FAULT_INJECTION builds, which are
//     test tooling: the release package never takes the gate.
//     WP-67 (R-74), the bound of that wait, with T the ArmFault timeout (agent_timeout_ms(), 10 s) and N the agents a command reaches:
//       - {"stage":"none"}: one ArmFault per agent, up to N x T.
//       - an arming: one ArmFault per agent until one refuses or does not answer; then the undo sends ArmFault(0) to every agent armed
//         before it, and to that agent too when it did not answer, each again up to T. So an agent costs up to T for its arming and up
//         to T for its undo: at most 2 x N x T (with N = 1, the 20 s of an agent that answers neither), plus, for an agent whose link
//         has closed meanwhile, the process host's exit check (record_stays; 500 ms by default).
//     The commands are serialised, so an operation behind several of them waits for each in turn. The operation's own end
//     (finish_injection) then waits up to T for each agent stage it disarms.
//   * WP-62: an agent that did not answer an arming's ArmFault may still apply it late. The command's undo sends it ArmFault(0)
//     too; when that is not answered either, the agent's record stays, so the end of the next operation disarms the stage.
//   * WP-67 (R-74): the same holds at the end of an operation, and for a disarm the agent refuses. finish_injection sends ArmFault(0)
//     first and takes the record (with its persisted entry) only once the stage is disarmed in the agent, has fired (count 1: used
//     up), or its process is gone. When the disarm is not answered (a stalled agent that has not applied the queued arming yet),
//     is refused, or cannot be sent (no agent is connected), the record stays, so the next operation of the group disarms the stage
//     again. Nothing is taken and put back, so a {"stage":"none"} or a detach that clears the record during the wait wins, and a
//     broker that stops during the wait keeps the persisted entry. No record is kept, here or in the undo, for a closed or missing
//     link whose process the host confirms has exited. The undo's warnings say what each agent answered ("answered the arming ...
//     but not its disarming", "answered neither", "... refused its disarming"), also for the groups without a cleanup (reload,
//     exception), which keep no record and say so.

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "cml/ipc/fault_stages.h"
#include "cml/ipc/json.h"
#include "cml/util/diag.h"
#include "cml/util/result.h"

namespace cml::core {

#if defined(CML_FAULT_INJECTION)
inline constexpr bool kFaultInjectionBuilt = true;
#else
inline constexpr bool kFaultInjectionBuilt = false;
#endif

class ReloadService;

class FaultInjector {
public:
    // Arms a broker-side stage for its next `count` passes (of process `pid` only when given). Re-arming replaces the previous
    // arming of that stage. A stage of the agent is a bad argument here (arm it with ArmFault).
    // WP-44: `persist` also keeps the arming in the state file (CML5984 when there is none or it cannot be written; nothing is
    // armed then).
    Result<void> arm(ipc::fault::Stage stage, std::uint32_t count, std::optional<std::uint32_t> pid, bool persist = false);
    void disarm_all();
    // WP-44: disarms one broker stage (the group "exception" keeps one arming at a time).
    void disarm(ipc::fault::Stage stage);

    // The pipeline calls this when it reaches `stage` for process `pid`. Returns the injected failure (and uses up one
    // count) or nullopt.
    std::optional<Diag> hit(ipc::fault::Stage stage, std::uint32_t pid);

    // Remaining armed passes of a stage (tests, `inject-failure` result).
    std::uint32_t armed(ipc::fault::Stage stage) const;

    // WP-43: disarms the broker stages of `group` ("restart", "revert") armed for process `pid` or for every process, whether they fired
    // or not; returns the names of those that had not fired.
    std::vector<std::string> disarm_group(const char* group, std::uint32_t pid);
    // WP-43: which agent stages inject-failure armed in which process, so that the end of an operation can disarm them there.
    void note_agent_armed(ipc::fault::Stage stage, std::uint32_t pid, bool persist = false);
    bool take_agent_armed(ipc::fault::Stage stage, std::uint32_t pid);
    // WP-67: whether there is a record of `stage` armed in `pid`'s agent (it is not taken).
    bool agent_armed(ipc::fault::Stage stage, std::uint32_t pid) const;
    // R-51: process `pid` has exited (ReloadService::detach asks the process host): its records, persisted ones included, are dropped,
    // so a new process that reuses the pid never reports them.
    void forget_process(std::uint32_t pid);
    bool has_process_records(std::uint32_t pid) const;
    // WP-44: {"stage":"none","pid":N}: the broker stages armed for N and N's agent records; armings without a pid (they apply to every
    // process) and those of other processes stay, and so do their persisted entries.
    void disarm_process(std::uint32_t pid);
    // WP-44: a broker stage armed for `pid`, or a record of it.
    bool armed_for_process(std::uint32_t pid) const;

    // R-51: see the top of the file. Taken by inject_failure (for a stage with an end-of-operation cleanup) and by the operations
    // while they start; never held while an operation runs. WP-62 (R-70): lock_gate() takes it once no inject-failure is arming
    // agents (it waits for end_arming), and nobody holds it while a message goes to an agent. Never call it under an AgentLink send
    // lock (see the top of the file).
    std::unique_lock<std::mutex> lock_gate();
    // WP-62: inject_failure, holding the gate (from lock_gate()), is about to send ArmFault to agents: marks the arming and lets go
    // of the gate. Every lock_gate() waits until end_arming(), which takes the gate itself.
    void begin_arming(std::unique_lock<std::mutex>& gate);
    void end_arming();
    // WP-62 (tests): whether the gate is free right now (try_lock), and whether an inject-failure is arming agents.
    bool gate_free_for_testing();
    bool arming_for_testing();
    // WP-44: operations of a group that the broker counts itself (the group "exception-action"); callers hold the gate (lock_gate()) for begin.
    void begin_operation(const char* group);
    // WP-62: how long inject-failure and the end of an operation wait for an agent's answer to ArmFault (10 s; tests set less).
    std::uint32_t agent_timeout_ms() const noexcept { return agent_timeout_ms_.load(); }
    void set_agent_timeout_for_testing(std::uint32_t ms) noexcept { agent_timeout_ms_.store(ms); }
    void end_operation(const char* group);
    bool operation_running(const char* group) const;

    // WP-44: persistent arming. set_state_file names the file (empty: none, `persist` is refused); load_state arms what the file
    // holds (a broken file is renamed aside and reported, CML5984). Both are called once, at start.
    void set_state_file(std::string path);
    bool has_state_file() const;
    std::vector<Diag> load_state();

    // The diagnostic an injected failure of `stage` carries.
    static Diag make_diag(ipc::fault::Stage stage);

private:
    struct Arming {
        std::uint32_t remaining = 0;
        std::optional<std::uint32_t> pid;
        bool persist = false;  // WP-44
    };
    // WP-44: writes the persisted armings (mutex_ held); a failure is logged (CML5984) and returned.
    std::optional<Diag> save_locked();
    bool any_persisted_locked() const;

    mutable std::mutex mutex_;
    std::mutex gate_;  // R-51
    std::atomic<std::uint32_t> agent_timeout_ms_{10000};  // WP-62
    std::condition_variable gate_cv_;  // WP-62: lock_gate() waits on it while arming_
    bool arming_ = false;  // WP-62: under gate_; an inject-failure sends ArmFault without the gate
    std::array<Arming, ipc::fault::kStageCount> armed_{};
    std::array<std::set<std::uint32_t>, ipc::fault::kStageCount> agent_armed_{};  // WP-43
    std::array<std::set<std::uint32_t>, ipc::fault::kStageCount> agent_persist_{};  // WP-44: the records of agent_armed_ that persist
    std::vector<std::pair<std::string, int>> operations_;  // WP-44: running operations per group
    std::string state_file_;  // WP-44
    bool state_written_ = false;  // the file exists (written or loaded by this broker)
};

// Control command `inject-failure` {stage, pid?, count?, persist?} -> {stage, armed, count, side, processes, persist}; {"stage":"none"} disarms
// every stage in the broker and in the agents (all, or `pid`'s). CML5960 for a bad request, CML5961 when no agent has that
// pid, CML5962 when the agent refuses.
Result<ipc::json::Value> inject_failure(ReloadService& service, const ipc::json::Value& args);

// WP-43: the end of a restart (group "restart") or a revert (group "revert") of process `pid`. Every stage of the group still armed for it is
// disarmed, in the broker and in the agent, whether it fired or not, so an arming never carries over to a later operation. `outcome` is the
// text of the operation's diagnostics (an agent stage whose id appears in it fired). Returns the names of the stages disarmed unused; the
// operation's answer lists them as `injection_disarmed`.
// `agent_alive` false: the process is gone (a restart terminated it): its agent armings are only forgotten.
// WP-67 (R-74): an agent stage that did not fire and whose ArmFault(0) is not answered, is refused or cannot be sent keeps its record (see
// the top of the file); it is still listed as unused for this operation.
std::vector<std::string> finish_injection(ReloadService& service, const char* group, std::uint32_t pid, const std::string& outcome, bool agent_alive = true);

// WP-44: `injection_disarmed` for an answer: the names as a JSON array (nothing is set when there are none).
void set_injection_disarmed(ipc::json::Value& result, const std::vector<std::string>& unused);

// Control command `fault-stages` -> {stages:[name...], details:[{name, side, id, where, group}]} in pipeline order (the reload's stages,
// then WP-43's restart and revert stages, then WP-44's crash-handler and watcher stages).
ipc::json::Value fault_stages();

}  // namespace cml::core
