# P4/C5 发布与烧录流程

正式发布必须把 P4 应用、分区表、Pico 模型和 C5 slave 固件视为同一套版本，不能继续直接复用来源不明的 merged image。

## 生成发布清单

完成干净构建后运行：

```powershell
powershell -ExecutionPolicy Bypass -File tools/generate_release_manifest.ps1 `
  -BuildDir build-refactor `
  -C5BuildDir D:\path\to\esp-hosted-mcu\slave\build `
  -C5SourceDir D:\path\to\esp-hosted-mcu\slave `
  -C5Image D:\path\to\esp-hosted-mcu\slave\build\c5-merged-flash_0x0.bin
```

脚本从 `flasher_args.json` 读取实际 P4 烧录地址，计算 bootloader、partition table、app、模型和 C5 image 的 SHA-256。清单 schema 2 同时验证二进制来源：

- P4 仓库必须干净，P4 `project_description.json` 的 `project_path` 和 target 必须正确，`project_version` 必须与当前仓库的 `git describe --tags --always --dirty` 完全一致。
- C5 build 目录必须同时包含 `project_description.json` 和 `flasher_args.json`，两个 target 都必须是 `esp32c5`。
- C5 `project_description.json` 的 `project_path` 必须与 `-C5SourceDir` 指向同一目录；该 Git 工作树必须干净，build 中的 `project_version` 必须与该源码目录的 `git describe --tags --always --dirty` 完全一致。
- C5 merged image 必须位于 `-C5BuildDir` 内，不能用已复制到 `firmware/c5` 的来源不明镜像冒充当前 build 产物。

`-C5Version` 仅保留为兼容性的可选版本声明。提供时必须与已验证的 C5 build 版本完全一致；单独提供任意非空版本字符串不再构成来源证明。旧调用方式仍会生成清单，但 `release_qualified` 必须为 `false`，原因记录在 `qualification_failures`。

## 必须人工确认

- P4 与 C5 使用同一种 transport 和同一套 GPIO。
- `BOARD_RESOURCES_C5_PINOUT_CONFIRMED` 只在核对准确板卡版本和 C5 firmware 后手动启用。
- WiFi 和所有 API key 只通过 `idf.py menuconfig` 手动配置；发布脚本不读取或迁移这些值。
- 使用 `idf.py -B <build-dir> flash` 或 `flasher_args.json` 中的实际地址烧录，不手写旧地址。
- 发布前完成 8 小时 soak、100 次冷启动、50 次 WiFi 重连和 20 轮云超时测试。

仓库当前的 `firmware/p4`、`firmware/c5` 预编译文件在没有匹配源码版本和清单前，只能用于历史诊断，不能标记为正式发布物。
