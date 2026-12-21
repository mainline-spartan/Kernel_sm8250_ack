#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Generate a lab-only stock IFE CDM trace patch without editing the stock tree."""
import argparse
import difflib
from pathlib import Path

PATH = "techpack/camera/drivers/cam_isp/isp_hw_mgr/cam_ife_hw_mgr.c"
HELPER = """/*
 * Lab capture only. Dump bounded nonsecure IQ lists, never image buffers.
 * Arm by setting ife_iq_trace in the camera module parameters.
 */
static bool ife_iq_trace;
module_param(ife_iq_trace, bool, 0600);
static atomic_t ife_iq_trace_budget = ATOMIC_INIT(24);

static void cam_ife_trace_iq(struct cam_hw_update_entry *cmd, u64 request,
			    unsigned int ctx, unsigned int index, bool init)
{
	uintptr_t addr;
	size_t size;
	unsigned int i;
	u32 *words;

	if (!READ_ONCE(ife_iq_trace) || cmd->flags != CAM_ISP_IQ_BL ||
	    cam_mem_is_secure_buf(cmd->handle) || !cmd->len ||
	    cmd->len > 16384 || ((cmd->offset | cmd->len) & 3))
		return;
	if (cam_mem_get_cpu_buf(cmd->handle, &addr, &size) ||
	    cmd->offset > size || cmd->len > size - cmd->offset)
		return;
	if (atomic_dec_if_positive(&ife_iq_trace_budget) < 0)
		return;

	words = (u32 *)(addr + cmd->offset);
	for (i = 0; i < cmd->len / sizeof(*words); i++)
		trace_printk("IFEIQ ctx=%u req=%llu init=%u list=%u word=%u/%u value=%08x\\n",
			     ctx, request, init, index, i,
			     cmd->len / (unsigned int)sizeof(*words), READ_ONCE(words[i]));
}

"""


def replace_once(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"expected exactly one marker {old!r}")
    return source.replace(old, new, 1)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stock_tree", type=Path)
    args = parser.parse_args()
    original = (args.stock_tree / PATH).read_text()
    changed = replace_once(original, '#include "cam_mem_mgr_api.h"',
                           '#include <linux/moduleparam.h>\n#include "cam_mem_mgr_api.h"')
    marker = "static int cam_ife_mgr_config_hw("
    changed = replace_once(changed, marker, HELPER + marker)
    marker = "\t\t\tcdm_cmd->cmd[i - skip].bl_addr.mem_handle = cmd->handle;"
    changed = replace_once(changed, marker,
                           "\t\t\tcam_ife_trace_iq(cmd, cfg->request_id, ctx->ctx_index,\n"
                           "\t\t\t\t\t i - skip, cfg->init_packet);\n" + marker)
    print("".join(difflib.unified_diff(original.splitlines(True), changed.splitlines(True),
                                     f"a/{PATH}", f"b/{PATH}")), end="")


if __name__ == "__main__":
    main()
