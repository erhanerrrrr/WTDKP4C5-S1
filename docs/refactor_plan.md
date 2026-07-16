# “听见世界的色彩”固件重构实施方案

> 项目：基于 ESP32-P4 + ESP32-C5 的视障朋友出行探索伙伴  
> 硬件基线：ESP32-P4，8 MiB PSRAM，16 MiB Flash，板载 ESP32-C5 负责 Wi-Fi/BLE  
> 文档状态：审计后实施草案  
> 更新时间：2026-07-17

> 实机范围更新：最终展示不安装显示屏。产品构建固定为 headless，LCD、Touch、LVGL、Brookesia、显示 BSP 和界面应用不进入依赖闭包；本文后续提到的 optional UI/preview 仅保留为历史设计背景，不属于当前交付或验收目标。Camera、Pico、TinyF、语义播报、I2S、Wi-Fi 与云能力仍必须保留。

## 1. 文档目标

本文档将当前代码审计结果整理为可分阶段实施、可测量、可回滚的重构方案。重构目标不是单纯缩小固件或整理目录，而是确保设备在无屏、断网、慢网和云服务异常时，仍能稳定完成本地环境感知和紧急提醒。

本文档本身不修改任何运行代码、凭据或设备配置。所有实施阶段都必须单独构建、烧录并进行硬件验证，不能以“编译通过”代替产品验收。

## 2. 不可破坏的产品约束

### 2.1 必须始终保留的核心能力

以下能力不得因为关闭 LCD、拆除 UI、优化内存或更换云服务而被删除：

- 摄像头采集。
- 本地视觉检测。
- TinyF/ToF/激光距离采集。
- 由视觉和距离 observation 生成语义事件。
- I2S 音频输出和本地危险告警。
- 用户配置完成后的 Wi-Fi、ASR、LLM、云视觉和云 TTS 路径。

### 2.2 无屏边界

无屏模式只能停止以下内容：

- LCD 和背光初始化。
- Touch 初始化。
- LVGL 任务和显示缓冲。
- Brookesia 及计算器、2048、设置页等屏幕应用。

无屏模式不能停止摄像头、检测器、距离传感器、语义融合、语音告警、I2S、Wi-Fi 或云服务。

### 2.3 凭据和用户配置边界

- 不修改、迁移、清空或打印任何 Wi-Fi 凭据、API key、token 或 bearer secret。
- 不通过批量重写 `sdkconfig` 或 `sdkconfig.defaults` 的方式更新配置。
- 网络和 API 凭据只能由用户在 `idf.py menuconfig` 中手动设置。
- 固件不得在 NVS 版本异常或空间不足时直接执行全量 `nvs_flash_erase()`。
- 日志只能报告凭据状态为 `SET` 或 `EMPTY`，不得报告实际内容。

## 3. 当前审计基线

### 3.1 构建和 Flash 基线

- ESP-IDF 5.5 干净配置构建通过。
- 当前应用 BIN 约 3.61 MB。
- `factory` 应用分区为 11 MB，当前应用空间充足。
- Pico 行人模型约 435 KB，当前 `pedestrian_det` 分区为 1 MB。
- 16 MB Flash 不是当前“不灵敏”问题的直接原因。
- P4/C5 预编译固件与当前源码不同步，不能继续作为正式发布物使用。

### 3.2 已确认的 PSRAM 占用

干净构建的链接映射显示，当前配置把约 3,499,432 字节的代码和只读数据放入 PSRAM。结合确定性的帧缓冲，8 MiB PSRAM 的已知预算如下：

| 项目 | 字节 | 约 MiB | 性质 |
| --- | ---: | ---: | --- |
| 物理 PSRAM | 8,388,608 | 8.00 | 硬件上限 |
| XIP 代码、rodata、eh_frame | 3,499,432 | 3.34 | 启动后常驻 |
| CSI 640×480 RGB565 四帧 | 2,457,600 | 2.34 | 常驻 DMA 帧 |
| 检测 640×480 RGB565 双帧 | 1,228,800 | 1.17 | 常驻检测副本 |
| 云视觉 320×240 RGB565 快照 | 153,600 | 0.15 | 常驻快照 |
| 已知合计 | 7,339,432 | 7.00 | 未含模型和网络 |
| 已知剩余 | 1,049,176 | 1.00 | 不能满足当前云缓冲 |

上述预算尚未包括：

- ESP-DL 模型变量和工作区。
- Wi-Fi Remote、LwIP、TLS 和 HTTP 动态内存。
- Base64、JSON、JPEG 和 WAV 临时副本。
- 任务控制块、队列、互斥锁和内部 SRAM 任务栈。
- 堆碎片导致的最大连续块损失。

