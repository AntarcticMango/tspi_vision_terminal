# RK3566 摄像头采集与推流项目学习题库

这份题库用于自测你对当前项目的理解，也可以当作二次学习路线。题目按难度递进：先看清项目能做什么，再追踪一帧数据如何流动，最后进入并发、协议、性能和工程化设计。

建议答题方式：

- 第一遍只看题目，尝试口述答案。
- 第二遍带着题目回到源码，标出关键函数和关键字段。
- 第三遍把不会的题整理成自己的学习笔记。
- 每道题尽量回答三点：结论、源码依据、为什么这样设计。

## 0. 项目地图

答题前先熟悉这些文件：

| 文件 | 重点 |
| --- | --- |
| `main.c` | 参数解析、模块初始化顺序、主消费循环、统计和退出清理 |
| `camera_capture.c/.h` | V4L2 多平面采集、mmap buffer、采集线程、DQBUF/QBUF |
| `frame_queue.c/.h` | 线程安全环形队列、帧所有权、满队列丢旧帧策略 |
| `udp_streamer.c/.h` | 原始帧 UDP 分片、自定义包头、发送统计 |
| `mpp_h264_rtsp.c/.h` | Rockchip MPP H.264 编码、NV12 stride 处理、IDR 请求 |
| `rtsp_h264_server.c/.h` | RTSP 控制面、RTP H.264 封包、多客户端、RTP 发送线程 |
| `Makefile` | 默认构建、`ENABLE_MPP_RTSP=1` 可选构建、交叉编译参数 |
| `FEATURES.md` | 功能说明和运行方式 |
| `IMPROVEMENT_PLAN_VS_SENIOR_PROJECT.md` | 从 Demo 到工程系统的改进方向 |
| `RTSP_RTP_H264_DEBUG_NOTES.md` | RTSP/RTP/H.264 调试思路和 IDR 问题记录 |

## 1. 入门理解题

这些题目考察你是否能从整体上说清楚项目。

### 1.1 项目一句话

请用一句话说明这个项目当前实现了什么能力。

提示：不要只说“摄像头项目”，要包含 RK3566、V4L2、队列、UDP 或 RTSP。

### 1.2 默认构建包含什么

默认直接执行 `make` 时，最终程序包含哪些模块？哪些模块不会被编译进来？

提示：看 `Makefile` 中的 `OBJS` 和 `ifeq ($(ENABLE_MPP_RTSP),1)`。

### 1.3 RTSP 构建开关

如果没有用 `make ENABLE_MPP_RTSP=1` 构建，运行时传入 `--rtsp` 会发生什么？为什么要在运行早期直接拒绝？

提示：看 `main.c` 中 `#ifndef ENABLE_MPP_RTSP` 的处理。

### 1.4 主链路顺序

按顺序写出程序从启动到开始消费帧的大致步骤。

参考格式：

```text
解析参数 -> 创建队列 -> 初始化摄像头 -> 初始化输出模块 -> 启动摄像头 -> 主循环消费帧
```

### 1.5 三条数据流

分别画出以下三种模式的数据流：

- 只采集统计。
- 启用 UDP 原始帧推流。
- 启用 MPP H.264 + RTSP 推流。

提示：可以参考 `FEATURES.md` 的数据流图，但要能自己解释每个箭头。

### 1.6 命令行兼容性

项目支持新的 `--udp <ip> <port>` 形式，也兼容旧的位置参数形式。请举出两条等价命令，并说明解析逻辑在哪里。

提示：看 `parse_args()` 和 `parse_named_options()`。

### 1.7 `video_frame_t` 是什么

请说明 `video_frame_t` 中至少 6 个字段的含义，以及这些字段来自哪里。

提示：`data/size/width/height/pixelformat/sequence/timestamp`。

### 1.8 为什么统计每 100 帧打印一次

主循环为什么不是每处理一帧就打印日志？这样做和实时视频链路有什么关系？

提示：思考日志 I/O 对采集和编码节奏的影响。

## 2. 模块边界题

这些题目考察你是否理解每个模块负责什么、不负责什么。

### 2.1 `main.c` 的职责

请列出 `main.c` 直接负责的事情，以及它刻意没有直接处理的细节。

提示：它不直接操作 V4L2 buffer，也不直接组 RTP 包。

### 2.2 `camera_capture` 的职责

请说明 `camera_init()`、`camera_start()`、`camera_stop()`、`camera_deinit()` 分别处在哪个生命周期阶段。

