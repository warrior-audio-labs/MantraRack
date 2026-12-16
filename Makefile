# The SDK path must contain no spaces for Make's include lines. This
# machine keeps the identical Rack SDK 2.6.6 at $(HOME)/Rack-SDK, and
# RACK_DIR is normally set in the environment. A reference copy of the
# same SDK also lives in ../research for reading, but its path under
# "open code projects" contains spaces and cannot be used as RACK_DIR.
RACK_DIR ?= $(HOME)/Rack-SDK

SOURCES += src/plugin.cpp src/MantraRack.cpp src/MantraSocket.cpp src/RackNames.cpp
DISTRIBUTABLES += res LICENSE.txt

FLAGS += -Wall -Wextra -Wno-unused-parameter


include $(RACK_DIR)/plugin.mk

# Winsock2 (after the SDK include, where ARCH_WIN is defined)
ifdef ARCH_WIN
LDFLAGS += -lws2_32
endif
