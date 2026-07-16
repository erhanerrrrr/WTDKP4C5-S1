# 听见世界的色彩

[英文版本](./README.md)

## 项目简介

这是一个基于 ESP32-P4 和 WTDKP4C5-S1-1V1 开发板的无屏视障出行探索伙伴。产品构建把内存和调度资源优先留给相机、行人检测、测距和语音；LCD、触摸、LVGL、Brookesia 与示例应用不进入产品依赖闭包。

当前分支面向无屏视障出行辅助场景，保留摄像头、轻量 Pico 行人检测、TinyF 激光测距、I2S 麦克风、I2S 扬声器，以及配置后可用的 Wi-Fi、云端 ASR/LLM/视觉/TTS 能力。设备先启动本地距离、视觉和告警闭环，联网失败不会阻塞本地辅助功能。普通问题可在显式触发录音后进入 ASR -> LLM -> TTS 链路；涉及当前画面的问题进入 ASR -> 云端视觉 -> TTS 链路。当前显式录音入口是公共 API 和默认启用的串口 `test mic` 诊断命令，量产前仍需接入经过确认的硬件按键或本地唤醒引擎。周期性环境音频和图像上传默认关闭，只有同时启用功能并明确授予 consent 才会运行。

## 视障出行辅助工作流

### 模块调用关系

- 启动与联网：`app_main` 先非破坏性初始化 NVS，再依次启动本地音频、语义调度、TinyF、相机和检测服务，最后异步启动网络与云服务。NVS 或网络异常不会擦除配置，也不会阻塞本地传感器。C5 传输只有通过 `board_resources` 引脚校验后才启动。
- 语音问答：显式触发后由 `voice_input` 录音，`cloud_audio` 调用 MiMo ASR；识别到“我想问”“请问”“问一下”“帮我看看”等强触发词后继续录到 1 秒静音。普通问题送入 DeepSeek LLM，最后调用 MiMo TTS 并通过 I2S 扬声器播放；普通疑问句可直接触发 LLM，闲聊陈述和短噪声不触发。当前未集成经过验证的本地中文唤醒词引擎；串口诊断入口暂作为显式触发保底，不宣称已经具备量产级免手操作唤醒。
- TinyF 距离提醒：`tinyf_laser` 持续读取前方距离并提交带时间戳的 observation。距离数据 300 ms 未更新即失效，串口连续错误会触发驱动恢复，旧距离不会继续参与播报。
- 相机与本地视觉：独立的 assistive camera service 持有 CSI capture、Pico 生命周期和云快照，相机持续获取 RGB565 帧，`yolo_vehicle_debug` 当前加载 `pedestrian_detect_pico_s8_v1.espdl` 轻量 Pico 行人检测模型，只识别行人；检测器只保留一个待处理缓冲，推理忙时丢弃中间帧而不堆积，结果通过统一 observation 总线提交给 `speech_semantics`。整条链路不依赖显示服务。
- 云端视觉问答：相机把最近画面缩小到固定上限后更新 `cloud_vision` 的单一快照。当 ASR 问题包含“前面”“前方”“这是什么”“有什么”“帮我看”“路况”“障碍”“行人”“车”“红绿灯”“台阶”等视觉关键词时，`cloud_audio` 会把当前画面和问题一起提交给 MiMo `mimo-v2.5` 视觉模型，再将视觉回答交给 MiMo TTS 播放；该链路需要单独配置云端视觉 API key。
- 主动扫街：默认关闭。只有手动启用主动扫描并单独授予主动上传 consent 后，`cloud_vision` 才会按配置周期提交画面；忙碌、断网、过期或内存不足时直接丢弃低优先级请求。
- 导航桥：`navigation_bridge` 只有配置配对令牌后才启动，所有接口都要求 Bearer 鉴权，并对请求做限速、长度和字段校验。

### 全局语音调度策略

