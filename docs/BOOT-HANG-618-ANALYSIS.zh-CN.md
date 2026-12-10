# 6.18 内核开机第二屏卡顿 — 实测根因报告

抓取方式：`fastboot boot opt/k618_boot_burst.img` 临时引导（不清数据、不改分区），
从 adbd 第一次可用开始抓 `/dev/kmsg` + `logcat -b all`，直到 `sys.boot_completed=1`。

## 1. 结论（一句话）

**不是 SELinux。** 真因是 6.18 内核的 `struct module` 布局与 5.15 编译的 vendor `.ko` 不兼容，
**整个 audio / SPF 模块栈（126 个模块）加载失败**，导致 ALSA 声卡未注册、`/sys/kernel/snd_card`
不存在；`vendor.xiaomi.hardware.vibratorfeature.service` 死等该节点 **100 次 × 1 秒 = 100 秒**，
期间不注册 `android.hardware.vibrator.IVibrator/default`，SystemServer 在
`StartVibratorManagerService` 被同步阻塞，bootanim 因此从正常 ~21 秒拖到 **129 秒**。

## 2. 实测时间线（本次引导，uptime 秒）

| uptime | 事件 | 证据 |
|---|---|---|
| 5.48 | 126 个 vendor 模块报 `section size must match` | `v2-dmesg-live.txt` L1-L1315（共 1315 条） |
| 8.95 | apexd 扫描，audio 栈缺失 | `/proc/modules` 中无 `spf_core_dlkm`/`q6_dlkm` 等 |
| 11.398 | `vibratorfeature-hal-service` 启动 (pid 2760) | `init: ... started service` |
| 11.4 | HAL 开始 `Failed to open snd sysfs node, will retry for 100 times ...` | logcat 2760，每秒一条 |
| 14.294 | `bootanim` 启动 (pid 3127) ← **第二屏开始** | `init: starting service 'bootanim'` |
| 14.3 | SystemServer `StartVibratorManagerService` 硬等 IVibrator | `Waited one second for android.hardware.vibrator.IVibrator/default` ×6 |
| **111.53** | HAL 100 次重试耗尽，注册 `IVibrator/vibratorfeature` + `IVibrator/default` | `Found android.hardware.vibrator.IVibrator/default`(pid 2760) |
| 143.544 | `bootanim` 退出，`took 129.248993 seconds` | `init: Service 'bootanim' (pid 3127) exited` |
| 144.1 | `sys.boot_completed=1` | `init: processing action (sys.boot_completed=1)` |

**100 秒吻合**：11.4 → 111.53 = 100.1s，正好是 HAL 的 100 次 1 秒重试。

## 3. 与 5.15 stock 对比

| 指标 | stock 5.15 (`logs/stock-dmesg.txt`) | 6.18 (`logs/brt/`) |
|---|---|---|
| `struct module` 不匹配报错 | **0** | **1315 条 / 126 个模块** |
| `kalama-asoc-snd` 声卡初始化 | 22 条，正常 | **0 条，完全没起来** |
| `/sys/kernel/snd_card` | 存在 | **不存在** |
| bootanim 时长 | **21.20 s** | **129.25 s** |
| avc denied 总数 | 1827（202 种） | 1819（334 种） |

SELinux 拒绝量级两者一致（1827 vs 1819），**不是卡顿原因**。多出来的只是
`system_server -> binderfs_logs_transactions`、`hal_camera -> persist_debug_prop`
这类噪音，属正常内核版本差异，不影响开机时长。
（`audit(0.0:NNN)` 计数器重置是 `fastboot boot` 临时引导的正常现象，不是故障。）

## 4. 失败模块清单（关键部分）

全部 audio/SPF 栈，共 24 个核心模块：

```
audio_pkt_dlkm  audio_prm_dlkm  gpr_dlkm
lpass_cdc_dlkm  lpass_cdc_rx_macro_dlkm  lpass_cdc_tx_macro_dlkm
lpass_cdc_va_macro_dlkm  lpass_cdc_wsa_macro_dlkm  lpass_cdc_wsa2_macro_dlkm
q6_dlkm  q6_notifier_dlkm  q6_pdr_dlkm  qcom_q6v5  qcom_q6v5_pas
spf_core_dlkm  swr_ctrl_dlkm  swr_dlkm  swr_dmic_dlkm  swr_haptics_dlkm
wcd938x_dlkm  wcd938x_slave_dlkm  wcd9xxx_dlkm  wcd_core_dlkm
wsa883x_dlkm  wsa884x_dlkm
```

