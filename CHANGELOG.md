# 更新日志 (CHANGELOG)

## v2.0.17 (2026-12-27)

### 修复 vivo / iQOO（OriginOS 6）无线 BLE `ConTest_` 推码握手失败 & 百度 HUD 抓包实锤记录（回应 Issue #2）

- **[P0] 修复 vivo X200 Pro mini 无线连接反复弹出「连接失败」（`iccoa_ble_hci.h/c`、`iccoa_crypto.h/c`、`iccoa_session.h/c`、`main.c`）**：
  - **两份实车日志字节级实锤**：连续 7 次连接中，vivo 主动连上 `0BDA:8771` 蓝牙棒并发起 `UnionShare ...9101` 握手（`att_op=0x52 id='c39cd3' model='Mini' name='ConTest_<3hex>' rx_len=6`），并未弹出密码输入栏让用户输入默认 `123456`；旧版死板比对固定 `"123456"` 后拒绝下发 `...9102` 热点凭证，导致手机 15 秒后超时断开（`reason=0x13`）弹出「连接失败」。
  - **修复**：
    - 新增 `iccoa_ble_is_vivo_push_pin_flow()`，精确匹配 `id` 非空 + `model` 非空 + `name` 以 `"ConTest_"` 开头 + `pinCodeOrAuthentication` 为 6 位字母数字的 vivo 主动推码流程，放行 `...9102` 凭证下发（不打印 PIN/PSK 明文）；
    - **零破坏既有安全底线**：不修改 `iccoa_ble_verify_client_pin()` / `iccoa_ble_verify_client_pin_ex()` 契约，陌生设备发错误 PIN 仍 100% 拒绝；预留 `/tmp/iccoa_strict_ble_pin` 热开关可随时回退严格模式；
    - 新增 `iccoa_auth_session_set_alt_pin()` / `iccoa_session_set_alt_pin_override()`，仅在 `normal_conn` 首次 `AUTH` 主 PIN（`123456`）`PIN_HMAC` 不匹配时，用刚才 BLE `...9101` 收到的 6 位码做一次备用校验（60 秒有效期、断线清零）；
    - `PIN mismatch` 诊断日志追加 `id_trusted=` 字段便于核对 `peers.bin` 匹配状态。
- **[诊断] 百度地图 HUD 实车抓包结论记录 & PNG 宽高日志增强**：
  - `v2.0.16` 诊断日志实锤：269 条有效百度报文 `#5 operation` **全程只发 `'进入'`**，真正的转向箭头画在 `#2 direction_icon`（4 种 `240×240` RGBA PNG：`2414B / 2449B / 2834B / 3171B` + 1 种 `80×80` `1034B`），当前车机未做无样本图像方向识别以免误导驾驶；
  - 报文确实下发了路名 `where='东坡街'/'南环路'/'兴华东路'/'东武街'/'南关街'` 并写入 `/tmp/cluster_cp.state` 的 `slot_0_road` / `current_road`，但全包无车道线字段；
  - `NotifyNavigationInfo` 诊断日志新增 `png=<W>x<H>`，并修正后台日志文案为 `entering background & evaluating audio focus`。
- **实车验证状态**：`v2.0.16` 后台导航语音保活已在 BH4PVP 日志中证实触发（3 次 `HMI occluded during active nav/prompt -> deferring ent=167 release`）；`v2.0.17` 无线修复已通过全部主机单测、QNX 6.6 ARMv7 交叉编译与打包审计，**尚未在实车验证**。

---

## v2.0.16 (2026-12-27)

### 修复导航中切到车机其它画面导航无声 & 增强百度地图 HUD 箭头映射与诊断（回应 Issue #2）

- **[P0] 修复导航中大屏切到车机其它画面后导航无声音（`iccoa_session.c`）**：
  - **根因**：此前 `sess_sync_foreground()` 在 `VIEW_RECT(0)` 防抖 `800ms` 进入后台时，仅对「通话/来电」延迟释放 `ent=167`，未保护活跃导航或 TTS 提示音——车机在切到主页、空调、车辆设置等非媒体画面后主动调用 `iccoa_audio_focus_end()` 释放焦点并清空 `prompt_bus`，导致导航哑巴。
  - **修复**：
    - 导航活跃（`nav_active=true`）或 `TTS(6)/NOTIFICATION(5)/AI_ASSISTANT(3)` 播放期间，若无 `hard_yield`（熄火 / CarPlay / HiCar 让位）、无 `oem_override` 且未检测到原厂媒体接管（`activeEntConn` 仍是 `167` 或未知），延迟释放 `ent=167` 并保留 `prompt_bus`；
    - 一旦原厂收音机/蓝牙/USB 等媒体接管焦点（`activeEntConn > 0 && activeEntConn != own_conn`），立即释放 `ent=167` 绝不抢声；
    - 后台导航结束（`nav=0`）且无通话/播报时立即完成延迟释放；后台收到新的 `TTS(6)` `START` 且无原厂媒体接管时自动临时重取焦点；
    - 预留 `/tmp/iccoa_no_bg_nav_audio` 免重编热开关（存在即回退切画面立即释放行为）。
