# Automatic framing (sp12autoframe)

Windows Studio Effects' *Automatic framing* for the front camera: a GStreamer
element that sits in the hardware-ISP relay, finds the face(s) with a YuNet
detector on the NPU (OpenVINO) and crops a 16:9 window out of the 4K ISP
output that follows them, scaled to 1080p. Plan and findings:
`docs/auto-framing-plan.md`.

```
icamerasrc (IMX681, PSYS, NV12 1920x1080) ! sp12autoframe mode=isp ! videoconvert  →  v4l2-relayd → loopback → PipeWire
        ▲ zoom-region "l,t,r,b" (active-array px) ──┘
```

Two modes. `mode=isp` (the package default, needs sp12-camera-hal
2025.12.10-4 or later): the element passes 1080p through, runs the detector
on it, maps detections into sensor active-array coordinates through the
window it sent `isp-latency` frames earlier, and sets `zoom-region` on the
upstream icamerasrc; the ISP's output scaler crops and scales (the HAL's
pan-tilt-zoom path, unblocked by `isp/patches/hal-zoom-region.patch`).
`mode=crop`: 4K in, the element crops and scales on the CPU (the stage-1
path, kept for hardware without the patched HAL).

## Layout

- `src/gstsp12autoframe.cpp`: the element (`GstVideoFilter`, NV12 in at any
  size, NV12 out at the negotiated size). Properties: `enable`, `device`
  (NPU, falls back to GPU, CPU), `model`, `det-width`/`det-height`,
  `max-zoom`, `face-frac`, `headroom`, `speed`, `hold-time`, `group`,
  `detect-interval`, `control-file`, `draw-boxes`, `face-ae` (send the
  faces upstream as icamerasrc `face-regions` for face-based exposure, also
  with framing off; needs sp12-camera-hal 2025.12.10-10).
