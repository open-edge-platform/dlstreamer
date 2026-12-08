# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================

"""
Lists the GPUs that OpenVINO sees, with what multi_stream_multi_gpu.py needs to use each of them: the render node and
the VA decoder of the same PCI device. Pass the DEVICE column to multi_stream_multi_gpu.py --gpus.
"""

import multiprocessing
import sys

from multi_stream_multi_gpu import find_gpus


def main():
    """print one line per GPU"""
    # same as multi_stream_multi_gpu.py: discovery in a throwaway process
    with multiprocessing.get_context("spawn").Pool(1) as pool:
        gpus = pool.apply(find_gpus)
    if not gpus:
        print("OpenVINO sees no GPU")
        return 1
    rows = [("DEVICE", "TYPE", "PCI", "RENDER NODE", "VA H.265 DECODER", "NAME")]
    for g in gpus:
        rows.append((g["device"], g["type"], g["pci"], g["node"] or "-", f"{g['va']}h265dec" if g["va"] else "-",
                     g["name"]))
    widths = [max(len(r[i]) for r in rows) for i in range(len(rows[0]) - 1)]
    for r in rows:
        print("  ".join(c.ljust(w) for c, w in zip(r, widths)) + "  " + r[-1])
    if not all(g["va"] for g in gpus):
        print("\nGPUs without a VA H.265 decoder cannot be used (VA driver or GStreamer va plugin missing)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
