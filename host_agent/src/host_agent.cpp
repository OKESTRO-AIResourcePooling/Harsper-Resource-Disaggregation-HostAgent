#include "host_agent.h"
#include "grpc_host_server.h"
#include "log.h"
#include "config.h"
#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <sys/random.h>
#include <thread>
#include <unordered_set>

// NOTE: deliberately no `using namespace rdma_resource;` here. The proto
// package defines its own `enum ResourceType` (rdma_resource::ResourceType),
// which collides with this project's internal `enum class ResourceType`
// (declared in common/include/resource_type.h, included transitively via
// host_agent.h -> resource_db.h). Pulling the whole rdma_resource namespace
// into scope makes plain `ResourceType` ambiguous. Every proto type below is
// therefore referenced with an explicit `rdma_resource::` qualifier, and the
// two ResourceType enums are given short, unambiguous aliases.
namespace {

using InternalResourceType = ::ResourceType;
using GrpcResourceType = rdma_resource::ResourceType;

InternalResourceType to_internal(GrpcResourceType t) {
    switch (t) {
        case rdma_resource::RESOURCE_MEMORY:
            return InternalResourceType::MEMORY;
        case rdma_resource::RESOURCE_GPU:
            return InternalResourceType::GPU;
        case rdma_resource::RESOURCE_NPU:
            return InternalResourceType::NPU;
        case rdma_resource::RESOURCE_FPGA:
            return InternalResourceType::FPGA;
        case rdma_resource::RESOURCE_CUSTOM_ACCELERATOR:
            return InternalResourceType::CUSTOM;
        case rdma_resource::RESOURCE_NONE:
        default:
            return InternalResourceType::MEMORY;
    }
}

// Reverse of to_internal() -- needed by provision_on_best_node() (WBS 10.2)
// to build a NodeAllocRequest from an InternalResourceType alone (the
// failover path has no original ResourceAllocRequest to read the wire enum
// back out of, unlike allocate_resource()).
GrpcResourceType to_grpc(InternalResourceType t) {
    switch (t) {
        case InternalResourceType::MEMORY: return rdma_resource::RESOURCE_MEMORY;
        case InternalResourceType::GPU:    return rdma_resource::RESOURCE_GPU;
        case InternalResourceType::NPU:    return rdma_resource::RESOURCE_NPU;
        case InternalResourceType::FPGA:   return rdma_resource::RESOURCE_FPGA;
        case InternalResourceType::CUSTOM: return rdma_resource::RESOURCE_CUSTOM_ACCELERATOR;
        default:                          return rdma_resource::RESOURCE_MEMORY;
    }
}

// proto NodeMetadata -> plain NodeMetadata (docs/architecture/node-metadata.md §3.3).
NodeMetadata metadata_from_proto(const rdma_resource::NodeMetadata& p) {
    NodeMetadata m;
    m.hostname = p.hostname();
    m.machine_id = p.machine_id();
    m.primary_mac = p.primary_mac();
    m.rdma_device_guid = p.rdma_device_guid();
    m.os_release = p.os_release();
    m.kernel_version = p.kernel_version();
    m.rack = p.rack();
    m.zone = p.zone();
    m.capabilities.assign(p.capabilities().begin(), p.capabilities().end());
    return m;
}

void metadata_to_proto(const NodeMetadata& m, rdma_resource::NodeMetadata* p) {
    p->set_hostname(m.hostname);
    p->set_machine_id(m.machine_id);
    p->set_primary_mac(m.primary_mac);
    p->set_rdma_device_guid(m.rdma_device_guid);
    p->set_os_release(m.os_release);
    p->set_kernel_version(m.kernel_version);
    p->set_rack(m.rack);
    p->set_zone(m.zone);
    for (const auto& c : m.capabilities) p->add_capabilities(c);
}

// proto AcceleratorTopology -> plain AcceleratorTopology (WBS 14.1).
AcceleratorTopology topology_from_proto(const rdma_resource::AcceleratorTopology& p) {
    AcceleratorTopology t;
    for (const auto& n : p.numa_nodes()) {
        t.numa_nodes.push_back({n.node_id(), n.cpu_list(), n.memory_bytes()});
    }
    for (const auto& a : p.accelerators()) {
        t.accelerators.push_back({a.pci_address(), a.vendor_id(), a.device_id(), a.pci_class(), a.numa_node()});
    }
    for (const auto& r : p.rdma_nics()) {
        t.rdma_nics.push_back({r.device_name(), r.pci_address(), r.numa_node()});
    }
    return t;
}

void topology_to_proto(const AcceleratorTopology& t, rdma_resource::AcceleratorTopology* p) {
    for (const auto& n : t.numa_nodes) {
        auto* out = p->add_numa_nodes();
        out->set_node_id(n.node_id);
        out->set_cpu_list(n.cpu_list);
        out->set_memory_bytes(n.memory_bytes);
    }
    for (const auto& a : t.accelerators) {
        auto* out = p->add_accelerators();
        out->set_pci_address(a.pci_address);
        out->set_vendor_id(a.vendor_id);
        out->set_device_id(a.device_id);
        out->set_pci_class(a.pci_class);
        out->set_numa_node(a.numa_node);
    }
    for (const auto& r : t.rdma_nics) {
        auto* out = p->add_rdma_nics();
        out->set_device_name(r.device_name);
        out->set_pci_address(r.pci_address);
        out->set_numa_node(r.numa_node);
    }
}

// WBS 7.4 (docs/architecture/allocation-idempotency-and-ownership.md §3.2):
// opaque, unguessable per-allocation token. WBS 12.4 Red Team R4-01: this
// used to be a thread_local std::mt19937_64 seeded once from
// std::random_device -- on this platform random_device::operator() returns
// only a 32-bit value, so the "128-bit token" collapsed to 2^32 recoverable
// seeds (Red Team brute-forced a seed from one observed key in ~118s on 32
// threads and predicted the next token). Fixed by reading fresh kernel CSPRNG
// bytes via getrandom(2) on every call -- no seed to recover, no state reused
// across calls or threads.
std::string generate_ownership_key() {
    unsigned char buf[16];
    size_t filled = 0;
    while (filled < sizeof(buf)) {
        ssize_t n = getrandom(buf + filled, sizeof(buf) - filled, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            LOG_ERROR("HostAgent", "getrandom() failed: " << strerror(errno));
            continue;
        }
        filled += static_cast<size_t>(n);
    }
    std::ostringstream oss;
    oss << std::hex << std::setfill('0');
    for (unsigned char b : buf) oss << std::setw(2) << static_cast<unsigned int>(b);
    return oss.str();
}

} // namespace