### 3.3 云音频峰值

当前 ASR 和 TTS 共用 `CONFIG_CLOUD_AUDIO_MAX_RESPONSE_BYTES=2097152`，每次请求固定申请 2 MiB 响应缓冲。

- 3 秒、16 kHz、mono、16-bit PCM 原始数据为 96,000 字节。
- PCM 扩容、WAV、Base64、完整 JSON body 和 2 MiB response 会在不同阶段重叠。
- 3 秒 ASR 峰值约 2.3 MiB。
- 3 秒探测加最长 10 秒续录的峰值约 3.1 MiB。
- TTS 解析时 response、Base64 decoded 数据和 WAV 可能同时存在，峰值可能超过 4 MiB。
- body 和 response 在获取全局 HTTP 锁之前分配，因此排队也可能先消耗内存。
- PSRAM 分配失败后回退到普通 `malloc`，会进一步挤压内部 SRAM。

### 3.4 已确认的 GPIO 冲突

GPIO 冲突必须先于任务优先级和算法参数处理。

| 配置路径 | C5/Wi-Fi 引脚 | 冲突对象 | 结果 |
| --- | --- | --- | --- |
| 干净默认 C5 4-bit SDIO | D0=20，D1=23，D2=21，D3=22 | Camera XCLK=20；麦克风 I2S BCLK=21、WS=22、DIN=23 | Wi-Fi 同时与相机时钟、麦克风冲突 |
| 旧本机 Hosted SPI | MOSI=7 | 摄像头 SCCB/I2C SDA=7 | Wi-Fi 与相机控制总线冲突 |
| 旧本机 Hosted SPI | CS=10 | TinyF UART TX=10 | Wi-Fi 与距离传感器引脚冲突 |
| C5 reset 配置 | defaults 同时保留新旧 GPIO13 reset 符号；干净配置的活动值回落为 GPIO53 | 板上 C5 EN/reset 实际连线待确认 | reset 配置可能被忽略，导致 C5 冷启动或恢复失败 |

实际实施前必须根据原理图、板级连线和启动日志确认设备当前运行的是 SDIO 还是 SPI。没有完成该确认前，不得猜测新的 GPIO 数值。

BSP 头文件还把 GPIO20 定义为 `BSP_USB_POS`。即使当前不启用 USB，该别名也必须纳入 `board_resources` 冲突检查，避免未来重新启用功能时再次复用活动引脚。

### 3.5 已确认的时序问题

- 本地传感器先等待 Wi-Fi IP 最多 45 秒；超时后永久跳过摄像头、检测器和 TinyF。
- TinyF 在 Wi-Fi 成功后仍额外延迟 25 秒启动。
- 自动语音监听采用“录 3 秒、云 ASR、等待 5 秒、再录”的轮询方式，理想监听占空比不超过 37.5%，实际更低。
- 录音和播放被软件强制互斥；播放期间的手动录音请求被直接拒绝。
- ASR、TTS、LLM、云视觉共用一个没有优先级和 deadline 的全局 HTTP 互斥锁。
- 云音频超时为 45 秒，云视觉超时为 60 秒，LLM 首次请求还固定延迟 30 秒。
- 距离危险事件虽然包含 `priority` 和 `interrupt`，执行层只提取文本并进入普通 FIFO，不执行抢占。
- TinyF 只在不超过 800 mm 时进入告警区，同一区间 20 秒才重报一次。
- 视觉只接受约 1 FPS，播报再限 2 秒，并要求中心行人至少两次稳定命中。
- Camera、TinyF、录音和云 TTS 多为优先级 4，检测任务为优先级 3；高负载时检测会被持续抢占。
- TinyF 和检测任务跨核直接修改无锁的语义全局状态。
- TinyF 离开危险区时没有提交 clear observation，旧距离可能长期污染后续视觉融合。

## 4. 重构后的目标架构

目标架构必须把本地安全闭环和云端增强彻底分开：

```text
board_resources
    ├── camera_capture_service ── frame_router ── local_perception_service
    ├── distance_service
    ├── audio_input_service
    └── audio_output_service

local_perception_service ─┐
distance_service ─────────┼── observation_bus ── hazard_tracker
navigation_service ───────┘                         │
                                                    ├── local_alert_channel
                                                    └── enrichment_job_queue

local_alert_channel ── audio_arbiter ── I2S output

connectivity_service ── cloud_scheduler
                           ├── ASR client
                           ├── LLM client
                           ├── cloud vision client
                           └── TTS stream client ── audio_arbiter

optional UI ── 只订阅状态和 observation，不拥有传感器
```

