# Phase 3 · CAMIFRaw one-shot integration

## Scope and evidence

Branch `rmx3371-ack-7.3-isp480` only. The B50 RDI link and Android provider remain the defaults. The diagnostic temporarily borrows the idle video0 pipeline for IPP and WM10 without starting an RDI writer. This is an experimental kernel-private ioctl, not a stable userspace ABI or a hardware JPEG or preview pipeline.

The reference is the phone's own ARM64 camera.qcom.so, build ID 6d54eea27ec4c8252912c70cdc100f04 in the RMX3371 vendor tree. The following are device-specific observations and hypotheses. No proprietary files are included in the branch.

|Evidence in this build|Interpretation|
|---|---|
|Port names at file offset 0x8c99f0 start Full, DS4, DS16, CAMIFRaw, LSCRaw, GTMRaw.|Raw ports have indices 3, 4, 5.|
|0x50add0–0x50ae2c chooses 0, 1 or 2 in the low two bits for these three IDs. 0x50ae90–0x50aea4 sets bit 4. 0x50a910–0x50a920 submits the same field to 0x30.|Use CORE_CFG_1 = 0x10 after reset for CAMIFRaw. The LSC and GTM alternatives are not enabled.|
|0x50a8a0–0x50a90c and 0x50acb8–0x50ad34|PP CAMIF module at 0x2660 uses enable bits 0 and 8, pattern field at 24. Single exposure uses zero skip/period and all ones IRQ pattern. Pattern 0 is a trial assumption given the OV64B HAL RGGB interpretation.|
|0x50e7b4–0x50e7c4, 0x50ed80–0x50edb8, 0x525e84–0x525ed8 and 0x52691c–0x526990|Raw window at 0x4268, module at 0x4260, round/clamp at 0x4270. Initial values model an already cropped ten-bit stream. Validate against a chart before depending on exact geometry or phase.|
|Realme cam_vfe480.h and cam_vfe_camif_ver3.c|CAMIF latch 0x41 at 0x34, epoch0 at one quarter of the active line interval. Keep LCR and other clients idle.|

## Capture ownership

- Module parameter raw480_test is off by default. The private command requires CAP_SYS_ADMIN, priority, SM8250 VFE0 line 0, a free queue, the OV64B graph and a dedicated 4624×3468 SBGGR10 input. The enabled source pad mask must equal 1 for the borrowed link. Phase 2 used zero before the graph integration.
- The client discovers nodes via the media controller. It refuses pre-enabled source links, restores pad formats and releases only its temporary links. Probe mode only enumerates and opens the video node. The --rdi mode checks three conventional packed Bayer frames using vb2 without saving data. Capture mode examines a volatile buffer and prints scalar measurements. It never saves the scene.
- The kernel pins the pipeline, acquires power, serializes VFE streaming, resets the idle engine, and configures RX, IPP, CAMIF and WM10. During polling, the VFE ISR is disabled to prevent it consuming group 3 status. The receiver and PHY are separate. No caller-provided DMA address is accepted.
- One 6 MiB coherent payload is surrounded by 4 KiB sentinels. The 750 ms completion wait is bounded. Stop the source and PHY, halt IPP, mask and clear the bus, restore IRQ, reset and synchronize before exposing data. A failed final reset retains the allocation until reboot and disables the parameter. Do not retry on a reset failure.
- Require valid samples, both sentinels intact, no bus/size errors, a clean stop and a working RDI fallback. A nonconstant frame alone cannot establish that the selected raw stage or color order is correct.

## Build and checks

Run from the ISP worktree on the build server.

```sh
sh tools/testing/isp480/run-rawdump.sh
sh tools/testing/isp480/build-client.sh
bash /root/rom/notes/isp480/build-image.sh
python3 /root/rom/notes/isp480/abi.py
python3 /root/rom/notes/isp480/pack.py
```

The host MMIO fixture checks the real tap and latch callbacks in addition to the phase 2 fault cases. The build uses its own out directory. The test image retains the B50 ramdisk, DTB and boot arguments. The phone's nine module hashes match the input set. Android discovery passed on temporary kernel #2. Device test results follow separately.

