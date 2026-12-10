# 6.18 内核开机卡顿 —— 根因报告

> 目标：只回答「为什么 6.18 内核开机第二屏要很久」。
> 最后更新：2026-12-11 03:20
> 工作目录：`D:\code\android_kernel_618_for_sm8550`

---

## 0. 一句话结论

**不是 SELinux。** 是 5.15 编译的 vendor 内核模块与 6.18 内核的 `struct module` ABI 不兼容，音频栈整体加载失败 → ALSA 声卡未注册 → `/sys/kernel/snd_card` 节点不存在 → `vibratorfeature` HAL 空转 100 秒 → bootanim 从 21.20 秒拖到 129.25 秒。

---

## 1. 设备与环境

| 项 | 值 |
|---|---|
| 机型 | Redmi K70 / `vermeer` / 23113RKC6C |
| SoC | SM8550（`kalama`） |
| 槽位 | `_b` |
| Bootloader | 已解锁（`unlocked: yes`，`verifiedbootstate=green`） |
| 原厂内核 | `5.15.227-android13-8-gf8168587f2fe`（clang 14.0.7） |
| 原厂系统 | HyperOS 4 / `OS4.0.2.0.XNKCNXM` |
| 目标内核 | `6.18.32-4k-gff4a6c3bb0f4-dirty`（clang 22.0.1，build 2026-12-10 22:28:39） |
| Root | KernelSU（`u:r:ksu:s0`）+ 14 个 Magisk/KSU 模块 |
| boot 镜像 | Android boot image header v4，kernel 53,889,536 B，ramdisk 11,481,452 B |

**引导方式**：`fastboot boot`（临时启动，不写分区）。

