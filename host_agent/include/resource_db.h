#pragma once
#include <cstdint>
#include <string>
#include <map>
#include <mutex>
#include <vector>
#include <chrono>
#include "resource_type.h"
#include "allocation_state.h"

// Plain mirror of proto NodeMetadata (docs/architecture/node-metadata.md).
// Kept as a plain struct so resource_db.h stays free of proto includes;
// host_agent.cpp copies field-by-field from/to the proto at register/status.
struct NodeMetadata {
    std::string hostname;
    std::string machine_id;
    std::string primary_mac;
    std::string rdma_device_guid;
    std::string os_release;
    std::string kernel_version;
    std::string rack;
    std::string zone;
    std::vector<std::string> capabilities;
};

// Plain mirrors of proto AcceleratorTopology/*Topology (WBS 14.1,
// docs/REMOTE_ACCELERATOR_ARCHITECTURE.md). Same reason as NodeMetadata above:
// keep resource_db.h proto-free, host_agent.cpp converts field-by-field.
struct NumaNodeTopology {
    int node_id = -1;
    std::string cpu_list;
    uint64_t memory_bytes = 0;
};
struct PciAcceleratorInfo {
    std::string pci_address;
    std::string vendor_id;
    std::string device_id;
    std::string pci_class;
    int numa_node = -1;
};
struct RdmaNicTopology {
    std::string device_name;
    std::string pci_address;
    int numa_node = -1;
};
struct AcceleratorTopology {
    std::vector<NumaNodeTopology> numa_nodes;
    std::vector<PciAcceleratorInfo> accelerators; // empty = no GPU found, not "unknown"
    std::vector<RdmaNicTopology> rdma_nics;
};

// Plain mirror of proto RdmaLiveCounters (WBS 8.1/8.2/8.4/8.5,
// docs/architecture/rdma-counter-collector.md). Same proto-free pattern as
// above -- host_agent.cpp converts field-by-field at heartbeat/status time.
// All fields are a snapshot from the most recent Heartbeat, not a delta.
struct RdmaLiveCounters {
    uint64_t active_qp = 0;
    uint64_t active_cq = 0;
    uint64_t active_mr = 0;
    uint64_t rx_bytes = 0;
    uint64_t tx_bytes = 0;
    uint64_t rx_errors = 0;
    uint64_t tx_discards = 0;
    uint64_t retry_count = 0;
};

// Plain mirror of proto GpuDeviceTelemetry/AcceleratorLiveTelemetry (WBS
// 16.2, docs/architecture/accelerator-telemetry-integration.md). Same
// proto-free pattern as RdmaLiveCounters above.
struct GpuDeviceTelemetry {
    int device_id = 0;
    bool available = false;
    uint64_t vram_used_bytes = 0;
    uint64_t vram_total_bytes = 0;
    double utilization_percent = -1;
};

struct AcceleratorLiveTelemetry {
    std::vector<GpuDeviceTelemetry> gpu;
    uint64_t execute_count = 0;
    uint64_t execute_total_micros = 0;
    // Web Monitoring Plane Monitor 기능 -- see proto AcceleratorLiveTelemetry comment.
    uint64_t session_create_count = 0;
    uint64_t session_create_total_micros = 0;
    uint64_t asset_register_count = 0;
    uint64_t asset_register_total_micros = 0;
};

struct NodeInfo {
    int node_id = -1;        // Host가 발급한 진단용 alias. 안정적 identity가 아님 -- node_uuid가
                              // 있으면 그쪽이 진짜 identity (docs/architecture/node-identity-uuid.md).
    std::string node_uuid;   // 1차 identity. 빈 문자열이면 구버전 node_agent -- DEC-004 레거시 동작.
    NodeMetadata metadata;   // 물리/배치 정보 (docs/architecture/node-metadata.md). 구버전 노드는 빈 값.
    AcceleratorTopology topology; // GPU/RNIC/NUMA 인벤토리 (WBS 14.1). --auto-detect 없으면 빈 값.
    std::string ip;
    int grpc_port = 0;      // node's NodeControlService gRPC port
    int rdma_port = 0;      // node's RDMA/mock data-plane listen port

    uint64_t total_memory = 0;
    uint64_t free_memory = 0;
    int gpu_count = 0;
    int gpu_free = 0;
    int npu_count = 0;
    int npu_free = 0;
    int fpga_count = 0;
    int fpga_free = 0;

    bool alive = true;
    std::chrono::steady_clock::time_point last_heartbeat;

    RdmaLiveCounters rdma_counters; // WBS 8.5. 가장 최근 Heartbeat 스냅샷 -- 구버전
                                      // node_agent/연결 전이면 전부 0.
    AcceleratorLiveTelemetry accel_telemetry; // WBS 16.2. 가장 최근 Heartbeat 스냅샷.
};

