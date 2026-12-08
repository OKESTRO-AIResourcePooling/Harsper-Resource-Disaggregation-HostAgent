#include "host_agent.h"
#include "tls_config.h"
#include "log.h"
#include "config.h"
#include <atomic>
#include <csignal>
#include <cstring>
#include <cstdlib>
#include <chrono>
#include <iostream>
#include <string>
#include <thread>

namespace {
// Signal-safe: only a flag store, no logging/gRPC shutdown/std::exit() here
// -- see the identical fix/rationale in node_agent/src/main.cpp (ERR-017).
std::atomic<bool> g_shutdown_requested{false};

void signal_handler(int) {
    g_shutdown_requested.store(true, std::memory_order_relaxed);
}
} // namespace

int main(int argc, char** argv) {
    int grpc_port = config::DEFAULT_HOST_GRPC_PORT;
    TlsConfig tls;

    for (int i = 1; i < argc; ++i) {
        auto next = [&]() -> const char* { return (i + 1 < argc) ? argv[++i] : ""; };
        if (std::strcmp(argv[i], "--grpc-port") == 0 && i + 1 < argc) {
            grpc_port = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--tls-ca") == 0) {
            tls.ca_path = next();
        } else if (std::strcmp(argv[i], "--tls-cert") == 0) {
            tls.cert_path = next();
        } else if (std::strcmp(argv[i], "--tls-key") == 0) {
            tls.key_path = next();
        } else if (std::strcmp(argv[i], "--help") == 0) {
            std::cout << "Usage: host_agent --grpc-port <port> "
                         "[--tls-ca <ca.crt> --tls-cert <host.crt> --tls-key <host.key>]\n";
            return 0;
        }
    }

    if (tls.partial()) {
        LOG_ERROR("main", "--tls-ca/--tls-cert/--tls-key must be given together (or none)");
        return 1;
    }
    if (!tls.enabled()) {
        LOG_WARN("main", "gRPC running in INSECURE mode -- no --tls-* given "
                 "(docs/architecture/grpc-security-and-resilience.md)");
    }

    LOG_INFO("main", "starting host_agent, HostControlService gRPC port " << grpc_port
             << " (" <<
#ifdef ENABLE_MOCK_RDMA
             "Mock RDMA Mode"
#else
             "Real RDMA Mode"
#endif
             << ")");

    HostAgent agent(grpc_port, tls);
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    if (!agent.start()) {
        LOG_ERROR("main", "failed to start host_agent");
        return 1;
    }
    while (!g_shutdown_requested.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    LOG_INFO("main", "signal received, shutting down host_agent...");
    agent.stop();
    return 0;
}
