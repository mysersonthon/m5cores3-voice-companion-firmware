# M5CoreS3 Voice Companion Firmware

<p align="center">
  <img src="docs/assets/m5-v6-demo.gif" alt="M5CoreS3 V6 Vector Face Demo" width="340" />
</p>

<p align="center">
  <b>基于 <a href="https://github.com/78/xiaozhi-esp32">78/xiaozhi-esp32</a>（ESP-IDF 6.x）深度定制的 M5Stack CoreS3 随身与桌面 AI 语音伴侣固件</b><br/>
  视觉拍照识图 · 桌面任务主动提醒 · 会议静默录音 · 三传感器物理互动 · 家居与电脑 MCP 协同 · 21 种矢量表情与真实口型 · 内外网智能分流 · 离线单测
</p>

---

## 全功能一览

### 1. 视觉识别与多模态问答
- 集成板载摄像头（`EspVideo`）与 `self.camera.take_photo` 设备端 MCP 工具。
- 支持语音触发实时拍照并交由视觉大模型识图问答（物体、文字、场景理解）。

### 2. 桌面任务提醒与跨设备生态协同
- **主动通知提醒**：支持通过中枢/MQTT 接收桌面编程助手（如 Antigravity 等长耗时任务）完成的主动提醒，进入独立通知状态（含 60s 超时与事件排序防错乱修复），屏幕与语音同步播报，轻触可确认关闭。
- **家居与电脑 MCP 协同**（搭配配套语音中枢）：可扩展读取家里**空气传感器数据**、控制**智能家居**、执行**网页搜索**（可选 Tavily / Firecrawl 工具）以及联动**电脑桌面/编程工具**。
- **设备端内置 MCP 工具**：状态查询、音量调节、屏幕亮度、主题切换、拍照识图、会议录音启动。

### 3. 会议静默录音与流式上传
- 支持**语音指令触发**（播报完成后自动静默开录）或**待机长按触屏**直接开录。
- 按 **60ms Opus 帧**流式上传至服务端，界面实时呈现录制/上传/缓冲时长、网络状态与低电量告警；停录时自动完成缓冲排水。

### 4. 三传感器物理互动与防误触
- **FT6336 触控**：对话中单击即时打断、待机长按开/停会议录音（带进度反馈）。
- **BMI270 六轴姿态**：
  - **扣面朝下静音息屏（Flip-to-Mute）**：翻转设备朝下持续确认后自动静音并息屏，翻回自动恢复；
  - **竖放基准校准与双击动作识别**；
  - **扬声器震动防误触发保护**：播音及尾音窗口内抑制震动误判。
- **LTR-553 环境光 / 接近**：针对 CoreS3 黑玻盖板完成 48x 增益与饱和判定校准。

### 5. 独占会话仲裁与协议 V2 可靠性加固
- 新增纯 C++23 非重入 **6 模式独占会话仲裁器**（`SessionArbiter`）：启动 / 配网 / 升级 / 会议录音 / 通知提醒 / 语音对话，严格保证“先退出旧模式、再进入新模式”的原子切换。
- 抽取唯一展示状态真源（`PresentationStore`），避免多任务互相覆盖屏幕。
- 支持 **协议 V2 回合同步与思考状态**、三类超时看门狗、唤醒词误上传拦截与启动黑匣子日志。

### 6. Wi-Fi 内外网智能分流与无线 OTA
- 新增 `NetworkRoute` 自动路由模块：根据当前所连 Wi-Fi 自动在**局域网直连**与**公网加密通道**间切换，并校验 WebSocket / OTA 地址与当前路由一致（仓库内已全部替换为示例占位地址）。
- 提供 `scripts/publish_lan_ota.ps1` 局域网一键构建、发布与校验脚本（所有私有地址、账号与设备标识均通过环境变量传入）。

### 7. 供电、功耗与音频稳定性加固
- 保留芯片默认 `VSYS_MIN` 低电保护基准并合理限流，防止电源波动误关机。
- 对话期间保持 Wi-Fi 与 PMIC 清醒，闲置时回落均衡省电；优化双工 I2S 与 LVGL 锁等待，减少卡顿与 RX DMA 无意义预热。

