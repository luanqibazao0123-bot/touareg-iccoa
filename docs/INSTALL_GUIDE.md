# 大众途锐 CR7（MH2p QNX 6.6）ICCOA CarLink 安装与维护指南

本指南适用于主程序与可选仪表扩展包：
- **单 U 盘免拆直刷包（推荐，纯原厂车可直接刷）**：`touareg_iccoa_usb_v2.0.13.zip`（有线 60fps + 无线双模）或 `touareg_iccoa_usb_v1.9.2.zip`（纯有线），均配套一键无损卸载包
- **终端手动安装/升级包（适合已有 SSH 的车友）**：`touareg_iccoa_v2.0.13.tar` / `touareg_iccoa_v1.9.2.tar`
- **可选液晶仪表投屏模块（Display 4 副屏联动）**：`touareg_cluster_v1.8.tar`（详见 [optional/cluster/README.md](../optional/cluster/README.md)）

两种方式均仅包含 ICCOA CarLink 原生守护进程 `touareg_iccoacd`、OSGi 桥接 `VWICCOABridge.jar` 及安装维护脚本，零外部插件依赖。

---

## 一、安装前确认

1. 适用车机：2019–2023 大众途锐 CR7（MH2p / QNX 6.6，实车已验证 `MH2p_CN_VWG36_P2878`）。
2. 手机端：确保已开启系统自带车联组件（三星 CarLife+/CarLink、小米 CarWith、OPPO Car+、vivo Jovi InCar 等），使用支持数据传输的 USB 线连接车机原厂数据 USB 口。
3. 无线扩展与蓝牙棒选型请查阅 **[docs/WIRELESS_GUIDE.md](WIRELESS_GUIDE.md)**。

---

## 二、方式 A：单 U 盘免拆直刷（纯原厂车 / 已改装车通用）

1. 准备容量 **≤ 32 GB**、格式为 **FAT32** 的 U 盘。
2. 下载 **`touareg_iccoa_usb_v2.0.13.zip`**，直接解压到 U 盘第一层根目录（根目录直接可见 `Data/`、`Meta/`、`Mods/`、`未选模块/`、`Logs/`；macOS 用户务必清除 `._*` 与 `.DS_Store`）。
3. 发动车辆，将 U 盘插入**前排中控下方或扶手箱的数据 USB 口**（后排口仅充电不可用），等待约 10 秒车机自动进入更新界面并重启完成安装（全程约 1–2 分钟，切勿拔盘或熄火；单步一次写完有线 60fps + 无线双模）。
4. 提示移除介质后拔出 U 盘即可生效，日志自动保存在 U 盘 `Logs/VW_ICCOA_CarLink.log` 与 `Logs/_ModKit_Update.log`。
5. 如需无损恢复原厂，下载 **`touareg_iccoa_uninstall_usb_v2.0.13.zip`** 按同样步骤插车刷一次即可（或在安装盘 `Mods/VW_ICCOA_CarLink/` 内新建空文件 `uninstall.txt` 重刷一次）。

---

## 三、方式 B：车机终端一键安装 / 无损升级（适合已有 SSH）

将 `touareg_iccoa_v2.0.13.tar` 拷贝至 SD 卡或 U 盘根目录（以 `/media/sd1` 为例，按车机实际挂载路径替换）：

```sh
cd /tmp
tar -xf /media/sd1/touareg_iccoa_v2.0.13.tar
sh /tmp/touareg_iccoa_v2.0/install_v20_wireless.sh
```

> 如暂不想自动重启，可附加 `--no-reboot` 参数；安装完成后再手动软重启以加载 `VWICCOABridge.jar`：
> ```sh
> echo gem-reset > /dev/ooc/system
> ```

### 安装安全保障
- **首次原始备份**：原厂 `/mnt/system/etc/eso/production/smartphone_integrator.json` 和 `/mnt/app/eso/hmi/lsd/config/bundles.properties` 会自动备份至 `/mnt/persist_new/backup/*.orig`，重复升级绝不覆盖原始备份。
- **零破坏补丁**：使用纯 POSIX `awk` 修改，100% 保留大众原厂 `##` 注释；绝不触碰 Apple `0x05AC`，原厂有线/无线 CarPlay 零影响。
- **分区只读保护**：写前在 `/tmp` 完成完整性校验，写入后立即 `sync` 并回挂只读（`mount -ur`）。
- **ModKit 开机自启**：若检测到 `/mnt/ota/modkit/Mods`，自动写入 `/mnt/ota/modkit/Mods/VW_ICCOA_CarLink/Persist/install.sh` 以 `root` 权限开机拉起并守护。

---

## 三、日常诊断与免重启急救接口

### 1. 一键状态体检

```sh
sh /mnt/app/eso/bin/apps/touareg_iccoa/status_iccoa.sh
```

### 2. 查看核心运行日志

