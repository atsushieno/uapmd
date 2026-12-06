// remidy-bridge.js
// JavaScript bridge to C++ UAPMD API
// This module wraps the native C++ functions exposed via QuickJS

// Load the public uapmd API
import './uapmd-api.js';

export class PluginCatalogEntry {
    constructor(data) {
        this.format = data.format || '';
        this.pluginId = data.pluginId || '';
        this.displayName = data.displayName || '';
        this.vendorName = data.vendorName || '';
        this.productUrl = data.productUrl || '';
        this.bundlePath = data.bundlePath || '';
    }
}

export class PluginCatalog {
    constructor() {
        // Catalog is managed by C++, we just provide the wrapper
    }

    get count() {
        return __remidy_catalog_get_count();
    }

    getPluginAt(index) {
        const data = __remidy_catalog_get_plugin_at(index);
        return data ? new PluginCatalogEntry(data) : null;
    }

    getPlugins() {
        const count = this.count;
        const plugins = [];
        for (let i = 0; i < count; i++) {
            const plugin = this.getPluginAt(i);
            if (plugin) {
                plugins.push(plugin);
            }
        }
        return plugins;
    }

    save(path) {
        return __remidy_catalog_save(path);
    }
}

export class PluginFormat {
    constructor(name) {
        this.name = name;
    }
}

export class PluginScanTool {
    constructor() {
        this._catalog = new PluginCatalog();
    }

    get catalog() {
        return this._catalog;
    }

    performScanning() {
        __remidy_scan_tool_perform_scanning();
    }

    getFormats() {
        const formatNames = __remidy_scan_tool_get_formats();
        return formatNames.map(name => new PluginFormat(name));
    }

    saveCache(path) {
        __remidy_scan_tool_save_cache(path);
    }

    setCacheFile(path) {
        __remidy_scan_tool_set_cache_file(path);
    }

    filterByFormat(entries, format) {
        return entries.filter(entry => entry.format === format);
    }
}

export class ParameterInfo {
    constructor(data) {
        this.id = data.id || 0;
        this.name = data.name || '';
        this.minValue = data.minValue || 0;
        this.maxValue = data.maxValue || 1;
        this.defaultValue = data.defaultValue || 0;
        this.isAutomatable = data.isAutomatable || false;
        this.isReadonly = data.isReadonly || false;
    }
}

export class PluginInstance {
    constructor(formatName, pluginId, trackId = "") {
        this.instanceId = __remidy_instance_create(formatName, pluginId, trackId);
        if (this.instanceId < 0) {
            throw new Error('Failed to create plugin instance');
        }
    }

    configure(config) {
        return __remidy_instance_configure(this.instanceId, config);
    }

    startProcessing() {
        __remidy_instance_start_processing(this.instanceId);
    }

    stopProcessing() {
        __remidy_instance_stop_processing(this.instanceId);
    }

    getParameters() {
        const params = __remidy_instance_get_parameters(this.instanceId);
        return params.map(p => new ParameterInfo(p));
    }

    getParameterValue(id) {
        return __remidy_instance_get_parameter_value(this.instanceId, id);
    }

    // As the plugin last reported it.
    getLatencyInSamples() {
        return __remidy_instance_get_latency_in_samples(this.instanceId);
    }

    // As the plugin last reported it.
    getTailLengthInSeconds() {
        return __remidy_instance_get_tail_length_in_seconds(this.instanceId);
    }

    requiresRealTimeProcessing() {
        return __remidy_instance_requires_realtime_processing(this.instanceId) ?? null;
    }

    setParameterValue(id, value) {
        __remidy_instance_set_parameter_value(this.instanceId, id, value);
    }

    dispose() {
        if (this.instanceId >= 0) {
            __remidy_instance_dispose(this.instanceId);
            this.instanceId = -1;
        }
    }

    saveState(filepath) {
        return __remidy_instance_save_state(this.instanceId, filepath);
    }

    loadState(filepath) {
        return __remidy_instance_load_state(this.instanceId, filepath);
    }
}

export class ParameterUpdate {
    constructor(data) {
        this.parameterIndex = data.parameterIndex || 0;
        this.value = data.value || 0;
    }
}

export class GraphNodeInfo {
    constructor(data) {
        this.nodeId = data.nodeId || '';
        this.nodeType = data.nodeType || '';
        this.isPlugin = data.isPlugin !== undefined ? !!data.isPlugin : true;
        this.instanceId = data.instanceId || -1;
        this.pluginId = data.pluginId || '';
        this.format = data.format || '';
        this.displayName = data.displayName || '';
    }
}

