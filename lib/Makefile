# -*- Mode: makefile-gmake -*-

.PHONY: clean all debug release coverage

#
# Pull in mms-lib configuration
#

include Config.mak

#
# Required packages
#

PKGS = $(GMIME_PKG) $(LIBSOUP_PKG) $(RESOLVER_PKG) $(RESIZE_PKG) libglibutil libwspcodec glib-2.0 gio-unix-2.0

#
# Default target
#

all: debug release

#
# Sources
#

SRC = \
  mms_addr.c \
  mms_attachment.c \
  mms_attachment_image.c \
  mms_attachment_jpeg.c \
  mms_attachment_text.c \
  mms_codec.c \
  mms_connection.c \
  mms_connman.c \
  mms_dispatcher.c \
  mms_error.c \
  mms_file_util.c \
  mms_handler.c \
  mms_lib_util.c \
  mms_message.c \
  mms_mtu.c \
  mms_null_output_stream.c \
  mms_route.c \
  mms_settings.c \
  mms_task_ack.c \
  mms_task.c \
  mms_task_decode.c \
  mms_task_encode.c \
  mms_task_http.c \
  mms_task_notification.c \
  mms_task_notifyresp.c \
  mms_task_publish.c \
  mms_task_read.c \
  mms_task_retrieve.c \
  mms_task_send.c \
  mms_transfer_list.c \
  mms_util.c


ifneq ($(RESOLVER_PKG),)
SRC += \
  mms_resolver.c
endif

ifeq ($(MMS_RESIZE),Qt)
SRC_CPP += mms_attachment_qt.cpp
ifeq ($(shell $(CROSS_COMPILE)gcc -std=c++11 -dM -E - < /dev/null > /dev/null 2>&1; echo $$?),0)
RESIZE_CPPFLAGS += -std=c++11
endif
endif

#
# Directories
#

SRC_DIR = src
INCLUDE_DIR = include
BUILD_DIR = build
DEBUG_BUILD_DIR = $(BUILD_DIR)/debug
RELEASE_BUILD_DIR = $(BUILD_DIR)/release
COVERAGE_BUILD_DIR = $(BUILD_DIR)/coverage

#
# Tools and flags
#

CC = $(CROSS_COMPILE)gcc
LD = $(CC)
ARFLAGS = rc
WARNINGS = -Wall
INCLUDES = -I$(SRC_DIR) -I$(INCLUDE_DIR)
DEFINES += $(RESIZE_DEFINES)
BASE_FLAGS = -fPIC -g
FULL_CFLAGS = $(BASE_FLAGS) $(CFLAGS) $(DEFINES) $(WARNINGS) $(INCLUDES) \
  -MMD -MP $(shell pkg-config --cflags $(PKGS))

DEBUG_CFLAGS = $(FULL_CFLAGS) -DDEBUG
RELEASE_CFLAGS = $(FULL_CFLAGS) -O2
COVERAGE_CFLAGS = $(FULL_CFLAGS) --coverage

#
# Files
#

DEBUG_OBJS = \
  $(SRC:%.c=$(DEBUG_BUILD_DIR)/%.o) \
  $(SRC_CPP:%.cpp=$(DEBUG_BUILD_DIR)/%.o)
RELEASE_OBJS = \
  $(SRC:%.c=$(RELEASE_BUILD_DIR)/%.o) \
  $(SRC_CPP:%.cpp=$(RELEASE_BUILD_DIR)/%.o)
COVERAGE_OBJS = \
  $(SRC:%.c=$(COVERAGE_BUILD_DIR)/%.o) \
  $(SRC_CPP:%.cpp=$(COVERAGE_BUILD_DIR)/%.o)

LIB = libmms.a
DEBUG_LIB = $(DEBUG_BUILD_DIR)/$(LIB)
RELEASE_LIB = $(RELEASE_BUILD_DIR)/$(LIB)
COVERAGE_LIB = $(COVERAGE_BUILD_DIR)/$(LIB)

#
# Dependencies
#

DEPS = $(DEBUG_OBJS:%.o=%.d) $(RELEASE_OBJS:%.o=%.d) $(COVERAGE_OBJS:%.o=%.d)
ifneq ($(MAKECMDGOALS),clean)
ifneq ($(strip $(DEPS)),)
-include $(DEPS)
endif
endif

$(DEBUG_OBJS): | $(DEBUG_BUILD_DIR)
$(RELEASE_OBJS): | $(RELEASE_BUILD_DIR)
$(COVERAGE_OBJS): | $(COVERAGE_BUILD_DIR)

#
# Rules
#

debug: $(DEBUG_LIB)

release: $(RELEASE_LIB)

coverage: $(COVERAGE_LIB)

clean:
	rm -fr $(BUILD_DIR) *~ $(SRC_DIR)/*~ $(INCLUDE_DIR)/*~

$(DEBUG_BUILD_DIR) $(RELEASE_BUILD_DIR) $(COVERAGE_BUILD_DIR):
	mkdir -p $@

$(DEBUG_LIB): $(DEBUG_OBJS)
	$(AR) $(ARFLAGS) $@ $^

$(RELEASE_LIB): $(RELEASE_OBJS)
	$(AR) $(ARFLAGS) $@ $^

$(COVERAGE_LIB): $(COVERAGE_OBJS)
	$(AR) $(ARFLAGS) $@ $^

$(DEBUG_BUILD_DIR)/%.o : $(SRC_DIR)/%.c
	$(CC) -c $(DEBUG_CFLAGS) -MT"$@" -MF"$(@:%.o=%.d)" $< -o $@

$(RELEASE_BUILD_DIR)/%.o : $(SRC_DIR)/%.c
	$(CC) -c $(RELEASE_CFLAGS) -MT"$@" -MF"$(@:%.o=%.d)" $< -o $@

$(COVERAGE_BUILD_DIR)/%.o : $(SRC_DIR)/%.c
	$(CC) -c $(COVERAGE_CFLAGS) -MT"$@" -MF"$(@:%.o=%.d)" $< -o $@

$(DEBUG_BUILD_DIR)/%.o : $(SRC_DIR)/%.cpp
	$(CC) -c $(DEBUG_CFLAGS) -MT"$@" -MF"$(@:%.o=%.d)" $< -o $@

$(RELEASE_BUILD_DIR)/%.o : $(SRC_DIR)/%.cpp
	$(CC) -c $(RELEASE_CFLAGS) -MT"$@" -MF"$(@:%.o=%.d)" $< -o $@

$(COVERAGE_BUILD_DIR)/%.o : $(SRC_DIR)/%.cpp
	$(CC) -c $(COVERAGE_CFLAGS) -MT"$@" -MF"$(@:%.o=%.d)" $< -o $@
