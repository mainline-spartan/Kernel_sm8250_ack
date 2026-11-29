# Measured hardware status (OnePlus 8 Pro)

Everything below was measured on **one OnePlus 8 Pro IN2023 (`instantnoodlep`)** on 2026-11-20, running kernel `7.2.0-gb56ee7a86da4` from commit [b56ee7a86da4](https://github.com/omnipha/linux-qualcomm-sm8250/commit/b56ee7a86da4) on this `omnipha` branch, with a postmarketOS-based root filesystem. The results apply only to this unit and this kernel; they do not establish support for other devices, other hardware revisions, or later commits.

## Verified on the test device

| Component | Observed status |
| --- | --- |
| Boot and storage | The kernel boots and mounts the ext4 root filesystem with the custom boot setup. |
| Display | The native panel works at 1440x3168 at 120 Hz. |
| Touch | The `s6sy761` touchscreen works. |
| GPU | The Adreno 650 works with freedreno (mesa), using firmware `a650_zap.mbn`. |
| Wi-Fi | The QCA6390 works with `ath11k`. |
| Bluetooth | The QCA6390 Bluetooth controller works. |
| Audio | The OnePlus 8 Pro sound card with WCD9385 codec works. |
| Battery and charging | The `bq27411` fuel gauge and the `pm8150b-charger` driver report battery data. |
| USB | USB gadget networking (`usb0`) works. |
| Remote processors | `adsp`, `cdsp` and `slpi` are loaded and running. |
| Thermal and cpufreq | 29 thermal zones are exposed; `qcom-cpufreq-hw` controls CPU frequency scaling. |
| Panic log | `ramoops` is active and records kernel oopses across reboots. |

## Measured on kernel `7.2.0-g1a8787818fe1` (2026-11-24)

Same unit (OnePlus 8 Pro IN2023), commit [1a8787818fe1](https://github.com/omnipha/linux-qualcomm-sm8250/commit/1a8787818fe1), cold boot from `boot_b` (no kexec), postmarketOS-based root filesystem. Only what was observed on this boot is listed; the table above was not re-measured.

| Component | Observed status |
| --- | --- |
| Boot | Cold boot from `boot_b`, WLAN (`wlan0`) up, stable for the observation window. |
| Remote processors | `adsp`, `cdsp`, `slpi` running. |
| Thermal | 29 thermal zones; cooling devices include `devfreq-3d00000.gpu` (fix for #1 is active in this build). |
| Task I/O accounting | `/proc/self/io` is readable (fix for #2 is active in this build). |
| SDX55M modem, kernel level | `mhi0` reached **Mission Mode** at 18:30:17 (PBL, SBL, Sahara, Mission Mode). MHI devices DIAG, EFS, MBIM, QMI, IPCR, IP_SW0, IP_HW0 exist. `wwan0` with `wwan0mbim0`, `wwan0qmi0`, `wwan0qcdm0` is present; `mhi_hwip0` and `mhi_swip0` exist. The previous kernel `398cbb77` stayed in SBL with the same inputs. |
| SDX55M modem, userspace | `sdx55-rfsd` serves the modem EFS requests (reads, writes and EFS syncs observed). With the patched ModemManager the ports `mhi_hwip0 (net)` and `qrtr3 (qmi)` are detected; before, ModemManager reported `Failed to find net port`. |
| SIM | QMI UIM reports a card with a USIM application in slot 1 and a card error in slot 2 (no ATR, no card inserted). The SIM is known to work in another system and has no PIN. |

**Modem result after matching the firmware (2026-11-24 21:12, boot ID `6d121e55`, same kernel `7.2.0-g1a8787818fe1`):** with the 17 loader images staged from the booted slot's modem partition (`sdx55-stage.sh stage`, installed set untouched, no partition written) and one reboot, the modem went online without any other change. DMS operating mode `online`; ModemManager state `registered`, registration `home`, packet service `attached`, access technologies LTE and 5G NR, signal quality 76 to 81 percent, SIM in slot 1 with PIN disabled. Before the staging, 8 of 13 installed boot images differed from the slot's modem partition and the modem stayed `offline` with QMI error 52 (`DeviceNotReady`). The staged set is still in place; the installed firmware set was not repaired.

**Mobile data (2026-11-25, kernel `7.2.0-g6c71d80b5a83`, boot ID `fef93284`):** `6c71d80b5a83` sets `CONFIG_RMNET=m` (commit `arm64: defconfig: enable RMNET for SDX55 MHI data`). The firmware staging is release specific, so it was re-created for the new release (`sdx55-stage.sh stage`) and one reboot followed. Result: ModemManager `registered`, `home`, LTE and 5G NR, signal quality 81, packet service `attached`. `rmnet` was loaded by hand (`modprobe rmnet`); no autoload is configured yet. Data path: NetworkManager profile `mobile-o2` (gsm, APN `internet`, `autoconnect no`, route metric 900) activated with `nmcli connection up mobile-o2 ifname qrtr3`. ModemManager creates `qmapmux0.0` with an IPv4 /30 and a second default route (metric 900); WLAN keeps metric 600. Measured over `qmapmux0.0` only: `ping -I qmapmux0.0 1.1.1.1` 3/3 received (34 to 54 ms), `curl --interface qmapmux0.0 https://example.com` HTTP 200. A first attempt with `mmcli --simple-connect` and `multiplex=none` created a bearer on `mhi_hwip0`, but 100 percent packet loss: use the multiplexed `qmapmux0.0` path.

**Resume failure from M3 (2026-11-25, boot ID `fef93284`, kernel `7.2.0-g6c71d80b5a83`):** 1110 clean runtime-PM cycles (M3 and back to M0, about 315 per hour) from 08:15, then one failure at 11:46:10: `Did not enter M0 state`, `failed to resume device: -5`, `device recovery started`. The PCIe secondary bus reset failed (`retraining failed`, `Data Link Layer Link Active not set`, `Recovery failed: -25`), all MHI devices were removed and ModemManager found no modem until the next reboot at 13:20 (94 minutes). No `firmware crashed` message was logged, so a modem firmware crash is not indicated; the cause of the link loss is not determined. Earlier boots on the same unit: 157 and 1251 cycles, no failure (about 2500 cycles, one failure in total). The driver sets `power/control=on` on the device in `mhi_pci_recovery_work` after a failed recovery. Workaround in use since 13:20: runtime PM locked to `on` for `0002:01:00.0` (modem stays in M0, higher idle power). With the lock: 0 failures, modem registered and data working, observed for about 90 minutes on one boot only; this is not proof of stability.

**GNSS via ModemManager & QMI LOC over QRTR (2026-11-25, boot ID `38de5725`, kernel `7.2.0-g6c71d80b5a83`, commit `6c71d80b5a83`):**
1. *ModemManager standard path:* ModemManager 1.25.95 natively drives the SDX55 Location engine over QRTR through its `qcom-soc` plugin (`qrtr3`). Reported capabilities: `3gpp-lac-ci, gps-raw, gps-nmea, agps-msa, agps-msb`, SUPL `supl.google.com:7275`, XTRA assistance supported. Enabling via `mmcli -m 0 --location-enable-gps-nmea --location-enable-gps-raw` succeeded immediately; refresh rate configurable (tested at 1s). Standard NMEA 0183 sentences ($GPGSA, $GNGNS, $GPRMC, $GNGSA, $GPGSV, $GLGSV, $GPVTG, $GPGGA) were continuously received and exposed on D-Bus (`org.freedesktop.ModemManager1.Modem.Location`, queryable with `mmcli -m 0 --location-get`). Fix status indoors: "No fix, indoor" (fix quality 0 / mode 1 / status 'V', satellites visible in GSV, exactly 0 fixes). Consumers: GeoClue (`geoclue`) consumes location natively from ModemManager over D-Bus (`[modem-gps]` source). State was restored after testing (`mmcli -m 0 --location-enable-3gpp --location-disable-agps-msb --location-set-disable-signal`, refresh rate 0; baseline `enabled: 3gpp-lac-ci`, `signals: no`, GPS engine off).
2. *gpsd & fallback PTY client:* Because the SDX55 on MHI/QRTR exposes no character device node (`/dev/tty*`), ModemManager publishes location exclusively over D-Bus; `gpsd` does not have a D-Bus client backend and requires a character device. The clean-room userspace client `sdx55-gnss.py` serves as a fallback: it connects to QMI LOC on node 3, port 93 and exposes NMEA through pseudo-terminal `/dev/gnss-sdx55` (mode 0666; exists only while the client process runs), successfully verified with `gpsd 3.27.3-r1` (`gpspipe -r` and `gpspipe -w`; `gpsd` inactive, fallback units disabled by default). Mobile data (`qmapmux0.0`) remained fully functional throughout. Outdoor fix and suspend/resume lifecycle remain open ([#11](https://github.com/omnipha/linux-qualcomm-sm8250/issues/11)).

**Update 2026-11-29 (kernel `7.2.0-ga9a912406fd2`):** data across reboots verified without manual steps. `rmnet` loads from `modules-load.d`, the NetworkManager profile has `autoconnect yes`, and NetworkManager activated it by itself about 60 s after boot. Wi-Fi/cellular route failover works by metric in both directions; already open TCP connections stay on the lost Wi-Fi route for about 60 s (no `CONFIG_INET_DIAG_DESTROY`).

**MHI runtime-PM policy root cause and event-driven rule (2026-11-29, Issue #12):**
- *Root cause of `power/control` reset:* At boot (14:10:10), the previous oneshot `mb005-modem-pmtest.service` set `power/control=on` while the SDX55M was still in SBL loading images via Sahara. At 14:10:13, the modem reached Mission Mode; `drivers/bus/mhi/host/pci_generic.c` (`mhi_pci_status_cb`) received `MHI_CB_EE_MISSION_MODE` and called `pm_runtime_allow(&pdev->dev)`. This reset `power/control` back to `auto`, allowing runtime PM to place `0002:01:00.0` into M3 (`suspended`).
- *Event-driven rule:* Replaced `mb005-modem-pmtest.service` (disabled) with an event-driven udev rule `80-sdx55-pm.rules` matching MHI subsystem Mission Mode uevents (`ACTION=="change", SUBSYSTEM=="mhi", KERNEL=="mhi[0-9]*", ENV{EXEC_ENV}=="MISSION MODE", ATTR{../power/control}="on"`) and data network interfaces (`mhi*_IP_HW0`, `mhi_hwip*`). The rule holds `power/control=on` deterministically without fixed sleeps.
- *Userspace packages built:*
  - `modemmanager-1.25.95_git20261005-r8`: clean-room patch `0007-broadband-modem-qmi-reset-only-net-subsystem-ports.patch` (restricts `reset_ports` to `MM_PORT_SUBSYS_NET` to prevent assertions when modem is recreated without a SIM). Built and installed live; mobile data (`mobile-o2` over `qmapmux0.0`) verified with ping 3/3 (0% packet loss, 32-33 ms) and route metrics (Wi-Fi 600, cellular 900).
  - `networkmanager-99991.58.0-r3`: clean-room patch `0002-manager-preserve-modem-connections-during-suspend.patch` (prevents device takedown for `NM_DEVICE_TYPE_MODEM` during system suspend, preserving bearer and IP allocation). Built and staged (SHA-256 `1acf3dee5e402d8098e26682a3fa70e3bb20bca95f744b588a829c10a76c8429`); live evaluation of the sleep path requires system suspend (`s2idle`), which requires owner authorization.

**Not measured yet:** IPv6 payload over cellular, SMS, calls, IMS, outdoor GNSS fix and suspend/resume lifecycle ([#11](https://github.com/omnipha/linux-qualcomm-sm8250/issues/11)), 5G NR data (LTE only observed in the last session). The Sahara driver logs one DL callback error `-107` shortly after Mission Mode; its meaning is unknown. This is one unit.

The userspace side is described in [modem-userspace/README.md](modem-userspace/README.md).

## Measured on kernel `7.2.0-ga9a912406fd2` (2026-11-27)

Same unit (OnePlus 8 Pro IN2023, `instantnoodlep`), commit [a9a912406fd2](https://github.com/omnipha/linux-qualcomm-sm8250/commit/a9a912406fd2), boot ID `afecbd69-0b00-4944-8356-1d2862215e93`, cold boot from `boot_b`, postmarketOS-based root filesystem. Only what was observed on this boot is listed.

| Component | Observed status |
| --- | --- |
| Remote processors | `adsp`, `cdsp`, `slpi` running. SLPI (`remoteproc0`) booted cleanly and remained stable without watchdog bites or crash loop across observation window. |
| Accelerometer | Verified live with `ssccli --sensor accelerometer` and `monitor-sensor`. Measured values: $X \approx 0.58 - 0.60\,\text{m/s}^2$, $Y \approx 0.43 - 0.45\,\text{m/s}^2$, $Z \approx 9.89 - 9.92\,\text{m/s}^2$; tilt detection reports `face-up`. |
| Gyroscope | Verified live via `ssccli --sensor gyroscope` and `libssc`. Measured values: $X \approx -0.0127 - -0.0139\,\text{rad/s}$, $Y \approx -0.0043 - -0.0055\,\text{rad/s}$, $Z \approx 0.0027 - 0.0039\,\text{rad/s}$. |
| Ambient Light | Verified live with `ssccli --sensor light` and `monitor-sensor`. Measured values: $\approx 350 - 360\,\text{Lux}$. |
| Proximity | Verified live with `ssccli --sensor proximity` and `monitor-sensor`. Reports `FAR` (binary state `0`). |
| Magnetometer / Compass | **Verified Live** via `ssccli -v --sensor magnetometer` and `monitor-sensor --compass` (MMC5603). Measured field: $X \approx 121.0 - 122.4\,\mu\text{T}$, $Y \approx -18.9 - -19.7\,\mu\text{T}$, $Z \approx 78.0 - 79.8\,\mu\text{T}$. Compass heading: $\approx 285.0^\circ$. Root cause: SMEM item 130 sensor layout required 2 sources per sensor (stride 372 bytes, placing mag at offset 748). Fixed in `2620e8e643a6` and `a9a912406fd2`. |
| Additional SSC Algorithms | `gravity`, `game_rv`, `tilt`, `amd` (absolute motion detector), `rmd` (relative motion detector) are active and responsive via `libssc`. |
| `iio-sensor-proxy` & `hexagonrpcd` persistence | Persistent across reboots: `hexagonrpcd-sdsp.service` enabled with `-w /var/lib/hexagonrpcd/sensors-registry`, aliased to `hexagonrpcd.service`, and triggered on device arrival via udev rule `/etc/udev/rules.d/80-hexagonrpcd.rules`. `iio-sensor-proxy` udev override (`/etc/udev/rules.d/80-iio-sensor-proxy.rules`) exposes accelerometer, ambient light, proximity, and compass. |
| SDX55M Modem | Mobile data connection verified over `qmapmux0.0` (`ping -I qmapmux0.0 1.1.1.1` 0% packet loss, 44-64 ms round-trip time). Runtime PM set to `on`. |

Detailed SSC sensor setup and architecture are documented in [sensors.md](sensors.md).

## Known open issues

- GPU devfreq thermal cooling was disabled in the kernel config; a source fix (`CONFIG_DEVFREQ_THERMAL=y`) was merged in `8cd047b96e1e` on 2026-11-21 and [#1](https://github.com/omnipha/linux-qualcomm-sm8250/issues/1) is closed; on-device verification still requires flashing the new kernel.
- Per-task I/O accounting was disabled in the kernel config, so `/proc/self/io` was unavailable; a source fix (`CONFIG_TASKSTATS=y`, `CONFIG_TASK_XACCT=y`, `CONFIG_TASK_IO_ACCOUNTING=y`) was merged in `9763e16ad036` on 2026-11-21 and [#2](https://github.com/omnipha/linux-qualcomm-sm8250/issues/2) is closed; on-device verification still requires flashing the new kernel.
- The RTC cannot store time on this kernel; `hwclock --systohc` fails with `ENODEV`. A source fix (PM8150 SDAM2 offset cell, `CONFIG_NVMEM_SPMI_SDAM=y`) was merged in `7e5c7b1ce280` on 2026-11-20 and [#3](https://github.com/omnipha/linux-qualcomm-sm8250/issues/3) is closed; on-device verification still requires flashing the new DTB.
- The SDX55M modem reaches Mission Mode and registers on the home network on this unit with `1a8787818fe1` plus a matched firmware set (see above). IPv4 mobile data works on this unit with `6c71d80b5a83` (see above). [#4](https://github.com/omnipha/linux-qualcomm-sm8250/issues/4) is closed: Mission Mode, WWAN ports, registration and IPv4 data are measured on this unit; the resume failure above is documented, any new modem problem gets a new issue. GNSS is tracked in [#11](https://github.com/omnipha/linux-qualcomm-sm8250/issues/11) (userspace QMI LOC client `sdx55-gnss.py` verified with NMEA and gpsd indoors; outdoor fix and suspend/resume remain open).
- SSC sensors (accelerometer, gyroscope, light, proximity, magnetometer/compass) are verified live on this unit with commits `a6e6be3303c6`, `2620e8e643a6`, and `a9a912406fd2` ([#6](https://github.com/omnipha/linux-qualcomm-sm8250/issues/6)).

## Not verified

- Camera hardware (IMX689, IMX586, IMX471, S5K3M5, GC5035 and focus actuators) is present in the device tree and its drivers are built, but capture, camera GUI and image quality are not verified; a device tree and a compiled driver are not proof of a working camera.
- Suspend/resume, SMS, calls and NFC are unverified. Mobile data is verified for IPv4 on one unit only. GNSS has indoor NMEA reception verified, but no outdoor fix.