后续验证可按[抓取步骤](BOOT-HANG-618-ANALYSIS.zh-CN.md#7-临时引导与抓取)分别保存每次启动的日志。

---

## 2. 根因分析

### 2.1 机制：`struct module` ABI 不兼容

`struct module` 定义在 `include/linux/module.h`，其大小随内核版本变化（6.18 相较 5.15 新增了若干字段）。

编译器把这个结构体的实例编进每个 `.ko` 的 `.gnu.linkonce.this_module` 段，**大小在编译期固化**。

6.18 的 `load_module()` 会在**符号解析之前**做完整性校验：

```
.gnu.linkonce.this_module section size must match the kernel's
built struct module size at run time
```

不一致就直接返回 `-ENOEXEC`，模块根本进不了内核。

**这个错误与以下三者无关：**

- 不是符号缺失（那会是 `Unresolved symbol`）
- 不是 vermagic 不匹配（那会是 `version magic ... should be ...`）
- 不是 SELinux 拒绝（那会是 `avc: denied`）

设备上 `vendor_dlkm` 里的高通/小米自研模块全部是 5.15 编译的，因此全军覆没。

### 2.2 实测规模

从 `logs/brt/v2-dmesg-99s.txt` 原始行统计：

| 指标 | 数值 |
|---|---|
| ABI 不匹配原始报错 | **2434 条** |
| 不重复模块名 | **293 个** |
| 音频栈错误集中时刻 | 5.372s ~ 5.387s |

音频链断裂点（`q6_notifier` → `gpr` → `spf_core` 是 SPF 架构的启动链）：

```
[5.372449] module q6_notifier_dlkm: .gnu.linkonce.this_module section size must match...
[5.373663] module gpr_dlkm:        .gnu.linkonce.this_module section size must match...
[5.373989] module spf_core_dlkm:   .gnu.linkonce.this_module section size must match...
```

这三层都失败后，后续依赖它们的 24 个音频模块（`audio_prm_dlkm`、`audio_pkt_dlkm`、`swr_*`、`wcd*`、`lpass_cdc_*`、`machine_dlkm` 等）全部无法加载。

### 2.3 传导链

```
struct module 不匹配
      ↓
27 个 audio .ko 全部加载失败
      ↓
SPF/GPR 未初始化 → ASoC 无法 probe
      ↓
ALSA 声卡未注册 → /sys/kernel/snd_card/ 目录不存在
      ↓
两个消费者同时空转（错开 0.1s）：
  ├─ vendor.hardware.vibratorfeature (pid 2760)   重试 100 次 × 1 秒
  └─ AGM (pid 2480)  wait_for_snd_card_to_online  重试 100 次 × 1 秒
      ↓
SystemServer StartVibratorManagerService() 阻塞
      ↓
bootanim 无法结束 → 129.25 秒才退出
```

**为什么 vibrator 要等声卡**：小米的 `vibratorfeature` HAL 用 `card_state` 判断音频路径是否就绪——振动马达与扬声器共用 TDM 通道，需要音频框架先起来。代码逻辑是「打不开就重试 1 秒，最多 100 次」，即**最坏等待 100 秒**。

### 2.4 时间线证据

**重试是逐秒的，两路消费者错开 0.1 秒：**

```
01:08:26.965  pid 2480 E AGM: Failed to open snd sysfs node, will retry for 99 times ...
01:08:27.084  pid 2760 W vibratorfeature: Failed to open snd sysfs node, will retry for 100 times ...
01:08:27.965  pid 2480 E AGM: ... retry for 98 times ...
01:08:28.084  pid 2760 W vibratorfeature: ... retry for 99 times ...
```

倒计时从 100 递减，间隔恰好 1.000 秒。

**bootanim 实际耗时（内核 kmsg，微秒时间戳）：**

```
14,12575,14294121,-,caller=T1;init: starting service 'bootanim'...
14,12577,14295985,-,caller=T1;init: ... started service 'bootanim' has pid 3127
14,17939,143544320,-,caller=T1;init: Service 'bootanim' (pid 3127) exited with
                                    status 0 oneshot service took 129.248993 seconds
```

**完整时间线（6.18）：**

| 时刻 | 事件 |
|---|---|
| 5.48s | 模块错误集中爆发 |
| 11.398s | HAL 启动、开始第 1 次重试 |
| 14.294s | bootanim 启动 |
| **111.53s** | HAL 注册 `IVibrator/default` 成功 |
| 143.544s | `Service 'bootanim' exited ... took 129.248993 seconds` |
| 144.1s | `sys.boot_completed=1` |

11.4s → 111.53s = **100.13 秒**，与 100 次重试逐秒吻合。

**与 stock 5.15 对照：**

| 内核 | `struct module` 不匹配 | bootanim 耗时 |
|---|---|---|
| stock 5.15 | **0 条** | **21.20 秒** |
| 6.18 | **2434 条** | **129.25 秒** |

多出 **108 秒**。

> **诚实限定**：抓取窗口在 `01:08:42.086`（倒计时 85 次）被截断，所以「100 次 × 1 秒 = 100 秒」是**代码逻辑 + 时间线吻合**的推断，不是日志里逐条数出来的 100 行。但 bootanim 的 129.25s 与 21.2s 的差值、以及 HAL 在 100 秒后才注册成功的时间点，两者互相印证。

### 2.5 已排除的假设：SELinux

**证伪过程**：分别统计 stock 5.15 与 6.18 的 `avc: denied` 数量与种类。

| 内核 | avc denied 条数 | 种类 |
|---|---|---|
| 6.18 | 1819 | 334 |
| stock 5.15 | 1827 | 202 |

**同量级，属版本差异噪音。** 新增的拒绝条目主要是版本属性差异：

| 拒绝 | 条数 |
|---|---|
| `system_server → binderfs_logs_transactions` | 47 |
| `hal_camera → persist_debug_prop` | 41 |
| `vold → sysfs_memory` | 32 |

均与开机卡顿无关——卡顿时段（11.4s ~ 111.5s）内没有任何新增的 avc 拒绝与 audio / sound / snd 相关。

---

## 附：日志文件清单

工作目录：`D:\code\android_kernel_618_for_sm8550\`

| 用途 | 文件 | 大小 |
|---|---|---|
| **6.18 完整启动 dmesg（主证据）** | [`logs/brt/v2-dmesg-99s.txt`](../logs/brt/v2-dmesg-99s.txt) | 1.9 MB |
| **内核 kmsg 流式（bootanim 耗时在这）** | [`logs/brt/v2-kmsg.log`](../logs/brt/v2-kmsg.log) | 22 MB |
| **logcat（vibrator 重试在这）** | [`logs/brt/v2-logcat-now.txt`](../logs/brt/v2-logcat-now.txt) | 16 MB |
| logcat 全量 | [`logs/brt/v2-logcat.log`](../logs/brt/v2-logcat.log) | 14 MB |
| 实时 dmesg | [`logs/brt/v2-dmesg-live.txt`](../logs/brt/v2-dmesg-live.txt) | 2.1 MB |
| dmesg 中途快照 | [`logs/brt/v2-dmesg-mid.txt`](../logs/brt/v2-dmesg-mid.txt) | 1.7 MB |
| **18–145s 事件切片（最适合快读）** | [`logs/brt/phase-18to145.txt`](../logs/brt/phase-18to145.txt) | 496 KB |
| **stock 5.15 对照基线** | [`logs/brt/v2-dmesg-earliest.txt`](../logs/brt/v2-dmesg-earliest.txt) | 1.2 MB |
| 抓取器执行记录 | [`logs/brt/v2-notes.log`](../logs/brt/v2-notes.log) | 5.9 KB |

### 快速复现关键行

```bash
cd D:/code/android_kernel_618_for_sm8550/logs/brt

# ABI 错误总数
grep -ac "must match the kernel's built" v2-dmesg-99s.txt        # → 2434

# 唯一模块数
grep -aoE 'module [A-Za-z0-9_.-]+: \.gnu\.linkonce' v2-dmesg-99s.txt \
  | sed -E 's/module //; s/: \.gnu.*//' | sort -u | wc -l          # → 293

# vibrator 重试
grep -aE 'retry for' v2-logcat-now.txt

# bootanim 耗时
grep -aE "Service 'bootanim'.*took" v2-kmsg.log
```
