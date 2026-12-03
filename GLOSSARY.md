# RoDAQ 术语表

RoDAQ 是面向工业机器人的数据采集应用。操作者可以查询录制覆盖和可交付产物。

## 设计与接口

**接口契约（Interface Contract）**

调用方与被调用方必须共同遵守的可验证约定，包括类型与 ABI、所有权与借用期限、生命周期、调用顺序、并发与重入、错误和超时语义、资源上界及兼容性。实现可以不同，但外部可观察行为不得单方面改变。

设计文档统一使用“契约”；具体条款根据性质使用“规则”“协议”“语义”或“边界”等更具体的术语。

## 录制

**录制任务（Recording Task）**

操作者对数据来源、录制策略和交付要求的持久定义，也是录制控制与历史查询的基本对象。

**任务配置（Task Configuration）**

RoDAQ 为一个录制任务保存的来源、录制链路和输出等参数。

**任务配置文件（Task Configuration File）**

描述录制任务如何采集、保存和保留数据的 JSON 文件，可用于任务导入和导出。

**部署配置（Deployment Configuration）**

运维为一台运行节点定义的服务接入、允许使用的资源与全局约束。RoDAQ 自有部署配置采用严格 JSON 表示。

**严格 JSON（Strict JSON）**

Deployment、Task metadata/config、Volume marker 和 Segment Manifest 等 RoDAQ 自有 JSON 边界采用的有界严格表示：拒绝重复键、非法 UTF-8/NUL、NaN/Infinity 以及大小、深度和节点超限。通用字段由 Core/Server 验证，插件私有字段由具体插件验证；各格式独立版本化。第三方原生格式不因此转换。

**部署代次（Deployment Generation）**

一次通过校验并被守护进程采用的不可变部署配置身份。运行中的录制实例绑定其启动时的部署代次，后续修改 `deployment.json` 不会原地改变该实例。

**资格运行环境标识（Qualified Runtime Profile ID）**

由 Core/Deployment 在 daemon 启动时根据发布支持矩阵解析的运行环境身份，覆盖会影响 backend 兼容性的 OS/架构、精确插件 build、ROS 2 distro/RMW 以及声明为关键的 process-shared 依赖版本/identity。它不是 Plugin 提供的 environment fingerprint，也不包含瞬时 Topic、Broker、网络或设备状态。

**生效录制配置（Effective Recording Configuration）**

本次实例解析得到的 Task 配置、Deployment Generation、Qualified Runtime Profile、精确插件身份、输出卷、协议/QoS 事实和有效资源限制。使用已有 config_version 与 Manifest/Descriptor 关联，不建立额外 effective_config_id 或持久恢复权威。

**链路资源档位（Pipeline Resource Profile）**

运维在部署配置中为一条录制链路定义的具名资源额度。任务配置按名称引用该档位。

**录制链路（Pipeline）**

任务内从采集到存储的一条路径，由一对采集器与存储器组成，可承载多条数据流。

**录制实例（Recording Instance）**

一个录制链路的一次运行，用于区分新旧执行、资源归属、迟返隔离以及关联其录制结果。录制实例不是跨数据流的记录排序空间。

**准备屏障（Prepare Barrier）**

Start/Resume 开放接纳前，各 Pipeline 在门关闭期间完成配置与资源准入、插件 create/prepare 和本地就绪验证，并取得首个粗粒度 Segment Reservation。所有 Required Pipeline 就绪后共享 Task 时间原点；Optional 失败单独呈现。后续真实 I/O 仍可能失败。

**任务重置（Task Reset）**

在 Stopped 且旧执行静止后，幂等删除该 Task 的 Data。任务定义与身份保留；只有全部物理清理及资源结算成功才清零 Task Retention Timeline。部分失败保留累计基线和未结算额度，不跨重启恢复旧 Reset 操作。
**任务保留时间轴（Task Retention Timeline）**