## Device experiments · 21 December 2026

All trials used temporary fastboot boot on RMX3371. The phone reported Titan 0x40800, version 0x20000001. Boot partition SHA256 before testing was 9fedf57a953d4b12032753f7c734ec00cd389e5609f10f09afc55d5bfa75f588 (B50). Nine vendor module files matched by hash and 174 unique imported kernel symbols checked against vmlinux.symvers.

|Trial|Observation|Decision|
|---|---|---|
|1|WM10 done, BUS 0x205, top 0x80. Boundary halt timed out after the sensor was stopped. RDI worked after the camera became idle.|Request IPP halt while SOF and EOF still arrive. Always release source and PHY and reset afterward.|
|2|Two successful transfers, all 3145728 words equal to 63 each time. Conventional RDI showed 87–1023.|A completion IRQ alone is insufficient. Test internal precision before packing.|
|3, clamp 0x3fff0000 and round 6|PIX 85–1023, mean 313.33, variance 41604.22. RDI cropped reference 86–1023, mean 313.63, variance 41504.07.|Keep 14-bit clamp ahead of WM10 PLAIN16_10 packing.|
|3, extra rounding shift|5–63, mean 19.14.|Reject additional shift.|
|3, bypass|BUS 0x5 without bit 9, top 0x80000000. Timeout and recovery.|Keep module 0xc01 enabled.|
|3, original 10-bit limit|Repeated flat 63. Restoring 14-bit limit recovered 84–1023. RDI still worked afterward.|Remove all profile switches from the final kernel.|

The --compare client takes three normal RDI frames, unpacks the exact central 2048×1536 region of the third frame, releases the queue and requests one fresh PIX frame. The first paired run gave Pearson 0.997200 and mean absolute difference 11.301 RAW10 codes across 3145728 sample pairs. The exposures are sequential, so motion, light flicker and noise change these statistics. No scene files are saved. This compares spatial structure and packing, without establishing color calibration or a precise Bayer order.

Hardware test procedure on an idle phone with this test kernel and client only. The kernel switch must return to N even on failure. Do not run during another camera session.

```sh
set -e
p=/sys/module/qcom_camss/parameters/raw480_test
test "$(cat "$p")" = N
trap 'echo N > "$p"' EXIT
echo Y > "$p"
./isp480-oneshot --compare
echo N > "$p"
./isp480-oneshot --rdi
```

## Final temporary boot · kernel #4

Test image at /root/rom/notes/isp480/boot/boot-isp480.img. SHA256 efb2c335dadd51e7779607ed629e01d5ece8113038d737849336b15b9dc9cc3f. Diagnostic client SHA256 7e42de55142a7e515c2fde99f91b09cfce84c58904fcbf4782b32258c72df238.

|Pair|RDI mean|PIX mean|PIX min–max|Pearson|Mean absolute difference|
|---|---|---|---|---|---|
|1|316.74|316.49|83–1023|0.997360|10.799|
|2|316.80|316.49|84–1023|0.997357|10.827|
|3|316.66|315.98|84–1023|0.997379|10.799|

Each pair passed the guard and range checks. BUS 0x205, TOP 0x80, TOP1 0xf, TOP2 zero. Size error, overflow and violation registers were zero. The RX status snapshot included bit 22 (0x4000ff, downstream UNMAPPED_VC_DT). Investigate auxiliary packets before enabling continuous capture. IPP IRQ status was 0x101ff8. A separate three-frame RDI run succeeded after all pairs. The switch returned to N and the test client was removed from the phone. The boot_a digest was unchanged.

**Milestone reached.** Sensor to IPP to WM10 single-frame raw capture is demonstrated on the device. This does not establish continuous video, low power, 1× full field of view, zoom, hardware demosaic, hardware color processing or AF statistics. The next engineering steps are receiver diagnostics, a proper negotiated stream and queue with error recovery, and a separate linear YUV experiment. Keep this privileged interface off by default and remove it before production integration.

After testing, a normal reboot restored installed B50 kernel #7. Android boot completed, all nine modules loaded and four cameras registered. No partition was flashed.
