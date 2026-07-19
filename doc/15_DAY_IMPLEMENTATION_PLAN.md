# 15 天实现计划：系统化、可观测与简单 HTTP 控制

## 1. 总目标

按每天约 5 小时计算，本计划用 15 天完成项目从 Demo 到小型实时视频系统的第一轮工程化升级。

目标范围：

- 完成项目定位、架构图、模块职责表。
- 完成 RTSP 并发压测说明和 `BENCHMARK.md`。
- 跑一组真实板端压测数据。
- 增加统一运行状态结构。
- 增加编码耗时统计。
- 增加结构化日志。
- 增加 HTTP `/status` 状态查询接口。
- 增加一个简单 HTTP 回传控制接口。
- 完善慢客户端和异常断开处理。

不纳入本轮强制目标：

- RTSP over TCP interleaved。
- RTCP Sender Report。
- 完整录像系统。
- DMA-BUF zero-copy。
- 大规模重构为完整多级线程流水线。

## 2. HTTP 功能边界

### 2.1 `/status`

第一版建议做只读状态接口：

```text
GET /status
```

返回 JSON，建议字段：

```json
{
  "uptime_sec": 123,
  "capture_frames": 3600,
  "capture_fps": 30.0,
  "queue_size": 0,
  "queue_dropped": 0,
  "encode_frames": 3590,
  "encode_errors": 0,
  "encode_last_ms": 3.2,
  "encode_avg_ms": 3.5,
  "rtp_packets": 123456,
  "rtsp_clients": 2,
  "rtsp_playing_clients": 2
}
```

### 2.2 简单回传控制

第一版建议只做最小可落地控制：

```text
POST /control/idr
```

作用：

- 客户端请求服务端让编码器尽快产生 IDR 关键帧。
- 新客户端播放黑屏、画面恢复、测试重连时都能用。
- 实现成本低，和现有 RTSP PLAY 后请求 IDR 的机制方向一致。

可选扩展：

```text
POST /control/bitrate
```

请求体：

```json
{
  "bitrate": 4000000
}
```

如果 15 天内时间紧，优先完成 `/control/idr`，把动态码率调整留作后续。

## 3. 每日计划

## Day 1：重写项目定位和场景说明

目标：让项目从“采集推流 Demo”升级成“低延迟实时视频系统”。

任务：

- 修改 `FEATURES.md` 开头的项目描述。
- 补充应用场景：边缘摄像头、局域网预览、工业视觉采集、嵌入式视频网关。
- 明确系统目标：低延迟、稳定拉流、资源占用可控、可观测。
- 补充一段项目价值描述，说明它解决什么问题。

产出：

- `FEATURES.md` 中有清晰项目定位。
- 项目描述可以直接用于简历初版。

验收：

- 看文档时能明确知道项目面向什么场景。
- 不再只像硬件接口调用 Demo。

## Day 2：补架构图和模块职责表

目标：把系统边界讲清楚。

任务：

- 在 `FEATURES.md` 增加端到端数据流图。
- 增加未来演进版线程模型图。
- 增加模块职责表。
- 补充资源生命周期说明：init、start、stop、deinit。

建议架构图：

```text
Camera Sensor
    |
    v
V4L2 Capture Thread
    |
    v
Frame Queue
    |
    +--> Raw UDP Output
    |
    v
MPP H.264 Encoder
    |
    v
RTSP/RTP Server
    |
    v
ffplay / VLC / NVR / Client
```

产出：

- `FEATURES.md` 有系统架构章节。
- 有模块职责表。

验收：

- 能清楚说明每个 `.c/.h` 文件负责什么。
- `main.c` 的角色被描述为编排层，而不是所有逻辑混在一起。

## Day 3：补 RTSP 并发压测说明

目标：让压测流程可复现。

任务：

- 给 `tools/rtsp_concurrency_test.py` 写使用说明。
- 在 `FEATURES.md` 或单独文档中说明压测参数。
- 解释 clean、playable、failed 等结果含义。
- 补充 1/4/8/16 路拉流的推荐测试命令。

示例命令：

```bash
python3 tools/rtsp_concurrency_test.py rtsp://<board-ip>:8554/live -n 8 --hold 60 --ramp-delay 1
```

产出：

- 压测脚本有明确说明。
- 后续测试结果可复现。

验收：

- 另一个人拿到文档后能独立跑压测。

## Day 4：新建 `BENCHMARK.md`

目标：建立正式压测报告模板。

任务：

- 新建 `BENCHMARK.md`。
- 写测试环境模板：板卡、系统、摄像头、网络、客户端机器。
- 写运行参数模板：分辨率、fps、码率、GOP、RTSP 端口。
- 写测试项目表格：单路预览、并发拉流、长稳、资源占用、端到端延迟。
- 写数据记录方式。

产出：

- `BENCHMARK.md` 初版。

验收：

- 文档里能填真实数据，而不是只写“待测试”。

## Day 5：板端单路 RTSP 基础压测

目标：得到第一组真实数据。

任务：

