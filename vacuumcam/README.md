# vacuumcam

Stream the front camera of a rooted, [Valetudo](https://valetudo.cloud/)-running Dreame robot vacuum to your browser. You can drive it around like a small RC car and watch what it sees.

`vacuumcam` is a small C program, about 330 lines, that runs on the robot:

```
/dev/video0 (front camera, V4L2)  →  firmware's hardware H.264 encoder  →  TCP :6969  →  go2rtc  →  browser (WebRTC / MSE)
```

- **No extra binary blobs.** Capture uses standard Linux V4L2. Encoding uses `libvencoder.so` and `libMemAdapter.so`, which already ship in the stock firmware. Nothing proprietary needs to be downloaded or copied onto the robot.
- **Camera is off unless someone is watching.** The sensor powers up when the first client connects and powers down when the last one leaves.
- **Lightweight.** It uses about 2% of one CPU core and under 2 MB of RAM. The hardware encoder does the work.

## Compatibility

Tested on a **Dreame L10s Ultra** (product `r2228`, Allwinner sun50iw10 SoC, `ov8856` front camera) running firmware from 2024-10 with Valetudo.

Other Dreame models with the same SoC and CedarC encoder will probably work, possibly with a different `-d` device or resolution. To check a robot:

```sh
ls /usr/lib/libvencoder.so /usr/lib/libMemAdapter.so   # encoder libraries present?
cat /sys/class/video4linux/video*/name                 # V4L2 capture nodes
cat /sys/class/video4linux/v4l-subdev*/name            # sensors (e.g. ov8856_mipi)
```

## Why this exists

This is a **drop-in replacement for [vacuumstreamer](https://github.com/tihmstar/vacuumstreamer).** The output is the same raw H.264 on the same port, so existing go2rtc configs keep working. It replaces `video_monitor`, `libtrecorder.so`, the `vacuumstreamer.so` LD_PRELOAD shim, and the `/ava/conf/video_monitor` and `/mnt/private` bind-mount workarounds.

The original vacuumstreamer ran `video_monitor`, a binary taken from an older Dreame firmware, which links against Allwinner's `libtrecorder.so`. Newer firmware no longer includes that library, so vacuumstreamer stopped working after updating. The only workaround was copying a `.so` out of an old firmware image.

Disassembling `libtrecorder.so` showed it's a thin wrapper: plain V4L2 ioctls for capture, plus calls into `libvencoder.so`, which the current firmware still ships. `vacuumcam` does the same thing directly. All struct layouts and constants were checked against the firmware's own `libawrecorder.so`. The comments in [vacuumcam.c](vacuumcam.c) explain where every number comes from.

## Building

You need [Zig](https://ziglang.org/download/) 0.13, used as an aarch64 cross-compiler that can target the robot's old glibc. You don't need the robot or any vendor files.

```sh
./build.sh
# zig not on PATH:
ZIG=/path/to/zig ./build.sh
```

This produces `./vacuumcam`. The two firmware libraries it uses (`libvencoder.so` and `libMemAdapter.so`) are only needed at runtime, where they're loaded from the robot's `/usr/lib`. For the build, `build.sh` generates tiny stand-in libraries with the same names and function names in `./stubs/`, which is all the linker needs.

## Installing

```sh
ssh root@${ROBOT_IP} "mkdir -p /data/dreame-maploader-web-ui/vacuumcam"
scp -O vacuumcam root@${ROBOT_IP}:/data/dreame-maploader-web-ui/vacuumcam/vacuumcam
ssh root@${ROBOT_IP} "chmod +x /data/dreame-maploader-web-ui/vacuumcam/vacuumcam"
```

You also need [go2rtc](https://github.com/AlexxIT/go2rtc) (tested with v1.9.15) to turn the raw stream into something a browser can play:

```sh
ssh root@${ROBOT_IP} "curl -L https://github.com/AlexxIT/go2rtc/releases/download/v1.9.15/go2rtc_linux_arm64 -o /data/dreame-maploader-web-ui/vacuumcam/go2rtc && chmod +x /data/dreame-maploader-web-ui/vacuumcam/go2rtc"
```

To start both on boot, add this to `/data/_root_postboot.sh`:

```sh
if [[ -f /data/dreame-maploader-web-ui/vacuumcam/vacuumcam ]]; then
    /data/dreame-maploader-web-ui/vacuumcam/vacuumcam > /dev/null 2> /tmp/vacuumcam.log &
    /data/dreame-maploader-web-ui/vacuumcam/go2rtc -c '{"streams": {"tcp_magic": "tcp://127.0.0.1:6969"}}' > /dev/null 2>&1 &
fi
```

Then open `http://${ROBOT_IP}:1984` and click the `tcp_magic` stream. If you use the firewall rules from the [blog post](https://anthony-zhang.me/blog/offline-robot-vacuum/), port 1984 (go2rtc UI) and 8555 (WebRTC) must be allowed from wherever you watch. Port 6969 itself doesn't need to be exposed when go2rtc runs on the robot.

## Usage

```
vacuumcam [-d /dev/video0] [-p 6969] [-W 864] [-H 480] [-f 15] [-b 1000000] [-g 15]
```

| Option | Default | Meaning |
| --- | --- | --- |
| `-d` | `/dev/video0` | V4L2 capture device (front camera) |
| `-p` | `6969` | TCP port to serve H.264 on |
| `-W`, `-H` | `864`, `480` | Resolution (the stock camera config) |
| `-f` | `15` | Frames per second |
| `-b` | `1000000` | Target bitrate in bits/s (stock firmware used 600000) |
| `-g` | `15` | Keyframe interval in frames; also the worst-case startup delay for a new viewer |

Logs go to stderr: connections, camera start/stop, and errors. The encoder library prints a lot of debug output on stdout, so send stdout to `/dev/null`. The warning `iniparser: cannot open /data/config/video_monitor/cedarc.conf` is harmless.

### Quick checks

```sh
# On another machine: is the stream valid?
ffprobe -v error -show_entries stream=codec_name,width,height tcp://${ROBOT_IP}:6969
# (only works if port 6969 is reachable, e.g. via `ssh -L 6969:127.0.0.1:6969 root@${ROBOT_IP}`)

# On the robot:
cat /tmp/vacuumcam.log
```

If it stops working, restart it by hand:

```sh
killall vacuumcam; /data/dreame-maploader-web-ui/vacuumcam/vacuumcam > /dev/null 2> /tmp/vacuumcam.log &
```

## Notes and limitations

- **Video only.** The robot's microphone isn't used.
- **One process can use the camera at a time.** If something else has `/dev/video0` open, `vacuumcam` disconnects the client and retries on the next connection. It exits after 5 failed starts in a row. The robot's own navigation process (`ava`) uses a different camera node (`/dev/video2`), so they don't conflict.
- **Slow clients are dropped, not waited for.** A viewer that falls about 8 seconds behind is disconnected so it can't stall the camera for everyone else. go2rtc reconnects automatically.
- **Picture quality in low light is whatever the sensor gives.** No ISP tuning is done beyond the driver defaults.

## Credits

- [tihmstar/vacuumstreamer](https://github.com/tihmstar/vacuumstreamer): the original approach to getting video off these robots.
- [brunsy/vacuumstreamer](https://github.com/brunsy/vacuumstreamer): reverse-engineering notes on the TRecorder setup sequence and the missing in-band SPS/PPS.
- [Valetudo](https://valetudo.cloud/) and [go2rtc](https://github.com/AlexxIT/go2rtc).
