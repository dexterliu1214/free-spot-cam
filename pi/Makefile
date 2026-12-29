APP_VER  := $(strip $(if $(FSC_APP_VERSION),$(FSC_APP_VERSION),$(shell cat ../VERSION 2>/dev/null || echo 2.0.0)))
APP_VER  := $(patsubst v%,%,$(APP_VER))
REPO_DEF := $(if $(FSC_GITHUB_REPO),-DFSC_GITHUB_REPO=\"$(FSC_GITHUB_REPO)\",)

CXX      := g++
CXXFLAGS := -O2 -std=c++17 -Wall -Wextra -Wno-deprecated-declarations -DFSC_APP_VERSION=\"$(APP_VER)\" -DFSC_ENABLE_AEC=1 $(REPO_DEF) -I../core
PKGS     := sdl2 libavcodec libavutil libswscale libcurl webrtc-audio-processing-1
CFLAGS   := $(shell pkg-config --cflags $(PKGS))
LDFLAGS  := $(shell pkg-config --libs $(PKGS)) -lpthread

TARGET   := freespotcam
SRCS     := freespotcam.cpp ../core/freespotcam_core.cpp ../core/fsc_aec.cpp

all: $(TARGET)

$(TARGET): $(SRCS) ../core/freespotcam_core.h
	$(CXX) $(CXXFLAGS) $(CFLAGS) $(SRCS) -o $(TARGET) $(LDFLAGS)

clean:
	rm -f $(TARGET)

.PHONY: all clean
