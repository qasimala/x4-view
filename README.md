# X4 View

Use an Insta360 X4 as a webcam on Linux. Point a flat 16:9 view anywhere in the live 360° panorama or frame the camera’s 1080p feed. Share the result with OBS and other apps through PipeWire or V4L2.

![X4 View showing the framing controls and Image panel with a synthetic test pattern](docs/x4-view.png)

X4 View is an independent project tested on CachyOS with KDE Plasma, Wayland and an Insta360 X4. It works with live USB video. It does not edit recorded `.insv` files.

## Build and run

You need a C++20 compiler, pkg-config, Qt 6 Widgets and OpenGL Widgets, FFmpeg’s libswscale and libavutil, and GStreamer with the app and PipeWire plugins. Use a graphical session with OpenGL ES 3.0 support and a running PipeWire session that exposes V4L2 cameras.

On Arch Linux or CachyOS with PipeWire already running, install the dependencies and build the app.

```sh
sudo pacman -Syu --needed git gcc pkgconf qt6-base ffmpeg gstreamer gst-plugins-base-libs pipewire gst-plugin-pipewire
git clone https://github.com/qasimala/x4-view.git
cd x4-view
./build-x4-view.sh
./x4-view
```

To test the build without a camera, run `./x4-view --test`. It opens a window, checks framing and image adjustments against a generated pattern, then exits. A successful run prints `Framing tests passed true`.

## Get a picture

1. Connect the X4 with a USB data cable and choose **Webcam Mode** on its screen.
2. In X4 View, select **Preview only**. The first launch starts with the camera off.
3. Choose the source in the top left, then drag to aim and scroll to zoom.

| Source | USB feed | Framing |
| --- | --- | --- |
| **360° view** | 2880 × 1440 MJPEG at 30 fps | Pan around the sphere. Field of view ranges from 35° to 115°. |
| **Lens · 1080p** | 1920 × 1080 MJPEG at 30 fps | Crop, rotate and reposition the flat picture. At 100% you see the widest crop that fits the current roll. |

For the most detail on a face, start with **Lens · 1080p** and press **R**. A 90° crop from the middle of the panorama uses roughly 720 of its 2880 horizontal pixels. Zooming in further magnifies that small area.

The **Image** panel separates camera brightness from digital exposure, contrast, shadows, highlights, saturation, warmth, tint and sharpness. **Bypass** switches off software adjustments while preserving the slider values. The X4’s standard USB controls do not expose ISO or shutter speed.

## Share with other apps

Click **Share to apps**, then select **X4 View** in your receiving app. The virtual camera carries the adjusted picture at 1280 × 720 and 30 fps, without the controls. Select the microphone separately. The app tries both PipeWire and V4L2 and reports when only one is available.

- **Preview only** stops virtual output and keeps the local picture open.
- **Camera off** stops the preview and releases the physical X4 for direct capture.
- X4 View remembers the last camera mode on exit, including sharing. Choose **Camera off** before quitting if you want it to stay off on the next launch. Each source has separate framing settings.

### OBS and V4L2

For OBS’s **Video Capture Device (V4L2)** source, X4 View looks for a `v4l2loopback` device named `X4 View` at `/dev/video42`. PipeWire-only use does not require this module.

If your kernel provides `v4l2loopback`, the module is unloaded and number 42 is free, load it for this boot.

```sh
sudo modprobe v4l2loopback devices=1 video_nr=42 card_label="X4 View" exclusive_caps=1
```

If the module is missing, install a matching module for your kernel or use `v4l2loopback-dkms` with your kernel’s headers. If you already use loopback cameras, add device 42 to your existing configuration. Loading an already active module again does not change its options.

Start **Share to apps** before opening the device picker in OBS. With `exclusive_caps=1`, the virtual camera becomes available for capture once X4 View starts sending frames.

## Controls

| Action | Input |
| --- | --- |
| Pan and tilt | Left-drag |
| Zoom | Scroll |
| Roll | Right-drag, Shift-drag or the roll slider |
| Fine roll | Shift-scroll |
| Level the picture | **L** |
| Reset framing for this source | **R** |
| Show or hide image adjustments | **I** |
| Toggle clean view | **C** |
| Toggle fullscreen | **F** or double-click |
| Restore controls | **Esc** |
| Quit | **Ctrl+Q** |

## Troubleshooting

- **No camera detected.** Check `ls -l /dev/v4l/by-id/` for an entry matching `*Insta360_X4*-video-index0`. Run `wpctl status` to confirm the X4 appears as a video source. X4 View uses `/usr/bin/pw-dump` to find it.
- **Blank preview.** Close any app capturing the physical X4 directly, then select **Camera off** and **Preview only**. Check that `gst-inspect-1.0 pipewiresrc` and `gst-inspect-1.0 pipewiresink` both find their plugins.
- **OBS shows the whole panorama.** Select **X4 View** as the source. Selecting the physical **Insta360 X4** bypasses the framing and image controls.

## License

X4 View is licensed under the [Apache License, Version 2.0](LICENSE).