- `src/gstsp12blur.cpp`: background blur (0.10), in place on the 1080p
  output: a person mask from PP-HumanSeg on the NPU every `interval` frames
  (0.13: 384x224 input with compact 96x56 logits overlapped asynchronously
  with CPU work, motion-adaptive temporal smoothing, small-island removal,
  and a fast BT.709 colour guided filter evaluated and blended in place at
  full 1080p luma resolution with exact tile skipping), and the frame mixed
  by it with a copy shrunk 8x (area-averaged), stack-blurred and scaled back.
  Properties: `enable` (off), `device`, `model`, `strength` (1-20, 5),
  `interval` (1), `control-file` (`background=off|blur|image`, older
  `blur=on|off`, `blur-strength=N`, polled every 5 frames), `cache-dir`,
  `background` (`blur`/`image`, 0.11) and `image-file` (raw NV12 at the
  video's size and colour, `/run/sp12/background.nv12`). Off, it is in
  passthrough and loads nothing. Both image and blur run segmentation on
  every frame in ~3.2 ms per 1080p frame. The relay never decodes an image:
  `sp12-autoframe --background-image` converts it with ffmpeg.
- `src/segmenter.{h,cpp}`: PP-HumanSeg through OpenVINO (person
  probability). The model's Resize ops have fixed 192x192 sizes; they are
  rewritten as scale factors at load, so it runs at any multiple of 32. The
  redundant full-res Resize + Softmax tail is stripped so the NPU returns
  compact H/4 x W/4 logits asynchronously (`start`/`wait`).
- `src/ovutil.h`: shared OpenVINO setup: u8 BGR input converted on the
  device, the model cache (`cache-dir`, default `$CACHE_DIRECTORY` from the
  unit's `CacheDirectory=sp12-autoframe`, so the NPU compile happens once).
- `src/framing.h`: the controller (target box, dead zone, critically damped
  spring, presence hysteresis, hold). `proto/framing.py` is the same thing in
  Python; keep them in step.
- `src/yunet.{h,cpp}`: YuNet through OpenVINO, output decoding and NMS.
- `proto/`: stage-0 prototypes: `run_frames.py` (detector on the recorded
  frames under `private/camera/frames`), `sim.py` (controller on a synthetic
  track, writes `sim.csv`), `ppm2nv12.py` (test clip for the element).
- `install-dev.sh` / `uninstall-dev.sh` (root): stage the plugin, the model
  and a HAL config copy with 4K output under `/opt/sp12-autoframe-dev`, add
  the relay drop-in (plugin path, config path, NPU device access), rewrite
  the relay's source pipeline (`AUTOFRAME_MODE=isp` for ISP mode), restart
  the relay. For hacking on the element; `install-package.sh` (root)
  replaces it with the package, `install-isp-dev.sh` installs a freshly built
  HAL package plus the element in ISP mode.
- `tools/zoom-region-test.py`: drives icamerasrc's `zoom-region` directly
  (zoom, two-axis pan, corner, full view) and saves frames; run as root
  against a dev prefix.
- `../pkg/sp12-autoframe`: the package: the plugin in `/usr/lib/gstreamer-1.0`,
  the model in `/usr/share/sp12`, the toggle, a second relay environment file
  (`/etc/v4l2-relayd.d/sp12-front-autoframe.env`, loaded after the relay's
  own by the unit drop-in so its `VIDEOSRC` wins and removing the package
  leaves the plain relay), the NPU device rule for the unit, tmpfiles for
  `/run/sp12`, and a user unit that restores the saved settings at login.
  Needs the 4K entries in the HAL profile (sp12-camera-hal built from
  `isp/config/sensors/imx681-uf.json` after 2026-11-05).
- `../userspace/omarchy/plugins/sp12.autoframe`: Omarchy bar widget (Quickshell
  QML): a camera icon in the bar (right-click switches), and a popup with
  Follow me / Full view, Loose / Normal / Tight presets, sliders for face
  size, zoom limit, headroom, speed and hold, the background (Off / Blur /
  Image, the blur strength, a grid of the pictures in
  `~/.config/sp12/backgrounds`), the detection-box overlay and a reset. It watches `/run/sp12/autoframe` and drives everything through the
  tool, so CLI and widget stay in sync. `sp12-autoframe plugin install` copies
  it to `~/.config/omarchy/plugins` and enables it; `omarchy-shell
  sp12.autoframe open|close|toggle` summons it.
- `../userspace/usr/local/bin/sp12-autoframe`: user-side control
  (`auto|off|toggle|status|restore`, `--face F`, `--zoom N`, `--headroom H`,
  `--speed S`, `--hold T`, `--boxes on|off`, `--face-ae on|off`,
  `--background off|blur|image`, `--background-image FILE` (kept in
  `~/.config/sp12/backgrounds`, rebuilt into `/run` at login),
  `--blur on|off|toggle`, `--blur-strength N`) through `/run/sp12/autoframe`,
  re-read by the element within a second, and saved to
  `~/.config/sp12/autoframe.conf`.

## Build and offline test

```sh
meson setup build && ninja -C build
# a test clip from recorded frames, then the element on it, boxes drawn:
python proto/ppm2nv12.py /tmp/x/front.nv12 private/camera/frames/front-cam0-stream0-*.ppm
GST_PLUGIN_PATH=build gst-launch-1.0 filesrc location=/tmp/x/front.nv12 ! \
  rawvideoparse format=nv12 width=1920 height=1080 framerate=30/1 ! \
  sp12autoframe model=/usr/share/irlume/models/face_detection_yunet_2023mar.onnx draw-boxes=true ! \
  video/x-raw,width=960,height=540 ! videoconvert ! pngenc ! multifilesink location=/tmp/x/out-%03d.png
```

`GST_DEBUG=sp12autoframe:5` logs the per-frame cost every 300 frames;
`GST_DEBUG=sp12blur:5` the same for the blur. The blur on its own:

```sh
GST_PLUGIN_PATH=build gst-launch-1.0 filesrc location=/tmp/x/front.nv12 ! \
  rawvideoparse format=nv12 width=1920 height=1080 framerate=30/1 ! \
  sp12blur enable=true model=/usr/share/sp12/human_segmentation_pphumanseg_2023mar.onnx ! \
  videoconvert ! pngenc ! multifilesink location=/tmp/x/blur-%03d.png
```

## Model

YuNet `face_detection_yunet_2023mar.onnx` and PP-HumanSeg
`human_segmentation_pphumanseg_2023mar.onnx` (both OpenCV Zoo, Apache-2.0,
pinned to one commit in the PKGBUILD). Nothing from Microsoft's effect pack
is used. For the blur, MediaPipe's selfie segmenters do not load in OpenVINO
(custom `Convolution2DTransposeBias` op) and MODNet missed half the body in
low light and costs 8-30 ms on this NPU; PP-HumanSeg takes 1.1 ms.
