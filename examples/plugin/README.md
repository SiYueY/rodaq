# 独立开发与运行指南

这些工程面向 Linux ELF。平台、接口包、插件和应用均可单独配置、构建、安装。只运行已有原生插件的应用无需加载 Python。插件与应用在同一进程中运行，只安装可信实现。

## 1　构建并安装平台

推荐 Ubuntu 24.04 amd64。安装 CMake 3.22 以上、C11 和 C++17 编译器、pkg-config、Meson 0.62 以上、Ninja、GLib 2.74 以上开发包及 binutils。启用 Python 时还需要匹配系统解释器的 python3-dev、python-gi-dev 和 python3-gi。生成接口包还需要 Clang、Python 3.9 以上、gobject-introspection 和 libgirepository1.0-dev。使用包含下列目录的源码根执行。Git 工作区先运行 `git submodule update --init -- third_party/libpeas`。完整离线源码包已包含该目录。

```bash
set -eu
work=$(mktemp -d)
cmake -DPLUGIN_PREFIX="$work/peas" -P cmake/plugin/Libpeas.cmake
export PKG_CONFIG_PATH="$work/peas/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
export LD_LIBRARY_PATH="$work/peas/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
cmake -S src/plugin -B "$work/build" -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="$work/platform" -DCMAKE_INSTALL_LIBDIR=lib
cmake --build "$work/build" --parallel 4 --target install
cmake --install "$work/build" --component Examples
cmake --install "$work/build" --component Tests
export CMAKE_PREFIX_PATH="$work/platform:$work/packages"
export LD_LIBRARY_PATH="$work/platform/lib:$work/packages/lib:$LD_LIBRARY_PATH"
```

Ubuntu 22.04 默认 GLib 2.72 低于上游下限。需在独立前缀准备 GLib 2.74 以上，构建依赖前设置 PKG_CONFIG_PATH、LD_LIBRARY_PATH。避免覆盖系统库。原生专用构建在准备依赖和配置平台时均指定 `-DPLUGIN_PYTHON=OFF`，应用保持默认构造参数。

默认安装包含 Runtime、Development 和启用的 Tools。单独安装组件时先装 Runtime，再装 Development。Tools 包含 plugin-check 与 plugin-pack。关闭 PLUGIN_TOOLS 时需另行提供检查器，打包不可省略校验。Examples 和 Tests 需要显式安装。示例位于 `share/plugin/examples/plugin`，测试位于 `share/plugin/tests/plugin`。运行时、接口包和插件应统一使用 lib 或 lib64。原生构建免装 GI 扫描工具，默认接口生成器仍需 Python 与 Clang。消费已发布接口包的 C 和 C++ 插件工程无需生成器。

纯 C 工程优先使用 `plugin_add_library`。已有自定义模块目标时，可直接链接 `Plugin::Entry` 或使用 `$<TARGET_OBJECTS:Plugin::Entry>`，二选一。仍须提供对应版本的注册对象、接口库和模块导出规则。消费者无须声明 `PkgConfig::PEAS`。平台的 libpeas 运行依赖不变。

按源码复用时一并复制 `include/plugin`、`src/plugin`、`python/plugin`、`cmake/plugin`、`tools/plugin`、`third_party/libpeas`，保留相对路径。父工程可使用 `add_subdirectory(src/plugin)`。已有精确版本的 libpeas 时直接配置平台即可。消费者只需安装前缀。

## 2　运行最小示例

下列命令接续上一段。只持有安装包时，在 `$work/platform/share/plugin` 下运行。每次 configure 只读对应工程和已安装的包。插件工程按语言独立选用 C、CXX 或 NONE。

