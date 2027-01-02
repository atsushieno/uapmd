# Beat This! with audio.cpp (AI slop)

Choose **Project → Detect tempo from rendered song (Beat This!)** to analyze
the mix across tracks and clips. UAPMD renders a temporary WAV from the first
project content through the last, preserving its timeline offset. To try a
drum track on its own, solo it before running the command.

For a single source, right-click a file-backed, unwarped audio clip and choose
**Populate master track from beats (Beat This!)**. This reads the trimmed
region directly from the file.

Choose a tempo mode in either submenu.

- **Automatic** fits a steady tempo first. It adds a new section when the
  detected beats drift away from that grid over several beats. Use this
  for most songs, including those with tempo changes.
- **Constant** fits one tempo across the whole selection. This works best
  for a recording made to a fixed click.
- **Follow performance** keeps the original timing of each detected beat.
  It also preserves detection jitter, which can create many tempo events.

Both commands leave the audio untouched. To cancel, reopen either menu and
choose **Cancel Beat This!**. The Addin Manager lists the addin as
**Beat This! (audio.cpp)**.

## Comparing results

Each run adds one undoable MIDI 2.0 master clip. Overlapping clips contribute
to the same tempo map. At the same sample, the highest clip ID wins separately
for tempo and meter. Events at different times all remain active.

To compare results, right-click a master clip and choose **Disable Clip**.
Its events leave the map until you choose **Enable Clip**. To remove a result,
choose **Delete master clip**. You can also use **Delete other master clip**
to choose by ID, name and start time. Deletion is undoable.

## Desktop setup

- Enable `UAPMD_ENABLE_AUDIOCPP=ON` in the desktop CMake build. The default is
  off. This feature works independently of `UAPMD_ENABLE_MIR`, libsonare,
  librosa.cpp and the built-in BSRoformer separator.
- Provide [audio.cpp v0.9.9](https://github.com/0xShug0/audio.cpp/releases/tag/v0.9.9)
  or a compatible `audiocpp_cli` with the [beat_this model family](https://github.com/0xShug0/audio.cpp/blob/v0.9.9/docs/models/beat_this.md).
  Set `UAPMD_AUDIOCPP_CLI` to its absolute path or put it on PATH. A GUI launched
  from Finder may have a different PATH from the shell. CMake also looks in
  `<build>/source/uapmd-mir/audio.cpp-0.9.9/` for an unpacked CLI.
- CMake downloads and verifies the [small0 GGUF](https://huggingface.co/shiwano/beat-this-gguf)
  in the build directory. Set `UAPMD_BEAT_THIS_MODEL` to an existing small0 or
  final0 GGUF to skip the download. The [published weights](https://github.com/CPJKU/beat_this#license)
  are MIT-licensed.
- Both paths can be set as CMake cache entries or overridden with environment
  variables at launch. When moving the addin to another machine, supply both
  paths there. The CLI and model are external to the addin. Projects containing
  the resulting master clips play without either dependency.

## Timing and limitations

Song analysis skips insertion if the project revision changes during the job.
Single-clip analysis checks the source and trim again before insertion.
Errors are reported through the remidy logger.

A worker downmixes the selection and resamples it to 22,050 Hz before writing
a temporary float WAV. This bypasses audio.cpp's optional libsoxr resampler.
A separate CPU process runs inference, keeping audio.cpp's ggml independent
of the one linked into UAPMD for BSRoformer.cpp. The worker removes the WAV
and JSON files when the job ends.

Each detected beat advances one quarter note. Automatic and Constant estimate
both the starting time and the tempo by fitting beat times against beat numbers.
The fit gives less weight to outliers. Automatic uses a 30 ms drift threshold
on the median timing error over three beats. Each section spans at least four
beat intervals, and neighboring sections merge if one tempo fits both.
For a single section, UAPMD rounds to a whole BPM only when the resulting
change in total grid length is under 10 ms. A missed or extra beat can still
affect the fitted grid. Existing master clips keep their saved events until
you remove or disable them and run a new analysis.

Meter inference uses the detected downbeats in all three modes.
A pair of downbeats two to sixteen pulses apart defines a measure
with a quarter-note denominator. A shorter initial pickup gets its own meter.
Without a usable downbeat pair, the engine defaults to 4/4. Check the inferred
meter for compound time, half-time detections and missed downbeats.
