<div align='center'>

# Sektxnt Recording

**Record the Unreal Engine 5.3 game viewport to a high-quality MP4 with one Blueprint node.**

[![Unreal Engine](https://img.shields.io/badge/Unreal%20Engine-5.3-0E1128?style=for-the-badge&logo=unrealengine)](https://www.unrealengine.com/)
[![Platform](https://img.shields.io/badge/Platform-Win64-0078D6?style=for-the-badge&logo=windows)](https://github.com/sektxnt/SektxntRecording/releases)
[![Release](https://img.shields.io/github/v/release/sektxnt/SektxntRecording?style=for-the-badge&color=ff3750)](https://github.com/sektxnt/SektxntRecording/releases/latest)
[![License](https://img.shields.io/badge/License-MIT-22c55e?style=for-the-badge)](LICENSE)

![Sektxnt Recording](docs/assets/banner.png)

![Sektxnt Recording demo](docs/assets/demo.gif)

</div>

## What it does

Sektxnt Recording captures the game viewport itself. The desktop and editor interface stay outside the frame. The finished frame is processed on the GPU, game audio is added, and the result is a standard MP4 that opens directly in video players and editing software.

| Setting | Value |
|---|---|
| Resolution | **1920x1440 (4:3)** |
| Frame rate | **60 FPS on a constant timeline** |
| Video | **H.264 High Profile at 60 Mbit/s** |
| Color | BT.709, sRGB transfer, limited range |
| Audio | AAC stereo at 44.1 kHz |
| Platform | Unreal Engine 5.3 on Windows 64-bit |
| Controls | Blueprint and C++ |

## Why the image stays clean

- The frame comes from the finished game-window back buffer, so the recording contains the final image with the game interface and post-processing already applied.
- Game viewport geometry is detected automatically. Editor panels around Play In Editor stay outside the video.
- A custom compute shader converts the frame to NV12 directly on the GPU. The center of the image is cropped to 4:3 without stretching it.
- A pool of asynchronous GPU readback buffers keeps rendering from waiting for every frame to be copied to the CPU.
- Encoding runs on a separate thread through Windows Media Foundation and uses hardware transforms when the system provides them.
- Audio comes from the game audio submix and follows the same timeline as the video.
- Render resolution, scalability, shadows, post-processing, and the rest of the project quality settings stay untouched.

## Install the ready-to-use plugin

1. Open the [latest release](https://github.com/sektxnt/SektxntRecording/releases/latest).
2. Download <code>SektxntRecording-v1.0.0-UE5.3-Win64.zip</code>.
3. Close Unreal Editor.
4. Extract the archive so the final path is <code>YourProject/Plugins/SektxntRecording/SektxntRecording.uplugin</code>.
5. Open the project and allow the new plugin to be enabled if the editor asks.
6. Open <code>Edit -> Plugins -> Media -> Sektxnt Recording</code> and make sure the plugin is enabled.

The ready-to-use archive is built for Unreal Engine 5.3 and Win64. A normal installation does not require compiling the source code.

## Use it in Blueprint

The simplest setup uses one button and one node.

1. Open a UI Blueprint or any other Blueprint that stays alive during gameplay.
2. Add an <code>On Clicked</code> event to the button.
3. Add the **Toggle Recording** node from the **Sektxnt Recording** category.
4. Connect <code>On Clicked</code> to **Toggle Recording**.
5. Use the returned Boolean to color the button. <code>True</code> means recording is active, so red works well for that state. Return the button to white when the value is <code>False</code>.

The first click starts recording. The second click stops it, finishes encoding, and saves the file.

### Blueprint nodes

| Node | Returns | Purpose |
|---|---|---|
| <code>Toggle Recording</code> | <code>Boolean</code> | Starts or stops recording |
| <code>Start Recording</code> | <code>Boolean</code> | Starts recording when it is not already running |
| <code>Stop Recording</code> | <code>Boolean</code> | Stops recording and finalizes the file |
| <code>Is Recording</code> | <code>Boolean</code> | Reports the current recording state |
| <code>Get Last Recording Path</code> | <code>String</code> | Returns the full path of the most recently saved MP4 |

## Where recordings are saved

Recordings are saved inside the project.

    YourProject/Saved/SektxntRecording/Recording_2026-12-17_12-30-45.mp4

The folder is created automatically. If another recording already uses the same second in its filename, the plugin adds a numeric suffix instead of overwriting the older file.

## Use it from C++

Add <code>SektxntRecording</code> to your module dependencies and include the public header.

    #include "SektxntRecordingLibrary.h"

    void UMyWidget::OnRecordClicked()
    {
        const bool bIsRecording = USektxntRecordingLibrary::ToggleRecording();
        SetRecordButtonRed(bIsRecording);
    }

## Build from source

1. Download the source archive from the release page or clone the repository into <code>YourProject/Plugins/SektxntRecording</code>.
2. Make sure the project has a C++ module. In a Blueprint-only project, create one through <code>Tools -> New C++ Class</code>.
3. Build the project for Win64 or open it and accept the prompt to build the missing modules.
4. Enable the plugin under <code>Edit -> Plugins</code> and restart the editor if it asks for a restart.

    git clone https://github.com/sektxnt/SektxntRecording.git YourProject/Plugins/SektxntRecording

## Recording pipeline

    Game viewport
          |  finished frame before present
    GPU compute shader  ->  4:3 crop + 1920x1440 NV12
          |  asynchronous readback
    Encoding thread  <-  game audio submix
          |
    Windows Media Foundation  ->  H.264 at 60 Mbit/s + AAC in MP4

The plugin does not depend on another recorder and does not launch an external capture application. The complete path from frame to MP4 lives in this repository.

## Requirements and limits

- Unreal Engine 5.3 on Windows 64-bit is supported.
- The output format is intentionally fixed at 1920x1440, 60 FPS, and 60 Mbit/s. This is a focused tool for one high-quality format rather than a recorder with dozens of presets.
- When the viewport is wider than 4:3, the plugin records the center area. The image is not stretched and no black bars are added.
- Files are large because 60 Mbit/s produces roughly 450 MB per minute. That is useful for editing, although free disk space is worth checking before a long session.
- The plugin keeps a constant 60 FPS timeline. It cannot invent real frames when the game itself drops far below that rate.
- Stop recording before closing the game or editor so the MP4 can be finalized correctly.

## Troubleshooting

Open the project logs under <code>Saved/Logs</code> and search for <code>LogSektxntRecording</code>. The plugin reports the output path, back-buffer size, crop area, captured and dropped frame counts, and average copy and write times. Those lines usually show whether the limit came from rendering, disk throughput, or the encoder.

## License

The code is available under the [MIT License](LICENSE). It may be used in personal and commercial projects, modified, and redistributed while keeping the license text.
