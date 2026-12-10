# 触控亮屏/休眠调用链实测（官方 5.15 · vermeer / K70 Pro）

抓取时间 2026-12-10，设备已 root（KernelSU，adbd 即 root），内核
`5.15.227-android13-8-gf8168587f2fe`。手段：`/sys/kernel/tracing` 的 kprobe 事件 +
`stacktrace` 触发器 + 驱动自带的 `[TP-Driver]` printk。原始数据在同目录的
`trace-phase1.txt` / `trace-phase2.txt` / `dmesg-phase1.txt` / `dmesg-phase2.txt`。

## 1. 结论：6.18 上 touch 断在“面板事件到不了驱动”这一跳

原版 5.15 上，**亮屏后的触摸恢复（resume）不是由 HAL 触发的，而是由显示子系统在
atomic commit 里同步回调触控驱动**：

```
crtc_commit 线程
  _msm_drm_commit_work_cb
    complete_commit
      sde_kms_prepare_commit  ──► panel_event_notification_trigger(PRIMARY, &notif{type,early=1})
      │                              └─► panel_event_notifier.ko 遍历回调
      │                                    └─► goodix_drm_state_change_callback
      │                                          └─► goodix_ts_resume → brl_reset … → 正常报点
      └─ _sde_kms_drm_check_dpms(state, true) ──► 同上（同一次 commit 里两个入口都触发）
    sde_kms_complete_commit  ──► panel_event_notification_trigger(..., early=0)   ← 第二次
```

实测栈（`trace-phase2.txt`，同一 commit 两跳都在 `crtc_commit` 线程里）：

```
crtc_commit:167-1558 [002] 1647.167966: pn_trig: panel_event_notification_trigger a1=0x1 a2=0xffffffc012263c30
  => panel_event_notification_trigger
  => sde_kms_prepare_commit
  => complete_commit
  => _msm_drm_commit_work_cb
crtc_commit:167-1558 [002] 1647.167981: gx_drm: goodix_drm_state_change_callback notif=0xffffffc012263c30
  => goodix_drm_state_change_callback
  => _sde_kms_drm_check_dpms
  => sde_kms_prepare_commit
  => complete_commit
  => _msm_drm_commit_work_cb
crtc_commit:167-1558 [005] 1647.192581: pn_trig ... => sde_kms_complete_commit
```

`panel_event_notification_trigger()` 只有两个参数（`tag`, `notification*`），所以
`a1=1` 是 `PANEL_EVENT_NOTIFICATION_PRIMARY`，类型读 `+0($arg2)` 的 u32；
`a3` 是残留寄存器，无意义。

### 事件类型（`soc/include/linux/soc/qcom/panel_event_notifier.h`）

| 值 | 名称 | goodix 的动作 |
|:--|:--|:--|
| 1 | `DRM_PANEL_EVENT_BLANK` | 息屏 |
| 2 | `DRM_PANEL_EVENT_UNBLANK` | **resume（触摸恢复）** |
| 3 | `DRM_PANEL_EVENT_BLANK_LP` | AOD/低功耗，日志里有、不 resume |
| 4 | `DRM_PANEL_EVENT_FPS_CHANGE` | 忽略（抓取窗口里 36 次全是这个） |

dmesg 锚点（真机双击亮屏那一次）：

```
[1511.930] goodix_drm_state_change_callback 2655: Notification type:3, early_trigger:1
[1511.939] goodix_drm_state_change_callback 2655: Notification type:3, early_trigger:0
[1511.973] goodix_drm_state_change_callback 2655: Notification type:2, early_trigger:1
[1511.973] goodix_drm_state_change_callback 2659: FB_BLANK_UNBLANK
[1511.974] goodix_ts_resume 2501: Resume start
[1512.077] goodix_ts_resume 2598: Resume end
[1512.429] goodix_ts_resume 2497: already resumed!     ← complete_commit 的第二次触发
```

### 息屏那一半是 HAL 驱动，不是面板事件

```
HwBinder:2620  goodix_set_cur_value  mode:19 value:0   （touchfeature HAL 走 netlink）
               goodix_power_status_handle: SuperWallpaper in
kworker        goodix_ts_suspend 2358: Suspend start
                 goodix_ts_esd_off → brl_irq_enbale(0) → gsx_gesture_before_suspend
                 → brl_irq_enbale(1) → goodix_set_gesture_work: 0x3 → 0x7
```

