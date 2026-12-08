#pragma once
#include <atomic>
#include <functional>
#include <thread>
#include "resource_db.h"

// Monitoring Manager: background thread that periodically scans all
// registered nodes and marks any node whose last heartbeat is older than
// config::HEARTBEAT_TIMEOUT_MS as dead ("Node 장애 감지"). Notifies via a
// callback so HostAgent can react (e.g. mark that node's allocations
// inactive, log, alert). Transport-agnostic: relies only on
// ResourceDB::last_heartbeat timestamps, which HostAgent::handle_heartbeat()
// (a HostControlService.SendHeartbeat RPC handler) updates on every
// Node -> Host heartbeat.
class MonitorManager {
public:
    using NodeDownCallback = std::function<void(int node_id)>;

    explicit MonitorManager(ResourceDB& db);
    ~MonitorManager();

    void set_node_down_callback(NodeDownCallback cb) { down_cb_ = std::move(cb); }

    void start();
    void stop();

private:
    void loop();

    ResourceDB& db_;
    std::thread thread_;
    std::atomic<bool> running_{false};
    NodeDownCallback down_cb_;
};