- **[P1] 增强百度地图 HUD 转向映射与诊断抓包（`iccoa_vehicle.h/c`、`iccoa_session.c`）**：
  - **根因**：`iccoa_hud_format_state()` 对 `distance` 非空包放行后，若 `operation` 为空、纯数字枚举码或未命中关键词，则默认返回 `mt=5 (MT_FOLLOW_ROAD)` 恒显示直行；且 `#2 direction_icon` 字节流与未命中场景未触发 raw hex 诊断。
  - **修复**：新增 `iccoa_hud_map_operation_ex()`，扩展 `向左/向右/往左/往右/偏左/偏右/回转/U形/转盘/下匝道/沿当前` 等常用表述；主 `operation` 未命中时按 `title1` → `where`（仅匹配明确转向短语，绝不对路名裸匹配单字 `左/右` 防止 `"左家桥路"` 误判）安全回退；
  - `NotifyNavigationInfo` 日志新增 `mt=` / `match=` 字段；遇到 `is_navigating=1` 且（带 `direction_icon` 或 `operation` 为空或未命中）或未知字段时，带 5s/变化节流输出 `icon_head=`（前 16B）与 `raw=`（前 96B hex），方便下一次 `iccoa_logs` 直接字节级定位百度协议。
- **测试覆盖**：`test_mpegts_audio` 新增百度转向词、`title1/where` 回退与 `"左家桥路"` 防误判测试；`test_e2e_s26u` 新增 `test_suite_v2016_bg_nav_audio_and_baidu_hud` 覆盖导航切后台保活、TTS 结束保持、原厂媒体抢占让位、导航结束释放、后台新 TTS 重取焦点。
- **未实车验证说明**：本版已通过宿主机单元测试、QNX 6.6 ARMv7 交叉编译与打包审计，**尚未在实车验证**，请配合回测并反馈 `iccoa_logs`。

---

## v2.0.15 (2026-12-27)

### 根治 Mode A 有线通话回音（新增纯定点软件回声抑制 AES + 安全软限幅，回应 Issue #2）

- **[P0] 修复 `v2.0.14` 实车反馈「对方反馈有回音，切回听筒即消失」**：
  - `v2.0.14` 实车日志证实 `MIC6 (conn=169)` 上行已彻底打通（`mic_KB=2228 KB`、`mic_pk=1255..30000`）；但途锐原厂 AHUB 硬件回声消除（HW AEC）未作用于 `MPL8/167 + MIC6/169` 路径，扬声器播放的对方人声（`peak=9388..15966`）被 `MIC6` 拾回形成回声环路且易出现 `30000` 爆音峰值；
  - 新增纯整数 Q8 定点软件回声抑制器 `iccoa_audio_apply_mic_aes()`（仅在通话期间生效，非通话语音助手保持 `1.0x` 原声）：
    - 混音端实时追踪 `call_duplex` 下行参考峰值并带 **`280ms` 车厢声学延迟与尾音保持衰减窗口**；
    - 纯远端讲话/尾音段平滑压制上行增益至 **`10/256`（约 `-28 dB`）** 切断回声环路；
    - 检测到强近端双讲（`near >= 0.65 * far + 1600 && near >= 2200`）时快速抬升至 **`115/256`（约 `-7 dB`）** 保留正常插话；
    - 远端安静段平滑恢复 **`192/256`（约 `-2.5 dB`）** 并配合 `±20000..±24000` 2:1 软限幅消除爆音；
    - 支持免重编热开关 `/tmp/iccoa_no_mic_aes`（存在即旁路回原声做 A/B 对比），`HB dev=` 心跳追加 **`aes_g=` / `far_pk=`** 实时诊断字段。
