# 可选模块：液晶仪表投屏引擎（Display 4 Cluster Engine v1.8.1）

本目录提供大众途锐 CR7（MH2p / QNX 6.6）**12.3 英寸液晶仪表（Display 4）副屏投屏渲染引擎（`clusterd` + `cl_render` v1.8.1）**的完整源码、测试与独立安装包，作为 `touareg-iccoa` 主程序的**可选扩展模块**使用。

主程序 `touareg_iccoacd` 已内置无锁共享内存发流模块（`iccoa_cluster_shm`），默认关闭（`cluster_map.conf` 中 `enabled=0`），**不安装本模块时完全不影响中控大屏投屏**；需要液晶仪表副屏联动时，可在刷机 U 盘里把 **`未选模块/VW_ICCOA_Cluster/` 拖入 `Mods/`** 一并刷入，或通过 SSH 单独加装本模块。

<div align="center">
  <img src="../../docs/media/cluster_modes_preview.png" alt="大众途锐 CR7 液晶仪表投屏双模式效果示意图：原车双表盘居中（默认）与全屏拉伸模式" width="94%">
</div>

---

## 核心特性

- **双源无缝接入**：在完整保留原版 **Apple CarPlay 仪表投屏与 v23 自定义主题皮肤**的基础上，新增 **ICCOA CarLink** 与 **华为 HiCar** 共享内存视频流消费与零闪烁切换。
- **内置双模式 · 无需安装时二选一（v1.8.1）**：
  1. **原车双表盘居中（`mode=oem_dial`，默认开启）**：自动裁掉左侧无交互手机 Dock 栏，左右各完整保留 `400px` 原车数字双表盘、顶部避开 `84px` 状态黑条与亮灰边线，投屏画面落在中央 `1120×555` 视窗内并以 `oem_max_stretch=1.15` 轻微拉伸（主流车联流几乎 1:1 零畸变），两侧纯黑透底绝不绘制毛玻璃遮挡原车仪表盘；
  2. **全屏拉伸模式（`mode=stretch_fill`）**：自动裁掉左侧 Dock 栏，按途锐 FPK 可视区 `(0, 84) 1920×555` 全宽铺满；同时保留**桌面 / 应用双态渲染**（待机图标桌面 1:1 居中 + `56px` 边缘羽化光学毛玻璃防图标拉扁，进入导航/音乐 App 后 `300ms` 缓动全宽铺满）。
- **待机桌面专属方向盘 `▲ / ▼` 一键切换 + 持久化记忆**：
  - **仅在投屏待机桌面（`is_desktop=1`）**按方向盘 **`▲` 或 `▼`** 键即可即时在「原车双表盘居中 ↔ 全屏拉伸」间切换，仪表顶部弹出 2 秒中文提示条；
  - 选择自动持久化保存到 `/mnt/persist_new/vw_iccoa/cluster_layout.state`（备用 `/mnt/persist_new/cluster_layout.state`），熄火重启自动沿用上次模式；
  - 进入高德地图/音乐/电话等任意 App 后，`▲ / ▼` 键完全忽略不触发切模式，彻底防误触；退出投屏自动还原原车主题选择状态，不干扰 CarPlay 主题切换。
- **1 秒免重启热调与一键原子回滚**：支持写入 `/tmp/iccoa_crop.conf` 或 `/tmp/hicar_crop.conf` 实时微调边距与参数；安装自动备份原引擎至 `/mnt/persist_new/backup/cluster_pre_v18/`，绝不覆盖 `dash.conf`、`cl.conf`、`themes_user/my_theme.js`、`cl_probe.so`、`*.orig` 或系统配置。

---

## 前置条件

本模块是对上游开源仪表基座的增强渲染引擎升级包，安装前需先确保车机已安装：