HostAgent::HostAgent(int grpc_port, const TlsConfig& tls)
    : grpc_port_(grpc_port), tls_(tls), scheduler_(db_), monitor_(db_) {
    monitor_.set_node_down_callback([this](int node_id) { on_node_down(node_id); });
    sessions_.configure_tls(tls_); // Host -> Node channels use the same material
}

HostAgent::~HostAgent() {
    stop();
}

bool HostAgent::start() {
    grpc_server_ = std::make_unique<GrpcHostServer>(*this, tls_);
    if (!grpc_server_->start(grpc_port_)) {
        LOG_ERROR("HostAgent", "failed to start HostControlService on port " << grpc_port_);
        stop();
        return false;
    }
    running_ = true;
    monitor_.start();
    LOG_INFO("HostAgent", "Host Agent ready, HostControlService on 0.0.0.0:" << grpc_port_);
    return true;
}

void HostAgent::stop() {
    // No `if (!running_) return;` guard: see the identical fix/rationale in
    // NodeAgent::stop() (node_agent/src/node_agent.cpp) -- a start() failure
    // path here could in the future acquire a resource before returning
    // false, and this must still release it. monitor_.stop() and
    // grpc_server_->stop() are both safe to call even if the corresponding
    // start was never reached/succeeded.
    running_ = false;
    monitor_.stop();
    if (grpc_server_) grpc_server_->stop();
    LOG_INFO("HostAgent", "stopped");
}

