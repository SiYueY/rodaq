# RoDAQ Server

RoDAQ V1 local daemon and HTTP control/query service (`rodaq` executable), built on C++17, Drogon 1.9.14, and the public `rodaq::daq` C++ facade (`TaskService`, `DataService`, `SystemService`, `DaqRuntime`).

## Architecture & Boundaries

- Exposes the versioned `/api/` HTTP/JSON contract defined in Notion **RoDAQ Server 模块设计** (`server/api/openapi.yaml` is the single machine-readable OpenAPI 3.1 projection).
- Links strictly against public `rodaq::daq` and Drogon 1.9.14; never includes private Core headers (`src/task/`, `src/pipeline/`, `src/data/`).
- Serves built Vue 3 static assets (`web/dist/`) on the same loopback origin with SPA fallback for non-`/api/` routes only.
- Uses bounded execution domains (`control`, `control_reserve`, `query`, `query_reserve`, `maintenance`) and independent `DownloadSession` streaming (`DataReadHandle` → `DownloadRegistry` → Drogon async transport) with single-Range (`200`/`206`/`416`), `If-Range`, TCP backpressure, disconnect cancellation, and exactly-once `ReadLease` release.

## Build & Run

Configure with `-DRODAQ_BUILD_SERVER=ON` and `-DCMAKE_PREFIX_PATH=<drogon-prefix>`:

```bash
rodaq --deployment /etc/rodaq/deployment.json
```

## Installed portable release candidate

Use the archive for your target: Ubuntu 22.04 / ROS 2 Humble or Ubuntu 24.04 /
ROS 2 Jazzy, on amd64 or arm64. The archive does not replace the target ROS 2
installation or OS shared libraries. Install the matching ROS 2 base environment
with Fast DDS RMW. On Ubuntu, the native runtime packages include
`libjsoncpp25`, `libuuid1`, `libbrotli1`, `zlib1g`, and `libssl3`
(Humble) or `libssl3t64` (Jazzy); the ROS 2 acquisition plugin requires
the matching rclcpp, rmw_fastrtps_cpp and ROS interface support libraries.
The optional independent playback test also requires rosbag2-storage-mcap.
See `DEPENDENCIES.txt`, `RELEASE.json`
and `share/licenses/RoDAQ/` in the archive. Node.js is not a runtime dependency.

Extract the archive, set `PREFIX` to its absolute directory, and load the
matching ROS environment. Keep the writable state, recording volume and token
outside the install directory. For a new local deployment:

```bash
ROS_DISTRO=humble  # use jazzy on Ubuntu 24.04
source "/opt/ros/$ROS_DISTRO/setup.bash"
export PREFIX=/absolute/path/to/extracted/rodaq
export LD_LIBRARY_PATH="$PREFIX/lib:${LD_LIBRARY_PATH:-}"
export DATA_ROOT="$HOME/rodaq-local"
mkdir -p "$DATA_ROOT/state" "$DATA_ROOT/volume"
umask 077
test -e "$DATA_ROOT/server.token" || openssl rand -hex 32 > "$DATA_ROOT/server.token"
```

Create a deployment JSON with the absolute paths substituted:

```json
{
  "format_version": "1.0",
  "static_assets_root": "/absolute/path/to/extracted/rodaq/share/rodaq/web",
  "server": {
    "format_version": "1.0",
    "http": {"listen_address": "127.0.0.1", "port": 8080, "worker_threads": 2},
    "security": {"bearer_token_file": "/absolute/path/to/rodaq-local/server.token"}
  },
  "daq": {
    "state_root": "/absolute/path/to/rodaq-local/state",
    "volume_root": "/absolute/path/to/rodaq-local/volume",
    "mode": "initialize",
    "plugin_search_paths": ["/absolute/path/to/extracted/rodaq/lib/rodaq/plugins"],
    "qualified_runtime_profile_id": "local",
    "volume": {"name": "local"},
    "allowed_backends": [
      {"plugin_id": "com.rodaq.acquisition.ros2", "plugin_version": "1.0.0",
       "role": "acquisition", "support_status": "required", "qualification_status": "qualified"},
      {"plugin_id": "com.rodaq.storage.mcap", "plugin_version": "1.0.0",
       "role": "storage", "storage_format": "mcap", "support_status": "required",
       "qualification_status": "qualified"}
    ]
  }
}
```

Save it as `$DATA_ROOT/deployment.json` and launch:

```bash
"$PREFIX/bin/rodaq" --deployment "$DATA_ROOT/deployment.json"
```

Open `http://127.0.0.1:8080` and authenticate with the token file contents.
Use the matching ROS 2 domain ID when configuring an acquisition Task.
For subsequent starts, set `daq.mode` to `existing`. Stop tasks before
shutting down the daemon with SIGTERM. Removing the extracted package does not
require deleting the separate state, volume or token. Preserve those directories
unless an explicit user-approved data removal is intended.

For developers, the existing release verifier can stage and exercise a prepared
Release build (the dependency source and license must match the build):

```bash
python3 tools/verify_release_package.py --build-dir build/<release-build> \
  --ros-distro <humble-or-jazzy> --jobs 2 \
  --drogon-source /path/to/drogon-v1.9.14-source \
  --drogon-build-dir /path/to/prepared-drogon-release-build \
  --json-license /path/to/nlohmann-json-copyright \
  --output-dir build/<qualification-output>
```

The verifier rebuilds from the clean tracked source and prepared dependency
build, uses an offline npm cache for the locked Web dependencies, and refuses
to overwrite existing release evidence. Use a fresh output directory per attempt.
The archive, extracted root, checksum and verification report share the canonical
name rodaq-<version>-linux-<arch>-<ros-distro> (CMake project version).
The report is named <name>.verification.json. Query the name without building
using --print-release-name with the matching --ros-distro and optional --arch (defaults to native host). Builds and runtime verification require the matching native architecture.
The archive may be tested in a separate sourced runtime environment without a
source or build tree by passing `--runtime-only /path/to/archive.tar.gz` with
the matching `--ros-distro` and a dedicated `--domain-id`. Use only trusted RoDAQ
release archives, after checking their separately supplied SHA-256. The verifier
rejects unsafe archive entries and mismatched file inventories; it is not a
sandbox for executing untrusted binaries. Run Python without `-O` or
`PYTHONOPTIMIZE`.

This is an engineering release candidate, not a declaration of industrial
production qualification. Physical target deployment, full load, long-duration and physical power-loss
qualification remain independent.