### 4.1 `board_resources`

职责：

- 保存唯一的 GPIO、外设控制器、DMA、时钟和总线资源表。
- 在构建期检查重复 GPIO。
- 明确 C5 transport、摄像头 SCCB、TinyF UART、I2S RX/TX、LCD、Touch 的所有权。
- 启动时只输出非敏感的资源映射摘要。

禁止：

- 在 `main.cpp`、BSP 和各组件 Kconfig 中分别维护互相冲突的引脚副本。
- 同一 GPIO 被两个已启用外设注册。

### 4.2 `camera_capture_service`

职责：

- 独占 IMX219 XCLK、SCCB、CSI、V4L2 和帧缓冲生命周期。
- 使用驱动实际协商的 width、height、pixel format、stride 和 bytesused。
- 以 `FrameDescriptor` 提供帧，不直接暴露会被重新 QBUF 的裸指针。
- 使用有界帧池、引用计数或明确的 copy ownership。
- 失败后退避重启，并报告 degraded 状态。

首轮资源目标：

- CSI MMAP 缓冲从 4 块降到 2 块。
- Capture task 不执行 JPEG、Base64、云 HTTP 或长时间 CPU 下采样。
- 本项目链接的是 `esp_video_mman.c` 提供的自定义 `mmap`，失败时返回 `NULL`；必须按该实现检查空指针，不能套用 POSIX `MAP_FAILED`。
- 云视觉快照和模型输入由 frame router 异步生成。

### 4.3 `local_perception_service`

职责：

- 无 UI、无 Wi-Fi 依赖。
- 输出带 timestamp、frame_id、model_version、category、confidence 和 box 的 observation。
- 使用 newest-frame 策略，旧帧自动过期。
- 记录 inference time、input frame age、overwritten frame count。

模型路线：

- 第一阶段保留 Pico 行人模型，先保证稳定闭环。
- 多类别 YOLO11n 不与基础架构重构同时上线。
- YOLO11n 上线前必须单独测量模型工作区、最大连续块、推理时间和分区需求。
- 8 MiB PSRAM 下不得默认复制完整模型参数和多个全分辨率帧。

### 4.4 `distance_service`

职责：

- 开机立即启动，不等待 Wi-Fi、云端、LCD 或模型 warmup。
- 保存原始 distance、confidence、timestamp、valid 和 sensor health。
- 过滤低 confidence、异常跳变和过期数据。
- UART 错误后能够重启驱动和任务。
- 进入、换区、退出都提交 observation。

距离阈值必须只有一份产品定义。首轮建议将“采集阈值”“语义风险阈值”“重复播报策略”分开配置，不再在 TinyF 和 speech 两个组件中各写一套常量。

### 4.5 `observation_bus` 与 `hazard_tracker`

职责：

- 单一任务拥有所有融合状态，传感器只能向有界队列提交 observation。
- 任何 observation 必须携带 timestamp 和 TTL。
- 建议初始 TTL：距离 300 ms、视觉 2 s、导航上下文 10 s；最终以实测采样率调整。
- 距离 clear 事件立即清除旧危险状态。
- 视觉和距离只有在空间、时间都匹配时才能融合。
- 语义去重按 hazard key 分开维护，不能使用一个全局 last signature 互相覆盖。

### 4.6 `audio_arbiter`

音频输出分为三类：

| 通道 | 优先级 | 行为 |
| --- | ---: | --- |
| 本地临界危险告警 | 最高 | 立即取消/暂停录音，打断普通 TTS，直接播放本地资源 |
| 用户主动问答 | 中 | 高于主动云扫描，可取消过期回答 |
| 环境描述和主动云播报 | 低 | 可合并、延迟、丢弃或取消 |

必须实现：

- 真正的 preemption，不把 `interrupt` 只当 JSON 字段。
- request ID、deadline、TTL、cancel 和 completion 状态。
- 正在播放的普通云 TTS 可被临界本地告警中断。
- 临界告警不发起 HTTP，不等待云 TTS。
- 录音被临界告警中断后必须明确取消本次 ASR，不能上传残缺音频。
- 普通播报队列需要去重和合并，不能无限积累。

### 4.7 `audio_input_service`

- 启动时同时测量左右 I2S slot，自动选择有效通道或由板级配置明确指定。
- 禁止每 512 samples 执行一次 `malloc/free`；改用启动时分配的固定转换缓冲。
- 使用本地 wake word 或 VAD，目标监听占空比大于 95%。
- 不能通过持续上传环境音频模拟本地唤醒。
- 正常 TTS 播放期间可暂停 VAD，但临界告警结束后必须自动恢复。