提示：区分“初始化资源”和“开始 STREAMON”。

### 2.3 `frame_queue` 的职责

为什么帧队列被设计成不透明类型 `typedef struct frame_queue frame_queue_t;`？这样对模块边界有什么好处？

提示：看 `.h` 中暴露了什么，`.c` 中隐藏了什么。

### 2.4 `udp_streamer` 的职责

UDP 模块发送的是原始帧还是 H.264 码流？接收端为什么必须自己重组帧？

提示：看 `udp_stream_packet_header_t` 字段。

### 2.5 `mpp_h264_rtsp` 的职责

为什么这个模块不是纯编码器，而是“MPP 编码 + RTSP 对接”的组合模块？它连接了哪两个更底层的概念？

提示：看它同时持有 `MppCtx` 和 `rtsp_h264_server_t`。

### 2.6 `rtsp_h264_server` 的职责

RTSP server 模块负责哪些事情？哪些事情它不应该关心？

提示：它关心 RTSP 请求、RTP 发送和 H.264 NAL 拆包，但不关心 V4L2。

### 2.7 头文件 API 审查

挑一个头文件，判断它暴露的接口是否过多、过少或刚好。说明你的依据。

建议选择：`frame_queue.h` 或 `rtsp_h264_server.h`。

### 2.8 文档和实现一致性

对比 `FEATURES.md` 和 `Makefile`。文档中关于 MPP 自定义路径的说明，与当前 `Makefile` 是否完全一致？

提示：这是一个工程审查题，不只是读功能。

## 3. 一帧数据追踪题

这些题目要求你能从摄像头一路追踪到输出。

### 3.1 V4L2 初始化步骤

请按顺序写出 `camera_init()` 内部完成了哪些关键动作。

提示：打开设备、能力检查、设置格式、申请并 mmap buffer。

### 3.2 为什么使用多平面采集

代码要求设备支持 `V4L2_CAP_VIDEO_CAPTURE_MPLANE`。多平面采集和 NV12 有什么关系？

提示：看 `camera_mmap_buffer_t` 中为什么有 `VIDEO_MAX_PLANES`。

### 3.3 `VIDIOC_S_FMT` 后为什么还要 `VIDIOC_G_FMT`

驱动可能调整哪些参数？后续代码为什么要使用驱动确认后的实际宽高、格式和 plane 数？

提示：看 `camera_set_format()`。

### 3.4 mmap buffer 生命周期

请描述一个 V4L2 buffer 从申请到释放的完整生命周期。

参考关键词：`REQBUFS`、`QUERYBUF`、`mmap`、`QBUF`、`STREAMON`、`DQBUF`、`QBUF`、`STREAMOFF`、`munmap`。

### 3.5 为什么要复制 V4L2 buffer

采集线程为什么不直接把 mmap buffer 指针放入队列，而是 `malloc` 一块新内存再复制？

提示：思考 QBUF 后驱动可能复用 buffer。

### 3.6 复制失败时会发生什么

如果 `copy_v4l2_frame()` 因 `malloc` 失败返回错误，采集线程如何处理？V4L2 buffer 是否还会被归还给驱动？

提示：看 `camera_capture_thread()` 中 `copy_ret` 和 `VIDIOC_QBUF` 的顺序。

### 3.7 `frame_queue_push()` 成功后谁负责释放内存

请说明 `frame_queue_push()` 成功前后，`frame.data` 的所有权分别属于谁。

提示：看 `frame_queue.h` 注释和 `memset(frame, 0, sizeof(*frame))`。

### 3.8 `frame_queue_pop_timeout()` 成功后谁负责释放内存

主线程从队列取出帧后，为什么必须调用 `video_frame_free(&frame)`？

提示：否则 `frame.data` 会泄漏。

### 3.9 同一帧同时发 UDP 和 RTSP

如果同时启用 UDP 和 RTSP，同一帧在主循环中会经过哪些函数？这两个输出模块是否会接管 `frame.data` 的所有权？

提示：看主循环中 `udp_streamer_send_frame()` 和 `mpp_h264_rtsp_send_frame()` 的参数类型。

### 3.10 清理队列里剩余帧

退出阶段为什么在 `frame_queue_stop(queue)` 后还要循环 `pop` 队列中残留的帧？

提示：停止不等于释放队列中已经存在的帧。

## 4. 队列与并发题

这些题目考察线程同步、退出语义和实时性取舍。

### 4.1 项目里有哪些线程

