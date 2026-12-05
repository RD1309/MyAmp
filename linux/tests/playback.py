"""Exercise the real player in a private desktop and audio session."""
import array
from contextlib import ExitStack, contextmanager
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

PLAYER = "org.mpris.MediaPlayer2.Player"
BINARY = Path(sys.argv[1]).resolve()
BACKEND = sys.argv[2]


def run(*args, timeout=10):
    return subprocess.check_output(args, text=True, timeout=timeout).strip()


def until(description, check, timeout=10):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            if check():
                return
        except subprocess.CalledProcessError:
            pass
        time.sleep(0.05)
    raise AssertionError("Timed out waiting for " + description)


def stop(process):
    if process.poll() is None:
        process.terminate()
        try:
            process.wait(4)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()


def spawn(stack, *args):
    process = subprocess.Popen(args)
    stack.callback(stop, process)
    return process


def call(method, *args):
    return run("gdbus", "call", "--session", "--dest", "org.mpris.MediaPlayer2.MyAmp",
               "--object-path", "/org/mpris/MediaPlayer2", "--method", method, *args)


def command(name, *args):
    return call(PLAYER + "." + name, *args)


def prop(name):
    return call("org.freedesktop.DBus.Properties.Get", PLAYER, name)


def set_prop(name, value):
    call("org.freedesktop.DBus.Properties.Set", PLAYER, name, value)


def wait_prop(name, text):
    until(f"{name} containing {text}", lambda: text in prop(name))


def position():
    return int(re.search(r"int64 (\d+)", prop("Position"))[1])


def track_id():
    return re.search(r"/org/mpris/MediaPlayer2/track/\d+", prop("Metadata"))[0]


def pactl(*args):
    return run("pactl", *args)


def add_sink(name):
    return pactl("load-module", "module-null-sink", "sink_name=" + name)


def routed_to(name):
    sinks = [line.split() for line in pactl("list", "short", "sinks").splitlines()]
    targets = {row[0] for row in sinks if row[1] == name}
    inputs = pactl("list", "short", "sink-inputs").splitlines()
    return len(inputs) == 1 and inputs[0].split()[1] in targets


def output_peak():
    raw = subprocess.check_output(
        ["ffmpeg", "-v", "error", "-f", "pulse", "-i", "base.monitor", "-t", "0.35",
         "-ar", "16000", "-ac", "1", "-f", "s16le", "pipe:1"], timeout=8)
    return max(map(abs, array.array("h", raw)))


def tone(path, seconds):
    run("ffmpeg", "-v", "error", "-f", "lavfi", "-i", "sine=frequency=880",
        "-t", str(seconds), str(path))


@contextmanager
def player(path):
    process = subprocess.Popen([BINARY, path])
    try:
        wait_prop("PlaybackStatus", "Playing")
        yield process
        call("org.mpris.MediaPlayer2.Quit")
        assert process.wait(5) == 0
    finally:
        stop(process)


def audio_checks(start_server, clips):
    server = start_server()
    with player(clips / "a.mp3"):
        until("audio on the base speaker", lambda: routed_to("base"))
        assert output_peak() > 20
        for explicitly_selected in (False, True):
            module = add_sink("headset")
            if explicitly_selected:
                pactl("set-default-sink", "base")
                run("gdbus", "call", "--session", "--dest", "io.github.RD1309.MyAmp",
                    "--object-path", "/io/github/RD1309/MyAmp", "--method", "org.gtk.Actions.Activate",
                    "output", "[<'headset'>]", "{}")
            else:
                pactl("set-default-sink", "headset")
            until("music routed to the headset", lambda: routed_to("headset"))
            wait_prop("PlaybackStatus", "Playing")
            pactl("unload-module", module)
            wait_prop("PlaybackStatus", "Paused")
            until("fallback to the base speaker", lambda: routed_to("base"))
            assert output_peak() <= 4, "Music escaped to the fallback speaker"
            command("Play")
            wait_prop("PlaybackStatus", "Playing")
            assert output_peak() > 20

        saved_id = track_id()
        set_prop("Volume", "<0.50>")
        command("SetPosition", saved_id, "5000000")
        stop(server)
        wait_prop("PlaybackStatus", "Paused")
        paused_at = position()
        command("Play")
        assert "Playing" not in prop("PlaybackStatus")
        start_server()
        command("Play")
        wait_prop("PlaybackStatus", "Playing")
        until("reconnected stream", lambda: routed_to("base"))
        assert saved_id == track_id() and paused_at >= 4_900_000
        assert paused_at <= position() < paused_at + 2_000_000
        assert "50%" in pactl("list", "sink-inputs")
        assert output_peak() > 20
        run(BINARY, clips / "a.mp3")
        wait_prop("PlaybackStatus", "Playing")
        assert track_id() == saved_id


