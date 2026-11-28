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
//   * R-51: the operations with an end-of-operation cleanup (restart, revert, exception-action, a compile-on-save batch) start
//     under the gate (lock_gate()), and inject_failure makes its busy check and its records under it, so an arming never falls
//     between an operation's start and its end unrecorded. Each operation runs its cleanup (finish_injection) before it lets go of
//     its run lock.
//   * WP-62 (R-70): the gate is held for that bookkeeping only, never while a message goes to an agent, and never for an agent's
//     round trip: an operation waits only for the records, never for an agent that is slow to answer an inject-failure.
//     The inject-failure commands themselves (arm and {"stage":"none"}) are serialised by the command lock (lock_command()),
//     which a command holds across its ArmFault round trips; so a later command's ArmFault never overtakes an earlier one's in
//     an agent. Operations never take it.
//     An agent record whose ArmFault is still on its way is pending. An operation that ends meanwhile does not send its own
//     ArmFault(0), which could overtake the ArmFault(1) in flight: it hands the record back (take_agent_record: Pending), and the
//     command, once the agent has answered, disarms the stage itself (settle_agent_armed). So no agent is left armed without a
//     record.
//     Lock order: the command lock, then the gate, then FaultInjector's own mutex; a link's send lock only under the command lock,
//     never under the gate.
//     INVARIANT: never call lock_command(), lock_gate(), inject_failure, or an operation that takes the gate (restart, revert, an
//     exception action, a compile-on-save batch) from code that runs under an AgentLink send lock, that is from inside a link's
//     SendFn. A command holding the command lock may be waiting for that send lock. The broker's only SendFn is a pipe write; the
//     unit tests' scripted agents run their gate-taking hooks on threads of their own, after the send has returned.

#include <array>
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
    // WP-62: a new record is pending until settle_agent_armed (the agent has answered the command's ArmFault).
    void note_agent_armed(ipc::fault::Stage stage, std::uint32_t pid, bool persist = false);
    // Drops the record, pending or not, and says whether there was one (a command's undo; tests).
    bool take_agent_armed(ipc::fault::Stage stage, std::uint32_t pid);
    // WP-62: the end of an operation takes its record. Armed: the operation disarms the stage in the agent. Pending: the command
    // that arms it has not had the agent's answer; the record is handed back to that command (settle_agent_armed returns false)
    // and the operation sends nothing.
    enum class AgentRecord { None, Armed, Pending };
    AgentRecord take_agent_record(ipc::fault::Stage stage, std::uint32_t pid);
    // WP-62: the command that noted the record has the agent's answer. True: the record stands. False: an operation's end took it
    // meanwhile (or the process went away), and the command must disarm the stage in the agent itself.
    bool settle_agent_armed(ipc::fault::Stage stage, std::uint32_t pid);
    // R-51: process `pid` has exited (ReloadService::detach asks the process host): its records, persisted ones included, are dropped,
    // so a new process that reuses the pid never reports them.
    void forget_process(std::uint32_t pid);
    bool has_process_records(std::uint32_t pid) const;
    // WP-44: {"stage":"none","pid":N}: the broker stages armed for N and N's agent records; armings without a pid (they apply to every
    // process) and those of other processes stay, and so do their persisted entries.
    void disarm_process(std::uint32_t pid);
    // WP-44: a broker stage armed for `pid`, or a record of it.
    bool armed_for_process(std::uint32_t pid) const;

    // R-51: see the top of the file. Taken by inject_failure for its busy check and records, and by the operations while they
    // start; held for that bookkeeping only (WP-62: never across a message to an agent). Never call it under an AgentLink send lock.
    std::unique_lock<std::mutex> lock_gate();
    // WP-62: serialises the inject-failure commands, held across their ArmFault round trips; taken before the gate, never by an
    // operation, never under a send lock (see the top of the file).
    std::unique_lock<std::mutex> lock_command();
    // WP-62 (tests): whether the gate, and the command lock, are free right now (try_lock).
    bool gate_free_for_testing();
    bool command_free_for_testing();
    // WP-44: operations of a group that the broker counts itself (the group "exception-action"); callers hold the gate (lock_gate()) for begin.
    void begin_operation(const char* group);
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
    std::mutex command_;  // WP-62: the inject-failure commands, one at a time (lock_command)
    std::mutex gate_;  // R-51
    std::array<Arming, ipc::fault::kStageCount> armed_{};
    std::array<std::set<std::uint32_t>, ipc::fault::kStageCount> agent_armed_{};  // WP-43
    std::array<std::set<std::uint32_t>, ipc::fault::kStageCount> agent_persist_{};  // WP-44: the records of agent_armed_ that persist
    std::array<std::set<std::uint32_t>, ipc::fault::kStageCount> agent_pending_{};  // WP-62: records whose ArmFault is on its way
    std::array<std::set<std::uint32_t>, ipc::fault::kStageCount> agent_handed_back_{};  // WP-62: pending records an operation's end took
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
std::vector<std::string> finish_injection(ReloadService& service, const char* group, std::uint32_t pid, const std::string& outcome, bool agent_alive = true);

// WP-44: `injection_disarmed` for an answer: the names as a JSON array (nothing is set when there are none).
void set_injection_disarmed(ipc::json::Value& result, const std::vector<std::string>& unused);

// Control command `fault-stages` -> {stages:[name...], details:[{name, side, id, where, group}]} in pipeline order (the reload's stages,
// then WP-43's restart and revert stages, then WP-44's crash-handler and watcher stages).
ipc::json::Value fault_stages();

}  // namespace cml::core
