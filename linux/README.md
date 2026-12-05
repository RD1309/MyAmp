# MyAmp for Ubuntu

The first Linux package targets **Ubuntu 26.04 LTS with GNOME on amd64** (64-bit Intel or AMD). It uses the system GTK 4 libraries and the PulseAudio interface provided by Ubuntu's PipeWire setup. The audio decoders are built into MyAmp. The Windows executable uses its existing build and dependencies.

## Install and use

Download `myamp_1.0.14-1_amd64.deb` from the [MyAmp releases page](https://github.com/RD1309/MyAmp/releases). Open a terminal in the download folder and run:

```sh
sudo apt install ./myamp_1.0.14-1_amd64.deb
```

Launch **MyAmp** from the app menu. Drop local files or folders onto either window, or right-click the player and choose **Add files** or **Add folders**. Folder imports include subfolders and sort each batch by path. MyAmp can also appear under **Open With** in Files. Files opened that way go to the running player, when one exists, and start playing.

- MyAmp plays MP3, Ogg Vorbis, WAV, and FLAC. The player shows MP3 or Ogg tags when available, with filename fallback. It also shows average bitrate, sample rate, channels, position, and duration.
- Double-click a playlist row to play it. Select multiple rows using Shift or Ctrl. Use Delete or **Remove from playlist** to remove entries. **Go to file location** opens the containing folder. Removing entries preserves the original files.
- The repeat button cycles through playlist (two dots), track (one dot), and off. Shuffle avoids replaying tracks until the cycle resets. The playlist and MyAmp settings start fresh on launch.
- Use the player context menu for scale, duplicate paths, and audio output. MyAmp starts on the system default. Its volume and mute controls apply to its own audio stream. The system volume keys affect the output controlled by the desktop.
- The playlist button opens or hides the playlist. Closing the player quits MyAmp. When the desktop reports player minimization, MyAmp hides the playlist and restores it if it was previously open.
- GNOME media controls use MPRIS through the session bus. The Windows taskbar thumbnail controls are specific to Windows.

GNOME on Wayland controls the relative window order. MyAmp cannot guarantee that the player will stay above the playlist. Bluetooth recovery and minimize behavior should be checked on the actual GNOME desktop and selected audio hardware.

Remove the package with:

```sh
sudo apt remove myamp
```

## Build from source

Use Ubuntu 26.04 and check out the matching Linux release tag from the MyAmp repository. Install the build tools:

```sh
sudo apt update
sudo apt install build-essential debhelper meson pkgconf libgtk-4-dev libpulse-dev
```

Build and run without installing:

```sh
meson setup build/linux
meson compile -C build/linux
./build/linux/myamp
```

Build the installable package from the repository root:

```sh
dpkg-buildpackage -us -uc -b
```

The package appears in the parent directory. Use the main `myamp_…_amd64.deb` file for installation. The debug symbols package is optional. GitHub releases host the downloads, so install a newer package manually to upgrade.

## Where the code lives

`linux/main.c` handles GTK and playback controls, `linux/audio.c` handles decoding and the desktop audio stream, `linux/tracks.c` handles file import and metadata, and `linux/mpris.c` handles desktop media commands. Meson builds these files with the existing decoder sources in `vendor/`. Debian packaging lives in `debian/`. The Windows build remains separate under `src/` and `build.ps1`. Playback behavior changes may need attention in both versions.
