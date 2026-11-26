#!/usr/bin/env bash
set -euo pipefail

BIN="$(realpath "${1:-./intercept-audio}")"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/mock-bin" "$TMP/output"

cat > "$TMP/mock-bin/pactl" <<'MOCK_PACTL'
#!/usr/bin/env bash
set -euo pipefail
case "${1:-}" in
  get-default-sink)
    printf '%s\n' 'alsa_output.test-device'
    ;;
  list)
    if [[ "${2:-}" == short && "${3:-}" == sources ]]; then
      printf '%s\n' \
        $'0\talsa_input.test-device\tmodule-test.c\ts16le 2ch 48000Hz\tRUNNING' \
        $'1\talsa_output.test-device.monitor\tmodule-test.c\ts16le 2ch 48000Hz\tRUNNING'
    else
      exit 3
    fi
    ;;
  *) exit 3 ;;
esac
MOCK_PACTL

cat > "$TMP/mock-bin/ffmpeg" <<'MOCK_FFMPEG'
#!/usr/bin/env bash
set -euo pipefail
: "${MOCK_FFMPEG_LOG:?}"
printf '%s\n' "$@" > "$MOCK_FFMPEG_LOG"
last="${!#}"
mkdir -p "$(dirname "$last")"
printf 'mock mp3 bytes\n' > "$last"
printf '%s\n' \
  'out_time_us=1000000' \
  'total_size=15' \
  'progress=continue' \
  'out_time_us=2000000' \
  'total_size=15' \
  'progress=end'
MOCK_FFMPEG
chmod +x "$TMP/mock-bin/pactl" "$TMP/mock-bin/ffmpeg"

export PATH="$TMP/mock-bin:/usr/bin:/bin"
export MOCK_FFMPEG_LOG="$TMP/ffmpeg-args.log"

# Help and version do not require a running audio service.
"$BIN" --help > "$TMP/help.txt"
grep -q -- '--list-sources' "$TMP/help.txt"
"$BIN" --version | grep -q '1.1.0'

# Output extension, arguments, and path with spaces are preserved.
"$BIN" --overwrite "$TMP/output/my recording" > "$TMP/record.txt"
test -s "$TMP/output/my recording.mp3"
grep -Fxq 'alsa_output.test-device.monitor' "$MOCK_FFMPEG_LOG"
grep -Fxq '320k' "$MOCK_FFMPEG_LOG"
grep -Fxq '48000' "$MOCK_FFMPEG_LOG"
grep -Fxq -- '-progress' "$MOCK_FFMPEG_LOG"
grep -Fxq 'pipe:1' "$MOCK_FFMPEG_LOG"
grep -Fxq -- '-nostats' "$MOCK_FFMPEG_LOG"
grep -Fxq "$TMP/output/my recording.mp3" "$MOCK_FFMPEG_LOG"
grep -q 'Recording complete' "$TMP/record.txt"

# Existing files prompt; declining leaves the original file untouched.
printf 'original contents\n' > "$TMP/output/existing.mp3"
printf 'n\n' | "$BIN" "$TMP/output/existing.mp3" > "$TMP/decline.txt"
grep -qF 'File exists overwrite? (Y/n):' "$TMP/decline.txt"
grep -qF 'Cancelled. Existing file was left unchanged' "$TMP/decline.txt"
grep -qF 'original contents' "$TMP/output/existing.mp3"

# Pressing Enter accepts the default Yes and replaces the existing file.
printf '\n' | "$BIN" "$TMP/output/existing.mp3" > "$TMP/accept.txt"
grep -qF 'File exists overwrite? (Y/n):' "$TMP/accept.txt"
grep -qF 'Recording complete' "$TMP/accept.txt"
grep -qF 'mock mp3 bytes' "$TMP/output/existing.mp3"

# Source listing mode reports the sink and sources.
"$BIN" --list-sources > "$TMP/sources.txt"
grep -q 'alsa_output.test-device' "$TMP/sources.txt"
grep -q 'alsa_output.test-device.monitor' "$TMP/sources.txt"

echo 'PASS: mock tests completed successfully.'