- 在 RK3566 板端启动 RTSP 推流。
- 使用 ffplay 或 VLC 单路拉流。
- 记录分辨率、fps、码率、运行时长。
- 记录程序日志中的输入帧数、队列丢帧、RTP packet 数、编码错误。
- 记录 CPU、内存、网络带宽。

产出：

- 单路 RTSP 播放数据。
- `BENCHMARK.md` 填入第一组真实结果。

验收：

- 720p@30fps 单路拉流能稳定播放。
- 有真实日志和数据。

## Day 6：RTSP 并发拉流压测

目标：验证多客户端播放能力。

任务：

- 使用 `rtsp_concurrency_test.py` 测试 1/4/8 路客户端。
- 记录 clean clients、playable clients、失败原因。
- 观察服务端日志中的客户端连接和断开。
- 记录 CPU、内存、网络带宽。
- 如果 8 路失败，记录失败点，不强行修。

产出：

- 多客户端压测数据。
- 初步问题清单。

验收：

- 至少完成 1/4/8 路测试。
- `BENCHMARK.md` 有并发拉流表格。

## Day 7：P0 文档收尾和问题复盘

目标：完成第一周文档和数据闭环。

任务：

- 整理 Day 5、Day 6 数据。
- 补充测试结论。
- 写当前瓶颈和后续优化点。
- 更新 `IMPROVEMENT_PLAN_VS_SENIOR_PROJECT.md` 中的阶段进度。
- 整理第二周代码改造 TODO。

产出：

- P0 完成版文档。
- 压测报告初版。
- 第二周开发清单。

验收：

- 项目已有场景、架构、压测方法和真实数据。

## Day 8：设计统一运行状态结构

目标：为 `/status`、结构化日志、压测统计打基础。

任务：

- 设计 `runtime_stats_t` 或类似结构。
- 字段覆盖采集、队列、编码、RTSP/RTP、HTTP 控制。
- 明确哪些字段由哪个模块更新。
- 明确多线程访问方式，优先使用互斥锁或简单原子计数。

建议字段：

```text
start_time
capture_frames
queue_dropped
encode_frames
encode_errors
encode_last_ms
encode_total_ms
rtp_packets
rtp_send_errors
rtsp_clients
rtsp_playing_clients
control_idr_requests
```

产出：

- 运行状态结构设计。
- 代码中有初步 stats 模块或结构。

验收：

- 后续日志和 HTTP `/status` 都能从同一份状态读取数据。

## Day 9：增加编码耗时统计

目标：知道 MPP 编码耗时和链路瓶颈。

任务：

- 在 MPP 编码入口打开始时间。
- 在编码输出完成后打结束时间。
- 统计 last、avg、max。
- 记录 encode frame count 和 encode error count。
- 将数据写入统一 stats。

产出：

- 编码耗时统计。
- 日志中能看到编码耗时。

验收：

- 运行 RTSP 时能看到类似 `encode_last_ms`、`encode_avg_ms` 的数据。

## Day 10：增加结构化日志

目标：让运行状态更容易观察和用于压测。

任务：

- 把原有零散统计日志整理成固定格式。
- 每隔固定帧数或固定秒数输出一次。
- 输出 capture、queue、encode、rtsp、rtp、control 的核心状态。
- 日志字段名称尽量和 `/status` JSON 对齐。

示例：

```text
stats uptime=60s capture_frames=1800 fps=30.0 queue=0 dropped=0 encode_avg_ms=3.5 rtp_packets=100000 clients=2 playing=2 idr_requests=1
```

产出：

- 结构化运行日志。

验收：

- 不开 HTTP 时，也能通过日志看清系统运行状态。

## Day 11：实现 HTTP server 基础框架

目标：先让 HTTP 控制面跑起来。

任务：

- 新增轻量 HTTP server 模块，例如 `http_control_server.c/.h`。
- 支持监听端口配置，默认可以使用 `8080`。
- 支持最小 HTTP 请求解析。
- 支持 `GET /status` 路由占位。
- 支持优雅退出和 socket 释放。
- 编译选项可先默认开启，也可以做成 `ENABLE_HTTP_CONTROL=1`。

产出：

- HTTP server 能启动。
- 浏览器或 curl 访问能收到响应。

验收：

- `curl http://<board-ip>:8080/status` 能返回合法 HTTP 响应。

## Day 12：实现 HTTP `/status`

目标：通过 HTTP 查询系统状态。

任务：

- 从统一 stats 中读取状态。
- 手写简单 JSON 输出。
- 包含 uptime、capture、queue、encode、rtsp、rtp 等字段。
- 处理不存在路径，返回 404。
- 处理非 GET `/status`，返回 405 或简单错误。

产出：

- `GET /status` 可用。

验收：

- `curl http://<board-ip>:8080/status` 返回 JSON。
- JSON 字段和结构化日志数据基本一致。

## Day 13：实现简单回传控制 `/control/idr`

目标：客户端可以通过 HTTP 下发控制命令。

任务：

