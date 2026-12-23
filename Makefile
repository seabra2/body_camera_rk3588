CC ?= gcc
CXX ?= g++

CFLAGS ?= -O2 -g
CFLAGS += -Wall -Wextra -Werror -Iinclude
CXXFLAGS ?= -O2 -g
CXXFLAGS += -Wall -Wextra -Werror -std=c++17 -Iinclude
LDFLAGS ?=
LDLIBS_COMMON :=
LDLIBS_PREVIEW := -ljpeg -lpthread
USE_RGA ?= 0
USE_RKNN_DETECTOR ?= 0
RKNN_ROOT ?= third_party/rknn_detector
# 默认用仓库自带的运行库，可以改成板子系统里的，例如 /usr/lib/librknnrt.so
RKNN_RT_LIB ?= $(abspath $(RKNN_ROOT))/lib/rknn/librknnrt.so
# Qt 头文件按系统头文件处理：Qt 5.12 的头文件在 gcc 9 下有告警，会被 -Werror 当成错误
QT_CFLAGS := $(patsubst -I%,-isystem %,$(shell pkg-config --cflags Qt5Widgets Qt5Network 2>/dev/null))
QT_LIBS := $(shell pkg-config --libs Qt5Widgets Qt5Network 2>/dev/null)
QT_MOC := $(shell pkg-config --variable=host_bins Qt5Core 2>/dev/null)/moc

ifeq ($(USE_RGA),1)
RGA_CFLAGS := $(shell pkg-config --cflags librga 2>/dev/null)
RGA_LIBS := $(shell pkg-config --libs librga 2>/dev/null)
ifeq ($(strip $(RGA_LIBS)),)
RGA_LIB_PATH := $(firstword $(wildcard /usr/lib/aarch64-linux-gnu/librga.so /usr/lib/librga.so /usr/local/lib/librga.so))
ifeq ($(strip $(RGA_LIB_PATH)),)
$(error USE_RGA=1 but librga was not found; install librga or disable USE_RGA)
endif
RGA_LIBS := -lrga
endif
CFLAGS += $(RGA_CFLAGS) -DHAVE_RGA
LDLIBS_RGA := $(RGA_LIBS)
endif

ifeq ($(USE_RKNN_DETECTOR),1)
DETECTOR_MODEL_PATH := $(abspath $(RKNN_ROOT))/model/RK3588/yolov5s-640-640.rknn
ifeq ($(wildcard $(RKNN_RT_LIB)),)
$(error USE_RKNN_DETECTOR=1 but $(RKNN_RT_LIB) was not found)
endif
ifeq ($(wildcard $(DETECTOR_MODEL_PATH)),)
$(error USE_RKNN_DETECTOR=1 but $(DETECTOR_MODEL_PATH) was not found)
endif
CXXFLAGS += -DHAVE_RKNN_DETECTOR -DRECORD_APP_DETECTOR_MODEL_PATH=\"$(DETECTOR_MODEL_PATH)\" -isystem $(RKNN_ROOT)/include
LDLIBS_DETECTOR := $(RKNN_RT_LIB)
LDFLAGS += -Wl,-rpath,$(dir $(abspath $(RKNN_RT_LIB)))
endif

BUILD_DIR := build
OBJ_DIR := $(BUILD_DIR)/obj
BIN_DIR := $(BUILD_DIR)
VENDORED_MPP_DIR := $(BUILD_DIR)/mpp-vendored/mpp
VENDORED_MPP_LIB := $(firstword $(wildcard $(VENDORED_MPP_DIR)/librockchip_mpp.so $(VENDORED_MPP_DIR)/librockchip_mpp.so.*))

ifeq ($(strip $(VENDORED_MPP_LIB)),)
LDLIBS_MPP := -lrockchip_mpp
else
CFLAGS += -I$(BUILD_DIR)/mpp-vendored/include
LDFLAGS += -Wl,-rpath,$(abspath $(VENDORED_MPP_DIR))
LDLIBS_MPP := $(abspath $(VENDORED_MPP_LIB))
endif

