# Makefile for sheng-input-mux (Plan D2)
# Build intermediates stay strictly under BUILD_DIR (/tmp/sheng_build_io/input_mux)

CXX ?= g++
CXXFLAGS ?= -O2 -std=c++17 -Wall -Wextra -Werror -D_GNU_SOURCE
LDFLAGS ?=

BUILD_DIR ?= /tmp/sheng_build_io/input_mux
TARGET := $(BUILD_DIR)/sheng-input-mux
OBJS := $(BUILD_DIR)/sheng_input_mux.o

.PHONY: all clean install

all: $(TARGET)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/sheng_input_mux.o: sheng_input_mux.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(TARGET): $(OBJS)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

install: $(TARGET)
	install -d /usr/local/bin
	install -m 0755 $(TARGET) /usr/local/bin/sheng-input-mux

clean:
	rm -rf $(BUILD_DIR)
