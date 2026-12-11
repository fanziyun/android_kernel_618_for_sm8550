# Redmi K70：6.18 音频

此方案只用于 Redmi K70（`vermeer`）。它新增独立的临时引导镜像，不改变小米 13 Pro 的默认构建或安装包。

原厂 5.15 的音频模块不能装入本项目的 6.18 内核。这里复用现有 Techpack 构建脚本，重编 Qualcomm 音频模块、`btpower` 和 `bt_fm_slim`，然后仅在独立的源码副本中把 `machine_dlkm` 的 TDM 链路接到 K70 的两颗 AW2113。AW882xx 来自 [MiCode 的 vermeer 音频树（固定提交）](https://github.com/MiCode/vendor_qcom_opensource_audio-kernel/tree/47198985a9dababcc8365772cddbc5fcfdd6b63e)，按 6.18 API 适配后重编；功放配置从同一 K70 ROM 的 ODM 固件目录读取。不需要原厂 5.15 音频模块或反编译产物。

[音频加载清单](../kernel-6.18/k618_vermeer_audio.load) 在板级模块加载后执行。即便只播外放，设备树中的 stub、DP 音频和蓝牙 SLIMbus 链路也要有对应的 DAI，否则 ASoC 会延迟注册整张声卡。这里的 `stub_dlkm` 是实际的 Qualcomm codec 驱动，不是伪造 `card_state` 的诊断模块。

K70 ROM 的 `audioadsprpcd` 通过旧版 FastRPC ABI 加载智能功放的 DSP 插件。构建时用 [k618_rpc515.sh](../kernel-6.18/k618_rpc515.sh) 将兼容驱动重编为 6.18 的 `frpc-adsprpc.ko`，随音频批次加载。启动后可检查 `/dev/adsprpc-smd-secure`，并在首次媒体播放时确认 `capi_cirrus_sp.so` 成功打开。

## 构建临时镜像

先按[依赖准备](PROVENANCE.zh-CN.md#acquire)和[构建文档](BUILD.zh-CN.md)准备工作区，并用同一个 `BUILD_ROOT` 构建基础的 GKI、SoC 和 Techpack 模块。以下四个输入必须来自同一套 **K70** ROM。这里假设已将各分区提取到 `$HOME/Color17_vermeer`，实际路径可自行指定。

```bash
rom="$HOME/Color17_vermeer"
bash scripts/run-limited.sh build-vermeer-audio \
  "$rom/vb-rd/lib/modules" \
  "$rom/romx/vendor_dlkm_a/lib/modules/modules.load" \
  "$rom/super/odm/firmware" \
  "$rom/init_boot.img"
```

默认下载固定的 MiCode 源码归档并校验 SHA-256；离线环境可以把同一归档路径作为第五个参数。输出为 `dist/vermeer-audio/boot.img` 和 `boot.sha256`，构建不会连接手机或刷写。实机试用前先确认 `fastboot getvar product` 返回 `vermeer`，只用 `fastboot boot dist/vermeer-audio/boot.img` 临时启动。

设置 `VERMEER_TAG=display-test` 时，产物写入 `dist/vermeer-audio/display-test/`。使用 `CONT_SPLASH=0` 可让 DSI 走完整的面板初始化，用 `BL_LEVEL` 可指定完整初始化时的 DCS 亮度，默认 `0` 由面板与背光配置决定。

## 实测范围

2026-12-11，K70 的 R3 实验镜像以 `fastboot boot` 启动：系统注册了 `kalama-mtp-snd-card`，`/sys/kernel/snd_card/card_state` 为 `1`，机主确认听到了左右声道测试的两段声音。开机动画由修复前约 129 秒降至 38.745 秒；未再观察到振动 HAL 因等待声卡而阻塞 90 多秒。

同日以仓库构建的 `dist/vermeer-audio/boot.img` 再次临时引导 K70。批量加载器在开机约 2 秒时装载 `frpc-adsprpc.ko`，系统自动创建设备节点 `/dev/adsprpc-smd-secure`。音乐外放时两颗功放均成功启动，杜比全景声和小米音效来回切换后，48 kHz 扬声器输出帧持续推进。

振动马达本身、麦克风、通话、外接 DP、蓝牙播放及原生 Atmos 片源解码均未做功能验收。