def navigation_checks(clips):
    with player(clips):
        for state in ("Paused", "Stopped"):
            command("Pause" if state == "Paused" else "Stop")
            command("Next")
            wait_prop("Metadata", "b.ogg")
            assert state in prop("PlaybackStatus")
            command("Previous")
            wait_prop("Metadata", "a.mp3")
            assert state in prop("PlaybackStatus")
            command("Seek", "99000000")
            wait_prop("Metadata", "b.ogg")
            assert state in prop("PlaybackStatus")
            command("Previous")

        missing = clips / "b.ogg"
        moved = missing.with_suffix(".moved")
        missing.rename(moved)
        try:
            command("Play")
            command("SetPosition", track_id(), "11900000")
            wait_prop("Metadata", "c.wav")
            assert "Playing" in prop("PlaybackStatus")
            command("Previous")
            wait_prop("Metadata", "a.mp3")
            set_prop("Shuffle", "<true>")
            command("Next")
            wait_prop("Metadata", "c.wav")
            set_prop("Shuffle", "<false>")
            # All files in the queue are now missing. Repeat-all must terminate.
            with ExitStack() as restore:
                for file in (clips / "a.mp3", clips / "c.wav"):
                    renamed = file.rename(file.with_suffix(".moved"))
                    restore.callback(renamed.rename, file)
                command("Next")
                wait_prop("PlaybackStatus", "Stopped")
        finally:
            moved.rename(missing)


def repeat_checks(song):
    with player(song):
        set_prop("LoopStatus", "<'Track'>")
        length = 1_200_000
        command("SetPosition", track_id(), str(length - 100_000))
        previous = position()
        wraps = 0
        deadline = time.monotonic() + 10
        while wraps < 3 and time.monotonic() < deadline:
            time.sleep(0.12)
            current = position()
            assert 0 <= current <= length, f"Ogg position {current} exceeds {length}"
            if current < previous:
                wraps += 1
            previous = current
        assert wraps == 3 and output_peak() > 20
        set_prop("LoopStatus", "<'None'>")
        wait_prop("PlaybackStatus", "Stopped")


def import_checks(clips):
    # No Xing length header: importing each MP3 requires reading its MPEG frames.
    run("ffmpeg", "-v", "error", "-f", "lavfi", "-i", "anullsrc=r=44100:cl=stereo",
        "-t", "180", "-b:a", "128k", "-write_xing", "0", "long.mp3", timeout=30)
    folder = Path("library").resolve()
    folder.mkdir()
    for i in range(1500):
        os.link("long.mp3", folder / f"{i:04d}.mp3")
    with player(clips / "a.mp3") as process:
        def cpu_ticks():
            fields = Path(f"/proc/{process.pid}/stat").read_text().split()
            return int(fields[13]) + int(fields[14])
        command("Pause")
        before = cpu_ticks()
        with subprocess.Popen([BINARY, folder]) as opener:
            until("folder scan to start", lambda: cpu_ticks() - before >= os.sysconf("SC_CLK_TCK") / 10)
            assert "a.mp3" in prop("Metadata"), "The player only replied after the import finished"
            command("Stop")
            # A second open is processed after the first batch. Nothing from the
            # cancelled autoplay request should start in between.
            with open("changes.log", "w") as log:
                monitor = subprocess.Popen(
                    ["stdbuf", "-oL", "gdbus", "monitor", "--session", "--dest",
                     "org.mpris.MediaPlayer2.MyAmp", "--object-path", "/org/mpris/MediaPlayer2"],
                    stdout=log)
                try:
                    until("desktop notification monitor", lambda: "owned" in Path(log.name).read_text())
                    run(BINARY, clips / "b.ogg")
                    wait_prop("Metadata", "b.ogg")
                    assert "0000.mp3" not in Path(log.name).read_text()
                finally:
                    stop(monitor)
            opener.wait(10)
        assert "Playing" in prop("PlaybackStatus")
        command("Previous")
        wait_prop("Metadata", "1499.mp3")


