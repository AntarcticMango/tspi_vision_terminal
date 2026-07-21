# RK3566 摄像头采集与推流 Demo

本项目是一个面向 RK3566 平台的 V4L2 摄像头采集 Demo。当前主链路是从 V4L2 摄像头采集 NV12 原始帧，经线程安全队列交给主线程消费，并按需输出到 UDP 原始帧推流或 Rockchip MPP H.264 + RTSP 推流。

默认构建包含采集、队列、统计、UDP 原始帧推流和 HTTP 控制面；MPP H.264 + RTSP 是可选功能，需要显式打开 `ENABLE_MPP_RTSP=1`，并依赖 Rockchip MPP 头文件和运行库。

## 功能概览

| 功能 | 状态 | 说明 |
| --- | --- | --- |
| V4L2 摄像头采集 | 已实现 | 使用 `V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE`，默认请求 NV12 |
| V4L2 图像控制 | 已实现 | 独立 control node，支持自动/手动曝光、增益、白平衡及能力查询 |
| mmap buffer 管理 | 已实现 | 申请、映射、DQBUF、QBUF、STREAMON、STREAMOFF |
| 采集线程 | 已实现 | 后台线程持续取帧，避免阻塞主线程 |
| 帧队列 | 已实现 | 固定容量环形队列，线程安全，满队列时丢弃最旧帧 |
| 主线程统计 | 已实现 | 统计帧数、平均 FPS、队列长度、丢帧数和帧大小 |
| UDP 原始帧推流 | 已实现 | 将原始帧按 UDP datagram 分片发送，带自定义分片包头 |
| MPP H.264 编码 | 可选实现 | 将 NV12 输入送入 Rockchip MPP 编码为 H.264 |
| RTSP 推流 | 可选实现 | 内置轻量 RTSP server，发送 H.264 over RTP，跟踪在线与播放客户端 |
| Web 状态与控制 | 已实现 | 浏览器控制台、`GET /status` 查询 JSON、CPU/内存/网络监控和推流控制 |
| 分段 MP4 录像 | 已实现 | fragmented MP4、10分钟分段、严格验证外置 SD、网页播放/下载/删除和异常恢复 |
| USB 麦克风录音 | 可选实现 | ALSA 采集、FDK-AAC 编码，与 H.264 写入同一个双轨 fragmented MP4 |
| JPEG 网页预览 | 已实现 | 最新帧覆盖、独立 JPEG 线程、`GET /snapshot.jpg` 和浏览器定时刷新 |
| 优雅退出 | 已实现 | 支持 `SIGINT` / `SIGTERM`，退出时释放采集、队列和推流资源 |

## 目录结构

```text
.
├── Makefile
├── main.c
├── camera_capture.c/.h
├── frame_queue.c/.h
├── udp_streamer.c/.h
├── mpp_h264_rtsp.c/.h
├── rtsp_h264_server.c/.h
├── app_stats.c/.h
├── http_control_server.c/.h
├── http_control_page.c/.h
├── system_metrics.c/.h
├── h264_recorder.c/.h
├── fmp4_muxer.c/.h
├── recording_storage.c/.h
├── recording_catalog.c/.h
├── preview_frame_store.c/.h
├── jpeg_preview.c/.h
├── compile_commands.json
└── FEATURES.md
```

核心模块：

- `camera_capture.*`：V4L2 摄像头初始化、格式设置、buffer 映射、采集线程。
- `camera_controls.*`：独立打开 video/subdev 控制节点，查询并设置曝光、增益和白平衡，不依赖帧队列或码流。
- `frame_queue.*`：线程安全帧队列，连接采集线程和主线程。
- `udp_streamer.*`：原始帧 UDP 分片发送。
- `mpp_h264_rtsp.*`：Rockchip MPP H.264 编码与 RTSP server 对接。
- `rtsp_h264_server.*`：轻量 RTSP/RTP server，负责 DESCRIBE/SETUP/PLAY 和 H.264 RTP 封包。
- `app_stats.*`：向日志和 HTTP 提供线程安全的统一状态快照。
- `http_control_server.*`：轻量 HTTP server，提供状态查询和 IDR 控制接口。
- `http_control_page.*`：编译进程序的离线 Web 控制台，不需要额外部署网页文件。
- `system_metrics.*`：读取 `/proc/stat` 和 `/proc/meminfo`，提供 CPU 与内存资源快照。
- `h264_recorder.*`：异步接收编码 packet，在 IDR 边界生成和切换 fragmented MP4 片段。
- `fmp4_muxer.*`：将 Annex-B H.264 与 raw AAC access unit 写入双轨 fragmented MP4。
- `audio_capture.*`：从 ALSA capture device 采集 S16_LE PCM，并维护单调时钟音频时间戳。
- `fdk_aac_encoder.*`：将 PCM 编码为 AAC-LC，并提供 MP4 `esds` 所需的 AudioSpecificConfig。
- `recording_storage.*`：识别受控录像位置，并验证 SD 卡或 userdata 仍处于可写挂载状态。
- `recording_catalog.*`：安全扫描录像目录，提供文件打开、删除和异常 MP4 截断恢复。
- `preview_frame_store.*`：容量为 1 的最新帧存储，预览来不及处理时覆盖旧帧。
- `jpeg_preview.*`：限频取得 NV12 帧，缩放并通过 libjpeg 生成浏览器快照。
- `main.c`：参数解析、模块初始化、主消费循环、统计和退出清理。

