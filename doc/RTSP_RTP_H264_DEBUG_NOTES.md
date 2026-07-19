# RTSP/RTP/H264 调试记录

本文记录本次 RK3566 摄像头 H.264 RTSP 推流排查过程，重点是 RTSP/RTP/H264 发送链路，不包含 V4L2 采集和 MPP 编码初始化的大规模重构。

## 初始问题

现象：

```sh
ffprobe -loglevel debug -rtsp_transport udp rtsp://192.168.123.148:8554/live
```

可以成功解析 RTSP 和 SDP，并看到 H.264 流信息：

```text
Stream #0:0: Video: h264 (High), yuv420p(progressive), 1280x720, 30 fps, 90k tbn
nal_unit_type: 7(SPS)
nal_unit_type: 8(PPS)
nal_unit_type: 1(Coded slice of a non-IDR picture)
```

但是用 ffmpeg 保存 10 秒时输出为空：

```sh
ffmpeg -rtsp_transport udp -i rtsp://192.168.123.148:8554/live -t 10 -c copy test.mp4
```

结果：

```text
video:0KiB
Output file is empty, nothing was encoded
frame=0
```

判断方向：RTSP/SDP 能解析，说明控制面基本可用；ffmpeg 保存为空，重点怀疑 RTP 打包、H.264 分片、时间戳、marker、以及播放器 PLAY 后拿不到 IDR。

## 关键调试命令

运行服务端时建议过滤行首，避免主循环统计里的 `url=rtsp://...` 被误匹配：

```sh
./rk_capture_demo /dev/video0 1280 720 30 --rtsp 2>&1 | grep -E "^(rtsp:|rtp:|h264:|mpp_h264_rtsp:)"
```

拉流测试：

```sh
ffmpeg -rtsp_transport udp -i rtsp://192.168.123.148:8554/live -t 10 -c copy test.mp4
```

也可以用 VLC 测试画面，但 VLC 花屏/马赛克还可能受码率和 UDP 丢包影响。

## 已确认正常的部分

### RTSP 握手正常

日志示例：

```text
rtsp: client connected, session=00000001
rtsp: received OPTIONS cseq=2 session=00000001
rtsp: received DESCRIBE cseq=3 session=00000001
rtsp: DESCRIBE SDP connection_ip=192.168.123.148
rtsp: received SETUP cseq=4 session=00000001
rtsp: SETUP client_ip=192.168.123.187 client_port=56028-56029 server_port=55474-40389 session=00000001
rtsp: received PLAY cseq=5 session=00000001 playing=1 request_idr=1
```

说明：

- OPTIONS/DESCRIBE/SETUP/PLAY 都到了。
- SETUP 能解析 UDP `client_port`。
- SDP 中的 `c=IN IP4` 已改为实际本机连接 IP，例如 `192.168.123.148`，不再固定 `0.0.0.0`。
- 当前先保证 RTP over UDP，未实现 TCP interleaved。

### RTP 包头和 FU-A 分片基本正常

日志示例：

```text
h264: nal type=1 size=17538 mode=fu-a timestamp=305419896 final_marker=1
rtp: packet session=00000001 seq=1 timestamp=305419896 marker=0 payload=1388
rtp: packet session=00000001 seq=2 timestamp=305419896 marker=0 payload=1388
...
rtp: packet session=00000001 seq=13 timestamp=305419896 marker=1 payload=907
rtp: frame=1 timestamp=305419896 nal_count=1 rtp_packets=13 client_packets=13 last_marker=1 next_timestamp=305422896 sent_idr=no
```

已确认：

- RTP sequence number 每发送一个 RTP 包递增，不是每帧递增。
- 同一帧所有 RTP 包 timestamp 相同。
- 30fps 时 timestamp 每帧递增 3000。
- 大 NAL 使用 FU-A 分片。
- 同一帧最后一个 RTP 包 marker=1，前面的 marker=0。
- 单帧 RTP 统计能打印 `rtp_packets`、`last_marker`、`sent_idr`。

## 发现的核心问题

RTP 能持续发包后，日志显示 PLAY 后长期只有 P 帧：

