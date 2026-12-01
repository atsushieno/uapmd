
![latest screenshot](docs/images/sshot-latest.png)

## AAP editor composition

AAP editor title bars, window focus, resize grips and scrollbars belong to ImGui.
The plugin content stays in its live Android SurfaceView. SDL uses an RGBA surface
above those views; a transparent aperture in each editor's ImGui draw list exposes
the remote content at the corresponding point in the window order. Raising an
editor updates both ImGui and Android surface order, so other editors, host
windows, popups and tooltips can cover its content and title bar.

A transparent input window routes host controls and background-editor activation
to SDL. An unobscured, focused editor is placed above SDL and excluded from that
window's touchable region, allowing Android to deliver plugin gestures directly.
Transparent SDL pixels still count as an obscuring surface to Android's input
dispatcher, so leaving the focused editor below SDL would block its input. When a
host window overlaps the editor, its content stays below SDL for composition and
ImGui handles activation until it is unobscured. Tap a background editor to
activate it before adjusting its controls. Android 13 and
later use a single input window with a touchable region; Android 12 uses rectangular
input windows. Android 16 and later use SurfaceView composition orders; earlier
versions reapply SurfaceControl layers after surface and layout changes. No editor
images are captured or substituted, and background editors keep rendering.

Editor content measurements update scrolling without resizing the host window.
Preferred-size and explicit host resize requests are tracked separately, and
scrollbar space is reserved only when needed. This prevents responsive Compose
layouts from feeding a larger viewport back into another window-size request.

Verified on 2026-10-29 with a Galaxy SM-X230 running Android 16: Dexed buttons and
parameter drags receive input, Escape dismisses its parameter dialog, an ImGui
plugin selector covers the editor, and switching between two overlapping Dexed
editors directs parameter changes to the focused instance.
MDA DX10's Compose editor also keeps a stable size on opening, manual resizing,
and reopening.

## AAP audio buses

remidy uses aap-core's buses API to expose the plugin's main and auxiliary audio
buses, including sidechains, multiple outputs, channel layouts, and enabled states.
Use an aap-core SDK and published native library that include `aap/ext/buses.h`
and the bus buffer accessors. Legacy plugins use the buses derived by aap-core
from their ports or category defaults.

Main input/output channel requests are negotiated with plugins that support
layout changes; fixed-layout plugins keep their actual channel counts. Bus
layouts are refreshed during `configure()`, while processing is stopped, and
plugin-initiated changes take effect on the next configuration. Unconnected or
host-disabled inputs are silenced, and all connected output buses are copied.

## AAP ARA support

Android ARA support uses the ARA SDK through the ARAAAP companion integration in
[aap-ara](https://github.com/atsushieno/aap-ara), alongside aap-core 0.12.0.
Check out the repositories at `android/external/aap-core` and
`android/external/aap-ara`, then publish their libraries before building UAPMD:

```sh
cd external/aap-core
./gradlew publishToMavenLocal
cd ../aap-ara
git submodule update --init --recursive
./gradlew :androidaudioplugin-ara:publishToMavenLocal
cd ../..
./gradlew assembleDebug
```

For an existing aap-core checkout elsewhere, pass `-PaapDir=/absolute/path/to/aap-core`
to the UAPMD Gradle build. The Android Actions workflow accepts `aap_core_ref`
and `aap_ara_ref` and checks out and publishes both dependencies automatically.
Use an aap-ara revision containing the SDK-backed `/ara/v2` transport, and install
a plug-in built against that integration. The older `/ara/v1` custom document
protocol is incompatible. Rebuild UAPMD after publishing an updated local AAR;
updating only the plug-in APK leaves the host on its previous protocol.

With the ARA support addin enabled, adding an AAP ARA plugin attaches the existing
plugin instance to the project. Audio clips, track sequences, clip moves, source
changes, and removal reach its document model; its usual plugin UI shows that same
document. It uses the same SDK document controller and project projection as the
desktop formats, with ARAAAP proxies for the factory, controller, and renderer/view
roles. Property sizes advertise the fields actually supplied, and clip regions
retain their source offsets and trimmed lengths. Clips sharing a file resolve
the same SDK source; full document refreshes preserve existing modifications.
Document synchronization and source access work with the audio engine off;
enable it for playback. Source reads use independent file readers. SDK model
notifications invalidate rendered tracks when polled on the host event loop.
SDK document and filtered object archives are included in project save/load and
clip/track clipboard state, including persistent-ID remapping on paste.
Archives saved by the former AAP backend are unpacked and restored through the
SDK plug-in reader; subsequent saves use the plug-in's SDK archive identifier.

Selection changes also reach visible SDK editor views. Clips and tracks map to playback regions and
region sequences, with an optional explicit project-time range. Opening/reopening
the editor sends the current selection; document edits refresh its projection.
Selection does not change document revisions, dirty state or undo history.

Tempo, meter, tuning, and note content readers, plug-in analysis requests, and
content reads use the SDK interfaces, subject to the plug-in's advertised content
types. Timeline arrangement stays host-owned, and audible ARA rendering depends
on the plug-in's AAP processing support.

Verified on 2026-10-20: the Android APK builds for arm64-v8a and x86_64, and the
desktop ARA library builds. With the audio engine disabled, the Galaxy SM-X230
loads the previous AAP project archive, displays both clips sharing one source,
preserves its 0.51× gain through SDK save/reload, and forwards host clip selection.
The trimmed clip retains its 0.5-second source offset and 2-second duration.

## Working-session recovery

Android starts with an empty project. Use **Project → Load from autosave** to
recover the last checkpoint. The command can also open the legacy private
`android-session.uapmdz` when no unpacked checkpoint is available.

**System → App Settings → Autosave (seconds, or 0)** defaults to 30 seconds and persists
across launches. With a positive interval, the app checkpoints edits periodically
and attempts a final checkpoint on backgrounding or normal exit. Snapshots wait
until recording stops. Set the interval to `0` to disable automatic writes while
keeping the existing checkpoint available for recovery. Autosaving keeps the
project's regular Save and Discard behavior.

Snapshots in the private `uapmd-autosave` directory contain a full project
document, MIDI files, plug-in state, and extensions. Unchanged audio sources are
reused across checkpoints. The app switches to a new checkpoint after all files
have been written, so interrupting a save leaves the previous checkpoint usable.

To check on a device, edit a project with MIDI, audio, and a plug-in. Wait for a
checkpoint, then make a mixer or trim edit and wait for another. Logcat should
report zero audio sources copied on the second checkpoint. Background the app,
kill it, and relaunch. Check that the app opens an empty project, then restore
the checkpoint from the Project menu and verify the clips and plug-in state.