- **日志字节级实锤记录（Issue #2 其余两项均为手机端行为，非车机端 Bug）**：
  - **导航中打电话无导航声音**：日志证实通话期间（`00:13:06..00:13:45`）手机端停止下发 `NotifyAudioPlayerState type=6`（挂断后 `00:14:00` 自动恢复），车机 `prompt_bus` 通话中始终保留 `0.5x` 混音未屏蔽；需在手机高德地图设置中开启「通话中播报导航」。
  - **HUD 导航无箭头**：`v2.0.14` 诊断抓包实锤 vivo X200 Pro mini（OriginOS 6）全程仅发 1 条 4 字节空包 `08 01 50 00`（`field #1 is_navigating=1` + `field #10=0`），无任何 `op/dist/where/icon` 引导字段；保持无假箭头为预期安全行为。
- **测试覆盖**：`test_mpegts_audio` 新增 Test 14（`test_v2015_mic_aes_echo_suppressor_and_limiter`），验证纯远端回声衰减 `>= 25dB`、双讲抬升、安静恢复与 `30000 -> <=24000` 软限幅。

---

## v2.0.14 (2026-12-26)

### 修复 vivo / iQOO（OriginOS 6）有线通话对方听不到我声音 & 空引导 HUD 误显示直行箭头（Issue #2）

- **[P0] 根治有线通话上行无声（`:6035 /mic/route` + `ch=2` 单声道回退上混 + 全链路候选与静音探测）**：
  - 针对 Issue #2 新上传日志定位：`vivo X200 Pro mini (OriginOS 6)` 在通话时下发 `NotifyMicrophoneState state=1 rate=16000 ch=2`，而旧版 `VWICCOABridge (:6035)` 缺少纯上行麦克风路由激活接口，且 `iccoa_audio.c` 在 `plugin_params`/`plugin_prepare`（`voices=2`）失败时静默退出、无日志、无回退；
  - `VWICCOABridge (:6035)` 新增白名单受控纯上行端点 **`GET /mic/route?op=<start|stop>&conn=<169|159|113>`**（`169=MIC6 / 159=MIC3 / 113=SDS_UL`，仅调 `requestConnection` 绝不调 `fadeToConnection` 保护娱乐通道，内置 50s 自动防泄露熔断）；
  - `iccoa_audio.c` 实现完整麦克风回退链 **`/dev/snd/MIC6 → /dev/snd/MIC3 → /dev/snd/SDS_UL`**（支持 `/tmp/iccoa_mic_dev` 热切换），`ch=2` 被硬件拒绝时自动回退 **`1ch` 采集并无损上混为立体声（`L=R=mono`，20ms = 1280B）**，连续 50 块纯零静音自动切下一候选；
  - `MIC capture ready` 移至 `plugin_params + plugin_prepare + capture_go` 全成功后打印，新增首帧非零语音日志并在 `HB dev=` 心跳追加 **`mic_KB=` / `mic_pk=`** 实时诊断字段。
- **[P1] 根治空 `NotifyNavigationInfo(nav=1)` 在 HUD 伪造虚假直行箭头 + 增加未知字段原始 hex 诊断**：
  - 从实车日志确认，高德导航全程 8 分钟仅收到 3 条 `NotifyNavigationInfo` 且 `op/dist/where/icon` 全为空（`nav=1 op='' dist='' where='' icon=0B`）；旧版 `iccoa_hud_format_state()` 仍强行写入 `slot_count=1, slot_0_type=5 (MT_FOLLOW_ROAD)` 导致 HUD 显示错误的直行箭头且无路名距离；
  - 本版当 `is_navigating=true` 但 `operation/where/title1/title2/distance` 全为空时不再伪造假箭头；并在 `iccoa_pb_decode_notify_nav_info` 中记录未知字段掩码/计数，若遇到全空非空包或未知字段则打印前 96B raw hex 与 `t1`/`t2`，便于一次定位 vivo 智能车载是否使用了扩展引导字段。
- **测试覆盖**：`IccoaBridgeTest` 新增 `testV2014MicRouteUplink`（覆盖 403 白名单拦截、169/159 start/reuse/stop、无 `fadeTo` 验证、50s 熔断与 JSON 字段）；`test_mpegts_audio` 新增空引导 `nav=1` 不伪造 `slot_0_type` 回归断言。

---

## v2.0.13 (2026-12-25)

### 文档、排查指引与全量 Issues 汇总发布版（基于 `v2.0.12` 稳定内核，零功能逻辑变更）