export class PluginNodeInfo extends GraphNodeInfo {
}

export class TrackInfo {
    constructor(data) {
        this.trackId = data.trackId ?? '';
        this.properties = data.properties ?? {color: null, path: '', order: 0};
        this.nodes = (data.nodes || []).map(n => new GraphNodeInfo(n));
    }
}

export class ClipData {
    constructor(data) {
        this.clipId = data.clipId ?? '';
        this.positionSamples = data.positionSamples ?? 0;
        this.durationSamples = data.durationSamples ?? 0;
        this.name = data.name ?? '';
        this.filepath = data.filepath ?? '';
        this.clipType = data.clipType ?? 'audio';   // 'audio' | 'midi'
        this.gain = data.gain ?? 1.0;
        this.muted = data.muted ?? false;
        this.tempo = data.tempo ?? 120.0;
        this.tickResolution = data.tickResolution ?? 480;
    }
}

export class TimelineState {
    constructor(data) {
        this.tempo = data.tempo ?? 120.0;
        this.timeSignatureNumerator = data.timeSignatureNumerator ?? 4;
        this.timeSignatureDenominator = data.timeSignatureDenominator ?? 4;
        this.isPlaying = data.isPlaying ?? false;
        this.playheadSamples = data.playheadSamples ?? 0;
        this.loopEnabled = data.loopEnabled ?? false;
        this.loopStartSamples = data.loopStartSamples ?? 0;
        this.loopEndSamples = data.loopEndSamples ?? 0;
    }
}

export const timeline = {
    getState: function() {
        return new TimelineState(__remidy_timeline_get_state());
    },

    getLatencyCompensationState: function() {
        return __remidy_timeline_get_latency_compensation_state();
    },

    setLatencyCompensationState: function(payload) {
        return __remidy_timeline_set_latency_compensation_state(payload);
    },

    getLatencyCompensationDebugState: function() {
        return __remidy_timeline_get_latency_compensation_debug_state();
    },

    setLatencyCompensationDebugState: function(payload) {
        return __remidy_timeline_set_latency_compensation_debug_state(payload);
    },

    setTempo: function(bpm) {
        __remidy_timeline_set_tempo(bpm);
    },

    getClips: function(trackId) {
        return __remidy_timeline_get_clips(trackId).map(c => new ClipData(c));
    },

    addMidiClip: function(trackId, positionSamples, filepath) {
        return __remidy_timeline_add_midi_clip(trackId, positionSamples, filepath);
    },

    removeClip: function(clipId) {
        return __remidy_timeline_remove_clip(clipId);
    }
};