请列出运行 RTSP 模式时可能存在的线程，并说明每个线程负责什么。

提示：主线程、采集线程、RTSP accept 线程、RTSP client 线程、RTP sender 线程。

### 4.2 队列为什么满了丢旧帧

`frame_queue_push()` 在队列满时丢弃最旧帧，而不是阻塞采集线程或丢弃最新帧。这个策略适合什么场景？不适合什么场景？

提示：实时预览偏低延迟，录像可能更重视完整性。

### 4.3 `head`、`tail`、`count`

假设队列容量是 3，连续 push 5 帧且没有 pop。请画出每次 push 后 `head/tail/count/dropped` 的变化。

提示：这是理解环形队列最直接的练习。

### 4.4 条件变量等待

`frame_queue_pop_timeout()` 为什么用 `while (queue->count == 0 && !queue->stopped)` 而不是 `if`？

提示：考虑虚假唤醒和状态被其他线程改变。

### 4.5 停止语义

调用 `frame_queue_stop()` 后，`push` 和 `pop` 分别会如何表现？

提示：`push` 拒绝新帧，`pop` 会先取完剩余帧，空了才返回 `FRAME_QUEUE_STOPPED`。

### 4.6 超时等待的意义

主循环使用 `frame_queue_pop_timeout(queue, &frame, 1000)`，为什么不永久阻塞？

提示：这样 Ctrl+C 后可以及时检查 `g_running`。

### 4.7 信号处理

`on_signal()` 中只修改 `sig_atomic_t` 类型的 `g_running`。为什么信号处理函数里不应该做复杂清理工作？

提示：信号上下文中可安全调用的函数很有限。

### 4.8 `ctx->running` 的线程安全性

`camera_stop()` 修改 `ctx->running`，采集线程读取 `ctx->running`。从严格 C 并发模型看，这里有没有潜在数据竞争？你会如何改进？

提示：可以考虑 mutex、atomic 或通过 fd/条件变量唤醒机制统一退出。

### 4.9 队列销毁前的前提

为什么必须确保采集线程已经停止后，才能安全 `frame_queue_destroy(queue)`？

提示：否则可能有线程正在 `push` 或 `pop`。

### 4.10 H.264 packet 队列满了怎么办

`rtsp_h264_server_send_h264()` 中 H.264 packet 队列满时也丢旧包。它和原始帧队列的策略有什么相似点？有什么额外风险？

提示：丢 H.264 包可能影响解码，可能需要等下一个 IDR。

## 5. 编码与像素格式题

这些题目考察 V4L2 NV12 到 MPP H.264 的转换路径。

### 5.1 为什么 RTSP 只支持 NV12 输入

`mpp_h264_rtsp_send_frame()` 为什么要检查 `frame->pixelformat != V4L2_PIX_FMT_NV12`？

提示：看 MPP 配置里的 `MPP_FMT_YUV420SP`。

### 5.2 stride 为什么要 16 字节对齐

`mpp_h264_rtsp_init()` 中为什么计算 `hor_stride = MPP_ALIGN_16(width)` 和 `ver_stride = MPP_ALIGN_16(height)`？

提示：硬件编码器通常要求输入 buffer 对齐。

### 5.3 紧凑 NV12 和对齐 NV12

`copy_nv12_to_mpp_buffer()` 如何区分输入帧已经是对齐大小，还是紧凑大小？两种情况下分别怎么拷贝？

提示：比较 `frame->size`、`compact_size` 和 `streamer->frame_size`。

### 5.4 MPP buffer 生命周期

编码一帧时，`mpp_buffer_get()`、`mpp_frame_init()`、`encode_put_frame()`、`mpp_frame_deinit()`、`mpp_buffer_put()` 的关系是什么？

提示：画出单帧编码资源生命周期。

### 5.5 为什么没有客户端 PLAY 时不编码

`mpp_h264_rtsp_send_frame()` 在没有播放客户端时直接返回。这样节省了什么？又会带来什么行为变化？

提示：看 `RTSP_RTP_H264_DEBUG_NOTES.md` 中关于 `rtsp_frames_in=0` 的说明。

### 5.6 PLAY 后为什么请求 IDR

播放器从中途收到 P 帧为什么可能黑屏、花屏或保存为空？IDR 对新客户端有什么作用？

提示：理解 H.264 NAL type 1 和 type 5 的区别。

### 5.7 SPS/PPS 的作用

`read_encoder_extra_data()` 和 RTSP 的 SDP 有什么关系？播放器为什么需要 SPS/PPS？

