# 重构实现与验收记录

本文记录 `refactor_plan.md` 在当前源码中的落实情况，以及仍需在 WTDKP4C5-S1 实机上完成的验收。这里严格区分三类结论：源码可证明的行为、ESP-IDF 构建结果、硬件运行结果。构建通过不等于产品安全验收通过，尤其不能替代真实引脚、传感器时序、道路阈值和视障用户测试。

## 功能影响

产品构建固定为 headless，仍保留独立的 assistive camera service、Pico 行人检测、TinyF、observation/语义融合、本地危险告警、I2S 输入输出，以及板级资源校验通过后的 Wi-Fi 和云服务。LCD、Touch、LVGL、Brookesia、显示 BSP 与 Calculator/2048 等界面层不再进入产品依赖闭包；这不会删除或门控任何辅助功能。

以下故障均按“本地优先、云端降级”处理：

- Wi-Fi 未配置、NVS 不可用或 C5 transport 不安全时，不启动云 worker；Camera、Pico、TinyF、本地告警和 I2S 继续启动。
- 云端超时、任务过期或内存准入失败时，只取消对应云任务，不阻塞本地 observation 和临界告警。
- Camera 或 TinyF 暂时不可用时发布 `UNAVAILABLE`/clear 状态，防止旧数据继续参与融合；另一个本地传感器继续运行。
- 云视觉整帧路由缓冲只在 C5 transport 可用、云视觉配置为 `SET`、相机格式兼容且 Pico 首轮 warmup 已释放后创建；任一前提不满足时不占用该 PSRAM。

代码没有改写、迁移、清空或打印任何 Wi-Fi 凭据、API key 或导航令牌。NVS 初始化失败时不执行全量擦除。

## 方案落实状态

| 阶段 | 当前状态 | 尚未完成的验收 |
| --- | --- | --- |
| Phase 0 可观测基线 | 已实现 runtime metrics、任务栈、heap、Camera、推理、TinyF、I2S 与端到端告警延迟指标 | 需要实机 monitor 采集稳定值和 p95 |
| Phase 1 资源与离线启动 | 本地服务已脱离 Wi-Fi 门控；NVS 非破坏性失败；GPIO、控制器、总线和时钟统一登记 | C5 transport、reset 和精确板内走线仍未确认 |
| Phase 2 内存 | 已关闭 PSRAM XIP、CSI 降为两帧、检测使用 newest-frame；各云请求按实际输入和配置上限动态计算峰值后再做 heap 准入 | 需要 30 分钟并发压力和 largest block 实测 |
| Phase 3 observation/告警 | 已实现有界 observation bus、TTL/health/clear、单任务状态 owner、本地临界 WAV 和音频抢占 | 距离阈值与 100 ms p95 需实机道路验证 |
| Phase 4 语音与云调度 | 已实现固定 worker、有界队列、deadline、代次取消和过期结果抑制 | 没有已验证的本地 wake-word/VAD；TTS provider 仍是有界非流式兼容路径 |
| Phase 5 产品构建 | 产品固定为无屏依赖闭包；LCD/BSP/LVGL/Brookesia/apps 均不参与构建，核心服务 fresh build 通过 | YOLO11n 多类别资产与 8 MiB 实机运行 profile 仍缺失 |
| Phase 6 发布 | 已有带版本、构建目录和 SHA-256 校验的发布清单工具 | C5 同源构建、干净提交、flash/monitor、故障矩阵和 soak 未完成 |

## 当前实现架构

### 启动与连接

启动顺序不再等待 Wi-Fi：`speech_player`/语义、语音入口、TinyF、Camera/Pico 先启动，连接与云模块后置。Wi-Fi 初始化是幂等的，失败后由后台任务按 500 ms 到 10 s 退避重试；断线状态使用原子变量维护，避免 Camera、Wi-Fi 事件和监督任务之间的数据竞争。

当 SSID 为空时，STA/network stack 不会主动连接。日志只报告配置状态为 `SET` 或 `EMPTY`。C5 transport 或 NVS 不可用时不会创建云视觉整帧路由缓冲，也不会创建 LLM、Vision、ASR/TTS 等大栈 worker，从而把内存留给本地闭环。

### 板级资源

`board_resources` 现在统一登记两类资源：

