# PurePlayer v2.1.0 Makefile
# Wraps the single-script builds for convenience.

.PHONY: all linux windows clean run

all: linux

linux:
	./build_linux.sh

windows:
	./build_windows.sh

run:
	./run_player.sh

clean:
	rm -rf bin deps/glfw-3.4-build