提示：看 `build_sdp_params()` 和 `sprop-parameter-sets`。

### 5.8 GOP 设置

当前 GOP 大约设置为 `fps * 2`。如果 fps 是 30，这意味着什么？GOP 过长或过短分别有什么影响？

提示：考虑新客户端等待 IDR 的时间、码率和压缩效率。

## 6. UDP 协议题

这些题目考察原始帧 UDP 分片的设计。

### 6.1 UDP 为什么要分片

一帧 1280x720 NV12 原始数据大约多大？默认 UDP datagram 最大 1400 字节，为什么必须拆分？

提示：NV12 大小约为 `width * height * 3 / 2`。

### 6.2 自定义 UDP 包头

请说明 UDP 包头中 `frame_id`、`fragment_index`、`fragment_count`、`payload_size`、`frame_size` 分别用于什么。

提示：站在接收端重组帧的角度回答。

### 6.3 网络字节序

为什么 UDP 包头字段在发送前要使用 `htonl()` 和 `htons()`？

提示：不同 CPU 端序可能不同。

### 6.4 分片数量限制

`udp_streamer_send_frame()` 为什么检查 `fragment_count > UINT16_MAX`？这和包头字段类型有什么关系？

提示：`fragment_count` 是 `uint16_t`。

### 6.5 短发送处理

UDP `sendto()` 理论上通常要么发送整个 datagram，要么失败。代码为什么仍然检查 `sent != header_size + payload_size`？

提示：健壮性和统一错误统计。

### 6.6 UDP 丢包后的画面

如果某一帧的一个 UDP 分片丢了，接收端应该怎么处理这一帧？为什么？

提示：原始帧缺一片通常无法正确还原。

### 6.7 UDP 原始帧和 RTSP H.264 的带宽差异

比较 720p@30fps NV12 原始帧 UDP 和 4Mbps H.264 RTSP 的带宽量级。为什么原始帧不适合远距离网络传输？

提示：粗算即可，不要求精确到包头开销。

### 6.8 设计一个 UDP 接收器

如果你要写一个 `udp_receiver.py`，至少需要维护哪些数据结构才能按 `frame_id` 重组一帧？

提示：考虑分片数组、已收到数量、超时清理、乱序处理。

## 7. RTSP/RTP/H.264 协议题

这些题目考察网络视频协议链路。

### 7.1 RTSP 控制面流程

一个播放器从连接到播放，通常会发送哪些 RTSP 方法？本项目支持哪些方法？

提示：`OPTIONS`、`DESCRIBE`、`SETUP`、`PLAY`、`TEARDOWN`。

### 7.2 DESCRIBE 返回了什么

`send_describe_response()` 中 SDP 包含哪些关键信息？这些信息分别帮助播放器做什么？

提示：`m=video`、`a=rtpmap`、`a=fmtp`、`a=control`。

### 7.3 SETUP 解析了什么

`handle_setup()` 从客户端请求里解析什么字段？服务端响应里为什么要返回 `server_port`？

提示：RTP/RTCP UDP 端口协商。

### 7.4 RTP sequence 的生命周期

本项目中 RTP sequence 是全局的，还是每个客户端独立的？为什么多客户端需要独立 sequence？

提示：看 `rtsp_h264_client_t.seq`。

### 7.5 RTP timestamp 的步进

30fps 时 RTP timestamp 每帧递增多少？如果 fps 是 25，又是多少？

提示：H.264 RTP clock rate 是 90000。

### 7.6 marker bit

RTP marker bit 在 H.264 视频里通常表示什么？本项目如何确保一帧最后一个 RTP 包 marker=1？

提示：看 `has_more_h264_nals()` 和 FU-A 最后一片。

### 7.7 单 NAL 和 FU-A

当一个 H.264 NAL 小于 `RTP_MAX_PAYLOAD_SIZE` 时怎么发送？超过时怎么发送？

提示：看 `send_h264_nal_from_sender()`。

### 7.8 FU-A 的 start/end bit

FU-A 分片中第一个分片和最后一个分片分别如何标记？如果标错，播放器可能出现什么现象？

提示：`0x80` 是 start，`0x40` 是 end。

### 7.9 Annex-B 起始码

项目如何从 Annex-B H.264 数据中拆出 NAL？支持哪两种起始码？

提示：`00 00 01` 和 `00 00 00 01`。

### 7.10 H.264 NAL type

请说明 type 1、5、7、8 在本项目调试中分别代表什么。