`speech_semantics` 和 `speech_policy` 作为轻量全局语音调度入口，统一处理距离、视觉、导航和问答相关的语音事件。调度策略按优先级抑制重复提示，避免盲人用户在移动时被低价值信息打扰。

- `critical`：前方 0.3 米内危险，使用本地预置音频，可打断普通 TTS 和录音，不依赖网络。
- `high`：需要立即动作的场景，例如近距离障碍、明显车辆风险、需要减速或转向。
- `normal`：普通环境信息，例如一般行人或导航提示，使用简短模板或云端 TTS。
- `low`：开发测试、重复状态、低价值信息，默认不主动打扰。

### 语音问题触发策略

ASR 识别文字后先在本地判断是否需要进入问答链路，再判断走普通 LLM 还是当前画面视觉问答：

- 强触发：包含“我想问”“请问”“问一下”“帮我看看”等，会继续录音直到 1 秒静音，再进入 LLM。
- 弱触发：包含“什么”“为什么”“怎么”“哪里”“能不能”“可以吗”“怎么办”“介绍一下”“解释一下”等疑问或请求表达，直接进入 LLM。
- 不触发：短语气词、闲聊陈述、无明确问题的口头禅，不送 LLM，避免误触发和浪费云端资源。
- 视觉分流：问题包含“前面有什么”“帮我看看路况”“这是什么”等当前画面意图时，不走普通 LLM，改为上传最近摄像头画面给云端视觉模型回答。
- 播放保护：设备正在 TTS 播放时不启动新一轮 ASR 问答，避免自播报误触。

### 行人播报过滤策略

Pico 行人检测只负责发现行人，是否播报由 `speech_semantics` 再过滤：

- 中心通行区：画面中间约 50% 宽度内的行人优先视为可能影响前进。
- 侧边行人：仍参与风险判断，避免完全漏报，但使用更低优先级和去重策略减少干扰。
- 稳定性：较大的中心目标可首帧进入策略；较小目标需要最近观测中重复出现，避免单帧误报。
- 距离融合：播报文案会结合有效期内的 TinyF 前方距离；过期距离会被清除，不与新的视觉结果错误融合。

### TinyF 距离播报策略

TinyF 使用 0.8/0.5/0.3 米三级风险区间，并对进入、换区、重复和退出分别处理：

- 进入 0.8 米内：进入注意区，按 20 秒最小间隔重复。
- 进入 0.5 米内：进入警告区，按 10 秒最小间隔重复。
- 进入 0.3 米内：立即播放本地障碍提示音，按 1.5 秒最小间隔重复，并抢占普通云端音频。
- 距离稳定大于 1.2 米 3 秒后退出风险状态；数据超过 300 ms 未更新时立即清除，等待新观测。

### 模型调用原则

- 本地视觉：当前运行 Pico 行人检测，只识别行人；不识别车辆、红绿灯、台阶、坑洞或通用物体。
- TinyF：本地实时运行，只输出关键距离阈值事件。
- ASR：默认只在用户显式触发录音后调用；自动监听及其主动上传 consent 均默认关闭。
- 云端视觉：只在用户问题明确涉及当前画面、前方路况或“这是什么”时调用，并使用相机最近一帧辅助回答。
- 主动扫街：默认关闭；启用和 consent 缺一不可，忙碌时跳过，不排队堆积。
- LLM：只在普通用户问题或需要自然语言组织的场景中调用；视觉问题、距离阈值提醒不调用 LLM。
- TTS：用于用户问答回复、固定模板提醒和部分普通提示；高危近距离提醒优先使用本地预置音频。

### 语音输出长度规范

- 一般紧急提醒：控制在 15 个汉字以内，先给动作指令。
- 一般问答：控制在 50 个汉字以内，直接回答。
- 介绍、解释、讲解或科普：控制在 100 个汉字以内，用户明确要求更详细时才适当展开。

## 主要特性

