# UAPMD addin architecture (AI slop)

An *addin* is a user-selectable UAPMD extension. The term distinguishes this architecture from hosted audio plugins.

## Design

`uapmd-addin-core` provides the generic addin runtime: entry discovery, extension-point registration, lifecycle, enablement configuration, and native library loading. It does not depend on the engine or an application.

An addin contributes to one versioned **addin path**, such as `/uapmd/audio-graph/node-class/v1`. The path identifies an extension-point contract; it is not a library name or package identifier. Any subsystem may register an extension point with the addin manager. Subsystems retain ownership of their point implementations; they are not generically removed by the manager.

An addin package contains one or more addins. Package IDs are absolute, slash-delimited paths: they start with `/`, contain no empty segments, and do not end with `/`. UAPMD-owned packages begin with `/uapmd`, for example `/uapmd/ara`. Each addin has an ID unique within its package.

The C++ v1/v2 API is source-compatible only. `Addin`, `AddinEntry`, and `AddinHost` are defined in `uapmd-addin-core/uapmd-addin-core.hpp`. `AddinHost::extensionPoint()` returns the interface registered for a path, or `nullptr`. Extension-point APIs define their own type, ownership, threading, and realtime contracts.

External addin libraries export one `uapmd_addin_entry` symbol returning an `AddinEntry`. Built-in addins register an equivalent entry with the manager. The manager initializes only after the host has registered its extension points; it queries built-in entries first, then external libraries.

## Lifecycle and trust model

An enabled addin receives `initialize(AddinHost&)`; disabling it or shutting down calls `cleanup(AddinHost&)`. Addins must remove every callback, task, UI object, and host registration they created during cleanup. The manager does not provide a generic integrity check. A faulty addin may crash UAPMD during cleanup or external-library unload; this is accepted in the current trusted native-code model.

Addins must not throw from lifecycle callbacks. No addin callback is audio-thread safe unless its specific extension-point API explicitly provides a non-blocking realtime contract.

Sandboxing is not part of the current architecture. A future non-audio-process sandbox remains possible.

## Current behavior and limitations

On native dynamic-loading targets, the manager scans these directories at initialization:

- the local application-data `uapmd/addins` directory;
- `addins` under the application's installation prefix.

The Addin Manager displays the resolved locations. It has no arbitrary-path loader, library-name requirement, rescan action, or reload action. Missing native dependencies are handled by the platform loader before UAPMD can query the entry. No sidecar manifest or package-level dependency metadata is required.

Enablement is persisted by package ID and addin ID. Project data owned by an addin should preserve opaque data when its required addin is unavailable or disabled, and restore it when the addin becomes available again.

WebAssembly uses built-in addins only. The manager has no separate code loading or unloading there. Its current enable/disable controls invoke the built-in lifecycle immediately; a restart-only policy is not yet implemented.

The stem separation backends for audio import are built-in addins: BS-Roformer is always present, and Demucs is built when `UAPMD_ENABLE_DEMUCS_CPP` is set, as is the Basic Pitch polyphonic transcription addin (`/uapmd/basic-pitch`) when `UAPMD_ENABLE_BASIC_PITCH` is set. ARA support is a built-in addin when `UAPMD_ENABLE_ARA` is enabled. It uses the engine's plugin-instance lifecycle extension point. `UAPMD_HAS_ARA` remains the build-time availability and license-compliance gate. ARA is off by default on every platform, and is excluded from WebAssembly builds regardless of the option because the current ARA SDK rejects `wasm32`: it has no packing/alignment definition for that architecture.

## Extension points

`/uapmd/engine/v1` exposes the `uapmd::SequencerEngine` an addin runs against.

`/uapmd/app/command/v1` exposes the `uapmd_addin::CommandRegistry`, for actions
that apply to the application as a whole. An addin registers a
`uapmd_addin::Command` and must unregister it during `cleanup()`. The host
decides where commands appear; the application lists them at the foot of its
System menu. `title()` is read every frame, so a command that starts a
long-running job reports its progress by returning a different title while it
runs, and refuses re-entry through `enabled()`.

`/uapmd/app/project-command/v1` exposes a second `uapmd_addin::CommandRegistry`
with the same contract, for actions that operate on the project's content
(such as analysis or transcription across all clips). The application lists
them in its Project menu.

`/uapmd/app/project-audio-render/v1` exposes `uapmd_addin::ProjectAudioRenderer`.
Call `renderProjectAudio()` on the main thread to start a temporary offline mix.
The host shares the export renderer with this service and rejects concurrent
renders. A worker can request cancellation through `job->cancel`. Once
`job->finished` is true, check `job->error` before using the WAV at `job->path`.
Keep the job alive while reading the file. Its first frame corresponds to
`job->start_sample` on the timeline.

`/uapmd/app/clip-command/v1` exposes the `uapmd_addin::ClipCommandRegistry`, for
actions that apply to a single clip. It follows the same contribute-and-remove
rule, with `uapmd_addin::ClipCommand` adding a `uapmd_addin::ClipCommandTarget`
argument naming the clip. The host asks `appliesTo()` before drawing anything,
so a command that only makes sense for one kind of clip is invisible on the
others rather than greyed out; `enabled()` then greys out a command that applies
but cannot run right now. The target carries only the identifiers the host's own
clip APIs take, plus enough to answer `appliesTo()` -- an addin resolves the
clip itself through `/uapmd/engine/v1`. A host with nowhere to present per-clip
actions leaves this point unregistered, which addins must tolerate. The
application offers these in the clip context menu of both timeline views.