提示：P 帧、IDR、SPS、PPS。

### 7.11 RTP over UDP 的限制

当前 RTSP server 支持 RTP over RTSP TCP interleaved 吗？在弱网络或跨 NAT 场景下，这会带来什么限制？

提示：看 `FEATURES.md` 的当前限制。

### 7.12 慢客户端处理

如果某个客户端 RTP `sendto()` 失败，代码如何处理该客户端？这是否会影响其他客户端？

提示：看 `send_rtp_packet_locked()`。

## 8. 错误处理与资源清理题

这些题目考察你是否能读懂失败路径。

### 8.1 摄像头初始化失败

如果 `camera_init()` 中途失败，它如何清理已经分配的资源？请举一个失败点说明。

提示：能力检查、格式设置、mmap 任一步都可能失败。

### 8.2 UDP 初始化失败

如果 UDP 初始化失败，`main.c` 会按什么顺序清理之前已经初始化的资源？

提示：看 `udp_streamer_init()` 失败后的错误路径。

### 8.3 RTSP 初始化失败

启用 RTSP 时，如果 `mpp_h264_rtsp_init()` 失败，应该释放哪些资源？当前代码做到了哪些？

提示：UDP、camera、queue 都要考虑。

### 8.4 `udp_streamer_deinit()` 是否安全

为什么 `udp_streamer_deinit()` 可以处理未完全初始化的对象？

提示：`fd` 初始为 `-1`，`free(NULL)` 安全。

### 8.5 `rtsp_h264_server_deinit()` 的线程退出顺序

RTSP server 释放时为什么要先设置 `running=0` 并广播条件变量，再 join RTP sender 线程？

提示：否则线程可能一直阻塞在条件变量等待。

### 8.6 socket 关闭与客户端线程

RTSP deinit 中为什么要对客户端 fd 执行 `shutdown()`？它和阻塞在 `recv()` 的客户端线程有什么关系？

提示：让线程从阻塞调用中醒来并退出。

### 8.7 `frame_queue_destroy()` 前为什么不自己 stop

当前 `frame_queue_destroy()` 只释放资源，不负责协调生产者消费者退出。这个职责划分是否合理？为什么？

提示：destroy 无法知道外部线程是否还在使用队列。

### 8.8 统计错误和直接退出

项目中哪些错误会导致模块直接返回失败？哪些错误只是计数后继续运行？请各举两个例子。

提示：初始化失败通常直接失败，发送失败可能计数后继续。

## 9. 性能与工程取舍题

这些题目更接近面试或工程评审。

### 9.1 当前链路有几次大块内存复制

从 V4L2 采集到 MPP 编码，至少发生哪些大块数据复制？这些复制分别解决了什么问题？

提示：V4L2 mmap buffer 到 `video_frame_t.data`，`video_frame_t.data` 到 MPP buffer。

### 9.2 如何减少复制

如果要优化到更低 CPU 占用，你会考虑哪些方向？这些方向会增加什么复杂度？

提示：DMA-BUF、buffer pool、零拷贝、引用计数、生命周期管理。

### 9.3 每帧 malloc/free 的代价

当前采集线程每帧 `malloc`，主线程每帧 `free`。这在高帧率或长时间运行中可能带来什么问题？

提示：CPU 开销、内存碎片、抖动。

### 9.4 主线程同步执行 UDP 和编码

主线程消费一帧后同步调用 UDP 发送和 MPP 编码入口。这个设计简单在哪里？瓶颈在哪里？

提示：编码或网络发送变慢时可能影响队列消费速度。

### 9.5 如何拆成更完整的异步流水线

请设计一个更完整的线程模型，让采集、编码、RTP 发送相互隔离。每个队列满时应该采用什么策略？

提示：参考 `IMPROVEMENT_PLAN_VS_SENIOR_PROJECT.md` 的异步链路章节。

### 9.6 队列容量如何配置

当前原始帧队列容量在 `main.c` 中固定为 8。你会如何把它变成可配置项？需要改哪些地方？

提示：命令行参数、配置结构、创建队列、帮助信息、文档。

### 9.7 延迟如何测量

如果要测端到端延迟，你会在哪些位置打时间戳？如何区分采集延迟、编码延迟、网络延迟和播放端缓冲？

提示：`video_frame_t.timestamp` 是一个起点，但不够覆盖全链路。

### 9.8 指标体系

请设计一个 `/status` 或结构化日志输出，至少包含 10 个指标，用于判断系统是否健康。