### 4.8 `connectivity_service`

- 唯一拥有 Wi-Fi/ESP-NETIF 初始化、连接、断开和重连状态。
- 传感器服务不调用或等待 connectivity API。
- LOST_IP 时清除所有云服务 ready 状态。
- 网络恢复后只恢复云任务，不重新初始化本地传感器。
- 设置 UI 只能发送“连接请求”，不得直接拥有 Wi-Fi 生命周期或打印密码。

### 4.9 `cloud_scheduler`

优先级从高到低：

1. 用户主动 ASR/问答。
2. 用户主动请求的当前画面描述。
3. 非紧急语义补充。
4. 主动环境扫描。

调度要求：

- 使用固定数量 worker，不再为每个请求创建一个 8–16 KiB 任务。
- 每个 job 必须有优先级、deadline、最大内存、取消标志和 retry policy。
- 低优先级 job 在内存不足、用户交互或临界危险期间直接取消。
- HTTP 锁等待有超时，不能使用 `portMAX_DELAY`。
- provider client 使用 cJSON 和响应 schema，禁止把错误 HTML/JSON 原文直接送入 TTS。
- ASR、LLM、vision 和 TTS 分别设置响应上限，不能共用 2 MiB 缓冲。

## 5. 目标内存策略

### 5.1 第一阶段释放目标

| 修改 | 预计释放 |
| --- | ---: |
| 关闭 `SPIRAM_XIP_FROM_PSRAM` | 约 3,499,432 字节 |
| CSI 帧从 4 块降到 2 块 | 1,228,800 字节 |
| 移除一个完整检测帧或改为模型尺寸 | 最高约 614,400 字节/帧 |
| ASR response 从 2 MiB 改为 16 KiB | 2,032 KiB/请求 |
| TTS 改 128 KiB 流式 ring | 若 provider 支持增量音频，约 1,920 KiB/请求 |

关闭 XIP 后代码回到 Flash 执行。该修改不会删除任何功能，但必须重新测量推理速度和 PSRAM 总线负载。

XIP、CSI 帧数和 ASR response 上限的收益可以直接计算；TTS、ASR request body 和云视觉的流式收益只有在对应 provider 协议验证通过后才能计入最终预算。

### 5.2 动态内存规则

- 模型工作区在云服务启动前完成一次性分配。
- 本地核心服务启动后，不允许再出现超过 512 KiB 的临时分配。
- ASR PCM ring 建议不超过 128 KiB；长录音必须流式消费。
- 如果 provider 不支持流式上传，必须限制最长录音，使用单一预分配缓冲并增量 Base64 编码，禁止同时保留 PCM、WAV、Base64 和完整 JSON 的多份副本。
- ASR 文本响应建议上限 16 KiB。
- LLM 和云视觉文本响应建议上限 16 KiB。
- TTS 接收和播放 ring 建议 64–128 KiB；前提是 provider 支持流式响应，并且客户端完成增量 JSON/Base64 解码、音频格式和采样率协商。
- JPEG、Base64 和 JSON body 应优先流式生成，避免同一图片存在三份完整副本；若服务端不接受 chunked body，则使用单一有上限的预分配 body，不做重复副本。
- PSRAM 分配失败不得无条件回退到内部 SRAM；必须按 job 优先级降级或拒绝。
- 记录 `free`、`minimum_free` 和 `largest_free_block`，不能只记录 total free。

### 5.3 暂定内存验收门槛

本门槛在首次硬件 profile 后可收紧，但不得降低安全余量：

- Camera、Pico、TinyF、audio input/output 全部运行后的 PSRAM free 不低于 2 MiB。
- 稳态 PSRAM largest block 不低于 1 MiB。
- 内部 SRAM free 不低于 64 KiB。
- 内部 SRAM largest block 不低于 32 KiB。
- 连续 30 分钟压力测试中 minimum free 不持续下降。
- 任意低优先级云任务失败不得导致本地任务退出或重启。

## 6. 目标时序和调度策略

### 6.1 启动顺序

```text
非破坏性 NVS 初始化
    -> board_resources 校验
    -> audio output + 本地告警
    -> distance service
    -> camera capture
    -> local perception
    -> audio input + local wake/VAD
    -> 异步 Wi-Fi/C5
    -> cloud scheduler
    -> optional UI
```

本地安全闭环不得等待网络 ready bit。

### 6.2 相对优先级

优先级由高到低：

1. 临界告警提交和本地音频控制。
2. 距离采集与 observation 提交。
3. 摄像头 DQBUF/QBUF 和音频 DMA 服务。
4. 本地推理。
5. 用户主动云请求。
6. 主动云扫描、日志和 UI。