## 数据流

默认采集链路：

```text
V4L2 摄像头
    |
    v
camera_capture 采集线程
    |
    v
frame_queue 帧队列
    |
    v
main 主线程消费
    |
    +--> 统计日志
```

启用 UDP 原始帧推流：

```text
main 主线程消费
    |
    +--> udp_streamer
             |
             v
        UDP raw frame packets
```

启用 MPP H.264 + RTSP：

```text
main 主线程消费
    |
    +--> mpp_h264_rtsp
             |
             v
        Rockchip MPP H.264 encoder
             |
             v
        rtsp_h264_server
             |
             v
        H.264 over RTP / RTSP
```

UDP 和 RTSP 可以同时启用。此时同一帧会先经过主线程消费，再分别送到 UDP 原始帧发送模块和 MPP H.264 编码模块。

## 构建

默认构建：

```bash
make
```

默认构建包含：

```text
main.o
camera_capture.o
camera_controls.o
frame_queue.o
udp_streamer.o
app_stats.o
http_control_server.o
http_control_page.o
system_metrics.o
preview_frame_store.o
jpeg_preview.o
```

JPEG 预览默认开启，需要交叉工具链 sysroot 中存在 `jpeglib.h` 和 `libjpeg`。在 Buildroot
配置中启用 JPEG/libjpeg 后重新生成 SDK；如果暂时不需要预览，可关闭：

```bash
make ENABLE_JPEG_PREVIEW=0
```

HTTP 控制面默认开启；如需裁剪可使用 `make ENABLE_HTTP_CONTROL=0`。

启用 MPP H.264 + RTSP：

```bash
make ENABLE_MPP_RTSP=1
```

启用 USB 麦克风双轨录像（需要 Buildroot 中的 `alsa-lib` 和 `fdk-aac`）：

```bash
make ENABLE_MPP_RTSP=1 ENABLE_AUDIO_RECORDING=1
```

完整依赖、运行和验证步骤见 [AUDIO_RECORDING.md](AUDIO_RECORDING.md)。

启用后额外编译：

```text
mpp_h264_rtsp.o
rtsp_h264_server.o
h264_recorder.o
```

如果 MPP 头文件或库不在默认搜索路径，通过 `MPP_CFLAGS` 和 `MPP_LDLIBS` 指定：

```bash
make ENABLE_MPP_RTSP=1 \
  MPP_CFLAGS="-I/path/to/mpp/include" \
  MPP_LDLIBS="-L/path/to/mpp/lib -lrockchip_mpp"
```

默认交叉编译器前缀在 `Makefile` 中定义：

```make
CROSS_COMPILE ?= /work/linux/buildroot/output/rockchip_rk3566/host/bin/aarch64-buildroot-linux-gnu-
```

清理：

```bash
make clean
```

## 运行

基础格式：

```text
./rk_capture_demo [device] [width] [height] [fps] [options]
```

常用场景：

| 场景 | 命令 |
| --- | --- |
| 查看帮助 | `./rk_capture_demo -h` |
| 只采集并打印统计 | `./rk_capture_demo /dev/video0 1280 720 30` |
| UDP 原始帧推流 | `./rk_capture_demo /dev/video0 1280 720 30 --udp 192.168.1.10 5000` |
| RTSP H.264 推流 | `./rk_capture_demo /dev/video0 1280 720 30 --rtsp` |
| 同时启用 UDP 和 RTSP | `./rk_capture_demo /dev/video0 1280 720 30 --udp 192.168.1.10 5000 --rtsp` |
| 手动曝光和增益 | `./rk_capture_demo /dev/video0 1280 720 30 --exposure 200 --gain 32` |
| 独立 sensor 控制节点 | `./rk_capture_demo /dev/video0 1280 720 30 --camera-control-device /dev/v4l-subdev2` |