- 增加 `POST /control/idr`。
- HTTP server 收到请求后设置一个控制标志或调用回调。
- MPP/RTSP 链路读取控制请求，触发 request IDR。
- stats 中增加 `control_idr_requests`。
- 日志记录每次控制请求。

响应示例：

```json
{
  "ok": true,
  "command": "request_idr",
  "control_idr_requests": 3
}
```

产出：

- HTTP 回传控制第一版。

验收：

- `curl -X POST http://<board-ip>:8080/control/idr` 能返回成功。
- 服务端日志能看到 IDR 请求计数增加。
- 新客户端或当前客户端后续能更快拿到关键帧。

## Day 14：完善慢客户端和异常断开处理

目标：提升 RTSP 多客户端稳定性。

任务：

- 检查 RTP `sendto` 失败后的处理。
- 检查 RTSP 客户端断开后的清理。
- 检查 PLAY、TEARDOWN、socket error 是否正确更新状态。
- 增加客户端发送失败计数。
- 慢客户端或异常客户端不能影响其他客户端。
- 重新跑 1/4/8 路拉流测试。

产出：

- 更清楚的异常客户端处理。
- stats 中客户端状态更准确。

验收：

- 客户端断开后 `/status` 中客户端数能下降。
- 异常客户端不会导致整个服务退出。

## Day 15：总回归、压测复测和简历总结

目标：把两周成果固化成可展示结果。

任务：

- 跑单路 RTSP 回归测试。
- 跑多路 RTSP 并发测试。
- 测试 `/status`。
- 测试 `/control/idr`。
- 更新 `BENCHMARK.md`。
- 更新 `FEATURES.md`。
- 写最终简历描述。
- 整理遗留问题和下一阶段计划。

产出：

- 15 天成果版代码和文档。
- 有真实数据的压测报告。
- 可展示的 HTTP 状态和控制接口。
- 简历描述初版。

验收：

- RTSP 可播放。
- `/status` 可查询状态。
- `/control/idr` 可下发控制。
- 并发压测数据已记录。
- 文档能说明项目架构、指标和工程闭环。

## 4. 每天 5 小时时间分配

建议每天固定节奏：

| 时间 | 内容 |
| --- | --- |
| 0.5h | 回顾昨天问题，确认当天目标 |
| 3h | 主要开发、压测或文档编写 |
| 1h | 调试、记录数据、修复明显问题 |
| 0.5h | 更新文档、提交 TODO、写当天结论 |

## 5. 15 天结束后的成果清单

代码成果：

- 统一运行状态结构。
- 编码耗时统计。
- 结构化日志。
- HTTP `/status`。
- HTTP `/control/idr`。
- 更完善的异常客户端处理。

文档成果：

- 更新后的 `FEATURES.md`。
- 新增 `BENCHMARK.md`。
- 更新后的改进计划。
- RTSP 并发压测说明。
- 简历项目描述。

测试成果：

- 单路 RTSP 播放数据。
- 1/4/8 路 RTSP 并发数据。
- HTTP `/status` 测试结果。
- HTTP `/control/idr` 测试结果。
- CPU、内存、网络、丢帧、编码错误等基础数据。

## 6. 风险和取舍

### 风险 1：HTTP server 占用时间超预期

取舍：

- 只实现最小 HTTP/1.0 请求解析。
- 只支持 `GET /status` 和 `POST /control/idr`。
- 不做复杂 JSON 解析。
- 不做长连接。

### 风险 2：动态 IDR 请求接入 MPP 不顺利

取舍：

- 先完成 HTTP 控制请求计数和日志。
- 如果 MPP 动态 IDR 接口暂时不好接，先把控制标志接入现有 request_idr 回调。
- 文档中标注当前控制已接收，编码器触发逻辑待完善。

### 风险 3：板端压测环境不稳定

取舍：

- 先完成单路和 4 路数据。
- 8 路或 16 路失败也记录失败原因。
- 压测报告中如实写明瓶颈，不为了数字强行包装。

### 风险 4：线程重构影响稳定性

取舍：

- 这 15 天不做大规模线程重构。
- 先明确边界、补状态和耗时统计。
- 完整编码线程拆分放到下一阶段。

## 7. 两周后可以写进简历的描述

完成本计划后，可以这样描述项目：

> 基于 RK3566 平台实现低延迟实时视频采集与 RTSP 推流系统，面向边缘摄像头和局域网实时预览场景。系统采用 V4L2 多平面采集、线程安全帧队列、Rockchip MPP 硬件 H.264 编码和轻量 RTSP/RTP server 构建端到端视频链路；通过固定容量队列和满队列丢弃旧帧策略降低实时链路延迟。补充统一运行状态结构、编码耗时统计和结构化日志，并实现 HTTP `/status` 状态查询与 `/control/idr` 回传控制接口，可实时查看 FPS、队列积压、丢帧、编码错误、RTP 发包和 RTSP 客户端状态。开发 ffmpeg 并发拉流压测脚本，完成单路和多路 RTSP 拉流验证，形成可复现的板端压测报告。