这条链在 6.18 上是通的（所以**息屏 + 双击手势 + 亮屏**都还能工作），
它和 resume 用的不是同一条路——这正是“能双击亮屏、但屏幕亮了摸不动”的形态：
IC 一直停在 gesture 模式，只有 UNBLANK 事件能把它拉回正常扫点。

## 2. 6.18 与 5.15 的结构差异（为什么这一跳会断）

5.15 原机 `goodix_core.ko` 直接挂在 `panel_event_notifier` 上：

```
stock vermeer goodix_core.ko → panel_event_notifier_register, of_drm_find_panel
```

6.18 用的是 18 Pro Max（madrid）的两个闭源模块（`k618_timg.sh: MADRID=...`，
经 `k618_tpid_patch.py` 把 touch id 1 改成 0、`k618_xt_abi_patch.py` 改帧长）：

```
madrid goodix_core.ko      → xiaomi_register_panel_notifier  （不再直接注册）
madrid xiaomi_touch.ko     → panel_event_notifier_register, of_drm_find_panel
                             xiaomi_drm_panel_notifier_callback  ← 中间多了一跳
```

于是 6.18 上的链路变成 4 层，任何一层断都表现为“屏幕亮了但没触摸”：

| 层 | 函数 | 5.15 | 6.18 |
|:--|:--|:--|:--|
| L1 | msm_drm → `panel_event_notification_trigger` | 有（实测） | 源码在 `tp/display-drivers/msm/sde/sde_kms.c:1093,1167,1459,1831`，`msm_drm.ko` 确实 import 了该符号 |
| L2 | `xiaomi_touch` → `xiaomi_drm_panel_notifier_callback` | 无此层 | madrid 二进制，`xiaomi_register_panel_notifier_work` 里有 “Failed to register panel notifier, try again / not try” |
| L3 | `goodix_drm_state_change_callback` | 实测回调 | 要 L2 注册成功才会被调到 |
| L4 | `goodix_ts_resume` / `brl_reset` | 实测 | 同上 |

最可疑的是 **L2 的注册时机**：`xiaomi_register_panel_notifier_work` 用
`of_drm_find_panel()` 找 panel，而 msm_drm 是后加载的（本项目在
`k618_mi_charger.py` 里已经为电池做过同样的“每 5 秒重试 5 分钟”补丁，
注释写明 “msm_drm loads after this driver (batch 248 against 106) … gave up for good”）。
重试一旦耗尽，日志会打 “Failed to register panel notifier, not try”，
之后整条 UNBLANK 链永久失效——而 gesture/suspend 仍走 HAL，因此症状恰好对上。

次要候选：注册成功但 madrid `xiaomi_touch` 按 `panel` 指针/touch id 过滤时对不上
（id 已被 `k618_tpid_patch.py` 改成 0）；或 `panel_event_notifier.ko` 的导出 CRC /
`struct panel_event_notification` 布局与 madrid 二进制编译时不一致（`k618_crc_patch.py` 就是为此）。

## 3. 在 6.18 上确认断在哪一层

脚本已备好：`.analysis_tmp/phase3-618.sh`（纯 adb 驱动，不需要手指，3 次息屏/亮屏）。

```sh
adb push .analysis_tmp/phase3-618.sh /data/local/tmp/ && \
adb shell su -c "sh /data/local/tmp/phase3-618.sh 40"
```

它先打 L0（开机时 panel notifier 注册结果），再对 L1–L4 打同一组 kprobe 并自报计数。
判读：

| pn_trig | xt_noti | gx_drm | gx_res | 结论 |
|:--|:--|:--|:--|:--|
| 0 | 0 | 0 | 0 | 显示侧没触发：sde 的 dpms/panel_event 补丁没生效，或 `event_notification_disabled` 被置位 |
| >0 | 0 | 0 | 0 | **L2 断**：madrid `xiaomi_touch` 没注册上（最可能）→ 给它加延迟重试 |
| >0 | >0 | 0 | 0 | L3 断：`xiaomi_register_panel_notifier` 的 touch id / panel 过滤不对 |
| >0 | >0 | >0 | 0 | L4 断：驱动收到 UNBLANK 但没 resume（看 type 是否真是 2、early_trigger 顺序） |
| >0 | >0 | >0 | >0 | 面板链是通的，问题在 resume 之后的下发配置/报点路径 |