摄像头控制参数使用驱动原始单位，并在启动时按驱动返回的
`minimum/maximum/step` 校验：

```text
--camera-control-device <device>
--exposure-mode auto|manual
--exposure <value>
--gain-mode auto|manual
--gain <value>
--wb-mode auto|manual
--wb-temperature <value>
--red-balance <value>
--blue-balance <value>
```

只指定数值会自动切换到手动模式；`auto` 模式与手动数值同时出现会被拒绝。
白平衡可使用色温，或同时指定红/蓝平衡，两种手动方式不能混用。
未显式指定的控制保持驱动默认值。默认控制节点与采集节点相同，但使用独立 fd；
RKISP 将控制暴露在 subdev 时可通过 `--camera-control-device` 指定。

HTTP 默认监听 `8080`，可通过 `--http-port` 修改：

```bash
# 浏览器打开：http://<board-ip>:8080/
curl http://<board-ip>:8080/status
curl http://<board-ip>:8080/clients
curl http://<board-ip>:8080/snapshot.jpg --output snapshot.jpg
curl http://<board-ip>:8080/camera/controls
curl -X POST http://<board-ip>:8080/control/camera/exposure/manual/200
curl -X POST http://<board-ip>:8080/control/camera/exposure/auto
curl -X POST http://<board-ip>:8080/control/camera/gain/manual/32
curl -X POST http://<board-ip>:8080/control/camera/white_balance/manual/4500
# 没有色温控件但提供红/蓝平衡时
curl -X POST http://<board-ip>:8080/control/camera/white_balance/manual/128/128
curl -X POST http://<board-ip>:8080/control/idr
curl -X POST http://<board-ip>:8080/control/record/start
curl -X POST http://<board-ip>:8080/control/record/stop
# 切换录像目录：auto、sdcard、userdata、local 四选一
curl -X POST http://<board-ip>:8080/control/record/directory/sdcard
curl http://<board-ip>:8080/recordings
# 播放接口支持 HTTP Range；下载接口增加 attachment 响应头
curl http://<board-ip>:8080/recordings/download/record_xxx.mp4 --output record_xxx.mp4
curl -X POST http://<board-ip>:8080/control/recordings/delete/record_xxx.mp4
# 仅 fragmented MP4 临时文件支持恢复
curl -X POST http://<board-ip>:8080/control/recordings/recover/record_xxx.mp4.part
curl -X POST http://<board-ip>:8080/control/stream/restart
# Session 从 GET /clients 返回值中选择
curl -X POST http://<board-ip>:8080/control/client/disconnect/00000001
```

Web 控制台每秒刷新 CPU、内存、采集、队列、编码、RTSP、RTP 和录像状态，并提供“请求 IDR”、
“开始录像”、“停止录像”、“切换保存目录”和“重启推流”控件。
页面与 API 由同一个 HTTP server 提供，不依赖外部 CDN 或静态文件，也没有跨域配置要求。

摄像头控制单元测试使用宿主机编译和 fake V4L2 驱动，不访问真实摄像头：

```bash
make test-camera-controls
```

存储安全测试使用 `/tmp` 下的伪 sysfs 和 mountinfo，不访问、格式化或写入真实块设备：

```bash
make test-storage
```

`/status` 的 `rtsp` 对象包含活动连接数、正在播放数和最大客户端数。`GET /clients`
返回当前在线 RTSP 客户端的 IP、RTSP/RTP 端口、Session、状态、连接时间、在线时长和该客户端累计
RTP 包数；Web 控制台中的“RTSP 客户端”表格每秒同步刷新。状态包括 `connected`、
`setup` 和 `playing`。客户端发送 TEARDOWN、关闭 TCP 连接或发生读错误后会立即从下一次
快照中移除，不保留离线历史记录。

客户端表格支持按 Session 选择并主动断开连接。确认后网页调用
`POST /control/client/disconnect/<session>`；成功时对应 RTSP TCP socket 被关闭，客户端立即
从在线列表移除。HTTP 控制面目前没有登录认证，只应部署在可信管理网络中。

