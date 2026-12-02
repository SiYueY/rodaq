# RoDAQ Server

RoDAQ V1 local daemon and HTTP control/query service (`rodaq` executable), built on C++17, Drogon 1.9.14, and the public `rodaq::daq` C++ facade (`TaskService`, `DataService`, `SystemService`, `DaqRuntime`).

## Architecture & Boundaries

- Exposes the versioned `/api/` HTTP/JSON contract defined in Notion **RoDAQ Server 模块设计** (`server/api/openapi.yaml` is the single machine-readable OpenAPI 3.1 projection).
- Links strictly against public `rodaq::daq` and Drogon 1.9.14; never includes private Core headers (`src/task/`, `src/pipeline/`, `src/data/`).
- Serves built Vue 3 static assets (`web/dist/`) on the same loopback origin with SPA fallback for non-`/api/` routes only.
- Uses bounded execution domains (`control`, `control_reserve`, `query`, `query_reserve`, `maintenance`) and independent `DownloadSession` streaming (`DataReadHandle` → `DownloadRegistry` → Drogon async transport) with single-Range (`200`/`206`/`416`), `If-Range`, TCP backpressure, disconnect cancellation, and exactly-once `ReadLease` release.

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

Extract the archive and run from its root:

```bash
./rodaq.sh
```

Open http://127.0.0.1:8080. No login, API token, installer or deployment JSON
is required. The Web console defaults to Simplified Chinese and can switch between
Chinese and English; locale is a browser-only UI preference and never changes the
HTTP API, Task configuration, or Data formats. The launcher loads the matching ROS 2 environment and packaged
libraries. The application locates its own Web assets and plugins and uses
`$HOME/.local/share/rodaq/state` and `$HOME/.local/share/rodaq/volume` by default.
It initializes empty roots once and reopens existing roots on subsequent runs.
It refuses incomplete deployments instead of resetting data. To choose another
absolute data root or HTTP port:

```bash
./rodaq.sh --data-root "$HOME/rodaq-local" --port 8080
```

The server stays in the foreground; stop tasks first, then press Ctrl+C.
Upgrades may be extracted to a new directory without changing the data root.
Advanced deployments can use the current explicit configuration schema below.

### Advanced explicit deployment

For an administrator-managed configuration, keep writable roots outside the
install directory, create the two empty roots for a new deployment, and use
`./rodaq.sh --config /absolute/path/to/deployment.json`.
Create a deployment JSON with the absolute paths substituted:

```json
{
  "format_version": "1.0",
  "static_assets_root": "/absolute/path/to/extracted/rodaq/share/rodaq/web",
  "server": {
    "format_version": "1.0",
    "http": {"listen_address": "127.0.0.1", "port": 8080, "worker_threads": 2}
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

Save it at the chosen absolute configuration path and launch using the explicit
configuration command above.

Open http://127.0.0.1:8080; the local application opens directly without a login or API token.
The Server accepts only loopback connections, validates Host and any supplied Origin,
and does not enable CORS. This V1 trust model assumes a trusted local OS user/process
environment: other local processes that can reach the loopback listener can also call
the API. Use an SSH tunnel for remote access; do not expose the listener to a LAN or
untrusted network.
Use the matching ROS 2 domain ID when configuring an acquisition Task.
For ROS 2 Topics whose publishers may start later, specify the message type
(for example, `std_msgs/msg/String`) and use `entry_ready` readiness. This
allows the subscription to be prepared before the publisher appears, without
changing the bind-once Descriptor or installed QoS. If the type is omitted,
discovery must resolve it within the bounded preparation deadline. A failed
Start requires Stop before editing or restarting the Task. Stop does not reset
or delete recorded Data.
In explicit configuration mode only, set `daq.mode` to `existing` for subsequent starts. Stop tasks before
shutting down the daemon with SIGTERM. Removing the extracted package does not
require deleting the separate state or volume. Preserve those directories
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