配套先看的一行：`dmesg | grep -iE 'panel.?notifier|goodix|xiaomi_touch'`，
L2 的状态在 “Start register panel notifier” 后面那句 try again / not try 里。

## 4. 原始证据

| 文件 | 内容 |
|:--|:--|
| `trace-phase1.txt` | 首次 kprobe 抓取（含 irq 探针，噪声大）：suspend/resume work、brl_*、gesture |
| `dmesg-phase1.txt` | 同窗口 `[TP-Driver]` 日志，含 HAL 触发的 suspend 全序列 |
| `trace-phase2.txt` | 20.6k 行，`pn_trig` / `gx_drm` 各 36 次 + 栈、`brl_event_handler` 17k 次、`brl_send_cmd` 165 次 |
| `dmesg-phase2.txt` | 真机双击亮屏那次的完整 type 序列（3/3 → 1/1 → 2 early → resume → already resumed） |
| `phase3-618.sh` | 6.18 侧同一套抓取（首次跑在 `k618_boot_test.img` 上） |

---

# 第二轮：6.18 上实测（临时 `fastboot boot`，不动分区）

2026-12-10 10:00 起用 `fastboot boot k618_boot_test.img` 临时启动
`6.18.32-4k-gff4a6c3bb0f4-dirty`，逐层打点。结论分两步。

## 已定位并修好的：panel 事件的 tag 对不上（触摸“永远不知道屏亮了”）

实测（一个干净的息屏→亮屏周期，`panel_event_notification_trigger` 的 `+0($arg2)`
直接读出通知类型）：

```
516.27  goodix_resume_suspend st=0                  HAL 驱动的 suspend
523.05  pn tag=1 type=1 (BLANK)     old_fps=1 new_fps=0
523.21  pn tag=1 type=3 (BLANK_LP)
526.04  pn tag=1 type=2 (UNBLANK)
526.11  goodix_resume_suspend st=1
526.21  brl_select_spi_mode
xiaomi_drm_panel_notifier_callback = 0 次
goodix_set_panel_status           = 0 次
```

`msm_drm` 侧（L1）完全正常：BLANK(1)/BLANK_LP(3)/UNBLANK(2) 都发了，结构体布局也对
（类型、old_fps/new_fps 都能正确解出），`qti_battery_charger` 这个 client 每次都收到
（`blank_state 1/0`）。断的是 L2：

```
dmesg: tag mismatch entry->tag:2 tag:1      ← 每个息屏/亮屏周期 6 次
```

madrid 的 `xiaomi_touch.ko` 注册时传的 tag 是 **2**，本树的
`soc/include/linux/soc/qcom/panel_event_notifier.h` 里 2 = `SECONDARY`，而 msm_drm
一律用 **1 = PRIMARY** 触发；`panel_event_notification_trigger()` 里
`if (entry->tag != tag) continue;` 于是把每一条通知都丢掉了。结果：goodix 的
`goodix_set_panel_status()` 永远不被调用，驱动一直以为自己还在息屏状态，只处理手势，
不报触点——**双击能亮屏、亮了摸不动**，就是这么来的。

修法（一行，单面板所以 tag 过滤本来没意义）：把 `panel_event_notification_trigger()`
里 `cmp entry->tag, tag` 之后的 `b.ne` 改成 nop，保留 panel 指针校验。
工具：`kernel-6.18/k618_pen_tag_patch.py`（先干跑确认唯一命中，再 `--apply`）。

```
tag check: 0x1d4  b.ne 0x194   (after cmp w1, w19)
patched 0x1d4: 0x54fffe01 -> 0xd503201f
```

验证（`k618_boot_penfix.img`）：

```
dmesg | grep -c 'tag mismatch'   ->  0
[14.044] xiaomi_drm_panel_notifier_callback: Notification type:2, FB_BLANK_UNBLAN
[14.235] xiaomi_drm_panel_notifier_callback: Notification type:2, FB_BLANK_UNBLAN
```

## 还没修的：帧头校验不过，触点根本进不来

