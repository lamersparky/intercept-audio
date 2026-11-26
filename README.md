# INTERCEPT-AUDIO — C++ Edition

A Linux command-line utility that records the current default playback sink's monitor source to an MP3 file. It captures audio routed through the selected system output, not Firefox alone; other applications sent to that same output can be captured too.

## Requirements

- Linux desktop audio session exposed through PulseAudio or PipeWire's PulseAudio compatibility layer
- `pactl` (usually provided by `pulseaudio-utils` or `pipewire-pulse` utilities)
- `ffmpeg` built with PulseAudio input and `libmp3lame` encoder support
- C++17 compiler to build from source (`g++` or compatible)

## Build

```sh
make
```

## Use

```sh
./intercept-audio my-recording
```

The program appends `.mp3` if the filename does not already end in `.mp3`. Play audio in Firefox or another application and press **Ctrl+C** to stop the recording.

```sh
./intercept-audio "recording with spaces.mp3"
./intercept-audio --overwrite existing-recording.mp3
./intercept-audio --list-sources
./intercept-audio --help
./intercept-audio --version
```

When the output file already exists, the program asks `File exists overwrite? (Y/n):`. Press Enter or `Y` to replace it, or `n` to cancel. Use `--overwrite` (or `-y`) to skip the prompt. `--list-sources` displays the default sink and the sources reported by `pactl`.

Encoding settings match the original shell script: MP3 via `libmp3lame`, 320 kb/s, 48 kHz, stereo. The implementation launches `pactl` and `ffmpeg` directly without a shell, so output paths containing spaces or shell metacharacters are passed as literal arguments.

## Install on this machine

```sh
sudo install -Dm755 intercept-audio /usr/local/bin/intercept-audio
```

Then run from anywhere:

```sh
intercept-audio recording.mp3
```

To uninstall:

```sh
sudo rm -f /usr/local/bin/intercept-audio
```

## Testing

```sh
make test
```

The included test uses mock `pactl` and `ffmpeg` commands to exercise source detection, FFmpeg progress configuration, argument passing, output naming, overwrite confirmation, and cancellation safety. It does not test a real desktop audio server. Real recording still needs to be tested in the target user's PulseAudio/PipeWire session.

During recording, FFmpeg status output is replaced with a LamePaste-style animated cyan Braille spinner and horizontal bar using the same `━` / `─` glyphs, 18-cell width, 120 ms refresh cadence, terminal-safe stderr rendering, and `NO_COLOR` / `TERM=dumb` handling. The moving bar segment indicates ongoing activity while the status line shows elapsed capture time and bytes written. Because recording has no predetermined end time, it does not display a misleading percentage-complete value. FFmpeg error messages remain visible.

## Limitations

- Captures the monitor of the **current default sink**. If the system's default output changes during recording, this utility does not automatically switch capture sources.
- It does not isolate Firefox. It records whatever is routed through that output monitor.
- A Ctrl+C stop is treated as an interrupted recording; the program checks for a non-empty output file but recommends inspecting playback before relying on it.