`/status` 的 `system` 对象包含 CPU 区间使用率、可用内存和总内存。网页使用
`MemAvailable` 展示“内存空闲”；旧内核没有该字段时回退为缓存、缓冲区和空闲页估算值。

网页“网络速率”显示开发板所有非回环网卡的汇总下载（RX）和上传（TX）速率，数据来自
`/proc/net/dev` 相邻采样的字节差值。该数值包含 RTSP、HTTP、SSH 等整机网络流量，不等同于
单路视频的编码码率。

控制台还会以约 1.3 FPS 请求 `/snapshot.jpg`。预览编码线程最多接收约 2 FPS 的帧，输出尺寸
限制在 `640×360` 范围内并保持原始宽高比，JPEG 质量默认 75。HTTP 线程只发送已经生成的
JPEG，不参与颜色转换或编码；第一张快照尚未生成时接口返回 HTTP 503。

`/status` 的 `preview` 对象包含启用状态、累计预览帧、错误数、输出尺寸和快照年龄。预览帧
存储容量为 1，新帧会覆盖未处理旧帧，避免预览延迟持续增长。

录像保存为 fragmented MP4 文件。未传 `--record-dir` 时，程序只自动选择经过验证的外置 SD
挂载点下的 `recordings`。SD 不存在、身份不明确或挂载失败时保持“录像不可用”，不会回退到
`/userdata` 或程序工作目录。`userdata` 和 `local` 仅可由用户显式选择。

程序通过 `/proc/self/mountinfo` 枚举已挂载设备，同时要求 sysfs 的 `device/type=SD`；
`removable` 只记录为诊断信息，因为 Linux MMC 驱动可能对可热插拔 SD 报告 `0`。CID、设备名、
容量、PARTLABEL、PARTUUID、文件系统和挂载点会写入选择日志。
设备身份不依赖 `mmcblk0/mmcblk1` 编号，也不再以 `sdcard0` 挂载点名称作为兜底。
`uboot/misc/boot/recovery/backup/system_a/system_b/oem/userdata` 等 PARTLABEL 会被录像业务拒绝。
开始录像时会重新解析自动目标，以支持程序启动后插卡。网页录像卡片中的下拉框可在“自动选择”、
“SD 卡”、“用户数据”和“程序目录”之间切换。录像期间禁止切换，需先停止录像。
网页每秒检查一次 SD 卡状态：检测到插入或拔出时显示半透明通知，并显示实际挂载点。
“安全弹出 SD 卡”按钮会先同步文件系统并卸载当前识别到的外置卡；录像期间按钮不可用，
卸载成功并提示可以拔卡后再物理拔出。

开始录像后会先请求 IDR，录像器只在收到包含 SPS/PPS 的 IDR 后创建第一个文件。SPS/PPS 写入
MP4 的 `avcC`，IDR 作为首个媒体 sample，从而保证每个文件都有独立解码入口。录像过程中先写
`.mp4.part`；每个 H.264 access unit 被写为独立的 `moof+mdat` fragment，正常完成后原子重命名
为 `.mp4`。录像线程在每个 IDR 边界执行数据同步，并在创建或重命名文件后同步目录项。开始录像、
创建每个新分段以及录像期间至少每秒重新验证挂载源；拔卡、只读重挂载或源设备失效后停止后续写入，
保留 `.part` 供恢复，不会落到 eMMC 根文件系统下的同名目录。

每个片段目标时长为 600 秒。达到10分钟后录像器请求新的 IDR，并在该 IDR 到达时完成旧文件、
创建新文件，因此实际时长可能比10分钟多一个很短的 GOP 等待时间。录像写盘使用独立线程和
256 packet 有界队列，不会直接阻塞编码线程。显式本地录像可使用相对路径；绝对路径必须位于
`/userdata` 或经过验证的外置 SD 挂载点：

```bash
--record-dir ./recordings
```

录像器只在最终存储校验成功后创建最后一级目录。对 SD 卡和 `/userdata`，每次开始录像前都会
重新检查挂载点和读写属性；SD 卡被拔出或以只读方式重新挂载时会拒绝开始。网页只开放
上述受控目标，不接受任意服务器路径；当前 HTTP 控制面没有鉴权，这样可以降低任意路径写入风险。
没有任何可写录像位置时，RTSP 推流仍会正常启动，开始录像请求则会失败。

播放已完成的 MP4 文件：

```bash
ffplay /media/sdcard0/recordings/record_YYYYMMDD_HHMMSS_mmm_seq.mp4
```

