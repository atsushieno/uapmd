#pragma once

#ifdef __EMSCRIPTEN__

#include <atomic>
#include <cstdint>
#include <functional>
#include <thread>
#include <vector>

#include <emscripten/webaudio.h>

#include "uapmd-midi-service/uapmd-midi-service.hpp"
#include "uapmd-engine/uapmd-engine.hpp"

namespace uapmd {

    // ── Shared Audio Buffer (SAB) ─────────────────────────────────────────────
    //
    // Layout shared between the AudioWorklet WASM Worker thread and the engine
    // pthread.  Requires SharedArrayBuffer (COOP/COEP headers on the server).
    //
    //  host_seq   — incremented by AudioWorklet after copying inputs to audio_input
    //  engine_seq — incremented by the device callback thread after copying outputs to master_output
    //
    // Both counters are even when idle and odd while a frame is in flight,
    // but the simpler "host writes N, engine writes N back" approach is used here:
    // host spins until engine_seq == host_seq, then reads master_output.

    static constexpr uint32_t kWebAudioChannels   = 2;
    // The Web Audio API fires the AudioWorklet callback in exactly 128-frame
    // quanta.  This is immutable per the Web Audio spec.
    static constexpr uint32_t kWebAudioQuantum    = 128;
    // The engine buffer size may be any multiple of kWebAudioQuantum up to this
    // limit.  The SAB master_output array is sized to hold one full engine render.
    static constexpr uint32_t kWebAudioMaxQuantum = 2048;
    static constexpr uint32_t kWebAudioBufferSize = kWebAudioChannels * kWebAudioMaxQuantum;
    static constexpr uint32_t kWebAudioMaxTracks  = 16;
    static constexpr uint32_t kWebClapEventQueueCapacity = 512;
    static constexpr uint32_t kWebClapEventRecordWords = 6; // slot, wordCount, w0, w1, w2, w3

    struct WebAudioSAB {
        // 32-bit counters: JS side accesses them via Int32Array + Atomics.load/store.
        // 64-bit counters would require BigInt64Array, which is unnecessary here since
        // the counter cannot overflow 32 bits within any realistic audio session length.
        std::atomic<uint32_t> host_seq{0};    //  bytes  0-3  — AudioWorklet → engine
        std::atomic<uint32_t> engine_seq{0};  //  bytes  4-7  — engine → AudioWorklet
        std::atomic<uint32_t> track_count{0}; //  bytes  8-11 — engine → AudioWorklet track stem count
        std::atomic<uint32_t> engine_active{0}; // AudioWorklet may wait on engine thread only when non-zero.
        // byte 16: audio_input [kWebAudioChannels * kWebAudioQuantum] = 1024 bytes
        float audio_input [kWebAudioChannels * kWebAudioQuantum]{};
        // engine → device (post-native mix, pre-master-WebCLAP)
        float master_output[kWebAudioBufferSize]{};
        // engine → AudioWorklet per-track stems exactly as admitted to the native mix (silent when muted)
        float track_output[kWebAudioMaxTracks * kWebAudioBufferSize]{};
        // engine → AudioWorklet per-track signal before the track volume, fed to worklet-hosted WebCLAP chains
        float track_input[kWebAudioMaxTracks * kWebAudioBufferSize]{};
        // engine → AudioWorklet per-track volume applied after WebCLAP chains (0 when muted, unsoloed or bypassed)
        float track_gain[kWebAudioMaxTracks]{};
        float track_balance[kWebAudioMaxTracks]{};
        // engine → AudioWorklet WebCLAP input events produced during native graph processing
        std::atomic<uint32_t> webclap_event_count{0};
        uint32_t webclap_event_queue[kWebClapEventQueueCapacity * kWebClapEventRecordWords]{};
    };

    // The WebCLAP DSP lives in the AudioWorklet, so it needs each track's
    // post-native output in addition to the native master mix. These are RT-safe
    // bounded copies made by the sequencer's audio thread.
    void publishWebAudioTrackOutput(uint32_t trackIndex, const AudioProcessContext& context, double gain, float balance, bool audible);
    void publishWebAudioTrackCount(uint32_t trackCount);
    // Copies the AudioWorklet's finished output of the previous render (post-WebCLAP, post-soft-clip) into the context's main input bus.
    bool readWebAudioFinalOutput(AudioProcessContext& context);

