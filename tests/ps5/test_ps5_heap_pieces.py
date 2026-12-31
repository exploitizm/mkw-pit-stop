"""Check MKW_HEAP_PIECES (runtime/platform/ps5_heap_pieces.c) on the host, with ASan and UBSan.

Why: a 3-player Shell Cup ended on a 78 MB file with 230 MiB of direct memory free in areas of 13 MiB or less (issue 119).
The file is built as the PS5 build compiles it, over a Linux model of the console's direct memory: a memfd whose free
units are known one by one, so memory lost, given back twice or mapped over something shows.
Run: uv run pytest tests/ps5/test_ps5_heap_pieces.py
"""

import shutil
import subprocess
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]

KERNEL_H = """#pragma once
#include <stddef.h>
#include <stdint.h>
#define PS5_KERNEL_PROT_CPU_READ 0x01
#define PS5_KERNEL_PROT_CPU_WRITE 0x02
#define PS5_KERNEL_MAP_FIXED 0x10
#define PS5_KERNEL_DIRECT_TYPE_CPU 12
#define PS5_KERNEL_PAGE_SIZE ((size_t)0x4000)
#define PS5_KERNEL_DIRECT_ALIGNMENT ((size_t)0x10000)
int32_t sceKernelAllocateDirectMemory(int64_t lo, int64_t hi, size_t n, size_t align, int type, int64_t *phys);
int32_t sceKernelReleaseDirectMemory(int64_t start, size_t n);
int32_t sceKernelMapDirectMemory(void **at, size_t n, int prot, int flags, int64_t phys, size_t align);
int64_t sceKernelGetDirectMemorySize(void);
int32_t sceKernelAvailableDirectMemorySize(int64_t lo, int64_t hi, size_t align, int64_t *phys, size_t *n);
int32_t sceKernelReserveVirtualRange(void **at, size_t n, int flags, size_t align);
int32_t sceKernelMunmap(void *at, size_t n);
"""
HEAP_H = """#pragma once
#include <stddef.h>
#include <stdint.h>
#define PS5_HEAP_RANGE ((size_t)16 << 30)
struct ps5_heap_stats { uintptr_t range_base; size_t range_bytes; };
void ps5_heap_stats(struct ps5_heap_stats *stats);
"""


@pytest.mark.skipif(not sys.platform.startswith("linux"), reason="models direct memory with a memfd")
def test_ps5_heap_pieces(tmp_path: Path) -> None:
    cc = shutil.which("clang")
    if not cc:
        pytest.skip("requires Clang")
    sdk = tmp_path / "ps5platform"
    sdk.mkdir()
    (sdk / "kernel.h").write_text(KERNEL_H)
    (sdk / "heap.h").write_text(HEAP_H)
    exe = tmp_path / "heap-pieces"
    subprocess.run([cc, "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=undefined", f"-I{tmp_path}", f"-I{ROOT / 'runtime/platform'}",
                    str(ROOT / "runtime/platform/ps5_heap_pieces.c"), str(ROOT / "tests/ps5/ps5_heap_pieces_host.c"),
                    "-lpthread", "-o", str(exe)], check=True)  # fmt: skip
    result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, result.stdout + result.stderr
    assert "heap pieces: ok" in result.stdout