```text
h264: nal type=1 size=17013 mode=fu-a timestamp=305563896 final_marker=1
rtp: frame=49 timestamp=305563896 nal_count=1 rtp_packets=13 client_packets=13 last_marker=1 next_timestamp=305566896 sent_idr=no
...
rtp: frame=79 timestamp=305653896 nal_count=1 rtp_packets=13 client_packets=13 last_marker=1 next_timestamp=305656896 sent_idr=no
```

这说明播放器 PLAY 后没有拿到 IDR：

- `nal type=1` 是 P 帧。
- `nal type=5` 才是 IDR。
- ffmpeg/VLC 如果从 P 帧开始接收，不能从中间独立解码，可能表现为空文件、黑屏、花屏或等很久才出画。

## 尝试过的 IDR 方案

### 方案 1：PLAY 后调用 `MPP_ENC_SET_IDR_FRAME`

目标：收到 PLAY 后请求 MPP 下一帧强制 IDR。

日志：

```text
mpp_h264_rtsp: IDR requested after RTSP PLAY
mpp_h264_rtsp: forced next encoded frame to IDR
mpp_h264_rtsp: debug sending frame to encoder frames_in=863 pts=3516773014
Segmentation fault
```

结论：

- 这条控制命令能返回成功。
- 但在当前板子/MPP 运行状态下，下一次 `encode_put_frame()` 触发段错误。
- 因此不能直接在当前链路中使用这条运行时强制 IDR 路径。

### 方案 2：在 MppFrame metadata 上设置 `KEY_INPUT_IDR_REQ`

目标：不用全局控制命令，改为对下一帧设置 metadata：

```c
KEY_INPUT_IDR_REQ = 1
```

结果：

```text
mpp_h264_rtsp: marked next input frame with KEY_INPUT_IDR_REQ
mpp_h264_rtsp: debug encode_get_packet packet len=... output_intra=0
h264: nal type=1 ...
rtp: frame=... sent_idr=no
```

结论：

- 这个方式没有崩溃。
- 但当前 MPP 的普通 `encode_put_frame/get_packet` 路径没有实际产生 IDR。
- 从 MPP 源码观察，`KEY_INPUT_IDR_REQ` 并未在当前编码路径中转化为 H.264 IDR。

### 方案 3：PLAY 后销毁并重建 MPP 编码器

目标：通过重建编码器，让 PLAY 后第一帧成为新编码序列第一帧。

日志：

```text
mpp_h264_rtsp: restarting encoder for RTSP PLAY IDR
```

之后没有打印：

```text
mpp_h264_rtsp: encoder restarted, next output should be IDR
```

结论：

- 运行中 `mpp_destroy/mpp_init` 在板子上卡住。
- 这条路径不能用于 PLAY 时快速恢复。

## 当前实现方案

当前代码改为更保守的方案：

1. 没有客户端处于 PLAY 状态时，不再持续喂帧给 MPP 编码器。
2. 这样第一个客户端 PLAY 后，编码器收到的第一帧应当是新序列开头，通常应输出 IDR。
3. 如果编码器此前已经输出过旧流，又收到新的 PLAY 请求，则只调用 `mpi->reset()`，不再 destroy/reinit。
4. 编码器设置 `MPP_ENC_HEADER_MODE_EACH_IDR`，让每个 IDR 前带 SPS/PPS。
5. RTSP 层新增 `rtsp_h264_server_has_playing_client()`，MPP 层用它判断是否需要编码。

预期启动时统计会变成：

```text
rtsp_frames_in=0, h264_packets=0, rtp_packets=0
```

这是正常的，因为没有客户端 PLAY 时故意不编码。

拉流后期望看到：

```text
mpp_h264_rtsp: first encoded frame after PLAY should be IDR
h264: nal type=5 ...
rtp: frame=... sent_idr=yes
```

如果看到 `type=5` 和 `sent_idr=yes`，再用 ffmpeg 保存验证。

## 相关代码改动

主要涉及：

