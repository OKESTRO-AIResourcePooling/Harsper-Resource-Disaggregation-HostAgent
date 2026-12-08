#include "session_manager.h"
#include "grpc_node_client.h"
#include "log.h"

void SessionManager::register_node(int node_id, const std::string& node_ip, int node_grpc_port) {
    auto client = std::make_shared<GrpcNodeClient>(node_ip, node_grpc_port, tls_);
    std::lock_guard<std::mutex> lk(mutex_);
    clients_[node_id] = client;
    LOG_INFO("SessionManager", "gRPC client ready for node_id=" << node_id
             << " target=" << node_ip << ":" << node_grpc_port);
}

void SessionManager::remove_node(int node_id) {
    std::lock_guard<std::mutex> lk(mutex_);
    clients_.erase(node_id);
}

bool SessionManager::has_node(int node_id) {
    std::lock_guard<std::mutex> lk(mutex_);
    return clients_.find(node_id) != clients_.end();
}

bool SessionManager::allocate_on_node(int node_id, const rdma_resource::NodeAllocRequest& req,
                                       rdma_resource::NodeAllocReply& reply, int timeout_ms) {
    std::shared_ptr<GrpcNodeClient> client;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = clients_.find(node_id);
        if (it == clients_.end()) {
            LOG_ERROR("SessionManager", "allocate_on_node: no gRPC client for node_id=" << node_id);
            return false;
        }
        client = it->second;
    }
    return client->allocate_on_node(req, reply, timeout_ms);
}

bool SessionManager::free_on_node(int node_id, const rdma_resource::NodeFreeRequest& req,
                                   rdma_resource::NodeFreeReply& reply, int timeout_ms) {
    std::shared_ptr<GrpcNodeClient> client;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = clients_.find(node_id);
        if (it == clients_.end()) {
            LOG_ERROR("SessionManager", "free_on_node: no gRPC client for node_id=" << node_id);
            return false;
        }
        client = it->second;
    }
    return client->free_on_node(req, reply, timeout_ms);
}

bool SessionManager::query_held_allocations(int node_id, rdma_resource::QueryHeldAllocationsReply& reply,
                                             int timeout_ms) {
    std::shared_ptr<GrpcNodeClient> client;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = clients_.find(node_id);
        if (it == clients_.end()) {
            LOG_ERROR("SessionManager", "query_held_allocations: no gRPC client for node_id=" << node_id);
            return false;
        }
        client = it->second;
    }
    return client->query_held_allocations(reply, timeout_ms);
}
