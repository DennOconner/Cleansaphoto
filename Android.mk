LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)
LOCAL_MODULE     := SAPhotoClean
LOCAL_SRC_FILES  := main.cpp
LOCAL_C_INCLUDES := $(LOCAL_PATH)
LOCAL_CPPFLAGS   += -O2 -std=c++17 -DAML64 -DNDEBUG
LOCAL_CFLAGS     += -O2 -DNDEBUG
LOCAL_LDLIBS     += -llog -lGLESv2 -ldl
LOCAL_LDFLAGS    += -Wl,-z,max-page-size=16384
include $(BUILD_SHARED_LIBRARY)