struct AllocationInfo {
    int alloc_id = -1;
    int node_id = -1;
    ResourceType type = ResourceType::MEMORY;
    uint64_t size = 0;      // bytes for memory, unit count for gpu/npu/fpga
    int device_id = -1;
    uint64_t remote_addr = 0;
    uint32_t rkey = 0;
    // WBS 6.3 (docs/architecture/resource-lifecycle-state-machine.md). Replaces
    // the old `bool active` -- nothing in this codebase ever actually read
    // that field (grep-verified before this change).
    AllocationState state = AllocationState::RESERVED;

    // WBS 7.4 (docs/architecture/allocation-idempotency-and-ownership.md).
    std::string ownership_key;   // Host-generated at allocation; FreeResource must present a match.
    std::string idempotency_key; // caller-supplied, optional; empty = no dedup for this allocation.
};

// Thread-safe in-memory store for registered nodes and active allocations.
// Mirrors the "Resource Database" box of the Host Agent architecture.
class ResourceDB {
public:
    // Assigns and returns the effective node_id (alias).
    //
    // If node_uuid is non-empty (docs/architecture/node-identity-uuid.md):
    //   - a previously-seen node_uuid always gets back its existing alias
    //     (this is now the actual "node restart" test -- no longer a guess
    //     based on the caller re-supplying the same int).
    //   - a new node_uuid is always assigned a fresh alias via
    //     next_node_id_++; preferred_id is ignored in this path, which is
    //     what actually fixes the old collision risk (two different real
    //     nodes launched with the same --node-id used to silently overwrite
    //     each other -- DEC-004's original int-only behavior).
    //
    // If node_uuid is empty (pre-UUID node_agent), behavior is unchanged from
    // before: preferred_id > 0 is always honored, including overwriting a
    // stale entry with the same id, since NodeRegisterReply historically had
    // no field to hand back a re-assigned id (DEC-004). preferred_id <= 0
    // falls back to the next auto-incremented id.
    int add_node(NodeInfo info, int preferred_id = -1, const std::string& node_uuid = "");
    bool update_node(const NodeInfo& info);
    bool get_node(int node_id, NodeInfo& out);
    bool get_node_by_uuid(const std::string& node_uuid, NodeInfo& out);
    bool remove_node(int node_id);
    std::vector<NodeInfo> all_nodes();
    std::vector<int> node_ids();

    bool touch_heartbeat(int node_id);
    void set_alive(int node_id, bool alive);

    // WBS 12.2 Red Team R2-02: applies `delta` to the one capacity counter
    // `type` maps to (free_memory for MEMORY, gpu_free/npu_free/fpga_free for
    // the device types, no-op for CUSTOM -- CUSTOM capacity isn't advertised
    // to the Host, the node's own DeviceManager is authoritative) under a
    // single lock acquisition. Replaces the get_node()-copy-modify-
    // update_node() pattern every caller used to hand-roll, which raced:
    // two concurrent callers for the same node_id could both read the same
    // snapshot and the second update_node() would silently overwrite the
    // first's debit/credit (lost update). Returns false if node_id is unknown.
    bool adjust_capacity(int node_id, ResourceType type, int64_t delta);

    int add_allocation(AllocationInfo info); // assigns and returns alloc_id
    bool update_allocation(const AllocationInfo& info);
    bool get_allocation(int alloc_id, AllocationInfo& out);
    // WBS 7.4: finds a still-active allocation previously created with this
    // idempotency_key, if any. Empty key never matches (callers must check
    // emptiness themselves before relying on "no dedup").
    bool get_allocation_by_idempotency_key(const std::string& key, AllocationInfo& out);
    bool remove_allocation(int alloc_id);
    std::vector<AllocationInfo> allocations_for_node(int node_id);
    std::vector<AllocationInfo> all_allocations();

private:
    std::mutex mutex_;
    std::map<int, NodeInfo> nodes_;             // 1차 저장소, alias(int)로 키 -- 기존 소비자
                                                  // (Scheduler, AllocationInfo.node_id 등) 무변경
    std::map<std::string, int> uuid_to_alias_;  // node_uuid -> alias 역인덱스. 빈 문자열은 절대
                                                  // 넣지 않음(레거시 노드 다중 등록이 서로 충돌하면 안 됨).
    int next_node_id_ = 1;

    std::map<int, AllocationInfo> allocations_;
    int next_alloc_id_ = 1;
    std::map<std::string, int> idempotency_to_alloc_; // WBS 7.4, empty key never inserted
};