### 8. 拟人表情与真实音量口型
- 零 ESP-IDF/LVGL 依赖的 **V6 纯矢量 C++23 表情引擎**：**21 种情绪**、**3 套主题**（MCP 可实时切换）、热路径零动态堆分配、待机自主微动作与组合抚摸互动；已移除旧版 Otto 渲染器（精简 2,456 行）。
- 基于 **20ms PCM RMS** 真实音量驱动口型开合，配合帧内回合线索表（`TurnCueTable`）、底部单行循环字幕与顶部 4s 轻提示浮层。

![M5CoreS3 V6 核心表情展示](docs/assets/m5-hero-showcase.png)

<details>
<summary>展开查看：3 套配色主题 & 全部 21 种情绪对照表（左：静息 ｜ 右：说话口型）</summary>

![M5CoreS3 V6 三套主题](docs/assets/m5-v6-themes.png)

![M5CoreS3 V6 全部 21 种情绪对照](docs/assets/m5-all-21-emotions.png)

> 以上表情图与动图均由本仓库真实的 C++23 V6 引擎在宿主机离线逐帧渲染导出。

</details>

---

## 核心定制代码导览

| 路径 | 职责 |
| :--- | :--- |
| `main/boards/m5stack/core-s3/` | CoreS3 深模块：V6 表情引擎、三传感器联动（含扣面静音）、音频编解码、摄像头与板级装配 |
| `main/mcp_tools.cc` | 设备端 MCP 工具注册（状态、音量、亮度、主题、拍照识图、会议录音、可选网页检索） |
| `main/meeting_recorder.{h,cc}` | 会议静默录音与 60ms Opus 流式上传 |
| `main/session_arbiter.{h,cc}` | 6 模式独占会话仲裁器 |
| `main/display/presentation_store.{h,cc}` | 界面展示状态唯一真源 |
| `main/audio/turn_cue_table.{h,cc}` | 20ms PCM RMS 口型计算与帧内线索表 |
| `main/turn_sync_controller.{h,cc}` | 协议 V2 回合状态与同步控制 |
| `main/network_route.{h,cc}` | 内外网智能路由（示例配置，使用前请替换） |
| `scripts/publish_lan_ota.ps1` | 局域网一键 OTA 发布脚本（PowerShell 7.4+） |
| `test_host/` | 零 ESP-IDF 依赖的 C++23 宿主机单元测试集（表情、口型、仲裁、传感、路由、电源等） |

---

## 快速上手

1. **固件编译（ESP-IDF 6.0.1+，推荐 `release/v6.1`）**：将 `main/network_route.{h,cc}` 中的示例值（`YOUR_LAN_WIFI_SSID`、`192.168.1.100`、`your-hub.example.com`）替换为你的环境；私有 Wi-Fi 与密钥放入未跟踪的 `sdkconfig.local.m5cores3`。
2. **宿主机无硬件单测（GCC / C++23）**：
   ```bash
   g++ -std=c++23 -O2 -Imain -Imain/boards/m5stack/core-s3 \
     test_host/test_m5_v6_face.cc \
     main/boards/m5stack/core-s3/cores3_v6_face.cc \
     main/boards/m5stack/core-s3/cores3_expression_port.cc \
     main/display/presentation_store.cc \
     -o test_m5_v6_face && ./test_m5_v6_face
   ```
3. **局域网一键 OTA 发布（PowerShell 7.4+）**：
   ```powershell
   $env:XIAOZHI_OTA_HOST = '<YOUR_LAN_SERVER>'
   $env:XIAOZHI_OTA_USER = '<YOUR_SSH_USER>'
   pwsh -NoProfile -File scripts/publish_lan_ota.ps1 -Build -BumpPatch
   ```

---

## 致谢与许可

- 基于 **[`78/xiaozhi-esp32`](https://github.com/78/xiaozhi-esp32)** 开源固件定制开发，通用多板型说明请查阅上游仓库或 [`README_zh.md`](README_zh.md)。
- 本仓库为全新脱敏公开快照，不含任何个人账号、密钥或旧开发历史。
- 许可协议：见 [`LICENSE`](LICENSE)。
