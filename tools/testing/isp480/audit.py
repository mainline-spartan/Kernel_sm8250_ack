# SPDX-License-Identifier: GPL-2.0
"""Read downstream tables, verify WM layout, emit a Markdown register index."""
import hashlib
import pathlib
import re
import sys

root = pathlib.Path(sys.argv[1])
paths = ['vfe_hw/vfe17x/cam_vfe480.h', 'ife_csid_hw/cam_ife_csid480.h',
         'vfe_hw/vfe17x/cam_vfe_lite48x.h', 'ife_csid_hw/cam_ife_csid_lite480.h']
src = [(root / name).read_text() for name in paths]
clients = re.split(r'/\*\s*BUS Client\s+(\d+)\s+([^*]+)\*/', src[0].split('.num_out =')[0])[1:]
assert len(clients) == 78
layout = dict(cfg=0, image_addr=4, frame_incr=8, image_cfg_0=12, image_cfg_1=16,
              image_cfg_2=20, packer_cfg=24, irq_subsample_period=48,
              irq_subsample_pattern=52, framedrop_period=56, framedrop_pattern=60,
              system_cache_cfg=96, burst_limit=100)
groups = [0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 3, 4, 5, 5, 6, 6, 7, 7, 7, 7, 8, 9, 10, 11, 12, 13]
print('# VFE480 and CSID480 register index\n')
print('Source index only. Values include offsets, masks, enums and limits. Zero may denote an absent register. Never replay this table as writes.\n')
print('|WM|Function|CFG|Group|BUS status bit|\n|---|---|---|---|---|')
for n in range(26):
    num, name, block = clients[3*n:3*n+3]
    assert int(num) == n
    base = 0xac00 + 0x100*n
    fields = dict(re.findall(r'\.(\w+)\s*=\s*([^,\s]+)', block))
    for key, delta in layout.items():
        assert int(fields[key], 0) == base + delta, (n, key, fields[key])
    assert fields['comp_group'] == 'CAM_VFE_BUS_VER3_COMP_GRP_' + str(groups[n])
    print(f'|{n}|{name.strip()}|{base:#06x}|{groups[n]}|{groups[n]+6}|')
print('\n## Output constraints\n\n|Output|Max width|Max height|Source|\n|---|---|---|---|')
outs = re.findall(r'\.vfe_out_type\s*=\s*CAM_VFE_BUS_VER3_VFE_OUT_(\w+),\s*\.max_width\s*=\s*(-?\d+),\s*\.max_height\s*=\s*(-?\d+),\s*\.source_group\s*=\s*CAM_VFE_BUS_VER3_SRC_GRP_(\d+)', src[0])
assert len(outs) == 23, len(outs)
for row in outs:
    print('|' + '|'.join(row) + '|')
for path, data in zip(paths, src):
    print(f'\n## {path}\n\nSHA256 {hashlib.sha256(data.encode()).hexdigest()}\n')
    print('|Line|Section|Field|Value|\n|---|---|---|---|')
    section = ''
    array = None
    for line, raw in enumerate(data.splitlines(), 1):
        decl = re.search(r'\b(\w+)(?:\[\d*\])?\s*=\s*\{', raw)
        if decl and '.' not in raw:
            section = decl[1]
        client = re.search(r'BUS Client (\d+)', raw)
        if client:
            section = 'WM' + client[1]
        if '.num_out ' in raw:
            section = 'outputs'
        item = re.search(r'\.(\w+)\s*=\s*([^,/{]+)', raw)
        if item and not item[2].strip():
            array = item[1]
        if array and raw.strip().startswith('0x'):
            print(f'|{line}|{section}|{array}|{raw.strip().rstrip(",")}|')
        if '}' in raw:
            array = None
        if item and item[2].strip():
            print(f'|{line}|{section}|{item[1]}|{item[2].strip()}|')
camif = (root / 'vfe_hw/vfe_top/cam_vfe_camif_ver3.c').read_text()
viol = camif.split('switch (module_id) {')[1].split('default:')[0]
modules = re.findall(r'case (\d+):\s*CAM_INFO\(CAM_ISP,\s*"([^"]+)"', viol)
assert [int(i) for i, _ in modules] == list(range(52))
print('\n## Pixel pipeline violation decoder\n')
print('cam_vfe_camif_ver3.c diagnostic IDs only. These are neither offsets nor a programming order.\n')
print('|ID|Block|\n|---|---|')
for num, name in modules:
    print(f'|{num}|{name}|')
