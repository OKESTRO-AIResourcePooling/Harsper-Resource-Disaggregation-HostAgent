#include "grpc_host_server.h"
#include "host_agent.h"
#include "tls_util.h"
#include "peer_identity.h"
#include "resource_control.grpc.pb.h"
#include "log.h"
#include <grpcpp/grpcpp.h>

// NOTE: no `using namespace rdma_resource;` -- see host_agent.cpp for why
// (collides with the internal `enum class ResourceType`).

namespace {
constexpr const char* kDenied = "unauthorized: mTLS peer identity does not permit this RPC";
}

// RPC-level authorization (WBS 11.1/11.2, docs/architecture/
// grpc-authorization.md §3.3): Node-only RPCs require the mTLS peer cert's
// CN to be "rdma-node", Client-only RPCs require "rdma-client". A no-op
// when mTLS is disabled (peer_identity::authorize short-circuits).
struct GrpcHostServer::Impl : public rdma_resource::HostControlService::Service {
    HostAgent& agent;
    TlsConfig tls;
    std::unique_ptr<grpc::Server> server;

    Impl(HostAgent& a, const TlsConfig& t) : agent(a), tls(t) {}

    grpc::Status RegisterNode(grpc::ServerContext* ctx, const rdma_resource::NodeRegisterRequest* req,
                               rdma_resource::NodeRegisterReply* reply) override {
        if (!peer_identity::authorize(ctx, tls.enabled(), "rdma-node", "RegisterNode", "GrpcHostServer"))
            return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, kDenied);
        *reply = agent.register_node(*req);
        return grpc::Status::OK;
    }

    grpc::Status SendHeartbeat(grpc::ServerContext* ctx, const rdma_resource::HeartbeatRequest* req,
                                rdma_resource::HeartbeatReply* reply) override {
        if (!peer_identity::authorize(ctx, tls.enabled(), "rdma-node", "SendHeartbeat", "GrpcHostServer"))
            return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, kDenied);
        *reply = agent.handle_heartbeat(*req);
        return grpc::Status::OK;
    }

    grpc::Status AllocateResource(grpc::ServerContext* ctx, const rdma_resource::ResourceAllocRequest* req,
                                   rdma_resource::ResourceAllocReply* reply) override {
        if (!peer_identity::authorize(ctx, tls.enabled(), "rdma-client", "AllocateResource", "GrpcHostServer"))
            return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, kDenied);
        *reply = agent.allocate_resource(*req);
        return grpc::Status::OK;
    }

    grpc::Status FreeResource(grpc::ServerContext* ctx, const rdma_resource::ResourceFreeRequest* req,
                               rdma_resource::ResourceFreeReply* reply) override {
        if (!peer_identity::authorize(ctx, tls.enabled(), "rdma-client", "FreeResource", "GrpcHostServer"))
            return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, kDenied);
        *reply = agent.free_resource(*req);
        return grpc::Status::OK;
    }

    grpc::Status GetResourceStatus(grpc::ServerContext* ctx, const rdma_resource::ResourceStatusRequest* req,
                                    rdma_resource::ResourceStatusReply* reply) override {
        // Also allows "rdma-monitor" (WBS MON-01/17 Web Monitoring Plane backend) --
        // read-only RPC, safe to share with the mutating client role's check-list.
        if (!peer_identity::authorize_any(ctx, tls.enabled(), {"rdma-client", "rdma-monitor"},
                                           "GetResourceStatus", "GrpcHostServer"))
            return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, kDenied);
        *reply = agent.get_status(*req);
        return grpc::Status::OK;
    }

    grpc::Status QueryAllocation(grpc::ServerContext* ctx, const rdma_resource::AllocationQueryRequest* req,
                                  rdma_resource::AllocationQueryReply* reply) override {
        if (!peer_identity::authorize_any(ctx, tls.enabled(), {"rdma-client", "rdma-monitor"},
                                           "QueryAllocation", "GrpcHostServer"))
            return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, kDenied);
        *reply = agent.query_allocation(*req);
        return grpc::Status::OK;
    }

    grpc::Status ReportAllocationFailure(grpc::ServerContext* ctx, const rdma_resource::AllocationFailureReport* req,
                                          rdma_resource::AllocationFailureAck* reply) override {
        if (!peer_identity::authorize(ctx, tls.enabled(), "rdma-node", "ReportAllocationFailure", "GrpcHostServer"))
            return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, kDenied);
        *reply = agent.report_allocation_failure(*req);
        return grpc::Status::OK;
    }

    grpc::Status GetSchedulerDecisions(grpc::ServerContext* ctx, const rdma_resource::GetSchedulerDecisionsRequest* req,
                                        rdma_resource::GetSchedulerDecisionsReply* reply) override {
        // Read-only (WBS MON-06/MON-01/17) -- same two roles as GetResourceStatus.
        if (!peer_identity::authorize_any(ctx, tls.enabled(), {"rdma-client", "rdma-monitor"},
                                           "GetSchedulerDecisions", "GrpcHostServer"))
            return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, kDenied);
        *reply = agent.get_scheduler_decisions(*req);
        return grpc::Status::OK;
    }
};

GrpcHostServer::GrpcHostServer(HostAgent& agent, const TlsConfig& tls)
    : impl_(std::make_unique<Impl>(agent, tls)) {}

GrpcHostServer::~GrpcHostServer() {
    stop();
}

bool GrpcHostServer::start(int port) {
    std::string addr = "0.0.0.0:" + std::to_string(port);
    grpc::ServerBuilder builder;
    try {
        builder.AddListeningPort(addr, tls_util::server_creds(impl_->tls));
    } catch (const std::exception& e) {
        LOG_ERROR("GrpcHostServer", "TLS setup failed: " << e.what());
        return false;
    }
    builder.RegisterService(impl_.get());

    impl_->server = builder.BuildAndStart();
    if (!impl_->server) {
        LOG_ERROR("GrpcHostServer", "failed to start HostControlService on " << addr);
        return false;
    }
    LOG_INFO("GrpcHostServer", "HostControlService listening on " << addr
             << (impl_->tls.enabled() ? " (mTLS)" : " (INSECURE)"));
    return true;
}

void GrpcHostServer::stop() {
    if (impl_ && impl_->server) {
        impl_->server->Shutdown();
        impl_->server.reset();
    }
}
