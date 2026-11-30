# ARIB regression tests

Run from PowerShell after building the FFmpeg and libaribcaption dependencies:

```powershell
.\tests\run_tests.ps1
```

The script finds Visual Studio C++ tools, builds Release x64, compiles the tests
against the production objects, and fails on the first failing test. Use
`-SkipBuild` only when the Release objects already match the checkout.

The FFmpeg DLLs must also match the checked-out FFmpeg headers exactly:
the EIT audio component lookup reads FFmpeg's private `FFStream` layout,
which can change between minor versions. The demuxer test reports a version
mismatch before exercising that code. After updating the FFmpeg submodule,
run `sh build_ffmpeg.sh x64` in an MSYS2 UCRT64 shell, rebuild libaribcaption
and the Release x64 solution, then run these tests again.

- `arib_demuxer_tests.cpp` sends synthetic caption PES and A/V packets through
  the real `GetNextPacket()` using a deterministic FFmpeg input format. It checks
  caption hand-over on replacement, hold-interval re-sends, clear timing, EOF,
  explicit waits, flushing, Profile A/C, caption/superimpose selection, and
  buffer reference release. Timing regressions include an increase in mux lead
  before a clear/replacement and a new caption arriving before the A/V clock
  resets, including explicit waits and a container duration on the old timeline.
  Look-ahead tests check input order, bounded prefetch, selection changes, seek,
  EAGAIN kept in input order, EOF not kept so a growing recording keeps being
  read, destruction, and the bypass for live input. It also checks
  which caption cells are merged into one ASS event: only glyphs one em wide
  in the caption font. These checks
  measure MS Gothic and MS PGothic, so they need the Japanese fonts installed.
  EIT tests scan 188/192/204-byte TS whose last packet carries the EIT or TOT,
  across 64 KiB read boundaries, and decode SI strings with XCS alternatives:
  the original character when it maps to Unicode, otherwise the alternative,
  with character set shifts inside a skipped alternative still applied.
- `registry_tests.cpp` runs the production registration helpers with HKCR and
  HKLM redirected to temporary HKCU keys. It checks restoration, repeat install,
  absent mappings, and another filter taking ownership. System filter mappings
  are not modified; administrator rights are not required.
- `audio_tests.cpp` verifies that a mode change completes while the receive lock is
  held, then races 5,000 mode changes against 1,000 AAC/PCM reinitializations.
  The actual AAC decoder selection must match the latest setting or still have
  a pending update; initialization and pending-update application are checked too.
  Runtime configuration prevents changes to the user's saved audio settings.
  It also checks actual AAC/LATM selection capability and retained preferences,
  and primes the real Opus decoder to verify that EOF queues its delayed samples,
  repeated EOF does not duplicate them, and a segment flush permits decoding again.

- `splitter_tests.cpp` exercises production input callbacks with a deterministic
  `IAsyncReader`: complete/partial reads, unavailable length, EOF, and signed
  end-relative seeks. It checks exact byte positions beyond the downloaded prefix,
  invalid/overflowing seeks, and upstream time seeks with buffered data or EOF/error.
  A blocking reader exercises cancellation on stop, initialization, close and seek,
  including resuming input reads during a seek while outputs remain flushed,
  that a canceled read leaves no AVIO error that would hide the real EOF, and
  that a stop canceling a restart seek is not reported as a playback error.
  While opening, a URL download in progress reads from its downloaded edge instead
  of waiting for the tail that FFmpeg probes for the duration.
  It runs the demux worker to verify seek failure propagation,
  position rollback, blocked packet delivery, retry, and recovery, and that an
  unseekable source reports the failure but keeps playing its previous segment. PCM tests check
  mono passthrough and multi-channel interleaving while counting input-buffer
  releases over 3,000 packets.
  H.264 tests verify that EOF drains the last Annex B NAL and access unit before
  the end-of-stream notification, preserving timestamps and flags, while a seek
  flush discards buffered data.
  Audio header tests cover short/header-only AAC (with and without CRC) and LPCM,
  including an incomplete AAC packet emitted by the real FFmpeg parser at EOF,
  and count input buffer releases. Delivery tests hold the filter lock during a
  format-changing packet, flush, and worker shutdown to catch lock-order hangs;
  they also verify updated media types and packet/sample reference release.

- `property_page_tests.cpp` loads both filter DLLs without registration and tests
  all six filter-owned pages, including Audio Status. It switches dark/light/dark,
  reactivates the same COM page, checks background colors and unchanged dirty state,
  then verifies that the DLL can unload. HKCU is redirected inside the test process
  to a temporary key; the user's Windows theme and filter settings are untouched.
  Run `bin_x64\property_page_tests.exe <absolute-bin_x64-path> splitter 0 dark`
  for a visual preview (Escape closes it). Use `audio`, page indices 0-3, and
  `light` to inspect the other pages and theme.

These are native code, property-page and packet-level tests. They do not test MPC-BE's rendered
subtitle appearance or audible output with recorded broadcast material.

`run_tests.ps1` also runs `sh tests/ffmpeg_build_tests.sh` with MSYS2's or Git for
Windows' `sh.exe` when one is found, and warns when it skips it. The script checks the FFmpeg
build script's failure paths. It runs the production script in a temporary tree
under `work/` with stub compiler/configure/make commands, verifying configure's
exit status and diagnostics, make failure, and missing static zlib. It does not
rebuild FFmpeg or modify the checkout's dependencies or DLLs.