rdma_resource::NodeRegisterReply HostAgent::register_node(const rdma_resource::NodeRegisterRequest& req) {
    // WBS 12.1 Red Team R1-01: node_uuid defaults to a per-MACHINE state file
    // (node_identity.cpp), not per-process, so two node_agents started on the
    // same host without an explicit --node-uuid silently share one uuid. Without
    // this check, add_node() below treats the second one as "the first one
    // restarting" and hands it the first one's alias -- the two live processes
    // then corrupt that alias's SessionManager routing and free_memory
    // bookkeeping with no warning at all. If the existing registration for this
    // uuid is still alive (not yet heartbeat-timed-out) AND the new request comes
    // from a different ip:port, this can't be that same process restarting --
    // reject loudly instead of silently hijacking the alias.
    // WBS 16.4 (docs/architecture/accelerator-session-failure-recovery.md):
    // was this node_uuid already known AND still alive right before this
    // registration? If so, MonitorManager's on_node_down() never fired for
    // it (that's the only thing that sets alive=false) -- the Host's
    // allocations table was never touched for this node, so whatever the
    // Node still holds locally (Accelerator Sessions in particular, WBS
    // 14.4 Red Team Round 2 R2-04) is still completely valid. This must be
    // read BEFORE add_node() below overwrites it.
    bool node_was_known = false;
    bool host_still_considered_it_alive = false;
    int previous_node_id = -1;
    if (!req.node_uuid().empty()) {
        NodeInfo existing;
        node_was_known = db_.get_node_by_uuid(req.node_uuid(), existing);
        if (node_was_known) {
            host_still_considered_it_alive = existing.alive;
            previous_node_id = existing.node_id;
        }
        if (node_was_known && existing.alive &&
            (existing.ip != req.node_ip() || existing.grpc_port != req.node_grpc_port())) {
            LOG_ERROR("HostAgent", "NODE REGISTER REJECTED: node_uuid=" << req.node_uuid()
                      << " already alive as node_id=" << existing.node_id << " at "
                      << existing.ip << ":" << existing.grpc_port << ", but this request comes from "
                      << req.node_ip() << ":" << req.node_grpc_port()
                      << " -- two live node_agent processes sharing one node_uuid "
                      << "(same host, no distinct --node-uuid given?). Refusing to hijack the alias.");
            rdma_resource::NodeRegisterReply reply;
            reply.set_status(rdma_resource::STATUS_ERROR);
            reply.set_message("node_uuid=" + req.node_uuid() + " is already registered and alive "
                               "as a different node_agent process -- pass a distinct --node-uuid");
            return reply;
        }
    }
    // Reaching here with host_still_considered_it_alive==true means ip/port
    // matched too (the hijack check above would have already returned
    // otherwise) -- a genuine same-process reconnect, not a different node
    // stealing the alias.
    bool preserve_allocations = node_was_known && host_still_considered_it_alive;

    NodeInfo info;
    info.ip = req.node_ip();
    info.grpc_port = req.node_grpc_port();
    info.rdma_port = req.node_rdma_port();
    info.total_memory = req.total_memory();
    info.free_memory = req.free_memory() > 0 ? req.free_memory() : req.total_memory();
    info.gpu_count = req.gpu_count();
    info.npu_count = req.npu_count();
    info.fpga_count = req.fpga_count();
    // WBS 16.4: free counts always derived from the allocations table, not
    // blindly reset to "fully free" -- when preserve_allocations==false
    // this naturally comes out to the full count anyway (on_node_down()
    // already removed every allocation for a genuinely dead node, so
    // allocations_for_node() returns nothing), but when preserve_
    // allocations==true this is the fix that makes preservation actually
    // safe: without it, the Host would report this node as fully free while
    // the Node still holds real GPU/NPU/FPGA slots, letting AllocateResource
    // double-book the same device_id to a second client (a genuine
    // cross-tenant safety violation, not just a bookkeeping quirk).
    // PAT-01 Round 3 R3-02 fix (docs/verification/accelerator-session-safe-reclaim/
    // round-3-rdma-failure.md): preserve_allocations==true only means "this
    // Host's own heartbeat monitor never crossed HEARTBEAT_TIMEOUT_MS for this
    // node_uuid" -- it does NOT mean the Node's in-memory allocation state
    // actually survived. A node_agent that was kill -9'd and restarted fast
    // enough to land inside that heartbeat window comes back with a freshly
    // constructed, empty ResourceAllocator/DeviceManager: it knows about ZERO
    // of its pre-crash allocations, while this Host's ResourceDB still carries
    // every one of them ACTIVE -- previously a permanent, client-unfreeable
    // leak (R3-02's reproduction). req.known_alloc_ids() (only populated by an
    // agent_proto_version>=2 node_agent, see config::AGENT_PROTO_VERSION) is
    // what the reconnecting Node actually, currently holds right now -- any
    // ACTIVE allocation this Host still has for that node which is NOT in that
    // set is stale and is swept here with exactly the same accounting
    // FreeResource's success path uses (adjust_capacity + remove_allocation),
    // instead of staying stuck forever. Deliberately scoped to ACTIVE only --
    // RESERVED/RELEASING are mid-flight on some other request right now and
    // are left alone (that request's own completion handles them).
    if (preserve_allocations && req.agent_proto_version() >= 2) {
        std::unordered_set<int> node_known(req.known_alloc_ids().begin(), req.known_alloc_ids().end());
        // PAT-01 Round 4 R4-01 fix (docs/verification/accelerator-session-safe-
        // reclaim/round-4-security.md): this RegisterNode request's own
        // known_alloc_ids is self-reported by whoever sent the RPC -- under
        // this project's no-mTLS baseline that can be anyone who knows this
        // node's uuid/ip/port, not necessarily the real node_agent process.
        // Before sweeping anything, independently ask the genuine Node
        // (dialing the address already on record for previous_node_id via
        // SessionManager -- set at the LAST successful registration, never
        // from this possibly-forged request) what it actually, currently
        // holds. A live, authoritative "no" from the real process is required
        // in addition to the self-reported list before any record is
        // removed; if the live check itself is inconclusive (unreachable,
        // timeout, RPC error), fail safe and sweep nothing this round rather
        // than trust the self-report alone -- a lingering zombie (the pre-
        // R3-02 baseline) is the safe failure mode, a wrongly deleted ACTIVE
        // allocation (R4-01) is not.
        rdma_resource::QueryHeldAllocationsReply live;
        bool live_check_ok = live_cross_check_for_test_
            ? live_cross_check_for_test_(previous_node_id, live)
            : (sessions_.query_held_allocations(previous_node_id, live) &&
               live.status() == rdma_resource::STATUS_OK);
        if (!live_check_ok) {
            LOG_WARN("HostAgent", "NODE REGISTER RECONCILE (R4-01 fix): live cross-check of node_id="
                     << previous_node_id << " (node_uuid=" << req.node_uuid() << ") failed/unreachable -- "
                     << "skipping sweep this round (fail-safe, no record removed without live confirmation)");
        } else {
            std::unordered_set<int> live_known(live.alloc_id().begin(), live.alloc_id().end());
            for (const auto& a : db_.allocations_for_node(previous_node_id)) {
                if (a.state != AllocationState::ACTIVE) continue;
                if (node_known.count(a.alloc_id)) continue;
                if (live_known.count(a.alloc_id)) {
                    LOG_WARN("HostAgent", "NODE REGISTER RECONCILE (R4-01 fix): alloc_id=" << a.alloc_id
                             << " was omitted from the RegisterNode request's known_alloc_ids but the live "
                             << "cross-check to node_id=" << previous_node_id << " confirms the Node still "
                             << "actually holds it -- NOT sweeping (self-reported list looks forged/stale)");
                    continue;
                }
                LOG_WARN("HostAgent", "NODE REGISTER RECONCILE (R3-02 fix, R4-01 cross-checked): alloc_id="
                         << a.alloc_id << " type=" << resource_type_to_str(a.type) << " size=" << a.size
                         << " was ACTIVE on node_id=" << previous_node_id << " but the reconnecting node"
                         << " (node_uuid=" << req.node_uuid() << ") no longer knows about it, confirmed by "
                         << "a live cross-check to the real Node process -- sweeping stale allocation "
                         << "(capacity restored, record removed)");
                db_.adjust_capacity(a.node_id, a.type, static_cast<int64_t>(a.size));
                db_.remove_allocation(a.alloc_id);
            }
        }
    }

    int held_gpu = 0, held_npu = 0, held_fpga = 0;
    if (preserve_allocations) {
        for (const auto& a : db_.allocations_for_node(previous_node_id)) {
            if (a.type == InternalResourceType::GPU) held_gpu += static_cast<int>(a.size);
            else if (a.type == InternalResourceType::NPU) held_npu += static_cast<int>(a.size);
            else if (a.type == InternalResourceType::FPGA) held_fpga += static_cast<int>(a.size);
        }
    }
    info.gpu_free  = std::max(0, info.gpu_count  - held_gpu);
    info.npu_free  = std::max(0, info.npu_count  - held_npu);
    info.fpga_free = std::max(0, info.fpga_count - held_fpga);
    info.metadata = metadata_from_proto(req.metadata());
    info.topology = topology_from_proto(req.topology());
    info.alive = true;

    int node_id = db_.add_node(info, req.node_id(), req.node_uuid());
    sessions_.register_node(node_id, info.ip, info.grpc_port);

    rdma_resource::NodeRegisterReply reply;
    reply.set_status(rdma_resource::STATUS_OK);
    reply.set_message("registered as node_id=" + std::to_string(node_id));
    reply.set_must_release_local_allocations(!preserve_allocations);
    // Closes the gap DEC-004 flagged ("NodeRegisterReply has no field to hand
    // back a re-assigned id"). As of WBS 3.3, when node_uuid is non-empty this
    // alias really can differ from req.node_id() (ResourceDB::add_node()
    // always auto-assigns for a never-seen node_uuid, ignoring the requested
    // int) -- assigned_node_id is how the node learns what it actually got.
    reply.set_assigned_node_id(node_id);

    // Empty node_uuid here means a pre-UUID node_agent -- ResourceDB falls
    // back to the legacy DEC-004 behavior (requested node_id honored as-is)
    // for that case, per add_node()'s doc comment.
    LOG_INFO("HostAgent", "NODE REGISTER SUCCESS node_id=" << node_id << " node_uuid=" << req.node_uuid()
             << " proto_ver=" << req.agent_proto_version()
             << " hostname=" << info.metadata.hostname << " rack=" << info.metadata.rack
             << " zone=" << info.metadata.zone
             << " ip=" << info.ip
             << " grpc_port=" << info.grpc_port << " rdma_port=" << info.rdma_port
             << " mem=" << info.total_memory << " gpu=" << info.gpu_count
             << " npu=" << info.npu_count << " fpga=" << info.fpga_count
             << " numa_nodes=" << info.topology.numa_nodes.size()
             << " pci_accelerators=" << info.topology.accelerators.size()
             << " rdma_nics=" << info.topology.rdma_nics.size()
             << " preserve_allocations=" << preserve_allocations
             << " (gpu_free=" << info.gpu_free << "/" << info.gpu_count << ")");
    return reply;
}

