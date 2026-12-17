# Vermeer 临时 boot 打包

- 使用 `bash scripts/run-limited.sh build-vermeer-audio`。第一参数取自 vendor_boot 的 lib/modules，第二参数取自 vendor_dlkm 的 modules.load。记录 BUILD_ROOT、功能开关和本次 VERMEER_TAG，避免误用上次的 boot.img。
- 增量构建以 soc/modules.order 和 Kbuild 核对 SoC 模块。文件时间戳无法证明是否参与了本次构建。缓存与源码不一致时用匹配的 BUILD_ROOT 和 --rebuild。
- 交付前检查本次脚本退出码、两阶段清单和 stage-crc.log。可参考已验证的 WALT、Millet、IORAP2 镜像，第一阶段 91 项，第二阶段 237 项，337 个模块，CRC 不匹配和缺失提供者均为 0。配置变化时按模块名核对。
- 两份 vermeer-*.load 是已验证的 SoC 最低清单。调整模块归属时检查依赖和加载阶段，记录变更原因，避免直接用失败构建覆盖清单。详见 docs/VERMEER-TEMP-BOOT-BUILD-LESSONS.zh-CN.md。
