# 跟进 Android ACK 6.18 LTS 评估

> 评估日期：2026-12-12
>
> 目标分支：[android17-6.18-lts](https://android.googlesource.com/kernel/common/+/refs/heads/android17-6.18-lts)

## 1. 结论

项目可以跟进 Android Common Kernel 的 `android17-6.18-lts` 分支，但应把升级视为
“内核、模块层和设备适配的整套更新”，不能只替换内核 Image 或只更新部分 `.ko`。

当前工程固定在 ACK 6.18.32 的单一 commit。升级到 ACK 6.18 LTS 需要：

1. 固定目标 LTS commit。
2. 在全新 ACK 源码树上重新应用项目核心适配。
3. 重新编译 GKI、SoC 和 Techpack 等源码模块。
4. 重新核验预编译模块的 KMI、导入符号和 CRC。
5. 重新生成 boot、ramdisk 和模块层。
6. 完成真机启动与硬件回归。

模块化能降低局部更新成本，但不等于模块与内核 ABI 无关。

## 2. 当前状态与目标状态

| 项目 | 当前值 |
|:--|:--|
| 目标 Android 分支 | `android17-6.18` |
| 当前 ACK 快照 commit | `ff4a6c3bb0f471a9dd186293a47b62c83829b97d` |
| 当前内核版本 | `6.18.32` |
| 当前 manifest 来源 | `common-android17-6.18-2026-06` |
| ACK LTS 远端 tip | `3a182c7628ca5d85d08438b5772e0033a5a6b35a` |
| LTS tip 内核版本 | `6.18.67` |
| LTS tip 日期 | 2026-12-07 |
| 需要跨越的稳定子版本 | 35 |

当前固定版本记录在 `provenance/input-sources.json`，manifest 来源记录在
`provenance/kernel-manifest.xml`。

需要注意的是，当前可选同步脚本仍指向
`common-android17-6.18-2026-09`，与 manifest 中的 `2026-06` 不一致。
正常离线构建使用明确的 commit，因此当前构建仍可复现；后续跟进 LTS 时应统一版本来源。

## 3. 分支含义

### 3.1 ACK 与上游 Linux LTS

建议跟踪：

```text
https://android.googlesource.com/kernel/common
branch: android17-6.18-lts
```

不建议直接把上游 `linux-6.18.y` 覆盖到当前 ACK 树。ACK LTS 包含：

- 上游 Linux 6.18 稳定更新。
- Android GKI 配置和补丁。
- Android KMI 与 ABI 管理。
- Android 平台需要的安全及兼容修复。

对应的 Android manifest 分支为：

```text
https://android.googlesource.com/kernel/manifest
branch: common-android17-6.18-lts
```

该 manifest 将 `kernel/common` 指向 `android17-6.18-lts`。

### 3.2 发布时仍应固定 commit

LTS 是持续移动的分支。开发分支可以持续跟随，但正式构建应固定经过验证的 commit：

- `lts-track` 用于吸收 LTS 更新。
- `release` 固定到已验证的 LTS 快照。
- 构建脚本、manifest、工具链和模块输入均记录准确的 commit。

截至本次评估，远端已有 `6.18.33_r00` 和 `6.18.39_r00` 等 ACK 标签，但未发现
`android17-6.18.67_r00` 标签。若需要 6.18.67，应固定 LTS 分支上的准确 commit。

## 4. 模块并不独立于内核 ABI

### 4.1 当前模块层

项目在 boot ramdisk 中增加 `/lib/modules` 模块层，并在设备原有 ramdisk 之后解包。
同名模块文件和加载清单会覆盖设备原有内容。

模块来源包括：

- 本项目的 GKI 模块。
- 本项目重新编译的 SoC 和 Techpack 模块。
- 触摸、音频、相机等设备模块。
- 来自 18 Pro Max 固件的部分预编译 6.18 模块。

预编译模块会经过导入符号和 CRC 检查，必要时使用 `CRC_OVERRIDE` 修正
`__versions` 条目。

### 4.2 ABI 约束

`.ko` 至少受以下因素约束：

- 内核模块 `vermagic`。
- `struct module` 等内部结构的布局。
- 导出符号集合。
- `CONFIG_MODVERSIONS` 符号 CRC。
- 模块依赖关系。
- 模块签名与加载策略。

项目曾实测把 5.15 vendor 模块加载到 6.18 内核，结果整个音频/SPF 模块栈因
`.gnu.linkonce.this_module section size must match` 失败。这证明“打包成模块”不能绕过
不同内核版本之间的 ABI 变化。

### 4.3 KMI 能保证的边界

如果 vendor 模块只使用同一 Android KMI 中承诺稳定的符号，理论上有机会跨 LTS
子版本继续加载，无需全部重新编译。

但本项目还依赖项目内 SoC/Techpack 模块的私有导出关系，并使用了按模块逐项检查的
预编译 18 Pro Max 模块。因此不能仅凭“都在 android17-6.18”判断兼容，必须重新核验。

## 5. 为什么必须重新应用 k618_ports.py

`k618_ports.py` 不是可选工具，而是项目把核心适配写入 ACK 源码树的方式。

构建时 `k618_gki.sh` 会在 ACK 源码目录执行该脚本。更换 ACK commit 后，构建工作区
得到的是新的、未包含项目改动的源码树，因此必须重新执行适配。

### 5.1 涉及的改动是内核核心

`k618_ports.py` 修改的内容直接编译进内核 Image，包括：

- CPU idle 和 PSCI 路径。
- EROFS 解压工作线程。
- Binder 调试与分配路径。
- loop 工作队列。
- sync_file。
- 内存回收、rmap、OOM 和 kswapd。
- CPU scheduler、idle 和新任务放置。
- zram。
- initramfs 解包逻辑。
- Android vendor hooks 相关调用位置。

如果不重新应用，构建仍可能成功，但得到的是“新版 ACK 内核 + 缺少本项目核心适配”
的不同产品，而不是一次版本升级。

### 5.2 脚本使用严格的源码锚点

脚本对目标代码使用精确文本匹配，并检查预期出现次数。例如：

- 插入某段代码时，旧上下文必须唯一存在。
- 替换某段代码时，匹配数量必须符合预期。
- 部分改动会验证是否已经应用，以保持幂等。

LTS 修改同一区域后，脚本可能报：

- 目标文本不存在。
- 目标文本出现次数不符。
- 插入点已被 LTS 重构。
- 原项目改动已部分进入上游，需要删除或调整本地改动。

因此“重跑”包含两层含义：

1. 在新 ACK 树上重新应用项目改动。
2. 对失败项逐项适配 LTS 的新代码结构。

不代表每一项都必须重写。大部分上下文没变的改动可以继续直接使用。

### 5.3 不能复制旧版文件覆盖新版

不能把 6.18.32 的 `mm/vmscan.c`、`kernel/sched/fair.c` 等直接覆盖到 6.18.67。
这样会回退 35 个稳定子版本中的修复，产生危险的新旧混合源码树。

正确方式是：

- 以最新 LTS 文件为基础。
- 重新插入项目改动。
- 解决文本或逻辑冲突。
- 重新编译和验证行为。

如果未来把 `k618_ports.py` 改为维护 Git commit，对应工作会变成把项目 commit rebase
到 LTS 并解决冲突。语义仍然是重新应用和验证核心改动。

## 6. 为什么还必须重新编译模块

### 6.1 源码模块

GKI、SoC 和 Techpack 模块需要针对新内核的：

- 头文件。
- 函数签名。
- 宏和结构体。
- 导出符号。
- 符号 CRC。
- 内核配置。

重新编译。

ACK LTS 的 UFS、DRM、MM、cpufreq 等修复可能改变项目模块依赖的内部接口。即使模块
代码本身不改，也可能需要重新编译或适配。

### 6.2 预编译模块

18 Pro Max 的预编译模块必须重新检查：

- 每个导入符号是否仍然存在。
- 提供符号的是内核还是另一个模块。
- 符号 CRC 是否仍然一致。
- `modules.dep` 是否能完整解析。
- 模块初始化顺序是否仍然成立。

建议使用的检查包括：

- `kernel-6.18/k618_kmi_check.py`
- `kernel-6.18/k618_madrid_load.py`
- `kernel-6.18/k618_stage_crc.py`
- `scripts/verify.py`

当前验证结果只证明 6.18.32 快照中的模块关系成立。它不证明 6.18.67 自动成立。

## 7. 什么情况下可以只更新模块

只有同时满足以下条件时，才适合只发布模块层更新：

1. 运行中的内核 Image 不更新，或更新后仍保持相同 ABI。
2. 新模块与运行内核的 release、KMI 和符号 CRC 完全匹配。
3. 模块依赖闭包全部满足。
4. 不需要任何核心 Kernel Image 修复。
5. depmod 和实机加载验证通过。

以下内容通常无法通过单独更新 `.ko` 获得：

- VFS 和文件系统核心修复。
- 内存管理修复。
- 调度器核心修复。
- 安全子系统修复。
- 网络核心修复。
- initramfs 行为。
- 内核内置的 KernelSU/SUSFS。
- GKI KMI 更新。

因此 ACK LTS 的多数稳定修复仍要求更新完整 boot 镜像。

## 8. 推荐升级流程

### 8.1 建立跟踪分支

从当前稳定版本建立独立分支，例如 `lts-track`。不要直接在发布分支上持续移动 ACK 版本。

### 8.2 解析并固定 LTS 快照

使用：

```text
common-android17-6.18-lts
```

初始化 manifest，记录解析后的：

- `kernel/common` commit。
- 工具链 commit。
- Rust、bindgen、pahole 和 build-tools 版本。
- GKI common-modules commit。
- manifest 中其他与构建相关项目的 commit。

开发分支可以跟随分支名，构建输入必须固定到 commit。

### 8.3 更新项目输入

后续实施时需要同步调整：

- `provenance/input-sources.json` 中的 ACK commit。
- `provenance/kernel-manifest.xml` 的分支和固定 revision。
- `kernel-6.18/k618_setup.sh` 中的 manifest 分支。
- 工具链和其他构建输入 revision。

### 8.4 在全新构建根目录中重建

不要复用旧 6.18.32 输出目录。使用新的 `BUILD_ROOT`，确保：

- ACK 源码是新 checkout。
- 旧 `Module.symvers` 不会混入。
- 旧 `.ko` 和 ramdisk 不会被误用。
- 构建缓存不会掩盖 API 变化。

### 8.5 重新应用项目适配

依次处理：

1. `k618_ports.py` 的 ACK 核心适配。
2. `k618_fix618.py` 的 SoC/vendor 源码 API 适配。
3. Techpack 和音频、相机、触摸等模块的编译错误。
4. 因 LTS 重构而失效的精确文本锚点。

对于每个冲突，应以新版 LTS 为基线，不要整文件回退。

### 8.6 重新编译全部模块

至少包括：

- GKI 内置和外部模块。
- SoC 模块。
- Qualcomm Techpack 模块。
- 触摸和 THP。
- 音频。
- 相机。
- ToF。
- CS35L41。
- RPC/EVA。

### 8.7 重新核验 ABI

必须在打包前确认：

- 所有源码模块使用新内核的 `Module.symvers` 构建。
- 预编译模块的 ABI/CRC 检查通过。
- `depmod` 没有未解析依赖。
- 没有因启用 force-load 而掩盖错误。

### 8.8 生成完整安装包

重新生成：

- 内核 Image。
- initramfs/模块层。
- `boot.img`。
- AnyKernel3 ZIP。
- SHA256SUMS。
- 验证结果 JSON。

### 8.9 真机回归

至少验证：

- bootloader 阶段和第一帧显示。
- 开机动画与 `sys.boot_completed=1`。
- 触摸、指纹和面板事件。
- 音频、扬声器和振动。
- Wi-Fi、移动网络和蓝牙。
- 相机与相关电源域。
- 充电、热管理和 suspend/resume。
- KernelSU/SUSFS。
- boot 失败后的回退路径。

## 9. 风险排序

| 风险 | 影响 | 应对 |
|:--|:--|:--|
| ACK 核心代码重构导致 `k618_ports.py` 锚点失效 | 核心适配未完整应用 | 逐项修正锚点并检查最终 diff |
| KMI 或导出 CRC 变化 | 预编译模块拒绝加载 | 重跑 ABI/CRC 检查，必要时重编替换 |
| 内部头文件变化 | SoC/Techpack 编译失败 | 以新内核为基线适配 vendor 源码 |
| 预编译模块依赖私有符号 | 只升级内核后设备功能缺失 | 检查依赖闭包，不盲目保留旧模块 |
| 设备 vendor 用户态依赖旧行为 | HAL 或启动流程卡住 | 真机启动矩阵和日志验证 |
| 直接覆盖旧文件 | 回退 LTS 修复并引入隐性错误 | 只重放项目改动，不覆盖整文件 |
| 跟踪移动分支 | 构建不可复现 | 发布固定 commit，定期更新验证快照 |

## 10. 最终判断

跟进 `android17-6.18-lts` 是正确的技术方向。它保持 Android 17 / GKI 6.18 KMI 语境，
同时吸收 Linux 6.18 稳定更新和 Android 平台修复。

但当前项目不是“内核固定无法升级”，也不是“模块化后可以无条件热更新”。实际约束是：

- 当前构建为了可复现而固定到 6.18.32。
- 项目核心适配直接修改内核源码，必须随 ACK 基线重放。
- 源码模块必须针对新内核重新编译。
- 预编译模块必须重新通过 KMI、符号和 CRC 验证。
- ACK LTS 的核心修复通常需要完整 boot 更新，不能只换 `.ko`。

推荐采用双轨维护：

1. 持续跟踪 ACK 6.18 LTS。
2. 每个发布版本固定到经过完整验证的 LTS commit。
3. 内核 Image、ramdisk、模块层和设备适配作为同一产品版本发布。
