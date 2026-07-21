# 停止带音频录像时发生 Segmentation fault

## 基本信息

- 记录日期：2026-07-21
- 影响功能：ALSA + FDK-AAC + fMP4 音视频录像
- 影响版本：Buildroot 中的 FDK-AAC 0.1.5
- 修复文件：`src/audio/fdk_aac_encoder.c`
- 修复状态：代码已修改并通过交叉编译；等待 RK3566 设备运行验证

## 问题现象

启用 USB 麦克风并开始音视频录像后，编码和写入过程正常：

```text
[INFO]  frames=66400 fps=30.0 q=0 drop=0 enc_in=65972 enc_out=65972 enc_err=0 rtp=0
[INFO]  frames=66500 fps=30.0 q=0 drop=0 enc_in=66072 enc_out=66072 enc_err=0 rtp=0
Segmentation fault
```

段错误发生在用户点击“停止录像”时。进程异常退出后，当前录像文件仍然保留为
`.mp4.part`，没有正常重命名为 `.mp4`。

## 调用路径

停止录像时的主要调用路径如下：

```text
HTTP 停止录像请求
  -> mpp_h264_rtsp_record_stop()
  -> audio_capture_stop()
  -> 等待音频采集线程退出
  -> flush_encoder()
  -> fdk_aac_encoder_flush()
  -> aacEncEncode()
  -> Segmentation fault
```

为了让录像包含编码器内部尚未输出的 AAC 数据，音频线程退出前会调用
FDK-AAC 的 flush 接口。崩溃发生在该收尾阶段，尚未执行后续的 fMP4 关闭和
文件重命名。

## 根本原因

原来的封装代码在正常编码时向 `aacEncEncode()` 传入输入描述符，但在 flush
时将输入描述符设置为 `NULL`：

```c
result = aacEncEncode(handle,
                      num_input_samples >= 0 ? &input_desc : NULL,
                      &output_desc, &input_args, &output_args);
```

flush 时 `num_input_samples` 为 `-1`，因此实际调用相当于：

```c
aacEncEncode(handle, NULL, &output_desc, &input_args, &output_args);
```

当前 Buildroot 使用的 FDK-AAC 0.1.5 默认启用了 metadata 模块。AAC-LC
配置允许 metadata 后，库内部在编码和 flush 路径中会调用
`getBufDescIdx(inBufDesc, ...)`，该函数直接访问：

```c
pBufDesc->numBufs
```

因此传入的 `inBufDesc` 为 `NULL` 时会发生空指针解引用。FDK-AAC 0.1.5
自带的 `aac-enc.c` 示例在 flush 时仍然传入一个零初始化的输入描述符，而不是
传入 `NULL`。

需要注意，`aacEncEncode(handle, NULL, NULL, NULL, NULL)` 只用于编码器初始化，
不能据此认为 flush 时也可以单独将输入描述符设为 `NULL`。

## 修复方法

`input_desc` 在函数入口处已经被零初始化：

```c
AACENC_BufDesc input_desc = {0};
```

修复后，正常编码和 flush 都向 FDK-AAC 传入该描述符：

```c
result = aacEncEncode(handle, &input_desc, &output_desc,
                      &input_args, &output_args);
```

正常编码时，描述符包含 PCM 输入缓冲区；flush 时，它是合法的空描述符，同时
`input_args.numInSamples` 为 `-1`。这种调用方式与 FDK-AAC 0.1.5 自带示例一致。

修复位置：[`src/audio/fdk_aac_encoder.c`](../../src/audio/fdk_aac_encoder.c)

## `.mp4.part` 没有重命名的原因

正常停止录像时，程序应依次完成：

1. 停止音频采集并 flush AAC 编码器。
2. 排空音视频录像队列。
3. 关闭并同步 fMP4 文件。
4. 将 `.mp4.part` 重命名为 `.mp4`。

本问题在第 1 步发生段错误，进程没有机会执行第 2 至第 4 步。因此残留
`.mp4.part` 是停止流程被异常中断的结果，并不是必须录满 10 分钟才会生成
`.mp4`。

## 构建与测试

使用 RK3566 Buildroot 交叉工具链，以以下功能组合完成了全量编译和链接：

```bash
make ENABLE_MPP_RTSP=1 ENABLE_AUDIO_RECORDING=1
```

以下现有回归测试通过：

```text
fmp4_muxer_test: PASS
recording_storage_test: PASS
h264_recorder_test: PASS
```

交叉构建中 `src/recording/recording_storage.c` 存在原有的
`-Wformat-truncation` 警告，与本次 AAC flush 修复无关。本次修改没有引入新的
编译警告或链接错误。

## 设备端验证步骤

1. 重新编译应用程序并替换 RK3566 设备上的 `rk_capture_demo`。
2. 启用 USB 麦克风，开始录像并持续数秒。
3. 点击停止录像，确认进程不再发生 `Segmentation fault`。
4. 确认日志出现以下信息：

   ```text
   h264_recorder: MP4 segment ... completed
   ```

5. 确认当前 `.mp4.part` 已重命名为 `.mp4`。
6. 使用 `ffprobe` 或 `ffplay` 检查文件同时包含 H.264 视频轨和 AAC 音频轨。
7. 连续执行多轮“开始录像/停止录像”，确认 AAC 编码器可以重复初始化和停止。

本修复只涉及应用程序代码，不需要重新编译或重新烧录 Buildroot。