最终数值和 core affinity 由 FreeRTOS runtime stats 决定。初始建议将推理和摄像头数据处理分置双核，但在确认 ESP-Hosted、I2S 和 CSI 驱动任务 affinity 前不硬编码。

### 6.3 时序验收门槛

| 链路 | 验收目标 |
| --- | --- |
| TinyF 有效帧 -> 本地告警首个 I2S sample | p95 < 100 ms，最大 < 200 ms |
| 临界告警在 ASR/vision HTTP 压力下 | 与空闲状态满足相同门槛 |
| 摄像头帧 -> 推理开始 | p95 frame age < 250 ms |
| 本地视觉 observation | p95 < 模型推理 p95 + 300 ms |
| 本地 wake/VAD 可监听时间 | > 95% |
| 云 job 等待 | 到 deadline 自动取消，不无限等待 |
| 过期 TTS | 不播放 |

## 7. 分阶段实施计划

### Phase 0：建立可观测基线

修改内容：

- 增加统一 runtime metrics，不改变现有功能路线。
- 记录 PSRAM/internal free、minimum free、largest block。
- 记录任务 runtime、core、stack high-water mark。
- 记录 camera FPS、DQBUF wait、copy time。
- 记录 inference time、frame age、overwritten frames。
- 记录 TinyF frame timestamp、semantic timestamp、audio first-sample timestamp。
- 记录 microphone read latency 和左右 slot peak。
- 启动时输出非敏感 GPIO/transport 摘要。

验收：

- 不输出任何凭据。
- 日志本身不显著改变视觉和音频时序。
- 可以从一次 monitor 日志重建端到端延迟。

功能影响：所有现有功能继续运行，不主动禁用任何模块。

### Phase 1：修复 GPIO 和离线安全启动

修改内容：

- 根据原理图确定 C5 transport 和最终 GPIO。
- 建立 `board_resources` 并加入重复 GPIO 构建检查。
- 定点清理废弃的 C5 reset 非敏感符号，确认活动 reset GPIO 与板上 EN/reset 连线一致。
- 摄像头、Pico、TinyF、speech 和 I2S 不再等待 Wi-Fi。
- 删除 TinyF 固定 25 秒启动延迟。
- Wi-Fi 改为后台连接和重连。
- NVS 异常处理改为非破坏性错误上报。
- 移除密码和完整用户语音文本日志。
- 增加主动上传 consent gate；即使 API key 已配置，未经用户同意也不启动周期性环境音频或图像上传。
- 临界距离先改为固定本地音频并绕过 HTTP；完整的播放中断和录音取消状态机在 Phase 3 实现。

验收：

- 完全断网启动，Camera、Pico、TinyF 和本地音频仍工作。
- C5 联网时麦克风、Camera XCLK/SCCB 和 TinyF 均无 GPIO 抖动或驱动重配。
- 反复冷启动和复位时，C5 reset GPIO 能可靠控制实际 EN/reset 引脚。
- NVS 异常不擦除用户配置。
- API key 已配置但未授权主动上传时，不产生周期性音频或图像请求。

功能影响：只改变启动和资源所有权；本地核心能力全部保留，云功能在联网后恢复。

### Phase 2：修复内存超配

修改内容：

- 定点关闭 PSRAM XIP，并人工核对配置 diff；禁止使用可能重写凭据字段的 `save-defconfig` 或批量配置脚本。
- CSI 缓冲从 4 块降到 2 块。
- 实现 `FrameDescriptor` 和有界 frame pool。
- 云视觉、检测和 UI 不再各自保存完整相机帧。
- 模型启动时输出 `profile_memory` 摘要。
- ASR/TTS/vision 改为分模块内存上限；在验证 provider 协议后使用流式处理，否则使用单一有界缓冲。
- 移除语音读取循环中的高频 `malloc/free`。

验收：

- 满足第 5.3 节内存门槛。
- Camera + Pico + TinyF + wake/VAD + 周期云请求并行 30 分钟无 OOM。
- 关闭 XIP 后推理时间回归在可接受范围内。
- 低内存时只取消低优先级云任务，本地告警继续运行。

功能影响：不删除任何核心能力；可能降低云任务并发，优先换取稳定性。

### Phase 3：重构 observation、hazard 和本地告警

修改内容：

- 引入统一 `observation_bus`。
- 语义状态改为单任务 owner。
- observation 增加 timestamp、TTL、source、sequence 和 health。
- 统一距离阈值和状态机。
- 距离进入、换区和退出都产生事件。
- 临界距离改为本地 WAV/本地固定词汇，不再经过云 TTS。
- 实现 audio arbiter 和真正的 preemption。