tag 修好后触摸仍然不动，抓到的下一处卡点是**帧解析**（`k618_boot_penfix.img` 上）：

```
[256.18] brl_event_handler 1587: touch head checksum err      （本次开机已 9339 次）
[256.18] brl_event_handler 1588: touch_head 00 01 0a 01 cc 00 f8 00
```

`goodix_parse_finger` = 0、`report_finger_event` = 0：手指按下去，IC 有中断、驱动有读，
但 8 字节帧头校验不过，帧直接丢掉。同一颗 IC 在 5.15 驱动下帧是正常的
（`logs/stock-dmesg.txt` 里没有 checksum err），所以差异在 GT9615(madrid) 驱动对
GT9916(vermeer) 帧格式/校验/SPI 取数的假设上，而不是驱动没跑起来。

另有两个待查的伴生现象：

1. 驱动启动时 `goodix_cfg_group_vermeer.bin` / `goodix_firmware_vermeer.bin` 都不存在
   （设备上 `find /vendor /system /vendor_dlkm -iname '*goodix*'` 只有两个 .ko），
   于是 `goodix_send_ic_config: no valid normal config found`——IC 没有被下发正常配置。
2. 5.15 驱动的 resume 里有 `goodix_reset_mode(mode:0)`，6.18 这边对应的是
   `brl_select_spi_mode`（resume 后 +100 ms 调用一次），行为差异要看帧格式确认。

下一步的三个实验（都不动分区，都是临时 boot）：

| 实验 | 做法 | 判读 |
|:--|:--|:--|
| A 帧头校验旁路 | 把 `brl_event_handler` 里 `checksum_cmp` 的失败分支 nop 掉 | 若触点开始上报 → 只是校验算法/字段不同，好办；若坐标乱 → 帧格式真的不同 |
| B SPI 取数对比 | 对着 `.analysis_tmp/o_spi_read.txt` / `m_spi_read.txt`、`o_select_spi.txt` / `m_select_spi.txt` 看 5.15 与 madrid 的读帧/选模式差异 | 找到 GT9916 需要的 SPI 模式或头部长度 |
| C 取回 IC 配置 | 启动官方 5.15，用 5.15 驱动的 `read_cfg`/`fwsize` 节点把 IC 现有配置/固件 dump 出来，命名成 `goodix_cfg_group_vermeer.bin` 放进 `/vendor/firmware` | 让 madrid 驱动能把正常配置下发下去 |

产物：`k618_boot_penfix.img`（含 tag 修复）、`k618_pen_tag_patch.py`；
阶段 ramdisk 里的原件备份在 `$K618/boot-test/stage/rd/lib/modules/panel_event_notifier.ko.orig`。

## 实验 A 结果：帧头校验旁路之后仍然没有触点 → 是帧格式不同，不是校验字段不同

`k618_boot_ckfix.img`（tag 修复 + `brl_event_handler` 的 head 校验 `cbnz` → nop，
工具 `k618_gx_ck_patch.py`，patch 点 `0x8dc0: 0x35002640 -> 0xd503201f`）。

打完 tag 补丁后，L2/L3/L4 这条链已经全部通了（同一份 trace 里）：

```
385.001 pn tag=1 type=1 (BLANK)     -> xtn -> xiaomi_touch_suspend_work
385.149 pn tag=1 type=3 (BLANK_LP)  -> xtn -> suspend_work
386.077 pn tag=1 type=2 (UNBLANK)   -> xtn -> xiaomi_touch_resume_work
386.077                                    -> goodix_resume_suspend st=1 -> Resume start
386.183                                    -> brl_reset -> irq on -> esd on -> Resume end
xtn: 0 -> 6 次/周期，dmesg 里 MI_TP 的 `Notification type:2, FB_BLANK_UNBLAN`
```

但画面上按不动的原因换到了下一层。屏幕确认 `mWakefulness=Awake`、手指连续滑动 40 秒：

```
brl_event_handler   = 9527   （帧照常来，约 240 帧/秒）
goodix_parse_finger = 0      （一帧都没解析出触点）
input_event         = 0      （输入设备上一次事件都没有）
```