- GPIO：Camera SCCB/reset/pwdn/XCLK、TinyF UART、麦克风 I2S、扬声器 I2S、显示、触摸、USB 保留别名和 C5 transport。
- 非 GPIO 外设：I2C、UART、I2S、SPI/SDIO controller、LEDC timer/channel 与 Camera XCLK clock router。

BSP 与资源校验共用 `board_resource_pins.h`，减少同一板级常量的副本。启动时输出不含凭据的资源摘要，并分别统计本地 GPIO 冲突、C5 GPIO 冲突、本地 controller 冲突和 C5 controller 冲突。

资源摘要还会输出不含凭据的 `transport_signature`，由 transport 类型、controller 和所有 transport GPIO 共同生成。只有在精确板版与配套 C5 固件核对完成后，才可把该值人工填入 `BOARD_RESOURCES_C5_PINOUT_SIGNATURE`；任一 transport、controller 或 GPIO 后续变化都会使已有确认自动失效，避免旧的“已确认”布尔值误放行新配置。

`BOARD_RESOURCES_STRICT_BUILD_CHECK` 可把已知冲突提升为编译错误，但诊断期默认关闭。运行时只有在 transport 类型符合板级预期、精确板版引脚已人工确认、且无 C5 GPIO/controller 冲突时，才允许启动 C5/Wi-Fi；本地服务不会因为 C5 校验失败被链接掉或停止。任何本地资源冲突仍是发布阻断项，不能把“本地继续启动”理解为硬件冲突已经安全。

当前产品 defaults 已依据仓库内同型号板历史实机日志选择 Hosted SDIO1：CLK=18、CMD=19、D0..D3=14..17、reset=13。这组值不再与 Camera XCLK=20、麦克风 GPIO21..23 或 TinyF GPIO10/11 重叠，但历史日志不能替代当前精确板版与配套 C5 固件核验；`BOARD_RESOURCES_C5_PINOUT_CONFIRMED` 仍须人工确认，未确认时运行时安全门会阻止 C5 transport。

### Camera 与本地视觉

- `EXAMPLE_ENABLE_ASSISTIVE_CAMERA_SERVICE` 是 CSI capture、Pico 生命周期、视觉 observation 和云快照的唯一 owner，不依赖任何屏幕组件。
- 原 Camera app 自有的 `app_video`、pipeline、face/pedestrian wrapper、传感器 JSON 和拍照/取景 LVGL 页面已经删除；剩余 UI 源码不在产品组件闭包中。
- CSI MMAP 缓冲由 4 块降为 2 块，使用驱动协商后的 width、height、pixel format、stride 和 `bytesused`，并按项目内 `esp_video_mman.c` 的契约检查 `mmap == NULL`。
- Capture 任务只负责取帧、轻量提交和及时 QBUF；Pico 使用单个 staging 帧，忙时覆盖旧待处理帧，不累积 FIFO。
- 云视觉使用单个按相机实际尺寸分配的 RGB565 staging 帧，并严格晚于 Pico 首轮 warmup 懒分配；瞬时分配失败按 5 s 到 60 s 退避重试，尺寸不兼容只关闭当前 stream 的云路由，本地 Pico 不受影响。低优先级 worker 下采样为最多 320 x 240 的单快照。capture 最多每个快照周期执行一次有界整帧复制后立即 QBUF，不执行 JPEG、Base64 或 HTTP；复制耗时仍须用实机 metrics 验证。
- 第一帧 8 s 未到或连续 5 s 无帧时，当前 stream 清理后退避重开；失败时发布视觉 `UNAVAILABLE`。
- Pico 分配或推理异常时释放并按 250 ms 到 8 s 退避重建 detector，不逐帧热循环。
- 首帧 warmup 最多阻塞云端 30 s；超时后 fail-open 并标记视觉不可用，避免 Camera 故障把语音/云路径永久锁死。
- XCLK 最多尝试 5 次并指数退避。上游 `esp_video` 没有项目可安全调用的 deinit/重复 init 契约，因此 `esp_video_init()` 本身仍是本次启动中的一次性初始化；若它失败，目前不能在同一 boot 内完整重建 video subsystem，这是明确的剩余限制。

仓库当前真正运行的是 `pedestrian_detect_pico_s8_v1`，只识别行人。组件历史名称中出现 `yolo_vehicle_debug` 不代表已经具备车辆、红绿灯或电动车识别，不能据此作产品声明。

### TinyF 与 observation

