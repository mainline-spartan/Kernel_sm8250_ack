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