对比 tag 修复前（同样刚开机、屏幕亮）那一轮：`brl_event_handler=757`、
`goodix_parse_finger=218`，且 `input_event` 里出现过真的 ABS 报文
（`t=3 c=0x2f/0x39/0x37/0x35/0x36` 即 ABS_MT_SLOT / TRACKING_ID / POSITION_Y /
POSITION_X / TOUCH_MAJOR，另有 220 次 SYN_REPORT）——那些是帧格式被误读之后凑出来的
“假触点”，不是真实手指。

结论：head 校验只是表象，**GT9615(madrid) 驱动读不了 GT9916(vermeer) 的帧**。帧格式由
IC 上跑的配置决定，而这颗 IC 的配置是 5.15 驱动时期留下的；madrid 驱动这次也没能下发自己的
配置（`goodix_send_ic_config: no valid normal config found`，因为
`goodix_cfg_group_vermeer.bin` / `goodix_firmware_vermeer.bin` 在 ROM 里不存在）。

所以剩下两条路：

| 路 | 做法 | 代价 |
|:--|:--|:--|
| **C（建议先试）** | 启动官方 5.15，用 5.15 驱动的 `read_cfg`/`fwsize` 节点把 IC 当前配置/固件 dump 出来，命名成 `goodix_cfg_group_vermeer.bin` / `goodix_firmware_vermeer.bin` 放进我们 overlay ramdisk 的 `/lib/firmware`（内建 initramfs 会被 request_firmware 搜到），让 madrid 驱动把正常配置下发下去 | 中：要回 5.15 抓一次，改一次 ramdisk |
| **B（彻底）** | 把 5.15 vermeer 驱动（`goodix_core_515.ko`）按 madrid 的 ABI 修补后直接上 6.18（`k618_madrid_load.py` 已有 CRC/符号对照能力），帧读取函数用原厂的 | 大：模块 ABI 与私有接口都要对齐 |

产物：`k618_boot_ckfix.img`（tag + 帧头校验两处）、`k618_gx_ck_patch.py`。

## 帧格式对不上：实测两边的“线上格式”（2026-12-10 11:00）

回到官方 5.15（触摸正常），直接给 `goodix_spi_read()` 挂 kprobe，把**每一次中断读到的帧缓冲**前 12 字节打出来：

```
irq/322-xiaomi_-1591  len=0x9c4  p0=0x80 p1=0x8a p2=0x15 p3=0xe8 p4=0x08 p5=0xe8 p6=0x08 p7=0x01 p8=0x07 p9=0x00 p10=0x00 p11=0x8a
irq/322-xiaomi_-1591  len=0x9c4  p0=0x80 p1=0x8b p2=0x15 ...                              p11=0x8b
irq/322-xiaomi_-1591  len=0x9c4  p0=0x80 p1=0x8c p2=0x15 ...
（25 秒 5250 次 = 210 帧/秒，p1 是逐帧递增的帧计数）
```

也就是说，**正常驱动每次中断整包读 2500 字节（`0x9c4`）**，帧头是
`0x80 | 帧计数 | 0x15 | …`；`checksum_cmp` 在这条路上**一次都没被调用**
（0 次 / 5250 帧）。

而 6.18 上 madrid 驱动（反汇编同样位置）：

```
8d84: mov x0, x20      ; ts
8d7c: ldur w1, [x20,#0xd3]
8d80: sub x2, x29, #0x28   ; head buffer
8d88: mov w3, #0x1a        ; 26 字节
8d8c: blr  hw_ops->read
8db0: mov w1, #0x8         ; 头 8 字节
8dbc: bl   checksum_cmp    ; ← 每帧都校验，每帧都失败
```

实测读到的“头”是 `00 01 0a 01 cc 00 f8 00`。

**结论：头部长度（以及整套读帧协议）选错了。**
同一颗 IC 在 5.15 下说的是“0x80 + 帧计数 + 2500 字节整包”，madrid 驱动却按
“26 字节头 + 8 字节校验和”去读，两种协议不兼容，所以帧头校验永远不过、
`goodix_parse_finger` 拿不到任何触点。**SPI 模式选择函数则是等价的**
（`brl_select_spi_mode`：写 `0xC900=1` 再回读比对，最多 5 次，前提都是
`ic_info[4]==4`，两版一模一样），不是模式选错。

由此剩三条路：

