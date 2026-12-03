# RoDAQ

RoDAQ（Robot Data Acquisition）是面向工业机器人的采集、录制和管理系统。Core 提供本地 Task、System 和 Data 服务，官方插件提供 ROS 2 采集和 MCAP 存储。启用 Server 后，`rodaq` daemon 可通过 loopback HTTP API 和同源 Web 控制台操作这些服务。

[Notion RoDAQ](https://app.notion.com/p/417da2b2a80f81c68d97cffe766805b3) 是权威设计入口。[00 · 开发实施计划与项目状态](https://app.notion.com/p/418da2b2a80f8141a08ae0cc08a73962) 记录已验证的工程基线和生产资格门禁。

## 构建与测试

开发基线使用 CMake 3.22+、GCC 11、C11 和 C++17。先准备本机构建依赖和仓库固定的子模块，再使用 `dev` preset：

```bash
git submodule update --init --recursive
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
```

- Core 测试需要可由 CMake 找到的 nlohmann_json 和 GoogleTest。将预安装依赖路径传给 `CMAKE_PREFIX_PATH`。
- `RODAQ_BUILD_MCAP_STORAGE=ON` 启用 MCAP 插件，Generic Profile 无需 ROS 2。
- `RODAQ_BUILD_ROS2_ACQUISITION=ON` 启用 ROS 2 插件和可选 SDK 组件。配置与运行前加载部署使用的 ROS 2 环境。
- `RODAQ_BUILD_SERVER=ON` 启用需要 Drogon 1.9.14 的 daemon。Web 使用 Node 26，构建产物可通过 `RODAQ_WEB_DIST_DIR` 加入安装。
- `RODAQ_BUILD_BEHAVIORAL_FAKES=ON` 启用集成测试需要的替身插件。

可用 `ctest --test-dir build/dev -N` 查看已配置的测试，再用 `-R` 运行受修改影响的用例。ASan/UBSan 和 TSan 使用独立的 `asan-ubsan`、`tsan` presets。

## 便携式应用发行

下载匹配平台的发行包、校验并解压后，在应用目录执行：

```bash
./rodaq.sh
```

浏览器打开 http://127.0.0.1:8080，直接进入管理界面，无需登录或管理凭证。
Web 默认使用简体中文，可在界面中切换中文/English；语言偏好仅保存在浏览器本地，不影响 API、Task 配置或 Data 格式。
默认运行数据存放在 `$HOME/.local/share/rodaq`，与程序目录分离；
可通过 `--data-root` 指定绝对目录，或使用 `--config` 显式部署配置。

[RoDAQ Release](https://github.com/SiYueY/rodaq/actions/workflows/release.yml)
独立于质量 CI，为 Ubuntu 22.04 / ROS 2 Humble 和 Ubuntu 24.04 / ROS 2 Jazzy
分别生成 amd64、arm64 原生 Release 发行候选包（四平台矩阵）。发行工作流或验证器变更时自动构建；
默认分支包含该工作流后也可在 Actions 中手动运行，不随普通提交重复打包。

每个通过 REL-1～REL-3 的平台在对应成功运行的 Artifacts 中提供
tar.gz、SHA-256 校验和及 JSON 验证报告（保留 30 天）。

发行名称主体统一为 rodaq-<version>-linux-<arch>-<ros-distro>，版本号唯一来源为
CMakeLists.txt 的 project(RoDAQ VERSION ...)。例如 Humble amd64：

    rodaq-0.1.0-linux-amd64-humble.tar.gz
    rodaq-0.1.0-linux-amd64-humble.tar.gz.sha256
    rodaq-0.1.0-linux-amd64-humble.verification.json

Artifact 与解压根目录使用同一个名称主体，不含 Git SHA、日期或 attempt 后缀。
同一 CI Run 的重试可替换同名 Artifact；不同 Run 相互独立。提交 SHA、
Run ID 和 Run Attempt 记录在验证报告中。本地打包不覆盖既有产物。
正式发布使用 v<version> Git Tag 与 RoDAQ v<version> Release 标题，
仅发布同一 Tag 提交已通过质量及发行门禁的产物，不覆盖已经发布的版本；
修复后提升版本号。当前工作流仅生成候选包，不自动发布正式 Tag。

下载后先校验，再解压并按包内 README 或 [Server 部署说明](server/README.md)
准备对应 ROS 2 运行依赖；默认启动由应用完成初始化及目录选择。
CI 候选包不是 GitHub Releases 正式版本，也不代表真实机器人部署或完整生产资格。

## SDK 与插件

- [安装和使用 SDK、开发插件](plugins/README.md)
- [Server 构建与运行](server/README.md)
- [Web 开发与测试](web/README.md)
- [C++17 编码规范入口](docs/coding_guidelines/cpp_coding_guidelines.md) · [仓库协作约定](AGENTS.md)
- [Apache License 2.0](LICENSE)

### Version boundaries

RoDAQ ships Server, Web, SDK and plugins as one versioned release. Use components from the same release. Persistent state and Data formats are validated on open; unsupported formats fail closed and are never rewritten implicitly.

The current portable bundle uses HTTP 3.0, Manifest/Volume marker 3.0 and ROS 2
private configuration 2.0. MCAP private configuration remains 1.0. Plugin C ABI
and Acquisition/Storage Interface versions remain unchanged; rebuild affected
C++ SDK consumers with this bundle. Older data roots fail closed before cleanup;
select a new data root and retain the old bundle/data for access. Old ROS 2
private JSON is preserved and requires explicit editing before Start.