COMMON_SRCS := src/utils.c
NODE_PIPELINE_C_SRCS := \
	src/min_demo/demo_pipeline.c \
	src/min_demo/mjpeg_decoder.c \
	src/min_demo/mpp_encoder.c \
	src/min_demo/nv12_transform.c \
	src/min_demo/osd_overlay.c \
	src/min_demo/pixel_convert.c \
	src/min_demo/preview_image.c \
	src/min_demo/rga_processor.c \
	src/min_demo/v4l2_capture.c \
	$(COMMON_SRCS)
OUTPUT_CPP_SRCS := \
	src/nodes/AudioCaptureNode.cpp \
	src/nodes/DiskSyncer.cpp \
	src/nodes/FfmpegMuxer.cpp \
	src/nodes/PacketWriter.cpp \
	src/nodes/AudioClock.cpp \
	src/nodes/PrerollBuffer.cpp \
	src/nodes/ProcessNode.cpp \
	src/nodes/RecordOutput.cpp \
	src/nodes/RtspOutput.cpp \
	src/nodes/TsWriter.cpp
PREVIEW_CPP_SRCS := \
	src/nodes/MjpegServer.cpp \
	src/nodes/PreviewNode.cpp
AI_CPP_SRCS := \
	src/nodes/AiInferNode.cpp \
	src/nodes/AiResultSink.cpp \
	src/nodes/Letterbox.cpp \
	src/nodes/RknnModel.cpp \
	src/nodes/YoloDecoder.cpp
RECORD_APP_CPP_SRCS := \
	$(AI_CPP_SRCS) \
	src/nodes/FramePool.cpp \
	src/nodes/FrameWorker.cpp \
	$(OUTPUT_CPP_SRCS) \
	$(PREVIEW_CPP_SRCS) \
	src/nodes/RecordAppPipeline.cpp \
	src/nodes/RuntimeStatus.cpp \
	src/nodes/StageProfiler.cpp \
	src/nodes/StorageCleaner.cpp \
	src/nodes/VideoEncoderNode.cpp \
	src/nodes/VideoPreprocessNode.cpp \
	src/nodes/VideoSourceNode.cpp \
	src/app/record_app_main.cpp
AI_OFFLINE_DETECT_SRCS := \
	tools/ai_offline_detect.cpp \
	src/nodes/RuntimeStatus.cpp \
	$(AI_CPP_SRCS)
RECORD_PANEL_CPP_SRCS := \
	src/nodes/ProcessNode.cpp \
	src/nodes/RecordPanel.cpp
RECORD_PANEL_APP_SRCS := \
	$(RECORD_PANEL_CPP_SRCS) \
	src/app/record_panel_main.cpp
FAKE_PRODUCER_SRCS := \
	src/min_demo/fake_producer.c \
	src/min_demo/v4l2_capture.c \
	$(COMMON_SRCS)
TEST_CONFIG_SRCS := \
	tests/test_config.c \
	src/min_demo/demo_pipeline.c \
	src/min_demo/v4l2_capture.c \
	$(COMMON_SRCS)
# 用 tests/fake_rga.c 代替真实的 RGA 库，头文件用 third_party 中自带的
TEST_PREPROCESS_SRCS := \
	tests/test_preprocess.cpp \
	src/nodes/VideoPreprocessNode.cpp
TEST_PREPROCESS_C_SRCS := \
	src/min_demo/nv12_transform.c \
	src/min_demo/osd_overlay.c \
	src/min_demo/pixel_convert.c
TEST_PREPROCESS_RGA_SRCS := \
	tests/fake_rga.c \
	src/min_demo/rga_processor.c
TEST_V4L2_CAPTURE_SRCS := \
	tests/test_v4l2_capture.cpp \
	src/nodes/VideoSourceNode.cpp
# 把系统调用替换成测试里的假摄像头驱动，不需要真实设备
TEST_V4L2_CAPTURE_WRAPS := open close ioctl poll __poll_chk mmap munmap
TEST_RECORD_OUTPUT_SRCS := \
	tests/test_record_output.cpp \
	$(OUTPUT_CPP_SRCS)
TEST_STORAGE_CLEANER_SRCS := \
	tests/test_storage_cleaner.cpp \
	src/nodes/StorageCleaner.cpp