Task 开放接纳期间累计的单调时间，多 Pipeline 共用同一映射，重叠时段只累计一次。Pause、Stop、停机不累计；Start/Resume 延续基线。重启只从有效 final Manifest 最大范围恢复已提交基线。无法证明基线安全时拒绝自动回收。

**播放锚点（Playback Anchor）**

每个 Recording Instance 在 Prepare 时采样的一对 monotonic/realtime，用于之后的标准回放时间投影。壁钟跳变不改写该实例既有映射，不持久保存独立 Clock Epoch 状态。

**待删除对象（Pending Deletion）**

已准入删除但未完成物理清理和资源结算的对象。Catalog slot、deleting_pending 与 DataCharge 保留责任，失败按 1～60 秒封顶退避重试，并公开数量、计费字节和有界错误；不是持久 Ledger 或 Recovery Journal。

## 插件

**采集器插件（Acquisition Plugin）**

为 RoDAQ 提供一类数据源接入能力、交付数据流及其记录的插件。

**存储器插件（Storage Plugin）**

为 RoDAQ 提供一种录制格式的写入与封口能力的插件。

**录制组合（Backend Combination）**

一条录制链路选用的采集器、数据流载荷编码和存储器产物约定。受支持的录制组合有对应的读回或回放证据。

**插件配置描述（Plugin Configuration Schema）**

插件随版本提供的机器可读参数结构与约束，用于在创建实例前检查插件专有配置。它描述字段结构，不替代插件自身的协议语义校验。

**链路生效约束（Effective Pipeline Limits）**

由 Task 引用的 Pipeline Resource Profile、Core 全局/Volume capacity、配置语义和系统硬上限解析出的本次 Pipeline 有效限制。插件不申报 Resource Plan；与 Role 行为直接相关的 limit 由 Core 下发，backend 内部无法精确按实例控制的资源通过配置、进程级限制和 qualification 管理。

## 数据与产物

**数据流（Data Stream）**

以 Topic 等业务地址和稳定流身份标识、具有可解释载荷的逻辑记录序列。每条数据流独立维护接纳序号。

**数据来源（Data Source）**

实际产生记录的生产者身份。来源可以在逻辑数据流保持不变时发生重启或替换；协议无法稳定识别生产者时明确标记来源身份缺失。

**来源序号作用域（Source Sequence Scope）**

来源提供的 native sequence 可被解释为顺序、重复或缺口的身份范围。只有能够把序号绑定到明确 Source、连接会话或其它记录下来的生产者域时，RoDAQ 才用它推断来源缺口；作用域不明时该值只作为诊断事实。

**流描述（Stream Descriptor）**

每条 Stream 在一个 Recording Instance 内绑定一次的不可变解释描述，包括 channel、message/schema encoding、schema bytes 与有界通用 metadata。运行中不做 Descriptor Cut；不兼容的类型/语义变化按实例失败合同处理。

**记录接纳序号（Acceptance Sequence）**

每条 Stream 在当前 Recording Instance 内于接纳提交点分配的单调序号，用于排序和覆盖结算。跨实例由 instance_id 区分记录身份；不预留持久序号区间，也不从旧进程延续序号。

**接纳提交点（Admission Commit Point）**

一次提交从可以拒绝变成必须结算的唯一切点。Record/byte budget、Payload COPY、Queue slot 和 Descriptor 关联在此之前取得；容量不足须接纳前拒绝。Segment/Volume/Commit 使用粗粒度预留，不建立逐记录物理膨胀模型。

**Pipeline Admission Gate**

每条录制链路用于建立 Start/Open、Pause、Stop 和 failure cutoff 全链路线性化边界的轻量门。它与各 Stream 自己的 Descriptor/Sequence 同步域配合，不承担插件或 Storage 工作。

**分片预留（Segment Reservation）**

Core 为一个 Segment 预留的物理字节、Segment slot 与 Commit slot/bytes 等粗粒度额度。实际物理用量由 Writer lane 更新；封口后转为 DataCharge，物理删除并结算后才释放。它不进入 Plugin ABI。

**原始载荷（Raw Payload）**

采集器收到并交给 RoDAQ 录制的原始序列化应用字节。

