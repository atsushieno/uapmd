# Beat This! with audio.cpp (AI slop)

Right-click an audio clip and choose **Populate master track from beats (Beat This!)**.
The command adds one undoable MIDI 2.0 clip to the master track. It leaves
the audio untouched. To cancel, open the clip menu again and choose **Cancel
Beat This!**. The Addin Manager lists it as **Beat This! (audio.cpp)**.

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

The command reads the trimmed region of a file-backed, unwarped audio clip.
It skips insertion if the source has changed or an existing master clip
overlaps the selected range. Errors are reported through the remidy logger.

A worker downmixes the selection and resamples it to 22,050 Hz before writing
a temporary float WAV. This bypasses audio.cpp's optional libsoxr resampler.
A separate CPU process runs inference, keeping audio.cpp's ggml independent
of the one linked into UAPMD for BSRoformer.cpp. The worker removes the WAV
and JSON files when the job ends.

The first detected beat anchors the master clip. Each subsequent beat advances
one quarter note. Tempo changes follow the detected intervals without smoothing,
so timing jitter can produce extra events. The last tempo continues to the
clip end. A pair of downbeats two to sixteen pulses apart defines a measure
with a quarter-note denominator. A shorter initial pickup gets its own meter.
Without a usable downbeat pair, the engine defaults to 4/4. Check the inferred
meter for compound time, half-time detections and missed downbeats.