rdma_resource::HeartbeatReply HostAgent::handle_heartbeat(const rdma_resource::HeartbeatRequest& req) {
    rdma_resource::HeartbeatReply reply;
    if (!db_.touch_heartbeat(req.node_id())) {
        LOG_WARN("HostAgent", "heartbeat from unknown node_id=" << req.node_id());
        reply.set_status(rdma_resource::STATUS_NOT_FOUND);
        return reply;
    }

    NodeInfo info;
    if (db_.get_node(req.node_id(), info)) {
        info.free_memory = req.free_memory();
        info.gpu_free = req.gpu_available();
        info.npu_free = req.npu_available();
        info.fpga_free = req.fpga_available();
        // WBS 8.5: snapshot, not a delta -- just overwrite with whatever this
        // heartbeat carried (absent field in an older node_agent -> all-zero
        // message, which is indistinguishable from "really zero", same
        // caveat as every other optional proto field here).
        const auto& rc = req.rdma_counters();
        info.rdma_counters.active_qp = rc.active_qp();
        info.rdma_counters.active_cq = rc.active_cq();
        info.rdma_counters.active_mr = rc.active_mr();
        info.rdma_counters.rx_bytes = rc.rx_bytes();
        info.rdma_counters.tx_bytes = rc.tx_bytes();
        info.rdma_counters.rx_errors = rc.rx_errors();
        info.rdma_counters.tx_discards = rc.tx_discards();
        info.rdma_counters.retry_count = rc.retry_count();

        // WBS 16.2: same snapshot-not-delta handling as rdma_counters above.
        const auto& at = req.accel_telemetry();
        info.accel_telemetry.execute_count = at.execute_count();
        info.accel_telemetry.execute_total_micros = at.execute_total_micros();
        info.accel_telemetry.session_create_count = at.session_create_count();
        info.accel_telemetry.session_create_total_micros = at.session_create_total_micros();
        info.accel_telemetry.asset_register_count = at.asset_register_count();
        info.accel_telemetry.asset_register_total_micros = at.asset_register_total_micros();
        info.accel_telemetry.gpu.clear();
        for (const auto& g : at.gpu()) {
            info.accel_telemetry.gpu.push_back(GpuDeviceTelemetry{
                g.device_id(), g.available(), g.vram_used_bytes(), g.vram_total_bytes(), g.utilization_percent()});
        }
        db_.update_node(info);
    }

    LOG_DEBUG("HostAgent", "HEARTBEAT OK node_id=" << req.node_id() << " free_memory=" << req.free_memory());
    reply.set_status(rdma_resource::STATUS_OK);
    return reply;
}

