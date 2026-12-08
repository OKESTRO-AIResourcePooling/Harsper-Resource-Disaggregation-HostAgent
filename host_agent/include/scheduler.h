#pragma once
#include "resource_db.h"
#include "resource_type.h"
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

// One candidate Node's outcome within a single scheduling decision (WBS
// MON-06, docs/architecture/scheduler-decision-logging.md). rejected==true
// means it never reached scoring (reject_reason explains why); the score
// fields are only meaningful when rejected==false.
struct SchedulerCandidateRecord {
    int node_id = -1;
    bool rejected = false;
    std::string reject_reason; // empty unless rejected
    double capacity_score = 0.0;
    double topology_score = 0.0;
    double score = 0.0;
};

struct SchedulerDecisionRecord {
    uint64_t decision_id = 0;
    int64_t timestamp_ms = 0;
    ResourceType requested_type = ResourceType::MEMORY;
    uint64_t requested_amount = 0;
    std::vector<SchedulerCandidateRecord> candidates;
    int selected_node_id = -1; // -1 if nothing satisfied the request
};

// Thread-safe bounded history of scheduling decisions. Same "small mutex
// around a simple container" pattern as ResourceMonitor/ResourceDB -- no new
// concurrency model, so this does not trigger the RDMA-lifecycle Red/Blue
// requirement (docs/architecture/scheduler-decision-logging.md §5).
class SchedulerDecisionLog {
public:
    void record(SchedulerDecisionRecord rec);

    // Most recent first. Returns at most `limit` records (all of them if
    // limit == 0 or exceeds the current count).
    std::vector<SchedulerDecisionRecord> recent(size_t limit = 0) const;

private:
    mutable std::mutex mutex_;
    std::deque<SchedulerDecisionRecord> history_;
    uint64_t next_decision_id_ = 1;
};

// WBS 9.4: minimal policy extension point. Candidates passed to score() have
// already cleared the hard alive/capacity filter in Scheduler::select_node()
// -- a policy only ranks survivors, it never decides who is eligible.
// docs/architecture/weighted-scheduler.md §3.4/§4 originally deferred this
// (Ponytail: "do not introduce an interface with one implementation unless a
// concrete design reason exists") until a caller actually needed to swap the
// scoring strategy; that need now exists (WBS 9.4), so the existing weighted
// formula moves behind this interface unchanged -- no new production policy
// is invented just to fill the second slot (see WeightedCapacityTopologyPolicy
// below, still the only one Scheduler is ever constructed with by default).
struct SchedulerPolicyScore {
    double capacity_score = 0.0;
    double topology_score = 0.0;
    double score = 0.0;
};

class SchedulerPolicy {
public:
    virtual ~SchedulerPolicy() = default;

    // avail: this node's available amount for the requested resource type.
    // max_avail: the largest avail among all surviving candidates for this
    // request (for capacity-style normalization); always >= avail.
    virtual SchedulerPolicyScore score(const NodeInfo& node, uint64_t avail, uint64_t max_avail) const = 0;
};

// The production policy (WBS 9.1/9.2/9.3) -- unchanged formula:
//   score = W_CAPACITY*capacity_score + W_TOPOLOGY*topology_score
// capacity_score is a normalized best-fit (same ranking as the old plain
// best-fit when topology ties, which it always does today -- no node has
// any GPU yet). topology_score rewards a node whose RDMA NIC(s) and PCI
// accelerator(s) share a NUMA node (WBS 14.1 AcceleratorTopology); it is a
// neutral 0.5 for every node with no accelerators, so it never changes
// today's ranking until GPUs actually exist somewhere.
class WeightedCapacityTopologyPolicy : public SchedulerPolicy {
public:
    SchedulerPolicyScore score(const NodeInfo& node, uint64_t avail, uint64_t max_avail) const override;
};

// Resource Scheduler: picks which Node should serve a given allocation
// request, using an injectable SchedulerPolicy (WeightedCapacityTopologyPolicy
// by default) to rank the nodes that survive the hard alive/capacity filter.
class Scheduler {
public:
    explicit Scheduler(ResourceDB& db, std::unique_ptr<SchedulerPolicy> policy = std::make_unique<WeightedCapacityTopologyPolicy>());

    // Returns the chosen node_id, or -1 if no node currently satisfies the request.
    int select_node(ResourceType type, uint64_t size_or_count);

    // WBS MON-06: read access to the decision history (used by the Monitoring
    // Plane's GetSchedulerDecisions RPC and resource_client --scheduler-decisions).
    const SchedulerDecisionLog& decision_log() const { return decision_log_; }

private:
    ResourceDB& db_;
    std::unique_ptr<SchedulerPolicy> policy_;
    SchedulerDecisionLog decision_log_;
};