| 路 | 做法 | 评价 |
|:--|:--|:--|
| **C** | 让 IC 改说 madrid 的协议：把 GT9615 的 `goodix_cfg_group_*.bin` / `goodix_firmware_*.bin` 弄到并下发 | 前提是这颗 GT9916 的固件支持那套报告格式，未知；但试错成本最低 |
| **D（新）** | 自己写一个最小驱动（k618 风格的小模块）：IRQ → SPI 整包读 2500 → 按 `0x80/帧计数/0x15` 头解析触点 → input 上报。不需要手势/FOD/THP/自测，代码量约 300–500 行，布局可以边抓边补 | 比 B 的 ABI 苦工可控，且完全掌握在自己手里；坐标布局需要再用 5.15 抓几组标定点确认 |
| **B** | 把 5.15 的 `goodix_core_515.ko` 整体 ABI 搬到 6.18（vermagic + 126 CRC + 22 个 shim） | 工作量最大，但拿到的是原厂全套行为 |

## 试 C：固件下发通路打通了，卡在缺 popsicle 的 bin

先查清一件事：ROM 里其实**有** goodix 的 bin，只是 6.18 上 probe（3.1 s）时 `/odm` 还没挂上，
所以 `request_firmware` 报 -ENOENT：

```
/odm/firmware/goodix_cfg_group_vermeer.bin          1601 B
/odm/firmware/goodix_cfg_group_vermeer_SelfDis.bin  1601 B
/odm/firmware/goodix_firmware_vermeer.bin         223744 B
```

把这两个 cfg 放进内建 ramdisk 的 `/lib/firmware/`（`k618_boot_cfg.img`）之后：

```
[3.437] goodix_get_reg_and_cfg 278: get config type 1, len 1462, for sensor id 255
[4.036] goodix_send_ic_config 3191: config id is equal 0x653a5610, skiped
```

即：**配置能被读到、能解析（1462 字节，sensor id 255），但因为 id 与 IC 现有配置相同而跳过下发**
——这当然是必然的，那就是这颗 IC 自己的配置。

所以要靠 C 改变 IC 的报告协议，缺的是 **popsicle（18 Pro Max）那份**：

```
madrid goodix_core.ko 里烧死的文件名：
  goodix_cfg_group_popsicle_csot.bin
  goodix_firmware_popsicle_csot.bin
```

本机只有 madrid 的三个模块目录（system_dlkm / vendor_dlkm / vendor_boot），没有 `/odm/firmware` 的
popsicle bin。拿到那两个文件后，改名为 `goodix_cfg_group_vermeer.bin`（驱动按 DT 的 cfg 名找文件）
放进 ramdisk 即可——那时 config id 会不同，驱动就会真的下发；刷 firmware 有风险，但
`/odm/firmware/goodix_firmware_vermeer.bin` 在手，可以用 5.15 驱动刷回来。

顺带记录：IC 报告 `fw_version=patch_pid:9916R`，配置 id `0x653a5610`。

## 息屏丢触控：根因与修法（已落地）

现象：亮屏后能用，一息屏再亮就失灵；手动往
`/sys/class/touch/touch_dev/enable_touch_raw` 写一次 `1`→`0`（= 给 IC 下发
`cmd 0x91 data 129` 正常模式）立刻恢复。

根因：madrid 驱动的 resume 只做 `brl_reset` + irq/esd，**不像 5.15 驱动那样在 resume
里再发一次“正常模式”命令**（原厂那条是 `goodix_reset_mode mode:0`），所以每次亮屏后 IC
仍停在 doze/gesture 的报文状态：实测 26 字节帧头全是 0、`goodix_parse_finger = 0`，
而中断照发 ~220/s。

修法（`kernel-6.18/k618_tpraw.c`，两处）：

1. **每次 resume 后自动补发那条命令**：在 `goodix_resume_suspend` 的返回点挂
   kretprobe（x0=1 表示 resume），并在 `brl_reset` 的返回点再挂一个，二者共用 3 秒去抖，
   0 延迟调度 worker → 借 ueventd 的 creds 写 sysfs（内核线程自己没有权限）。
   `TPRAW_SETTLE_MS` 调到 30 ms。实测 `Resume end` → 命令上线 **53 ms**。
