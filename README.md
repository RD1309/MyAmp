# MyAmp

MyAmp is a compact music player with separate player and playlist windows.

## Windows: download and run

1. [Download MyAmp.exe](https://github.com/RD1309/MyAmp/releases/latest/download/MyAmp.exe) from the latest Windows release.
2. Save it in a folder of your choice and double-click it to open MyAmp.
3. Drag songs or folders into the player or playlist window.

MyAmp runs as a single portable file on Windows 10 and 11. You only need the
steps below if you want to build your own copy from source.

## Windows: build from source

Use the Windows PowerShell that comes with Windows. Zig is the compiler used
to create the executable. Zig 0.17.1 was used to verify this guide.

1. Open the [latest Windows release](https://github.com/RD1309/MyAmp/releases/latest).
   Under **Assets**, download **Source code (zip)**. In File Explorer, right-click
   the ZIP and choose **Extract All**. Open the extracted folder that contains
   `build.ps1`, `src`, and `vendor`.
2. Download Zig 0.17.1 from the [official Zig downloads page](https://ziglang.org/download/).
   In the Windows row, choose **x86_64** for a 64-bit Intel or AMD PC, **x86**
   for 32-bit Windows, or **aarch64** for a Windows PC with an ARM processor.
   Extract the entire ZIP and leave `zig.exe` together with its `lib` folder.
3. In File Explorer, go back to the extracted MyAmp folder. Click the address
   bar, type `powershell`, and press **Enter**.
4. Paste this command into PowerShell. Replace the example Zig path with the
   full path to your extracted `zig.exe`. Keep the quotes around the path, then
   press **Enter**.

   ```powershell
   powershell.exe -NoProfile -ExecutionPolicy RemoteSigned -File .\build.ps1 -ZigPath "C:\Tools\zig\zig.exe"
   ```

5. When PowerShell prints **Built**, open the new executable in the MyAmp
   source folder. For version 1.0.19, the file is named `MyAmp1_0_19.exe`.

The Windows build produces a 32-bit executable for both 32-bit and 64-bit
Windows on Intel and AMD systems. The executable contains its audio decoders.
Running it requires neither Zig nor .NET.

### If the build stops

- **Zig was not found** or **unable to find zig installation directory**.
  Check that the path ends in `zig.exe` and that the `lib` folder is next to it.
  If needed, extract the full Zig ZIP again.
- **The build script cannot be found**. Open PowerShell from the folder that
  contains `build.ps1`, as shown in step 3.
- **The script is blocked because it came from the internet**. If you got the
  source from the release linked above and trust it, run
  `Unblock-File -LiteralPath .\build.ps1` in the MyAmp folder, then repeat
  step 4. The build command applies its PowerShell policy only to that
  PowerShell process. [Microsoft’s PowerShell help](https://learn.microsoft.com/en-us/powershell/module/microsoft.powershell.core/about/about_execution_policies?view=powershell-5.1)

## Playback and playlist

- MP3 and Ogg Vorbis playback; WAV and FLAC are also accepted.
- Play/pause toggle, Stop, Previous, Next, seek, and volume controls.
- On Windows, standard headset and keyboard media buttons control Play/Pause, Next, and Previous, even while MyAmp is minimized. Windows chooses which player receives the command when several are open.
- Right-click the player and choose **Audio output** to select headphones or speakers. If that device disconnects, MyAmp pauses and switches to **Windows default**. When you press Play, it tries the selected device again. If it is still unavailable, playback continues on Windows default. Choosing an output yourself cancels the retry.
- To investigate an audio problem, right-click the player and choose **Enable diagnostic logging** before it happens. Enter `%TEMP%` in File Explorer and look for the newest `MyAmp-*.log`. The log records playback state, track numbers, output changes, volume and mute settings, and mixer connections. Song titles and file paths stay private. Select the option again to stop logging. It starts off each time you launch MyAmp.
- Right-click the player and choose **Keyboard volume keys also adjust MyAmp** to change its volume with Volume Up and Volume Down, even while minimized. The same keypress still adjusts the Windows master volume. The option starts off each time you launch MyAmp.
- Shows title/artist tags when available and falls back to the filename. Playlist tooltips show the full path.
- Displays average bitrate, channel count, sample rate, elapsed time, and duration.
- Sequential and random playback. One repeat button cycles through repeat-playlist (two dots, the startup state), repeat-current-song (one dot), and repeat-off (no dots). Random mode avoids tracks already played until random is toggled off/on or the playlist cycle ends. Repeat-current stays enabled when you move to another track.
- Drop individual files or folders (including multiple items) onto either window. Folders are scanned recursively; each drop batch is sorted alphabetically by path.
- Opening supported audio files from Windows adds them to the playlist and starts the first opened track. Further file opens are sent to the running MyAmp instance.
- Select multiple playlist rows and press Delete to remove them from the playlist only. Removing the playing row advances to the next applicable track.
- Right-click a playlist row to remove it from the playlist or open a new File Explorer window at its folder. Removing a track never deletes the file.
- Closing the player exits and stops playback. Closing the playlist hides it; minimizing the player hides the playlist and restores its prior visibility when the player is restored. Minimizing either window does not stop playback.
- When both windows overlap, the player stays above the playlist, while other applications can still cover the player.
- The playlist is not saved between launches.
- Right-click the player to choose a scale from 50% to 200% (the player and playlist scale together) or toggle whether duplicate tracks are allowed. Duplicate tracks are disabled by default at each launch.

## Ubuntu GNOME preview

Ubuntu 26.04 LTS users can [download the Ubuntu preview](https://github.com/RD1309/MyAmp/releases/tag/v1.0.14-linux.1)
and read the [Linux installation and build guide](linux/README.md).
