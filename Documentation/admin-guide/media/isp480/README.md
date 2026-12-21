# RMX3371 native ISP investigation


[Phase 3 — integrated one-shot capture and device test record](PIX-CAPTURE.md)

Branch `rmx3371-ack-7.3-isp480` starts at ACK device commit `f9fdb7a55`. Worktree `/root/rom/mainline/wt-isp480`. Target the current `rmx3371-ack-7.3` after validation. The existing GitHub main is the separate 7.2 lineage. No fingerprint dependency, GitHub push, merge, ROM edit or permanent flash.

[Phase 2 RAW_DUMP implementation, test results and remaining gates](RAW_DUMP.md)

## Decision

Prove a single full IFE using IPP and one RAW_DUMP buffer path before attempting linear NV12. Keep RDI as the default and preserve Vulkan preview and CPU stills. Hardware image quality and power savings remain unmeasured. Phase 2 adds a compiled RAW_DUMP backend with simulated MMIO tests. The Phase 3 diagnostic is opt-in. The Android camera provider stays on RDI. Single-frame RAW_DUMP was verified on the phone in Phase 3. Zoom, autofocus and Android preview processing are unchanged.

[Register inventory, output limits and violation decoder](registers.md) includes the full and Lite tables. Addresses are byte offsets relative to each named hardware block. A diagnostic ID is not a register address. A downstream maximum of -1 gives no usable bound. The index records named fields available in the referenced headers, not undocumented silicon. See [CAMSS architecture](https://docs.kernel.org/admin-guide/media/qcom_camss.html) for terminology and [original SM8250 series](https://www.spinics.net/lists/linux-media/msg194006.html) for background. Device-specific conclusions below use the local sources.

## Evidence and boundaries

- ACK files below are relative to drivers/media/platform/qcom/camss at the base commit. Stock reference is kernel_realme_sm8250 at 35afb86a0887, relative to techpack/camera/drivers/cam_isp/isp_hw_mgr/isp_hw. Header hashes are in the index.
- B50 HAL camera/hal/Camss.cpp selects OV64B (BGGR bus label, RGGB processing) 4624×3468, packed RAW10 stride 5792, CSIPHY2 to CSID0 to VFE0 RDI0. This is the approximately 16 MP mode. Never infer a full 64 MP readout from the sensor name. Packed stride includes 12 bytes of padding per line. Vulkan GpuIsp handles preview with CPU parity checks and fallback. RAW green samples drive contrast AF. Removing RAW access without a statistics replacement risks focus and exposure regressions.
- camss.c 2066–2233 and 5695 bind CSID Gen2 and VFE480. Full VFE0/1 expose three RDIs. Lite VFE2/3 have four raw lines. camss.c 5018 creates links by pad index across CSIDs and VFEs. Link presence does not prove physical routing. Restrict the first trial to matched CSID0 and IFE0. Reject Lite, conflicting stream ownership and cross-routing.
- VFE_LINE_PIX equals 3. camss-vfe.c 1922 and 2111 use that ordinal for formats and alignment. On Lite it aliases RDI3. Recheck all ordinal tests, formats, scaler and selection callbacks before adding a line. Existing formats_pix metadata alone cannot turn on Bayer processing.
- camss-csid-gen2.c 257–337 configures RDI payload-only and passes VC0. Preserve that code. Add explicit route state for IPP independent of VC. The fourth source cannot indiscriminately mean IPP. On Lite the full IPP offset 0x200 is RDI0.
- camss-vfe.c 488–591 and 667–674 assume addr[0], one WM and logical WM equal to line ID. camss-vfe-480.c converts that ID to a physical RDI client. Mapping full line 3 this way would select WM26 outside the 26-entry table and RUP bit 6 overlaps group 0 done. A separate PIX dispatch is required for start, stop, buffer update, register latch, interrupt and completion. The branch now bounds the three RDI interrupt loops to 3 full or 4 Lite instead of scanning four lines and up to seven masters. This affects IRQ filtering and needs device regression tests.

## Register-level audit

### CSID480 full

Stock ife_csid_hw/cam_ife_csid480.h lines 11–57, 350–365 and cam_ife_csid_core.c lines 274, 1704–1825.

|Offset|Role and constraints|
|---|---|
|0x30/34/38/3c|IPP IRQ status, mask, clear, set. Stock all-mask 0x7fff is not a recommended enable mask.|
|0x200|IPP CFG0. Path enable 31, early EOF 29, CID shift 27, VC 22, DT 16, decode 12, pixel store 7, vertical/horizontal crop 6/5. Stock sets low bits 1 and 0. RAW10 DT 0x2b, decode 2. Leave binning and drop modes out of the first experiment.|
|0x204/208|CFG1 timestamp strobe and path control. Verify stream boundary halt/resume and reset handshake before enabling.|
|0x21c/220|Horizontal/vertical crop, end in upper 16 bits, start below. Test inclusive endpoints against measured frame dimensions.|
|0x240/254|Reset strobes and path status. Use bounded polls.|
|0x270–280, 0x290–2ac|Format measurement and SOF/EOF timestamps. Confirm geometry and cadence before interpreting DMA output.|
|0x2d0–2dc|Recovery and multiple VC/DT settings. Exclude multi-exposure input initially.|
|0x300 onwards|Full RDI bank. Retain the original receiver link and payload format on fallback.|

### IFE480 full TOP and CAMIF

Stock vfe_hw/vfe17x/cam_vfe480.h lines 15–125 and vfe_hw/vfe_top/cam_vfe_camif_ver3.c lines 398–479, 592–634, 1019–1198.

|Offset|Role and constraints|
|---|---|
|0x00–18|Version, Titan, capability, lens, statistics, color and zoom features. Verify revision with power and clocks held.|
|0x1c|Shared reset. Existing ACK full reset bit 0. Do not reset a running peer.|
|0x2c/30|Core CFG0/1. PP mux shift 5, dual PIX bit 3, external update bit 4. Stock uses read-modify-write. Confirm mux encoding and sensor pattern separately.|
|0x34|Register update. RDI0/1/2 use 2, 4, 8. Stock CAMIF data 0x41 includes 0x40 also used by LCR. Resolve coupling before issuing a PIX update.|
|0x38, 0x3c–44, 0x48–50, 0x54–5c|Global clear, three masks, clears and status banks. ACK bank 0 reset bit 0, bus top bit 7. CAMIF bank 1 SOF/EOF/epoch0/epoch1 masks 1/2/4/8. Stock error masks in banks 0 and 2 are 0x82000200 and 0x30301f80.|
|0x74|Violation status low six bits index 52 named blocks. ACK violation_read is empty. Capture before clearing on a diagnostic build.|
|0x2600/2604, 0x2660|CAMIF version, status, module CFG. Header lists enable shifts 0 and 8. Stock start code alone does not define the whole module configuration.|
|0x2668/266c|PDAF raw crop. Do not use for normal preview zoom.|
|0x2670–2680|Skip patterns, period, subsampling, epoch. Titan 480 v100 stock epoch0 uses (last_line - first_line) / 4. Confirm revision.|
|0x2800–8ffc|Stock PP module dump window. No validated per-block command sequence in these tables. Avoid bulk reads or guessed writes.|

The violation decoder identifies demux, linearization, BPC, ABF, LSC, demosaic, color correction, GTM, LUT, transform, crop, scale, BLS and statistics. It does not establish their register masks, table contents or enable order. Obtain matching public definitions or a device-authorized reference configuration before enabling them. The OV64B tuning binary and CamX libraries are references only. No ABI compatibility or redistribution rights assumed. The downstream CAMIF code also mentions offline mode. Verify the live sensor input mux experimentally.

### Bus v3

Stock vfe_hw/vfe_bus/cam_vfe_bus_ver3.c lines 429–490, 590–640, 1206, 3071–3181 and cam_vfe480.h lines 318–1315.

- Full bus base 0xaa00. Composite configuration 0xaa0c/10. IRQ masks 0xaa18/1c, clears 0xaa20/24, status 0xaa28/2c, global clear 0xaa30. Overflow 0xaa68 and size violation 0xaa70. Lite base 0x1a00 uses different shifts.
- Full client n starts at 0xac00 + n × 0x100. Checked 13 fields per client across 26 clients, plus group assignments. CFG +0, address +4, frame increment +8, height:width +0xc, horizontal init +0x10, stride +0x14, packer +0x18, subsample +0x30/34, drop +0x38/3c, cache +0x60, burst +0x64. ACK RDI uses width 0xffff and MIPI raw mode. PIX needs actual geometry and verified packing.
- RDI0–2 use WM23–25 and groups 11–13, bus done bits 17–19. RAW_DUMP uses WM10 at 0xb600, group 3 bit 9, one plane. Test PLAIN16_10 with verified alignment, not packed MIPI bytes. The tap selector and crop/clamp programming are unresolved.
- FULL uses WM0 Y and WM1 C at 0xac00/0xad00, shared group 0 bit 6 with DS4/DS16. Leave DS disabled. Source group 0 suggests PIX RUP bit 0. Verify independently. Retire exactly one buffer per group completion. Stage both plane addresses under the queue lock before latching. Enforce address width, IOMMU domain, sizeimage, stride, slice height, plane offsets and overflow checks. Linear frame increment is stride × allocated slice height. No UBWC in the first trial.
- The downstream FULL cap is 4096×4096 per output. This does not establish maximum input width or guarantee a crop avoids dual IFE. Full field of view may require scaling, a different sensor mode or synchronized stripes. Verify line buffers, overlap, CFA phase and bandwidth before dual operation.

## Implementation and validation log

The geometry helper in camss-vfe-480-pix.h has no MMIO. On packed BGGR10 logical WM0 the driver can log a dry run through dev_dbg. It changes no format or DMA programming. It assumes linear output with no vertical padding and 16-byte stride granularity. The first 2048×1536 test covers only a center region, equivalent to about 2.26× digital crop. It cannot be presented as a 1× preview.

|Offline check|Result|
|---|---|
|OV64B center region|X 1288–3335, Y 966–2501. Packed crop words 0x0d070508 and 0x09c503c6.|
|Linear NV12, pitch 2048|Y 3145728 bytes, UV 1572864 bytes. Candidate geometry words 0x06000800 and 0x03000800.|
|Geometry sweep under UBSan|319641 cases, 38400 accepted. Checked containment, Bayer phase, inclusive extents, plane sizes and invalid inputs including Lite and overflow.|
|Reference audit|338 client offsets, 26 groups, 23 output records and 52 diagnostic IDs. Validates reference consistency only.|
|ARM64 clang r596125|Device defconfig and CAMSS built-in archive compiled in dedicated output. No kernel link, boot or device measurements.|

Run from the ISP worktree with the stock reference installed. Keep the output separate from ROM, ACK baseline and fingerprint builds.

```sh
set -e
O=/root/rom/notes/isp480
D=/root/rom/orig/kernel_realme_sm8250/techpack/camera/drivers/cam_isp/isp_hw_mgr/isp_hw
C=drivers/media/platform/qcom/camss
export PATH=/root/rom/lineage/prebuilts/clang/host/linux-x86/clang-r596125/bin:$PATH
python3 tools/testing/isp480/audit.py "$D" > "$O/recheck.md"
cmp "$O/recheck.md" Documentation/admin-guide/media/isp480/registers.md
gcc -Wall -Wextra -Werror -fsanitize=undefined -fno-sanitize-recover=all -I"$C" tools/testing/isp480/geometry.c -o "$O/geometry"
"$O/geometry"
make ARCH=arm64 LLVM=1 O="$O/out" rmx3371_defconfig
make ARCH=arm64 LLVM=1 O="$O/out" -j4 "$C/"
```

## Original hardware milestones and merge criteria (see Phase 3 for current results)

1. Establish the live PP input mux, RAW tap selector, IPP halt protocol, update mask, DMA packer and error handling from matching references. Keep unsupported routes unavailable. Retain RDI as default. First test the IRQ filtering independently across all four cameras, including repeated stream off/on.
2. Add explicit full-only IPP negotiation and a dedicated logical PIX output. Start with exclusive ownership of CSID0 and IFE0. Power VFE before CSID as required by ACK. Confirm ICC votes, clock rates and buffers before enabling input. Instrument IRQ banks, measured dimensions, sequence, timeout and overflow counters. Quiesce input, drain writes and synchronize interrupts before freeing mappings on any failure.
3. Prove the WM10 RAW tap on a test chart. Check exposure-locked geometry, packing, Bayer order and row integrity against RDI. Require bounded stop and recovery under queue starvation. A RAW frame alone does not demonstrate hardware demosaic.
4. Establish known IQ configuration and enable paired FULL output. Validate chroma order, range, color, stride and group completion. Keep CPU AE/AF with a verified RAW or statistics source. Validate BF, AWB BG and HDR BE windows against zoom and sensor coordinates before switching feedback loops.
5. Compare matched field of view, exposure and lighting across preview, JPEG and video. Measure dropped frames, sustained FPS, latency, power and temperature against the same B50 workload. Exercise focus, flash, camera switching, suspend and fallback. HAL zoom requires its own crop metadata and coordinate work.
6. Only after hardware results and review, integrate onto the then-current ACK device branch and retest alongside fingerprint changes. Leave 7.2 and GitHub main untouched.

[Hardware NV12 and OPlus Camera compatibility audit](NV12.md)
