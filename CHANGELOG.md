# Changelog

## 1.1.0

- Replaced the recording activity bar with the LamePaste-style animated Braille spinner and 18-cell indeterminate bar using the `━` / `─` glyphs.
- Matched LamePaste's cyan terminal styling, 120 ms animation cadence, stderr rendering, line cleanup, and bar spacing.
- Added `NO_COLOR` and `TERM=dumb` handling for terminal-safe output.
- Kept elapsed recording time and encoded output byte count visible.
- Added pseudo-terminal regression coverage for animation and color fallbacks.