rdma_resource::ResourceAllocReply HostAgent::allocate_resource(const rdma_resource::ResourceAllocRequest& req) {
    // Web Monitoring Plane Monitor 기능: 전체 호출 시간(idempotency 대기 + Node 왕복 포함)을
    // every return path에서 기록 -- RAII라서 아래 여러 early return 지점에 따로 추가할 필요 없음.
    ScopedLatencyRecorder _latency_rec(allocate_latency_);
    rdma_resource::ResourceAllocReply reply;
    InternalResourceType type = to_internal(req.resource_type());
    uint64_t amount = (type == InternalResourceType::MEMORY) ? req.size() : static_cast<uint64_t>(req.count());
    if (amount == 0) amount = 1;

    // WBS 12.2 Red Team R2-01: serialize concurrent requests that share the
    // same idempotency_key across the whole check-then-provision-then-insert
    // sequence below, so two racing retries of the same request can never
    // both see "no existing allocation" and each provision one. Blocks only
    // callers sharing this exact key -- everything else proceeds unaffected.
    const std::string& idem_key = req.idempotency_key();
    if (!idem_key.empty()) {
        std::unique_lock<std::mutex> lk(idempotency_mutex_);
        idempotency_cv_.wait(lk, [&] { return idempotency_inflight_.count(idem_key) == 0; });
        idempotency_inflight_.insert(idem_key);
    }
    struct InflightGuard {
        HostAgent* self;
        const std::string& key;
        ~InflightGuard() {
            if (key.empty()) return;
            { std::lock_guard<std::mutex> lk(self->idempotency_mutex_); self->idempotency_inflight_.erase(key); }
            self->idempotency_cv_.notify_all();
        }
    } inflight_guard{this, idem_key};

    // WBS 7.4 §3.1: a retried request carrying the same idempotency_key as
    // an allocation that is still active gets that allocation's result back
    // verbatim -- no second allocation, no double capacity deduction.
    if (!req.idempotency_key().empty()) {
        AllocationInfo existing;
        if (db_.get_allocation_by_idempotency_key(req.idempotency_key(), existing)) {
            // WBS 12.1 Red Team R1-02: an idempotency_key only means "this exact
            // request was already handled" -- it must never be used to replay a
            // *different* request's result. Without this check a reused/colliding
            // key silently returns STATUS_OK with a stale, unrelated allocation's
            // remote_addr/rkey/size, which a caller that trusts the reply (instead
            // of re-checking its own request) could write past with an RDMA WRITE.
            if (existing.type != type || existing.size != amount) {
                LOG_ERROR("HostAgent", "ALLOC IDEMPOTENCY KEY CONFLICT idempotency_key=" << req.idempotency_key()
                          << " existing alloc_id=" << existing.alloc_id << " type=" << resource_type_to_str(existing.type)
                          << " size=" << existing.size << " vs requested type=" << resource_type_to_str(type)
                          << " size=" << amount << " -- refusing to replay a mismatched allocation");
                reply.set_status(rdma_resource::STATUS_INVALID_REQUEST);
                reply.set_message("idempotency_key already used for a different resource_type/size request");
                return reply;
            }
            NodeInfo existing_node;
            db_.get_node(existing.node_id, existing_node);
            reply.set_status(rdma_resource::STATUS_OK);
            reply.set_alloc_id(existing.alloc_id);
            reply.set_node_id(existing.node_id);
            reply.set_node_uuid(existing_node.node_uuid);
            reply.set_node_ip(existing_node.ip);
            reply.set_node_rdma_port(existing_node.rdma_port);
            reply.set_node_grpc_port(existing_node.grpc_port); // WBS 14.4 -- see fresh-allocation branch below
            reply.set_remote_addr(existing.remote_addr);
            reply.set_rkey(existing.rkey);
            reply.set_size(existing.size);
            reply.set_ownership_key(existing.ownership_key);
            LOG_INFO("HostAgent", "ALLOC IDEMPOTENT REPLAY idempotency_key=" << req.idempotency_key()
                     << " -> existing alloc_id=" << existing.alloc_id << " (no new allocation made)");
            return reply;
        }
    }

    AllocationInfo alloc;
    std::string error;
    if (!provision_on_best_node(type, amount, req.idempotency_key(), alloc, error)) {
        reply.set_status(alloc.node_id < 0 ? rdma_resource::STATUS_NO_RESOURCE : rdma_resource::STATUS_ERROR);
        reply.set_message(error);
        return reply;
    }

    NodeInfo node_info;
    db_.get_node(alloc.node_id, node_info);

    reply.set_status(rdma_resource::STATUS_OK);
    reply.set_alloc_id(alloc.alloc_id);
    reply.set_node_id(alloc.node_id);
    reply.set_node_uuid(node_info.node_uuid);
    reply.set_node_ip(node_info.ip);
    reply.set_node_rdma_port(node_info.rdma_port);
    // WBS 14.4/14.5 -- type=GPU callers need this to open an
    // AcceleratorControlService.SessionCreate() directly against the node.
    reply.set_node_grpc_port(node_info.grpc_port);
    reply.set_remote_addr(alloc.remote_addr);
    reply.set_rkey(alloc.rkey);
    reply.set_size(amount);
    reply.set_ownership_key(alloc.ownership_key);

    LOG_INFO("HostAgent", "ALLOC SUCCESS alloc_id=" << alloc.alloc_id << " node_id=" << alloc.node_id
             << " type=" << resource_type_to_str(type) << " amount=" << amount
             << " rkey=0x" << std::hex << alloc.rkey << std::dec
             << " remote_addr=0x" << std::hex << alloc.remote_addr << std::dec
             << " trace_id=" << req.trace_id()); // PERF-09, opaque passthrough -- logging only
    return reply;
}

// WBS 10.2 (docs/architecture/automatic-failover.md §2): the exact
// select-node -> forward-to-node -> RESERVED->ACTIVE -> debit-capacity
// sequence allocate_resource() used to do inline, extracted so the failover
// path in on_node_down() can reuse it verbatim instead of duplicating it.
// out_alloc.node_id is left at -1 specifically when no node had capacity
// (vs. a node existing but rejecting the forwarded request), so callers can
// tell the two failure shapes apart without parsing out_error.
bool HostAgent::provision_on_best_node(ResourceType type, uint64_t amount, const std::string& idempotency_key,
                                        AllocationInfo& out_alloc, std::string& out_error) {
    int node_id = scheduler_.select_node(type, amount);
    if (node_id < 0) {
        out_alloc.node_id = -1;
        out_error = std::string("no node has sufficient ") + resource_type_to_str(type) + " resources";
        return false;
    }

    AllocationInfo alloc;
    alloc.node_id = node_id;
    alloc.type = type;
    alloc.size = amount;
    alloc.idempotency_key = idempotency_key;
    int alloc_id = db_.add_allocation(alloc);

    rdma_resource::NodeAllocRequest node_req;
    node_req.set_alloc_id(alloc_id);
    node_req.set_resource_type(to_grpc(type));
    node_req.set_size((type == InternalResourceType::MEMORY) ? amount : 0);
    node_req.set_count((type == InternalResourceType::MEMORY) ? 0 : static_cast<int32_t>(amount));

    rdma_resource::NodeAllocReply node_reply;
    bool ok = sessions_.allocate_on_node(node_id, node_req, node_reply) && node_reply.status() == rdma_resource::STATUS_OK;

    if (!ok) {
        // RESERVED -> [removed]: nothing was ever really granted, so there is
        // no FAILED hop (WBS 6.3, docs/architecture/resource-lifecycle-state-machine.md §3.1).
        db_.remove_allocation(alloc_id);
        out_alloc.node_id = node_id; // a node existed and was tried -- distinct from "no node at all"
        out_error = "node_id=" + std::to_string(node_id) + " rejected allocation: " + node_reply.message();
        LOG_ERROR("HostAgent", "allocation forward to node_id=" << node_id << " failed: " << node_reply.message());
        return false;
    }

    alloc.alloc_id = alloc_id;
    alloc.device_id = -1;
    alloc.remote_addr = node_reply.remote_addr();
    alloc.rkey = node_reply.rkey();
    // RESERVED -> ACTIVE (WBS 6.3): Node has now confirmed the allocation.
    LOG_INFO("HostAgent", "alloc_id=" << alloc_id << " state RESERVED -> ACTIVE");
    alloc.state = AllocationState::ACTIVE;
    alloc.ownership_key = generate_ownership_key(); // WBS 7.4 §3.2 -- required to free this allocation
    db_.update_allocation(alloc);

    // WBS 12.2 Red Team R2-02: single atomic adjustment instead of
    // get_node()-copy-modify-update_node(), which raced with any other
    // concurrent adjustment for the same node_id (lost update).
    db_.adjust_capacity(node_id, type, -static_cast<int64_t>(amount));

    out_alloc = alloc;
    return true;
}

