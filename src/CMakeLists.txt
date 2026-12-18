if(BUILD_SHARED)
    add_library(mw_log SHARED log/logging.cc)
    target_compile_definitions(mw_log PRIVATE MW_LOG_BUILDING_LIBRARY)
else()
    add_library(mw_log STATIC log/logging.cc)
    target_compile_definitions(mw_log PUBLIC MW_LOG_STATIC_LIBRARY)
endif()
add_library(mw::log ALIAS mw_log)

target_include_directories(mw_log
    PUBLIC
        "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
        "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>"
    PRIVATE "${PROJECT_SOURCE_DIR}/src"
)

target_link_libraries(mw_log
    PUBLIC
        fmt::fmt
    PRIVATE
        spdlog::spdlog
)

target_compile_features(mw_log PUBLIC cxx_std_17)
set_target_properties(mw_log PROPERTIES
    POSITION_INDEPENDENT_CODE ON
)

set(MW_STREAMER_SOURCES
    streamer/ffmpeg/audio_frame_adapter.cc
    streamer/ffmpeg/av_dictionary.cc
    streamer/ffmpeg/codec_context.cc
    streamer/ffmpeg/codec_parameters.cc
    streamer/ffmpeg/error.cc
    streamer/ffmpeg/filter_graph.cc
    streamer/ffmpeg/frame.cc
    streamer/ffmpeg/sei_packet.cc
    streamer/ffmpeg/hw_device_context.cc
    streamer/ffmpeg/packet.cc
    streamer/ffmpeg/stream_info.cc
    streamer/init/init.cc
    streamer/input/av_input.cc
    streamer/input/av_input_proxy.cc
    streamer/input/av_probe.cc
    streamer/input/input_info.cc
    streamer/decoder/av_decoder.cc
    streamer/filter/av_media_filter.cc
    streamer/filter/force_fps.cc
    streamer/filter/audio_resampler.cc
    streamer/syncer/syncer.cc
    streamer/syncer/syncer_timing.cc
    streamer/scheduler/scheduler.cc
    streamer/scheduler/realtime_timing.cc
    streamer/input/av_media_source.cc
    streamer/input/source_video_replay.cc
    streamer/pipeline/live_pipeline.cc
    streamer/pipeline/remux_pipeline.cc
    streamer/pipeline/remux_audio_probe.cc
    streamer/pipeline/offline_pipeline.cc
    streamer/platform/thread.cc
    streamer/encoder/av_encoder.cc
    streamer/writer/writer.cc
    streamer/performance/latency.cc
    streamer/performance/live_performance.cc
    streamer/performance/settings.cc
    streamer/remuxer/packet_converter.cc
    streamer/remuxer/remux_output.cc
    streamer/remuxer/remuxer.cc
    streamer/recorder/audio_transcoder.cc
    streamer/recorder/recorder.cc
    streamer/clip/clip_output.cc
)

if(WIN32)
    list(APPEND MW_STREAMER_SOURCES streamer/platform/runtime_windows.cc)
else()
    list(APPEND MW_STREAMER_SOURCES streamer/platform/runtime_posix.cc)
endif()

if(BUILD_SHARED)
    add_library(mw_streamer SHARED ${MW_STREAMER_SOURCES})
    target_compile_definitions(mw_streamer PRIVATE MW_STREAMER_BUILDING_LIBRARY)
    set_target_properties(mw_streamer PROPERTIES
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN YES
    )
else()
    add_library(mw_streamer STATIC ${MW_STREAMER_SOURCES})
    target_compile_definitions(mw_streamer PUBLIC MW_STREAMER_STATIC_LIBRARY)
endif()
add_library(mw::streamer ALIAS mw_streamer)
target_include_directories(mw_streamer PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>"
    PRIVATE "${PROJECT_SOURCE_DIR}/src"
)
target_compile_features(mw_streamer PUBLIC cxx_std_17)
target_link_libraries(mw_streamer
    PUBLIC mw::log FFmpeg::avformat FFmpeg::avcodec FFmpeg::avutil FFmpeg::avfilter
    PRIVATE fmt::fmt Threads::Threads FFmpeg::avdevice FFmpeg::swresample
        ZLMediaKit::MediaKit ZLMediaKit::ext-codec
)
if(WIN32)
    target_link_libraries(mw_streamer PRIVATE winmm)
endif()

