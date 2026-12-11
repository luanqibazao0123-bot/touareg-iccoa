# Touareg ICCOA CarLink

[![Release](https://img.shields.io/badge/release-v1.9.2-blue.svg)](https://github.com/luanqibazao0123-bot/touareg-iccoa/releases)
[![Platform](https://img.shields.io/badge/target-QNX%206.6%20ARMv7%20(MH2p)-0078D4.svg)](#系统架构)
[![Java Bridge](https://img.shields.io/badge/OSGi%20Bridge-Java%201.4%20(IBM%20J9)-orange.svg)](#源码编译与测试)
[![License](https://img.shields.io/badge/license-GPL--2.0-green.svg)](LICENSE)

**大众途锐 CR7（MH2p / QNX 6.6）原厂车机原生有线 ICCOA CarLink 互联方案** — 无需外接 CarLink/CarPlay 互联盒子，直接通过车机原厂 USB 接口连接支持 ICCOA CarLink 协议的安卓手机，在 15 英寸原厂中控屏上实现 **60fps/30fps 硬件解码投屏、多点触控、方向盘按键联动、48kHz 立体声与全双工通话**，并完整保留原厂 Apple CarPlay。

> **独立纯净版**：本项目仅包含 **ICCOA CarLink 原生守护进程（`touareg_iccoacd`）与 OSGi 桥接插件（`VWICCOABridge.jar`）**，内置本地 DSI 音频焦点服务（`127.0.0.1:6035`），开箱即用，不依赖任何第三方车机扩展插件。

---

## 实车演示视频

<!-- VIDEO_DEMO_PLACEHOLDER_START -->
<div align="center">
  <a href="https://github.com/luanqibazao0123-bot/touareg-iccoa/releases/download/v1.9.2/touareg_iccoa_demo_720p.mp4" title="点击观看 / 下载带原车音频的 720p 完整实车演示视频（MP4）">
    <img src="docs/media/demo_preview.gif" alt="大众途锐 CR7 原厂中控屏 ICCOA CarLink 实车演示（网易云音乐 + 高德地图路线规划 + 原生触控）" width="88%">
  </a>
  <br>
  <sub>
    实车演示：15 英寸原厂中控屏原生有线 ICCOA CarLink（网易云音乐播放、高德地图路线规划、多点触控与桌面切换）<br>
    ▶ <a href="https://github.com/luanqibazao0123-bot/touareg-iccoa/releases/download/v1.9.2/touareg_iccoa_demo_720p.mp4"><b>点击播放 / 下载 720p 完整有声演示视频（MP4，2.9 MB）</b></a> · <a href="docs/media/touareg_iccoa_demo_720p.mp4">仓库原文件</a><br>
    <i>注：画面中个人地址已做模糊脱敏处理；本仓库为纯净中控屏 ICCOA CarLink 开源方案，视频中液晶仪表副屏联动画面来自个人测试环境，不含于本仓库发布包。</i>
  </sub>
</div>
<!-- VIDEO_DEMO_PLACEHOLDER_END -->

---

## 核心特性

- **零外接盒子、纯原生运行**：基于 QNX 6.6 ARMv7-A softfp 原生 C11 守护进程 + IBM J9 (`-jcl:foun11` / Java 1.4) OSGi 桥接模块运行在车机本地，不占用额外中控空间，零蓝牙转接延迟。
- **Tegra K1 硬件解码 + 原生视口融合**：
  - 完整实现 USB AOA 2.0 多路复用、ICCOA AUTH（ECDH P-256 + AES-128-GCM 加密认证与快速回连）、WFD RTSP (M1–M7 + M13 IDR 帧恢复) 与 MPEG-TS 流式解复用。
  - 直连 Tegra K1 H.264 硬件解码与 QNX Screen 原生图层，支持 `1664×736@30fps` 16 像素对齐显示，内建无损 IDR 快速同步与 800ms `VIEW_RECT(0)` 防抖，杜绝花屏与切屏闪烁。
- **广谱手机品牌兼容（15 条 USB 放行规则）**：
  - 支持三星（含 Galaxy S25/S26 Ultra ICCOA v1.7 协议兼容）、小米/红米、OPPO、一加、Realme、vivo/iQOO、荣耀、魅族、中兴、联想等支持 ICCOA CarLink 的机型。
  - **绝对不触碰 Apple `0x05AC`**，原厂有线/无线 CarPlay 自动检测与 0ms 让位，拔出 iPhone 或退出 CarPlay 后自动恢复。
- **高稳定车规级音频引擎（v1.9.2）**：
  - 内置 FAAD2 2.11 AAC 解码器 + 纯定点 4 路独立 48kHz 立体声软件混音总线（`music_bus` / `voice_bus` / `ring_bus` / `prompt_bus`），独立重采样与抗漂移水印缓冲，导航播报自动压低音乐（-12dB），来电响铃与接通零卡顿。
  - 默认 **Mode A（`MPL8/167 + MIC6`）USB 全双工通话**，内置 `DSIBluetooth` + `DSIPhoneManager` 双服务会话期 HFP 暂离与拔线/CarPlay 100% 自动恢复（含**开机蓝牙迟到自动让位守卫**，防止蓝牙晚连反抢焦点）。
  - **v1.9.2 全车静音死锁自愈**：内置 `conn=112`（`CL_ANN_AMP_TTS_SDS`）卡死双层看门狗（ICCOA 前台 15 秒快愈 + 全车 45 秒兜底）与 `AHUB MS_ENT=0` 2 秒周期复查自愈，提供免重启急救接口 `GET 127.0.0.1:6035/audio/force_release?conn=112`。
  - **拍照/录屏后静音自愈看门狗**：L1（`MEDIA_PAUSE -> MEDIA_PLAY`）→ L2（优雅断连软复位）两级恢复，消除手机相机抢占音频焦点后车机无声的问题。
- **原厂交互无缝集成与安全护栏**：
  - 支持单指/双指多点触控（含 RAW2 双指缩放与 180° 防跳变追踪）、原厂方向盘切歌/接挂/语音按键联动、日夜模式与挡位/车速传感器同步。
  - 自动隐藏闲置的 MirrorLink 图标（保留 `/tmp/iccoa_show_mirrorlink` 一键还原开关）。
  - 支持 **5 连击应急撤防**、`/tmp/iccoa_stop` 软停、NOR Flash 写前校验与只读回挂、以及一键无损卸载恢复原厂配置。

---

## 系统架构

```mermaid
flowchart LR
    Phone["安卓手机 (ICCOA CarLink)\nUSB AOA 2.0"] <-->|"Bulk IN/OUT 多路复用\nAUTH / CONTROL / MEDIA / RTSP / RTP / UIBC"| USB["iccoa_usb_aoa\n(libusbdi.so.2)"]
    USB <--> Session["iccoa_session\n加密认证 / RTSP M1-M13 / 状态机"]
    Session -->|"H.264 MPEG-TS"| NvDec["iccoa_nvdec\nTegra K1 硬件解码 & QNX Screen"]
    Session -->|"WFD ADTS AAC + MEDIA PCM"| Audio["iccoa_audio\nFAAD2 + 4总线混音 + ALSA MPL8/MIC6"]
    Audio <-->|"HTTP 127.0.0.1:6035\n焦点 / 强释112 / HFP暂离"| AF6035["AudioFocusServer (:6035)\nDSIAudioManagement / DSIBluetooth"]
    Bridge["VWICCOABridge.jar\n(IBM J9 Java 1.4 OSGi)"] <-->|"UDP 127.0.0.1:50431\n触控 / 视口 / 按键 / 电源"| Vehicle["iccoa_vehicle"]
    Vehicle <--> Session
    Bridge --- AF6035
```

---

## 适配环境与支持机型

| 项目 | 说明 |
|---|---|
| **已验证车型与车机** | 2019–2023 大众途锐 CR7（MH2p / QNX 6.6，已实车验证固件 `MH2p_CN_VWG36_P2878`） |
| **已验证连接方式** | 原厂中控 USB 数据口有线连接（USB AOA 2.0） |
| **支持手机品牌** | 三星（One UI CarLife+/CarLink 组件）、小米 / Redmi（CarWith）、OPPO / 一加 / Realme（Car+）、vivo / iQOO（Jovi InCar）、荣耀（CarLife/ICCOA）、魅族等 |
| **原厂 CarPlay 共存** | 完全共存；iPhone 有线/无线接入时自动让位，不修改 Apple `0x05AC` 配置 |
| **开机自启** | 支持通过 ModKit Persist Hook（`/mnt/ota/modkit/Mods/VW_ICCOA_CarLink/Persist/install.sh`）以 `root` 自动拉起并守护 |

---

## 快速安装（车机端）

> **安装前提说明**：当前 Release 提供的 `touareg_iccoa_v1.9.2.tar` 为**车机终端（Root Shell / SSH）安装包**，依赖车机具备 `root` Shell 入口与 `/mnt/ota/modkit` 开机自启钩子（因为守护进程需要以 `root` 访问 `/dev/io-usb/io-usb`）。
> - **已刷入 [a78c7/touareg-cn-carplay-mods](https://github.com/a78c7/touareg-cn-carplay-mods)（含按需无线 SSH `:2012` 与 ModKit）或 [LawPaul/MH2p_SD_ModKit](https://github.com/LawPaul/MH2p_SD_ModKit) 的车友**：可直接通过 SSH 或车机终端按下方命令一键刷入，并与原厂/改装 CarPlay 共存。
> - **纯原厂未改车机**：请先刷入 `MH2p_SD_ModKit`（或 `touareg-cn-carplay-mods`）建立 ModKit 自启与 SSH 入口，再执行下方安装命令。

前往本仓库 **[Releases 页面](https://github.com/luanqibazao0123-bot/touareg-iccoa/releases)** 下载最新预编译安装包 `touareg_iccoa_v1.9.2.tar`，拷贝至 SD 卡或 U 盘根目录（或通过 SCP 传至 `/tmp/`，下方以 `/media/sd1` 为例）：

```sh
cd /tmp
tar -xf /media/sd1/touareg_iccoa_v1.9.2.tar
sh /tmp/touareg_iccoa_v1.9.2/install_iccoa.sh
```

安装脚本会自动完成：
1. 首次备份原厂 `smartphone_integrator.json` 与 `bundles.properties` 至 `/mnt/persist_new/backup/`（永不覆盖原始备份）；
2. 保留大众原厂 `##` 注释并幂等写入 15 条 ICCOA 品牌 USB 规则（绝不触碰 Apple `0x05AC`）；
3. 分配独立不冲突的 OSGi 槽位（`>= 111`）并部署 `VWICCOABridge.jar` 与 `touareg_iccoacd`；
4. 若检测到 ModKit 环境，自动安装 `root` 开机自启守护脚本，校验全部尺寸无误后将分区回挂只读并软重启生效。

### 诊断、免重启急救与一键卸载

```sh
# 查看完整运行状态、进程、USB、OSGi 与最近日志
sh /mnt/app/eso/bin/apps/touareg_iccoa/status_iccoa.sh

# 一键无损卸载并恢复原厂配置（默认保留配对密钥，加 --purge-keys 一并清除）
sh /mnt/app/eso/bin/apps/touareg_iccoa/uninstall_iccoa.sh
```

更多细节、运行时热开关与 `:6035` 音频自愈接口说明请查阅 **[docs/INSTALL_GUIDE.md](docs/INSTALL_GUIDE.md)**。

---

## 仓库目录结构

```text
touareg-iccoa/
├── src/                  # QNX 6.6 ARMv7 C11 守护进程核心源码 (touareg_iccoacd v1.9.2)
├── java_bridge/          # IBM J9 Java 1.4 OSGi 桥接模块源码、单测与字节码审计器
├── tests/                # 4 套 C11 主机单元测试与 S26U 端到端协议仿真套件
├── deploy/               # 纯 POSIX QNX 安装、卸载、诊断与 ModKit 自启守护脚本
├── tools/                # 主机测试编译、QNX ARMv7 交叉编译、USTAR 发布打包脚本
├── third_party/          # 精简版 mbedTLS 3.6.2 与 FAAD2 2.11 开源依赖
├── docs/                 # 安装维护指南与演示媒体资源目录
├── CHANGELOG.md          # 版本更新记录
└── LICENSE               # GNU GPL v2.0 开源协议
```

---

## 源码编译与测试

### 1. 运行全部 C11 主机单元测试（Windows / Linux，零车机依赖）

需安装 `zig` / `clang` / `gcc` 与 Python 3：

```bash
python tools/build_host_tests.py
```

覆盖范围：
- `test_crypto_pb`：CRC-16/ARC、UCar 协议头与 ACK、Protobuf3 编解码、ECDH P-256 + AES-128-GCM 认证握手；
- `test_mpegts_audio`：MPEG-TS 解复用、FAAD2 2.11 实解、4 总线混音、焦点状态机、`conn=112` 与 `ms_ent=0` 自愈、蓝牙迟到 HFP 恢复；
- `test_e2e_s26u`：完整内存 USB AOA 管道 E2E 仿真（含 CarPlay 仲裁、WFD RTSP、静音看门狗）；
- `test_cluster_shm`：无锁共享内存协议边界与防抖测试。

### 2. 编译与测试 Java 1.4 OSGi 桥接（`VWICCOABridge.jar`）

需设置 `JDK8_HOME`（可选 `ECJ_JAR` 指定 Eclipse ECJ 编译器以严格校验 `-source 1.4 -target 1.4`）：

```bash
python java_bridge/build_bridge.py
```

脚本会自动运行 `IccoaBridgeTest`（427 项断言）并执行 `verify_bytecode.py`，确保 JAR 内 **100% `.class` 文件 `major <= 48`** 且零 Java 5+ API 引用。

### 3. 交叉编译 QNX 6.6 ARMv7 守护进程与打包发布

需配置 LLVM Clang/LLD 及 QNX 6.6 ARMv7 sysroot 路径（`QNX_SYSROOT`）：

```bash
# 编译并执行 ELF ABI / DT_HASH / 依赖库白名单审计
QNX_SYSROOT=/path/to/qnx-sysroot python tools/build_qnx.py

# 打包纯 POSIX USTAR 发布包 dist/touareg_iccoa_v1.9.2.tar（含隐私与完整性门禁）
python tools/package_release.py
```

---

## 致谢

- 特别致谢 **[a78c7/touareg-cn-carplay-mods](https://github.com/a78c7/touareg-cn-carplay-mods)** 项目作者 **[a78c7](https://github.com/a78c7)**：
  - 感谢其开源的途锐 CR7（MH2p）投屏与车机互联软件及详实的底层开发文档，为本项目在 MH2p 车机平台上的研发与集成提供了宝贵的参考和启发；
  - 特别感谢其慷慨分享 **Antigravity Ultra** 额度，大力支持了本项目的代码编写、深度排障与多轮实车验证。
- 感谢开源依赖与社区基础工具链：[FAAD2 2.11](third_party/faad2/COPYING)（AAC 音频解码）、[mbedTLS 3.6.2](third_party/mbedtls/LICENSE)（ECDH / AES-GCM 加密认证）以及 [LawPaul/MH2p_SD_ModKit](https://github.com/LawPaul/MH2p_SD_ModKit)。

---

## 免费开源、免责声明与许可

> **免费开源声明**：本项目完全免费开源，**严禁商用、转售、付费代刷或商业捆绑**；如您是通过花钱渠道购得本软件或安装包，请立即申请退款。

- **无原厂文件与商标声明**：本仓库不含任何原厂受版权保护的固件、二进制文件或私有密钥；本项目与大众汽车集团（Volkswagen AG）、奥迪、保时捷、宾利、兰博基尼、ICCOA 联盟、Apple、Google、三星、小米、OPPO、vivo、荣耀、高德、百度等厂商无任何官方关联（`Volkswagen`、`Touareg` 为 Volkswagen AG 注册商标；`CarPlay` 为 Apple Inc. 注册商标；`ICCOA`、`CarLink` 及各手机品牌名称为其各自权利人的注册商标）。
- **刷机风险与质保自负**：本项目按「现状（AS IS）」提供，仅供个人技术学习与车机互联研究使用。修改车机系统分区存在一定风险，操作前请确认原厂备份完好；**刷机风险、车机软硬件异常与质保影响均由使用者自负**，作者不对因安装、使用或第三方二次修改本软件造成的任何直接或间接损失承担责任。
- **驾驶安全与隐私提醒**：
  - 安装、卸载与调试仅限停车状态下进行，**行车期间严禁操作车机调试接口或非导航类界面**，车速、挡位与告警灯请始终以原车仪表为准，并严格遵守当地交通法规；
  - 反馈问题附带日志时，**严禁公开上传本车 `/mnt/persist_new/backup/` 原厂备份目录**或包含个人隐私与车辆识别信息的文件。
- **开源许可**：本项目基于 **[GNU General Public License v2.0](LICENSE)** 开源发布，内置第三方开源库 [FAAD2 2.11](third_party/faad2/COPYING)（GPL-2.0）与 [mbedTLS 3.6.2](third_party/mbedtls/LICENSE)（Apache-2.0 / GPL-2.0）。
