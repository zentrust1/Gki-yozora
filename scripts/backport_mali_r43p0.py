#!/usr/bin/python3
"""Backport Mediatek Mali r43p0 6.12 source to Linux 5.10."""

import pathlib
import re
import sys


def replace(root: pathlib.Path, old: str, new: str) -> int:
    count = 0
    for path in root.rglob("*"):
        if path.is_file() and path.suffix in {".c", ".h"}:
            text = path.read_text(errors="replace")
            updated = text.replace(old, new)
            if updated != text:
                path.write_text(updated)
                count += 1
    return count


def regex_replace(root: pathlib.Path, pattern: str, repl: str) -> int:
    count = 0
    rx = re.compile(pattern)
    for path in root.rglob("*"):
        if path.is_file() and path.suffix in {".c", ".h"}:
            text = path.read_text(errors="replace")
            updated = rx.sub(repl, text)
            if updated != text:
                path.write_text(updated)
                count += 1
    return count


if len(sys.argv) != 2:
    raise SystemExit("usage: backport_mali_r43p0.py <source-root>")

root = pathlib.Path(sys.argv[1])

# Linux 6.12 requires the class owner argument; 5.10 predates it.
regex_replace(root, r"class_create\(([^,\n]+),\s*([^)]+)\)", r"class_create(\2)")

# vm_flags_set()/clear() moved into VMA helpers after 5.10.
regex_replace(root, r"vm_flags_set\(([^,]+),\s*([^)\n]+)\)", r"(\1)->vm_flags |= \2")
regex_replace(root, r"vm_flags_clear\(([^,]+),\s*([^)\n]+)\)", r"(\1)->vm_flags &= ~(\2)")

# Shrinker registration gained a name/count/scan_object API in 6.12.
regex_replace(root, r"register_shrinker\(([^,\n]+)\)", r"register_shrinker(\1)")
regex_replace(root, r"register_shrinker\(([^,\n]+),\s*\"[^\"]*\"\)", r"register_shrinker(\1)")

# DMA-buf attachment and mapping APIs keep their 5.10 signatures.
regex_replace(root, r"dma_buf_dynamic_attach\(([^,]+),\s*([^,]+),\s*([^)]+)\)", r"dma_buf_attach(\1, \2)")
replace(root, "dma_resv_lock(dma_buf->resv, NULL)", "dma_resv_lock(dma_buf->resv, NULL)")

compat = r"""/* Generated for Mali r43p0 Linux 5.10 backport */
#ifndef MTK_MALI_R43P0_COMPAT_H
#define MTK_MALI_R43P0_COMPAT_H

#include <linux/types.h>
#include <linux/version.h>

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 0, 0)
#define mtk_r43p0_6x_api
#endif

#endif
"""
compat_path = root / "mtk_mali_r43p0_compat.h"
compat_path.write_text(compat)

for path in root.rglob("*"):
    if path.is_file() and path.suffix == ".c":
        text = path.read_text(errors="replace")
        include = '#include "mtk_mali_r43p0_compat.h"\n'
        if include not in text:
            path.write_text(include + text)

print("Backported kernel API call sites under", root)