- **同步版本标识与安装包**：将版本号统一推进至 `v2.0.13`，重新交叉编译打包发布全套单 U 盘直刷/卸载包与 SSH `.tar` 包；除版本宏 `ICCOA_DAEMON_VERSION` 外，守护进程与 Java 桥接核心功能逻辑与经实车验证的 `v2.0.12` 完全一致（不含未经实车日志验证的 CarPlay 让位行为改动，也不含尚未开发的 vivo 语音助手控车功能）。
- **回应 Issue #2（vivo / iQOO OriginOS 6）**：
  - 记录实车验证结果：**vivo X200 Pro mini（OriginOS 6，2023款途锐锐享）** 在 `v2.0.12` 修复 `CERT (57249)` 后已实测完全正常；
  - 在 `README.md`、`docs/INSTALL_GUIDE.md` 与 U 盘 `使用说明.txt` 补充 FAQ：明确本项目原生无线方案基于 **Realtek RTL8761B 蓝牙棒**，不使用第三方“车联易 ICCOA 盒子”；提醒投屏无声时检查车机是否处于用户静音（`active=8 MUTE_USER`）；记录“vivo 语音助手控车”为待规划需求。
- **回应 Issue #1（仪表投屏、双模式切换与 CarPlay 让位排查）**：
  - 在 `README.md`、`docs/INSTALL_GUIDE.md` 与 U 盘 `使用说明.txt` 补充 **`未选模块/VW_ICCOA_Cluster/` 与 `v25.4.3` 共存及按键说明**（默认不安装，拖入 `Mods/` 后重刷；原双击 OK 逻辑不变；`▲ / ▼` 双模式切换仅在 ICCOA 待机桌面生效）；
  - 记录 **三星 Z Fold 8**（2019款途锐 3.0T，`v2.0.10` 无线百度地图/QQ音乐/HUD 正常）实车验证；
  - 明确先连无线 ICCOA 再连 iPhone CarPlay 未自动切换场景需收集日志定位，补充 `iccoa_logs` 导日志时注明 iPhone 是**有线还是无线 CarPlay** 的指引。
- **修正过期文档链接**：将 `docs/INSTALL_GUIDE.md` 中残留的 `v1.9.2` / `v2.0.8` / `v2.0.10` 安装包名称统一更新至 `v2.0.13`，并补入 `docs/log-export.md` 自助导日志入口。

---

## v2.0.12 (2026-12-25)

### vivo / iQOO（OriginOS 6）证书认证通道与全套专项加固（修复连接 10 秒闪退“认证未通过”）

- **[P0] 新增 `CERT (57249)` 车机证书 AES-128-GCM 加密认证通道（根治 vivo / iQOO OriginOS 6 连接 10 秒断联）**：
  - 针对 vivo / iQOO OriginOS 6（实测定位如 vivo X200 Pro mini、iQOO 12 Pro）在 `AUTH (57209)` 通过后额外开启 `CERT (57249)` 通道并启动 10.000 秒 `CountDownLatch` 校验、超时即下发 `NotifyMirrorState(state=1)` 并提示「认证未通过断开投屏」的问题，正式实现 `UCarProto.CarCertificate`（`cat=6, method=1`）编解码与加密推送；
  - 内置标准 ICCOA `ucarhusdk v1.5.3` RSA-2048 签名 `CarVerificationData`（2,120 B，并将默认 `ICCOA_DEFAULT_MODEL_ID` 对齐为 `"00010001"` 匹配 `vendor_id=0001 / product_id=0001`），支持 `<persist_dir>/car_cert.b64` 免重编译热覆盖；
  - 无论 `CERT (57249)` 在 `AUTH` 之前还是之后建立，均在会话密钥就绪后立即发送加密证书；无线 `WIFI_DIRECT` 通道总线同步新增非致命 `CLI_IDX_CERT` 支持（仅在 `brand=vivo` 时按需探测连接，对三星/OPPO/小米无线零侵入）。
