# ACK 6.18 LTS 升级复盘

2026-12-12 在 Redmi K70（`vermeer`）上将 ACK 6.18.32 升到 6.18.67。最终通过 `fastboot boot` 进入 Android，KernelSU GKI 和 SUSFS 同时启用。无线 ADB 取得 root 后连续抓取了 30 秒内核日志，项目的 `rawdump` 日志通道也已启用。有线 ADB 仍会掉线。 [启动记录](../logs/ack-6.18-lts-worktree/usb-diag-20261212/boot-vermeer-touch-ksu-susfs/phone-fastboot.log) · [内核日志](../logs/ack-6.18-lts-worktree/usb-diag-20261212/boot-vermeer-touch-ksu-susfs/wifi-dmesg.log)

## 基线与模块兼容性

| ACK 基线 | 来源 | KMI generation |
| --- | --- | --- |
| 6.18.32（`ff4a6c3bb0f4`） | `common-android17-6.18-2026-06` 月度快照 | 5 |
| 6.18.67（`3a182c7628ca`） | `android17-6.18-lts` | 6 |

两份源码的 `BRANCH` 都是 `android17-6.18`。这次同时跨了 KMI generation，旧模块要以新内核实际导出的符号、类型布局和 CRC 为准。Android GKI 的 KMI 承诺针对同一代际的符号清单及相关类型。项目的 SoC、Techpack 和预编译模块之间还有项目自己的导出与依赖关系，需要按最终打包组合核对。 [6.18.32 ACK 配置](https://android.googlesource.com/kernel/common/+/ff4a6c3bb0f471a9dd186293a47b62c83829b97d/bazel/constants.scl) · [6.18.67 ACK 配置](https://android.googlesource.com/kernel/common/+/3a182c7628ca5d85d08438b5772e0033a5a6b35a/bazel/constants.scl)

新基线也改变了内核源码和运行行为。项目重跑了 `k618_ports.py`，把内建的内存管理、调度、initramfs 等适配应用到新源码，并将 USB 的对照修正纳入该脚本。最终镜像里 334 个模块的 20,294 个版本化导入都有提供方，CRC 全部匹配。驱动加载后的 USB 枚举、触控报点和休眠唤醒由各自的驱动与固件交互决定，真机日志仍然是这些行为的依据。 [适配记录](../logs/ack-6.18-lts-worktree/usb-diag-20261212/build-lts-usb.log) · [打包校验](../logs/ack-6.18-lts-worktree/usb-diag-20261212/pack-vermeer-ksu-susfs-retry.log)

## USB 枚举与 ADB

6.18.32 对照机在 Windows 上正常完成 USB 配置。6.18.67 的早期试包中，设备端 `rawdump` 与 Windows ETW 用于对照 EP0 控制传输。Windows 收到 Microsoft OS 1.0 Extended Compat ID 的 16 字节头后报描述符校验失败，枚举停在这里。 [6.18.32 基线](../logs/ack-6.18-lts-worktree/usb-diag-20261212/baseline-61832-identity.txt) · [失败的 Windows ETW](../logs/ack-6.18-lts-worktree/usb-diag-20261212/windows-etw-enumeration.txt)

将该描述符改用 gadget 的标准 EP0 请求发送后，Windows 接着读到了完整的 40 字节描述符，并完成设备枚举和 `SET_CONFIGURATION`。两个 ACK 快照的 `composite.c` 都已有专用请求 `os_desc_req`。这次 A/B 对照定位到了传输路径，具体引入行为变化的上游提交尚未查明。最终镜像中有线 ADB 能连上，但随后仍会掉线。 [修正后的 Windows ETW](../logs/ack-6.18-lts-worktree/usb-diag-20261212/ep0-standard-req-windows-enumeration.txt) · [最终内核日志](../logs/ack-6.18-lts-worktree/usb-diag-20261212/boot-vermeer-touch-ksu-susfs/wifi-dmesg.log)

## 触控与双击亮屏

K70 旧触控补丁已经验证过主屏通知、原机触控配置及唤醒后恢复正常报点模式的重要性。6.18.67 早期试包里替换的 Goodix 驱动缺少完整的 K70 适配。沿用旧补丁的做法，在 probe 和 resume 后发正常模式命令，恢复了亮屏和唤醒后的触点上报。 [K70 旧触控记录](TOUCH-NOTIFIER-TRACE.zh-CN.md) · [正常模式对照构建](../logs/ack-6.18-lts-worktree/usb-diag-20261212/build-vermeer-normal-mode.log)

双击亮屏还依赖息屏手势与 ROM 的 TouchFeature 接口。最终从 MiCode `popsicle-w-oss` 重编 `goodix_core` 和 `xiaomi_touch`，恢复主屏通知、触控 ID 0、`KEY_WAKEUP` 与 ROM 使用的 520 字节数据结构，沿用原机控制器配置和固件。用户在该触控试包上目测双击亮屏恢复。随后启用 KernelSU 和 SUSFS 的镜像沿用了同一模块层，确认了 Goodix 加载，尚未重复做手势手测。 [MiCode 源码](https://github.com/MiCode/Xiaomi_Kernel_OpenSource/tree/c286ab85f4982c9b5967e18405f4e2da0332ce4d) · [触控试包校验](../logs/ack-6.18-lts-worktree/usb-diag-20261212/pack-vermeer-touch-rom520.log)

## 为什么 5.15.78 的模块能搭配 5.15.227

从 K70 的原厂 `vendor_boot` ramdisk 读到，`arm_smmu.ko`、`bwmon.ko`、`clk-rpmh.ko` 和 `qcom_glink.ko` 的 `vermagic` 都是 `5.15.78 SMP preempt mod_unload modversions aarch64`，其中 `arm_smmu.ko` 有 `__versions` 符号版本表。设备记录里的原厂内核是 `5.15.227-android13-8-gf8168587f2fe`。 [原厂内核记录](HANDOFF-618-BOOT.zh-CN.md)

用 ADB 在这台 K70 的 `5.15.220-ChirunoNeko-261027000730-Dev` 上复查，运行中的 `qcom_glink` 与 `/vendor_dlkm/lib/modules/qcom_glink.ko` 的 Build ID 一致。该文件的 `vermagic` 标为 `5.15.78`，有 93 个版本化符号导入。真机的 `CONFIG_MODVERSIONS=y`，`CONFIG_MODULE_FORCE_LOAD` 关闭，`TAINT_FORCED_MODULE` 为 0。

启用 `CONFIG_MODVERSIONS` 时，带符号版本表的模块走 `same_magic()`，跳过 `vermagic` 开头的 kernel release，再比较后面的标志。模块导入的符号继续接受各自的 CRC 检查。因此只要设备所用的接口和结构在这条 5.15 内核线里保持兼容，模块就可以跨小版本复用。这是加载器的标准行为。6.18.67 的加载器也保留了同样的规则，同代且兼容的 6.18 模块同样可以跨小版本复用。 [Linux 5.15.227 加载器](https://github.com/gregkh/linux/blob/v5.15.227/kernel/module.c#L1249-L1319) · [ACK 6.18.67 加载器](https://android.googlesource.com/kernel/common/+/3a182c7628ca5d85d08438b5772e0033a5a6b35a/kernel/module/version.c)

## 后续跟进 LTS

构建时 `k618_gki.sh` 已会自动调用 `k618_ports.py`，`k618_timg.sh` 会核对最后打包的模块 CRC。同代 LTS 更新可以直接重放现有适配、自动构建，并在兼容性检查通过时复用预编译模块。只有上游改到了适配位置、模块接口或设备运行行为，才需要手工调整相应部分。

1. 跟踪 ACK 的 `android17-6.18-lts`，构建固定到具体 commit，同时记录 KMI generation 和工具链。
2. 每次换基线重跑 `k618_ports.py`。以新内核为准编译受影响的模块，用新 `Module.symvers` 核对实际打包模块的依赖与 CRC。
3. 用 `fastboot boot` 先确认 Android 启动，再复测有线 ADB 枚举与重连、亮屏触控、唤醒后触控和双击亮屏。以通过这些实测的快照作为发布基线。
