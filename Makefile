# If RACK_DIR is not defined when calling the Makefile, default to ../Rack-SDK
RACK_DIR ?= ../Rack-SDK

# FLAGS will be passed to both the C and C++ compiler
FLAGS +=
CFLAGS +=
CXXFLAGS +=

# Careful about linking to shared libraries, since you can't assume much about the user's environment and library search path.
# Static libraries are fine, but they should be added to this plugin's build system.
LDFLAGS +=

# Add .cpp files to the build
SOURCES += $(wildcard src/*.cpp)

# Add files to the ZIP package when running `make dist`
# The compiled plugin and "plugin.json" are automatically added.
DISTRIBUTABLES += res
DISTRIBUTABLES += $(wildcard LICENSE*)
DISTRIBUTABLES += README.md MANUAL.md PROTOCOL.md

# Include the Rack plugin Makefile framework
include $(RACK_DIR)/plugin.mk

# Standalone host unit tests (no Rack GUI required)
TEST_SOURCES := tests/test_main.cpp src/ModuleProfile.cpp src/McuProtocol.cpp
TEST_BIN := build/test_runner

test: $(TEST_BIN)
	DYLD_LIBRARY_PATH=$(abspath $(RACK_DIR)) ./$(TEST_BIN)

$(TEST_BIN): $(TEST_SOURCES) src/ModuleProfile.hpp src/McuProtocol.hpp src/SurfaceProtocol.hpp
	@mkdir -p build
	$(CXX) -std=c++11 -Wall -Wextra -Werror -g -O1 \
		-Isrc -I$(RACK_DIR)/dep/include \
		$(TEST_SOURCES) \
		-L$(RACK_DIR) -lRack -Wl,-rpath,$(abspath $(RACK_DIR)) \
		-o $(TEST_BIN)

.PHONY: test