- **[P0] vivo / iQOO（`0x2D95`）有线连接与交互专项加固**：
  - **默认仅充电模式虚拟光驱（`0x08`）安全放行**：允许 `0x2D95`（vivo/iQOO）的虚拟驱动光驱接口进入只读 `AOA_GET_PROTOCOL(51)` 探测，三星 T7 SSD（`0x04E8`）与普通 U 盘继续 100% 严格拦截，Realtek `0x0BDA` 蓝牙棒继续严格忽略；
  - **首次授权宽容窗口升级**：AOA 重试次数扩展至 `12` 次（约 60 秒覆盖解锁/弹窗确认），`AUTH` 完成前的 USB AOA 空闲看门狗自动放宽至 **30 秒**，认证通过后立即收紧回 12 秒；
  - **全字母数字安全 USB PIN**：新建 `car_id.bin` 时自动避开 `+`/`/` 字符（已有 `car_id.bin` 原样保留，不破坏老车配对）；
  - **UIBC 加密自适应 + 动态分辨率坐标映射**：解析 RTSP M4 `uibc_encrypted=true/false` 自动切换 AES-128-GCM 加密触控，触控坐标优先对齐 NVDEC 实时解码尺寸；
  - **方向盘媒体/通话/返回按键走加密 `CONTROL(12) CUSTOM_KEY_EVENT`**：解决 vivo / iQOO OriginOS 6 静默丢弃 UIBC JSON 媒体切歌键的问题，并增加 80ms 防连击抖动与 `PLAY_PAUSE(85) → PLAY(126)/PAUSE(127)` 配对映射；
  - **新增 `0x83` WFD LPCM 音频解码** 与 **500ms 无先导通道主动 AUTH 兜底**。
- **继承 v2.0.11 自助排障能力**：完整保留 U 盘根目录新建空文件夹 `iccoa_logs` 插入自动导出日志功能。

---

## v2.0.11 (2026-12-25)

- **新增 U 盘自助日志导出**：在空 U 盘根目录新建空文件夹 `iccoa_logs`，复现问题后不熄火插前排空余数据口约 15 秒自动导出全套运行日志与健康快照（详见 `docs/log-export.md`）。

---

## v2.0.10 (2026-12-18)

### OPPO / 全机型有线音频零卡顿、60fps 流畅度与仪表低 CPU 优化

- **[P0] 根治 OPPO Reno14 Pro 等机型有线音乐咔哒 / `urun + rdrop` 连锁丢帧**：
  - 将有线音乐抗突发缓冲从 `prebuf=80ms / burst=60ms（仅剩 20ms 垫底）/ high_wm=160ms / hard_max=300ms` 升级为 **`prebuf=120ms / burst=60ms（保留 60ms 垫底，抗突发能力翻 3 倍）/ high_wm=220ms / hard_max=450ms`**；通话/导航播报保持 `60ms` 低延迟不变；
  - 将 QNX ALSA 播放线程调度优先级从 `12`（`+2`）提升至 **`14`（`+4`）**（高于普通后台进程 `10`，低于 USB AOA 收包线程 `16`），杜绝高 CPU 负载下播放线程被抢占导致的断流。
- **[P1] 有线 USB AOA 默认升级 60fps 丝滑协商**：
  - 有线连接（`ICCOA_XPORT_USB_AOA`）默认自动协商 **`1664×736@60fps`**（无线模式保持 `30fps` 避免无线带宽打爆花屏），并提供 `/tmp/iccoa_fps_30` 一键回退 `30fps` 热开关。
- **[P1] 仪表投屏引擎 `cl_render`（v1.8.1）按需送显降 CPU**：
  - 在 `mirror_mode` 下无新视频帧到达、无双态动画过渡且布局/横幅未变化时（250ms 最低心跳内）自动跳过冗余全屏 `glDraw` + `eglSwapBuffers`，大幅降低静止/30fps 场景下的 Tegra K1 CPU 与 GPU 负载。

---

## v2.0.9 (2026-12-18)

### 单 U 盘真正单步一次直装（修复 SWDL 隐患）

- **[P0] 彻底重构 U 盘安装为单步一次直装（`deploy/modkit_usb/update_install.sh` + `deploy/install_iccoa.sh`）**：
  - 将 Realtek RTL8761B 蓝牙棒规则 `"0x0bda:0x8771"` 直接并入 `install_iccoa.sh`（共 16 条规则：15 条主流安卓手机品牌 + 1 条蓝牙棒），**插 1 次 U 盘、写 1 次 NOR Flash、拷 1 次主程序即可一次性装完有线 + 无线双模**；
  - 根除原两段式刷机中在 MH2p SWDL 最小系统环境下执行 `touareg_iccoacd --version` 可能因缺运行库报错中止、以及中途提前拉起后台守护进程的双重隐患（改由 `update_install.sh` 写盘前纯离线校验 ELF 魔数与 `FILE_SIZES`，并传递 `ICCOA_SKIP_EXEC=1 --no-reboot`）；
  - 卸载脚本 `deploy/uninstall_iccoa.sh` 升级为智能清理：若车机未装 `touareg_hicar` 则一并移除 `"0x0bda:0x8771"` 恢复 100% 纯净原厂；若检测到无线 HiCar 共存则自动保留该规则，绝不误伤。
