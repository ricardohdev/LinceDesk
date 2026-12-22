CXX ?= g++
WINDRES ?= windres
CXXFLAGS ?= -std=c++20 -O2 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -DUNICODE -D_UNICODE -DWIN32_LEAN_AND_MEAN -DNOMINMAX -MMD -MP
LDFLAGS_GUI = -mwindows -municode -static -static-libgcc -static-libstdc++ -s
LIBS = -lws2_32 -lbcrypt -liphlpapi -lshlwapi -lole32 -luuid -lshell32 -ladvapi32 -luser32 -lgdi32 -lwtsapi32 -lcrypt32 -lcomctl32 -lcomdlg32 -lgdiplus -lwinmm -ld3d11 -ldxgi -lmfplat -lmfuuid -loleaut32
CORE_SRCS = src/common.cpp src/crypto.cpp src/codec.cpp src/net.cpp src/udp.cpp src/capture.cpp src/input.cpp src/h264.cpp src/scaler.cpp src/desktop.cpp
SRCS = src/main.cpp src/service.cpp src/launcher.cpp src/viewer.cpp src/videoview.cpp src/ui_theme.cpp src/server.cpp src/client.cpp $(CORE_SRCS)
OBJS = $(patsubst src/%.cpp,build/%.o,$(SRCS))
TEST_LIBS = -lws2_32 -lbcrypt -liphlpapi -lshlwapi -lole32 -luuid -lshell32 -ladvapi32 -luser32 -lgdi32 -lwtsapi32 -lcrypt32 -lwinmm -ld3d11 -ldxgi -lmfplat -lmfuuid -loleaut32

OUT ?= dist/LinceDesk.exe

all: $(OUT)

build:
	mkdir -p build

build/%.o: src/%.cpp | build
	$(CXX) $(CXXFLAGS) -c $< -o $@

build/app.res.o: src/app.rc src/app.manifest src/icon.ico | build
	$(WINDRES) -I. src/app.rc -O coff -o $@

$(OUT): $(OBJS) build/app.res.o
	mkdir -p dist
	$(CXX) $(OBJS) build/app.res.o -o $@ $(LDFLAGS_GUI) $(LIBS)

test: tests/test_core.exe tests/test_integration.exe tests/test_h264.exe tests/test_service.exe tests/test_sharp.exe tests/test_udp.exe
	./tests/test_core.exe
	./tests/test_udp.exe
	./tests/test_h264.exe
	./tests/test_integration.exe
	./tests/test_service.exe
	./tests/test_sharp.exe

tests/test_core.exe: tests/test_core.cpp src/crypto.cpp src/codec.cpp src/net.cpp
	$(CXX) $(CXXFLAGS) -static -static-libgcc -static-libstdc++ tests/test_core.cpp src/crypto.cpp src/codec.cpp src/net.cpp -o $@ -lws2_32 -lbcrypt

tests/test_udp.exe: tests/test_udp.cpp src/udp.cpp src/udp.h src/net.cpp src/crypto.cpp
	$(CXX) $(CXXFLAGS) -static -static-libgcc -static-libstdc++ tests/test_udp.cpp src/udp.cpp src/net.cpp src/crypto.cpp -o $@ -lws2_32 -lbcrypt -lwinmm

tests/test_integration.exe: tests/test_integration.cpp src/server.cpp src/client.cpp $(CORE_SRCS)
	$(CXX) $(CXXFLAGS) -static -static-libgcc -static-libstdc++ tests/test_integration.cpp src/server.cpp src/client.cpp $(CORE_SRCS) -o $@ $(TEST_LIBS)

tests/test_h264.exe: tests/test_h264.cpp src/h264.cpp
	$(CXX) $(CXXFLAGS) -static -static-libgcc -static-libstdc++ tests/test_h264.cpp src/h264.cpp -o $@ -lmfplat -lmfuuid -lole32 -loleaut32 -luuid

# Without arguments it only runs the agent; "--install dist/LinceDesk.exe" installs and removes the real service.
SERVICE_TEST_OBJS = $(filter-out build/main.o build/launcher.o build/viewer.o build/videoview.o,$(OBJS))
tests/test_service.exe: tests/test_service.cpp $(SERVICE_TEST_OBJS)
	$(CXX) $(CXXFLAGS) -static -static-libgcc -static-libstdc++ tests/test_service.cpp $(SERVICE_TEST_OBJS) -o $@ $(LIBS)

SHARP_TEST_OBJS = build/server.o build/client.o $(patsubst src/%.cpp,build/%.o,$(CORE_SRCS))
tests/test_sharp.exe: tests/test_sharp.cpp $(SHARP_TEST_OBJS)
	$(CXX) $(CXXFLAGS) -static -static-libgcc -static-libstdc++ tests/test_sharp.cpp $(SHARP_TEST_OBJS) -o $@ $(TEST_LIBS)

clean:
	rm -rf build dist/LinceDesk.exe tests/test_core.exe tests/test_h264.exe tests/test_integration.exe tests/test_service.exe tests/test_sharp.exe tests/test_udp.exe

-include $(OBJS:.o=.d)

.PHONY: all test clean