# 需要真实的 ffmpeg，带 libx264 和 libx265
TEST_SEGMENT_RECORDING_SRCS := \
	tests/test_segment_recording.cpp \
	$(OUTPUT_CPP_SRCS)
TEST_FRAME_WORKER_SRCS := \
	tests/test_frame_worker.cpp \
	src/nodes/FramePool.cpp \
	src/nodes/FrameWorker.cpp
TEST_RECORD_PANEL_SRCS := \
	tests/test_record_panel.cpp \
	$(RECORD_PANEL_CPP_SRCS)
TEST_PREVIEW_SRCS := \
	tests/test_preview.cpp \
	$(PREVIEW_CPP_SRCS)
# 用 tests/fake_mpp.c 代替真实的 MPP 库；仍需要 MPP 头文件，先运行 scripts/build_mpp.sh
TEST_MPP_ENCODER_SRCS := \
	tests/test_mpp_encoder.c \
	tests/fake_mpp.c \
	src/min_demo/mpp_encoder.c \
	src/min_demo/v4l2_capture.c
# 需要真实的 ffmpeg，带 libx264 和 libx265
TEST_TS_WRITER_SRCS := \
	tests/test_ts_writer.cpp \
	src/nodes/TsWriter.cpp
# 整个录像流程，只把摄像头、编码器和 NPU 换成假实现；需要真实的 ffmpeg，带 libx264
TEST_RECORD_PIPELINE_SRCS := \
	tests/test_record_pipeline.cpp \
	tests/fake_rknn.cpp \
	$(filter-out src/app/%,$(RECORD_APP_CPP_SRCS))
TEST_RECORD_PIPELINE_C_SRCS := $(filter-out src/min_demo/v4l2_capture.c src/min_demo/mpp_encoder.c,$(NODE_PIPELINE_C_SRCS))
# 用 tests/fake_rknn.cpp 代替真实的 RKNN 运行库，头文件用 third_party 中自带的
TEST_AI_SRCS := \
	tests/test_ai.cpp \
	tests/fake_rknn.cpp \
	src/nodes/RuntimeStatus.cpp \
	$(AI_CPP_SRCS)
FRONTEND_SRCS := \
	src/frontend/AiSummary.cpp \
	src/frontend/AppStatus.cpp \
	src/frontend/MainWindow.cpp \
	src/frontend/MjpegClient.cpp \
	src/frontend/RecordProfiles.cpp \
	src/frontend/RecorderController.cpp \
	src/frontend/ScriptRunner.cpp
# 含有 Q_OBJECT 的头文件，由 Qt 的 moc 工具生成信号代码
FRONTEND_MOC_HEADERS := \
	src/frontend/MjpegClient.hpp \
	src/frontend/RecorderController.hpp

