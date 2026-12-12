# QNX 8.0 UVC Camera ABI & Kernel Trace Notes (Raspberry Pi 4B)

This note records the hardware-verified QNX Neutrino 8.0 (`aarch64le`) UVC camera ABI findings and kernel trace capture workflow used by `neutrino-vision-hud`.

---

## 1. Verified Hardware & Driver Configuration
- **Target:** Raspberry Pi 4B (`BCM2711`, 4x Cortex-A72, 8 GB RAM), QNX 8.0.0 `procnto-smp-instr`
- **USB Webcam:** Steren COM-126 (`0x09da:0x2704`) attached via `/dev/usb/io-usb-otg`
- **Sensor Config:** `/etc/config/sensor/sensor_rpi4.conf` -> `SENSOR_UNIT_4` (`type = usb_camera`, `/dev/sensor/camera4`)

## 2. QNX 8.0 `libcamapi.so.1` Binary ABI Findings
1. **Camera Open Mode (`camera_open`):**
   - `sensor_service` rejects `camera_get_parameter` with `EACCES` (`13: Permission denied`) when a UVC camera handle is opened with `CAMERA_MODE_RW | CAMERA_MODE_ROLL` instead of `CAMERA_MODE_RO` (or when `CAMERA_MODE_RO | CAMERA_MODE_RW | CAMERA_MODE_ROLL | CAMERA_MODE_PREAD` permissions conflict with the active sensor service session).
   - Opening strictly with `CAMERA_MODE_RO` (`camera_open(CAMERA_UNIT_4, CAMERA_MODE_RO, &handle)`) connects cleanly (`unit 0x4 stream 0x0: entered state: CONNECTED (err:0)`).
2. **Viewfinder Format (`ycbycr` Format `14` & MJPEG Format `48`):**
   - On QNX 8.0 `libcamapi.so.1`, `CAMERA_FRAMETYPE_YCBYCR` (YUY2 4:2:2 packed) is delivered as **`frametype == 14`** at `640x480`, while compressed MJPEG is delivered as **`frametype == 48`**.
   - `examples/neutrino_vision_hud.cpp` handles `frametype == 14` (`YCBYCR`/YUY2), `frametype == 48` (MJPEG via QNX native `libjpeg` with 1/2 IDCT downscaling), `NV12`, and `RGB8888`, with safe fallback geometry (`640x480`, `stride = width * 2`) when `framedesc.ycbycr` fields are zeroed.
3. **Avoid Unverified `CAMERA_IMGPROP_*` Overrides:**
   - Calling `camera_set_vf_property` with unverified enum IDs before `camera_start_viewfinder` returns `EINVAL` (`22`). Starting `camera_start_viewfinder(handle, vf_cb, nullptr, &mailbox)` directly uses the camera's negotiated format cleanly.

## 3. Core Isolation & QNX System Profiler Trace Capture
To eliminate BCM2711 `GIC-400` USB/HDMI hardware IRQs on Core 0 from perturbing the 1 kHz real-time control loop:
- **Core 3 (`0x08`):** `rt_watchdog --duration 0 --prio 50 --rt-runmask 0x08 --shm`
- **Core 2 (`0x04`):** `neutrino-llm-resmgr --runmask 0x04` (Gemma 2 2B `Q4_K_M`)
- **Core 1 (`0x02`):** `neutrino-vision-hud` (`libcamapi` + `libscreen` HUD + async LLM client)
- **Cores 0–2 (`0x07`):** Optional `[S]` / `--stress` CPU + memory-bandwidth workers (never touching Core 3)

### Capturing a 5-Second Kernel Trace for QNX System Profiler
```sh
# On the Raspberry Pi 4B target (while run_vision_demo.sh is active):
tracelogger -n 0 -s 5 -f /tmp/neutrino_trace.kev
```
Transfer `/tmp/neutrino_trace.kev` to the host and open it in **QNX Momentics IDE -> System Profiler** to inspect thread scheduling, `MsgSend`/`MsgReply` IPC events, and Core 3 `SCHED_FIFO` determinism under live `[S]` stress.
