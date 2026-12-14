# PurePlayer v2.1.0

Lightweight, cross-platform media player written in plain C with **zero SDL dependency**.

## Architecture (v2.1.0)
- **Identical C codebase (`src/`)** across Linux and Windows; only the build scripts differ.
- **Decoding & Sync (`src/ff.c`)**: FFmpeg (`libavformat`, `libavcodec`, `libswscale`, `libswresample`, `libavutil`) with smooth real-time seekbar scrubbing (`yh` frame history + `ff_scrub`).
- **Audio (`src/miniaudio.h`)**: Native WASAPI (Windows) and PipeWire/PulseAudio/ALSA (Linux) via `miniaudio` pull callback + lock-protected ring buffer.
- **Video & UI (`src/gl_render.c`, `src/ui_draw.c`)**: GPU YUV420P -> RGB GLSL shader + dirty-rect BGRA UI overlay texture over OpenGL 2.1+ (eliminates CPU double-scaling).
- **Window & Input (`src/ui_core.c`)**: GLFW 3.4 with borderless caption bar, edge resize, drag-and-drop, and single-instance IPC (`src/plat.c`).

## Single-Script Build

### Linux
Edit `CC`, `FFMPEG_INC`/`FFMPEG_LIB`, or `GLFW_INC`/`GLFW_LIB` at the top of `build_linux.sh` if needed, then run:
```sh
./build_linux.sh
```

### Windows (Git Bash / MSYS2 or Linux cross-compile)
Edit `CC`, `WINDRES`, `FFMPEG_DIR`, or `GLFW_DIR` at the top of `build_windows.sh` if needed, then run:
```sh
./build_windows.sh
```

## Controls & Hotkeys
- **Space / K**: Play / Pause
- **Left / Right**: Seek -5s / +5s
- **J / L**: Seek -10s / +10s
- **, / .**: Step frame backward / forward
- **0–9**: Jump to 0%–90%
- **Home / End**: Jump to start / end
- **Up / Down / Mouse Wheel**: Volume +/-5%
- **M**: Mute
- **F / F11 / Double-click video**: Toggle fullscreen
- **O**: Open file(s)
- **Ctrl+U**: Open stream URL (http/https/rtsp)
- **C**: Cycle embedded subtitles (or click the CC button)
- **S**: Save current frame as PNG to Pictures
- **Ctrl+C**: Copy current frame to clipboard
- **Right-click**: Context menu
- **CLI**: `--version`, `--write-icons DIR`