```bash
install_example() {
  cmake -S "examples/plugin/$1" -B "$work/projects/$1" \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_LIBDIR=lib \
    -DCMAKE_INSTALL_PREFIX="$work/$2"
  cmake --build "$work/projects/$1" --parallel 4 --target install
}
install_example scalar/interface packages
for lang in c cpp python; do
  install_example "scalar/plugins/$lang" apps
done
install_example scalar/application apps
"$work/platform/bin/plugin-check" "$work/apps/plugins"
for lang in c cpp python; do
  flags=()
  if [[ "$lang" == python ]]; then flags+=(--python); fi
  "$work/platform/bin/plugin-run" --prefix "$work/packages" \
    "$work/apps/bin/scalar_example" "$work/apps/plugins" "scalar_$lang" "${flags[@]}"
done
```

三次结果均为 42。运行其余示例时沿用前面的安装路径。

```bash
for package in media demo analysis; do
  install_example "$package/interface" packages
  install_example "$package/plugins" apps
  install_example "$package/application" apps
done
"$work/platform/bin/plugin-check" "$work/apps/plugins"
install_example text/interface packages
for lang in c cpp python; do
  install_example "text/plugins/$lang" apps
done
install_example text/application apps
"$work/platform/bin/plugin-check" "$work/apps/plugins"
for program in media_example cross_package analysis_example text_example; do
  "$work/platform/bin/plugin-run" --prefix "$work/packages" \
    "$work/apps/bin/$program" "$work/apps/plugins"
done
```

Text 仅支持不含内嵌 NUL 的 UTF-8，允许空串。C 作者返回的字符串以首个 NUL 为界，调用方无法据此推断分配长度。

完整目录有 33 份插件描述。[Text](text/interface) 独立手写 UTF-8 字符串绑定，1.0 提供 upper，1.1 追加 lower。返回值由 text_free 释放，非 ASCII 字节保持不变。Media 验证计算、二进制缓冲、异步取消、订阅和版本能力。Demo 从 Scalar 借用计算服务，每行结果为 111、124、105。Analysis 第六个方法返回两个有符号整数，样本边界为 2 和 9。

## 3　开发应用

参考 [C++ 应用](scalar/application/main.cpp)、[C 应用](demo/application/main.c) 和 [异步应用](media/application/main.cpp)。只引入 `<plugin/plugin.hpp>` 或 `<plugin/plugin.h>` 和要使用的接口包。用 `find_package(Scalar CONFIG REQUIRED)` 和 `target_link_libraries(app PRIVATE Scalar::Services)` 引入示例。C++ 应用声明 `cxx_std_17`。

1. 在所有者线程构造 `plugin::PluginManager(directory, true)`。第二个参数显式允许 Python，默认关闭。可传入有顺序的目录列表。插件 ID 在同一进程的所有安装中保持唯一。
2. 激活前调用 `register_interface<scalar::Scale>()`。为固定依赖也注册接口。首次激活尝试后禁止新增合同。相同描述指针可以重复注册。
3. 用 `get_plugins()` 获取独立快照。检查接口身份、版本和语言后自行选定 ID。`rescan()` 用于发现新增项。替换现有代码须重新启动进程。
4. 调用 `activate(id)`，再调用 `create<scalar::Scale>(id)`。共享策略使用 `get_shared<media::Calculator>(id)`。可选第二参数是绑定要求的最低次版本。共享对象在激活时构造，独立对象在创建时构造。
5. 直接调用句柄。热路径无需查询管理器。并发访问由接口包约定。管理器控制调用限制在创建线程，拒绝重入。工作线程在停用前停止接收新任务，所有者保留最后一份引用直至工作线程退出。
6. 关闭订阅、取消未完成任务并继续推进原上下文。按消费者到提供者的顺序停用。固定依赖由 libpeas 级联停用，应用注入的依赖由应用跟踪。关闭整组后须逐个查询 `is_drained(id)`，全部排空后才能重新启用。依赖快照不足时停用全部相关模块。超时仍需保留未完成任务和被借用资源。
7. `deactivate(id)` 阻止新绑定。已有句柄仍可调用。C++ 句柄可晚于管理器外观销毁，最后一次释放必须在所有者线程。C 调用方须对每次成功取得的实例调用一次 `plugin_release`，最后才销毁管理器。

