# Rockchip 上游依赖

RK3588S 板端验证使用以下版本。以下补丁由本项目维护，用于保证 H.265 硬解的码流缓存同步及通过 `GetSourcePacket()` 获取 H.264 和 H.265 的原始压缩包。

| 上游仓库 | 分支 | 验证版本 | 本地补丁 |
| --- | --- | --- | --- |
| [nyanmisaka/mpp](https://github.com/nyanmisaka/mpp) | `jellyfin-mpp` | [`848b885f`](https://github.com/nyanmisaka/mpp/commit/848b885f95587994a53216e435f650041a894e31) | [随 H.264 和 H.265 图片重排传递来源包编号](mpp-hevc-source.patch)、[提交硬件前同步码流 DMA-BUF](mpp-hevc-stream-sync.patch) |
| [nyanmisaka/ffmpeg-rockchip](https://github.com/nyanmisaka/ffmpeg-rockchip) | `master` | [`9f4b3ed3`](https://github.com/nyanmisaka/ffmpeg-rockchip/commit/9f4b3ed30399f2fb84579c4597482940638e0442) | [按编号恢复解码帧的 `opaque_ref`](ffmpeg-rkmpp-hevc-opaque.patch) |

来源包编号的两份补丁需配套使用，码流缓存同步补丁独立生效。先应用两份 MPP 补丁并干净编译、安装，再应用 FFmpeg 补丁并使用该 MPP 构建。升级时运行 [H.264 和 H.265 来源包关联测试](../../tests/pipeline/rkmpp_source_packet_test.cc)，检查 B 帧重排和重复 PTS。
