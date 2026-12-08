#pragma once
#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include "latency_counter.h"
#include "resource_control.pb.h"
#include "resource_db.h"
#include "scheduler.h"
#include "session_manager.h"
#include "monitor_manager.h"
#include "tls_config.h"

class GrpcHostServer;

// Host Agent: the central control-plane server, now driven entirely by
// gRPC (HostControlService) instead of a raw TCP listen socket.
//
//   API Gateway          -> GrpcHostServer (owned here) dispatches each RPC
//                           straight into the matching method below
//   Resource Scheduler    -> Scheduler member
//   Resource Database     -> ResourceDB member
//   RDMA Session Manager   -> SessionManager member (one GrpcNodeClient per
//                           registered node, used to call AllocateOnNode/
//                           FreeOnNode on that Node Agent)
//   Monitoring Manager     -> MonitorManager member (heartbeat timeout ->
//                           node failure detection, unchanged)
//
// Security Manager note: this reference implementation uses
// grpc::InsecureServerCredentials(); swapping in
// grpc::SslServerCredentials()/token-based ServerContext auth is the
// natural extension point for a production deployment.
class HostAgent {
public:
    explicit HostAgent(int grpc_port, const TlsConfig& tls = {});
    ~HostAgent();

    bool start();
    void stop();

    rdma_resource::NodeRegisterReply register_node(const rdma_resource::NodeRegisterRequest& req);
    rdma_resource::HeartbeatReply handle_heartbeat(const rdma_resource::HeartbeatRequest& req);

    rdma_resource::ResourceAllocReply allocate_resource(const rdma_resource::ResourceAllocRequest& req);
    rdma_resource::ResourceFreeReply free_resource(const rdma_resource::ResourceFreeRequest& req);
    rdma_resource::ResourceStatusReply get_status(const rdma_resource::ResourceStatusRequest& req);
    rdma_resource::AllocationQueryReply query_allocation(const rdma_resource::AllocationQueryRequest& req);
    rdma_resource::AllocationFailureAck report_allocation_failure(const rdma_resource::AllocationFailureReport& req);
    rdma_resource::GetSchedulerDecisionsReply get_scheduler_decisions(const rdma_resource::GetSchedulerDecisionsRequest& req);

    // WBS 10.1: normally invoked only via MonitorManager's heartbeat-timeout
    // callback (constructor wires it up below) -- public (same shape as
    // AcceleratorSessionManager::reap_idle_sessions()) so WBS 16.4's tests
    // can simulate "the Host already declared this node dead" without
    // waiting out a real HEARTBEAT_TIMEOUT_MS.
    void on_node_down(int node_id);

    // WBS 16.4 test support: allocate_resource(GPU) forwards to the real
    // node over gRPC (AllocateOnNode) before it ever touches db_, so it
    // can't be exercised in a unit test without a live node_agent. This
    // inserts a GPU allocation directly into the allocations table (same
    // end state register_node()'s preserve-vs-reset logic actually reads)
    // without that round-trip -- narrow and test-only on purpose, not a
    // general ResourceDB accessor.
    int add_gpu_allocation_for_test(int node_id, int count);

    // PAT-01 Round 4 R4-01 fix test support: register_node()'s sweep now
    // requires a live cross-check against the real Node (SessionManager ->
    // GrpcNodeClient::query_held_allocations(), a real network RPC) before
    // removing any ACTIVE allocation -- this test file deliberately runs
    // HostAgent without any real gRPC servers (see its own header comment),
    // so this stands in for that RPC's answer. The function takes
    // (previous_node_id, reply-to-fill) and returns whether the "live
    // check" should be treated as a reachable, authoritative answer (same
    // contract as SessionManager::query_held_allocations() returning true
    // with reply.status()==STATUS_OK). nullptr (the default) means "use the
    // real SessionManager RPC", exactly like production.
    void set_live_cross_check_for_test(
        std::function<bool(int, rdma_resource::QueryHeldAllocationsReply&)> fn);

private:
    int grpc_port_;
    TlsConfig tls_;
    std::atomic<bool> running_{false};

    ResourceDB db_;
    Scheduler scheduler_;
    MonitorManager monitor_;
    SessionManager sessions_;
    std::unique_ptr<GrpcHostServer> grpc_server_;

    // WBS 12.2 Red Team R2-01: closes the TOCTOU between "check
    // idempotency_key" and "insert the new allocation under that key" in
    // allocate_resource() -- without this, concurrent requests sharing a
    // fresh idempotency_key could all see "no existing allocation" and each
    // provision a separate one. Only serializes requests that share the same
    // key; unrelated keys/non-idempotent requests are never blocked by this.
    std::mutex idempotency_mutex_;
    std::condition_variable idempotency_cv_;
    std::set<std::string> idempotency_inflight_;

    // Shared by allocate_resource() and the WBS 10.2 failover path in
    // on_node_down(): selects a node via scheduler_, forwards AllocateOnNode,
    // and on success transitions the new AllocationInfo to ACTIVE and debits
    // node capacity -- the exact bookkeeping allocate_resource() used to do
    // inline (docs/architecture/automatic-failover.md §2). Returns false (and
    // fills out_error) if no node could satisfy the request or the chosen
    // node rejected it; out_alloc is only valid when this returns true.
    bool provision_on_best_node(ResourceType type, uint64_t amount, const std::string& idempotency_key,
                                 AllocationInfo& out_alloc, std::string& out_error);

    // Web Monitoring Plane Monitor 기능: allocate_resource()/free_resource() 전체 호출
    // 시간(idempotency 대기 + Node 왕복 포함) -- AcceleratorLiveTelemetry.execute_count와
    // 동일한 "누적값, 델타는 조회쪽에서 계산" 관례. get_status()가 ResourceStatusReply.
    // host_telemetry로 그대로 노출한다.
    LatencyCounter allocate_latency_;
    LatencyCounter free_latency_;

    // See set_live_cross_check_for_test() above.
    std::function<bool(int, rdma_resource::QueryHeldAllocationsReply&)> live_cross_check_for_test_;
};