2. **息屏期间的日志风暴**：IC 在 doze 状态每 1/159 秒送一帧坏报文，驱动每条都打两行
   ERR（`touch head checksum err` + `touch_head ...`），实测 **159 行/秒**、1 分钟近万行。
   `kernel-6.18/k618_gx_quiet_patch.py` 把校验失败那条 `cbnz` 重定向到错误块自己的尾部
   （`0x8dc0: 0x35002640 -> 0x35002d00`），**帧照样丢弃、返回值不变**，只是不再打日志。

修后实测（`k618_boot_quiet.img`）：

| 指标 | 修前 | 修后 |
|:--|:--|:--|
| 息屏期间 `checksum err` 日志 | 159 行/秒 | **0** |
| 息屏期间触控中断 | 159/s | **0/s** |
| 亮屏后重新下发 | 无（靠手写 sysfs） | 每次 1 次，`Resume end` +53 ms |
| 亮屏后残余中断 | 160/s 持续 | **0/s** |
| 亮屏立刻点按 | 丢第一下 | 立即响应（用户确认） |

开销：每次亮屏 2 条 SPI 命令 + 1 次 sysfs 写，3 秒去抖；空闲期中断 0/s，无风暴。

### 补：快速息屏/亮屏会丢一次

提交后真机复现：连着快速息屏→亮屏，偶尔有一轮亮屏后摸不动。原因是那次 3 秒去抖——
第二次唤醒落在窗口内，`tpraw_arm()` 直接返回，一对命令都没发；另外快速切换时 IC 可能正
在 `brl_reset` 中途，命令发出去也不一定生效。

改成**每次唤醒连发 3 次**（间隔 150 ms），去掉时间去抖（`delayed_work` 本身会把重复调度
合并），`TPRAW_BURST=3` / `TPRAW_BURST_MS=150`。实测 3 轮快速息屏/亮屏：

```
re-armed : 3      （每轮唤醒一次，每次连发 3 对）
err lines: 0
getevent : EV_ABS POSITION_X/Y + BTN_TOUCH DOWN，滑动正常
```

用户复测“都能摸”。代价是每次唤醒多 4 条 SPI 命令，仍然只在唤醒时刻发生。

### 连发 3 对到底占多少（2026-12-10 23:00 实测）

同一次唤醒的 dmesg 时间线（`store_enable_touch_raw` 是每对命令的入口）：

```
Resume start  645.6503
raw 1         645.7558   ┐ 第 1 对
raw 0         645.7995   ┘ 44 ms
raw 1         645.8085   ┐ 第 2 对
raw 0         645.8476   ┘ 39 ms
raw 1         646.0076   ┐ 第 3 对
raw 0         646.0483   ┘ 41 ms
Resume end    645.7625        （单发版本时 115 ms，这里 112 ms）
```

| 项 | 数值 |
|:--|:--|
| 每对命令 | 2 次 sysfs 写 + 2 条 HTC/SPI（`raw 1` 6.5 ms、`cmd 0x91` 4.4 ms，其余是 30 ms settle） |
| 一次突发 | 3 对，跨 ~292 ms，绝大部分在 `msleep()` |
| 驱动侧占用 | ~65 ms 的 SPI 与加锁时间，摊在 300 ms 内，跑在 kworker |
| resume 耗时 | 112 ms（单发 115 ms）——没变慢 |
| 中断增量 | 0（突发只是 6 次 sysfs 写，不产生中断） |
| 与 resume 的交叠 | 只有第 1 对的 `raw 1` 落进 resume 尾部，`Resume end` 晚约 6.7 ms，仍在面板未亮、未出帧的窗口内 |

参数在 `kernel-6.18/k618_tpraw.c` 顶部：`TPRAW_BURST`（连发几对，1 = 最省但快切会丢，3 =
现在）、`TPRAW_BURST_MS`（间隔）、`TPRAW_SETTLE_MS`（一对内部 raw 1 → raw 0 的间隔）。

想做更省的版本：先发 1 对，再数 300 ms 内 `brl_event_handler` 的调用数——健康空闲是 0/s，
IC 还卡在 doze 时报文风暴 ~220/s（这正是启动路径 `tpraw_verify()` 用的判据），只有还在风暴时
才补发第 2、3 对。判据在“用户已经按住屏幕”时会把正常报点误判成风暴，代价只是多发一对。