TinyF 不再等待 Wi-Fi 或固定延迟 25 s。UART 初始化在 reader 任务内执行，失败后按 500 ms 到 10 s 退避重试；连续串口错误会卸载并重建驱动。距离帧默认只拒绝显式零置信度，`MIN_CONFIDENCE=1` 只是 bring-up 初值，仍需依据实机数据调高。

所有 observation 携带 source、sequence、timestamp、TTL、health 和 update/clear 类型，由优先级 6 的单一 bus task 串行维护状态。距离 TTL 为 300 ms；超时、退出危险区或传感器不可用会清除旧状态。视觉和导航也使用各自 TTL/代次，过期数据不能继续触发语义融合或播报。

### 音频抢占

本地音频队列深度固定，带 request ID、优先级、绝对 TTL、dedup key、完成状态和取消代次。任务优先级为：observation 6，TinyF/本地 speech 5，Camera/Pico 4；云 HTTP 临界区按 background/normal/user 临时调度为 1/2/3，并使用带优先级继承的 FreeRTOS mutex。

0.3 m 临界距离事件不经过 HTTP、LLM 或云 TTS，直接提交内置 WAV。它会取消录音和过低优先级云链，打断正在播放的外部 WAV/TTS，但不会误取消内置高优先级本地样本。播放循环在每个 I2S 分块检查 deadline 和取消状态，因此已经开始播放的过期云音频也会停止。

麦克风 RX 与扬声器 TX 使用同一套带任务所有权的音频路径预约。录音预约后等待现有 TX 释放才启动 I2S RX；播放在取得 TX mutex 后再次检查录音预约，消除检查与启动之间的竞争。已播放或已排队的 HIGH/CRITICAL 本地告警优先于新录音；并发录音调用者不能清除另一个任务的预约。

### 云任务

ASR、LLM、Vision 和 TTS 均使用固定 worker 与有界队列，不再为每个请求创建临时大栈任务。共享 HTTP slot 的等待有上限，所有用户可见结果在 HTTP、解析和 callback 分发前后重复检查 deadline、网络代次和取消代次。

HTTP gate 的 warmup 等待和 mutex 竞争均按短周期检查调用方取消条件。已经过期、断网或被新 generation 取代的请求会在取得 slot 前退出；只有仍有效的请求在独占 slot 后执行动态 heap 准入，避免取消任务继续占住共享网络资源。

- 显式麦克风请求使用 newest-wins；新请求、断网或临界告警会清空旧录音/TTS 队列并取消在途 HTTP。
- ASR 的绝对 TTL 覆盖 warmup 等待、音频等待、录制、HTTP、JSON 解析和 callback 分发，取消后不会上传残缺录音。
- LLM/Vision 输出使用独立 generation 与 callback barrier；旧 callback 即使晚到，也不能再排入 TTS。
- callback 在 dispatch mutex 外执行，避免 callback 重入造成死锁；同步取消会识别 worker 自身重入。
- 正文只接受严格 schema、UTF-8 和长度校验；HTML、错误 JSON 或模糊字段不会作为“答案”送入 TTS。

### 导航桥

导航桥的 transport 默认是 disabled。正式启用只能选择 HTTPS，并由用户在 git-ignored 的 `components/navigation_bridge/private/` 中提供证书和私钥；明文 HTTP 仅供显式开发测试。HTTPS 响应添加 HSTS，测试工具默认验证 CA，只有显式 `--insecure-http` 才允许开发 HTTP。

每个 endpoint 先做 Bearer 鉴权，再计入全局限速，匿名请求不能消耗已认证客户端配额。JSON body 有大小、类型、字段白名单、TTL/代次和敏感字段限制。令牌或证书均由用户手动配置，工具从环境变量或隐藏输入读取，不写入仓库。

## 8 MiB PSRAM 内存措施

下表只统计能由源码尺寸直接证明的整帧常驻区域。它不包含 detector tensor/workspace、任务栈、网络栈、TLS、驱动对象和堆碎片，不能代替实机 heap metrics。

| 区域 | 审计基线 | 当前设计 |
| --- | ---: | ---: |
| Flash XIP PSRAM 映射 | 3,499,432 B | 0 B（defaults 已关闭） |
| 640 x 480 RGB565 CSI 帧 | 2,457,600 B（4 块） | 1,228,800 B（2 块） |
| 检测待处理整帧副本 | 1,228,800 B（2 块） | 614,400 B（1 块 newest-frame） |
| 云视觉路由整帧 staging | 0 B | 614,400 B（transport、配置和 warmup 均就绪后） |
| 320 x 240 RGB565 云视觉快照 | 153,600 B | 153,600 B |
| 可直接计算合计 | 7,339,432 B | 2,611,200 B（云视觉启用） |