// Sequencer singleton - access to the application's audio sequencer
export const sequencer = {
    // MIDI Control
    sendNoteOn: function(instanceId, note) {
        __remidy_sequencer_sendNoteOn(instanceId, note);
    },

    sendNoteOff: function(instanceId, note) {
        __remidy_sequencer_sendNoteOff(instanceId, note);
    },

    setParameterValue: function(instanceId, parameterIndex, value) {
        __remidy_sequencer_setParameterValue(instanceId, parameterIndex, value);
    },

    // Transport/Playback
    startPlayback: function() {
        __remidy_sequencer_startPlayback();
    },

    stopPlayback: function() {
        __remidy_sequencer_stopPlayback();
    },

    pausePlayback: function() {
        __remidy_sequencer_pausePlayback();
    },

    resumePlayback: function() {
        __remidy_sequencer_resumePlayback();
    },

    jumpPlayback: function(positionSeconds) {
        __remidy_sequencer_jumpPlayback(positionSeconds);
    },

    getPlaybackPosition: function() {
        return __remidy_sequencer_getPlaybackPosition();
    },

    // Instance Management
    createPluginInstance: function(format, pluginId, trackId) {
        return __remidy_instance_create(format, pluginId, trackId ?? "");
    },

    enableUmpDevice: function(instanceId, deviceName) {
        __remidy_instance_enable_ump_device(instanceId, deviceName || "");
    },

    disableUmpDevice: function(instanceId) {
        __remidy_instance_disable_ump_device(instanceId);
    },

    showPluginUI: function(instanceId) {
        __remidy_instance_show_ui(instanceId);
    },

    hidePluginUI: function(instanceId) {
        __remidy_instance_hide_ui(instanceId);
    },

    getInstanceIds: function() {
        return __remidy_sequencer_getInstanceIds();
    },

    getPluginName: function(instanceId) {
        return __remidy_sequencer_getPluginName(instanceId);
    },

    getPluginFormat: function(instanceId) {
        return __remidy_sequencer_getPluginFormat(instanceId);
    },

    isPluginBypassed: function(instanceId) {
        return __remidy_sequencer_isPluginBypassed(instanceId);
    },

    setPluginBypassed: function(instanceId, bypassed) {
        __remidy_sequencer_setPluginBypassed(instanceId, bypassed);
    },

    getHistoryState: function() {
        return __remidy_sequencer_get_history_state();
    },

    beginCompound: function(description) {
        return __remidy_sequencer_begin_compound(description);
    },

    endCompound: function() {
        return __remidy_sequencer_end_compound();
    },

    cancelCompound: function() {
        return __remidy_sequencer_cancel_compound();
    },

    undo: function() {
        return __remidy_sequencer_undo();
    },

    redo: function() {
        return __remidy_sequencer_redo();
    },

    reloadAllPlugins: function() {
        return globalThis.uapmd.audio.reloadAllPlugins();
    },

    getTrackInfos: function() {
        const tracks = __remidy_sequencer_getTrackInfos();
        return tracks.map(t => new TrackInfo(t));
    },
    getTrackProperties: function(trackId) {
        return globalThis.uapmd.sequencer.getTrackProperties(trackId);
    },
    getTrackFreezeState: function(trackId) {
        return globalThis.uapmd.sequencer.getTrackFreezeState(trackId);
    },
    setTrackFreezePolicy: function(trackId, policy) {
        return globalThis.uapmd.sequencer.setTrackFreezePolicy(trackId, policy);
    },
    setTrackProperties: function(trackId, properties) {
        return globalThis.uapmd.sequencer.setTrackProperties(trackId, properties);
    },
    getMutationJob: function(jobId) {
        return __remidy_mutation_job_get(jobId);
    },
    clearMutationJob: function(jobId) {
        return __remidy_mutation_job_clear(jobId);
    },
    addTrack: function() {
        return __remidy_sequencer_add_track();
    },
    removeTrack: function(trackId) {
        return __remidy_sequencer_remove_track(trackId);
    },
    clearTracks: function() {
        __remidy_sequencer_clear_tracks();
    },

    getParameterUpdates: function(instanceId) {
        const updates = __remidy_sequencer_getParameterUpdates(instanceId);
        return updates.map(u => new ParameterUpdate(u));
    },

    consumeParameterMetadataRefresh: function(instanceId) {
        return __remidy_sequencer_consumeParameterMetadataRefresh(instanceId);
    },

    // Audio Analysis
    getInputTimeDomainData: function(numSamples) {
        if (numSamples === undefined) numSamples = 256;
        return __remidy_sequencer_getInputTimeDomainData(numSamples);
    },

    getOutputTimeDomainData: function(numSamples) {
        if (numSamples === undefined) numSamples = 256;
        return __remidy_sequencer_getOutputTimeDomainData(numSamples);
    },

    getInputFrequencyData: function(numBins) {
        if (numBins === undefined) numBins = 128;
        return __remidy_sequencer_getInputFrequencyData(numBins);
    },

    getOutputFrequencyData: function(numBins) {
        if (numBins === undefined) numBins = 128;
        return __remidy_sequencer_getOutputFrequencyData(numBins);
    },

    // Audio Device/Settings
    getSampleRate: function() {
        return __remidy_sequencer_getSampleRate();
    },

    setSampleRate: function(sampleRate) {
        return __remidy_sequencer_setSampleRate(sampleRate);
    },

    isScanning: function() {
        return __remidy_sequencer_isScanning();
    },

    saveProject: function(filepath) {
        return __remidy_project_save(filepath);
    },

    loadProject: function(filepath) {
        return __remidy_project_load(filepath);
    },

    loadProjectHandle: function(token) {
        return __remidy_project_load_handle(token);
    },

    // Plugin State Management
    savePluginState: function(instanceId, filepath) {
        return __remidy_instance_save_state(instanceId, filepath);
    },

    loadPluginState: function(instanceId, filepath) {
        return __remidy_instance_load_state(instanceId, filepath);
    }
};
