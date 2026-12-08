#include "grpc_node_client.h"
#include "tls_util.h"
#include "log.h"
#include "retry.h"
#include <grpcpp/grpcpp.h>
#include <chrono>

// NOTE: no `using namespace rdma_resource;` -- see grpc_host_client.cpp.

GrpcNodeClient::GrpcNodeClient(const std::string& node_ip, int node_grpc_port, const TlsConfig& tls) {
    std::string target = node_ip + ":" + std::to_string(node_grpc_port);
    channel_ = grpc::CreateChannel(target, tls_util::channel_creds(tls));
    stub_ = rdma_resource::NodeControlService::NewStub(channel_);
    LOG_DEBUG("GrpcNodeClient", "channel created to " << target << (tls.enabled() ? " (mTLS)" : " (insecure)"));
}

GrpcNodeClient::~GrpcNodeClient() = default;

bool GrpcNodeClient::allocate_on_node(const rdma_resource::NodeAllocRequest& req,
                                       rdma_resource::NodeAllocReply& reply, int timeout_ms) {
    grpc::ClientContext ctx;
    ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::milliseconds(timeout_ms));
    grpc::Status status = stub_->AllocateOnNode(&ctx, req, &reply);
    if (!status.ok()) {
        LOG_ERROR("GrpcNodeClient", "AllocateOnNode RPC failed: " << status.error_message());
        return false;
    }
    return true;
}

bool GrpcNodeClient::free_on_node(const rdma_resource::NodeFreeRequest& req,
                                   rdma_resource::NodeFreeReply& reply, int timeout_ms) {
    grpc::ClientContext ctx;
    ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::milliseconds(timeout_ms));
    grpc::Status status = stub_->FreeOnNode(&ctx, req, &reply);
    if (!status.ok()) {
        LOG_ERROR("GrpcNodeClient", "FreeOnNode RPC failed: " << status.error_message());
        return false;
    }
    return true;
}

// PAT-01 Round 4 R4-01 fix (docs/verification/accelerator-session-safe-reclaim/
// round-4-security.md): deliberately uses this GrpcNodeClient instance's own
// channel target -- set once at construction from the Host's own, previously
// trusted node_ip/node_grpc_port record (SessionManager::register_node()),
// never re-pointed at whatever a new, possibly-forged RegisterNode request
// claims -- so a false reply here would require controlling the process
// actually listening at that already-on-record address, not just knowing it.
// R5-03 (Round 5 Blue Team fix, code-confirmed/LOW-MEDIUM): QueryHeldAllocations
// is a pure read (no side effects on retry, same category as RegisterNode/
// SendHeartbeat above) and HostAgent::on_register_node()'s R4-01 live
// cross-check treats ANY failure here (including a transient network blip,
// not just a genuinely-down Node) as fail-safe "skip the sweep this round" --
// with no retry, a single UNAVAILABLE/DEADLINE_EXCEEDED blip let a stale
// allocation outlive a blip that a retry would have ridden out. Wrapping with
// the project's existing idempotent-RPC retry helper (same
// max_attempts/backoff grpc_host_client.cpp already uses for RegisterNode/
// SendHeartbeat) narrows that window without adding a new retry policy or
// touching the fail-safe-on-persistent-failure behavior itself (R4-01's
// "lingering zombie over wrongly-deleted ACTIVE allocation" trade-off is
// preserved -- after 3 attempts, this still returns false and the caller
// still skips the sweep that round, exactly as before).
bool GrpcNodeClient::query_held_allocations(rdma_resource::QueryHeldAllocationsReply& reply, int timeout_ms) {
    grpc::Status status = grpc_retry::call_with_retry([&] {
        grpc::ClientContext ctx;
        ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::milliseconds(timeout_ms));
        rdma_resource::QueryHeldAllocationsRequest req;
        return stub_->QueryHeldAllocations(&ctx, req, &reply);
    });
    if (!status.ok()) {
        LOG_ERROR("GrpcNodeClient", "QueryHeldAllocations RPC failed: " << status.error_message());
        return false;
    }
    return true;
}