按上述审计基线，云视觉可用时整帧/XIP 可计算区域减少 4,728,232 B，约 4.51 MiB。C5 transport 被安全门阻止或云视觉配置为空时不会创建 614,400 B router 与 153,600 B snapshot；即使启用云视觉，也先保证 Pico 首轮模型/算子分配完成。仅本地路径可直接计算的常驻帧为 1,843,200 B。产品构建不再包含任何 LCD framebuffer 或 UI 像素缓冲。

云端不再使用一组静态峰值声明。每个请求在进入共享 HTTP slot 前，依据实际输入和当前 Kconfig 上限计算本次准入预算：

| 云任务 | 动态峰值预算 | 最大单块预算 |
| --- | --- | --- |
| LLM | request body + `2 * MAX_RESPONSE` + 16 KiB | request body 与 response 上限的较大值 |
| Vision | `max(2 * snapshot + 64 KiB, MAX_REQUEST + MAX_RESPONSE + 64 KiB)`；snapshot 使用实际尺寸与配置尺寸的较大有界值 | snapshot、request、response 三者的较大值 |
| ASR | 按实际 sample 数累加 PCM、WAV、Base64、JSON body、response 与 64 KiB 工作余量 | WAV、JSON body、response 三者的较大值 |
| TTS | `4 * (MAX_RESPONSE + 1) + 64 KiB` | `MAX_RESPONSE + 1` |

云任务取得共享 HTTP mutex 后才执行 heap 准入。默认要求本次任务动态峰值之外仍保留 2 MiB PSRAM free，最大单块需求之外仍保留 1 MiB PSRAM largest-block，并保留 64 KiB internal reserve + 32 KiB TLS/HTTP headroom。准入失败返回 `NO_MEM` 并取消云任务，大缓冲不回退到内部 SRAM。

因此，代码层面已经消除了最明显的 8 MiB PSRAM 超配路径，但不能据此断言所有 OOM 已在硬件上解决。最终门槛仍是本地核心服务全部运行后：PSRAM free >= 2 MiB、PSRAM largest block >= 1 MiB、内部 SRAM free >= 64 KiB、内部 SRAM largest block >= 32 KiB，且 30 分钟压力测试 minimum free 不持续下降。

16 MiB Flash 不是此前“语音/距离/视觉轮流不灵敏”的主要原因；这些症状更符合 PSRAM 峰值、共享 HTTP 阻塞、任务优先级和启动门控问题。最终 app/partition 余量仍必须以本轮 fresh build 产物为准。

## 时序措施与可验证指标

- Camera/Pico/TinyF/本地 speech 在网络之前启动，断网不再造成 45 s + 25 s 的本地感知空窗。
- Camera capture 与 Pico 都使用优先级 4，TinyF 与本地 speech 使用 5，observation 使用 6；云 HTTP 使用 1/2/3，避免网络长请求压住本地安全链。
- 云快照下采样位于本地推理和 observation 之后，Camera capture 不执行 JPEG、Base64 或 HTTP。
- 所有云 job、TTS 队列和 I2S 播放都执行 deadline；过期结果不播报。
- 距离 observation TTL 为 300 ms，clear 立即生效；临界告警使用本地 WAV 并可抢占云音频/录音。
- `runtime_metrics` 记录 Camera FPS/DQBUF/copy、inference/frame age/overwritten、TinyF 时间戳、麦克风 slot 峰值、任务栈以及 `distance_to_audio_us`。

目标是用 TinyF frame 到首个 I2S write 的实机数据验证临界告警 p95 < 100 ms、最大 < 200 ms。代码具备测量和抢占路径，不等于该数值已经通过硬件测试。

## 隐私与默认行为

- TTS、麦克风和 LLM boot test 默认关闭。
- 周期性环境音频上传默认关闭，并且还需要显式 proactive consent；它不是本地唤醒方案。
- 主动云视觉默认关闭，并且需要单独 image-upload consent。
- 导航服务 transport 默认 disabled；HTTPS 证书、私钥和 Bearer token 不在仓库中生成或保存。
- 网络/API 配置只允许用户在 `idf.py menuconfig` 手动维护；日志只输出 `SET`/`EMPTY`。
- 串口 `test mic` 暂时保留为已验证的显式录音触发入口，直到硬件按键或合格本地 wake/VAD 引擎接入。

