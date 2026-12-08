#pragma once
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include "resource_control.pb.h"
#include "tls_config.h"

class GrpcNodeClient;

// Tracks the gRPC client Host Agent uses to reach each registered Node
// Agent's NodeControlService (AllocateOnNode / FreeOnNode).
//
// This replaces the previous TCP persistent-socket/reader-thread session
// model: a gRPC channel is itself a persistent, multiplexed HTTP/2
// connection managed by the gRPC runtime, so there is no need for an
// application-level reader thread or request/response correlation anymore
// -- each call below is a plain blocking unary RPC that returns the reply
// (or false on transport failure/timeout).
class SessionManager {
public:
    void configure_tls(const TlsConfig& tls) { tls_ = tls; } // call once before any register_node
    void register_node(int node_id, const std::string& node_ip, int node_grpc_port);
    void remove_node(int node_id);
    bool has_node(int node_id);

    bool allocate_on_node(int node_id, const rdma_resource::NodeAllocRequest& req,
                          rdma_resource::NodeAllocReply& reply, int timeout_ms = 5000);
    bool free_on_node(int node_id, const rdma_resource::NodeFreeRequest& req,
                      rdma_resource::NodeFreeReply& reply, int timeout_ms = 5000);
    // PAT-01 Round 4 R4-01 fix (docs/verification/accelerator-session-safe-reclaim/
    // round-4-security.md): live cross-check used by HostAgent::register_node()'s
    // sweep -- routes through the SAME client instance (and thus the SAME
    // already-on-record ip:port) this node_id has always used, never one
    // freshly built from a just-received RegisterNode request.
    bool query_held_allocations(int node_id, rdma_resource::QueryHeldAllocationsReply& reply,
                                 int timeout_ms = 3000);

private:
    std::mutex mutex_;
    std::map<int, std::shared_ptr<GrpcNodeClient>> clients_;
    TlsConfig tls_;
};
