# Redmi K70 6.18 临时启动打包教训

2026 年 12 月 16 日，对 Redmi K70（`vermeer`）6.18.67 内核进行了临时启动排查。连续黑屏和重启的主要原因是 boot 打包时使用了错误的第二阶段模块清单，而不是 6.18 内核本身、WSL 或 H 盘挂载故障。

## 结论

- 打包脚本有两个不同用途的模块清单输入。第二个参数必须是原厂 `vendor_dlkm/lib/modules/modules.load`，不能再次传入 `vendor_boot` 下的 `modules.load`。
- 错误清单只有 117 行，生成的 `k618_batch.load` 只有 64 项。正确清单有 409 行，生成的 `k618_batch.load` 有 234 项。
- 错误批次包含 `k618_place.ko`，缺少 `sched-walt.ko`。正确批次包含 `sched-walt.ko`、`tipc.ko`、`xiaomi_touch.ko` 和 `goodix_core.ko`。
- 正确批次与已经通过实机启动的 `walt-fixed-touch-20261215` 批次逐字节一致。问题在输入和打包内容，比较内核提交之前就应先排除这一类差异。
- [build-vermeer-audio.sh](../scripts/build-vermeer-audio.sh) 已增加输入校验。把 `vendor_boot` 的 `modules.load` 作为第二个参数时，脚本现在会直接报错退出。

## 错误过程

打包脚本的调用形式是：

```text
build-vermeer-audio [--rebuild] \
  <vendor_boot lib/modules> \
  <vendor_dlkm modules.load> \
  <odm firmware dir> \
  <init_boot.img> \
  [MiCode archive]
```

出现问题的构建把同一个 `vb-rd/lib/modules/modules.load` 同时用于两个参数：

```text
.../vb-rd/lib/modules \
.../vb-rd/lib/modules/modules.load \
```

正确来源是：

```text
.../vb-rd/lib/modules \
/mnt/h/K70内核模块反编译/vendor_dlkm_lib_modules/modules.load \
```

`vendor_boot` 清单描述的是第一阶段的有限模块集合，`vendor_dlkm` 清单才是第二阶段依赖图的输入。文件名都叫 `modules.load`，但内容、依赖顺序和用途不同。

此前脚本只检查第二个参数存在且非空，因此错误清单也能通过检查并静默生成一个可启动性不完整的镜像。WSL 和 `/mnt/h` 一直可读，H 盘上的正确清单可以正常读取，继续回退内核提交没有解决打包输入错误。

| 输入或产物 | 错误构建 | 正确构建 |
| --- | ---: | ---: |
| 第二个参数的来源 | `vendor_boot/modules.load` | `vendor_dlkm/modules.load` |
| 输入清单行数 | 117 | 409 |
| 生成的 `k618_batch.load` | 64 项 | 234 项 |
| `sched-walt.ko` | 缺失 | 第 193 项 |
| `k618_place.ko` | 第 6 项 | 不包含 |
| 最终批次 | 与已知可用版本不同 | 与已知可用版本逐字节一致 |

## 修复

构建脚本在解析真实路径后、继续打包前拒绝这一输入错误：

```bash
if [ "$STAGE2" -ef "$STOCK/modules.load" ] ||
   [ "$(dirname -- "$STAGE2")" = "$STOCK" ]; then
  echo 'The second argument must be vendor_dlkm/lib/modules/modules.load, not vendor_boot modules.load.' >&2
  exit 2
fi
```

校验已用错误输入实测，返回码为 2。`bash -n scripts/build-vermeer-audio.sh` 通过。

修正后基于 `a9aee1e610ed20717b36c666a1cb80557ef8253c` 构建，标签为 `a9aee1e-vendor-dlkm-walt-20261216`。产物校验如下：

- `boot.img` SHA-256：`8930d3ef205ddf738936f1643f47c6921eefea106d5a63bd7d135ef5a1484b72`
- `k618_batch.load` SHA-256：`55cb1d7117c845a74a2f838d31c4e03049a6325d639b13f3d47345ed68cc8c23`
- 模块符号 CRC 检查覆盖 334 个模块、20,482 个版本化导入，差异为 0

这是针对 `a9aee1e` 的 WALT、触摸和临时启动基线，不包含后续提交中的 Minet 或 Millet 内核模块。不能把这次通过结果直接当成 Millet 功能的实机验收。

## 实机验收

验收只执行 `fastboot boot`，没有向手机分区写入镜像，5.15 系统分区保持不变。修正后的 6.18 镜像进入 Android，ADB 可用，观察到：

- `Linux localhost 6.18.67-4k-g3a182c7628ca-dirty #1 SMP PREEMPT ... aarch64`
- `ro.kernel.version=6.18`
- `sys.boot_completed=1`
- `sched_walt 344064 3 [permanent]`
- 面板启用及 DSC 配置日志正常，Goodix 触摸按下、抬起和双击亮屏事件正常
- 设备从 `Dozing` 成功进入 `Awake`，最终亮屏和触控功能经用户确认正常

截图命令成功或 PNG 文件非空不能证明显示正常。排查中出现过设备已经启动、但截图仍为熄屏黑帧的情况。显示验收必须结合当前 `mWakefulness`、亮屏状态、唤醒后的实际画面或人工确认。

## 后续规则

1. 临时启动始终使用 `fastboot boot`，不刷写、不替换正在使用的 5.15 boot 分区。
2. boot 镜像必须通过仓库内置打包脚本生成，不手工拼接 ramdisk 或绕过模块批处理。
3. 每次构建记录内核提交、两个 `modules.load` 的完整来源、关键环境变量以及产物哈希。只记录提交号不足以复现镜像。
4. 比较两个黑屏结果前，先确认两个 `k618_batch.load` 是否相同。批次不同时，不能把结果归因到内核提交。
5. `VERMEER_SMOKE=1` 只用于基础烟雾测试，它会关闭部分 Vermeer 触摸和功能适配，不能作为最终功能验收配置。
6. 测试 WALT 时明确设置 `VERMEER_WALT=1`，并检查批次中确实有 `sched-walt.ko`、没有误启用 `k618_place.ko`。
7. 黑屏后先保留 rawdump、dmesg、logcat 和启动属性，再检查镜像内模块清单。日志缺失和依赖缺失要分别定位，不能把二者混为同一个故障。
8. 只有在内核提交和完整 boot 输入都一致时，才进行提交级二分。否则先修正打包输入，避免继续消耗实机重启时间。
