#include "scheduler.h"
#include "config.h"
#include "log.h"
#include <algorithm>
#include <chrono>

namespace {

// Fraction of this node's PCI accelerators that share a NUMA node with at
// least one of its RDMA NICs (WBS 9.3, docs/architecture/
// weighted-scheduler.md §3.2). 0.5 (neutral) when the node reports no
// accelerators -- true for every node today (no GPU anywhere yet), so this
// term is a no-op tie across all current candidates until GPUs exist.
double topology_locality_score(const AcceleratorTopology& topo) {
    if (topo.accelerators.empty()) return 0.5;

    size_t colocated = 0;
    for (const auto& acc : topo.accelerators) {
        bool match = acc.numa_node >= 0 &&
            std::any_of(topo.rdma_nics.begin(), topo.rdma_nics.end(),
                        [&](const RdmaNicTopology& nic) {
                            return nic.numa_node >= 0 && nic.numa_node == acc.numa_node;
                        });
        if (match) ++colocated;
    }
    return static_cast<double>(colocated) / static_cast<double>(topo.accelerators.size());
}

} // namespace

SchedulerPolicyScore WeightedCapacityTopologyPolicy::score(const NodeInfo& node, uint64_t avail, uint64_t max_avail) const {
    SchedulerPolicyScore out;
    out.capacity_score = static_cast<double>(avail) / static_cast<double>(std::max<uint64_t>(1, max_avail));
    out.topology_score = topology_locality_score(node.topology);
    out.score = config::SCHED_WEIGHT_CAPACITY * out.capacity_score + config::SCHED_WEIGHT_TOPOLOGY * out.topology_score;
    return out;
}

namespace {

uint64_t avail_for(const NodeInfo& n, ResourceType type) {
    switch (type) {
        case ResourceType::MEMORY: return n.free_memory;
        case ResourceType::GPU:    return static_cast<uint64_t>(n.gpu_free);
        case ResourceType::NPU:    return static_cast<uint64_t>(n.npu_free);
        case ResourceType::FPGA:   return static_cast<uint64_t>(n.fpga_free);
        default:                  return 0;
    }
}

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

} // namespace

void SchedulerDecisionLog::record(SchedulerDecisionRecord rec) {
    std::lock_guard<std::mutex> lk(mutex_);
    rec.decision_id = next_decision_id_++;
    history_.push_back(std::move(rec));
    while (history_.size() > config::SCHEDULER_DECISION_HISTORY_SIZE) {
        history_.pop_front();
    }
}

std::vector<SchedulerDecisionRecord> SchedulerDecisionLog::recent(size_t limit) const {
    std::lock_guard<std::mutex> lk(mutex_);
    size_t count = (limit == 0 || limit > history_.size()) ? history_.size() : limit;
    std::vector<SchedulerDecisionRecord> out;
    out.reserve(count);
    // Most recent first.
    for (auto it = history_.rbegin(); it != history_.rend() && out.size() < count; ++it) {
        out.push_back(*it);
    }
    return out;
}

Scheduler::Scheduler(ResourceDB& db, std::unique_ptr<SchedulerPolicy> policy) : db_(db), policy_(std::move(policy)) {}

int Scheduler::select_node(ResourceType type, uint64_t size_or_count) {
    auto nodes = db_.all_nodes();

    // NodeInfo/heartbeat only track memory/gpu/npu/fpga capacity (what the
    // register/heartbeat wire format reports); CUSTOM accelerator capacity
    // is not advertised to Host at all in this reference implementation, so
    // Host cannot pre-filter on it -- it just picks the first alive node and
    // relies on that node's own DeviceManager to accept/reject the request.
    // Unchanged by WBS 9.x (docs/architecture/weighted-scheduler.md §3.3).
    // Not recorded into decision_log_ either -- that log is specifically
    // about the weighted-score path (WBS MON-06 scope), and this path never
    // computes scores to show.
    if (type == ResourceType::CUSTOM) {
        for (auto& n : nodes) {
            if (n.alive) return n.node_id;
        }
        LOG_WARN("Scheduler", "no alive node available for CUSTOM request");
        return -1;
    }

    // Pass 1: every node, with its outcome (WBS MON-06: rejected ones keep a
    // reason so "Node01 REJECT VRAM insufficient"-style views are possible),
    // plus the max available amount among survivors (for capacity_score
    // normalization).
    std::vector<const NodeInfo*> candidates;
    std::vector<SchedulerCandidateRecord> candidate_records;
    uint64_t max_avail = 0;
    for (auto& n : nodes) {
        SchedulerCandidateRecord rec;
        rec.node_id = n.node_id;
        if (!n.alive) {
            rec.rejected = true;
            rec.reject_reason = "not alive";
        } else if (avail_for(n, type) < size_or_count) {
            rec.rejected = true;
            rec.reject_reason = "insufficient capacity (avail=" + std::to_string(avail_for(n, type)) +
                                 " requested=" + std::to_string(size_or_count) + ")";
        } else {
            candidates.push_back(&n);
            max_avail = std::max(max_avail, avail_for(n, type));
        }
        candidate_records.push_back(std::move(rec));
    }

    // Pass 2: per surviving candidate, score via the injected policy (WBS
    // 9.1/9.2/9.3 formula by default; WBS 9.4 lets a caller swap this in).
    int best_id = -1;
    double best_score = -1.0;
    for (const NodeInfo* n : candidates) {
        SchedulerPolicyScore ps = policy_->score(*n, avail_for(*n, type), max_avail);

        LOG_INFO("Scheduler", "candidate node_id=" << n->node_id << " avail=" << avail_for(*n, type)
                 << " capacity_score=" << ps.capacity_score << " topology_score=" << ps.topology_score
                 << " score=" << ps.score);

        for (auto& rec : candidate_records) {
            if (rec.node_id == n->node_id && !rec.rejected) {
                rec.capacity_score = ps.capacity_score;
                rec.topology_score = ps.topology_score;
                rec.score = ps.score;
                break;
            }
        }

        if (ps.score > best_score) {
            best_score = ps.score;
            best_id = n->node_id;
        }
    }

    if (best_id == -1) {
        LOG_WARN("Scheduler", "no alive node can satisfy request: type=" << resource_type_to_str(type)
                 << " amount=" << size_or_count);
    } else {
        LOG_INFO("Scheduler", "selected node_id=" << best_id << " for type=" << resource_type_to_str(type)
                 << " amount=" << size_or_count << " (score=" << best_score << ")");
    }

    SchedulerDecisionRecord decision;
    decision.timestamp_ms = now_ms();
    decision.requested_type = type;
    decision.requested_amount = size_or_count;
    decision.candidates = std::move(candidate_records);
    decision.selected_node_id = best_id;
    decision_log_.record(std::move(decision));

    return best_id;
}