rdma_resource::ResourceFreeReply HostAgent::free_resource(const rdma_resource::ResourceFreeRequest& req) {
    // Web Monitoring Plane Monitor 기능 -- see allocate_resource()'s identical comment.
    ScopedLatencyRecorder _latency_rec(free_latency_);
    rdma_resource::ResourceFreeReply reply;

    AllocationInfo alloc;
    if (!db_.get_allocation(req.alloc_id(), alloc)) {
        reply.set_status(rdma_resource::STATUS_NOT_FOUND);
        reply.set_message("alloc_id=" + std::to_string(req.alloc_id()) + " not found");
        return reply;
    }

    // WBS 6.3: only ACTIVE -> RELEASING is a valid transition for a free --
    // this rejects freeing something still RESERVED (Node hasn't confirmed
    // yet) or already RELEASING (a free already in flight), before even
    // checking ownership. Goes through the authoritative transition table
    // (allocation_state::is_valid_transition) rather than an ad-hoc
    // "== ACTIVE" check, so it stays correct if the table ever changes.
    if (!allocation_state::is_valid_transition(alloc.state, AllocationState::RELEASING)) {
        reply.set_status(rdma_resource::STATUS_INVALID_REQUEST);
        reply.set_message("alloc_id=" + std::to_string(req.alloc_id()) + " is not ACTIVE (state="
                           + allocation_state::to_str(alloc.state) + ")");
        LOG_WARN("HostAgent", "FreeResource rejected: alloc_id=" << req.alloc_id()
                 << " state=" << allocation_state::to_str(alloc.state) << " (must be ACTIVE)");
        return reply;
    }

    // WBS 7.4 §3.2: reject before ever contacting the node -- a caller who
    // doesn't hold the ownership_key issued at allocation time cannot free
    // (or even cause a NodeControlService round-trip for) someone else's
    // allocation, regardless of how they learned the alloc_id.
    if (alloc.ownership_key != req.ownership_key()) {
        reply.set_status(rdma_resource::STATUS_INVALID_REQUEST);
        reply.set_message("ownership_key does not match alloc_id=" + std::to_string(req.alloc_id()));
        LOG_WARN("HostAgent", "FreeResource rejected: ownership_key mismatch for alloc_id=" << req.alloc_id());
        return reply;
    }

    // ACTIVE -> RELEASING (WBS 6.3) before contacting the node.
    LOG_INFO("HostAgent", "alloc_id=" << alloc.alloc_id << " state ACTIVE -> RELEASING");
    alloc.state = AllocationState::RELEASING;
    db_.update_allocation(alloc);

    rdma_resource::NodeFreeRequest node_req;
    node_req.set_alloc_id(alloc.alloc_id);

    rdma_resource::NodeFreeReply node_reply;
    bool ok = sessions_.free_on_node(alloc.node_id, node_req, node_reply) && node_reply.status() == rdma_resource::STATUS_OK;

    if (ok) {
        // WBS 12.2 Red Team R2-02: atomic adjustment, see provision_on_best_node().
        db_.adjust_capacity(alloc.node_id, alloc.type, static_cast<int64_t>(alloc.size));
        db_.remove_allocation(alloc.alloc_id); // RELEASING -> [removed]
        reply.set_status(rdma_resource::STATUS_OK);
        LOG_INFO("HostAgent", "FREE SUCCESS alloc_id=" << req.alloc_id()
                 << " trace_id=" << req.trace_id()); // PERF-09, opaque passthrough -- logging only
    } else {
        // RELEASING -> ACTIVE (WBS 6.3): the Node didn't confirm, so this
        // allocation is still valid -- revert instead of silently leaving
        // it stuck in RELEASING, so a later retry can free it normally.
        LOG_WARN("HostAgent", "alloc_id=" << alloc.alloc_id << " state RELEASING -> ACTIVE (free failed, reverted)");
        alloc.state = AllocationState::ACTIVE;
        db_.update_allocation(alloc);
        reply.set_status(rdma_resource::STATUS_ERROR);
        reply.set_message("node_id=" + std::to_string(alloc.node_id) + " failed to free alloc_id=" + std::to_string(req.alloc_id()));
        LOG_ERROR("HostAgent", "FREE failed alloc_id=" << req.alloc_id());
    }
    return reply;
}