网页“录像文件”表格只把 `.mp4` 和旧版 `.h264` 放入完整文件区；MP4 可直接在内嵌播放器中播放，
所有完整文件均可下载或删除。`.part` 只显示在“异常录像恢复”区域，当前仍在写入的临时文件会被
排除。异常 `.mp4.part` 的恢复操作会找到最后一个完整 `moof+mdat`、截断尾部残片，再原子改名
为 `.mp4`。旧版 `.h264.part` 不具备 MP4 fragment 边界，只提供下载和删除。

播放和下载支持 HTTP `Range`，并由独立 HTTP 工作线程处理，不会因为传输大录像文件而串行堵塞
状态查询和普通控制请求。

“重启推流”会由媒体线程重置 MPP 编码器并产生新的 IDR，同时保留 RTSP 监听 socket 和当前
客户端连接；它不是重启整个进程。

IDR、录像和重启推流控制都需要以 `ENABLE_MPP_RTSP=1` 构建并在运行时传入 `--rtsp`；
编码器不可用时相应接口返回 HTTP 503。

RTSP 参数可按需追加：

```bash
--rtsp-port 8554 --rtsp-path live --rtsp-bitrate 4000000
```

RTSP 播放地址默认是：

```text
rtsp://<board-ip>:8554/live
```

使用 `ffplay` 播放：

```bash
ffplay rtsp://<board-ip>:8554/live
```

使用 VLC 播放时打开网络串流，输入同样的 RTSP 地址。

旧版 UDP 位置参数仍兼容：

```bash
./rk_capture_demo /dev/video0 1280 720 30 192.168.1.10 5000
```

## 命令行参数

基础格式：

```text
./rk_capture_demo [device] [width] [height] [fps] [options]
```

基础参数：

| 参数 | 默认值 | 说明 |
| --- | --- | --- |
| `device` | `/dev/video0` | V4L2 摄像头设备节点 |
| `width` | `1280` | 请求采集宽度 |
| `height` | `720` | 请求采集高度 |
| `fps` | `30` | 请求采集帧率 |
可选参数：

| 参数 | 说明 |
| --- | --- |
| `--udp <ip> <port>` | 启用 UDP 原始帧推流 |
| `--rtsp` | 启用 Rockchip MPP H.264 + RTSP 推流 |
| `--rtsp-port <port>` | RTSP 监听端口，默认 `8554` |
| `--rtsp-path <path>` | RTSP 路径，默认 `live` |
| `--rtsp-bitrate <bps>` | H.264 目标码率，默认 `4000000` |
| `--http-port <port>` | HTTP 控制面监听端口，默认 `8080` |
| `--record-dir <directory>` | 分段 MP4 录像目录；未指定时只自动选择经过验证的外置 SD |
| `--audio` | 启用 USB 麦克风 AAC-LC 录像；需要带音频功能构建且同时启用 `--rtsp` |
| `--audio-device <name>` | ALSA capture device，默认 `hw:CARD=Device,DEV=0` |
| `--audio-rate <hz>` | 采样率，默认 `48000` |
| `--audio-channels <count>` | 声道数，当前只接受单声道 `1` |
| `--audio-bitrate <bps>` | AAC 码率，默认 `64000` |

兼容旧版 UDP 位置参数：

```text
./rk_capture_demo [device] [width] [height] [fps] <udp_ip> <udp_port>
```

未使用 `ENABLE_MPP_RTSP=1` 构建时，运行 `--rtsp` 会直接提示重新构建，不会影响默认采集和 UDP 功能。

## V4L2 采集

采集模块做了这些事情：

- 打开 V4L2 设备，默认 `/dev/video0`。
- 查询驱动能力，要求支持 `V4L2_CAP_VIDEO_CAPTURE_MPLANE` 和 `V4L2_CAP_STREAMING`。
- 请求 NV12 格式，并读取驱动最终确认的实际宽高、FourCC、plane 数量和 stride 信息。
- 申请 V4L2 mmap buffer 并映射到用户态。
- 启动后台采集线程。
- 每帧完成 `DQBUF -> copy -> QBUF -> push queue`。

采集线程会把 V4L2 buffer 中的数据复制到独立的 `video_frame_t.data`，然后立即把 V4L2 buffer 归还给驱动。这样后续编码或推流不会读到已被驱动复用的 buffer。

## 帧队列

`frame_queue` 是固定容量环形队列，默认在 `main.c` 中创建容量为 `8`。

队列策略：