## 最终软件构建记录

最终构建必须使用独立 `SDKCONFIG`，不能覆盖用户本地 `sdkconfig`：

```powershell
. C:\esp\v5.5\esp-idf\export.ps1
idf.py -B build_release_final_headless `
  -D SDKCONFIG=tmp/sdkconfig.release_final_headless build
idf.py -B build_release_final_headless size
```

### 2026-07-17 当前轮状态

- ESP-IDF v5.5 独立 `SDKCONFIG` fresh headless build：**通过**。
- app：`0x37bde0`（3,653,088 B）；11 MiB factory 分区剩余 `0x784220`（68%）。
- bootloader：`0x5b80`，bootloader 区剩余 `0x480`（5%）。
- partition table：3,072 B；Pico 行人模型：435,280 B。
- app SHA-256：`4705E5E602E3436E9C5C8069E2C845364FDD6BADB429E8D89DFAB8E067164654`。
- 组件闭包包含 Camera/IMX219、Pico、TinyF、speech、voice input、ESP-Hosted 和云组件；不包含 apps、显示 BSP、LVGL、Brookesia 或 FreeType。
- ELF 符号审计：Camera、Pico、TinyF、speech、voice input 和 cloud audio 核心入口均存在，UI 符号匹配为 0；源码中 `nvs_flash_erase()` 调用为 0。
- `git diff --check` 通过；用户 `sdkconfig` diff 为 0；敏感配置赋值 diff 为 0；导航测试脚本 Python 语法检查通过。
- 构建目录：`build_product_headless_20260717`；独立配置：`tmp/sdkconfig.product_headless_20260717`。
- 该结果只证明编译、链接、分区和依赖闭包，不证明 8 MiB PSRAM 实机峰值、传感器时序或道路告警指标。
- HTTPS 导航变体需要用户自有证书/私钥，默认 disabled 分支构建不能替代 HTTPS 实际握手测试。
- C5 slave 必须从对应 `esp-hosted-mcu/slave` 源码目录独立构建；历史 merged image 不能冒充当前配套构建。

发布清单脚本只在 P4/C5 都来自明确 build/source 目录、项目版本匹配干净 git 描述且所有产物位于相应 build 目录时，才允许 `release_qualified=true`。当前工作树包含未提交重构且 C5 同源构建尚未提供，正式发布资格必然不成立。

## 实机发布阻断项

以下项目不能由静态代码或交叉编译替代：

1. 在准确板版和配套 C5 固件上核对 SDIO1 CLK18/CMD19/D0..D3=14..17/reset13，再手动确认 `BOARD_RESOURCES_C5_PINOUT_CONFIRMED` 并填写启动日志给出的签名。
2. flash 后通过 monitor 确认 Camera 首帧、连续流、XCLK、Pico warmup/recovery、TinyF UART/confidence 和左右麦克风 slot。
3. 测量本地服务全开、云任务运行和取消后的 free/minimum/largest block；完成 30 分钟并发压力且无 OOM、堆持续下降或队列增长。
4. 注入 Camera 无帧、TinyF 断流、Wi-Fi 断开、ASR/TTS/Vision 超时与低 PSRAM，确认本地告警始终可用且旧结果不播报。
5. 验证临界距离告警的 first-audio p95/最大值、普通 TTS 和录音抢占、退出危险区 clear，以及 0.8/0.5/0.3 m 阈值的真实道路适用性。
6. 接入经许可并在 P4 验证的本地 wake-word/VAD 或明确硬件按键；在此之前不能宣称语音可监听率达到 95%。
7. 提供真实 YOLO11n 多类别模型、类别表、模型分区和 8 MiB PSRAM profile；在此之前产品能力仅为 Pico 行人检测。
8. 完成 8 小时 soak、100 次冷启动/断电启动、50 次 Wi-Fi 重连和 20 轮云超时故障循环。
9. 从同一版本源码生成 P4 app/bootloader/partition/model 与 C5 slave，记录地址、版本和 SHA-256 后再生成正式 merged image。

发布步骤和清单字段见 `docs/release_process.md`。