平台失败抛 `plugin::PluginError`。记录 code、operation、plugin_id、interface_id 和 what()。若 cleanup_only() 为真，停止新工作，仅允许枚举、停用及查询排空状态。保留现场，清理后重新启动。C 调用者在同线程下一次控制调用前复制 `plugin_last_error`。忙碌或错误线程拒绝时仅使用函数返回值。业务错误使用所属接口包的错误域。

激活失败时，`plugin_id` 表示请求根，`interface_id` 只标识可确认的失败接口。缺失依赖时接口名为空。按错误消息中的依赖路径定位失败节点，超长路径会省略中段。

同步程序无需事件循环。需要独立上下文时先构造 `plugin::EventLoop`，再创建异步句柄。重复调用 `step()` 非阻塞推进，事件回调内不得嵌套推进。已有 GLib 事件循环的应用可以直接使用线程默认上下文。最后一个管理器引用必须在创建线程释放。事件循环须在回调外按构造逆序析构，违反这些约束会终止进程。回调中抛出的异常由示例记录到 `media::callback_errors`。订阅停止失败时检查 `close()` 的返回值，保留故障实例直至进程结束。

Media 的 `submit(service, input, callback)` 接收不可变包的共享引用或整数。提交失败不回调。成功后完成、失败与取消只有一个终态，释放 Task 不会自动取消。异步作者通过 defer 安排延后计算。后台线程接管请求前调用 media_request_hold，结束时调用 media_request_return。C++ 可使用 request.hold()。所有者持续推进上下文，直到工作者返回、回调结束并释放任务。订阅关闭后不再分发新事件。media_packet_info_read 只写调用方容量可容纳的完整字段，tag 借用期不超过输入对象。

应用先登记所有接口。首次对语法有效的 ID 执行激活就会冻结登记范围，即使目录内没有该模块。非法 ID、错误线程和重入不会冻结登记。同一描述指针可重复登记，进入仅清理状态后除外。

**直接调用异步方法。** 每次使用新请求，在创建线程和原事件上下文提交。当前 Media 库在调用实现前持有服务和输入。调用方按第一次提交结果调用一次 `media_request_commit`，再释放自有引用。重用已绑定请求会被拒绝，不得对原请求再次提交。取消决定回调结果，工作者仍须交回引用。应用须保持管理器及上下文有效。使用未提供请求保活保证的旧接口库时，底层调用方必须保留服务与输入至工作退出。高层 submit 仍主动保留两者。

**直接订阅。** 在同一线程及同一线程默认事件上下文创建服务与流，先 subscribe，再 open。订阅前的上下文不匹配返回 MEDIA_BUSY，提供者尚未取得订阅键。已接纳后若 open 返回上下文错误，在原上下文重试 open，保留已排队事件，切勿重复订阅。原始 C 调用者须自行遵守服务的线程约束。应用退出事件循环前，先停止提供者并关闭、释放流。该接纳检查由新版 Media 接口库执行，旧库仍要求调用方自行保证上下文匹配。

**关闭订阅。** 在绑定上下文显式 close。线程或上下文不符时返回 MEDIA_BUSY，队列仍有效，恢复原上下文后重试。若已经调用提供者且 stop 失败，重复关闭仍返回该错误。用 Subscription::stop_failure(source, key) 区分提供者故障。此时故障实例隔离至进程退出，禁止再次使用。析构或移动赋值覆盖活动订阅前必须恢复原上下文，否则终止进程。

## 4　定义自己的接口包

从 [Scalar](scalar/interface) 开始，在独立工程中更换包名、接口名、全局 ID、C 符号和方法。平台源码无需改动。

