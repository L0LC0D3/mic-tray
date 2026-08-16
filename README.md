# Mic Tray

Tray app for microphone mute, volume (scroll the icon), and input device switching.

## Requirements

- **Windows 7+** (x64). No extra runtime install.
- **Linux:** GTK 3, PulseAudio or PipeWire, and optionally Ayatana AppIndicator.

## Build and package

```bat
python build.py
```

Uses Clang, writes installers and packages to `dist\`. Flags: `--windows`, `--linux`, `--icons`. Linux from Windows uses WSL, Docker, or `MIC_TRAY_LINUX_SYSROOT`.

Manual CMake:

```bat
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=cl
cmake --build build
```

```sh
sudo apt install build-essential cmake pkg-config libpulse-dev libgtk-3-dev libayatana-appindicator3-dev
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

Run `build/mic-tray` (Windows: `build\mic-tray.exe`).