- **单 U 盘发布包升级**：`tools/package_usb_modkit.py` 输出 `dist/touareg_iccoa_usb_v2.0.9.zip`（含 `未选模块/VW_ICCOA_Cluster/`）与 `dist/touareg_iccoa_uninstall_usb_v2.0.9.zip`，并新增完整历史版本归档表。

### 新增可选模块：液晶仪表投屏引擎（Display 4 Cluster Engine v1.8.1）

- **开源完整可选模块（`optional/cluster/`）**：将大众途锐 CR7 12.3 英寸液晶仪表（Display 4）副屏渲染引擎（`cl_render` + `clusterd` v1.8.1）完整源码、C11 宿主机单测（`test_iccoa_crop`，**592 项断言** + 6 组 `160×64` RGB565 回归样本）、QNX 6.6 ARMv7 交叉编译脚本与 USTAR 打包工具正式纳入本仓库，**与中控核心完全解耦，按需选装**。
- **单 U 盘「未选模块」拖入勾选安装**：`touareg_iccoa_usb_v2.0.8.zip` 同步内置 **`未选模块/VW_ICCOA_Cluster/`**（与 `touareg-cn-carplay-mods` 一致的免 SSH 勾选体验），将文件夹拖入 `Mods/` 即可一次刷入；新建 `rollback.txt` 重刷即可 U 盘一键回滚。同时提供独立 SSH 安装包 `dist/touareg_cluster_v1.8.tar`。
- **内置双模式，默认「原车双表盘居中（`oem_dial`）」**：
  - **模式 1 · 原车双表盘居中（`oem_dial`，默认）**：自动裁掉左侧手机 Dock 栏（`keep_dock=0`），左右各留出 `400px` 原车数字双表盘与顶部 `84px` 状态栏，投屏落在中央 `1120×555` 视窗内并采用轻微拉伸（`oem_max_stretch=1.15`，近 1:1 零畸变），左右两侧纯黑透底绝不绘制毛玻璃遮挡原车双表盘；
  - **模式 2 · 全屏拉伸模式（`stretch_fill`）**：自动裁掉左侧 Dock 栏，按途锐 FPK 可视区 `(0, 84) 1920×555` 全宽沉浸铺满，并保留桌面/应用双态渲染（待机图标桌面 1:1 等比居中 + `56px` 边缘 Alpha 羽化毛玻璃防图标拉扁，打开 App 后 `300ms` 缓动切至全宽铺满）。
- **待机桌面专属方向盘 `▲ / ▼` 一键切换 + 持久化记忆**：
  - **仅在投屏待机桌面**按方向盘 **`▲` 或 `▼`** 键即可即时在「原车双表盘居中 ↔ 全屏拉伸」间切换，顶部弹出 2 秒中文提示条并持久化写入 `/mnt/persist_new/vw_iccoa/cluster_layout.state`（熄火重启自动沿用）；
  - 进入导航/音乐/电话等任意 App 后，方向盘上下键完全锁定不触发切模式，彻底防误触；退出投屏自动还原原车主题选择。
- **双源无缝接入 + 保留原版 CarPlay 仪表**：完整保留上游 `VW_HUD_3_CarPlayCluster` 的 Apple CarPlay 仪表投屏、v23 自定义主题皮肤与 `dash.conf` 配置，新增 **ICCOA CarLink** 与 **华为 HiCar** 无锁共享内存视频流消费、防闪烁切换与 `/tmp/iccoa_crop.conf` 1 秒热加载调参。
- **零污染安装与一键原子回滚**：新增 `optional/cluster/deploy/install_cluster_v18.sh`、`rollback_cluster_v18.sh` 与 U 盘适配器 `modkit_update_cluster.sh`（纯 POSIX `sh` + `awk`、纯 Unix LF），写盘前校验 `FILE_SIZES` / `SHA256SUMS` / ELF 魔数并检测 `VW_HUD_3_CarPlayCluster` 基座，首次自动备份至 `/mnt/persist_new/backup/cluster_pre_v18/`，自动将 `touareg_iccoa/cluster_map.conf` 开启为 `enabled=1`。
- **双模式效果示意图**：新增高清脱敏示意图 `docs/media/cluster_modes_preview.png`，直观对比两种模式与方向盘按键切换规则。

---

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