- 在 `include/<小写包名>/<接口的 snake_case 名>.h` 定义具名 C 结构体，例如 `typedef struct scalar_scale_ops { … } scalar_scale_ops_t`。每个成员是返回 int32_t 的函数指针。第一个参数固定为 void *，供桥接层传递实例。后续参数依次为输入和尾部输出。错误时调用方忽略输出。
- 用 `plugin_add_interface` 指定 PACKAGE、ID、VERSION、INDEX、INSTANCE 和 API。同一包共享主次版本，每个接口占用独立的正整数索引。INSTANCE 可取 SHARED 或 INDEPENDENT。稳定 ABI 使用固定宽度整数、自然对齐和不透明指针。禁止跨库传递 STL、C++ 对象或异常。
- 默认工具支持有符号及无符号 32/64 位整数、float、double、显式声明的对象指针和单个 int64_t 输出。无输出映射为 void 或 None。传入 OBJECT_HEADER、OBJECTS 和 views.hpp 定义借用视图。双输出示例通过 PAIR 指定可按声明顺序解构为两个 int64_t 的返回类型。超出这一形态时由接口包补充适配。
- [Media](media/interface) 展示字节串、UTF-8、资源释放、上下文约束与错误码转换。ERRORS 的六个值依次为无效参数、能力不足、ABI 不匹配、越界、未知异常和合法区间末值。前五项必须为正的 int32 值，取它们的最小值作为连续区间下界。区间外错误映射为未知异常。ERROR_TYPE 和 CONSUMER_ERROR 指定作者侧与调用侧异常。PYTHON_SUPPORT 导入 convert、translate_error。CONTEXT 类型提供 check() 用于调用前检查。
- 首次建立或追加版本时，单独配置 `-DPLUGIN_REVIEW_ABI=ON`。审查构建目录 `generated/<包名>/<接口名>/abi.json` 与原始 C 声明、布局、错误域和所有权。经审查后将候选记录纳入接口包的 `abi/<接口名>.json`。评审配置禁止安装。正常配置只读取已批准记录。每个默认生成包独占一个源码目录，不能遗漏记录中的角色。已批准记录与原始二进制须独立保存。
- 用 `VERSIONS 0 1 2` 显式列出实际发布的次版本，默认仅 0。版本可以不连续。使用 SINCE 按槽位列出引入次版本，例如 `0,1,2`。同一主版本内保持原顺序、签名、语义、实例策略、所有权、错误值和索引。只追加方法，保留 GInterface 总槽数 SLOTS，默认 6。容量耗尽或不兼容变化需要新主版本与独立库身份。同一进程只部署同一 GType 身份的一份接口库。
- 批准记录必须包含 id、type、major、index、shared、slots、errors、versions、methods。缺项、重复键、错误类型或未知项均拒绝。首次建档只在记录不存在时使用评审模式。已有记录损坏时请从可信基线恢复，不能删档后用当前声明替代历史。独立保存原始二进制，发布前验证新旧组合。
- 安装后由 `包名::Services` 提供接口库，`包名::接口名` 供插件目标选择适配版本。C 应用取 descriptor，注册、获取实例，并以主次版本、索引和历史前缀精确字节数调用 query。旧次版本按末字段的 offsetof 加字段长度计算。不得读取查询范围以外的槽。C++ 句柄会在绑定时缓存双方共同支持的前缀。
- 手工适配时用 `plugin_publish_interface` 发布 ID、VERSION、SERVICES、FILES，可选 BINDING 和 BRIDGE。按最新到最旧次版本发布。每个 FILES 目录为该次版本提供 registration.o、adapter.cpp.in、stateless.c，也可从构建树传入 BRIDGE 对象目标。接口库实现 `plugin_interface_t` 和类型检查，登记入口实现 `plugin_attach`，通过 `plugin_register_extension` 提交构造、销毁和槽初始化函数。参考 [Text 接口](text/interface/formatter.c)、[注册入口](text/interface/registration.c)、[C++ 句柄](text/interface/include/text/formatter.hpp) 及 [Python 绑定](text/interface/text_formatter.py)。句柄通过静态 interface_id、major_version、minor_version、is_shared 和 get_descriptor() 描述合同。私有构造函数接收 `std::shared_ptr<void>`，将 plugin::PluginManager 声明为友元。Python 绑定提供 contract(minor)，返回接口类型、次版本、必需方法及参数个数、转换函数。普通插件作者无需自行操作 GType。
- 审核每个版本发布的头、方法顺序、GI 所有权、SONAME 和原始二进制。使用 `plugin-run --prefix ... python3 .../share/plugin/tools/check_interface.py MANIFEST GIR` 对照已审核的 [Media 清单](../../tests/plugin/media.json) 检查实际 typelib。架构位宽、操作系统、GLib、Python 和工具链兼容性需要分别验证。

