# RoDAQ SDK 与插件开发

从完成构建的目录安装，再将 prefix 加入消费工程的 `CMAKE_PREFIX_PATH`。安装的 CMake 包需要能找到精确版本的 fmt 11.2.0。

```bash
cmake --install build/dev --prefix "$PWD/build/sdk"
cmake -S /path/to/consumer -B /path/to/consumer-build -DCMAKE_PREFIX_PATH="$PWD/build/sdk"
```

应用使用 `find_package(RoDAQ REQUIRED CONFIG)`。用 `rodaq::daq` 消费 Task、Artifact 和 System 服务，用 `rodaq::plugin` 加载和消费 Plugin 接口。ROS 2 专用消费工程可请求 `COMPONENTS ros2_support` 并链接 `rodaq::ros2_support`，前提是 SDK 安装启用了该组件。

独立 C++ 插件可以从 [Counter C++ provider](../tests/plugin/abi/cpp_provider/provider.cpp) 和它的 [CMake 工程](../tests/plugin/abi/cpp_provider/CMakeLists.txt) 开始。插件实现 `PluginBase`，用 `PluginSetup::provide` 注册相应 typed Provider，并以 `RODAQ_DEFINE_PLUGIN` 声明入口。C11 实现参考 [Counter C provider](../tests/plugin/abi/provider/provider.c) 和 `<rodaq/c/plugin.h>`。插件使用安装的公开头文件和对应接口 SDK。

```cmake
cmake_minimum_required(VERSION 3.22)
project(MyPlugin VERSION 1.0.0 LANGUAGES CXX)
find_package(RoDAQ REQUIRED CONFIG)
add_library(my_plugin SHARED plugin.cpp)
target_compile_features(my_plugin PRIVATE cxx_std_17)
rodaq_register_plugin(my_plugin
    PLUGIN_ID com.example.my_plugin
    PLUGIN_NAME "My Plugin"
    PLUGIN_VERSION "1.0.0")
```

`rodaq_register_plugin` 采用项目的固定 ABI 入口和插件包布局，在构建目录生成 `rodaq-plugins/<plugin-id>/<version>`。加载端以插件包根目录作为搜索路径，使用精确的插件 ID 和版本。验证路径和权限可参考 [独立 ABI 工程说明](../tests/plugin/abi/README.md)。

官方 [ROS 2 Acquisition](acquisition/ros2/CMakeLists.txt) 与 [MCAP Storage](storage/mcap/CMakeLists.txt) 支持从源码树独立配置，也可由 [安装态合规测试](../tests/oot_plugins_contract.cmake) 打包在隔离目录中构建。隔离源码需要带上已有的私有 `strict_json.hpp`、`RoDAQQuality.cmake`、`RoDAQWarnings.cmake` 和 `.clang-tidy`。MCAP 隔离工程通过 `RODAQ_MCAP_CPP_INCLUDE_DIR` 指定固定上游头文件路径。两个插件都支持 `RODAQ_WARNINGS_AS_ERRORS=ON` 和可选 `RODAQ_ENABLE_CLANG_TIDY=ON`。

```bash
ctest --test-dir build/dev --output-on-failure -R 'rodaq_oot_official_plugins_contract|rodaq_runtime_sdk_consumer|rodaq_sdk_boundary'
```
