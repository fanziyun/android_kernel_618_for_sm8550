# Vermeer 6.18.67 指纹修复

2026-12-13 真机运行 `6.18.67-4k-g3a182c7628ca-dirty`。Goodix 触控、
TouchFeature 和指纹模块均已加载，指纹 HAL 没有崩溃，保留两个已录指纹。
模式 10 为 3 时，控制器报告 FOD 按下，但驱动输出 `skip report fod`，
随后只有 `ts fod up`，没有执行 `update_fod_press_status(1)`。

LTS 将触控切换为 MiCode 源码编译，`k618_timg.sh` 关闭 Madrid 专用二进制
修补器 `VERMEER_FOD_DIRECT`。新的源码适配漏掉了 `f870785` 的 FOD 条件
和输入设备名修正。旧修补器校验固定 Build ID，不能直接用于新编译的模块。

`k618_vermeer_touch.py` 现在将模式 3 的 FOD 按下正常送往 sysfs，仍保留
`fod_down_before_suspend` 的跨休眠重复通知保护；将输入设备名恢复为
`goodix_ts`，并声明 Goodix 已在上报的 `ABS_MT_WIDTH_MAJOR/MINOR` 能力。
原来的 520 字节 ROM 接口、正常报点恢复、双击唤醒和原机固件策略保留。
显示侧 N11 alpha/DF 修复已在 LTS 源码中，无需重复移植。

验证要求：以当前 6.18.67 的符号表重编两个触控模块，检查最终模块集合的
CRC；临时启动后核对设备名和输入能力，再手测亮屏/息屏指纹、录入、
普通触控及双击唤醒。编译和 CRC 检查不能代替真机识别验证。

本次已重编两个模块；最终 334 个模块的 20,294 个版本化导入全部匹配，
内核 18,276 个导出及 CRC 与 out-gki 一致。测试镜像位于
`dist/vermeer-fingerprint-20261213/boot.img`，SHA256 为
`04cebf991c782257af56e45f88f13d6b5be938854e0a21c4465eb1494ee396c0`。
已通过 `fastboot boot` 临时启动，Android 启动完成，root 可用，输入设备名
`goodix_ts` 和两个 WIDTH 轴均已确认，日志保存在 `logs/fingerprint-20261213/`。
用户已确认指纹和双击亮屏均正常。实测日志中 FOD down/up、sysfs 的
1/0 通知和 N11 local-HBM 命令成对恢复，HAL 记录 5 次成功认证、1 次
拒绝、0 次崩溃；认证协调器也记录 5 次 `wasSuccessful=true`。
本次仅临时启动，尚未刷写分区；重新启动会回到原分区中的内核。