接口包需要在提供者取得借用输入前绑定资源时，可按 Media 的 AsyncService 配置 PREPARE_HEADER。私有头定义每个方法的 `<包名>_<角色>_prepare_<方法>`，参数依次为接收者及该方法全部输入。返回包内 int32_t 状态。非零时不调用实现，准备函数自行保证失败不改变原请求。普通方法无需该选项。

接口包的附带文件可用 `plugin_install_file(media_services media_support.py "${CMAKE_INSTALL_DATADIR}/plugin/python")` 一次声明安装及核验。源文件在配置时制作快照。生成文件在包配置结束时统一核验。手写包须在调用 plugin_verify_package 之前登记所有文件。用空前缀试装并从外部工程导入目标，检查 CMake 导出和迁移结果。

在 Linux 上使用 Unix Makefiles 或 Ninja 构建接口包。服务库链接、注册对象编译、GI 扫描与编译各自成功后写入构建树内的摘要。注册桥沿用已有的编译启动器，要求编译命令包含唯一的 `-o 文件.o`。整包构建核对输入和产物，安装前再次只读检查。若手工替换产物、丢失摘要或首次从旧构建树迁移，运行 `cmake --build BUILD --clean-first` 后重新安装。不要手工补写摘要。正常增量构建无需清理。

发布前执行完整构建，再安装到空前缀。声明、批准记录和生成物必须与编译结果匹配。直接安装改过声明的构建树、重新配置后跳过构建、缺少注册对象或 GI 产物均须重新构建。历史核对使用独立 Git 基准执行 python3 tests/plugin/compatibility/history.py BASE，禁止覆盖已发布版本的槽位。

## 5　编写插件

同一模块只声明一项业务接口。使用小写字母开头的 ID，后续可含小写字母、数字和下划线。CMake 的 DEPENDS 只列出固定模块 ID。按需注入的业务对象作为接口参数传递。使用 TARGET_VERSION 选择已安装的历史适配，VERSION 仅标记插件自身版本。

| 语言 | 作者实现 | 构建方式 |
| --- | --- | --- |
| [C11](scalar/plugins/c) | 包级前缀的 operations 常量表。有状态实现另提供 create 和 destroy，创建失败返回空指针。使用具名状态码 | LANGUAGE C、SOURCES。无状态实现加 STATELESS |
| [C++17](scalar/plugins/cpp) | 可默认构造、析构不抛异常的普通类。方法参数和返回类型必须精确匹配。静态和重载方法不适用于默认工具 | HEADER、CLASS。其他源文件通过 SOURCES 或 target_sources 添加 |
| [Python](scalar/plugins/python) | 无参构造，普通同步实例方法。可继承。构造后不得替换方法。抛出包定义的异常供绑定转换 | LANGUAGE PYTHON、CLASS、SOURCE。可指定单文件或包含 __init__.py 的包 |

原生入口仅导出 peas_register_types。C 的实例状态只在调用期间借用，不得由其他模块释放。C++ 适配在 ABI 内侧捕获异常。Python 的异步业务通过普通方法接收请求对象。错误签名在导入时失败，构造异常使该实例无法通过就绪检查。不要依赖 Python 模块在重新激活时重置全局变量。

