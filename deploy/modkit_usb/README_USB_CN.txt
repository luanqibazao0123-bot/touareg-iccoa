========================================================================
 大众途锐 CR7（MH2p）ICCOA CarLink v2.0.8 单 U 盘免拆直刷说明
 项目主页：https://github.com/luanqibazao0123-bot/touareg-iccoa
========================================================================

【适用车型】
- 2019–2023 款大众途锐 CR7（MH2p / 15 英寸原厂中控屏，已实车验证 P2878）。
- 仅支持大众途锐 MH2p（脚本自带 OEM 安全校验，非 VW 车机自动中止不写入）。
- 纯原厂未改车机、以及已装过 touareg-cn-carplay-mods / MH2p_SD_ModKit 的车机均可直接刷入，与原厂有线/无线 CarPlay 完全共存。

【4 步免拆直刷安装（或升级）】
1. 准备 U 盘：容量 <= 32 GB、格式为 FAT32 的普通 U 盘（不要用 exFAT / NTFS）。
2. 解压到根目录：将本压缩包内全部文件和文件夹直接解压到 U 盘第一层根目录，确保 U 盘第一层直接能看到：
     Data/
     Meta/
     Mods/
     Logs/
   （不要多套一层文件夹！macOS 用户请清理 U 盘中自动生成的 ._* 和 .DS_Store 隐藏文件。）
3. 上车插盘自动安装：
   - 安全弹出 U 盘 → 启动车辆（确保全过程不断电）→ 插入前排扶手箱或中控下方的数据 USB 口（后排仅充电口不可用，勿接拓展坞）。
   - 等待约 10 秒车机会自动进入更新界面并重启安装（全程约 2–3 分钟，期间切勿拔盘或熄火）。
   - 屏幕提示更新完成 / 移除介质后，拔出 U 盘即可生效（切勿把刷机 U 盘长期插在车上）。
4. 连接安卓手机（v2.0.8 有线 + 无线双模）：
   - 有线：使用支持数据传输的 USB 线连接车机原厂数据 USB 口，打开手机自带车联（三星 CarLife+/CarLink、小米 CarWith、OPPO Car+、vivo Jovi InCar 等），首次按手机提示授权即可投屏。
   - 无线：将 Realtek RTL8761B 芯片蓝牙棒（USB VID:PID = 0BDA:8771，如 ORICO BTA-508 或 0xA725/0x877B/0xB85B 兼容棒）插入车机 USB 口；手机蓝牙靠近车机，车机通过蓝牙低功耗 0xFCFB "敲门" 自动把手机切到车机 bcm0 5GHz Wi-Fi 完成无线上车。
   - 无线 Wi-Fi 连接密码：默认 123456（如手机提示手动输入 Wi-Fi 密码，请填 123456）。
   - 刷机日志自动保存在 U 盘 Logs/VW_ICCOA_CarLink.log 与 Logs/_ModKit_Update.log。

【一键无损卸载（恢复原厂）】
- 方法 1：直接下载 Releases 中的 touareg_iccoa_uninstall_usb_v2.0.8.zip 解压到 FAT32 U 盘根目录插车刷一次即可恢复原厂。
- 方法 2：或直接在当前 U 盘的 Mods/VW_ICCOA_CarLink/ 文件夹内新建一个名为 uninstall.txt 的空文件，再插车刷一次即可自动卸载（若希望连同手机配对密钥一起清除，可再新建一个空文件 purge_keys.txt）。

【免费开源与免责声明】
- 本软件完全免费开源，严禁商用、转售、付费代刷或商业捆绑；如花钱购得请立即退款。
- 刷机风险与质保影响由使用者自负；请勿在行车过程中操作非导航界面，车速与告警灯请以原车仪表为准。
- 底层 U 盘引导框架 Data/ 与 Meta/ 来自上游开源项目 LawPaul/MH2p_SD_ModKit（遵循 CC BY-NC-SA 4.0，详见 LICENSE_MH2P_SD_MODKIT.md）；ICCOA 核心程序与脚本遵循 GNU GPL v2.0（详见 LICENSE_GPL2.txt）。
