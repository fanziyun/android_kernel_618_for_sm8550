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

## 实测范围

2026-12-11，K70 的 R3 实验镜像以 `fastboot boot` 启动：系统注册了 `kalama-mtp-snd-card`，`/sys/kernel/snd_card/card_state` 为 `1`，机主确认听到了左右声道测试的两段声音。开机动画由修复前约 129 秒降至 38.745 秒；未再观察到振动 HAL 因等待声卡而阻塞 90 多秒。

同日以仓库构建的 `dist/vermeer-audio/boot.img` 再次临时引导 K70。批量加载器在开机约 2 秒时装载 `frpc-adsprpc.ko`，系统自动创建设备节点 `/dev/adsprpc-smd-secure`。音乐外放时两颗功放均成功启动，杜比全景声和小米音效来回切换后，48 kHz 扬声器输出帧持续推进。

振动马达本身、麦克风、通话、外接 DP、蓝牙播放及原生 Atmos 片源解码均未做功能验收。
