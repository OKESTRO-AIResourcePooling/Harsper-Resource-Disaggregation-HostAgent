# About this split

This repository was split out of a larger monorepo
(`rdma-resource-system_fixed`) so Host Agent and Node Agent could each have
their own GitHub repository. The split point was decided from an actual
source-level dependency check, not a guess:

- `host_agent/`'s own sources (`host_agent.cpp`, `session_manager.cpp`,
  `scheduler.cpp`, ...) never `#include` anything from `middleware/`,
  `driver_interface/`, `firmware_interface/`, or `accelerator_runtime/` — Host
  Agent is Control-Plane-only. Those directories are absent from this repo.
- `grpc_control/` in the original monorepo compiles *both*
  `grpc_host_server.cpp` (needs `host_agent.h`) and `grpc_node_server.cpp`
  (needs `node_agent.h`) into one library. Here, only the Host-side half
  (`grpc_host_server.cpp` + `grpc_node_client.cpp`) is built — the Node-side
  half lives in the sibling repo below.
- The bundled `app/` CLI clients and `clients/` SDKs are duplicated into both
  repos by project decision, so either repo is a complete, independently
  buildable unit.

Verified: this repo configures and builds cleanly with
`-DENABLE_MOCK_RDMA=ON` (also exercised by `.github/workflows/build.yml` on
every push).

Sibling repository: [Harsper-Resource-Disaggregation-NodeAgent](https://github.com/Harsper-Resource-Disaggregation/Harsper-Resource-Disaggregation-NodeAgent)
