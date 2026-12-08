# RDMA Resource Distribution System — Host Agent

Control Plane component of the RDMA Resource Distribution System: a gRPC
scheduler / resource manager that tracks registered Nodes, decides placement,
and brokers Memory/GPU/NPU/FPGA/Custom-Accelerator allocation between clients
and Node Agents.

```
Control Plane = gRPC   <-- this repo (host_agent)
Data Plane    = RDMA    -- Harsper-Resource-Disaggregation-NodeAgent
```

Host Agent never touches RDMA directly — it only decides *which* Node serves a
request and relays that decision over gRPC. The actual RDMA transfer happens
directly between a Node Agent and a client.

Sibling repository: [Harsper-Resource-Disaggregation-NodeAgent](https://github.com/Harsper-Resource-Disaggregation/Harsper-Resource-Disaggregation-NodeAgent)

## Layout

| Path | Contents |
|---|---|
| `host_agent/` | Scheduler, SessionManager, ResourceDB, gRPC server glue |
| `grpc_control/` | Host-side half of the Control Plane transport: `grpc_host_server` (serves `HostControlService`) + `grpc_node_client` (calls a Node's `NodeControlService`) |
| `common/` | Shared utilities (logging, resource types, latency counters) |
| `middleware/` | RDMA middleware — Host Agent itself does not link this; built only because the bundled `app/` CLI clients below do |
| `proto/` | `resource_control.proto` / `accelerator_control.proto` (shared with the Node Agent repo) |
| `app/` | CLI clients: `resource_client`, `cmd_rtt_client`, `accel_test_client`, `cat_dog_rdma_client`, `object_detect_rdma_client`, `e2e_bandwidth_client`, `rdma_test_client` |
| `clients/` | Python SDK, Python Host-Control SDK, C++ SDK (`rdma_resource_sdk`) |

## Build

```bash
mkdir build && cd build
cmake -DENABLE_MOCK_RDMA=ON ..   # Host Agent itself needs no RDMA hardware;
                                  # ON lets the bundled app/ clients build too
                                  # without libibverbs/librdmacm installed
make -j
```

Requires: a C++17 compiler, CMake >= 3.16, `protobuf-compiler`,
`protobuf-compiler-grpc`, `libprotobuf-dev`, `libgrpc++-dev`. Set
`-DENABLE_MOCK_RDMA=OFF` only if the bundled `app/` clients will be pointed at
a real RDMA fabric (needs `libibverbs-dev`/`librdmacm-dev`).

Run: `./host_agent --host-grpc-port 15000 ...` (see `host_agent/src/main.cpp`
for the full flag list).
