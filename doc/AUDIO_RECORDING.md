# USB 麦克风音视频录像

项目可选启用 `ALSA + FDK-AAC + fragmented MP4` 录像链路。视频仍由 Rockchip
MPP 编码为 H.264；USB 麦克风输出的 PCM 由 ALSA 采集并编码为 AAC-LC，最终写入同一个
MP4 文件的第二条音轨。RTSP 输出仍是原有的 H.264 视频流，不携带音频。

## 1. Buildroot 依赖

已有 ALSA 开发文件时只需继续启用 FDK-AAC：

```text
BR2_PACKAGE_ALSA_LIB=y
BR2_PACKAGE_FDK_AAC=y
```

在 `/work/linux/buildroot` 中可使用当前 output 目录配置：

```bash
make O=output/rockchip_rk3566 menuconfig
make O=output/rockchip_rk3566
```

重新生成 SDK 后检查 staging：

```bash
find /work/linux/buildroot/output/rockchip_rk3566/staging/usr/include \
  \( -path '*/alsa/asoundlib.h' -o -path '*/fdk-aac/aacenc_lib.h' \)

find /work/linux/buildroot/output/rockchip_rk3566/staging/usr/lib \
  \( -name 'libasound.so*' -o -name 'libfdk-aac.so*' \)
```

本方案直接调用 FDK-AAC，不需要启用 FFmpeg。

## 2. 编译项目

```bash
make clean
make ENABLE_MPP_RTSP=1 ENABLE_AUDIO_RECORDING=1
```

该开关会额外编译 `src/audio/`，并链接 `libasound` 和 `libfdk-aac`。
`ENABLE_AUDIO_RECORDING=1` 必须与 `ENABLE_MPP_RTSP=1` 同时使用。

## 3. 运行

当前 USB 麦克风已经验证支持 `S16_LE / 48000 Hz / mono`，可直接使用：

```bash
./build/rk_capture_demo /dev/video0 1280 720 30 \
  --rtsp \
  --audio \
  --audio-device hw:CARD=Device,DEV=0 \
  --audio-rate 48000 \
  --audio-channels 1 \
  --audio-bitrate 64000 \
  --record-dir /media/sdcard0/recordings
```

音频采集随“开始录像”启动，随“停止录像”结束；仅启动程序或仅观看 RTSP 不会占用麦克风。
可通过网页控制台或 HTTP 接口控制录像：

```bash
curl -X POST http://127.0.0.1:8080/control/record/start
curl http://127.0.0.1:8080/status
curl -X POST http://127.0.0.1:8080/control/record/stop
```

`/status` 的 `audio` 对象包含设备连接、采集、AAC 包、XRUN 和错误计数；`recording`
对象中的 `has_audio` 和 `audio_codec` 用于确认当前配置包含 AAC 音轨。

## 4. 结果验证

复制一个完整的 `.mp4` 到带 FFmpeg 工具的主机后执行：

```bash
ffprobe -v error -show_entries \
  stream=index,codec_name,codec_type,sample_rate,channels \
  -of default=noprint_wrappers=1 record_xxx.mp4
```

预期存在两条 stream：`h264/video` 和 `aac/audio`，音频参数为 `48000 Hz / 1 channel`。
也可以直接播放检查音画同步：

```bash
ffplay record_xxx.mp4
```

## 5. 时间轴与异常行为

- 摄像头时间戳和 ALSA 时间戳统一到 `CLOCK_MONOTONIC`，分别换算到视频 90 kHz 和音频
  48 kHz timescale。
- MP4 仍按 IDR 边界开始和分段，首个有效文件具有 H.264 SPS/PPS 和独立解码入口。
- AAC 使用 FDK-AAC 输出的 raw access unit；MP4 的 `esds` 保存 AudioSpecificConfig，
  不写 ADTS 头。
- USB 麦克风启动失败时拒绝开始录像；录像期间拔出麦克风时停止并收尾当前录像，避免继续生成
  名义上有音轨但后续无声音的文件。
- ALSA XRUN 会尝试恢复并累计到状态统计；无法恢复时按麦克风断开处理。

