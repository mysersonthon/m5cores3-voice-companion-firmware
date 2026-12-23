# M5CoreS3 Voice Companion Firmware

<p align="center">
  <img src="docs/assets/m5-v6-demo.gif" alt="M5CoreS3 V6 Vector Face Demo" width="380" />
</p>

<p align="center">
  <b>基于 <a href="https://github.com/78/xiaozhi-esp32">78/xiaozhi-esp32</a>（ESP-IDF 6.x）深度定制的 M5Stack CoreS3 拟人语音伴侣固件</b><br/>
  21 种纯矢量情绪 · 真实 PCM 音量口型同步 · 三传感器零冲突联动 · 独占会话仲裁 · 会议静默录音 · 宿主机离线单测
</p>

---

## 表情与互动展示

### 核心表情一览（待机 / 说话口型 / 眨眼 / 戴墨镜 / 思考 / 困倦）

![M5CoreS3 V6 核心表情展示](docs/assets/m5-hero-showcase.png)

### 3 套内置主题配色（支持 MCP 工具实时切换）

![M5CoreS3 V6 三套主题](docs/assets/m5-v6-themes.png)

### 全部 21 种情绪对照（左：静息 ｜ 右：说话 `RMS=0.78`）

![M5CoreS3 V6 全部 21 种情绪对照](docs/assets/m5-all-21-emotions.png)

> 以上所有图片与动图均由本仓库真实的 C++23 V6 表情引擎（`cores3_v6_face.cc`）在宿主机离线逐帧渲染导出，所见即真机效果。

---

## 核心定制亮点（相比上游 `78/xiaozhi-esp32`）

- **V6 纯矢量拟人表情引擎**：零 ESP-IDF/LVGL 依赖的 C++23 渲染引擎，热路径零动态堆分配（固定内联缓冲），支持 **21 种情绪**、**3 套配色主题**（`tinted` / `white` / `cyan`）、待机自主微动作与组合抚摸互动；已彻底移除旧版 Otto 渲染器（精简 2,456 行）。
- **真实音量驱动口型 & 帧内字幕同步**：基于 **20ms PCM RMS** 真实音量实时开合口型，配套线程安全帧内线索表（`TurnCueTable`）、底部单行循环字幕与顶部 4s 轻提示浮层。
- **三传感器零冲突联动**：
  - `FT6336` 触控：对话中单击打断、待机长按交互；
  - `LTR-553` 环境光/接近：针对 CoreS3 黑玻盖板完成 48x 增益校准与饱和判定；
  - `BMI270` 六轴姿态：竖放朝向基准校准与双击动作识别。
- **6 模式独占会话仲裁 & 协议 V2 加固**：纯 C++23 非重入 `SessionArbiter`（启动 / 配网 / 升级 / 会议录音 / 通知 / 对话）原子切换 + `PresentationStore` 唯一展示状态真源 + 协议 V2 回合同步与看门狗。
- **会议静默录音**：支持语音工具触发或待机长按静默开录，60ms Opus 帧流式上传、缓冲统计与低电量保护。
- **Wi-Fi 内外网智能分流**：按当前连接环境自动在局域网直连与公网加密通道之间切换（仓库内已全部替换为示例占位地址）。
- **供电、功耗与音频稳定性加固**：保留芯片默认低电保护基准并合理限流、会话中保持 Wi-Fi/PMIC 清醒、闲置均衡省电、双工 I2S 防卡死与启动黑匣子日志。
- **宿主机 C++23 无硬件单元测试**：无需连接真机即可在电脑上直接回归表情引擎、口型同步、会话仲裁、状态存储与网络路由。

---

## 目录导览（定制核心模块）

| 路径 | 职责 |
| :--- | :--- |
| `main/boards/m5stack/core-s3/` | V6 表情引擎、画布、显示与表情端口、三传感器联动、音频编解码与板级装配 |
| `main/session_arbiter.{h,cc}` | 6 模式独占会话仲裁器 |
| `main/display/presentation_store.{h,cc}` | 界面展示状态唯一真源 |
| `main/audio/turn_cue_table.{h,cc}` | 20ms PCM RMS 口型计算与帧内线索表 |
| `main/turn_sync_controller.{h,cc}` | 协议 V2 回合状态与同步控制 |
| `main/meeting_recorder.{h,cc}` | 会议静默录音与流式上传 |
| `main/network_route.{h,cc}` | 内外网智能路由（示例配置，使用前请替换为你的地址） |
| `scripts/publish_lan_ota.ps1` | 局域网一键 OTA 发布脚本（参数通过环境变量传入） |
| `test_host/` | 零 ESP-IDF 依赖的 C++23 宿主机单元测试与表情预览工具 |

---

## 快速上手

### 1. 固件编译（ESP-IDF 6.0.1+，推荐 `release/v6.1`）
- 修改 `main/network_route.h` 与 `main/network_route.cc` 中的占位值（`YOUR_LAN_WIFI_SSID`、`192.168.1.100`、`your-hub.example.com`）为你自己的地址。
- 私有 Wi-Fi、令牌等请放到本地未跟踪的 `sdkconfig.local.m5cores3` 中，勿提交密钥。

### 2. 宿主机无硬件单测（GCC / C++23）
```bash
g++ -std=c++23 -O2 -Imain -Imain/boards/m5stack/core-s3 \
  test_host/test_m5_v6_face.cc \
  main/boards/m5stack/core-s3/cores3_v6_face.cc \
  main/boards/m5stack/core-s3/cores3_expression_port.cc \
  main/display/presentation_store.cc \
  -o test_m5_v6_face && ./test_m5_v6_face
```

### 3. 局域网一键 OTA 发布（PowerShell 7.4+）
```powershell
$env:XIAOZHI_OTA_HOST = '<YOUR_LAN_SERVER>'
$env:XIAOZHI_OTA_USER = '<YOUR_SSH_USER>'
pwsh -NoProfile -File scripts/publish_lan_ota.ps1 -Build -BumpPatch
```

---

## 致谢与许可

- 本项目基于 **[`78/xiaozhi-esp32`](https://github.com/78/xiaozhi-esp32)** 开源固件定制开发，多板型列表与通用文档请查阅上游仓库或 [`README_zh.md`](README_zh.md)。
- 本展示仓为全新脱敏开源快照，不含任何个人账号、密钥或历史开发记录。
- 许可协议：见 [`LICENSE`](LICENSE)。