验收：

- 满足第 6.3 节距离告警时序。
- ASR、TTS、LLM、云视觉全部超时时，临界距离仍即时播报。
- 不再出现过期距离与新视觉错误融合。
- 并发提交 observation 不产生竞态或损坏上下文。

功能影响：危险告警变为本地确定性路径；普通环境描述和问答仍可使用云端。

### Phase 4：重构语音与云调度

修改内容：

- 本地 wake word/VAD 替换周期性环境音频上传。
- 建立固定 worker 的 cloud scheduler。
- ASR、LLM、vision、TTS 使用独立 deadline 和响应上限。
- 主动视觉扫描设为最低优先级，可随时取消。
- 在 provider 支持的前提下，TTS 使用流式接收、增量 Base64/音频解码和播放 ring；不支持时使用有界 spool 并限制文本长度。
- 严格解析 provider JSON，错误响应不进入语音播放。
- 为云视觉和环境音频增加显式用户同意、脱敏和最小化上传。
- 导航 HTTP 接口增加认证、配对、速率限制和敏感字段保护。

验收：

- wake/VAD 可监听占空比大于 95%。
- 普通云任务不能阻塞用户主动问答。
- 云端最坏超时不影响 Camera、Pico、TinyF 和本地告警。
- 未经同意不进行主动音频或图像上传。
- 未认证客户端不能注入导航播报或触发相机上传。

功能影响：主动云扫描在未授权或资源不足时停止；本地核心能力不受影响。

### Phase 5：视觉能力和产品构建拆分

修改内容：

- 将产品 headless build 与 UI/demo build 分开。
- 产品构建不链接 LCD、Touch、LVGL、Brookesia、Calculator 和 2048。
- 保持 Camera/Pico/TinyF/speech/cloud 服务作为产品组件。
- 对 YOLO11n 320、多类别类别表、模型分区和运行内存进行独立评估。
- 只有 YOLO11n 在 8 MiB PSRAM 上通过压力测试后才替换 Pico。
- 明确车辆、行人、红绿灯、电动车等类别的策略和告警优先级。

验收：

- headless build 与 UI build 均可构建。
- headless build 的 Camera、检测、TinyF、speech、Wi-Fi/cloud 功能清单完整。
- 多类别模型不存在 OOM、连续块不足或不可接受的 frame age。

功能影响：产品固件停止 UI/demo，但不停止任何核心辅助功能。

### Phase 6：发布和硬件回归

修改内容：

- 建立 P4/C5 配套版本矩阵。
- 保存 P4 app、bootloader、partition table、model 和 C5 slave 固件的版本与 SHA-256。
- 生成完整 flash 命令和地址清单。
- 预编译 merged image 必须由当前 commit 生成。
- 发布记录包含 menuconfig 非敏感选项、构建结果、烧录结果和 monitor 摘要。

验收：

- 新板可从空 Flash 完整烧录并启动。
- P4 与 C5 transport/version 匹配。
- 模型分区存在且模型 hash 正确。
- 断网、重连、传感器异常和云超时测试通过。
- 完成至少 8 小时连续 soak、100 次冷启动/断电启动、50 次 Wi-Fi 断开重连和 20 轮云超时故障循环。

## 8. 硬件和故障测试矩阵

| 场景 | Camera/检测 | TinyF | 本地告警 | 云服务 | 预期行为 |
| --- | --- | --- | --- | --- | --- |
| 无 Wi-Fi 凭据 | 运行 | 运行 | 运行 | 停止 | 本地辅助功能完整 |
| Wi-Fi 断开 | 继续 | 继续 | 继续 | 取消/等待重连 | 不重启传感器 |
| 云视觉 60 秒超时 | 继续 | 继续 | 继续 | 当前 job 失败 | 无本地延迟 |
| ASR/TTS 超时 | 继续 | 继续 | 继续 | 当前语音链失败 | 临界告警可抢占 |
| 相机无帧 | 重启并降级 | 继续 | 距离告警继续 | 不上传旧图 | 播报视觉不可用状态 |
| TinyF 无数据 | 继续 | 重启并降级 | 视觉告警继续 | 正常 | 不使用旧距离 |
| PSRAM 低水位 | 继续 | 继续 | 继续 | 取消主动 job | 不触发内部 SRAM OOM |
| 播放普通 TTS 时出现近障碍 | 继续 | 继续 | 立即打断 TTS | 普通 TTS 取消 | 告警满足 100 ms p95 |
| 录音时出现近障碍 | 继续 | 继续 | 立即打断录音 | ASR job 取消 | 不上传残缺录音 |
| 关闭 LCD/UI | 继续 | 继续 | 继续 | 正常 | 只停止显示层 |