    // ── WebAudioEngineThread ──────────────────────────────────────────────────
    //
    // Owns one pthread that waits for Web Audio quanta and invokes the device's
    // normal audio callbacks. This keeps SequencerEngine::processAudio() (and its
    // inline pumpAudio() call) identical to every other audio device.

    class WebAudioEngineThread {
    public:
        explicit WebAudioEngineThread(std::function<uapmd_status_t(AudioProcessContext&)> callback,
                                      WebAudioSAB* sab,
                                      uint32_t sampleRate,
                                      uint32_t bufferSize);
        ~WebAudioEngineThread();

        void start();
        void stop();

        uint32_t bufferSize() const { return buffer_size_; }

    private:
        std::function<uapmd_status_t(AudioProcessContext&)> callback_;
        WebAudioSAB*      sab_;
        uint32_t         sample_rate_;
        uint32_t         buffer_size_;

        std::atomic<bool> running_{false};
        std::thread       engine_thread_;

        MasterContext     engine_master_ctx_;
        AudioProcessContext engine_ctx_;  // engine output render context

        void engineLoop();
    };

    // ── WebAudioWorkletIODevice / Manager ─────────────────────────────────────

    class WebAudioWorkletIODevice : public AudioIODevice {
    public:
        AudioWorkerThreadSetup audioWorkerThreadSetup() override { return {}; }
        WebAudioWorkletIODevice(uint32_t sampleRate, uint32_t bufferSize);
        ~WebAudioWorkletIODevice() override;

        void addAudioCallback(std::function<uapmd_status_t(AudioProcessContext&)>&& cb) override {
            callbacks_.emplace_back(std::move(cb));
        }
        void clearAudioCallbacks() override { callbacks_.clear(); }
        void setPreferredCallbackSize(uint32_t framesPerCallback) override {
            preferred_callback_frames_ = framesPerCallback;
        }
        uint32_t preferredCallbackSize() const override { return preferred_callback_frames_; }

        double   sampleRate()    override { return sample_rate_; }
        uint32_t inputChannels()  override { return 0; }
        uint32_t outputChannels() override { return kWebAudioChannels; }
        std::vector<uint32_t> getNativeSampleRates() override { return {sample_rate_}; }
        void clearOutputBuffers() override;

        uapmd_status_t start()   override;
        uapmd_status_t stop()    override;
        bool isPlaying()         override { return is_playing_; }
        bool useAutoBufferSize() override { return false; }
        bool useAutoBufferSize(bool) override { return false; }

    private:
        uint32_t sample_rate_;
        uint32_t buffer_size_;
        uint32_t preferred_callback_frames_;
        bool     is_playing_{false};

        std::vector<std::function<uapmd_status_t(AudioProcessContext&)>> callbacks_;

        // accum_count_ has moved to uapmd-webclap-worklet.js (the JS AudioWorkletProcessor
        // tracks which slice of the engine render is being served).

        WebAudioSAB                            sab_{};
        std::unique_ptr<WebAudioEngineThread> engine_thread_{};

        EMSCRIPTEN_WEBAUDIO_T           audio_ctx_{0};
        bool                            worklet_loaded_{false};

    };

    class WebAudioWorkletIODeviceManager : public AudioIODeviceManager {
    public:
        WebAudioWorkletIODeviceManager();
        void initialize(Configuration& config) override;
        std::vector<AudioIODeviceInfo> onDevices() override;
        std::vector<uint32_t> getDeviceSampleRates(const std::string&, AudioIODirections) override;
        bool platformProvidesAutoBufferSize() const override { return false; }
        // Only multiples of kWebAudioQuantum are valid engine quanta for Web Audio.
        std::vector<int> getAvailableBufferSizes() const override;
    protected:
        AudioIODevice* onOpen(int, int, uint32_t sampleRate, uint32_t bufferSize) override;
    };

} // namespace uapmd

#endif // __EMSCRIPTEN__
