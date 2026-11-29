# mw-streamer

面向 Windows 和 Linux 的 C++17 音视频处理库，目前正在开发中。

提供媒体输入、解码、滤镜处理、音视频同步、编码、封装、推流、本地发布和文件录制能力。

使用 CMake 构建，支持静态库和动态库。主要依赖 FFmpeg、ZLMediaKit、OpenSSL 和 SRT。

## 输入帧率

`AvProbe` 和 `AvInput` 的 `StreamInfo.frame_rate` 保存输入的平均帧率
（`AVStream::avg_frame_rate`），与 FFmpeg 显示的 `fps` 一致。
`base_frame_rate` 单独保存 `r_frame_rate`（`tbr`），`decoder_frame_rate`
保存解码器使用的 `av_guess_frame_rate()` 提示。平均帧率未知时保持未知，
自动输出配置不得用基础帧率冒充平均帧率；显式配置的输出帧率独立生效。
可变帧率输入仍按源 PTS 调度，平均 FPS 不表示每帧具有相同持续时间。

新增字段改变了 `StreamInfo` 的 ABI；升级时须一起重新编译 SDK 和所有调用方。

## 离线视频写入

`mw::streamer::Writer` 是独立的本地 MP4 或 HLS 写入组件，不会自动接入
`OfflinePipeline`。先初始化 SDK，再以管线使用的同一个 `HwDeviceContext`
构造 writer；依次调用 `Open(path, AvEncoderConfig)`、`WriteVideo(frame)` /
`WriteAudio(frame)`，业务缓存全部输出后显式调用 `Finish()`。

音视频写入由调用方串行执行，编码容量不足时阻塞等待，不丢帧、不按本地时钟
限速。内部复用 `AvEncoder` 的工作线程，writer 不增加投递线程。写入返回只表示
帧已受理，只有 `Finish()` 成功才表示编码、文件封装和关闭全部完成。异步编码及
文件 IO 错误会在后续写入或 `Finish()` 抛出；析构仅取消和清理，不能代替完成检查。
`RequestStop()` 可从另一线程唤醒容量等待，但不会强行中断正在进行的磁盘 IO。

通过 `AvEncoderConfig` 的 `NONE` 格式禁用不需要的轨道。视频尺寸、像素格式和
编码 FPS 显式配置，writer 不缩放、不做帧率转换；来源帧的时间缺口保留。音频可
直接提交解码后的采样格式、采样率和声道布局，由现有 `AudioResampler` 转换到编码
目标。CPU/CUDA 视频复用编码器的设备与帧布局校验，调用线程无需预先绑定 CUDA
context。路径可以是本地 `.mp4` 或 `.m3u8`，父目录须已存在，同名输出会覆盖。
`.mp4` 写入单个 fMP4 文件，`.m3u8` 写入带 fMP4 分片的 HLS 点播列表。

输入帧、共享像素和音频样本只读，每轨必须有有效且严格递增的来源 PTS/time_base。
writer 等所有启用轨道首帧到齐后，自动取最早的来源呈现时间作为共同起点；编码包
在各自编码时间基内统一平移，再交给文件封装器。保留音画偏移、B 帧重排及 AAC
预滚，不分别归零、不补静音、不修复时间线。起点尚未确定时缓存压缩包，不阻塞
等待另一轨首帧；该启动缓存会随首轨提前量增长。`source_start_time()` 返回共同起点，
可用于算法分片与输出播放时间的映射，仍须考虑编码时间基的舍入精度。

每个实例只允许一次 `Open`。空任务或缺少任一启用轨道首帧时，`Finish()` 明确失败；
成功后重复调用 `Finish()` 无操作。异常或取消保留可能存在的部分文件，不报告成功。

## 编码包交付与录制