## 9. A/B 验证顺序

为避免同时修改过多变量，硬件验证按以下顺序执行：

1. 仅增加 metrics，记录当前 baseline。
2. 仅修复 GPIO，确认三个外设能同时稳定工作。
3. 仅关闭 PSRAM XIP，比较 free/largest block 和 inference time。
4. Camera buffer 从 4 降至 2，比较丢帧和内存。
5. 固定音频缓冲和 response 上限，比较 ASR/TTS 峰值。
6. 临界距离切到本地告警，进行 ASR/vision 超时压力测试。
7. 引入 observation queue 和 TTL，验证融合行为。
8. 最后引入本地 wake/VAD 和 cloud scheduler。

每一步必须保留上一阶段日志，出现退化时回滚该阶段代码，不回滚或改写用户凭据。

## 10. 预计涉及的代码边界

| 范围 | 主要修改方向 |
| --- | --- |
| `main/main.cpp` | 缩减为启动编排，移出传感器、Wi-Fi 和预览实现 |
| `components/wtdkp4c5_s1_board` | 统一板级资源和 GPIO 校验 |
| `components/yolo_vehicle_debug` | 改为无 UI perception service，修复帧所有权和任务生命周期 |
| `components/pedestrian_detect` | 暴露模型 memory/profile 信息 |
| `components/tinyf_laser` | 健康状态、confidence、TTL、clear 和重启 |
| `components/speech` | hazard tracker、本地告警和 audio arbiter |
| `components/voice_input` | 固定缓冲、slot 选择、本地 wake/VAD |
| `components/cloud_audio` | 拆分 ASR/TTS client、流式处理、取消和限额 |
| `components/cloud_llm` | 固定 worker、deadline、严格响应解析 |
| `components/cloud_vision` | 快照所有权、流式编码、最低优先级主动扫描 |
| `components/runtime_gate` | 由 scheduler 替代全局无期限 HTTP mutex |
| `components/navigation_bridge` | 认证、配对、速率限制和隐私字段保护 |
| `components/apps` | UI 只订阅服务，产品构建不链接 demo |
| `sdkconfig.defaults` | 仅调整非敏感默认项；不得触碰凭据字段 |
| `partitions.csv` | 仅在模型方案确定后调整模型分区 |

## 11. 完成定义

只有同时满足以下条件，才能认为重构完成：

- GPIO 无冲突，P4/C5 transport 与硬件连线一致。
- 断网和无屏时，本地核心能力全部运行。
- 内存和时序满足第 5.3、6.3 节门槛。
- Phase 2 的 30 分钟压力测试通过，最终发布还需完成至少 8 小时 soak，且无 OOM、任务退出、重启、堆持续下降或队列无限增长。
- 100 次冷启动/断电启动、50 次 Wi-Fi 重连和 20 轮云超时故障循环全部通过。
- 临界距离告警不依赖网络，并能打断普通播报和录音。
- 视觉、距离和导航 observation 都有 timestamp、TTL 和 clear 行为。
- 云端任务有优先级、deadline、取消和内存上限。
- 未经授权不主动上传环境音频、图像或导航敏感信息。
- 用户凭据从未被代码、脚本或构建过程改写。
- headless 产品构建没有 UI，但 Camera、检测、TinyF、speech、I2S、Wi-Fi/cloud 功能完整。
- `idf.py build`、硬件 flash、monitor 和故障矩阵均有记录。
- 发布的 P4、模型和 C5 固件来自同一版本清单并带 hash。

## 12. 第一批实际改动建议

第一批提交应保持范围小，只做以下四件事：

1. 新增只读 runtime metrics 和 GPIO 资源报告。
2. 建立 `board_resources` 并消除当前 GPIO 冲突。
3. 让 Camera/Pico/TinyF/本地 speech 脱离 Wi-Fi 启动门控。
4. 将临界距离告警改为固定本地音频并绕过 HTTP；Phase 3 再实现完整抢占、录音取消和恢复状态机。

第一批不同时进行 YOLO11n 替换、UI 大规模删除或云 provider 更换。先建立稳定的本地安全闭环，再进行内存池和云调度重构。

## 13. 实施前必须确认的决策

以下事项会影响硬件连线、用户体验或模型路线，不能由实现人员自行猜测：