NODE_PIPELINE_C_OBJS := $(patsubst %.c,$(OBJ_DIR)/%.o,$(NODE_PIPELINE_C_SRCS))
RECORD_APP_CPP_OBJS := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(RECORD_APP_CPP_SRCS))
AI_OFFLINE_DETECT_OBJS := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(AI_OFFLINE_DETECT_SRCS)) $(OBJ_DIR)/src/min_demo/nv12_transform.o $(OBJ_DIR)/src/utils.o
RECORD_APP_OBJS := $(NODE_PIPELINE_C_OBJS) $(RECORD_APP_CPP_OBJS)
RECORD_PANEL_APP_OBJS := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(RECORD_PANEL_APP_SRCS))
FAKE_PRODUCER_OBJS := $(patsubst %.c,$(OBJ_DIR)/%.o,$(FAKE_PRODUCER_SRCS))
TEST_CONFIG_OBJS := $(patsubst %.c,$(OBJ_DIR)/%.o,$(TEST_CONFIG_SRCS))
TEST_PREPROCESS_OBJS := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(TEST_PREPROCESS_SRCS)) $(patsubst %.c,$(OBJ_DIR)/%.o,$(TEST_PREPROCESS_C_SRCS)) $(patsubst %.c,$(OBJ_DIR)/fake_rga/%.o,$(TEST_PREPROCESS_RGA_SRCS))
TEST_V4L2_CAPTURE_OBJS := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(TEST_V4L2_CAPTURE_SRCS)) $(OBJ_DIR)/src/min_demo/v4l2_capture.o $(OBJ_DIR)/src/min_demo/mjpeg_decoder.o
TEST_RECORD_OUTPUT_OBJS := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(TEST_RECORD_OUTPUT_SRCS)) $(OBJ_DIR)/src/utils.o
TEST_STORAGE_CLEANER_OBJS := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(TEST_STORAGE_CLEANER_SRCS))
TEST_SEGMENT_RECORDING_OBJS := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(TEST_SEGMENT_RECORDING_SRCS)) $(OBJ_DIR)/src/utils.o
TEST_TS_WRITER_OBJS := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(TEST_TS_WRITER_SRCS))
TEST_RECORD_PIPELINE_OBJS := $(patsubst %.cpp,$(OBJ_DIR)/fake_rknn/%.o,$(TEST_RECORD_PIPELINE_SRCS)) $(patsubst %.c,$(OBJ_DIR)/%.o,$(TEST_RECORD_PIPELINE_C_SRCS))
TEST_FRAME_WORKER_OBJS := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(TEST_FRAME_WORKER_SRCS))
TEST_RECORD_PANEL_OBJS := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(TEST_RECORD_PANEL_SRCS))
TEST_PREVIEW_OBJS := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(TEST_PREVIEW_SRCS)) $(OBJ_DIR)/src/min_demo/preview_image.o $(OBJ_DIR)/src/min_demo/osd_overlay.o
TEST_MPP_ENCODER_OBJS := $(patsubst %.c,$(OBJ_DIR)/%.o,$(TEST_MPP_ENCODER_SRCS))
TEST_AI_OBJS := $(patsubst %.cpp,$(OBJ_DIR)/fake_rknn/%.o,$(TEST_AI_SRCS)) $(OBJ_DIR)/src/min_demo/nv12_transform.o $(OBJ_DIR)/src/utils.o
FRONTEND_OBJS := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(FRONTEND_SRCS)) $(patsubst %.hpp,$(OBJ_DIR)/%.moc.o,$(FRONTEND_MOC_HEADERS))
QT_FRONTEND_OBJS := $(OBJ_DIR)/src/app/qt_frontend_main.o $(FRONTEND_OBJS)
TEST_FRONTEND_OBJS := $(OBJ_DIR)/tests/test_frontend.o $(FRONTEND_OBJS)
DEPS := $(RECORD_APP_OBJS:.o=.d) $(AI_OFFLINE_DETECT_OBJS:.o=.d) $(RECORD_PANEL_APP_OBJS:.o=.d) $(FAKE_PRODUCER_OBJS:.o=.d) $(TEST_CONFIG_OBJS:.o=.d) $(TEST_PREPROCESS_OBJS:.o=.d) $(TEST_V4L2_CAPTURE_OBJS:.o=.d) $(TEST_RECORD_OUTPUT_OBJS:.o=.d) $(TEST_MPP_ENCODER_OBJS:.o=.d) $(TEST_SEGMENT_RECORDING_OBJS:.o=.d) $(TEST_STORAGE_CLEANER_OBJS:.o=.d) $(TEST_RECORD_PIPELINE_OBJS:.o=.d) $(TEST_TS_WRITER_OBJS:.o=.d) $(TEST_FRAME_WORKER_OBJS:.o=.d) $(TEST_RECORD_PANEL_OBJS:.o=.d) $(TEST_PREVIEW_OBJS:.o=.d) $(TEST_AI_OBJS:.o=.d) $(QT_FRONTEND_OBJS:.o=.d) $(TEST_FRONTEND_OBJS:.o=.d)

.PHONY: all record_app ai_offline_detect qt_frontend record_panel_app fake_producer test_config test_v4l2_capture test_preprocess test_record_output test_segment_recording test_storage_cleaner test_ts_writer test_record_pipeline test_mpp_encoder test_frame_worker test_preview test_ai test_record_panel test_frontend test_scripts clean

all: fake_producer record_app

record_app: $(BIN_DIR)/record_app

ai_offline_detect: $(BIN_DIR)/ai_offline_detect

qt_frontend: $(BIN_DIR)/qt_frontend