`Recorder` 接收已编码的 H.264/H.265 视频包和 AAC 音频包。输出路径为
`.mp4` 时写入 fragmented MP4，为 `.m3u8` 时写入带 fMP4 分片的 HLS VOD。
HLS 目标分片时长为 1 秒，视频按源关键帧切片。调用 `Stop()` 等待已提交的包写完，并完成播放列表。
设置 `RecorderConfig::hls_init_metadata` 可让 FFmpeg 在 fMP4 初始化段写入 `mdta` 文本，
例如 `{{"manifest", "manifest.fb"}, {"events", "events.fb"}}`。FFmpeg 通过单份 M3U8 的
`EXT-X-MAP` 引用初始化段，录制期间持续更新 EVENT 播放列表。调用方可以独立更新这些 URI 指向的文件。

`RemuxPipeline` 默认立即交付输入编码包，不按播放时钟等待。实时流录制不再额外
节流；本地文件或网络点播文件的转封装按可处理的速度完成，媒体时间戳和播放时长
保持不变。

只有需要将文件按播放速度推送时，才显式设置 `RemuxPipelineConfig::pace = true`。
此时 `speed` 和 `max_ahead` 控制交付节奏，`SetSpeed()` 可动态调整倍速。输入 URL
的协议不用于推断直播或点播。落后于其他轨道的旧包不能拉回共享调度时钟。

默认交付行为及 `RemuxPipelineConfig` 的 ABI 已改变；升级时一起重编 SDK 和调用方。
原来依赖默认限速的文件推流调用须显式开启 `pace`。

## 性能日志

直播优先开启 `InitConfig.performance.stages[PerformanceStage::kLivePipeline]`
的 `PerformanceMode::kSummary`，每约两秒输出一条 `streamer.perf`。
先看 `output` 和 `process.headroom`，都先列最近一次报告，再列最近最多五次报告。
`output` 显示滤镜实交帧数和参考帧数。参考帧数由编码目标 FPS 乘实际经过时间得出，
源帧率与编码目标不同时，优先按 `input` 和 `encoder` 判断两侧流量。
`headroom` 是目标帧间隔减去平均滤镜耗时，单位为毫秒；负值表示平均耗时超过该预算。
`input.read`、`input.processed`、编码送入、出包和重同步只统计最近一次报告。
`encoder.submitted` 含帧率转换和补帧，`encoder.packets` 按视频包计数。
重同步从第二次建立映射开始计数，编码阻塞按每次新阻塞计数。

排查单个阶段时，可在调用 `Init` 前将对应的 `InitConfig.performance.stages` 项设为
`PerformanceMode::kSummary`。例如 `PerformanceStage::kAudioResampler` 的记录
同样使用 `streamer.perf`，通过 `stage=filter.audio_resampler` 识别。

## Live 事件剪辑

`LivePipelineConfig.clip.enabled` 默认为 `false`。启动前开启并设置
`cache_duration`（默认 30 秒）和 `max_cache_bytes`（默认 64 MiB），即可在编码输出
旁维护按 GOP 对齐的历史缓存。`OfflinePipeline` 不接入此功能；运行中不动态启停。

业务在事件来源帧进入处理时保存该帧的 `source_generation()` 和
`pts/time_base`。异步检测或业务 FIFO 延迟后发布事件时，仍使用当时保存的代次和
来源时间，不能读取通知时刻的当前时间。使用 `ClipRequest` 指定 `event_id`、
`time`、`before`、`after` 和本地 MP4 `path`，再调用 `pipeline.SubmitClip(request)`。
路径父目录须存在，每条请求使用独立的输出路径。请求可重叠，各自等待素材，齐备后后台
串行写盘。输出历史和等待写盘的请求共享压缩包，按同一字节预算保留。

Pipeline 仅负责转交请求，未创建剪辑模块时记录 ERROR。剪辑模块负责历史时间映射、
编码包缓存、GOP 边界选择和异步录盘，所有剪辑相关错误、终止和完成均通过日志输出，
没有返回值或结果回调，失败不停止直播。剪辑不会重新编码或改变直播的音视频时间线。
剪辑按可解码 GOP 对齐，前置历史不足时使用区间内最早可用的关键帧。
输入切代时更新输入时间映射，连续的输出缓存和已定位的剪辑继续使用。
停止直播时写完已齐备的请求，放弃素材尚未齐备的请求。

新增配置和接口会改变 C++ ABI，SDK 和调用方须一起重新编译。
