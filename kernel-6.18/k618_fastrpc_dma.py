#!/usr/bin/env python3
"""Restore the 5.15 Qualcomm DMA-IOMMU attributes used by FastRPC's LLC heap.

The old DMA_ATTR_SYS_CACHE_ONLY value cannot be copied literally: upstream 6.18
uses that bit for DMA_ATTR_MMIO. Keep the attribute on an unused private bit,
translate it in dma-iommu.c, and restore the QCOM page-table flag definitions
without changing the global DMA ABI.
"""
from pathlib import Path
import sys

FLAGS = """#define IOMMU_SYS_CACHE			(1 << 6)
#define IOMMU_SYS_CACHE_NWA		(1 << 7)
"""
DMA_DEFS = """/*
 * k618: preserve Qualcomm FastRPC LLC mappings. These private attribute
 * bits are translated below into the flag bits consumed by qcom-io-pgtable.
 */
#define DMA_ATTR_SYS_CACHE_ONLY		(1UL << 14)
#define DMA_ATTR_SYS_CACHE_ONLY_NWA	(1UL << 12)
""" + FLAGS
DMA_TO_PROT = """	/* k618: preserve the Qualcomm FastRPC LLC mapping semantics from 5.15 */
	if (attrs & DMA_ATTR_SYS_CACHE_ONLY)
		prot |= IOMMU_SYS_CACHE;
	if (attrs & DMA_ATTR_SYS_CACHE_ONLY_NWA)
		prot |= IOMMU_SYS_CACHE_NWA;
"""
PAGE_DEFAULTS = """#ifndef IOMMU_SYS_CACHE
/* Attributes are not supported, so render them ineffective. */
#define IOMMU_SYS_CACHE		(0)
#define IOMMU_SYS_CACHE_NWA	(0)
#endif
"""
PAGE_FLAGS = """/* k618: Qualcomm SYS_CACHE mapping bits used by FastRPC LLC buffers */
#ifndef IOMMU_SYS_CACHE
""" + FLAGS + "#endif\n"


def patch(path, edits, check):
    original = text = path.read_text()
    for anchor, replacement in edits:
        if text.count(replacement) == 1:
            continue
        if check:
            raise SystemExit(f"{path}: missing FastRPC LLC support. Pass --rebuild.")
        if text.count(anchor) != 1:
            raise SystemExit(f"{path}: expected one match for {anchor!r}")
        text = text.replace(anchor, replacement)
    if text != original:
        path.write_text(text)


def check_build(source, obj, binary):
    # A patched checkout alone does not mean the old build can be reused.
    if (not obj.is_file() or not binary.is_file() or
            not source.stat().st_mtime_ns <= obj.stat().st_mtime_ns <= binary.stat().st_mtime_ns):
        raise SystemExit(f"{binary}: stale or missing FastRPC LLC build. Pass --rebuild.")


def main(stage, root):
    dma = root / 'ws/common/drivers/iommu/dma-iommu.c'
    header = root / 'soc/include/linux/qcom-iommu-util.h'
    check = stage == 'check'
    if stage == 'gki' or check:
        doc = '/**\n * dma_info_to_prot - '
        priv = '\tif (attrs & DMA_ATTR_PRIVILEGED)\n\t\tprot |= IOMMU_PRIV;\n'
        patch(dma, [(doc, DMA_DEFS + '\n' + doc), (priv, DMA_TO_PROT + priv)], check)
    if stage == 'soc' or check:
        patch(header, [(PAGE_DEFAULTS, PAGE_FLAGS)], check)
    if check:
        check_build(dma, root / 'out-gki/drivers/iommu/dma-iommu.o',
                    root / 'out-gki/arch/arm64/boot/Image')
        check_build(header, root / 'soc/drivers/iommu/qcom-io-pgtable-arm.o',
                    root / 'soc/qcom_iommu_util.ko')


if __name__ == '__main__':
    if len(sys.argv) != 3 or sys.argv[1] not in ('gki', 'soc', 'check'):
        raise SystemExit('usage: k618_fastrpc_dma.py {gki|soc|check} <k618-dir>')
    main(sys.argv[1], Path(sys.argv[2]))
