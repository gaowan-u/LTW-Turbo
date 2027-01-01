LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)
LOCAL_MODULE := npuprobe
LOCAL_SRC_FILES := npu_probe.c
LOCAL_CFLAGS := -O2 -Wall -Wextra
LOCAL_LDLIBS := -ldl -llog
include $(BUILD_SHARED_LIBRARY)
