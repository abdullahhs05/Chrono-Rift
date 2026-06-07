CXX      = g++
CXXFLAGS = -Wall -Wextra -std=c++17 -pthread


# Prefer bundled headers + libs when SFML-2.6.1/lib/ is present (native dev).
# Docker / apt libsfml-dev builds omit the bundled lib/ tree and link system SFML.
SFML_DIR ?= ./SFML-2.6.1
ifneq ($(wildcard $(SFML_DIR)/lib/libsfml-graphics.so),)
  CXXFLAGS += -I$(SFML_DIR)/include
  LIBS = -L$(SFML_DIR)/lib -Wl,-rpath,$(SFML_DIR)/lib \
         -lsfml-graphics -lsfml-window -lsfml-audio -lsfml-network -lsfml-system -lrt
else
  PKG_CFLAGS := $(shell pkg-config --cflags sfml-graphics sfml-window sfml-audio sfml-network sfml-system 2>/dev/null)
  PKG_LIBS   := $(shell pkg-config --libs sfml-graphics sfml-window sfml-audio sfml-network sfml-system 2>/dev/null)
  CXXFLAGS  += $(PKG_CFLAGS) -I$(SFML_DIR)/include
  LIBS = $(if $(PKG_LIBS),$(PKG_LIBS),-lsfml-graphics -lsfml-window -lsfml-audio -lsfml-network -lsfml-system) -lrt
endif
# LIBS = $(shell sdl2-config --libs) -lrt
# LIBS = -lglfw -lGL -lrt
# LIBS = -lncurses -lrt

# NOTE: The per-process folders are named arbiter/ hip/ asp/, which collide
# with the binary names the provided template wanted to emit at repo root.
# To satisfy both "source folder named arbiter/" and a working build we emit
# binaries under build/ — the daily workflow becomes:
#     make
#     ./build/arbiter & ./build/hip & ./build/asp &
TARGETS = build/arbiter build/hip build/asp build/launcher

all: clean $(TARGETS)
	@echo Build complete.

build:
	mkdir -p build

build/arbiter: arbiter/arbiter.cpp | build
	$(CXX) $(CXXFLAGS) arbiter/*.cpp -o $@ $(LIBS)

build/hip: hip/hip.cpp hip/assets.h | build
	$(CXX) $(CXXFLAGS) hip/*.cpp -o $@ $(LIBS)

build/asp: asp/asp.cpp | build
	$(CXX) $(CXXFLAGS) asp/*.cpp -o $@ $(LIBS)

build/launcher: launcher/launcher.cpp hip/assets.h | build
	$(CXX) $(CXXFLAGS) launcher/launcher.cpp -o $@ $(LIBS)

clean:
	rm -rf build

.PHONY: all clean