- 采集线程负责 `frame_queue_push()`。
- 主线程负责 `frame_queue_pop_timeout()`。
- 队列满时释放最旧帧，保留最新帧。
- 这个策略偏向实时预览和推流，避免消费者慢时延迟持续累积。

队列提供：

- 当前队列长度统计。
- 队列满导致的累计丢帧统计。
- 停止队列并唤醒等待线程。
- 统一的 `video_frame_free()` 释放函数。

## UDP 原始帧推流

UDP 模块发送的是原始采集帧，不是编码后的视频码流。

默认单个 UDP datagram 最大大小是 `1400` 字节。每个 UDP 包包含一个自定义包头和一段帧数据，接收端需要按包头信息重组完整帧。

UDP 包头字段：

| 字段 | 说明 |
| --- | --- |
| `magic` | 固定标识 `RKU1` |
| `version` | 协议版本 |
| `header_size` | 包头大小 |
| `frame_id` | 帧 ID |
| `fragment_index` | 当前分片序号 |
| `fragment_count` | 当前帧总分片数 |
| `payload_size` | 当前包载荷大小 |
| `frame_size` | 整帧大小 |
| `width` | 帧宽 |
| `height` | 帧高 |
| `pixelformat` | FourCC 像素格式 |
| `timestamp_sec` | 采集时间戳秒 |
| `timestamp_usec` | 采集时间戳微秒 |

UDP 运行统计：

- 完整发送的帧数。
- 已发送 UDP 包数。
- 发送错误次数。

## MPP H.264 + RTSP

MPP RTSP 链路只在 `ENABLE_MPP_RTSP=1` 时编译。

编码输入：

- 输入格式：NV12。
- 输入来源：`video_frame_t`。
- 宽高：使用 V4L2 驱动最终确认的实际宽高。
- stride：按 16 字节对齐后送入 MPP。
- 如果采集帧是紧凑 NV12，模块会拷贝到带对齐 stride 的 MPP buffer。

编码配置：

- 编码器：Rockchip MPP。
- 编码格式：H.264 / AVC。
- 码控：CBR。
- 默认码率：`4000000` bps。
- GOP：默认约 `fps * 2`。
- 默认 profile：High profile。

RTSP server：

- 内置轻量实现，监听 `0.0.0.0:<rtsp-port>`。
- 默认地址：`rtsp://<board-ip>:8554/live`。
- 默认最多支持 `8` 个 RTSP 播放器同时观看同一路流，可通过 `RTSP_H264_MAX_CLIENTS` 调整。
- 支持 RTSP 方法：`OPTIONS`、`DESCRIBE`、`SETUP`、`PLAY`、`TEARDOWN`。
- RTP payload type：`96`。
- RTP clock rate：`90000`。
- 支持 H.264 单 NALU RTP 包和 FU-A 分片。
- 从 MPP extra info 中提取 SPS/PPS，并写入 SDP 的 `sprop-parameter-sets`。

RTSP 运行统计：

- 输入编码器的帧数。
- MPP 输出的 H.264 packet 数。
- RTP 发送 packet 数。
- 编码错误次数。

## 当前限制

- UDP 输出是原始帧，带宽消耗很高，不适合跨网络远距离传输。
- UDP 不保证可靠性，接收端必须处理丢包、乱序和帧不完整。
- RTSP server 是轻量级实现，适合局域网调试、预览和功能验证。
- 当前 RTSP server 不支持鉴权，不支持 RTP over RTSP TCP interleaved。
- MPP H.264 + RTSP 需要 Rockchip MPP SDK；没有 `rk_mpi.h`、`librockchip_mpp` 时只能构建默认功能。
- 项目当前没有集成 RTSP 音频、OSD、长期录像数据库索引、码率自适应或网络丢包恢复机制。

## 验证建议

默认功能验证：

```bash
make
./rk_capture_demo /dev/video0 1280 720 30
```

UDP 验证：

```bash
./rk_capture_demo /dev/video0 1280 720 30 --udp <receiver-ip> 5000
```

RTSP 验证：

```bash
make ENABLE_MPP_RTSP=1
./rk_capture_demo /dev/video0 1280 720 30 --rtsp
ffplay rtsp://<board-ip>:8554/live
```

如果 RTSP 构建失败，优先检查：

- MPP 头文件路径是否包含 `rk_mpi.h`。
- MPP 库路径是否包含 `librockchip_mpp.so` 或对应静态库。
- 运行环境是否有 MPP 设备节点和权限。
- 摄像头实际输出格式是否为 NV12。