// WBS 7.3 (docs/architecture/node-allocation-failure-reporting.md): Node ->
// Host async failure report -- Node itself discovered that alloc_id is no
// longer valid, outside any Host-initiated RPC. Reuses free_resource()'s
// success-path accounting (restore capacity, drop the allocation record),
// gated by an ownership check: a node_uuid can only report failure for an
// alloc_id actually owned by that node (never trust the caller's alloc_id
// alone -- that would let any caller force-free another node's allocation).
rdma_resource::AllocationFailureAck HostAgent::report_allocation_failure(const rdma_resource::AllocationFailureReport& req) {
    rdma_resource::AllocationFailureAck ack;

    AllocationInfo alloc;
    if (!db_.get_allocation(req.alloc_id(), alloc)) {
        ack.set_status(rdma_resource::STATUS_NOT_FOUND);
        ack.set_message("alloc_id=" + std::to_string(req.alloc_id()) + " not found");
        return ack;
    }

    // WBS 6.3: only ACTIVE -> FAILED is valid here -- checked before the
    // (more expensive) node_uuid ownership lookup below.
    if (!allocation_state::is_valid_transition(alloc.state, AllocationState::FAILED)) {
        ack.set_status(rdma_resource::STATUS_INVALID_REQUEST);
        ack.set_message("alloc_id=" + std::to_string(req.alloc_id()) + " is not ACTIVE (state="
                         + allocation_state::to_str(alloc.state) + ")");
        LOG_WARN("HostAgent", "ReportAllocationFailure rejected: alloc_id=" << req.alloc_id()
                 << " state=" << allocation_state::to_str(alloc.state) << " (must be ACTIVE)");
        return ack;
    }

    NodeInfo node_info;
    if (!db_.get_node(alloc.node_id, node_info) || node_info.node_uuid != req.node_uuid()) {
        ack.set_status(rdma_resource::STATUS_INVALID_REQUEST);
        ack.set_message("node_uuid=" + req.node_uuid() + " does not own alloc_id=" + std::to_string(req.alloc_id()));
        LOG_WARN("HostAgent", "ReportAllocationFailure rejected: node_uuid=" << req.node_uuid()
                 << " does not own alloc_id=" << req.alloc_id() << " (owned by node_id=" << alloc.node_id << ")");
        return ack;
    }

    // WBS 12.2 Red Team R2-02: atomic adjustment, see provision_on_best_node().
    db_.adjust_capacity(alloc.node_id, alloc.type, static_cast<int64_t>(alloc.size));
    // ACTIVE -> FAILED -> [removed] (WBS 6.3) -- no tombstone kept, see design doc §3.3.
    db_.remove_allocation(alloc.alloc_id);

    ack.set_status(rdma_resource::STATUS_OK);
    LOG_WARN("HostAgent", "alloc_id=" << req.alloc_id() << " state ACTIVE -> FAILED -- "
             << "ALLOCATION FAILURE REPORTED node_id=" << alloc.node_id << " node_uuid=" << req.node_uuid()
             << " reason=\"" << req.reason() << "\" -- capacity restored");
    return ack;
}

rdma_resource::ResourceStatusReply HostAgent::get_status(const rdma_resource::ResourceStatusRequest&) {
    rdma_resource::ResourceStatusReply reply;
    for (auto& n : db_.all_nodes()) {
        rdma_resource::NodeStatus* s = reply.add_nodes();
        s->set_node_id(n.node_id);
        s->set_node_uuid(n.node_uuid);
        metadata_to_proto(n.metadata, s->mutable_metadata());
        topology_to_proto(n.topology, s->mutable_topology());
        s->set_node_ip(n.ip);
        s->set_node_grpc_port(n.grpc_port);
        s->set_node_rdma_port(n.rdma_port);
        s->set_total_memory(n.total_memory);
        s->set_free_memory(n.free_memory);
        s->set_gpu_count(n.gpu_free);
        s->set_npu_count(n.npu_free);
        s->set_fpga_count(n.fpga_free);
        s->set_alive(n.alive);
        rdma_resource::RdmaLiveCounters* rc = s->mutable_rdma_counters();
        rc->set_active_qp(n.rdma_counters.active_qp);
        rc->set_active_cq(n.rdma_counters.active_cq);
        rc->set_active_mr(n.rdma_counters.active_mr);
        rc->set_rx_bytes(n.rdma_counters.rx_bytes);
        rc->set_tx_bytes(n.rdma_counters.tx_bytes);
        rc->set_rx_errors(n.rdma_counters.rx_errors);
        rc->set_tx_discards(n.rdma_counters.tx_discards);
        rc->set_retry_count(n.rdma_counters.retry_count);

        rdma_resource::AcceleratorLiveTelemetry* at = s->mutable_accel_telemetry();
        at->set_execute_count(n.accel_telemetry.execute_count);
        at->set_execute_total_micros(n.accel_telemetry.execute_total_micros);
        at->set_session_create_count(n.accel_telemetry.session_create_count);
        at->set_session_create_total_micros(n.accel_telemetry.session_create_total_micros);
        at->set_asset_register_count(n.accel_telemetry.asset_register_count);
        at->set_asset_register_total_micros(n.accel_telemetry.asset_register_total_micros);
        for (const auto& g : n.accel_telemetry.gpu) {
            rdma_resource::GpuDeviceTelemetry* gp = at->add_gpu();
            gp->set_device_id(g.device_id);
            gp->set_available(g.available);
            gp->set_vram_used_bytes(g.vram_used_bytes);
            gp->set_vram_total_bytes(g.vram_total_bytes);
            gp->set_utilization_percent(g.utilization_percent);
        }
    }

    // Web Monitoring Plane Monitor 기능: Host 자신의 Control Plane 소요시간(Node와 무관).
    // Host는 Data Plane에 참여하지 않으므로 여기엔 Data Plane 카운터가 없음(지어내지 않음).
    rdma_resource::HostTelemetry* ht = reply.mutable_host_telemetry();
    auto alloc_snap = allocate_latency_.snapshot();
    ht->set_allocate_count(alloc_snap.count);
    ht->set_allocate_total_micros(alloc_snap.total_micros);
    auto free_snap = free_latency_.snapshot();
    ht->set_free_count(free_snap.count);
    ht->set_free_total_micros(free_snap.total_micros);
    return reply;
}

