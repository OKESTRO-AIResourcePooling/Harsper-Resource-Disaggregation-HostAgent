#include "monitor_manager.h"
#include "log.h"
#include "config.h"
#include <chrono>

MonitorManager::MonitorManager(ResourceDB& db) : db_(db) {}

MonitorManager::~MonitorManager() {
    stop();
}

void MonitorManager::start() {
    running_ = true;
    thread_ = std::thread(&MonitorManager::loop, this);
    LOG_INFO("MonitorManager", "heartbeat monitor started (timeout=" << config::HEARTBEAT_TIMEOUT_MS << "ms)");
}

void MonitorManager::stop() {
    running_ = false;
    if (thread_.joinable()) thread_.join();
}

void MonitorManager::loop() {
    while (running_) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        auto now = std::chrono::steady_clock::now();
        for (auto& n : db_.all_nodes()) {
            if (!n.alive) continue;
            auto age = std::chrono::duration_cast<std::chrono::milliseconds>(now - n.last_heartbeat).count();
            if (age > config::HEARTBEAT_TIMEOUT_MS) {
                LOG_ERROR("MonitorManager", "node_id=" << n.node_id << " (" << n.ip
                          << ") missed heartbeat for " << age << "ms -> marked DEAD");
                // WBS 16.4: HostAgent::on_node_down() now sets alive=false
                // itself (single owner of "declaring a node dead" instead of
                // splitting it between this loop and that callback) --
                // MonitorManager only detects the timeout and notifies. If no
                // callback is wired up at all, fall back to setting it here
                // directly so this node isn't re-detected as "just timed
                // out" on every future sweep forever.
                if (down_cb_) down_cb_(n.node_id);
                else db_.set_alive(n.node_id, false);
            }
        }
    }
}
