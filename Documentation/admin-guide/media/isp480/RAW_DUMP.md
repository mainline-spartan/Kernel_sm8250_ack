# Phase 2 · OV64B PIX RAW_DUMP


Historical Phase 2 record. See [Phase 3](PIX-CAPTURE.md) for the integrated diagnostic and current results.
The ISP branch now compiles an internal IPP and WM10 backend. Its register sequence has run only against simulated MMIO. No live caller, media link, V4L2 capture node, IRQ subscription or hardware frame exists yet. RDI remains the active route. Nothing was built in the fingerprint output or deployed to the phone.

## Corrected sensor contract

The OV driver rmx3371-ov.c at lines 260, 269 and 286 advertises SBGGR10_1X10. Camera HAL Camss.cpp lines 41–42 negotiates that bus code and SBGGR10P but interprets samples as RAW10_RGGB. The previous dry-run trigger required SRGGB10P and would miss this sensor. The branch now checks the negotiated BGGR label. Neither the HAL nor the sensor was changed. Preserve Bayer phase and determine actual colour order with a chart before publishing a processed format.

## Implementation

The Makefile links camss-rawdump-480.o into CAMSS. Source and interface are in drivers/media/platform/qcom/camss/camss-rawdump-480.{c,h}. The backend requires an exclusive powered and halted full CSID0 and IFE0 on SM8250, PHY2, no enabled RDI pads or test generator, and OV64B dimensions. The existing en_vc mask is indexed by source pad. A future PIX link must be tracked separately.

|Stage|Implementation and evidence|
|---|---|
|IPP|Decode RAW10 VC0/CID0. CFG0 candidate 0x802b20e3 includes store, both crop axes and measurement. CFG1 post-IRQ strobe. Stock drop and subsample pairs and recovery value 9. See cam_ife_csid_core.c 1704–1836.|
|Window|2048×1536 from x=1288, y=966. Inclusive ends 3335, 2501. H 0x0d070508 and V 0x09c503c6. This is a center crop.|
|WM10|Single plane at VFE-relative 0xb600. CFG 1, size 0x06000800, pitch 4096, increment 6291456 bytes. PLAIN16_10 enum 5 OR 0x10 for LSB alignment gives 0x15. See cam_vfe_bus_ver3.c 48–54, 475–485, 632, 895–897, 1291–1295, 1390–1395, 3071–3090, 3128.|
|DMA|Require nonzero 16-byte-aligned IOVA, a complete 6 MiB allocation and last byte within 32 bits. Only the exact test pitch is accepted. This is a software restriction pending hardware measurements. Never pass a physical address or an arbitrary user address.|
|Completion|Bus status bit 9 is group 3 plus shift 6. Accept once while running. An error in the same snapshot overrides done. Only a future ISR can provide actual status.|
|Halt|CTRL low bits 0 request frame-boundary halt, 1 resumes. Poll status bit 0 every 1000 µs for up to 100 ms. Timeout retains ownership and reports fault. Confirmed halt disables WM10 and IPP. See cam_ife_csid_hw_intf.h 149–151 and cam_ife_csid_core.c 2001, 2165, 2899.|

A completion notification does not guarantee that the hardware has stopped. The future caller must serialize IRQ and state transitions, stop the source, drain or reset the bus, synchronize IRQs and retain the mapping until the device cannot write. Do not return a buffer on the first interrupt alone. A failed latch leaves an armed WM and a faulted owner. Stop and recover before reuse. A failed prepare callback must unwind its own partial writes.

## Checks performed

- ARM64 clang r596125 rebuilt both modified CAMSS objects and built-in.a in /root/rom/notes/isp480/out. No boot image or full kernel link. Kernel patch check reported zero errors and the generic new-file MAINTAINERS warning.
- Host fixture compiles the driver source with a simulated device and MMIO. It exercises missing hooks, unsupported routes and format, capacity, stride, 32-bit DMA boundary, register order and selected values, all non-WM10 IRQ bits, duplicate completion, combined error, failed latch and halt timeout. Polling is simulated and does not prove timing or actual DMA safety.
- The original geometry sweep and register index comparison still pass. The synthetic frame checker verified 3145728 samples, a single-bit error and invalid upper bits. [Linux 10-bit Bayer storage](https://docs.kernel.org/6.14/userspace-api/media/v4l/pixfmt-srggb10.html) describes the target 16-bit little-endian layout.
- The RMX3371 and SM8250 Realme cam_vfe480.h files match byte for byte. The OnePlus SM8250 reference also supplies hardware tables. No verified RAW tap selector sequence was identified in the three inspected kernel references.

Run from the ISP worktree after the [baseline build](README.md).

```sh
sh tools/testing/isp480/run-rawdump.sh
python3 tools/testing/isp480/check-frame.py --selftest
```

When actual captures exist, supply a 4624×3468 packed RAW10 RDI frame with 5792-byte rows followed by the 2048×1536 WM10 output. Use the same scene and locked exposure. The tool reports mismatches, mean absolute error and peak. Use --exact only for identical input samples. Separate sensor exposures include noise and a non-bypassed tap may change values.

```sh
python3 tools/testing/isp480/check-frame.py rdi.raw wm10.raw
```

## Conditions before live capture

1. Resolve PP mux, raw tap selection, crop/clamp programming and TOP update mask from matching Titan 480 configuration evidence. Stock CAMIF writes 0x41, which overlaps LCR. Its use in this isolated path remains unverified. Required prepare_tap and latch hooks have no production implementation. Missing hooks return -EOPNOTSUPP before MMIO. The host fixture alone supplies mocks.
2. Integrate RX setup and exclusive media ownership, runtime PM, bandwidth, stale IRQ clearing, grouped IRQ handling and timeout/reset paths. Keep PIX distinct from the fourth Lite RDI. Do not enable simultaneous RDI. Validate a stopped sensor or single-frame source first.
3. Queue a driver-owned mapped buffer with guard checks. Check SOF, EOF, measured dimensions, bus overflow and violations. Verify quiescence on success and timeout, then compare real frames. Recheck RDI on all cameras before integration with the HAL or a merge.