## 6　部署与回归

先用 `plugin-check DIRECTORY...` 校验文件、模块 ID、语言、依赖存在性、ELF 架构和入口。它不会执行插件。依赖深度、循环、接口槽和构造状态在运行期检查。搜索根只覆盖本层和直接子目录。更深的目录应单独指定。原生模块省略 Loader，Python 模块要求 Loader=python、X-Language=python，生成入口还要求唯一的作者文件或包。禁止就地覆盖运行中的目录。部署时把插件描述与相应原生库或 Python 入口及作者模块一起移动，保留相对路径。将平台、接口包、libpeas 放入相应的库搜索路径。可重复使用 plugin-run 的 --prefix 参数。单独打包时在 PATH 中提供 plugin-check，执行 `bash tools/plugin/package.sh PREFIX ARCHIVE.tar.xz`，并保存同名 SHA256 文件。独立前缀不会自动收集外部系统依赖。请在新目录解包并运行真实消费程序，核对库、typelib 和 Python 绑定来源后再切换部署目录。

自动化入口为 `ctest --test-dir BUILD --output-on-failure`。开发配置在独立临时目录执行安装和迁移。Sanitizer 配置覆盖原生接口库与模块。使用 `python3 tests/plugin/compatibility/matrix.py capture NEW_DIRECTORY PLATFORM_PREFIX` 为新构建采集基线，保存原始二进制和校验值。Tests 与 Examples 分开安装时，capture 追加 --examples 参数，指向 Examples 中的 share/plugin/examples/plugin。兼容性夹具使用 lib 布局。使用 `verify BASELINE OTHER` 校验两份制品并运行固定矩阵。验证命令不调用编译器。不得覆盖已有基线，也不得将本次创建的样本当作既往正式版本。

### 从安装目录复验

以下命令从 Tests 组件运行。PLATFORM 包含 Runtime、Development 和 Tools，EXAMPLES 与 TESTS 分别指向对应组件的安装前缀，可与 PLATFORM 相同。所有安装组件须来自同一构建。外部依赖按第 1 节设置。使用 lib64 安装时将最后一个参数改为 lib64。

    python3 "$TESTS/share/plugin/tests/plugin/integration.py" \
      --platform "$PLATFORM" --examples "$EXAMPLES/share/plugin/examples/plugin" --libdir lib

只复验声明变异时，执行以下命令。此项无需 Tools，但要求 Development 内的生成器、模板、Clang 和 Python。

    python3 "$TESTS/share/plugin/tests/plugin/compatibility/schema.py" \
      --tools "$PLATFORM/share/plugin/tools" --examples "$EXAMPLES/share/plugin/examples/plugin"

生成的 Python 入口为 `id.py`，同目录不能同时存在 `id/__init__.py`。作者须在 `_id.py` 与 `_id/__init__.py` 中选择一种。手写公开入口允许单文件或独立 Python 包，二者互斥。重名冲突应在新前缀解决，并用新进程复验。静态检查不会隔离外部 Python 搜索路径和解释器缓存。

部署目录在受信范围内按规范路径去重。不同目录内相同模块 ID 视为冲突。构建暂存目录只清理先前登记的作者文件。作者由单文件改成包或反向变化时，安装到新前缀。归档内链接应使用相对路径且不得离开前缀。

## 性能结果的解释

`tests/plugin/faults/measure.cpp` 在计时外逐字节核对输出。4 KiB 和 1 MiB 结果包括接口调用、业务处理、输出复制和释放。标量数据按批次报告平均耗时的分位数。比较两次构建时应固定 CPU、输入、工具链、插件集合、加载顺序与分配器环境，并保留独立进程自比和交替对照。部署路径变化可能影响堆布局。需要归因时另行观测分配与释放，默认环境成绩单独保留。