报错形态：
```
module spf_core_dlkm: .gnu.linkonce.this_module section size must match
  the kernel's built struct module size at run time
```
即 `.ko` 里固化进去的 `struct module` 尺寸（5.15 编译）≠ 6.18 内核的 `sizeof(struct module)`，
`load_module` 直接拒绝。

## 5. HAL 侧的阻塞代码路径

`/odm/bin/hw/vendor.xiaomi.hardware.vibratorfeature.service` 二进制里的字符串：

```
/sys/kernel/snd_card/card_state
Failed to open snd sysfs node, will retry for %d times ...
/sys/bus/i2c/drivers/awinic_haptic/7-005a
/sys/bus/i2c/drivers/haptic_rt/7-005f
/sys/bus/i2c/drivers/sih_haptic_688X/7-006b
```

逻辑：先探测板级 haptic 节点 → 探测失败后回落到 audio-haptic（`ro.odm.mm.vibrator.audio_haptic_support`），
后者需要读 `/sys/kernel/snd_card/card_state`。6.18 上声卡起不来 → 该节点不存在 →
进入 **重试 100 次、每次 sleep 1s 的死循环**，循环结束后才 `registerAsService`。

SystemServer 侧所以一直看到：
```
E VibratorManagerService: nativeNewInit: vibrator manager HAL not available
E VibratorManagerService: android.hardware.vibrator.IVibrator/default: Error connecting to loadHal
W libbinder.ServiceManagerCppClient: Waited one second for android.hardware.vibrator.IVibrator/default
```

## 6. 已验证的修复

按 [Redmi K70 音频构建步骤](VERMEER-AUDIO.zh-CN.md#构建临时镜像) 用 6.18 重编
音频模块，并按 [K70 音频加载清单](../kernel-6.18/k618_vermeer_audio.load) 加载板级依赖。
`machine_dlkm` 创建 `/sys/kernel/snd_card/card_state` 并报告真实状态，振动 HAL
按原配置启动并注册 `IVibrator/default`。

R3 实验镜像注册了声卡，恢复了外放，开机动画降到 38.745 秒。实机验证范围见
[音频构建记录](VERMEER-AUDIO.zh-CN.md#实测范围)。

## 7. 临时引导与抓取

在仓库根目录启动抓取工具。主机需要 ADB 和 Python 3。连接多台设备时设置
`ANDROID_SERIAL` 选择目标。

```powershell
.\scripts\capture-boot2.ps1
```

Windows 也可直接运行 `py -3 scripts/capture-boot.py --wait-for-reboot`。

```bash
bash scripts/bootlog-capture.sh --wait-for-reboot
```

等抓取工具显示等待提示。若手机当前处于 fastbootd，在另一个终端用
`fastboot reboot bootloader` 切到 bootloader。确认 `fastboot getvar product` 返回 `vermeer` 后，
用 `fastboot boot dist/vermeer-audio/boot.img` 临时引导修复镜像。只在复现本报告的基线
故障时使用当时的本地实验镜像 `opt/k618_boot_burst.img`。

每次抓取在 `logs/brt/` 下创建独立目录。`notes.log` 记录内核版本、`boot_id` 和启动
进度。ADB 重连到同一次启动时，`logcat-*.log` 和 `kmsg-*.log` 会开启新分段，
分段之间可能包含仍在设备缓冲区内的重复记录。抓取期间发生重启时，工具结束当前
抓取并尝试从下一次启动读取 `pstore/`。`dmesg`、`kmsg` 和 `pstore` 需要设备端 `su`。

本报告使用的原始日志保存在本地。
- `logs/brt/v2-dmesg-live.txt` — 全量 dmesg（含 5.48s 起 1315 条模块错误）
- `logs/brt/v2-dmesg-99s.txt` — 99 秒时刻快照
- `logs/brt/lc-full.txt` — logcat 全缓冲（含 vibrator 重试与 SystemServer 等待）
- `logs/brt/dmesg-now.txt` — 含 HAL 注册成功时刻 111.53s
- `logs/stock-dmesg.txt` — 5.15 stock 对照