if(BUILD_TESTS AND BUILD_SHARED)
    # Internal SDK tests keep one SDK/runtime instance within their executable.
    add_library(mw_streamer_test_static STATIC ${MW_STREAMER_SOURCES})
    target_compile_definitions(mw_streamer_test_static PUBLIC MW_STREAMER_STATIC_LIBRARY)
    target_include_directories(mw_streamer_test_static PUBLIC
        "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
        PRIVATE "${PROJECT_SOURCE_DIR}/src")
    target_link_libraries(mw_streamer_test_static PUBLIC
        mw::log FFmpeg::avformat FFmpeg::avcodec FFmpeg::avutil FFmpeg::avfilter
        PRIVATE fmt::fmt Threads::Threads FFmpeg::avdevice FFmpeg::swresample
            ZLMediaKit::MediaKit ZLMediaKit::ext-codec)
    if(WIN32)
        target_link_libraries(mw_streamer_test_static PRIVATE winmm)
    endif()
endif()

foreach(target IN ITEMS mw_streamer mw_streamer_test_static)
    if(MW_ENABLE_CUDA AND TARGET ${target})
        target_include_directories(${target} SYSTEM PRIVATE
            "${PROJECT_SOURCE_DIR}/third_party/nv-codec-headers/include")
        target_link_libraries(${target} PRIVATE ${CMAKE_DL_LIBS})
    endif()
endforeach()

if(BUILD_FRAME_CONVTER)
    find_package(OpenCV REQUIRED CONFIG COMPONENTS core)
    find_package(FFmpeg REQUIRED COMPONENTS SWSCALE)
    set(MW_FRAME_CONVTER_SOURCES frame_convter/opencv_cpu_convter.cc
        frame_convter/image_convter.cc image/image.cc)
    if(BUILD_SHARED)
        add_library(mw_frame_convter SHARED ${MW_FRAME_CONVTER_SOURCES})
        target_compile_definitions(mw_frame_convter PRIVATE MW_FRAME_CONVTER_BUILDING_LIBRARY)
        set_target_properties(mw_frame_convter PROPERTIES
            CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN YES)
    else()
        add_library(mw_frame_convter STATIC ${MW_FRAME_CONVTER_SOURCES})
        target_compile_definitions(mw_frame_convter PUBLIC MW_FRAME_CONVTER_STATIC_LIBRARY)
    endif()
    add_library(mw::frame_convter ALIAS mw_frame_convter)
    target_include_directories(mw_frame_convter PRIVATE "${PROJECT_SOURCE_DIR}/src")
    target_compile_features(mw_frame_convter PUBLIC cxx_std_17)
    target_compile_definitions(mw_frame_convter PUBLIC
        MW_CONVTER_ENABLE_GPUMAT=$<BOOL:${MW_CONVTER_ENABLE_GPUMAT}>
        MW_CONVTER_ENABLE_UMAT=$<BOOL:${MW_CONVTER_ENABLE_UMAT}>
        MW_ENABLE_RKMPP=$<BOOL:${MW_ENABLE_RKMPP}>)
    target_link_libraries(mw_frame_convter PUBLIC mw::streamer opencv_core
        PRIVATE FFmpeg::swscale)
    if(MW_CONVTER_ENABLE_GPUMAT)
        if(NOT CUDAToolkit_ROOT AND CUDA_TOOLKIT_ROOT_DIR)
            set(CUDAToolkit_ROOT "${CUDA_TOOLKIT_ROOT_DIR}")
        endif()
        find_package(CUDAToolkit REQUIRED)
        if(NOT CMAKE_CUDA_COMPILER AND NOT DEFINED ENV{CUDACXX})
            set(CMAKE_CUDA_COMPILER "${CUDAToolkit_NVCC_EXECUTABLE}")
        endif()
        enable_language(CUDA)
        target_sources(mw_frame_convter PRIVATE
            frame_convter/opencv_cuda_convter.cc frame_convter/cuda_pixels.cu)
        set_target_properties(mw_frame_convter PROPERTIES
            CUDA_STANDARD 17 CUDA_STANDARD_REQUIRED YES
            CUDA_RUNTIME_LIBRARY Shared)
        target_link_libraries(mw_frame_convter PUBLIC CUDA::cudart
            PRIVATE CUDA::cuda_driver CUDA::nppicc CUDA::nppc)
    endif()
    if(MW_CONVTER_ENABLE_UMAT AND MW_ENABLE_RKMPP)
        find_package(OpenCL REQUIRED)
        find_package(RGA REQUIRED)
        target_sources(mw_frame_convter PRIVATE frame_convter/opencv_rga_convter.cc)
        target_link_libraries(mw_frame_convter PRIVATE OpenCL::OpenCL RGA::RGA)
    endif()
endif()
