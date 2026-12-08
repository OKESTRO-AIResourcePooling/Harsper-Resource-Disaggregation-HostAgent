#include "resource_db.h"

int ResourceDB::add_node(NodeInfo info, int preferred_id, const std::string& node_uuid) {
    std::lock_guard<std::mutex> lk(mutex_);
    int id;

    if (!node_uuid.empty()) {
        auto it = uuid_to_alias_.find(node_uuid);
        if (it != uuid_to_alias_.end()) {
            id = it->second; // known node_uuid -- confirmed restart, reuse its existing alias
        } else {
            id = next_node_id_++; // new node_uuid -- always auto-assign, preferred_id ignored
            uuid_to_alias_[node_uuid] = id;
        }
    } else if (preferred_id > 0) {
        id = preferred_id; // legacy path (DEC-004): always honored, even overwriting a stale
                            // entry with the same id (a Node restart re-registering), since
                            // NodeRegisterReply historically had no field to hand back a
                            // re-assigned id to the node.
        if (id >= next_node_id_) next_node_id_ = id + 1;
    } else {
        id = next_node_id_++;
    }

    info.node_id = id;
    info.node_uuid = node_uuid;
    info.last_heartbeat = std::chrono::steady_clock::now();
    nodes_[id] = info;
    return id;
}

bool ResourceDB::update_node(const NodeInfo& info) {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = nodes_.find(info.node_id);
    if (it == nodes_.end()) return false;
    auto last_hb = it->second.last_heartbeat;
    it->second = info;
    it->second.last_heartbeat = last_hb;
    return true;
}

bool ResourceDB::get_node(int node_id, NodeInfo& out) {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = nodes_.find(node_id);
    if (it == nodes_.end()) return false;
    out = it->second;
    return true;
}

bool ResourceDB::get_node_by_uuid(const std::string& node_uuid, NodeInfo& out) {
    if (node_uuid.empty()) return false;
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = uuid_to_alias_.find(node_uuid);
    if (it == uuid_to_alias_.end()) return false;
    auto node_it = nodes_.find(it->second);
    if (node_it == nodes_.end()) return false; // should not happen; defensive
    out = node_it->second;
    return true;
}

bool ResourceDB::remove_node(int node_id) {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = nodes_.find(node_id);
    if (it == nodes_.end()) return false;
    if (!it->second.node_uuid.empty()) uuid_to_alias_.erase(it->second.node_uuid);
    nodes_.erase(it);
    return true;
}

std::vector<NodeInfo> ResourceDB::all_nodes() {
    std::lock_guard<std::mutex> lk(mutex_);
    std::vector<NodeInfo> v;
    v.reserve(nodes_.size());
    for (auto& kv : nodes_) v.push_back(kv.second);
    return v;
}

std::vector<int> ResourceDB::node_ids() {
    std::lock_guard<std::mutex> lk(mutex_);
    std::vector<int> v;
    v.reserve(nodes_.size());
    for (auto& kv : nodes_) v.push_back(kv.first);
    return v;
}

bool ResourceDB::touch_heartbeat(int node_id) {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = nodes_.find(node_id);
    if (it == nodes_.end()) return false;
    // WBS 12.3 Red Team R3-01: a node already marked dead (on_node_down()
    // already failed over its allocations) must NOT be silently revived by
    // a late/recovered heartbeat -- its node_agent process never learned
    // anything happened and is still holding the now-orphaned MRs/slots.
    // Returning false here reuses handle_heartbeat()'s existing
    // STATUS_NOT_FOUND path, which forces the node through a full
    // register_to_host() (which calls free_all()/release_all() first).
    if (!it->second.alive) return false;
    it->second.last_heartbeat = std::chrono::steady_clock::now();
    return true;
}

void ResourceDB::set_alive(int node_id, bool alive) {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = nodes_.find(node_id);
    if (it != nodes_.end()) it->second.alive = alive;
}

bool ResourceDB::adjust_capacity(int node_id, ResourceType type, int64_t delta) {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = nodes_.find(node_id);
    if (it == nodes_.end()) return false;
    switch (type) {
        case ResourceType::MEMORY: it->second.free_memory = static_cast<uint64_t>(
                                        static_cast<int64_t>(it->second.free_memory) + delta); break;
        case ResourceType::GPU:    it->second.gpu_free  += static_cast<int>(delta); break;
        case ResourceType::NPU:    it->second.npu_free  += static_cast<int>(delta); break;
        case ResourceType::FPGA:   it->second.fpga_free += static_cast<int>(delta); break;
        case ResourceType::CUSTOM: break; // not advertised to Host, see header comment
    }
    return true;
}

int ResourceDB::add_allocation(AllocationInfo info) {
    std::lock_guard<std::mutex> lk(mutex_);
    int id = next_alloc_id_++;
    info.alloc_id = id;
    // state is whatever the caller set (default AllocationState::RESERVED) --
    // this layer does not force a state, unlike the old `active=true` it
    // replaces (WBS 6.3). host_agent.cpp drives the actual transitions.
    allocations_[id] = info;
    if (!info.idempotency_key.empty()) idempotency_to_alloc_[info.idempotency_key] = id;
    return id;
}

bool ResourceDB::update_allocation(const AllocationInfo& info) {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = allocations_.find(info.alloc_id);
    if (it == allocations_.end()) return false;
    it->second = info;
    return true;
}

bool ResourceDB::get_allocation(int alloc_id, AllocationInfo& out) {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = allocations_.find(alloc_id);
    if (it == allocations_.end()) return false;
    out = it->second;
    return true;
}

bool ResourceDB::get_allocation_by_idempotency_key(const std::string& key, AllocationInfo& out) {
    if (key.empty()) return false;
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = idempotency_to_alloc_.find(key);
    if (it == idempotency_to_alloc_.end()) return false;
    auto alloc_it = allocations_.find(it->second);
    if (alloc_it == allocations_.end()) return false; // should not happen; defensive
    out = alloc_it->second;
    return true;
}

bool ResourceDB::remove_allocation(int alloc_id) {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = allocations_.find(alloc_id);
    if (it == allocations_.end()) return false;
    if (!it->second.idempotency_key.empty()) idempotency_to_alloc_.erase(it->second.idempotency_key);
    allocations_.erase(it);
    return true;
}

std::vector<AllocationInfo> ResourceDB::allocations_for_node(int node_id) {
    std::lock_guard<std::mutex> lk(mutex_);
    std::vector<AllocationInfo> v;
    for (auto& kv : allocations_) {
        if (kv.second.node_id == node_id) v.push_back(kv.second);
    }
    return v;
}

std::vector<AllocationInfo> ResourceDB::all_allocations() {
    std::lock_guard<std::mutex> lk(mutex_);
    std::vector<AllocationInfo> v;
    v.reserve(allocations_.size());
    for (auto& kv : allocations_) v.push_back(kv.second);
    return v;
}
