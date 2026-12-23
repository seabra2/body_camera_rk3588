cmake_minimum_required(VERSION 3.16)
project(body_camera_rk3588 LANGUAGES C CXX)

# 用法见 README“编译目标”。改变选项后重新运行 cmake 即可，受影响的文件会自动重新编译。
option(USE_RGA "用 RGA 硬件缩放，需要 librga" OFF)
option(USE_RKNN_DETECTOR "启用 AI 检测" OFF)
option(BUILD_TESTS "编译单元测试" ON)
set(RKNN_ROOT "${CMAKE_SOURCE_DIR}/third_party/rknn_detector" CACHE PATH "RKNN 的头文件、运行库和模型")
set(RKNN_RT_LIB "${RKNN_ROOT}/lib/rknn/librknnrt.so" CACHE FILEPATH "RKNN 运行库，可以改成板子系统里的，例如 /usr/lib/librknnrt.so")

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()
set(CMAKE_C_FLAGS_RELWITHDEBINFO "-O2 -g")
set(CMAKE_CXX_FLAGS_RELWITHDEBINFO "-O2 -g")
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)  # 给编辑器使用
add_compile_options(-Wall -Wextra -Werror)
include_directories(include)

# ---------- 外部依赖 ----------

# 缺少某个依赖时，只跳过需要它的程序，其余照常编译
function(skip reason)
  message(STATUS "不编译 ${ARGN}：${reason}")
endfunction()

find_package(Threads REQUIRED)
find_package(JPEG QUIET)
find_package(Qt5 COMPONENTS Widgets Network QUIET)

# 优先用 scripts/build_mpp.sh 编译的 MPP，没有时用系统自带的
file(GLOB VENDORED_MPP_LIBS "${CMAKE_BINARY_DIR}/mpp-vendored/mpp/librockchip_mpp.so*")
if(VENDORED_MPP_LIBS)
  list(SORT VENDORED_MPP_LIBS)
  list(GET VENDORED_MPP_LIBS 0 MPP_LIB)
  set(MPP_INCLUDE "${CMAKE_BINARY_DIR}/mpp-vendored/include")
else()
  find_library(SYSTEM_MPP_LIB rockchip_mpp)
  find_path(SYSTEM_MPP_INCLUDE rockchip/rk_mpi.h)
  set(MPP_LIB "${SYSTEM_MPP_LIB}")
  set(MPP_INCLUDE "${SYSTEM_MPP_INCLUDE}")
endif()
# 运行脚本从缓存中读取它，判断是否需要重新配置
set(MPP_LIBRARY "${MPP_LIB}" CACHE INTERNAL "使用的 MPP 库")
if(MPP_LIB AND MPP_INCLUDE)
  set(MPP_FOUND TRUE)
  message(STATUS "MPP：${MPP_LIB}")
endif()

if(USE_RGA)
  find_package(PkgConfig QUIET)
  if(PkgConfig_FOUND)
    pkg_check_modules(RGA QUIET IMPORTED_TARGET librga)
  endif()
  if(RGA_FOUND)
    set(RGA_LIB PkgConfig::RGA)
  else()
    find_library(RGA_LIB rga)
    if(NOT RGA_LIB)
      message(FATAL_ERROR "USE_RGA=ON，但没有找到 librga；请安装 librga 或关闭 USE_RGA")
    endif()
  endif()
endif()

if(USE_RKNN_DETECTOR)
  set(DETECTOR_MODEL "${RKNN_ROOT}/model/RK3588/yolov5s-640-640.rknn")
  foreach(file "${RKNN_RT_LIB}" "${DETECTOR_MODEL}")
    if(NOT EXISTS "${file}")
      message(FATAL_ERROR "USE_RKNN_DETECTOR=ON，但没有找到 ${file}")
    endif()
  endforeach()
endif()

# ---------- 底层 C 模块 ----------

add_library(media_base STATIC
  src/min_demo/nv12_transform.c
  src/min_demo/osd_overlay.c
  src/min_demo/pixel_convert.c
  src/utils.c)

add_library(demo_config STATIC src/min_demo/demo_pipeline.c)
target_link_libraries(demo_config PUBLIC media_base)

add_library(v4l2_capture STATIC src/min_demo/v4l2_capture.c)
target_link_libraries(v4l2_capture PUBLIC media_base)

add_library(rga_processor STATIC src/min_demo/rga_processor.c)
target_link_libraries(rga_processor PUBLIC media_base)
if(USE_RGA)
  target_compile_definitions(rga_processor PRIVATE HAVE_RGA)
  target_link_libraries(rga_processor PUBLIC ${RGA_LIB})
endif()

if(JPEG_FOUND)
  add_library(media_jpeg STATIC
    src/min_demo/mjpeg_decoder.c
    src/min_demo/preview_image.c)
  target_link_libraries(media_jpeg PUBLIC media_base JPEG::JPEG)
endif()

if(MPP_FOUND)
  add_library(mpp_encoder STATIC
    src/min_demo/mpp_encoder.c
    src/min_demo/mpp_frame_memory.c)
  target_include_directories(mpp_encoder PUBLIC "${MPP_INCLUDE}")
  target_link_libraries(mpp_encoder PUBLIC v4l2_capture)