- `rtsp_h264_server.c/.h`
  - 增加 RTSP 方法日志。
  - 打印 SETUP 解析出的 `client_port`。
  - SDP 使用当前 RTSP TCP 连接的本机 IP。
  - RTP 发送日志打印 `seq/timestamp/marker`。
  - H.264 NAL 日志打印 `nal type/size/single or fu-a/final_marker`。
  - FU-A 分片显式设置 start/end bit。
  - 每帧汇总打印 RTP 包数量、最后 marker、是否发送 IDR。
  - 新增 `rtsp_h264_server_has_playing_client()`。

- `mpp_h264_rtsp.c/.h`
  - PLAY 后记录 IDR 请求和短窗口调试。
  - 增加 MPP packet NAL 解析日志，用来确认 `type=1` 还是 `type=5`。
  - 读取 `KEY_OUTPUT_INTRA`，辅助判断 MPP 是否认为输出是 intra。
  - 设置 `MPP_ENC_HEADER_MODE_EACH_IDR`。
  - 当前方案：没有 PLAY 客户端时不送帧进编码器。
  - 当前方案：必要时用 `mpi->reset()`，避免运行中 destroy/reinit 卡住。

## VLC 运动画面马赛克分析

如果已经能出画，但 VLC 一运动就马赛克，主要可能是：

1. 码率偏低  
   当前默认码率是 4Mbps：

   ```text
   1280x720@30 bitrate=4000000
   ```

   720p30 运动画面 4Mbps 偏低，运动时残差变大，编码器容易出块。

2. UDP 丢包  
   运动时单帧 NAL 变大，会拆成更多 RTP 包。例如：

   ```text
   h264: nal type=1 size=24854 mode=fu-a
   rtp_packets=18
   ```

   任何一个 FU-A 分片丢失，这一帧都可能花。直到下一个 IDR 才会恢复。

3. IDR 间隔太长或没有周期 IDR  
   如果丢包后长时间不恢复，说明 IDR 不够频繁。

建议：

- 码率先提高到 8Mbps 或 12Mbps。
- GOP 调短，例如 30，即 1 秒一个 IDR。
- 优先用有线网测试 UDP。
- 日志里确认周期性出现：

  ```text
  h264: nal type=5
  rtp: frame=... sent_idr=yes
  ```

## 后续验证清单

1. 启动后没有客户端时确认：

   ```text
   rtsp_frames_in=0, h264_packets=0, rtp_packets=0
   ```

2. ffmpeg/VLC PLAY 后确认：

   ```text
   rtsp: received PLAY ... request_idr=1
   mpp_h264_rtsp: first encoded frame after PLAY should be IDR
   ```

3. 确认第一批 H.264 NAL：

   ```text
   h264: nal type=7
   h264: nal type=8
   h264: nal type=5
   ```

   或至少：

   ```text
   h264: nal type=5
   rtp: frame=... sent_idr=yes
   ```

4. 保存文件验证：

   ```sh
   ffmpeg -rtsp_transport udp -i rtsp://192.168.123.148:8554/live -t 10 -c copy test.mp4
   ```

5. 如果仍为空文件，继续抓：

   ```sh
   ./rk_capture_demo /dev/video0 1280 720 30 --rtsp 2>&1 | grep -E "^(rtsp:|rtp:|h264:|mpp_h264_rtsp:)"
   ```

   重点看 `nal type=5` 是否出现，以及 `rtp_packets` 是否继续增长。

## 当前结论

这次问题不是 V4L2 采集问题，核心在 RTSP/RTP/H264 发送链路和 MPP IDR 输出时机：

- RTSP 控制面已经正常。
- RTP 包头、sequence、timestamp、marker、FU-A 分片已经基本验证正常。
- ffmpeg 空文件的关键原因是播放器 PLAY 后拿不到 IDR。
- 直接 `MPP_ENC_SET_IDR_FRAME` 会导致后续 `encode_put_frame()` 段错误。
- `KEY_INPUT_IDR_REQ` 不崩，但当前编码路径没有产生 IDR。
- 运行中销毁重建 MPP 编码器会卡住。
- 当前采用“不 PLAY 不编码 + 必要时 reset”的方案，下一步需要在板端确认 PLAY 后是否出现 `nal type=5`。
