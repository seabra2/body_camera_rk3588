# 单元测试，用法见 README“测试”。编译后在编译目录中用 ctest 运行。

# 测试按相对路径读取仓库中的文件，所以在仓库根目录中运行
function(register_test name)
  add_test(NAME ${name} COMMAND ${ARGN} WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
  set_tests_properties(${name} PROPERTIES TIMEOUT 300)
endfunction()

# add_unit_test(名称 源文件... LINK 库...)
function(add_unit_test name)
  cmake_parse_arguments(TEST "" "" "LINK" ${ARGN})
  add_executable(${name} ${TEST_UNPARSED_ARGUMENTS})
  target_link_libraries(${name} PRIVATE ${TEST_LINK})
  register_test(${name} ${name})
endfunction()

add_unit_test(test_config test_config.c LINK demo_config v4l2_capture)
add_unit_test(test_frame_worker test_frame_worker.cpp LINK frame_worker)
add_unit_test(test_record_output test_record_output.cpp LINK output)
add_unit_test(test_ai_rate test_ai_rate.cpp ${CMAKE_SOURCE_DIR}/src/nodes/AiRateController.cpp)
add_unit_test(test_storage_cleaner test_storage_cleaner.cpp LINK storage)
add_unit_test(test_record_panel test_record_panel.cpp LINK record_panel)
# 以下两项需要真实的 ffmpeg，带 libx264 和 libx265
add_unit_test(test_segment_recording test_segment_recording.cpp LINK output)
add_unit_test(test_ts_writer test_ts_writer.cpp LINK output)

# 用 fake_rga.c 代替真实的 RGA 库，头文件用 third_party 中自带的
add_unit_test(test_preprocess
  test_preprocess.cpp fake_rga.c
  ${CMAKE_SOURCE_DIR}/src/nodes/VideoPreprocessNode.cpp
  ${CMAKE_SOURCE_DIR}/src/min_demo/rga_processor.c
  LINK media_base)
set_source_files_properties(fake_rga.c ${CMAKE_SOURCE_DIR}/src/min_demo/rga_processor.c
  PROPERTIES COMPILE_DEFINITIONS HAVE_RGA)
target_include_directories(test_preprocess SYSTEM PRIVATE fake_rga)
target_link_options(test_preprocess PRIVATE -Wl,--wrap=access)

# 用 fake_rknn.cpp 代替真实的 RKNN 运行库，头文件用 third_party 中自带的
list(TRANSFORM AI_SOURCES PREPEND "${CMAKE_SOURCE_DIR}/")
add_library(ai_fake STATIC ${AI_SOURCES} fake_rknn.cpp)
target_compile_definitions(ai_fake PRIVATE HAVE_RKNN_DETECTOR)
target_include_directories(ai_fake SYSTEM PRIVATE "${CMAKE_SOURCE_DIR}/third_party/rknn_detector/include")
target_link_libraries(ai_fake PUBLIC node_common media_base)
add_unit_test(test_ai test_ai.cpp LINK ai_fake)
add_unit_test(test_plate test_plate.cpp LINK ai_fake)
add_unit_test(test_plate_events test_plate_events.cpp LINK plate_events)

if(JPEG_FOUND)
  add_unit_test(test_preview test_preview.cpp LINK preview)
  # 把系统调用替换成测试里的假摄像头驱动，不需要真实设备
  add_unit_test(test_v4l2_capture test_v4l2_capture.cpp LINK pipeline v4l2_capture media_jpeg)
  foreach(call open close ioctl poll __poll_chk mmap munmap)
    target_link_options(test_v4l2_capture PRIVATE -Wl,--wrap=${call})
  endforeach()
  # 整个录像流程，只把摄像头、编码器和 NPU 换成假实现；需要真实的 ffmpeg，带 libx264
  add_unit_test(test_record_pipeline test_record_pipeline.cpp LINK pipeline ai_fake)
else()
  skip("需要 libjpeg 开发包" test_preview test_v4l2_capture test_record_pipeline)
endif()

# 用 fake_mpp.c 代替真实的 MPP 库，仍需要 MPP 头文件
if(MPP_FOUND)
  add_unit_test(test_mpp_encoder test_mpp_encoder.c fake_mpp.c LINK mpp_encoder)
else()
  skip("需要 MPP 头文件，先运行 scripts/build_mpp.sh" test_mpp_encoder)
endif()

if(Qt5_FOUND)
  add_unit_test(test_frontend test_frontend.cpp LINK frontend)
  set_tests_properties(test_frontend PROPERTIES ENVIRONMENT QT_QPA_PLATFORM=offscreen)  # 不需要显示器
endif()

if(NOT CMAKE_CROSSCOMPILING)
  register_test(test_scripts bash tests/test_scripts.sh)
  register_test(test_plate_upload python3 tests/test_plate_upload.py)
endif()