rdma_resource::AllocationQueryReply HostAgent::query_allocation(const rdma_resource::AllocationQueryRequest& req) {
    rdma_resource::AllocationQueryReply reply;
    AllocationInfo alloc;
    NodeInfo node_info;
    if (db_.get_allocation(req.alloc_id(), alloc) && db_.get_node(alloc.node_id, node_info)) {
        reply.set_status(rdma_resource::STATUS_OK);
        reply.set_alloc_id(alloc.alloc_id);
        reply.set_node_id(alloc.node_id);
        reply.set_node_uuid(node_info.node_uuid);
        reply.set_node_ip(node_info.ip);
        reply.set_node_rdma_port(node_info.rdma_port);
        reply.set_remote_addr(alloc.remote_addr);
        reply.set_rkey(alloc.rkey);
        reply.set_size(alloc.size);
    } else {
        reply.set_status(rdma_resource::STATUS_NOT_FOUND);
    }
    return reply;
}

rdma_resource::GetSchedulerDecisionsReply HostAgent::get_scheduler_decisions(
        const rdma_resource::GetSchedulerDecisionsRequest& req) {
    rdma_resource::GetSchedulerDecisionsReply reply;
    size_t limit = req.limit() > 0 ? static_cast<size_t>(req.limit()) : 0;
    for (const auto& dec : scheduler_.decision_log().recent(limit)) {
        rdma_resource::SchedulerDecisionInfo* info = reply.add_decisions();
        info->set_decision_id(dec.decision_id);
        info->set_timestamp_ms(dec.timestamp_ms);
        info->set_requested_type(to_grpc(dec.requested_type));
        info->set_requested_amount(dec.requested_amount);
        info->set_selected_node_id(dec.selected_node_id);
        for (const auto& c : dec.candidates) {
            rdma_resource::SchedulerCandidateInfo* ci = info->add_candidates();
            ci->set_node_id(c.node_id);
            ci->set_rejected(c.rejected);
            ci->set_reject_reason(c.reject_reason);
            ci->set_capacity_score(c.capacity_score);
            ci->set_topology_score(c.topology_score);
            ci->set_score(c.score);
        }
    }
    return reply;
}

void HostAgent::on_node_down(int node_id) {
    LOG_ERROR("HostAgent", "node_id=" << node_id << " declared DOWN by heartbeat monitor");

    // WBS 16.4: this used to be MonitorManager's job (set right before
    // calling this callback) -- moved here so "declaring a node dead" has
    // exactly one owner instead of being split across two classes (a caller
    // of on_node_down() that forgot this step would otherwise leave
    // register_node()'s WBS 16.4 preserve-vs-reset check reading a stale
    // alive=true and wrongly choosing to preserve allocations this very
    // function is about to remove). Idempotent if MonitorManager (or
    // anything else) already set it.
    db_.set_alive(node_id, false);

    // WBS 10.1 (docs/architecture/node-down-allocation-impact-analysis.md):
    // identify every allocation this node held and in a valid-to-fail state
    // (ACTIVE -- RESERVED/RELEASING are filtered out by is_valid_transition()
    // itself, see design doc §3.1), mark each FAILED (WBS 6.3), and remove it.
    // Node-level capacity counters are deliberately left untouched -- Scheduler
    // already skips !alive nodes, and re-registration overwrites NodeInfo
    // wholesale on recovery (design doc §3.3).
    auto allocs = db_.allocations_for_node(node_id);
    int affected = 0;
    for (auto& a : allocs) {
        if (!allocation_state::is_valid_transition(a.state, AllocationState::FAILED)) continue;
        LOG_ERROR("HostAgent", "alloc_id=" << a.alloc_id << " state " << allocation_state::to_str(a.state)
                 << " -> FAILED (node_id=" << node_id << " down, type=" << resource_type_to_str(a.type)
                 << " size=" << a.size << ")");
        db_.remove_allocation(a.alloc_id);
        ++affected;

        // WBS 10.2 (docs/architecture/automatic-failover.md): best-effort
        // automatic re-provisioning of an equivalent resource on a healthy
        // node. This does NOT make the original caller's old alloc_id/
        // ownership_key valid again (the data is gone with the dead node,
        // design doc §1) -- it only keeps overall cluster capacity from
        // staying degraded. select_node() inside provision_on_best_node()
        // cannot pick node_id itself: MonitorManager already set it
        // alive=false before invoking this callback (monitor_manager.cpp).
        AllocationInfo replacement;
        std::string error;
        if (provision_on_best_node(a.type, a.size, /*idempotency_key=*/"", replacement, error)) {
            LOG_INFO("HostAgent", "FAILOVER: old alloc_id=" << a.alloc_id << " (dead node_id=" << node_id
                     << ") replaced by new alloc_id=" << replacement.alloc_id << " on node_id="
                     << replacement.node_id << " -- note: original caller's credentials are NOT revived,"
                     << " this capacity is available to the next requester");
        } else {
            LOG_ERROR("HostAgent", "FAILOVER FAILED for old alloc_id=" << a.alloc_id << " (dead node_id="
                     << node_id << ", type=" << resource_type_to_str(a.type) << " size=" << a.size
                     << "): " << error);
        }
    }
    if (affected > 0) {
        LOG_ERROR("HostAgent", "node_id=" << node_id << " down: " << affected << " allocation(s) marked FAILED");
    }
}

int HostAgent::add_gpu_allocation_for_test(int node_id, int count) {
    AllocationInfo info;
    info.node_id = node_id;
    info.type = InternalResourceType::GPU;
    info.size = static_cast<uint64_t>(count);
    info.state = AllocationState::ACTIVE;
    return db_.add_allocation(info);
}

void HostAgent::set_live_cross_check_for_test(
        std::function<bool(int, rdma_resource::QueryHeldAllocationsReply&)> fn) {
    live_cross_check_for_test_ = std::move(fn);
}