```sh
# 守护进程实时日志（关注 HB 行的 vact / vent / ms_ent / heal / yld / peak / urun）
tail -n 60 /tmp/iccoa_debug.log

# Java 桥接与 :6035 音频焦点服务日志
tail -n 60 /tmp/iccoa_touch_probe.log
```

### 3. 本地 `:6035` HTTP 诊断与免重启强释接口

`VWICCOABridge.jar` 在车机本地 `127.0.0.1:6035` 提供以下接口：

| 接口路径 | 用途说明 |
|---|---|
| `GET /health` | 快速健康检查（绑定状态、`active` / `ent` / `held`） |
| `GET /audio/status` | JSON 格式完整焦点状态（含当前 `activeConn` 持续毫秒数、自愈次数、迟到蓝牙守卫状态） |
| `GET /audio/stats` | 纯文本全量统计计数 |
| `GET /audio/force_release?conn=112` | **免重启急救**：白名单强释卡死的 `conn=112`（`CL_ANN_AMP_TTS_SDS`）等异常播报通道（永久禁止误触 CarPlay `162`、静音 `8`、原厂媒体 `20/21` 与 HFP） |

---

## 四、运行时热开关（即时生效，删除文件即恢复）

```sh
# 1. 禁用 conn=112 自动强释看门狗（保留手动 /audio/force_release 接口）
touch /tmp/iccoa_no_ann_heal

# 2. 仅禁用会话期蓝牙 HFP 自动暂离（含迟到蓝牙守卫）
touch /tmp/iccoa_no_session_hfp_yield

# 3. 禁用全部自动蓝牙 HFP 让出
touch /tmp/iccoa_no_hfp_yield

# 4. 禁用拍照/录屏后音频静音自愈看门狗
touch /tmp/iccoa_no_audio_watchdog

# 5. 临时恢复显示原厂 MirrorLink 图标
touch /tmp/iccoa_show_mirrorlink

# 6. 临时将有线 ICCOA 协商帧率回退为 30fps（默认 60fps）
touch /tmp/iccoa_fps_30

# 7. 临时优雅停止守护进程（不卸载）
touch /tmp/iccoa_stop
```

---

## 五、可选液晶仪表投屏模块（Display 4 Cluster v1.8.1）

若车机已安装上游 `a78c7/touareg-cn-carplay-mods` 的 `VW_HUD_3_CarPlayCluster` 仪表基座，可通过以下任一方式加装仪表投屏：

- **方式一（U 盘勾选免 SSH）**：将 `touareg_iccoa_usb_v2.0.13.zip` 解压后 U 盘根目录的 **`未选模块/VW_ICCOA_Cluster/`** 拖入 **`Mods/`** 目录，插车一次刷盘即可与主程序同步装好；在 `Mods/VW_ICCOA_Cluster/` 内新建空文件 `rollback.txt` 重刷即可 U 盘一键回滚。
- **方式二（SSH 单独安装）**：
  ```sh
  cd /tmp && tar -xf /media/sd1/touareg_cluster_v1.8.tar
  sh /tmp/touareg_cluster_v1.8/install_cluster_v18.sh
  ```
- **日常使用与 `v25.4.3` 共存**：默认开启**原车双表盘居中（`oem_dial`）**（去左侧 Dock、左右保留 `400px` 原车表盘、中央 `1120×555` 轻微拉伸居中）；**仅在投屏待机桌面**按方向盘 **`▲` 或 `▼`** 键可即时切换至**全屏拉伸模式（`stretch_fill`）**并自动记忆至 `/mnt/persist_new/vw_iccoa/cluster_layout.state`，进入导航/App 内按键锁定防误触；与 `v25.4.3` 原有的「双击 OK」逻辑互不干扰。详细调参见 [`optional/cluster/README.md`](../optional/cluster/README.md)。

---

## 六、常见问题排查与自助导日志

- **自助导出日志**：无 SSH 环境下，用另一只空 FAT32 U 盘在根目录新建空文件夹 `iccoa_logs`，复现问题后不熄火插前排另一数据口等待十几秒即可自动导出（详见 **[docs/log-export.md](log-export.md)**）。
- **先连无线 ICCOA 再连 iPhone CarPlay 未自动切换**：请复现后导出 `iccoa_logs` 并在 Issue 中注明 iPhone 是**有线还是无线 CarPlay**。
- **投屏成功但无声音**：按一下中控音量旋钮检查是否处于车机用户静音状态（`active=8 MUTE_USER`）。
- **无线方案提醒**：本项目原生无线方案使用 Realtek RTL8761B 蓝牙棒（如奥睿科 BTA-508），不使用第三方「车联易 ICCOA 盒子」。

---

## 七、一键无损卸载（恢复原厂）

```sh
# 默认卸载（保留 /mnt/persist_new/vw_iccoa 配对密钥，下次重装免重新配对）
sh /mnt/app/eso/bin/apps/touareg_iccoa/uninstall_iccoa.sh

# 彻底卸载并清除配对密钥
sh /mnt/app/eso/bin/apps/touareg_iccoa/uninstall_iccoa.sh --purge-keys
```