record_panel_app: $(BIN_DIR)/record_panel_app

fake_producer: $(BIN_DIR)/fake_producer

# 以下各项编译后直接运行
test_config test_v4l2_capture test_preprocess test_record_output test_segment_recording test_storage_cleaner test_ts_writer test_record_pipeline test_mpp_encoder test_frame_worker test_preview test_ai test_record_panel: %: $(BIN_DIR)/%
	./$<

test_scripts:
	bash tests/test_scripts.sh

# 不需要显示器
test_frontend: $(BIN_DIR)/test_frontend
	QT_QPA_PLATFORM=offscreen ./$<

$(BIN_DIR)/record_app: $(RECORD_APP_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS) $(LDLIBS_COMMON) $(LDLIBS_MPP) $(LDLIBS_PREVIEW) $(LDLIBS_RGA) $(LDLIBS_DETECTOR)

ifeq ($(USE_RKNN_DETECTOR),1)
$(BIN_DIR)/ai_offline_detect: $(AI_OFFLINE_DETECT_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS) $(LDLIBS_COMMON) $(LDLIBS_DETECTOR)
else
$(BIN_DIR)/ai_offline_detect:
	$(error ai_offline_detect requires USE_RKNN_DETECTOR=1)
endif

$(QT_FRONTEND_OBJS) $(TEST_FRONTEND_OBJS): CXXFLAGS += -fPIC $(QT_CFLAGS)

$(BIN_DIR)/qt_frontend: $(QT_FRONTEND_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(QT_LIBS)

$(BIN_DIR)/test_frontend: $(TEST_FRONTEND_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(QT_LIBS)

$(OBJ_DIR)/%.moc.cpp: %.hpp
	@mkdir -p $(dir $@)
	$(QT_MOC) $< -o $@

$(OBJ_DIR)/%.moc.o: $(OBJ_DIR)/%.moc.cpp
	$(CXX) $(CXXFLAGS) -MMD -MP -c $< -o $@

$(BIN_DIR)/record_panel_app: $(RECORD_PANEL_APP_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@

$(BIN_DIR)/fake_producer: $(FAKE_PRODUCER_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS) $(LDLIBS_COMMON)

$(BIN_DIR)/test_config: $(TEST_CONFIG_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

$(BIN_DIR)/test_preprocess: $(TEST_PREPROCESS_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS) -Wl,--wrap=access

$(BIN_DIR)/test_v4l2_capture: $(TEST_V4L2_CAPTURE_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS) $(foreach f,$(TEST_V4L2_CAPTURE_WRAPS),-Wl,--wrap=$(f)) -ljpeg

$(BIN_DIR)/test_record_output: $(TEST_RECORD_OUTPUT_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS) -lpthread

$(BIN_DIR)/test_storage_cleaner: $(TEST_STORAGE_CLEANER_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ -lpthread

$(BIN_DIR)/test_segment_recording: $(TEST_SEGMENT_RECORDING_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS) -lpthread

$(BIN_DIR)/test_ts_writer: $(TEST_TS_WRITER_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@

$(BIN_DIR)/test_record_pipeline: $(TEST_RECORD_PIPELINE_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS) $(LDLIBS_PREVIEW) $(LDLIBS_RGA)

$(BIN_DIR)/test_frame_worker: $(TEST_FRAME_WORKER_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS) -lpthread

$(BIN_DIR)/test_record_panel: $(TEST_RECORD_PANEL_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@

$(BIN_DIR)/test_preview: $(TEST_PREVIEW_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS) $(LDLIBS_PREVIEW)

$(BIN_DIR)/test_ai: $(TEST_AI_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

$(BIN_DIR)/test_mpp_encoder: $(TEST_MPP_ENCODER_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

$(OBJ_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

$(OBJ_DIR)/fake_rga/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -DHAVE_RGA -isystem tests/fake_rga -MMD -MP -c $< -o $@

$(OBJ_DIR)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -MMD -MP -c $< -o $@

$(OBJ_DIR)/fake_rknn/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -DHAVE_RKNN_DETECTOR -isystem $(RKNN_ROOT)/include -MMD -MP -c $< -o $@

clean:
	rm -rf $(BUILD_DIR)

-include $(DEPS)
