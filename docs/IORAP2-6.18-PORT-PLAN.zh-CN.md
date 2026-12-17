# IORAP2 移植与验证计划

## 现场与兼容性结论

- 2026-12-16 已在连接的 vermeer（23113RKC6C，HyperOS OS4.0.2.0.XNKCNXM）复现原件加载失败。H:/modko-main/ko/iorap2.ko 执行 insmod 返回 Exec format error，/dev/iorap_dev 仍不存在，persist.sys.stability.PrereadEnable 为 true。
- 原件 vermagic 为 6.18.21-android17-5-maybe-dirty-4k，目标内核为 6.18.67-4k-g3a182c7628ca-dirty。目标 ACK KMI generation 为 6，原件标记 generation 5。目标启用 CONFIG_MODVERSIONS=y。原件 89 个导入里有 30 个 CRC 与目标 Module.symvers 不同，其中包括 module_layout，没有缺失符号。
- 原件和目标 struct module 大小都是 1664 字节，但仍无法通过目标的 CRC 校验。本次不批量改写 CRC，改用目标 6.18.67 的头文件和 Module.symvers 重编译。

## PR 参考

- PR 62 接入 HyperOS IORAP2 V3 ABI、原生 iorapd 路径和基础测试。https://github.com/fanziyun/Sailboat_kernel_5.15/pull/62
- PR 66 在 V3 之外增加旧式预读 ABI。其说明记录了 OS3.0.307 的旧格式真机回归，并注明 OS4 尚未真机复测。https://github.com/fanziyun/Sailboat_kernel_5.15/pull/66
- PR 68 改默认内建及 companion 的启用策略。此处先移植驱动并验证，不照搬 5.15 的默认启动改动。https://github.com/fanziyun/Sailboat_kernel_5.15/pull/68

## 6.18 移植方案

1. 以 PR 66 的双 ABI 驱动为基线，保留原厂 V3 命令、旧式预读格式、/dev/iorap_dev 和 /proc/iorap_node/collect。
2. 按目标 include/trace/hooks/mm.h 适配回调。6.18.67 提供 android_vh_filemap_read 和 android_vh_filemap_map_pages，后者增加 orig_start_pgoff 参数。目标树没有 PR 源码使用的 android_vh_page_cache_miss，页范围采集由 filemap_map_pages 的 first_pgoff/last_pgoff 完成。
3. 以当前 out-gki 配置和 Module.symvers 构建外部模块，检查 vermagic 和所有符号 CRC。默认不加入镜像；使用 IORAP2=1 的整包构建会把它加入 second-stage batch。
4. ROM 未提供 iorap_dev 的 ueventd 规则，驱动注册节点后 SELinux 标签为 lb_device，初始属主权限为 root:root 0600。KernelSU post-fs-data 动作设置为 system:root 0600，让 ROM 的 iorapd 可访问。
5. 真机验证节点、属主/属组/模式/SELinux 标签、V3 版本查询、旧式和 V3 size/read ioctl、采集/清除及冷启动预读；观察 iorapd 状态和重启计数。

## 验收与回滚

- 构建验收要求 k618_stage_crc.py 的版本化导入无 CRC mismatch，modinfo 显示目标 6.18.67-4k vermagic。
- 真机验收要求 /dev/iorap_dev 存在且 iorapd 不再因 errno=2 退出，5 分钟内无新的重启循环，旧式与 V3 ioctl 回归通过。
- 回滚时从模块加载清单移除新模块并重启，不改动 iorapd 服务定义，也不批量放宽 SELinux 策略。

## 已完成验证

- 目标 ACK 6.18.67 外部模块构建通过；k618_stage_crc.py 检查 56 个版本化导入，0 个 CRC 不匹配，0 个无提供者。产物 vermagic 为 6.18.67-4k-g3a182c7628ca-dirty SMP preempt mod_unload modversions aarch64。
- 2026-12-16 真机临时加载通过。手动设置 system:root 0600 后，iorapd 报告 Driver version 3.0.0、LbReadaheadV3 Ready!，服务状态为 running。
- PR 66 的设备 smoke 在真机分别通过 sequential 和 real-timing 记录、旧式/V3 ABI、generation 与 invalidation 测试。
- 2026-12-17 手动重封装的 Vermeer P0-E 临时镜像已验证模块自动加载及服务稳定运行。
- 2026-12-17 Vermeer 专用入口增量构建通过，337 个模块的 20,636 项版本化导入全部匹配。使用 fastboot boot 临时启动 6.18.67，批次第 192/237 项成功加载 iorap2，节点为 system:root 0600，iorapd 报告 V3 Ready，系统启动完成。

## Vermeer 打包和后续工作

在原有 `bash scripts/run-limited.sh build-vermeer-audio` 命令前设置 `IORAP2=1 VERMEER_WALT=1`。增量和 `--rebuild` 两条路径均编译模块，并在交付前检查模块及加载清单。首次从旧版 KSU 缓存升级时使用 `--rebuild` 更新节点权限规则。

## 真机验证前提

该版 HyperOS 在 `/product/etc/build.prop` 中将 `persist.sys.stability.PrereadEnable` 默认设为 `false`。测试机此前安装的 Sailboat 附加模块（一）`abk_runtime_tunables` v0.27.0 在 `state/iorap2.preread-original` 中保存了原值 `false`，其日志记录了 `iorap-native.sh` 成功启用开关。禁用模块后，持久化属性仍为 `true`。

本次启动日志显示，Android init 根据 `/system_ext/etc/init/init.launch_boost.rc` 中的属性规则启动了 `iorapd`。项目通过 KernelSU 的 `post-fs-data` 动作设置节点权限。`IORAP2=1` 只控制驱动构建和打包。已验证的 V3 握手和服务稳定性不能证明默认关闭时会自动开启预读，也不能证明应用预读已命中。

## 待办（延期）

- 无 Root 路径待验证。使用 `WITH_KSU=0 WITH_SUSFS=0 IORAP2=1`，仅更换 `boot.img`，保持 SELinux Enforcing，检查节点权限、原厂服务访问和应用实际预读。
- 临时开启方案待研究。从原值 `false` 和 `true` 分别测试。仅在驱动就绪后为本次启动启用预读，并确认 Framework 初始化时读到有效值。避免写入持久化属性，验证驱动失败、异常断电和换回其他内核后均保留用户原值。
- P2 权限管理与可选 KernelSU 附加模块留待后续开发。当前 KSU 构建即使关闭 IORAP2 也会注入节点权限规则。后续检查功能开关、缓存复用、模块禁用及卸载后的权限和属性，避免遗留配置。