def session():
    clips = Path("clips").resolve()
    clips.mkdir()
    for name in ("a.mp3", "b.ogg", "c.wav"):
        tone(clips / name, 12)
    short = Path("repeat.ogg").resolve()
    tone(short, 1.2)
    with ExitStack() as stack:
        if BACKEND == "pipewire":
            spawn(stack, "pipewire")
            spawn(stack, "wireplumber")
            spawn(stack, "mutter", "--no-x11", "--wayland", "--headless", "--virtual-monitor",
                  "1024x768", "--wayland-display", "wayland-test")
            until("Wayland compositor", lambda: Path("run/wayland-test").is_socket())

        def start_server():
            if BACKEND == "pipewire":
                process = spawn(stack, "pipewire-pulse")
            else:
                process = spawn(stack, "pulseaudio", "-n", "--daemonize=no", "--exit-idle-time=-1",
                                "--load=module-native-protocol-unix")
            until("private audio server", lambda: bool(pactl("info")))
            add_sink("base")
            pactl("set-default-sink", "base")
            return process

        audio_checks(start_server, clips)
        navigation_checks(clips)
        repeat_checks(short)
        if BACKEND == "pipewire":
            import_checks(clips)


def isolated_session():
    with tempfile.TemporaryDirectory(prefix="myamp-test-") as directory:
        work = Path(directory).resolve()
        (work / "run").mkdir(mode=0o700)
        config = work / "config/wireplumber/wireplumber.conf.d"
        config.mkdir(parents=True)
        (config / "virtual-only.conf").write_text(
            "wireplumber.profiles = { main = { monitor.alsa = disabled "
            "monitor.bluez = disabled monitor.v4l2 = disabled monitor.libcamera = disabled } }\n")
        env = {k: v for k, v in os.environ.items()
               if not k.startswith(("PULSE", "PIPEWIRE", "DBUS_", "XDG_", "WIREPLUMBER"))
               and k not in ("DISPLAY", "WAYLAND_DISPLAY", "SESSION_MANAGER")}
        env.update(HOME=str(work), XDG_RUNTIME_DIR=str(work / "run"), XDG_CONFIG_HOME=str(work / "config"),
                   PULSE_SERVER=f"unix:{work}/run/pulse/native", GTK_A11Y="none",
                   GSK_RENDERER="cairo", LIBGL_ALWAYS_SOFTWARE="1", LC_ALL="C.UTF-8")
        args = ["dbus-run-session", "--"]
        if BACKEND == "pipewire":
            env.update(GDK_BACKEND="wayland", WAYLAND_DISPLAY="wayland-test")
        else:
            args.extend(["xvfb-run", "-a"])
            env["GDK_BACKEND"] = "x11"
        args.extend([sys.executable, str(Path(__file__).resolve()), str(BINARY), BACKEND, "--session"])
        subprocess.run(args, check=True, cwd=work, env=env)


if __name__ == "__main__":
    if "--session" in sys.argv:
        session()
    else:
        isolated_session()
