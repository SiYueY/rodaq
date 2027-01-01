# RoDAQ

RoDAQ（Robot Data Acquisition）面向机器人训练数据采集和驱动调试。
`next` 提供 C11、C++17 工具链测试和[通用插件模块](examples/plugin/README.md)。运行这些测试无需安装 ROS、MCAP 或 Web 依赖。

## 在 Linux 上开始开发

以下命令适用于 Ubuntu 22.04 和 24.04 的 x86-64 环境。编译器和工具来自系统软件包，CMake 配置与构建期间不下载依赖。

```bash
sudo apt-get update
sudo apt-get install -y git cmake make gcc-11 g++-11 clang-14 clang-format-14 clang-tidy-14 util-linux
# Ubuntu 24.04 将 Clang 14 的 TSan 运行库单独打包。22.04 随 Clang 安装。
if [ "$(. /etc/os-release && echo "$VERSION_ID")" = "24.04" ]; then
    sudo apt-get install -y libclang-rt-14-dev
fi
git clone --branch next https://github.com/SiYueY/rodaq.git
cd rodaq
bash tools/check_format.sh
# 仅检查工具链时用 cmake --preset dev -DBUILD_PLUGIN=OFF，跳过下面的依赖准备。
git submodule update --init -- third_party/libpeas
# 22.04 需先按插件指南准备独立 GLib 2.74+ 前缀。
sudo apt-get install -y pkg-config libglib2.0-dev meson ninja-build python3-dev python-gi-dev python3-gi gobject-introspection libgirepository1.0-dev
cmake -DPLUGIN_PREFIX="$PWD/build/peas" -P cmake/plugin/Libpeas.cmake
export PKG_CONFIG_PATH="$PWD/build/peas/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
export LD_LIBRARY_PATH="$PWD/build/peas/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
cmake --preset dev -DBUILD_PLUGIN=ON -DCMAKE_INSTALL_LIBDIR=lib
cmake --build --preset dev --parallel 2
ctest --preset dev
```

预期看到 `toolchain.c11_cpp17` 通过。测试用 C++17 启动工作线程，调用以 C11 编译的函数，等待线程退出并核对结果。它检查语言模式、跨语言链接和基本线程支持。未发现测试时，CTest 返回失败。

## 构建与检查

| 预设 | 编译器 | 检查内容 |
| --- | --- | --- |
| `dev` | GCC 11 | Debug 构建，编译时运行 clang-tidy 14 |
| `asan-ubsan` | GCC 11 | 内存访问、泄漏及未定义行为 |
| `tsan` | Clang 14 | 线程间的数据竞争 |

各预设使用独立的 `build/<预设名>/` 目录，并为项目目标开启 `-Wall -Wextra -Wpedantic -Werror`。用 CMake 3.22 或更高版本及 Unix Makefiles 构建。编辑器可读取 `build/dev/compile_commands.json`。个人预设放在未跟踪的 `CMakeUserPresets.json` 中。

```bash
set -e
for preset in asan-ubsan tsan; do
    cmake --preset "$preset"
    cmake --build --preset "$preset" --parallel 2
    ctest --preset "$preset"
done
```

Linux 上的 TSan 测试用 `setarch -R` 仅为测试进程固定地址布局，避免 Clang 14 的影子内存与随机映射冲突。若容器限制该操作，或 LeakSanitizer 报告无法检查进程，请在允许这些操作的主机上运行。工具无法启动时，该项验证仍未完成。

### 提交前

1. 运行 `bash tools/check_format.sh`。该命令检查 Git 跟踪的和未被忽略的新 C/C++ 文件，跳过 `third_party/`。单文件可用 `clang-format-14 -i <文件>` 修正。
2. 运行相关预设的构建和测试。增量构建只对重新编译的文件运行 clang-tidy。修改检查规则后用 `cmake --build --preset dev --clean-first --parallel 2` 做完整检查。
3. 用 `git diff --check` 和 `git diff --cached --check` 检查变更。提交工作不应包含构建目录、个人预设或编辑器缓存。

[GitHub Actions](https://github.com/SiYueY/rodaq/actions/workflows/ci.yml) 在向 `next` 或 `main` 推送、提交 PR 及手动触发时并行运行三套预设。格式检查在 `dev` 作业中执行。工作流仅需仓库读取权限。

## 工程资料

- [RoDAQ 设计入口](https://app.notion.com/p/417da2b2a80f81c68d97cffe766805b3)
- [C++17 编码规范与代码质量基线](https://app.notion.com/p/418da2b2a80f817db957fa6f017c64bf)
- [仓库协作与编码约定](AGENTS.md)
- [Apache License 2.0](LICENSE)
