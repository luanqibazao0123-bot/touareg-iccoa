# Touareg ICCOA CarLink

[![Release](https://img.shields.io/badge/release-v2.0.17-blue.svg)](https://github.com/luanqibazao0123-bot/touareg-iccoa/releases)
[![Platform](https://img.shields.io/badge/target-QNX%206.6%20ARMv7%20(MH2p)-0078D4.svg)](#系统架构)
[![Java Bridge](https://img.shields.io/badge/OSGi%20Bridge-Java%201.4%20(IBM%20J9)-orange.svg)](#源码编译与测试)
[![License](https://img.shields.io/badge/license-GPL--2.0-green.svg)](LICENSE)

**大众途锐 CR7（MH2p / QNX 6.6）原厂车机原生有线 + 无线双模 ICCOA CarLink 互联方案** — 无需外接 CarLink/CarPlay 互联盒子，通过车机原厂 USB 接口连接支持 ICCOA CarLink 协议的安卓手机（有线 USB AOA 直连，或经 **Realtek RTL8761B 蓝牙棒 BLE 敲门 + 车机 5GHz Wi-Fi** 无线投屏），在 15 英寸原厂中控屏上实现 **60fps/30fps 硬件解码投屏、多点触控、方向盘按键联动、48kHz 立体声与全双工通话**，并完整保留原厂 Apple CarPlay。

> **独立纯净版**：本项目仅包含 **ICCOA CarLink 原生守护进程（`touareg_iccoacd`）与 OSGi 桥接插件（`VWICCOABridge.jar`）**，内置本地 DSI 音频焦点服务（`127.0.0.1:6035`），开箱即用，不依赖任何第三方车机扩展插件。

---

## 实车演示视频

<!-- VIDEO_DEMO_PLACEHOLDER_START -->
<div align="center">
  <a href="docs/media/touareg_iccoa_demo_oppo_720p.mp4" title="点击观看 / 下载最新实车演示视频（OPPO ColorOS 12.1 有线连接，720p MP4）">
    <img src="docs/media/demo_oppo_preview.jpg" alt="大众途锐 CR7 原厂中控屏与液晶仪表 ICCOA CarLink 最新实车演示（OPPO ColorOS 12.1 / Android 12 有线连接、中控+仪表双屏地图、触控操作）" width="88%">
  </a>
  <br>
  <sub>
    <b>最新实车演示（OPPO）</b>：OPPO（ColorOS V12.1 / Android 12，骁龙 765G，8GB 运存）有线连接途锐 MH2p 车机，15 英寸中控屏 ICCOA CarLink（地图导航 + 音乐）+ 液晶仪表同步显示地图与触控操作演示<br>
    ▶ <a href="docs/media/touareg_iccoa_demo_oppo_720p.mp4"><b>点击播放 / 下载最新实车演示视频（720p MP4，约 6.9 MB，58 秒）</b></a>
  </sub>
</div>

<br>

<div align="center">
  <a href="https://github.com/luanqibazao0123-bot/touareg-iccoa/releases/download/v1.9.2/touareg_iccoa_demo_720p.mp4" title="点击观看 / 下载带原车音频的 720p 完整实车演示视频（MP4）">
    <img src="docs/media/demo_preview.gif" alt="大众途锐 CR7 原厂中控屏 ICCOA CarLink 实车演示（网易云音乐 + 高德地图路线规划 + 原生触控）" width="88%">
  </a>
  <br>
  <sub>
    实车演示：15 英寸原厂中控屏原生有线 ICCOA CarLink（网易云音乐播放、高德地图路线规划、多点触控与桌面切换）<br>
    ▶ <a href="https://github.com/luanqibazao0123-bot/touareg-iccoa/releases/download/v1.9.2/touareg_iccoa_demo_720p.mp4"><b>点击播放 / 下载 720p 完整有声演示视频（MP4，2.9 MB）</b></a> · <a href="docs/media/touareg_iccoa_demo_720p.mp4">仓库原文件</a><br>
    <i>注：画面中个人地址已做模糊脱敏处理；本仓库主包默认为纯净中控屏方案，视频中的液晶仪表副屏联动画面已作为<b>可选扩展模块（<a href="optional/cluster/README.md">optional/cluster/</a> · <code>touareg_cluster_v1.8.tar</code>）</b>正式开源，可按需加装。</i>
  </sub>
</div>
<!-- VIDEO_DEMO_PLACEHOLDER_END -->

---

## 核心特性

- **零外接盒子、纯原生运行**：基于 QNX 6.6 ARMv7-A softfp 原生 C11 守护进程 + IBM J9 (`-jcl:foun11` / Java 1.4) OSGi 桥接模块运行在车机本地，不占用额外中控空间，零蓝牙转接延迟。
- **Tegra K1 硬件解码 + 原生视口融合**：
  - 完整实现 USB AOA 2.0 多路复用、ICCOA AUTH（ECDH P-256 + AES-128-GCM 加密认证与快速回连）、WFD RTSP (M1–M7 + M13 IDR 帧恢复) 与 MPEG-TS 流式解复用。
  - 直连 Tegra K1 H.264 硬件解码与 QNX Screen 原生图层，支持 `1664×736@30fps` 16 像素对齐显示，内建无损 IDR 快速同步与 800ms `VIEW_RECT(0)` 防抖，杜绝花屏与切屏闪烁。
- **广谱手机品牌兼容（16 条 USB 放行规则）**：
  - 支持三星（含 Galaxy S25/S26 Ultra ICCOA v1.7 协议兼容）、小米/红米、OPPO、一加、Realme、vivo/iQOO、荣耀、魅族、中兴、联想等支持 ICCOA CarLink 的机型，并原生内置 `0x0bda:0x8771` 蓝牙棒放行规则。
  - **绝对不触碰 Apple `0x05AC`**，原厂有线/无线 CarPlay 自动检测与 0ms 让位，拔出 iPhone 或退出 CarPlay 后自动恢复。
- **有线 60fps + 无线双模（v2.0.17）**：
  - **有线**：原厂 USB 数据口 USB AOA 2.0 直连，默认协商 **`1664×736@60fps`** 丝滑流畅（提供 `/tmp/iccoa_fps_30` 一键回退 30fps 热开关），内置 `120ms/220ms/450ms` 有线抗突发抖动音频缓冲与高优播放线程，彻底消除 OPPO/ColorOS 等机型音频咔哒与丢帧。
  - **无线**：内置 QNX 原生 USB-HCI 驱动，直驱 **Realtek RTL8761B（`0BDA:8771`）蓝牙棒**（开发实测设备：**奥睿科 ORICO BTA-508**）发送 BLE `0xFCFB` 广播 + GATT `UnionShare` 服务，把车机 5GHz Wi-Fi（`bcm0`）凭证交给手机，完成「蓝牙敲门 → 5GHz Wi-Fi 直连投屏」，音视频全程走车机原生硬解，零外接盒子；上车无感自动回连。
  - **共享蓝牙 Hub**（`:50441`）：单根 RTL8761B 蓝牙棒可同时服务无线 HiCar 与无线 ICCOA，互不冲突。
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
| **已验证连接方式** | 有线：原厂中控 USB 数据口（USB AOA 2.0）；无线：Realtek RTL8761B（`0BDA:8771`）蓝牙棒 + 车机 5GHz Wi-Fi（`bcm0`） |
| **支持手机品牌** | 三星（One UI CarLife+/CarLink 组件）、小米 / Redmi（CarWith）、OPPO / 一加 / Realme（Car+）、vivo / iQOO（Jovi InCar / 智能车载）、荣耀（CarLife/ICCOA）、魅族等 |
| **车友实车验证记录** | vivo X200 Pro mini（OriginOS 6，2023款途锐锐享，有线 `v2.0.12` 实测通过，Issue #2）；三星 Z Fold 8（2019款途锐 3.0T，无线 `v2.0.10` 百度地图/QQ音乐/HUD 正常，Issue #1）；OPPO Reno14 Pro 等 |
| **原厂 CarPlay 共存** | 完全共存；iPhone 有线/无线接入时自动让位，不修改 Apple `0x05AC` 配置 |
| **开机自启** | 支持通过 ModKit Persist Hook（`/mnt/ota/modkit/Mods/VW_ICCOA_CarLink/Persist/install.sh`）以 `root` 自动拉起并守护 |

---

## 快速安装（车机端）

本项目在 **[Releases 页面](https://github.com/luanqibazao0123-bot/touareg-iccoa/releases/tag/v2.0.17)** 同时提供 **单 U 盘免拆直刷包（推荐，纯原厂车插 1 次盘即可一次刷完）** 与 **SSH 手动安装包** 两种方式，均与原厂有线/无线 CarPlay 以及 `a78c7/touareg-cn-carplay-mods` 100% 独立共存（历史版本归档见下方「[历史版本与演进](#历史版本与演进)」）：

### 方式一（推荐 · 纯原厂车也可直接刷）：单 U 盘免拆直刷

下载 **[`touareg_iccoa_usb_v2.0.17.zip`](https://github.com/luanqibazao0123-bot/touareg-iccoa/releases/download/v2.0.17/touareg_iccoa_usb_v2.0.17.zip)**（已内置上游开源 `LawPaul/MH2p_SD_ModKit` 引导框架 + ICCOA v2.0.17 **有线 60fps + 无线双模**单步直装程序、`root` 开机自启守护、U 盘自助导日志与可选仪表模块，无需先装任何其他项目，也无需 SSH）：

1. **准备 U 盘**：容量 **≤ 32 GB**、格式为 **FAT32** 的普通 U 盘（勿用 exFAT / NTFS）；
2. **解压到 U 盘根目录**：把压缩包内所有文件直接解压到 U 盘**第一层**，确保根目录直接可见 `Data/`、`Meta/`、`Mods/`、`未选模块/`、`Logs/`（不要多套一层文件夹；macOS 用户请删除自动生成的 `._*` 与 `.DS_Store`）；
   - **可选加装液晶仪表投屏**：与 [a78c7/touareg-cn-carplay-mods](https://github.com/a78c7/touareg-cn-carplay-mods) 一致的勾选方式——将 U 盘 **`未选模块/VW_ICCOA_Cluster/`** 文件夹整体拖入 **`Mods/`** 目录后再插车刷盘，即可一次同步装好仪表投屏（需车机已安装 `VW_HUD_3_CarPlayCluster` 基座）；不拖入则默认装纯净中控版。
3. **上车插盘自动安装（全程只需插 1 次 U 盘、一次刷成功）**：安全弹出 U 盘 → **发动车辆** → 插入**前排中控下方或扶手箱的数据 USB 口**（后排仅充电口不可用，勿接拓展坞）。等待约 10 秒车机自动进入刷机界面并重启安装（全程约 1–2 分钟，期间勿拔盘或熄火；单步一次写完 16 条 USB 规则与有线 60fps + 无线双模程序，**无需反复插拔**）；
4. **拔盘生效**：提示更新完成 / 移除介质后拔出 U 盘即可使用（勿把刷机 U 盘长期插在车上；刷机日志自动记录在 U 盘 `Logs/VW_ICCOA_CarLink.log`）。

> **无线与手机贴士**：无线双模需在车机空闲 USB 口插入 **Realtek RTL8761B（`0BDA:8771`）芯片的蓝牙棒**。**本项目开发与实车验证所用设备为「奥睿科 ORICO BTA-508」（RTL8761B 芯片、蓝牙 5.0），优先推荐同款**；同为 RTL8761B 芯片的绿联 CM390、TP-Link UB500 等棒子也可用（详见下方「无线适配」表格）。有线模式无需蓝牙棒，插线即用。无线 Wi-Fi 连接密码默认 **`123456`**。OPPO / ColorOS 手机如在点击车机屏幕时手机端发出触控提示音，请在手机「设置 → 声音与振动 → 触感与提示音」中关闭「触摸提示音」。

> **单 U 盘一键无损卸载（恢复原厂）**：下载 **[`touareg_iccoa_uninstall_usb_v2.0.17.zip`](https://github.com/luanqibazao0123-bot/touareg-iccoa/releases/download/v2.0.17/touareg_iccoa_uninstall_usb_v2.0.17.zip)** 解压到 FAT32 U 盘插车刷一次即可恢复原厂配置（或在安装盘 `Mods/VW_ICCOA_CarLink/` 内新建一个空文件 `uninstall.txt` 重刷一次；若需连配对密钥一起清除，再新建空文件 `purge_keys.txt`）。

### 方式二（已有 SSH / Root Shell 的车友）：终端 `.tar` 安装或升级

若车机已安装 `touareg-cn-carplay-mods`（自带按需无线 SSH `:2012`）或 `MH2p_SD_ModKit`，可直接下载 **`touareg_iccoa_v2.0.17.tar`** 拷至 U 盘或通过 SCP 传至 `/tmp/` 后执行：

```sh
cd /tmp
tar -xf /media/sd1/touareg_iccoa_v2.0.17.tar
sh /tmp/touareg_iccoa_v2.0/install_v20_wireless.sh
```

> **有线老版本 SSH 增量升级**：`install_v20_wireless.sh` 会从有线 v1.9.x / v2.0.x 幂等升级到双模版（自动追加 `0x0bda:0x8771` 蓝牙棒规则，100% 保留 `##` 注释与 Apple `0x05ac`）。

安装脚本会自动完成：
1. 首次备份原厂 `smartphone_integrator.json` 与 `bundles.properties` 至 `/mnt/persist_new/backup/`（永不覆盖原始备份）；
2. 保留大众原厂 `##` 注释并幂等写入 16 条 USB 放行规则（15 条手机品牌 + `0x0bda:0x8771` 蓝牙棒，绝不触碰 Apple `0x05AC`）；
3. 分配独立不冲突的 OSGi 槽位（`>= 111`）并部署 `VWICCOABridge.jar` 与 `touareg_iccoacd`；
4. 安装 `/mnt/ota/modkit/Mods/VW_ICCOA_CarLink/Persist/install.sh` 以 `root` 权限开机自启守护，校验全部尺寸无误后安全重启生效。

### 诊断、免重启急救与终端卸载

```sh
# 查看完整运行状态、进程、USB、OSGi 与最近日志
sh /mnt/app/eso/bin/apps/touareg_iccoa/status_iccoa.sh

# 一键无损卸载并恢复原厂配置（默认保留配对密钥，加 --purge-keys 一并清除）
sh /mnt/app/eso/bin/apps/touareg_iccoa/uninstall_iccoa.sh
```

更多细节、运行时热开关与 `:6035` 音频自愈接口说明请查阅 **[docs/INSTALL_GUIDE.md](docs/INSTALL_GUIDE.md)**。

### 遇到问题？先导出日志发给我，我来帮你看

连接闪退、认证失败这类问题，光描述很难定位，日志里有完整记录。导出不用拆车、不用电脑、不用重启车机：

1. 找一个空的 FAT32 U 盘（**不要用刷机盘**，插刷机盘会重新刷机），在根目录新建一个空文件夹，名字 `iccoa_logs`（全小写，里面不用放任何文件，它是触发导出的标记）。
2. 先插线连手机，把问题复现一次（比如等它闪退、提示认证未通过）。
3. 不要熄火、不要重启车机，把导出 U 盘插到前排另一个数据 USB 口，等十几秒拔下。待机状态也能导出，但导的是已有日志，所以必须先复现再导出。
4. `iccoa_logs` 文件夹里会生成 `iccoa_debug.log` 等文件，把整个文件夹打包发到 [Issue](https://github.com/luanqibazao0123-bot/touareg-iccoa/issues)，并附上手机型号、系统版本、有线还是无线。

只传这个文件夹里的文件，不要上传原厂备份文件（里面有车辆信息）。详细说明见 **[docs/log-export.md](docs/log-export.md)**。

---

## 可选模块：液晶仪表投屏引擎（Display 4 Cluster v1.8.1）

主程序 `touareg_iccoacd` 已内置无锁仪表共享内存发流通道（`iccoa_cluster_shm`，默认 `cluster_map.conf` 中 `enabled=0`），**不装仪表模块时可作为独立纯净中控版运行**。

若希望将 ICCOA CarLink（及华为 HiCar）的导航/音乐/桌面画面同步投射到途锐 **12.3 英寸液晶仪表（Display 4）**，可按需加装本仓库提供的可选模块 **[`optional/cluster/`](optional/cluster/README.md)**（支持 **U 盘 `未选模块/VW_ICCOA_Cluster/` 拖入 `Mods/` 勾选安装**，或 SSH 手动安装 `touareg_cluster_v1.8.tar`）：

<div align="center">
  <img src="docs/media/cluster_modes_preview.png" alt="大众途锐 CR7 液晶仪表投屏双模式效果示意图：模式 1 原车双表盘居中（默认）与 模式 2 全屏拉伸模式" width="92%">
  <br>
  <sub>双模式实效示意图：默认开启<b>原车双表盘居中</b>（去 Dock · 轻微拉伸 · 左右保留原车数字双表盘），仅在投屏待机桌面按方向盘 <b>▲ / ▼</b> 键即可一键切换至<b>全屏拉伸模式</b>并自动记忆。</sub>
</div>

- **前置要求**：车机已安装上游开源项目 [a78c7/touareg-cn-carplay-mods](https://github.com/a78c7/touareg-cn-carplay-mods) 的 **`VW_HUD_3_CarPlayCluster`** 仪表基座，以及本仓库 ICCOA 主程序。
- **双模式免重装一键切换（v1.8.1）**：
  - **模式 1 · 原车双表盘居中（`oem_dial`，默认）**：自动裁掉左侧手机 Dock 栏，左右各完整保留 `400px` 原车数字双表盘与顶部 `84px` 状态栏，投影居中显示在 `1120×555` 视窗内并采用轻微拉伸（比例限幅 `≤ 1.15`，近 1:1 零畸变），两侧纯黑透底绝不遮挡原车表盘；
  - **模式 2 · 全屏拉伸模式（`stretch_fill`）**：自动裁掉左侧 Dock 栏，按途锐 FPK 可视区 `(0, 84) 1920×555` 全宽沉浸铺满；保留桌面/应用双态智能渲染（待机桌面 1:1 居中 + 光学毛玻璃防图标拉扁，打开 App 后 `300ms` 缓动全宽铺满）；
  - **桌面专属防误触按键 + 自动记忆**：**仅在投屏待机桌面**按方向盘 **`▲` 或 `▼`** 键即可即时切换「原车双表盘居中 ↔ 全屏拉伸」，顶部弹出 2 秒中文提示条并持久化写入 `/mnt/persist_new/vw_iccoa/cluster_layout.state`（熄火重启自动恢复）；进入导航/音乐等 App 后按键完全忽略，杜绝行车切歌误触。
- **安装方式（二选一）**：
  - **单 U 盘勾选安装（免 SSH）**：解压 `touareg_iccoa_usb_v2.0.17.zip` 后，将 U 盘 `未选模块/VW_ICCOA_Cluster/` 拖入 `Mods/` 目录直接插车刷盘即可；在 `Mods/VW_ICCOA_Cluster/` 内新建空文件 `rollback.txt` 重刷即可 U 盘一键回滚；
  - **与 `v25.4.3` 仪表改装包共存说明**：仪表投屏模块默认不安装（放在 `未选模块/` 内），需手动拖入 `Mods/` 再刷盘一次才会启用；与 `v25.4.3` 共存时，原有「双击 OK 进仪表内容」逻辑保持不变，`▲ / ▼` 双模式切换仅在 ICCOA 投屏待机桌面生效（如实测遇到上下键冲突，请用 `iccoa_logs` 导出日志反馈至 Issue #1）；
  - **SSH 终端手动安装**：

```sh
# 车机 SSH 终端安装可选仪表投屏模块 v1.8.1（详尽参数与热调试指南见 optional/cluster/README.md）
cd /tmp
tar -xf /media/sd1/touareg_cluster_v1.8.tar
sh /tmp/touareg_cluster_v1.8/install_cluster_v18.sh

# 一键无损回滚至安装前状态
sh /mnt/persist_new/backup/cluster_pre_v18/rollback_cluster_v18.sh
```

---

## 无线方案与蓝牙接收器选型指南

> **为什么途锐原车不能纯软件开无线 ICCOA？** 实测原厂固件 `connectivity.json` 关闭了原生 BLE（`"leSupported": false`），而 ICCOA 无线发现强制要求车机发 BLE `0xFCFB` 广播并下发车机 5GHz Wi-Fi 凭证。好在车机原厂自带 5GHz 热点（`bcm0`），只需要补一块极简 BLE 敲门硬件即可。

根据需求有 **3 条无线方案** 可选（完整芯片对比、验货步骤与避坑清单见 **[docs/WIRELESS_GUIDE.md](docs/WIRELESS_GUIDE.md)**）：

| 方案 | 当前状态 | 参考硬件与型号 | 价格 | 说明与避坑 |
| :--- | :---: | :--- | :---: | :--- |
| **A. 成品「CarPlay 转无线 CarLink」盒子** | **现在立刻可用** | 车连易、君用等明确支持 **CarPlay 转无线 ICCOA CarLink** 的品牌型号 | 150–350 元 | 插上即用、免折腾；⚠️ **勿买几十元仅支持有线 CarLife / Android Auto 的便宜棒**（协议不互通）；会占用原厂 CarPlay 通道。 |
| **B. 现代 USB 蓝牙 5.0 / 5.3 接收器成品**（小棒免刷固件） | **✅ `v2.0.8` 已原生支持无线** | 首选 **Realtek `RTL8761B` / `RTL8761BU` / `RTL8761BW`**（硬件 ID `VID_0BDA`）：<br>• **奥睿科 BTA-508**（蓝牙 5.0，`RTL8761B`）—— ✅ **开发/实车验证同款，最优先推荐**<br>• **绿联 CM390**（蓝牙 5.0，`RTL8761B`）<br>• **TP-Link UB500 / UB5A**（蓝牙 5.0，`RTL8761B`）<br>• **华硕 USB-BT500**（蓝牙 5.0，`RTL8761BU`）<br>• **绿联 CM591** / **TP-Link UB500 Plus**（蓝牙 5.3，选购时确认 Realtek `VID_0BDA` 批次） | 20–35 元 | **替代已停产高仿泛滥的老旧蓝牙 4.0（`CSR8510`）**；开源固件成熟，小棒买来免刷机直插车机空闲 USB 口，`v2.0.8` 起由车机驱动发 BLE 敲门并复用原车 5GHz Wi-Fi 硬解。<br>⚠️ 避坑 5–15 元无牌杂牌棒及非标私有 5.4 芯片（如炬芯 `ATS2851` / `BR8651`）。 |
| **C. 带壳 ESP32-S3 / ESP32-C3 迷你 USB-A 直插棒** | 可选备选（需烧录一次 BLE 敲门固件） | `ESP32-S3 USB Dongle 带外壳`、`LilyGO T-Dongle-S3`、`ESP32-C3 迷你 USB-A 带壳直插`（原生 USB 或 CP2102，避开 CH340） | 15–35 元 | 乐鑫原厂芯片零假货，自带商用级 BLE 5.0（NimBLE）协议栈；电脑 10 秒刷入一次 BLE 敲门固件后永久插车机空闲 USB 口即可。 |

### 蓝牙接收器验货与车载使用方法（简版，详见 [docs/WIRELESS_GUIDE.md](docs/WIRELESS_GUIDE.md)）
1. **电脑 10 秒验芯片**：买到蓝牙棒后先插 Windows 电脑 → 「设备管理器」→「蓝牙」→ 右键设备「属性 → 详细信息 → 硬件 Id」，确认包含 **`VID_0BDA`**（正版 Realtek `RTL8761B/BU/BW` 家族，非山寨芯片）；
2. **车载插入位置**：直接插在途锐**前排中控下方或扶手箱的空闲 USB 数据口**（**不要插后排纯充电口**，不要接集线器；另一个前排 USB 口仍可正常插线充电或走有线模式）；
3. **无线配对与日常连接（`v2.0.8` 无线版）**：蓝牙小棒仅负责发 BLE 广播并交接车机 5GHz Wi-Fi，**完全不碰原车蓝牙 HFP 通话与无线 CarPlay**；手机开启蓝牙和 Wi-Fi，打开系统自带车联（三星车联 / 小米 CarWith / OPPO Car+ / vivo Jovi InCar）搜索连接即可自动切入 5GHz 直连投屏，后续上车无感自动回连。

---

## 仓库目录结构

```text
touareg-iccoa/
├── src/                  # QNX 6.6 ARMv7 C11 守护进程核心源码 (touareg_iccoacd v2.0.8)
├── java_bridge/          # IBM J9 Java 1.4 OSGi 桥接模块源码、单测与字节码审计器
├── tests/                # 7 套 C11 主机单元测试（含 BLE HCI / 无线 E2E / Wi-Fi 总线）与 S26U 端到端仿真套件
├── deploy/               # 纯 POSIX QNX 安装、卸载、诊断、ModKit 自启与单 U 盘刷机脚本
├── optional/cluster/     # 可选模块：Display 4 液晶仪表投屏引擎 v1.8 源码、单测、编译与打包脚本
├── tools/                # 主机测试编译、QNX ARMv7 交叉编译、USTAR 与单 U 盘直刷打包脚本
├── third_party/          # 精简版 mbedTLS 3.6.2 与 FAAD2 2.11 开源依赖
├── docs/                 # 安装维护指南、无线选型指南与实车演示媒体目录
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

# 打包 v2.0.8 双模纯 POSIX USTAR 发布包 dist/touareg_iccoa_v2.0.tar（含隐私与完整性门禁）
python tools/package_v20.py

# 打包纯原厂单 U 盘免拆直刷安装包与一键卸载包（需准备 LF 检出的 LawPaul/MH2p_SD_ModKit）
git clone -c core.autocrlf=false --depth 1 https://github.com/LawPaul/MH2p_SD_ModKit.git /tmp/MH2p_SD_ModKit
python tools/package_usb_modkit.py --modkit-dir /tmp/MH2p_SD_ModKit

# 打包可选液晶仪表投屏模块 dist/touareg_cluster_v1.8.tar（详见 optional/cluster/README.md）
python optional/cluster/tests/run_host_tests.py
QNX_SYSROOT=/path/to/qnx-sysroot CLUSTER_SCREEN_INC=/path/to/screen_inc python optional/cluster/build_cluster_qnx.py
python optional/cluster/package_cluster_v18.py
```

---

## 常见问题（FAQ）

1. **vivo / iQOO（OriginOS 6）有线连接 10 秒闪退、提示「认证未通过断开投屏」？**
   - 已于 `v2.0.12` 通过新增 `CERT (57249)` AES-128-GCM 加密车机证书认证通道与 `0x2D95` 专项加固根治，并在 **vivo X200 Pro mini（OriginOS 6）** 实车验证通过（Issue #2）。旧版用户无需卸载，直接覆刷 `v2.0.13` 即可。
   - **关于 vivo 语音助手控车**：属于车友新增功能建议，当前版本尚未专项实现，后续按评估规划推进。
2. **我有「车联易 ICCOA 盒子」，为什么接入后无法联动本项目原生 HUD 或感觉没有变化？**
   - 本项目原生无线方案基于 **Realtek RTL8761B（`0BDA:8771`）蓝牙棒**（推荐奥睿科 BTA-508）+ 车机原厂 5GHz Wi-Fi（`bcm0`）直驱硬解，**不使用第三方「车联易」转接盒子**；转接盒子走的是独立的 CarPlay 协议通道，不会走本项目的守护进程与原生 HUD/仪表通道。
3. **先无线连接三星车联后，再连接 iPhone CarPlay，为什么屏幕没有自动切到 CarPlay？（Issue #1 排查中）**
   - 守护进程已基于 USB `0x05AC`、`/tmp/cl_status (rx=1)`、`/tmp/carplay_active` 与桥接状态实现 CarPlay 自动让位逻辑；但先连无线 ICCOA 再连 CarPlay 未触发切换的场景仍待实车日志定位。请复现后使用 **`iccoa_logs` U 盘自助导出日志**，并在 Issue 中注明 iPhone 是**有线还是无线 CarPlay**。
4. **投屏成功了，但导航和音乐没有声音？**
   - 先按一下中控音量旋钮检查是否处于车机用户静音状态（日志中表现为 `active=8 MUTE_USER`），解除静音后再测试。
5. **12 寸液晶仪表怎么没有显示 ICCOA 投屏画面？**
   - 仪表投屏为可选模块，默认位于刷机 U 盘的 **`未选模块/VW_ICCOA_Cluster/`**，不会自动刷入。前提是车机已装 `VW_HUD_3_CarPlayCluster` 基座，将 `VW_ICCOA_Cluster` 整个文件夹拖进 `Mods/` 再插车刷一次即可。

---

## 历史版本与演进

完整变更明细请查阅 **[CHANGELOG.md](CHANGELOG.md)**；所有公开发布的历史版本与安装包均永久保留在 **[GitHub Releases](https://github.com/luanqibazao0123-bot/touareg-iccoa/releases)**，车友可按需下载或回退：

| 版本 | 发布日期 | 状态 | 核心特性与亮点 | 下载 / 标签 |
| :--- | :---: | :---: | :--- | :---: |
| **`v2.0.17`** | 2026-12-27 | **最新推荐** | **修复 vivo OriginOS 6 无线 BLE `ConTest_` 推码握手失败 & 补充百度 PNG 尺寸诊断（Issue #2）**：精确放行 vivo 手机主动推送 6 位确认码（`name=ConTest_*` + `rx_len=6` 字母数字），并把该码作为 `AUTH` 备用 `PIN_HMAC` 回退（零破坏三星/小米/OPPO 及陌生设备错误 PIN 拦截，支持 `/tmp/iccoa_strict_ble_pin` 回退）；`NotifyNavigationInfo` 追加 `png=<W>x<H>` 诊断并修正背景日志措辞 | [Release v2.0.17](https://github.com/luanqibazao0123-bot/touareg-iccoa/releases/tag/v2.0.17) |
| **`v2.0.16`** | 2026-12-27 | 历史版本 | **修复导航切到车机其它画面后导航无声 + 百度地图 HUD 箭头兜底与诊断增强（Issue #2）**：导航或 TTS/提示音播报期间切离 ICCOA 画面不再主动释放 `ent=167`（原厂收音机/媒体接管、导航结束、CarPlay 让位或熄火立即释放，支持 `/tmp/iccoa_no_bg_nav_audio` 热开关）；扩展百度常用转向词与 `title1`/`where` 安全回退（防路名误判）；`NotifyNavigationInfo` 新增 `mt/match/icon_head/raw hex` 节流诊断日志 | [Release v2.0.16](https://github.com/luanqibazao0123-bot/touareg-iccoa/releases/tag/v2.0.16) |
| **`v2.0.15`** | 2026-12-27 | 历史版本 | **根治 Mode A 有线通话回音（软件回声抑制 AES + 软限幅）**：追踪 `MPL8/167` 下行远端参考峰值（`280ms` 车厢延迟保持窗口），纯远端回声平滑压制至 `-28dB`、双讲保留 `-7dB`、安静段 `-2.5dB` + `±24000` 软限幅消除 `30000` 爆音；提供 `/tmp/iccoa_no_mic_aes` 热开关及 `aes_g/far_pk` 心跳诊断 | [Release v2.0.15](https://github.com/luanqibazao0123-bot/touareg-iccoa/releases/tag/v2.0.15) |
| **`v2.0.14`** | 2026-12-26 | 历史版本 | **修复 vivo / iQOO 通话对方听不到声音 & 空 HUD 虚假直行箭头（Issue #2）**：`:6035` 新增纯上行 `/mic/route`（`169/159/113`）+ 50s 熔断；`MIC6→MIC3→SDS_UL` 回退与纯静音自动切候选；`ch=2` 失败自动回退 `1ch` 采集并无损上混立体声；`HB` 追加 `mic_KB/mic_pk`；空引导 `NotifyNavigationInfo(nav=1)` 不再伪造直行箭头并增加未知字段/raw hex 诊断 | [Release v2.0.14](https://github.com/luanqibazao0123-bot/touareg-iccoa/releases/tag/v2.0.14) |
| **`v2.0.13`** | 2026-12-25 | 历史版本 | **文档与全量问题排查指引汇总版**（基于 `v2.0.12` 稳定内核，零逻辑变更）：补充 vivo X200 Pro mini（OriginOS 6）与三星 Z Fold 8 实车验证记录、FAQ（RTL8761B 蓝牙棒 vs 转接盒子、`MUTE_USER` 静音检查、vivo 语音控车待规划说明）、仪表模块与 `v25.4.3` 共存按键说明，以及 CarPlay 让位异常导日志指引（回应 Issue #1 / #2） | [Release v2.0.13](https://github.com/luanqibazao0123-bot/touareg-iccoa/releases/tag/v2.0.13) |
| **`v2.0.12`** | 2026-12-25 | 历史版本 | **vivo / iQOO（OriginOS 6）证书认证与全套专项加固**：新增 `CERT (57249)` AES-128-GCM 加密证书通道（根治连接 10 秒闪退“认证未通过”）、`0x2D95` 虚拟光驱放行、30 秒首次授权宽容、方向盘媒体键走 `CONTROL(12)`、UIBC 加密自适应 + `0x83` LPCM 解码，并保留 `iccoa_logs` U 盘导日志 | [Release v2.0.12](https://github.com/luanqibazao0123-bot/touareg-iccoa/releases/tag/v2.0.12) |
| **`v2.0.11`** | 2026-12-25 | 历史版本 | 新增 U 盘自助日志导出（根目录新建 `iccoa_logs` 自动采集运行日志） | [Release v2.0.11](https://github.com/luanqibazao0123-bot/touareg-iccoa/releases/tag/v2.0.11) |
| **`v2.0.10`** | 2026-12-18 | 历史版本 | **OPPO/全机型有线音频零卡顿**（120/220/450ms 抗突发缓冲 + 播放线程提优 14）+ **有线 60fps 丝滑模式**（支持 `/tmp/iccoa_fps_30` 回退）+ **仪表引擎按需送显降 CPU** + **单步一次直装** + **可选液晶仪表双模式 v1.8.1** | [Release v2.0.10](https://github.com/luanqibazao0123-bot/touareg-iccoa/releases/tag/v2.0.10) |
| **`v2.0.9`** | 2026-12-18 | 历史标签 | 单步一次直装重构 + 可选液晶仪表双模式 v1.8.1 源码与 U 盘 `未选模块/` 首个里程碑 | [Tag v2.0.9](https://github.com/luanqibazao0123-bot/touareg-iccoa/releases/tag/v2.0.9) |
| **`v2.0.8`** | 2026-12-17 | 历史版本 | 首个 **有线 + 无线双模** 正式版：原生 USB-HCI 直驱 Realtek RTL8761B 蓝牙棒（推荐奥睿科 BTA-508）BLE `0xFCFB` 敲门 + 车机 5GHz Wi-Fi 投屏 + 共享蓝牙 Hub `:50441` | [Release v2.0.8](https://github.com/luanqibazao0123-bot/touareg-iccoa/releases/tag/v2.0.8) |
| **`v1.9.2`** | 2026-12-11 | 经典有线稳定版 | 纯有线推荐回退基线：`conn=112` 全车静音死锁双层自愈 + `AHUB MS_ENT=0` 自愈 + 开机迟到蓝牙 HFP 自动让位守卫 + 单 U 盘免拆刷机 | [Release v1.9.2](https://github.com/luanqibazao0123-bot/touareg-iccoa/releases/tag/v1.9.2) |
| `v1.9.0 – v1.9.1` | 2026-12 | 早期里程碑 | 4 路独立 48kHz 软件混音总线、Mode A（`MPL8/167 + MIC6`）蓝牙全双工通话与 `:6035` 音频焦点预绑定 | [CHANGELOG](CHANGELOG.md#v191) |
| `v1.0 – v1.8` | 2026-11 – 12 | 早期里程碑 | QNX 6.6 ARMv7 原生 USB AOA 2.0 + ICCOA 协议栈、Tegra K1 H.264 硬解、15 品牌 USB 放行与原厂 CarPlay 零干扰共存 | [CHANGELOG](CHANGELOG.md#v10--v16) |

---

## 致谢

- 特别致谢 **[a78c7/touareg-cn-carplay-mods](https://github.com/a78c7/touareg-cn-carplay-mods)** 项目作者 **[a78c7](https://github.com/a78c7)**：
  - 感谢其开源的途锐 CR7（MH2p）投屏与车机互联软件及详实的底层开发文档，为本项目在 MH2p 车机平台上的研发与集成提供了宝贵的参考和启发；
  - 特别感谢其慷慨分享 **Antigravity Ultra** 额度，大力支持了本项目的代码编写、深度排障与多轮实车验证。
- 感谢开源依赖与社区基础工具链：[FAAD2 2.11](third_party/faad2/COPYING)（AAC 音频解码）、[mbedTLS 3.6.2](third_party/mbedtls/LICENSE)（ECDH / AES-GCM 加密认证）、[QuickJS](optional/cluster/src/cl_render/quickjs/LICENSE)（MIT，可选仪表模块 JS 主题引擎）以及 [LawPaul/MH2p_SD_ModKit](https://github.com/LawPaul/MH2p_SD_ModKit)。

---

## 免费开源、免责声明与许可

> **免费开源声明**：本项目完全免费开源，**严禁商用、转售、付费代刷或商业捆绑**；如您是通过花钱渠道购得本软件或安装包，请立即申请退款。

- **无原厂文件与商标声明**：本仓库不含任何原厂受版权保护的固件、二进制文件或私有密钥；本项目与大众汽车集团（Volkswagen AG）、奥迪、保时捷、宾利、兰博基尼、ICCOA 联盟、Apple、Google、三星、小米、OPPO、vivo、荣耀、高德、百度等厂商无任何官方关联（`Volkswagen`、`Touareg` 为 Volkswagen AG 注册商标；`CarPlay` 为 Apple Inc. 注册商标；`ICCOA`、`CarLink` 及各手机品牌名称为其各自权利人的注册商标）。
- **刷机风险与质保自负**：本项目按「现状（AS IS）」提供，仅供个人技术学习与车机互联研究使用。修改车机系统分区存在一定风险，操作前请确认原厂备份完好；**刷机风险、车机软硬件异常与质保影响均由使用者自负**，作者不对因安装、使用或第三方二次修改本软件造成的任何直接或间接损失承担责任。
- **驾驶安全与隐私提醒**：
  - 安装、卸载与调试仅限停车状态下进行，**行车期间严禁操作车机调试接口或非导航类界面**，车速、挡位与告警灯请始终以原车仪表为准，并严格遵守当地交通法规；
  - 反馈问题附带日志时，**严禁公开上传本车 `/mnt/persist_new/backup/` 原厂备份目录**或包含个人隐私与车辆识别信息的文件。
- **开源许可**：本项目核心源码与脚本基于 **[GNU General Public License v2.0](LICENSE)** 开源发布，内置第三方开源库 [FAAD2 2.11](third_party/faad2/COPYING)（GPL-2.0）与 [mbedTLS 3.6.2](third_party/mbedtls/LICENSE)（Apache-2.0 / GPL-2.0）；单 U 盘直刷发布包中的 `Data/` 与 `Meta/` 引导框架原样引自上游开源项目 **[LawPaul/MH2p_SD_ModKit](https://github.com/LawPaul/MH2p_SD_ModKit)**，遵循其原始 **CC BY-NC-SA 4.0（非商业）** 协议（完整协议文本随包附于 `LICENSE_MH2P_SD_MODKIT.md`）。