提示：FPS、队列长度、丢帧、编码错误、RTP 包、客户端数、内存、CPU。

## 10. 综合实践题

这些题目可以写成小文档、画图，或真的改代码实现。

### 10.1 画一张端到端架构图

要求包含：

- V4L2 摄像头。
- 采集线程。
- 原始帧队列。
- 主消费循环。
- UDP 原始帧输出。
- MPP 编码器。
- RTSP server。
- RTP sender。
- 播放器客户端。

### 10.2 写一份“帧所有权表”

按阶段说明 `frame.data` 或 H.264 packet 的所有权：

| 阶段 | 谁拥有数据 | 谁负责释放 |
| --- | --- | --- |
| 采集线程刚复制完成 | 待填写 | 待填写 |
| push 成功后 | 待填写 | 待填写 |
| pop 成功后 | 待填写 | 待填写 |
| UDP 发送时 | 待填写 | 待填写 |
| RTSP H.264 入队后 | 待填写 | 待填写 |

### 10.3 写一个 UDP 接收端设计说明

不要求立刻编码，先写清：

- 如何识别 magic 和 version。
- 如何按 frame_id 聚合分片。
- 如何处理乱序、丢包、重复包。
- 如何设置超时清理。
- 如何把完整 NV12 帧保存或显示。

### 10.4 给 `frame_queue` 写单元测试思路

设计至少 6 个测试用例：

- 创建非法容量。
- push/pop 一帧。
- 满队列丢旧帧。
- timeout。
- stop 后 pop 行为。
- 多线程生产消费。

### 10.5 给 RTSP 做一次并发测试计划

基于 `tools/rtsp_concurrency_test.py` 或 ffmpeg，设计 1、4、8 路客户端拉流测试。说明测试命令、观察指标和通过标准。

### 10.6 分析一次故障日志

阅读 `RTSP_RTP_H264_DEBUG_NOTES.md`，用自己的话解释为什么“RTSP/SDP 正常，但 ffmpeg 保存为空”最终怀疑到 IDR 问题。

### 10.7 设计截图功能

如果要给项目加“保存当前帧截图”，你会从原始 NV12 帧保存，还是从 H.264 解码后保存？为什么？需要引入哪些库或格式转换？

提示：这题没有唯一答案，重点是说清取舍。

### 10.8 设计录像功能

如果先实现最小可用录像，你会保存 `.h264` 裸流还是封装 MP4？各自优缺点是什么？

提示：裸流简单，MP4 更通用但需要封装时间戳和索引。

### 10.9 做一次代码审查

选择一个模块，按代码审查格式列出：

- 可能的 bug。
- 并发风险。
- 资源泄漏风险。
- 日志或错误处理不足。
- 可以补的测试。

建议模块：`rtsp_h264_server.c` 或 `camera_capture.c`。

### 10.10 写一份“下一步改造计划”

基于你答题暴露的薄弱点，写一份 1 周改造计划。要求每天有明确目标、涉及文件和验收方式。

提示：可以参考 `15_DAY_IMPLEMENTATION_PLAN.md`，但要按你自己的理解重新组织。

## 11. 自测评分标准

可以用下面标准判断自己掌握程度：

| 等级 | 标准 |
| --- | --- |
| 入门 | 能说清项目主链路，知道各模块文件大致负责什么 |
| 熟悉 | 能追踪一帧从 V4L2 到 UDP/RTSP 的完整路径，能解释内存所有权 |
| 进阶 | 能解释队列、线程退出、RTSP/RTP/H.264 的关键设计和常见故障 |
| 工程化 | 能提出合理的性能优化、可观测性、压测、部署和异常恢复方案 |
| 深入 | 能在不破坏现有边界的前提下独立实现一个中等规模改进，并补文档和测试 |

## 12. 推荐答题顺序

如果时间有限，优先完成这些题：

1. `1.4` 主链路顺序。
2. `3.5` 为什么要复制 V4L2 buffer。
3. `3.7` 和 `3.8` 帧所有权。
4. `4.2` 队列满时丢旧帧。
5. `5.5` 没有 PLAY 客户端时不编码。
6. `7.5` RTP timestamp。
7. `7.7` 单 NAL 和 FU-A。
8. `8.5` RTSP 线程退出。
9. `9.1` 当前链路复制次数。
10. `10.2` 帧所有权表。

能把这 10 题讲清楚，就已经抓住了这个项目最核心的学习价值。