**载荷持有方式（Payload Holding Mode）**

Plugin 在 callback 中借用其原始序列化字节；Core 在 Accepted 前完成有界 COPY 并拥有后续 Payload 生命周期。插件可在 callback 返回后复用自身输入。结算和释放遵循 exactly-once 资源规则。

**保留样本（Retained Sample）**

MQTT 采集器在订阅时收到、由 Broker 标记为保留消息的录制样本。

**接收时间（Receive Timestamp）**

Core 在记录进入接纳路径时采集的单调时间，用于实例内排序、频率与年龄计算。MCAP log_time 由实例 playback anchor 映射，不能直接以接收时壁钟或 Task 保留时间替代。

**来源时间（Source Timestamp）**

来源提供的记录时间，与产生该时间的时钟域相关。

**分片（Segment）**

一个 Recording Instance 中由 Writer 写入、滚动和封口的一段录制。封口不等于 Commit；完整文件集合与 Manifest 经原子发布后成为可查询的 final Data。

**分片滚动（Segment Rotation）**

在任务保持录制意图期间封口当前分片，后续记录进入新分片。

**连续录制（Continuous Recording）**

持续接收和保存数据、默认保留已提交历史的录制模式。

**滚动录制（Rolling Recording）**

持续录制并维护一个保留窗口的录制模式。符合规则的窗口外已提交分片可以自动回收。

**保留窗口（Retention Window）**

Task Retention Timeline 上由成功 Commit 推进右边界的最近时间范围。窗口内数据受保护；同时配置字节上限时，字节目标不能授权删除窗口内数据。时长与字节回收使用同一录制时间排序。

**录制时间（Recording Time）**

Core 依据每个 Recording Instance 的单调接收时间和一次采样的 playback anchor 投影得到的回放时间，作为标准 MCAP log_time。来源时间另存可选 publish_time。它与 Task Retention Timeline 分别定义。

**自动回收（Automatic Cleanup）**

按照任务明确启用的保留规则删除符合条件的已提交分片。

**覆盖报告（Coverage Report）**

对录制有效时段、已知缺口与无法判定区间的证据描述。

**采集频率（Receive Rate）**

观测窗口内数据流实际到达的记录数除以窗口时长，单位为 Hz。窗口内无记录时频率为 `0 Hz`。

**写入逻辑速率（Writer Logical Rate）**

Writer 已确认写入的逻辑载荷字节在同一实例单调采样窗口内的增量速率。它独立于 Receive rate，不把接收量投影成 Writer 进展。

**存储物理速率（Storage Physical Rate）**

Writer lane 缓存的 Storage 实际物理用量，跨分段累计后按单调采样窗口计算速率。观察路径不调用插件或扫描文件。现有 Storage ABI 无法提供的 physical pending bytes 保持 unknown。

**提交滞后（Commit Lag）**

已 Seal 的分片进入 Commit 待提交阶段后尚未结算的单调等待时长。成功提交字节、最近 Data ID 和 pending 分段/字节分别来自其实际所有者；未知阶段不伪装成零。

**提交执行域（Commit Lane）**

负责 sealed Segment 文件同步、final Data 原子发布、目录同步与 Catalog 发布的有界执行域。Writer、卷探测与按 Task 分区的维护各用独立保留资源。

**可重试性（Retryability）**

结构化描述失败是否以及在什么条件下允许重试，例如永不重试、条件变化后重试、退避后重试、进程重启后重试或必须人工恢复。恢复逻辑不得从错误字符串推断可重试性。

**失败域（Failure Domain）**

表示失败归属的系统范围，例如 Request、Task Control、Pipeline、Collector、Storage、Volume、Persistence State 或 Process，用于决定隔离、恢复和告警范围。

**数据影响（Data Impact）**

失败对录制数据语义的结构化影响，例如无数据影响、仅接纳前拒绝、已接纳记录确定失败、持久结果未知、产物隔离或历史产物损坏。它与操作结果、期望控制状态和 Task 执行条件分开表达。