Both command types can also implement `uapmd_addin::CommandChoices`. The app
shows a submenu when `choices()` returns labels. Selecting one calls
`invokeChoice()` with its index and the clip target, or a null target for an
application or project command. A command can return an empty list while
running to present a single cancel action. Keep `invoke()` as the default
action for hosts without submenu support.

`/uapmd/app/timeline/clip-editor/v1` exposes the
`uapmd_addin::ClipEditorRegistry`. Clip editor addins are registered
application-wide, but `ClipEditorHost` instances belong to a project/timeline
editor. The host creates editors from the active `ClipEditorContext`, which
carries the project, timeline, active clip, selection, undo, transport,
clipboard, and command-routing handles. Those handles are opaque at
addin-core level so applications can supply their own service types. Hosts
must destroy these instances before unloading an addin.

`/uapmd/audio-graph/provider/v1` exposes the `uapmd::AudioGraphProviderRegistry`.
Providers are *contributed*, not replaced: an addin adds its own audio graph
implementation alongside the built-in simple linear and full DAG providers, and
must `remove()` whatever it added during `cleanup()`.

A provider writes a graph type id into project data, but that id does not decide
who loads the graph back. **Loadability is decided by asking providers to load
it.** A graph written by one provider is often loadable by another -- a linear
chain is a degenerate DAG -- and the provider that wrote it may not exist in the
build that opens it. The recorded type is tried first; if it is absent or its
loader fails, the remaining providers are tried in turn, and the one that
succeeds is recorded as the graph's type from then on.

This puts one requirement on providers:

- **A loader must fail when it cannot represent its input.** Accepting a graph
  and quietly dropping what it cannot express would make it the answer to every
  query and destroy the data on the next save. The built-in simple linear
  provider refuses a graph carrying explicit connections for exactly this
  reason.

When no provider can load a graph, the track runs a substitute graph and the
original graph file is carried through the next save byte for byte, under its
original graph type -- so a build that does have the provider still opens the
project intact. Replacing the track's graph type discards it, since that is the
user choosing a different graph.

The graph type id remains an exact identity elsewhere: creating a graph of a
requested type, undo snapshots, and recording what a saved graph is. Only
loading is decided by result.

Graphs offer capabilities through `uapmd_graph::AudioGraphExtension`, retrieved
with `AudioGraph::getExtension<T>()`. Edge editing lives behind
`GraphConnectionExtension`; nothing outside a provider names a concrete graph
class.

`/uapmd/audio-import/stem-separator/v1` exposes the
`uapmd::import::StemSeparatorRegistry`. Like graph providers, stem separation
backends are *contributed*: an addin adds a `uapmd::import::StemSeparator`
alongside whatever else is registered, and must `remove()` it during
`cleanup()`. Nothing in `uapmd-data` separates stems on its own, so audio
import is unavailable -- and the application hides it -- when no addin
contributed a separator. Two backends ship: Demucs (demucs.cpp) and
BS-Roformer (BSRoformer.cpp, on GGML). Both live in `uapmd-mir`, alongside the
analysis addins but built separately from them, and both are built-in addins.
BS-Roformer is always present and can only be turned off at runtime; Demucs is
built only when `UAPMD_ENABLE_DEMUCS_CPP` is set, because demucs.cpp vendors
MPL-2.0 Eigen. Each is its own package (`/uapmd/demucs`,
`/uapmd/bs-roformer`), so enabling one says nothing about the other.

A separation run takes minutes and happens on a worker thread, while the addin
that owns the separator can be disabled at any moment from the Addin Manager.
The registry therefore hands out `StemSeparatorRegistry::Lease` rather than a
bare pointer:

- a run holds a lease for its whole duration, and `remove()` blocks until every
  lease is released, so the code behind the separator is never unloaded while
  it is executing;
- `Lease::withdrawn()` turns true the moment `remove()` starts, and a run is
  required to poll it through its cancellation callback -- otherwise the wait
  in `remove()` would last as long as the whole separation.

Everything else about a separator (its name, its model file spec, the list of
registered separators) is read on the thread that also drives addin
enablement, and needs no lease.

## Roadmap

### v1: source-integrated addins

Addins may live in other repositories but are incorporated into the UAPMD build, for example through CPM.cmake. There is no ABI promise. The goal is to dogfood registration, initialization, cleanup, enablement, and unloading.

### v2: closely coordinated external addins

Authors may build and distribute native addins themselves, using compatible compiler toolchains and build environments. ABI compatibility is still not guaranteed. Native dependencies remain the package author's and platform loader's responsibility.

### v3: ABI-compatible addins

UAPMD will define a constrained, versioned ABI suitable for independently distributed binary addins. The existing C++ interfaces may continue evolving separately.

Future work also includes dependency metadata and diagnostics, project-data contracts for specific extension points, optional sandboxing, and carefully specified realtime extension points.