endif()

# ---------- 媒体节点 ----------

add_library(node_common STATIC
  src/nodes/ProcessNode.cpp
  src/nodes/RuntimeStatus.cpp)

add_library(output STATIC
  src/nodes/AudioCaptureNode.cpp
  src/nodes/AudioClock.cpp
  src/nodes/DiskSyncer.cpp
  src/nodes/FfmpegMuxer.cpp
  src/nodes/PacketWriter.cpp
  src/nodes/PrerollBuffer.cpp
  src/nodes/RecordOutput.cpp
  src/nodes/RtspOutput.cpp
  src/nodes/TsWriter.cpp)
target_link_libraries(output PUBLIC node_common media_base Threads::Threads)

add_library(storage STATIC src/nodes/StorageCleaner.cpp)
target_link_libraries(storage PUBLIC Threads::Threads)

add_library(frame_worker STATIC
  src/nodes/FramePool.cpp
  src/nodes/FrameWorker.cpp)
target_link_libraries(frame_worker PUBLIC Threads::Threads)

set(AI_SOURCES
  src/nodes/AiInferNode.cpp
  src/nodes/AiResultSink.cpp
  src/nodes/Letterbox.cpp
  src/nodes/PlateCropper.cpp
  src/nodes/PlateDecoder.cpp
  src/nodes/RknnModel.cpp
  src/nodes/YoloDecoder.cpp)
# 识别结果的后续处理，与 NPU 无关
add_library(plate_events STATIC
  src/nodes/PlateMonitor.cpp
  src/nodes/PlateVoter.cpp
  src/nodes/PlateWatchlist.cpp)
target_link_libraries(plate_events PUBLIC node_common media_base)

add_library(ai STATIC ${AI_SOURCES})
target_link_libraries(ai PUBLIC node_common media_base)
if(USE_RKNN_DETECTOR)
  target_compile_definitions(ai PRIVATE HAVE_RKNN_DETECTOR RECORD_APP_DETECTOR_MODEL_PATH="${DETECTOR_MODEL}")
  target_include_directories(ai SYSTEM PRIVATE "${RKNN_ROOT}/include")
  target_link_libraries(ai PUBLIC "${RKNN_RT_LIB}")
endif()

if(JPEG_FOUND)
  add_library(preview STATIC
    src/nodes/MjpegServer.cpp
    src/nodes/PreviewNode.cpp)
  target_link_libraries(preview PUBLIC media_jpeg Threads::Threads)

  # 录像主流程。摄像头、编码器和 AI 由使用它的程序选择真实的或测试用的
  add_library(pipeline STATIC
    src/nodes/AiRateController.cpp
    src/nodes/RecordAppPipeline.cpp
    src/nodes/StageProfiler.cpp
    src/nodes/VideoEncoderNode.cpp
    src/nodes/VideoPreprocessNode.cpp
    src/nodes/VideoSourceNode.cpp)
  target_link_libraries(pipeline PUBLIC demo_config frame_worker output plate_events preview rga_processor storage)
endif()

# ---------- 程序 ----------

# 程序直接放在编译目录下，脚本按 build/record_app 这样的路径使用
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

if(MPP_FOUND AND JPEG_FOUND)
  add_executable(record_app src/app/record_app_main.cpp)
  target_link_libraries(record_app PRIVATE pipeline ai mpp_encoder v4l2_capture "${MPP_LIB}")
else()
  skip("需要 MPP（运行 scripts/build_mpp.sh 后重新配置）和 libjpeg 开发包" record_app)
endif()

if(USE_RKNN_DETECTOR)
  add_executable(ai_offline_detect tools/ai_offline_detect.cpp)
  target_link_libraries(ai_offline_detect PRIVATE ai)
endif()

add_library(record_panel STATIC src/nodes/RecordPanel.cpp)
target_link_libraries(record_panel PUBLIC node_common)
add_executable(record_panel_app src/app/record_panel_main.cpp)
target_link_libraries(record_panel_app PRIVATE record_panel)

add_executable(fake_producer src/min_demo/fake_producer.c)
target_link_libraries(fake_producer PRIVATE v4l2_capture)

if(Qt5_FOUND)
  add_library(frontend STATIC
    src/frontend/AiSummary.cpp
    src/frontend/AppStatus.cpp
    src/frontend/MainWindow.cpp
    src/frontend/MjpegClient.cpp
    src/frontend/RecordProfiles.cpp
    src/frontend/RecorderController.cpp
    src/frontend/ScriptRunner.cpp)
  set_target_properties(frontend PROPERTIES AUTOMOC ON)
  target_link_libraries(frontend PUBLIC Qt5::Widgets Qt5::Network)
  add_executable(qt_frontend src/app/qt_frontend_main.cpp)
  target_link_libraries(qt_frontend PRIVATE frontend)
else()
  skip("需要 Qt5 Widgets 和 Network" qt_frontend)
endif()

if(BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