1. **ICCOA CarLink 主程序**（本仓库 `v2.0.10` / `v2.0.9` / `v2.0.8` / `v1.9.x`）；
2. **Display 4 仪表基座**：上游开源项目 [a78c7/touareg-cn-carplay-mods](https://github.com/a78c7/touareg-cn-carplay-mods) 中的 **`VW_HUD_3_CarPlayCluster`**（提供 `VWClusterNav*.jar` OSGi 桥接与 `clusterd` 开机自启挂钩）。

> 安装脚本会在写盘前自动检测上述仪表基座；若尚未安装基座，会安全中止（U 盘模式则安全跳过），绝不会破坏车机环境。

---

## 安装与回滚

### 方式一（推荐 · 免 SSH）：单 U 盘「未选模块」拖入即装

在 `touareg_iccoa_usb_v2.0.10.zip` 解压后的 U 盘根目录中，已自带 `未选模块/VW_ICCOA_Cluster/`（与 `touareg-cn-carplay-mods` 完全一致的勾选体验）：

1. 将 U 盘中的 **`未选模块/VW_ICCOA_Cluster/`** 文件夹整体拖入 **`Mods/`** 目录；
2. 正常插车刷盘即可自动部署并开启仪表投屏（若车机尚未安装 `VW_HUD_3_CarPlayCluster` 基座，脚本会自动安全跳过并写入 `Logs/VW_ICCOA_Cluster.log`，绝不影响主程序安装）；
3. **U 盘一键回滚**：在 `Mods/VW_ICCOA_Cluster/` 内新建空文件 `rollback.txt`，插车重刷一次即可无损还原到安装前引擎。

### 方式二（已有 SSH 终端）：单独安装 `.tar` 包

从 Releases 下载 **`touareg_cluster_v1.8.tar`** 拷至 U 盘或通过 SCP 传至 `/tmp/` 后执行：

```sh
cd /tmp
tar -xf /media/sd1/touareg_cluster_v1.8.tar
sh /tmp/touareg_cluster_v1.8/install_cluster_v18.sh
```

安装脚本会自动完成：
1. 写前校验 `FILE_SIZES`、`SHA256SUMS` 与 QNX ELF 魔数；
2. 首次备份现有 `cl_render`、`clusterd` 与 `touareg_iccoa/cluster_map.conf` 至 `/mnt/persist_new/backup/cluster_pre_v18/`（重复安装不覆盖原始备份）；
3. 原子部署 `cl_render`、`clusterd`、`iccoa_crop.conf`（保留已有用户调参）与 `hicar_crop.conf`；
4. 自动将 `/mnt/app/eso/bin/apps/touareg_iccoa/cluster_map.conf` 中的 `enabled=0` 开启为 `enabled=1`；
5. `sync` 回挂 `/mnt/app` 为只读并平滑热启 `clusterd`（无需重启车机；若希望顺便重启可附加 `--reboot`）。

### 一键无损回滚（SSH）

```sh
sh /mnt/persist_new/backup/cluster_pre_v18/rollback_cluster_v18.sh
```

---

## 实时热调试参数（1 秒生效，无需重启）

将需要修改的键值写入 `/tmp/iccoa_crop.conf`（或华为 HiCar 写 `/tmp/hicar_crop.conf`），引擎每 1 秒自动热加载：

```ini
[global]
mode=oem_dial              # oem_dial(默认原车双表盘居中) | stretch_fill(全宽拉伸) | safe_fill | safe_fit
safe_top_px=84             # 避开 FPK 顶部黑条(82px)+灰线(2px)，设 0 可铺满 1920x639
safe_left_px=400           # oem_dial 左侧原车表盘留白宽度（像素，可按需微调如 360~420）
safe_right_px=400          # oem_dial 右侧原车表盘留白宽度（像素）
oem_max_stretch=1.15       # oem_dial 最大宽高轻微拉伸限幅（1.00 为纯等比不拉伸）
stretch_max_ratio=1.80     # stretch_fill 最大宽高拉伸比限幅（0 表示不限幅）
keep_dock=0                # 0 隐藏左侧手机 Dock，1 保留 Dock
dual_state_mode=auto       # auto | always_app | always_desktop（仅 stretch_fill 生效）
```

---

## 源码编译与主机单测

```bash
# 1. 运行 C11 宿主机裁剪与双态探测单元测试（592 项断言 + 6 组 160x64 RGB565 样本）
python optional/cluster/tests/run_host_tests.py

# 2. 交叉编译 QNX 6.6 ARMv7 cl_render 与 clusterd（需设置 QNX_SYSROOT 与 CLUSTER_SCREEN_INC）
QNX_SYSROOT=/path/to/qnx-sysroot CLUSTER_SCREEN_INC=/path/to/screen_inc python optional/cluster/build_cluster_qnx.py

# 3. 打包纯 POSIX USTAR 发布包 dist/touareg_cluster_v1.8.tar（含完整沙盒安装与回滚回归测试）
python optional/cluster/package_cluster_v18.py
```

---

## 上游致谢与许可

- 本模块基于 **[a78c7/touareg-cn-carplay-mods](https://github.com/a78c7/touareg-cn-carplay-mods)** 的 `VW_HUD_3_CarPlayCluster`（v24.3.2）仪表渲染框架进行二次开发，新增 ICCOA/HiCar 共享内存消费、去 Dock 智能裁切、原车双表盘居中与桌面按键切换引擎，在此向作者 **a78c7** 致以诚挚谢意。
- 内置第三方库：[QuickJS](src/cl_render/quickjs/LICENSE)（MIT License）、`stb_image.h` / `stb_truetype.h`（MIT / Public Domain）。