| ID | 决策 | 确认依据 | 未确认时的处理 |
| --- | --- | --- | --- |
| D1 | C5 最终使用 SDIO 还是 SPI | 原理图、板级连线、C5 固件和启动日志 | 不修改 GPIO，不进入 Phase 1 硬件提交 |
| D2 | 麦克风实际接左 slot 还是右 slot | 示波器/I2S peak 实测和麦克风 L/R 引脚 | 启动时同时测量两路，不固定假设左路 |
| D3 | 距离 caution/warning/critical 阈值 | 产品安全需求和真实道路测试 | 保留当前采集，先修复本地临界告警，不宣称阈值完成 |
| D4 | 本地 wake word/VAD 引擎 | 许可证、P4 支持、内存和中文唤醒准确率 | 关闭主动环境音频上传，保留显式触发录音 |
| D5 | Pico 还是多类别 YOLO11n | 8 MiB PSRAM profile、类别需求和推理延迟 | Pico 作为稳定基线，不直接切换模型 |
| D6 | 主动云视觉/音频是否默认启用 | 用户同意流程和隐私要求 | 默认不主动上传，仅响应显式用户请求 |
| D7 | 本地固定告警词汇和声音 | 视障用户测试、可理解性和紧迫度 | 至少保留通用障碍警报，不用云 TTS 替代临界告警 |
| D8 | ASR/TTS/vision provider 是否支持流式协议 | 官方协议、抓包和最小请求验证 | 使用单一有界缓冲，不宣称流式内存收益 |

任何需要用户决定的 `menuconfig` 项都只提供手动操作说明；实现和测试过程不得替用户填写或改写凭据。

## 14. 关键审计证据索引

| 结论 | 代码位置 |
| --- | --- |
| PSRAM XIP 已启用 | `sdkconfig.defaults:15-18` |
| Camera 请求四块 640×480 RGB565 缓冲 | `main/main.cpp:726-748`、`main/main.cpp:1344-1363` |
| CSI MMAP 缓冲使用 PSRAM | `managed_components/espressif__esp_video/src/device/esp_video_csi_device.c:29` |
| 检测保存两块完整 RGB565 帧 | `components/yolo_vehicle_debug/yolo_vehicle_debug.cpp:180-232` |
| 云视觉保存 320×240 快照 | `components/cloud_vision/cloud_vision.c:579-648` |
| 云音频固定 2 MiB response | `sdkconfig.defaults:86-100`、`components/cloud_audio/cloud_audio.c:719-797`、`components/cloud_audio/cloud_audio.c:1330-1385` |
| C5 SDIO 与 Camera XCLK、microphone I2S 引脚重叠 | `managed_components/espressif__esp_hosted/Kconfig:648-712`、`sdkconfig.defaults:52`、`sdkconfig.defaults:178-186` |
| C5 reset 新旧符号不一致 | `sdkconfig.defaults:165-168`；干净 reconfigure 后活动 GPIO 为 53 |
| 旧 SPI 与 Camera/TinyF 引脚重叠 | `sdkconfig:2835-2842`、`main/main.cpp:637-638`、`sdkconfig.defaults:54-57` |
| Wi-Fi 门控本地传感器 | `main/main.cpp:395-416`、`main/main.cpp:1712-1724`、`main/main.cpp:1827-1842` |
| TinyF 固定延迟 25 秒 | `main/main.cpp:619-632` |
| 云 HTTP 使用全局无限等待 mutex | `components/runtime_gate/runtime_gate.c:119-145` |
| 距离模板提前走 cloud TTS | `components/speech/speech_semantics.c:322-380`、`components/speech/speech_semantics.c:470-484` |
| TTS handler 忽略 priority/interrupt | `components/cloud_audio/cloud_audio.c:426-445` |
| TinyF 800/300 mm、20 秒重报 | `components/tinyf_laser/tinyf_laser.c:29-34`、`components/tinyf_laser/tinyf_laser.c:138-168` |
| Vision 约 1 FPS 且要求稳定命中 | `components/yolo_vehicle_debug/yolo_vehicle_debug.cpp:25-38`、`components/yolo_vehicle_debug/yolo_vehicle_debug.cpp:630-658`、`components/speech/speech_semantics.c:224-267` |
| `esp_video` 自定义 `mmap` 的失败契约及堆遍历异常注释 | `managed_components/espressif__esp_video/src/esp_video_mman.c`、`main/main.cpp:1375-1381`、`main/main.cpp:1845-1846` |
| NVS 异常时执行全量 erase | `main/main.cpp:1628-1633` |
| 设置模块存在敏感日志风险 | `components/apps/setting/Setting.cpp:741-750`、`components/apps/setting/Setting.cpp:803-808` |
