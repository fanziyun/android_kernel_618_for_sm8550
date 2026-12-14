# Redmi K70 的 6.18 音频和相机

此方案只用于 Redmi K70（`vermeer`）。它新增独立的临时引导镜像，不改变小米 13 Pro 的默认构建或安装包。

原厂 5.15 的音频模块不能装入本项目的 6.18 内核。这里复用现有 Techpack 构建脚本，重编 Qualcomm 音频模块、`btpower` 和 `bt_fm_slim`，然后仅在独立的源码副本中把 `machine_dlkm` 的 TDM 链路接到 K70 的两颗 AW2113。AW882xx 来自 [MiCode 的 vermeer 音频树（固定提交）](https://github.com/MiCode/vendor_qcom_opensource_audio-kernel/tree/47198985a9dababcc8365772cddbc5fcfdd6b63e)，按 6.18 API 适配后重编；功放配置从同一 K70 ROM 的 ODM 固件目录读取。不需要原厂 5.15 音频模块或反编译产物。

[音频加载清单](../kernel-6.18/k618_vermeer_audio.load) 在板级模块加载后执行。即便只播外放，设备树中的 stub、DP 音频和蓝牙 SLIMbus 链路也要有对应的 DAI，否则 ASoC 会延迟注册整张声卡。这里的 `stub_dlkm` 是实际的 Qualcomm codec 驱动，不是伪造 `card_state` 的诊断模块。

K70 ROM 的 `audioadsprpcd` 通过旧版 FastRPC ABI 加载智能功放的 DSP 插件。构建时用 [k618_rpc515.sh](../kernel-6.18/k618_rpc515.sh) 将兼容驱动重编为 6.18 的 `frpc-adsprpc.ko`，随音频批次加载。启动后可检查 `/dev/adsprpc-smd-secure`，并在首次媒体播放时确认 `capi_cirrus_sp.so` 成功打开。

## 构建临时镜像

先按[依赖准备](PROVENANCE.zh-CN.md#acquire)准备工作区。以下四个输入来自同一套 **K70** ROM。示例中，各分区已提取到 `$HOME/Color17_vermeer`。升级 ACK 后，用新快照的 `BUILD_ROOT` 加 `--rebuild` 重新应用 `k618_ports.py`，然后编译 GKI、SoC、Techpack 和 K70 板级模块。

```bash
rom="$HOME/Color17_vermeer"
WITH_KSU=0 VERMEER_SMOKE=1 VERMEER_TAG=lts-smoke \
  bash scripts/run-limited.sh build-vermeer-audio --rebuild \
  "$rom/vb-rd/lib/modules" \
  "$rom/romx/vendor_dlkm_a/lib/modules/modules.load" \
  "$rom/super/odm/firmware" \
  "$rom/init_boot.img"
```

构建固定的 MiCode 源码归档前会核对 SHA-256。已有音频归档时，可把路径作为第五个参数。上述命令生成 `dist/vermeer-audio/lts-smoke/boot.img` 和 `boot.sha256`。`VERMEER_SMOKE=1` 省略 K70 触控驱动，便于验证基本启动。实机试用前先确认 `fastboot getvar product` 返回 `vermeer`，然后用 `fastboot boot dist/vermeer-audio/lts-smoke/boot.img` 临时启动。

去掉 `WITH_KSU=0 VERMEER_SMOKE=1` 可构建带 KernelSU、SUSFS 和 K70 触控的镜像。触控驱动随当前 ACK 编译，离线时可用 `VERMEER_TOUCH_ARCHIVE` 指定固定的 MiCode 触控源码归档。

设置 `VERMEER_TAG=display-test` 时，产物写入 `dist/vermeer-audio/display-test/`。使用 `CONT_SPLASH=0` 可让 DSI 走完整的面板初始化，用 `BL_LEVEL` 可指定完整初始化时的 DCS 亮度，默认 `0` 由面板与背光配置决定。

需要抓开机日志时，在构建命令前加 `LOG_PART=rawdump`。镜像启动时，`k618_probe` 在 UFS 的 `rawdump` 分区可用后写入 Linux 内核日志。重启回可用系统后，可用 `k618_ph_read.sh` 读取记录。构建时省略 `LOG_PART`，K70 音频试用镜像默认关闭分区日志。

## 首次试机时重建相机 GPU 缓存

相机模块随临时镜像加载。这套 K70 ROM 留下的旧 `gpukernelcache.qti.aisw` 曾在 6.18 下导致相机服务在 `libSNPE.so` 中崩溃。R5 的预览、切镜和录像测试使用的是在 6.18 下重建的缓存。

临时启动 6.18 并解锁后，先关闭所有使用相机的应用。运行 `adb shell`，再运行 `su` 进入手机的 root shell，执行以下命令保留旧缓存。若 `.pre-k618` 已存在，保留该备份，直接验证当前缓存或按下文回滚。

```sh
(
    set -eu
    cache=/data/vendor/camera/gpukernelcache.qti.aisw
    backup=${cache}.pre-k618
    [ "$(getprop ro.product.device)" = vermeer ]
    case "$(uname -r)" in 6.18.*) ;; *) exit 1 ;; esac
    [ ! -e "$backup" ] && [ ! -L "$backup" ] || exit 1
    [ ! -L "$cache" ] || exit 1
    am force-stop --user 0 com.android.camera
    if [ -e "$cache" ]; then
        [ -f "$cache" ]
        mv "$cache" "$backup"
    fi
    setprop ctl.restart vendor.camera-provider
)
```

相机服务重启后，在手机上打开相机，让预览持续几秒。检查预览持续出帧并确认新缓存已生成。用以下命令查看缓存和算法初始化日志，确认本次打开相机对应的 `ALGO_IE_Init` 返回 `0`。

```sh
ls -l /data/vendor/camera/gpukernelcache.qti.aisw
logcat -d -t 2000 -s MIALGO | grep ALGO_IE_Init
```

如需恢复旧缓存，重启回原厂内核并关闭所有使用相机的应用，在 root shell 运行以下命令。恢复后 `.pre-k618` 会移回原路径。

```sh
(
    set -eu
    cache=/data/vendor/camera/gpukernelcache.qti.aisw
    backup=${cache}.pre-k618
    [ "$(getprop ro.product.device)" = vermeer ]
    [ -f "$backup" ] && [ ! -L "$backup" ] || exit 1
    [ ! -e "$cache" ] || [ -f "$cache" ]
    [ ! -L "$cache" ]
    am force-stop --user 0 com.android.camera
    mv -f "$backup" "$cache"
    restorecon "$cache"
    setprop ctl.restart vendor.camera-provider
)
```

## 2026-12-14 原厂相机对照结果

### 原厂取景框花屏和旧画面闪回

高通页表驱动解除映射时会记录需要刷新地址转换缓存的私有标记。5.15 的 `iommu_iotlb_sync()` 只要有回调就会调用它。6.18 还要求通用的 `gather` 中有有效地址范围。高通驱动只设了 `deferred_flush`，没有填范围，导致同步被跳过。相机复用同一个设备地址时，硬件仍可能访问上一帧的物理内存，表现为局部绿条、色块或短暂闪回先前的视角。

[适配脚本](../kernel-6.18/k618_fix618.py) 在 `arm-smmu.c` 中把实际解除映射的长度 `ret` 加入非排队的 `gather`，由内核在一次 DMA 解映射结束时统一刷新。排队路径仍按原机制处理。合入后要用上面的 `--rebuild` 重编 SoC 模块，复用先前编译的模块会漏掉修复。保留原厂人脸、防抖和动态帧率设置。

用 `fastboot boot` 临时启动 `camera-iotlb-20261213`。手机加载的 `arm_smmu.ko` Build ID 为 `79d08ef6fe22b910ac28358647afa1f309c0e660`。对照版 `camera-fastrpc-llc-20261213` 已包含 SOF 和部分 FastRPC LLC 改动，仍可复现。两版打包模块中仅 `arm_smmu.ko` 的可执行代码不同。两次构建的内核镜像及实拍场景也有差异。

在 ICP 域中，统计长度为 `0x256000` 的预览缓冲区复用同一 IOVA 并更换物理首地址的情况。旧 6.18 三轮中 726/1438 次在复用前未见 TLBI，修复版为 0/1068。修复版前两轮跟踪有覆盖，第三轮完整记录 312597 个事件，396 次换绑前均已刷新。跟踪能确定刷新顺序，不能直接读取硬件实际使用的物理页。

### 取景画面验证

拍照模式交替点击 0.6× 和 1×，目标间隔分别为 450 ms（20 次）和 210 ms（40 次）。按按钮实际高亮的时刻对齐。绿条统计覆盖整段录屏的取景区域。旧画面闪回只统计最后选中 1× 后 0.5 至 2.5 秒内，静物相对首帧的倍率从至少 0.95 跌到低于 0.90 的次数。

| 内核 | 轮数 | 绿条帧数 | 稳定后旧画面闪回次数 |
| --- | ---: | ---: | ---: |
| 原厂 5.15 | 2 | 0 | 0 |
| 旧 6.18 | 3 | 16 | 11 |
| 修复版 6.18 | 3 | 0 | 0 |

旧版两次 450 ms 测试分别有 6、10 帧绿条和 6、5 次闪回，210 ms 那轮未复现。修复版三轮稳定窗口的 216 帧均可匹配。追加一轮拍照测试确认 20 次切换，735 帧未检出绿条，稳定窗口内 72 帧的相对倍率为 0.99964 至 1.00011。

固定倍率录像时，在录屏第 2 至 12 秒取景区每隔一个像素采样。绿色分量比红、蓝分量都高出 100 以上的采样点超过 100 个时记为异常。三版各检查 601 帧，旧 6.18 有 461 帧达到阈值，5.15 和修复版均为零。另在修复版录像待机界面确认 10 次有效切换，未见绿条。最后回到 1× 半秒后至录屏结束，取景区相邻帧平均亮度变化最大为 0.38（满量程 255）。

### 12 月 14 日重新打包复测

使用 `build-vermeer-audio` 复用已重编的 SoC 模块，生成 `camera-iotlb-20261214/boot.img`。镜像 SHA-256 为 `7378784623ff2d2c0c4ab798c5d0f9f10a01ca912e6f417306bd3812e2e01d8e`。临时启动后已核对 SMMU 模块 Build ID，系统枚举 10 个摄像头。原厂拍照模式确认 20 次切镜，736 帧录屏未检出绿条，回到 1× 后稳定窗口的 73 帧均可匹配，未出现旧画面闪回。

[录像帧间隔问题](VERMEER-CAMERA-FRAME-INTERVAL.zh-CN.md)单独跟踪，延后处理。

### FastRPC 系统缓存属性的构建修正

早期构建在编译 GKI 时修改了高通页表头文件，随后 SoC 构建恢复了源码，导致 `IOMMU_SYS_CACHE` 和 `IOMMU_SYS_CACHE_NWA` 仍为零。此前的实机测试无法验证完整的 LLC 属性传递。

[构建补丁](../kernel-6.18/k618_fastrpc_dma.py) 在 GKI 编译前把 FastRPC 私有 DMA 属性位 14、12 分别转换为 IOMMU 位 6、7。在 SoC 源码恢复后、编译 `qcom_iommu_util.ko` 前，补丁再设置高通页表使用的标志。首次应用时请用 `build-vermeer-audio --rebuild`。增量构建会检查两处源码和对应编译产物的时间戳，发现缺失或过期时提示重编。

完整构建生成 `camera-llc-review-20261214/boot.img`，SHA-256 为 `4a394a37eeb9d91be86ab26b678bfcaac87ee987f7ce654c23d93c9fa4e5b128`。334 个模块的 20294 个版本化导入全部匹配，镜像内外两份内存盘一致。反汇编确认通用 DMA-IOMMU 路径转换了这两个属性，高通页表代码也读取了对应的位。该镜像尚未实机验证。

### 相机服务崩溃的证据边界

旧版一次冷启动复现 CDSP domain 3 通知、FastRPC 调用返回 0x8000040d、同线程 SIGSEGV。另一次有 libSNPE.so +0xa67ae8 回溯。修复版先后 20 次打开和退出成功，最近一次录像后四轮 PID 2742 不变，均枚举 10 个设备。现有跟踪不能证明每次远端异常均由漏刷新引起。启动时探测未完成、服务崩溃后重新注册、等待 DSP 请求返回都可能表现为零摄像头，需按时间线区分。

## 2026-12-13 相机崩溃与录像问题排查

2026-12-13，在 6.18.67 上切换相机模式时，provider 于 07:18:09 和 07:18:29 两次崩溃。调用栈均经过 `libXMFaceFocus.so` 的模型释放流程、`Snpe_SNPE_Delete`、SNPE 析构和 C++ 异常展开，最终尝试执行 `libSNPE.so` 的只读数据页（报告偏移 `0xa67ae8`）。随后 CameraService 移除全部相机设备，取景停止。该栈确认了崩溃路径，尚不能确定最初触发异常的原因。当前 GPU 缓存 SHA-256 与此前 R5 测试记录一致，不能直接归因于旧缓存。

关闭 FaceXM 的实验未解决录像抽动，已将 `persist.vendor.camera.face.fddisable` 恢复为 `0`。关闭功能不作为修复方案。

录像日志中的 `IS0519`（请求 480 Hz、估算约 466 Hz）和掉帧提示也出现在保存的原厂 5.15 日志中；小米公开的 5.15 相机源码同样会拒绝 `CAM_SENSOR_START` 状态下的配置包。因此不能仅凭这两类日志修改陀螺仪频率或删除传感器状态检查。需继续核对帧同步和异常展开兼容性。

### SNPE 和 QNN 异常恢复候选补丁（尚未部署）

07:57:06 复现时，在 `__cxa_throw` 入口捕获 `DlSystem::RuntimeException`，消息为 `QnnContext_free() failed: 10010`。SNPE 的 `__cxa_throw` 和 `__gxx_personality_v0` 实际绑定 VNDK v33 的 libc++，但清理路径 `0x14e2e8` 直接调用 SNPE 内置的恢复函数 `0x826a14`；其游标随后被交给系统 libc 的展开接口，造成 ABI 不匹配。该证据解释异常处理中的二次崩溃，尚未解释 QNN 最初为何释放失败。

`scripts/patch-vermeer-snpe-resume.py` 仅接受 SHA-256 为 `88f8781476d7f2ad2d851162529859114e55c53ae8a7f5eb2c5c4063dac416c6` 的原库，将该恢复入口的 48 字节替换为调用系统 `_Unwind_Resume` 的跳板。脚本只生成新文件，不安装，不修改段权限，也不关闭任何相机算法。候选 SHA-256 为 `854c3aa75e9128d04798ca07f64e4b490ae332e9a45294a6d47e7a866a320647`。

独立测试程序在析构清理后恢复同一个整数异常：原库在 `__unw_get_proc_info` / `_Unwind_GetLanguageSpecificData` 路径发生 SIGSEGV；候选库三次返回 `caught=73 cleanup=1`。测试没有打开相机，也没有调用 DSP。这是异常恢复入口的对照验证，不能代替真实相机模式切换、模型释放及录像测试。候选尚未加载到相机服务。

[QNN 候选库生成器](../scripts/patch-vermeer-qnn-exception.py) 只接受已核对的 `libQnnHtp.so`，分别按 252 和 248 字节检查 `_Unwind_Resume` 和 `_Unwind_Resume_or_Rethrow` 的可用空间。两个生成器均以原库路径和新文件路径为参数，拒绝覆盖已有输出。内核构建不会调用这些工具。

[临时验证脚本](../scripts/qnn-exception-temporary-test.sh) 默认执行 `check`，只输出两份当前库的 SHA-256。`install` 会验证原库及 `/data/local/tmp/` 中的 `libSNPE-resume-candidate.so` 和 `libQnnHtp-exception-candidate.so`，再只读挂载候选副本。`rollback` 会核对挂载记录和文件身份，遇到未知或叠加挂载时拒绝卸载。两项操作都需要在相机服务所在的挂载命名空间以 root 执行，会中断正在运行的相机。卸载失败时脚本返回错误，保留未卸载项的记录供重试。

在隔离的 Linux 挂载命名空间中使用 mksh 完成了 21 项检查，包括第二次挂载失败、中断、卸载失败后重试和外部挂载替换。挂载操作使用真实文件，Android 服务控制和 SELinux 标签操作由测试程序模拟。两份候选库的联合效果尚未在手机上验证。

相机服务重新启动后，进程 5172 的主线程持续阻塞于 FastRPC。读取其正在等待的调用参数确认：`handle=0`、`sc=0x20200`，加载 URI 为 `file:///libsns_direct_channel_skel.so?sns_direct_channel_skel_handle_invoke&_modver=1.0&_dom=adsp`。`/sys/kernel/debug/adsprpc/vendor.qti_5172_0` 显示 sensors PD、无 SMMU fault 且有同一未完成上下文。实际运行的是打包脚本选取的 Xiaomi 5.15 FastRPC 移植，不能用未加载的新版 `dsp-kernel` 代码推断其超时行为。此阻塞使服务无法注册设备，CameraService 因而显示 0 个摄像头；重启服务没有恢复它。诊断 uprobe 已移除，当前原库哈希未变。

### ISP 异常帧处理中的 SOF 请求号

5.15 的 `__cam_isp_ctx_epoch_in_applied()` 在处理异常帧（bubble）时，会从活跃请求中选出尚未上报且未设置 `bubble_report` 的请求，将它的 `request_id` 传给 `__cam_isp_ctx_send_sof_timestamp()`。没有符合条件的请求时，`request_id` 保持初始值 `0`。原厂 `camera.ko` 的 SHA-256 为 `3713d4ae6276a9a2c4a74b65556013ca7b9717b1e3c94d37a62605010dbe177c`，伪码 `camera.pdg.c` 的 SHA-256 为 `27eec07b56155c144f43246ce98f4942f4d77c1cf28717dad1a38e5b341651ff`。伪码约第 244086 行选择请求，约第 244100 行把选出的 `uVar9` 作为 SOF 请求号传入。

6.18 移植来源在选出请求并更新 `reported_req_id` 后，仍把常量 `0` 传给 SOF。[k618_tp_fix.py](../kernel-6.18/k618_tp_fix.py) 在构建时将这一处参数改回 `request_id`，与 5.15 保持一致。已有这项修改的对照镜像仍能复现花屏和旧画面闪回。现有证据也无法把常规录像的帧间隔异常归因于这个分支。

12 月 13 日的临时验证镜像位于 `dist/vermeer-audio/camera-sof-fix-20261213-v2/boot.img`，SHA-256 为 `aa65426f32a02b7b0abfc731f600c85adefe1015a87a2ae2fc5f8f0edb0fbbde`，大小 89542656 字节。构建时 5 组 Techpack 全部成功，332 个模块的 20046 个版本化导入均有一致提供者。内核导出表和 CRC 与基线相同，共 18276 项。镜像内 `camera.ko` 的 SHA-256 为 `a9fc1bc576983d9231e371da04db434078f6f56c6423388c2c5126852d3ee15b`，与打包 stage 文件逐字节一致。反汇编确认 `__cam_isp_ctx_epoch_in_applied` 的 bubble 分支把选出的请求号放入 `x1` 后调用 `__cam_isp_ctx_send_sof_timestamp`。

该镜像已通过构建与镜像完整性检查，尚未完成 6.18 实机取景和录像验收。电脑当前看不到 ADB、Fastboot 或对应 USB 设备，手机恢复连接后仍需保持人脸、对焦和防抖开启，连续检查照片取景、镜头及模式切换、1080P 30/60 帧录像、`Skip Frame`、SOF 请求和 CameraService 摄像头数量。

### 6.18 provider 冷启动竞态

原厂 5.15 没有 provider 重启补丁，也没有在主 QTI provider 与外部 UVC provider 的 init 配置之间声明额外的 `before`/`after` 依赖。保存的 5.15 运行状态中，两个 provider 各发布一次：外部 UVC provider 本身是 0 个设备，主 QTI provider 提供 10 个设备。原版能够工作，是因为首次枚举时所需的相机硬件和模块已经可用，外层 provider 的注册没有让主 provider 丢失设备表。这里的启动顺序是实际时序满足前提出的结果，不是原版代码中的显式保证。

6.18 冷启动把这个时序关系打破了。日志中的外层 UVC provider 在约 10.116 秒启动，主 QTI provider 在约 10.443 秒启动，而 wide、front、ultra、macro 四个实体的探测完成时间是约 11.594、12.546、12.661 和 12.841 秒。主 provider 先完成空列表枚举，CameraService 随后一直显示 0 个摄像头。实测先重启主 provider、再重启外层 provider 后，CameraService 恢复为 10 个设备，其中 4 个是普通相机。

最终候选修复在 `k618_probe` 中做两次定时刷新：第 30 秒结束主 QTI provider，第 45 秒结束外层 UVC provider，由 Android init 自动拉起。修复没有关闭人脸、对焦、OIS/EIS 或其它相机算法。构建产物 `modules.options` 已确认两个完整进程路径和两个时间参数都已写入；`k618_probe.ko` 的模块参数表同时包含 `restart2_cmd:string` 与 `restart2_ms:uint`。

### 黑屏回归的根因

早先的 6.18 黑屏镜像把第二阶段模块表误传成了精简的 `vb-rd/lib/modules/modules.load`，内核内置 initramfs 只有 62 个模块。完整启动还需要的 `qseecom_proxy`、`smcinvoke_dlkm` 等模块因此缺失或版本不匹配，keymint/keystore2 无法完成注册，`/data` 不能解锁，系统停在黑屏。

当前构建改用同一 ROM 的 `vendor_dlkm_a/lib/modules/modules.load`，得到 234 个批量模块和 334 个模块的完整库。构建阶段逐项检查了 334 个模块的 20295 个版本化导入，结果 `0 differ`。本次最终镜像为 `dist/vermeer-audio/camera-sof-provider-fix-20261213-v2/boot.img`，大小 90075136 字节，SHA-256 为 `20ab661804c2d5f02cf118d0f8611bddbd74804d4dd45d383b7fd2de3ec4baae`。ramdisk 和模块树中的 `camera.ko` SHA-256 均为 `dba25a336a746575dec21d35dabeb923d2b48fea536e8def0697175fba17bc4b`。

第二版同时修正了两个实现问题：模块参数改用互不为前缀的 `restart_ms` 和 `restart2_ms`，避免 `45000` 被错误写入主 provider；延迟 worker 改为按实际进程总数分配数组并扫描全部进程，不再只检查前 64 个。第一版实机冷启动时，主 provider 在 46.94 秒发生了一次独立 `SIGSEGV`，随后自动重启并显示 10 个相机，但日志中没有主动 `killing` 记录，因此该次结果不能作为修复验证。第二版用 `modules.options` 和 `modinfo` 确认四个参数均已正确打包，尚待手机重新连接后冷启动验证主动信号和外部 provider 刷新。

该版本的构建、模块完整性、SOF 修补和双阶段 provider 参数检查均已通过。电脑当前看不到 ADB 或 Fastboot 设备，所以还没有完成零手工干预的冷启动取景与录像验收；手机重新连接后才能确认运行日志中的两次 `k618_restart`、自动出现的 10 个设备以及持续出帧。

## 实测范围

2026-12-11，K70 的 R3 实验镜像以 `fastboot boot` 启动：系统注册了 `kalama-mtp-snd-card`，`/sys/kernel/snd_card/card_state` 为 `1`，机主确认听到了左右声道测试的两段声音。开机动画由修复前约 129 秒降至 38.745 秒；未再观察到振动 HAL 因等待声卡而阻塞 90 多秒。

同日以仓库构建的 `dist/vermeer-audio/boot.img` 再次临时引导 K70。批量加载器在开机约 2 秒时装载 `frpc-adsprpc.ko`，系统自动创建设备节点 `/dev/adsprpc-smd-secure`。音乐外放时两颗功放均成功启动，杜比全景声和小米音效来回切换后，48 kHz 扬声器输出帧持续推进。

振动马达本身、麦克风、通话、外接 DP、蓝牙播放及原生 Atmos 片源解码均未做功能验收。
