# 更新日志 (CHANGELOG)

## v2.0.8 (2026-12-17)

### 有线 + 无线双模（RTL8761B BLE 敲门 + 5GHz Wi-Fi）

- **原生无线 ICCOA CarLink**：新增 QNX 原生 USB-HCI 驱动 `iccoa_ble_hci`，直驱 **Realtek RTL8761B（`0BDA:8771`，兼容同家族 `0xA725` / `0x877B` / `0xB85B`）蓝牙棒**，发送 BLE `0xFCFB` 广播并托管 GATT `UnionShare` 服务，将车机 5GHz Wi-Fi 凭证交接给手机，实现「蓝牙敲门 → 5GHz Wi-Fi 直连投屏」，音视频全程走车机原生硬解。
- **Wi-Fi 通道**：新增 `iccoa_wifi_ap`（复用途锐原车 SoftAP `bcm0`，`PF` 增量放行 `57209` / `15550`）与 `iccoa_chan_bus` 通道总线，无线媒体 / 触控 / 指令全程 5GHz TCP。
- **蓝牙固件内置**：`iccoa_rtl8761b_fw.h` + 生成器 `tools/gen_rtl8761b_fw.py`。
- **共享蓝牙 Hub**：内置 `:50441` 代理，单根 RTL8761B 蓝牙棒同时服务无线 HiCar 与无线 ICCOA。
- **无线部署脚本**：`deploy/install_v20_wireless.sh`（有线 v1.9.x / v2.0.x → v2.0.8 双模幂等升级，自动追加 `0x0bda:0x8771` 规则并 100% 保留 `##` 注释与 Apple `0x05ac`）+ `deploy/rollback_v20_wireless.sh`。
- **无线测试**：新增 `test_ble_hci`、`test_e2e_wireless`、`test_wifi_bus` 主机单元测试；`status_iccoa.sh` 新增 `0BDA:8771` / `bcm0` / `57209` / `15550` 双模状态诊断。
- **打包**：`tools/package_v20.py`（纯 POSIX USTAR `dist/touareg_iccoa_v2.0.tar`，含 QNX ELF ABI / LF / POSIX / 隐私门禁）。

---

## v1.9.2 (2026-12-11)

### 音频焦点自愈与蓝牙守卫增强
- **[P0] `conn=112`（`CL_ANN_AMP_TTS_SDS`）卡死全车静音双层自愈 + 免重启强释 API**：
  - `VWICCOABridge`（`:6035`）新增白名单受控接口 `GET /audio/force_release?conn=112`（兼容 `/audio/force-release?conn=112`）与 JSON 诊断接口 `GET /audio/status`，在共享 JVM 内直接释放挂起的播报通道（永久禁止强释 CarPlay `162`、用户静音 `8`、原厂媒体 `20/21` 及 HFP 通道）。
  - `touareg_iccoacd` 新增 ICCOA 前台 **15 秒** `conn=112` 阻断自愈；`:6035` 内置 **45 秒** 全车兜底看门狗（即使未插手机、使用原厂蓝牙或收音机也能自动解除静音死锁），支持 `/tmp/iccoa_no_ann_heal` 热开关。
- **[P0] 修复 `AHUB MS_ENT verify deferred` 永久挂死**：
  - `ms_ent_verify_pending` 或 `ms_ent != expected` 时改为每 **2 秒** 锁外自动复查 AHUB 交叉开关；若 `activeConn == 167` 连续 3 次测得 `ms_ent=0` 则自动原地重取 `MPL8/167`（绝不降档至 `MPL6/156` 或 `ANN8/112`）。
  - 外部娱乐源接管焦点时立即刷新 `ms_ent`，心跳日志新增 `vact=` / `vent=` / `heal=` 实时诊断字段。
- **[P1] 修复开机蓝牙迟到连上未 HFP 让位并反抢 ICCOA 音频焦点**：
  - 会话入口 `/audio/hfp_yield?mode=session` 即便首次因蓝牙尚未回连返回 `noop`，也会置位 `armed=true`；当手机蓝牙稍后迟到连上且当前非 CarPlay 活跃时，`:6035` 自动在独立后台线程立即执行 Tier 1 HFP 暂离，防止蓝牙 A2DP 踢停 `conn=167`；退出会话 / CarPlay 让位 / 熄火时 100% 调用 `/audio/hfp_restore` 解除武装并恢复原车蓝牙。
- 新增 `IccoaBridgeTest`（427 项断言）与 `test_mpegts_audio` Test 12 全覆盖单测。

---

## v1.9.1

- **[P0] 3 路独立子总线并行混音**：将覆盖总线拆分为 `voice_bus` / `ring_bus` / `prompt_bus`（与 `music_bus` 共 4 条独立 48kHz 立体声总线），彻底消除来电期间多路并发音频流时域串联切片与卡顿；通话预充提升至 60ms 并保留 20ms 防抽干缓冲垫底。
- **[P0] 蓝牙连接状态下通话无声闭环修复**：
  - `VWICCOABridge` 升级为精准双绑 `DSIBluetooth`（`ATTR_TRUSTEDDEVICES`）+ `DSIPhoneManager`（`ATTR_KNOWNDEVICES`），支持会话期 Tier 1 HFP 暂离与拔线 100% 恢复；
  - 默认通话路由全面采用实车清晰的 **Mode A（`MPL8/167 + MIC6` 全双工）**；
  - 活跃通话/响铃期间对纯 HMI 遮挡延迟释放 `ent=167` 至挂断边沿。

---

## v1.9.0

- 内置 `:6035` 启动预绑定（Prebind）消除开机等待窗口；
- 新增开机 `:6030` 400ms 快速轮询与 12 秒自动切 `:6035` 应急回退；
- 新增会话通话 HFP 自动让位与恢复框架。

---

## v1.7 – v1.8

- 扩展至 **15 条多品牌 USB 放行规则**（三星、小米/红米、OPPO/一加/Realme、vivo/iQOO、荣耀、魅族、中兴、联想）；
- 新增独立内置本地 HTTP 音频焦点服务（`127.0.0.1:6035`），摆脱对外部车机音频插件的硬依赖；
- 新增全双工通话数据驱动路由（Mode A/B/C）、`MIC6` 幂等复用与 `AHUB MS_ENT` 严格门控；
- 完善无线 CarPlay 检测与零干扰让位机制。

---

## v1.0 – v1.6

- 完成 QNX 6.6 ARMv7 原生 USB AOA 2.0 + ICCOA 协议栈（AUTH / CONTROL / MEDIA / SENSOR / RTSP / RTP / UIBC）；
- 实现 Tegra K1 H.264 硬件解码、MPEG-TS 150ms 空闲冲刷、M13 IDR 防花屏恢复、800ms `VIEW_RECT(0)` 防抖；
- 实现拍照/录屏后 L1→L2 音频静音自愈看门狗、严格配对媒体路由（移除 `ANN8/112` 自动降档）、MirrorLink 图标自动隐藏与 ModKit `root` 守护自启。
