#!/usr/bin/env python3
"""PTY regression test for the LamePaste-style recording indicator."""

from __future__ import annotations

import os
import pty
import select
import signal
import sys
import tempfile
import time
from pathlib import Path


FRAMES = ("⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏")


def run_in_pty(binary: str, output_path: Path, extra_env: dict[str, str]) -> tuple[int, str]:
    pid, master_fd = pty.fork()
    if pid == 0:
        env = os.environ.copy()
        env.update(extra_env)
        env["PATH"] = f"{mock_bin}:{env.get('PATH', '/usr/bin:/bin')}"
        os.execve(binary, [binary, "--overwrite", str(output_path)], env)

    captured = bytearray()
    deadline = time.monotonic() + 12
    status = None
    try:
        while time.monotonic() < deadline:
            ready, _, _ = select.select([master_fd], [], [], 0.1)
            if ready:
                try:
                    chunk = os.read(master_fd, 8192)
                except OSError:
                    chunk = b""
                if chunk:
                    captured.extend(chunk)
            waited, wait_status = os.waitpid(pid, os.WNOHANG)
            if waited == pid:
                status = wait_status
                # Drain anything already buffered by the PTY.
                while True:
                    ready, _, _ = select.select([master_fd], [], [], 0)
                    if not ready:
                        break
                    try:
                        chunk = os.read(master_fd, 8192)
                    except OSError:
                        break
                    if not chunk:
                        break
                    captured.extend(chunk)
                break
        if status is None:
            os.kill(pid, signal.SIGKILL)
            _, status = os.waitpid(pid, 0)
            raise RuntimeError("PTY test timed out")
    finally:
        os.close(master_fd)

    return os.waitstatus_to_exitcode(status), captured.decode("utf-8", errors="replace")


if len(sys.argv) != 2:
    raise SystemExit("usage: progress-test.py PATH-TO-INTERCEPT-AUDIO")

binary = os.path.realpath(sys.argv[1])
with tempfile.TemporaryDirectory(prefix="intercept-audio-progress-") as temp_dir:
    root = Path(temp_dir)
    mock_bin = root / "bin"
    mock_bin.mkdir()

    pactl = mock_bin / "pactl"
    pactl.write_text(
        "#!/usr/bin/env bash\n"
        "set -euo pipefail\n"
        "case \"${1:-}\" in\n"
        "  get-default-sink) printf '%s\\n' 'alsa_output.progress-test' ;;\n"
        "  list) printf '%s\\n' $'0\\talsa_output.progress-test.monitor\\tmodule-test.c\\ts16le 2ch 48000Hz\\tRUNNING' ;;\n"
        "  *) exit 3 ;;\n"
        "esac\n"
    )

    ffmpeg = mock_bin / "ffmpeg"
    ffmpeg.write_text(
        "#!/usr/bin/env bash\n"
        "set -euo pipefail\n"
        "output=\"${!#}\"\n"
        "printf 'mock mp3 bytes\\n' > \"$output\"\n"
        "for n in 1 2 3 4 5; do\n"
        "  printf 'out_time_us=%s\\n' \"$((n * 1000000))\"\n"
        "  printf 'total_size=%s\\n' \"$((n * 2048))\"\n"
        "  printf 'progress=continue\\n'\n"
        "  sleep 0.35\n"
        "done\n"
        "printf 'progress=end\\n'\n"
    )
    pactl.chmod(0o755)
    ffmpeg.chmod(0o755)

    colored_output = root / "colored.mp3"
    code, rendered = run_in_pty(binary, colored_output, {"TERM": "xterm-256color"})
    assert code == 0, f"colored PTY run failed ({code}): {rendered}"
    assert colored_output.is_file() and colored_output.stat().st_size > 0
    assert "\x1b[36m" in rendered, "expected LamePaste cyan color sequence"
    assert "Recording 00:00:" in rendered, "elapsed capture time missing"
    assert "bytes" in rendered, "output byte count missing"
    assert "━" in rendered and "─" in rendered, "LamePaste bar glyphs missing"
    present_frames = {frame for frame in FRAMES if frame in rendered}
    assert len(present_frames) >= 2, f"spinner did not animate: {present_frames}"
    assert "Recording [" not in rendered, "old moving-block progress bar is still present"

    no_color_output = root / "no-color.mp3"
    code, no_color_rendered = run_in_pty(
        binary, no_color_output, {"TERM": "xterm-256color", "NO_COLOR": "1"}
    )
    assert code == 0, f"NO_COLOR PTY run failed ({code}): {no_color_rendered}"
    assert "\x1b[36m" not in no_color_rendered, "NO_COLOR was ignored"
    assert "Recording 00:00:" in no_color_rendered

    dumb_output = root / "dumb.mp3"
    code, dumb_rendered = run_in_pty(binary, dumb_output, {"TERM": "dumb"})
    assert code == 0, f"TERM=dumb PTY run failed ({code}): {dumb_rendered}"
    assert "\x1b[36m" not in dumb_rendered, "TERM=dumb color fallback was ignored"
    assert "Recording 00:00:" in dumb_rendered

print("PASS: LamePaste-style progress renderer, NO_COLOR, and TERM=dumb behavior")