- **本地安全闭环**：assistive camera service、Pico 行人检测、TinyF 和本地临界告警不等待网络或显示界面。
- **相机职责拆分**：CSI capture、推理、observation 和云快照由独立无屏服务持有。
- **有界资源调度**：相机帧、observation、语音请求和云任务均采用有界队列、有效期和取消机制。
- **可抢占语音**：近距离危险能够中断普通 TTS 和录音，先播放本地告警。
- **隐私保护**：主动环境上传默认关闭，导航接口要求配对鉴权，敏感正文不写入日志。
- **运行可观测性**：周期记录内外部内存、最大连续块、相机、推理、测距、音频和任务栈指标。
- **无显示依赖**：产品构建不编译或链接 LCD BSP、LVGL、Brookesia 和界面应用。

重构的设计依据见 [重构方案](./docs/refactor_plan.md)，实现状态和实机验收步骤见 [重构实现与验收记录](./docs/refactor_implementation.md)。

## 环境搭建

### 硬件要求

- **开发板**: WTDKP4C5-S1-1V1开发板

![WTDKP4C5-S1-1V1](./docs/WTDKP4C5-S1-1V1.png#pic_center)

- **摄像头**: OV5647


### 软件环境搭建

#### 1. 安装ESP-IDF

请按照官方文档安装ESP-IDF v5.5(commit:cbe9388f45dd8f33fc560c9727d429e8e107d476)或最新版本：
- [ESP-IDF 入门指南](https://docs.espressif.com/projects/esp-idf/zh_CN/latest/esp32/get-started/index.html)

#### 2. 克隆项目

```bash
git clone <项目仓库地址>
cd WTDKP4C5-S1-1V1
```

#### 3. 配置环境变量

```bash
. ${IDF_PATH}/export.sh
```

#### 4. 安装项目依赖

```bash
# 安装管理的组件依赖
idf.py reconfigure
```

#### 5. 编译和烧录

```bash
# 配置项目
idf.py menuconfig

# 编译项目
idf.py build

# 烧录到设备
idf.py flash

# 查看串口输出
idf.py monitor
```

## WIFI/BLE使用

### 说明

- ESP32P4自身是不支持WIFI，因此使用WIFI则需要加一个支持WIFI/BLE的协处理器；
- 当前开发板搭配的是ESP32C5，使用SDIO通信。
- 只有在精确板版和配套 C5 固件核对完成后，才可启用 `BOARD_RESOURCES_C5_PINOUT_CONFIRMED`，并把启动日志中的非敏感 `transport_signature` 人工填入 `BOARD_RESOURCES_C5_PINOUT_SIGNATURE`；transport、controller 或 GPIO 变化会自动使旧确认失效。

### 使用

#### ESP32P4工程配置

打开menuconfig进入对应的配置选项，配置esp32c5作为slave

```bash
(Top) → Component config → Wi-Fi Remote → choose slave target
```

>[!NOTE] 需要注意引脚配置

#### 克隆esp32c5工程

```bash
git clone https://github.com/espressif/esp-hosted-mcu.git
cd esp-hosted-mcu/slave
```

#### 编译和烧录

```bash
# 设置目标芯片
idf.py set-target esp32c5

# 编译项目
idf.py build

# 烧录到设备
idf.py flash

# 查看串口输出
idf.py monitor
```

## 工程目录介绍

```
phone_wtdkp4c5_s1_board/
├── main/                           # 主程序源码
│   ├── main.cpp                    # 程序入口点
│   ├── CMakeLists.txt              # 主程序构建配置
│   └── idf_component.yml           # 组件依赖配置
├── components/                     # 自定义组件
│   ├── human_face_detect/          # 人脸检测组件
│   ├── pedestrian_detect/          # 行人检测组件
│   ├── speech/                     # I2S 播放与语义调度
│   ├── tinyf_laser/                # 距离采集
│   ├── voice_input/                # I2S 麦克风输入
├── CMakeLists.txt                  # 顶层构建配置
├── sdkconfig.defaults              # 默认SDK配置
├── partitions.csv                  # 分区表配置
└── README.md                       # 项目说明文档
```

### 核心组件说明

#### 1. 主程序 (`main/`)
- **main.cpp**: 无屏程序入口，先启动本地感知与告警，再异步启动网络和云模块

#### 2. AI视觉组件
- **human_face_detect/**: 人脸检测算法实现
- **pedestrian_detect/**: 行人检测算法实现

#### 3. 本地辅助组件
- **speech/**: I2S 播放、本地告警、优先级和语义融合
- **tinyf_laser/**: TinyF UART 距离采集、TTL 与恢复
- **voice_input/**: I2S 麦克风采集和自动左右 slot 选择

## 分区配置

>[!INFO]
>**自定义分区表说明 (`partitions.csv`)**
>- **nvs** (24KB): 非易失性存储，用于配置数据
>- **phy_init** (4KB): RF校准数据
>- **factory** (9MB): 应用程序固件

## 开发调试

### 查看日志
```bash
idf.py monitor
```

>[!INFO]
>**性能监控说明**
>程序内置内存监控功能，每5秒输出一次内存使用情况：
>- SRAM使用状态
>- PSRAM使用状态  
>- 内存泄漏警告

### 常用配置项
通过 `idf.py menuconfig` 可以配置：
- 摄像头分辨率配置
- Wi-Fi配置

## 组件库版本要求

### 核心框架依赖
| 组件名称 | 版本要求 | 描述 |
|---------|---------|------|
| **ESP-IDF** | v5.5.0 (commit: cbe9388f45dd8f33fc560c9727d429e8e107d476) | ESP32开发框架 |

### 摄像头组件
| 组件名称 | 版本要求 | 目标芯片 | 描述 |
|---------|---------|----------|------|
| **espressif/esp_cam_sensor** | 0.9.0 | ESP32P4 | 摄像头传感器驱动 |
| **espressif/esp_sccb_intf** | 0.0.5 | 通用 | SCCB接口驱动 |

### AI和深度学习组件
| 组件名称 | 版本要求 | 目标芯片 | 描述 |
|---------|---------|----------|------|
| **espressif/esp-dl** | 3.1.0 | ESP32S3/P4 | ESP深度学习推理框架 |

### 网络和通信组件
| 组件名称 | 版本要求 | 目标芯片 | 描述 |
|---------|---------|----------|------|
| **espressif/esp_wifi_remote** | 0.14.2 | ESP32P4/H2 | WiFi远程控制 |
| **espressif/esp_hosted** | 2.0.13 | ESP32P4/H2 | ESP托管模式 |
| **espressif/eppp_link** | 0.3.1 | 通用 | PPP协议链接 |
| **esp_serial_slave_link** | 1.1.0~1 | 通用 | 串行从设备链接 |

### 工具和实用组件
| 组件名称 | 版本要求 | 描述 |
|---------|---------|------|
| **espressif/cmake_utilities** | 0.5.3 | CMake构建工具 |
| **chmorgan/esp-file-iterator** | 1.0.0 | 文件迭代器工具 |

### 版本兼容性说明

>[!IMPORTANT]
>**关键版本要求**
>1. **ESP-IDF版本**: 建议使用v5.5特定commit版本，以确保所有组件的兼容性
>2. **目标芯片**: 主要针对ESP32P4芯片，部分组件也支持ESP32S3
>3. **依赖关系**: 某些组件存在相互依赖关系，请确保版本匹配

>[!CAUTION]
>**更新注意**: 升级组件版本时，请检查依赖关系和兼容性，避免出现不兼容问题

### 安装指定版本组件

如需安装特定版本的组件，可以在`idf_component.yml`中指定：

```yaml
dependencies:
  espressif/esp-brookesia:
    version: "0.4.2"
  espressif/esp_video:
    version: "0.8.0~3"
    rules:
      - if: "target == esp32p4"
```

## 日志输出

- ESP32P4

```bash
I (25) boot: ESP-IDF v5.5-dirty 2nd stage bootloader
I (26) boot: compile time Sep  3 2025 16:32:17
I (26) boot: Multicore bootloader
I (27) boot: chip revision: v1.0
I (29) boot: efuse block revision: v0.3
I (33) qio_mode: Enabling default flash chip QIO
I (37) boot.esp32p4: SPI Speed      : 80MHz
I (41) boot.esp32p4: SPI Mode       : QIO
I (44) boot.esp32p4: SPI Flash Size : 16MB
I (48) boot: Enabling RNG early entropy source...
I (53) boot: Partition Table:
I (55) boot: ## Label            Usage          Type ST Offset   Length
I (62) boot:  0 nvs              WiFi data        01 02 00009000 00006000
I (68) boot:  1 phy_init         RF data          01 01 0000f000 00001000
I (75) boot:  2 factory          factory app      00 00 00010000 00900000
I (82) boot: End of partition table
I (85) esp_image: segment 0: paddr=00010020 vaddr=481a0020 size=34477ch (3426172) map
I (617) esp_image: segment 1: paddr=003547a4 vaddr=30100000 size=00068h (   104) load
I (618) esp_image: segment 2: paddr=00354814 vaddr=4ff00000 size=0b804h ( 47108) load
I (630) esp_image: segment 3: paddr=00360020 vaddr=48000020 size=1921e0h (1647072) map
I (883) esp_image: segment 4: paddr=004f2208 vaddr=4ff0b804 size=0f82ch ( 63532) load
I (896) esp_image: segment 5: paddr=00501a3c vaddr=4ff1b080 size=03940h ( 14656) load
I (901) esp_image: segment 6: paddr=00505384 vaddr=50108080 size=00020h (    32) load
I (908) boot: Loaded app from partition at offset 0x10000
I (908) boot: Disabling RNG early entropy source...
I (922) hex_psram: vendor id    : 0x0d (AP)
I (922) hex_psram: Latency      : 0x01 (Fixed)
I (922) hex_psram: DriveStr.    : 0x00 (25 Ohm)
I (923) hex_psram: dev id       : 0x03 (generation 4)
I (928) hex_psram: density      : 0x07 (256 Mbit)
I (932) hex_psram: good-die     : 0x06 (Pass)
I (936) hex_psram: SRF          : 0x02 (Slow Refresh)
I (941) hex_psram: BurstType    : 0x00 ( Wrap)
I (945) hex_psram: BurstLen     : 0x03 (2048 Byte)
I (950) hex_psram: BitMode      : 0x01 (X16 Mode)
I (954) hex_psram: Readlatency  : 0x04 (14 cycles@Fixed)
I (959) hex_psram: DriveStrength: 0x00 (1/1)
I (963) MSPI DQS: tuning success, best phase id is 0
I (1136) MSPI DQS: tuning success, best delayline id is 17
I esp_psram: Found 32MB PSRAM device
I esp_psram: Speed: 200MHz
I (1299) mmu_psram: .rodata xip on psram
I (1379) mmu_psram: .text xip on psram
I (1380) hex_psram: psram CS IO is dedicated
I (1380) cpu_start: Multicore app
I (1781) esp_psram: SPI SRAM memory test OK
I (1790) cpu_start: Pro cpu start user code
I (1790) cpu_start: cpu freq: 360000000 Hz
I (1790) app_init: Application information:
I (1791) app_init: Project name:     wtdkp4c5_s1_board
I (1795) app_init: App version:      81b17e8-dirty
I (1800) app_init: Compile time:     Sep  3 2025 16:32:14
I (1805) app_init: ELF file SHA256:  d41903034...
I (1809) app_init: ESP-IDF:          v5.5-dirty
I (1814) efuse_init: Min chip rev:     v0.1
I (1818) efuse_init: Max chip rev:     v1.99 
I (1822) efuse_init: Chip rev:         v1.0
I (1826) heap_init: Initializing. RAM available for dynamic allocation:
I (1832) heap_init: At 4FF22630 len 00018990 (98 KiB): RAM
I (1837) heap_init: At 4FF3AFC0 len 00004BF0 (18 KiB): RAM
I (1842) heap_init: At 4FF40000 len 00040000 (256 KiB): RAM
I (1848) heap_init: At 501080A0 len 00007F60 (31 KiB): RTCRAM
I (1853) heap_init: At 30100068 len 00001F98 (7 KiB): TCM
I (1858) esp_psram: Adding pool of 27712K of PSRAM memory to heap allocator
I (1865) esp_psram: Adding pool of 55K of PSRAM memory gap generated due to end address alignment of irom to the heap allocator
I (1876) esp_psram: Adding pool of 46K of PSRAM memory gap generated due to end address alignment of drom to the heap allocator
W (1888) spi_flash: GigaDevice detected but related driver is not linked, please check option `SPI_FLASH_SUPPORT_GD_CHIP`
I (1898) spi_flash: detected chip: generic
I (1902) spi_flash: flash io: qio
I (1905) host_init: ESP Hosted : Host chip_ip[18]
I (1909) H_API: ESP-Hosted starting. Hosted_Tasks: prio:23, stack: 5120 RPC_task_stack: 5120
I (1918) H_API: ** add_esp_wifi_remote_channels **
I (1922) transport: Add ESP-Hosted channel IF[1]: S[0] Tx[0x4800d11a] Rx[0x4801f152]
--- 0x4800d11a: transport_drv_sta_tx at /home/qmsd/esp_project/work_example/WTDKP4C5-S1-1V1/build/../managed_components/espressif__esp_hosted/host/drivers/transport/transport_drv.c:248
--- 0x4801f152: esp_wifi_remote_channel_rx at /home/qmsd/esp_project/work_example/WTDKP4C5-S1-1V1/build/../managed_components/espressif__esp_wifi_remote/esp_wifi_remote_net.c:19
I (1930) transport: Add ESP-Hosted channel IF[2]: S[0] Tx[0x4800d05c] Rx[0x4801f152]
--- 0x4800d05c: transport_drv_ap_tx at /home/qmsd/esp_project/work_example/WTDKP4C5-S1-1V1/build/../managed_components/espressif__esp_hosted/host/drivers/transport/transport_drv.c:278
--- 0x4801f152: esp_wifi_remote_channel_rx at /home/qmsd/esp_project/work_example/WTDKP4C5-S1-1V1/build/../managed_components/espressif__esp_wifi_remote/esp_wifi_remote_net.c:19
sdio_mempool_create free:28607220 min-free:28607220 lfb-def:28311552 lfb-8bit:28311552

I (1945) H_SDIO_DRV: sdio_data_to_rx_buf_task started
I (1949) main_task: Started on CPU0
I (1953) main_task: Calling app_main()
I (1959) LVGL: Starting LVGL task
W (1959) ledc: GPIO 26 is not usable, maybe conflict with others
I (1965) WT99P4C5_S1_BOARD: MIPI DSI PHY Powered on
I (1970) WT99P4C5_S1_BOARD: Install MIPI DSI LCD control panel
I (1975) WT99P4C5_S1_BOARD: Install EK79007 LCD control panel
I (1980) ek79007: version: 1.0.2
I (2147) WT99P4C5_S1_BOARD: Display initialized
I (2147) WT99P4C5_S1_BOARD: Display resolution 1024x600
E (2148) lcd_panel: esp_lcd_panel_swap_xy(50): swap_xy is not supported by this panel
W (2152) i2c.master: Please check pull-up resistances whether be connected properly. Otherwise unexpected behavior would happen. For more detailed information, please read docs
I (2168) GT911: I2C address initialization procedure skipped - using default GT9xx setup
I (2176) GT911: TouchPad_ID:0x39,0x31,0x31
I (2179) GT911: TouchPad_Config_Version:89
I (2183) WT99P4C5_S1_BOARD: Setting LCD backlight: 100%
I (2188) app_main: Display ESP-Brookesia phone demo
[WARN] [esp_brookesia_core.cpp:46](getDisplaySize): Display is not set, use default display
[INFO] [esp_brookesia_core.cpp:204](beginCore): Library version: 0.4.1
[WARN] [esp_brookesia_phone_manager.cpp:72](begin): No touch device is set, try to use default touch device
[WARN] [esp_brookesia_phone_manager.cpp:76](begin): Using default touch device(@0x0x484e5d30)
I (2242) EUI_Setting: Load ble_en: 0
I (2243) EUI_Setting: Load brightness: 51
I (2247) EUI_Setting: Load volume: 9
I (2250) EUI_Setting: Load wifi_en: 1
I (2253) WT99P4C5_S1_BOARD: Setting LCD backlight: 51%
I (2259) transport: Attempt connection with slave: retry[0]
I (2260) Game2048: Load score: 1536
W (2264) H_SDIO_DRV: Reset slave using GPIO[13]
I (2269) ov5647: Detected Camera sensor PID=0x5647
I (2271) os_wrapper_esp: GPIO [13] configured
I (2338) app_video: version: 0.8.0
I (2338) app_video: driver:  MIPI-CSI
I (2338) app_video: card:    MIPI-CSI
I (2338) app_video: bus:     esp32p4:MIPI-CSI
I (2341) app_video: width=1280 height=960
I (2361) app_camera_pipeline: new elements[0]:0x490a8d04, internal:1
I (2377) app_camera_pipeline: new elements[1]:0x49308d08, internal:1
I (2393) app_camera_pipeline: new elements[2]:0x49568d0c, internal:1
I (2409) app_camera_pipeline: new elements[3]:0x497c8d10, internal:1
I (2409) app_camera_pipeline: new pipeline 0x484e7ec0, elem_num:4
I (2410) app_camera_pipeline: new elements[0]:0x484e7fd0, internal:1
I (2416) app_camera_pipeline: new elements[1]:0x484e8024, internal:1
I (2422) app_camera_pipeline: new elements[2]:0x484e8078, internal:1
I (2428) app_camera_pipeline: new elements[3]:0x484e80cc, internal:1
I (2434) app_camera_pipeline: new pipeline 0x484e7f48, elem_num:4
I (2442) MEM:    Biggest /     Free /    Total
          SRAM : [240 / 283 / 413] KB
         PSRAM : [5888 / 6067 / 27813] KB
I (3482) sdio_wrapper: SDIO master: Slot 1, Data-Lines: 4-bit Freq(KHz)[40000 KHz]
I (3482) sdio_wrapper: GPIOs: CLK[18] CMD[19] D0[14] D1[15] D2[16] D3[17] Slave_Reset[13]
I (3486) sdio_wrapper: Queues: Tx[20] Rx[20] SDIO-Rx-Mode[1]
Name: 
Type: SDIO
Speed: 40.00 MHz (limit: 40.00 MHz)
Size: 0MB
CSD: ver=1, sector_size=0, capacity=0 read_bl_len=0
SCR: sd_spec=0, bus_width=0
TUPLE: DEVICE, size: 3: D9 01 FF 
TUPLE: MANFID, size: 4
  MANF: 0092, CARD: 6666
TUPLE: FUNCID, size: 2: 0C 00 
TUPLE: FUNCE, size: 4: 00 00 02 32 
TUPLE: CONFIG, size: 5: 01 01 00 02 07 
TUPLE: CFTABLE_ENTRY, size: 8
  INDX: C1, Intface: 1, Default: 1, Conf-Entry-Num: 1
  IF: 41
  FS: 30, misc: 0, mem_space: 1, irq: 1, io_space: 0, timing: 0, power: 0
  IR: 30, mask: 1,   IRQ: FF FF
  LEN: FFFF
TUPLE: END
I (3564) sdio_wrapper: Function 0 Blocksize: 512
I (3568) sdio_wrapper: Function 1 Blocksize: 512
I (3572) H_SDIO_DRV: Card init success, TRANSPORT_RX_ACTIVE
I (3577) transport: set_transport_state: 1
I (3581) transport: Waiting for esp_hosted slave to be ready
I (3645) H_SDIO_DRV: SDIO Host operating in STREAMING MODE
I (3645) H_SDIO_DRV: Open data path at slave
I (3645) H_SDIO_DRV: Starting SDIO process rx task
I (3672) H_SDIO_DRV: Received ESP_PRIV_IF type message
I (3672) transport: Received INIT event from ESP32 peripheral
I (3673) transport: EVENT: 12
I (3674) transport: Identified slave [esp32c5]
I (3678) transport: EVENT: 11
I (3681) transport: capabilities: 0xd
I (3685) transport: Features supported are:
I (3688) transport:      * WLAN
I (3691) transport:        - HCI over SDIO
I (3695) transport:        - BLE only
I (3698) transport: EVENT: 13
W (3700) transport: === ESP-Hosted Version Warning ===
Version on Host is NEWER than version on co-processor
RPC requests sent by host may encounter timeout errors
or may not be supported by co-processor
W (3718) transport: === ESP-Hosted Version Warning ===
I (3723) transport: ESP board type is : 23 

I (3727) transport: Base transport is set-up, TRANSPORT_TX_ACTIVE
I (3733) H_API: Transport active
I (3736) transport: Slave chip Id[12]
I (3740) transport: raw_tp_dir[-], flow_ctrl: low[60] high[80]
I (3745) transport: transport_delayed_init
I (3749) esp_cli: Remove any existing deep_sleep cmd in cli
I (3754) esp_cli: Registering command: crash
I (3758) esp_cli: Registering command: reboot
I (3762) esp_cli: Registering command: mem-dump
I (3767) esp_cli: Registering command: task-dump
I (3771) esp_cli: Registering command: cpu-dump
I (3775) esp_cli: Registering command: heap-trace
I (3780) esp_cli: Registering command: sock-dump
I (3784) esp_cli: Registering command: host-power-save
I (3789) hci_stub_drv: Host BT Support: Disabled
I (3793) H_SDIO_DRV: Received INIT event
I (3797) H_SDIO_DRV: Event type: 0x22
I (3800) H_SDIO_DRV: Write thread started
I (4356) EUI_Setting: wifi_init done
I (4360) RPC_WRAP: ESP Event: wifi station started
I (4371) RPC_WRAP: ESP Event: wifi station started
I (4509) RPC_WRAP: sta mac address is [d0:cf:13:e0:f5:ec]
I (7450) MEM:    Biggest /     Free /    Total
          SRAM : [240 / 280 / 413] KB
         PSRAM : [5888 / 6067 / 27813] KB
I (11519) RPC_WRAP: ESP Event: Station mode: Connected
I (11566) RPC_WRAP: sta mac address is [d0:cf:13:e0:f5:ec]
I (11566) esp_wifi_remote: esp_wifi_internal_reg_rxcb: sta: 0x481694f2
--- 0x481694f2: wifi_sta_receive at /home/qmsd/esp/esp5.5/esp-idf/components/esp_wifi/src/wifi_netif.c:39
I (11567) EUI_Setting: Wi-Fi connection requested: SSID=SET password=SET
I (12441) sntp: Time is not set yet. Connecting to WiFi and getting time over NTP.
I (12441) sntp: Initializing SNTP
I (12441) sntp: Waiting for system time to be set... (1/10)
I (12450) MEM:    Biggest /     Free /    Total
          SRAM : [232 / 278 / 413] KB
         PSRAM : [5888 / 6067 / 27813] KB
```

---
