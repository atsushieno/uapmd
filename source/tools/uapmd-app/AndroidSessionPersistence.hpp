#pragma once

#include <uapmd-app-model/uapmd-app-model.hpp>
#include <uapmd-plugin-hosting/uapmd-plugin-hosting.hpp>
#include <remidy/remidy.hpp>
#include <SDL3/SDL.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <iomanip>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <thread>

namespace uapmd_app {

namespace autosave_detail {
    using std::filesystem::path;

    struct SourceVersion {
        uintmax_t size{};
        int64_t modified{};
        bool operator==(const SourceVersion&) const = default;
    };

    inline SourceVersion sourceVersion(const path& source) {
        const auto modified = std::filesystem::last_write_time(source).time_since_epoch();
        return {std::filesystem::file_size(source), std::chrono::duration_cast<std::chrono::nanoseconds>(modified).count()};
    }

    struct StoredSource {
        SourceVersion version;
        std::string name;
    };

    using Sources = std::map<path, StoredSource>;

    inline std::optional<Sources> readSources(const path& generation) {
        Sources sources;
        if (generation.empty())
            return sources;
        std::ifstream input(generation / "sources");
        if (!input)
            return std::nullopt;
        std::string source;
        StoredSource entry;
        while (input >> std::ws && !input.eof()) {
            if (!(input >> std::quoted(source) >> entry.version.size >> entry.version.modified >> std::quoted(entry.name))
                || path{entry.name}.filename() != entry.name || !entry.name.starts_with("snapshot-"))
                return std::nullopt;
            sources.emplace(source, entry);
        }
        return input.bad() ? std::nullopt : std::optional{std::move(sources)};
    }

    inline void replaceTextFile(const path& file, const std::string& text) {
        auto temporary = file;
        temporary += ".tmp";
        std::ofstream output(temporary, std::ios::trunc);
        output << text << '\n';
        output.close();
        if (!output)
            throw std::runtime_error("Cannot write " + temporary.string());
        std::filesystem::rename(temporary, file);
    }

    struct Save {
        path root;
        path generation;
        Sources previous_sources;
        Sources sources;
        std::set<path> retained_generations;
        std::map<path, path> copies;

        path audioPath(const path& input) {
            const auto source = std::filesystem::canonical(input);
            if (const auto it = sources.find(source); it != sources.end())
                return root / "media" / it->second.name;

            const auto version = sourceVersion(source);
            const auto media = root / "media";
            std::string name;
            if (source.parent_path() == media && source.filename().string().starts_with("snapshot-"))
                name = source.filename().string();
            else if (const auto it = previous_sources.find(source);
                it != previous_sources.end() && it->second.version == version
                    && std::filesystem::is_regular_file(media / it->second.name))
                name = it->second.name;
            else {
                name = generation.filename().string() + "-" + std::to_string(copies.size())
                    + source.extension().string();
                copies.emplace(source, media / name);
            }
            sources.emplace(source, StoredSource{version, name});
            return media / name;
        }

        void write() const {
            for (const auto& [source, target] : copies) {
                const auto version = sources.at(source).version;
                if (sourceVersion(source) != version)
                    throw std::runtime_error("Audio source changed during autosave: " + source.string());
                std::filesystem::copy_file(source, target);
                if (sourceVersion(source) != version)
                    throw std::runtime_error("Audio source changed during autosave: " + source.string());
            }

            std::ofstream output(generation / "sources", std::ios::trunc);
            for (const auto& [source, entry] : sources)
                output << std::quoted(source.generic_string()) << ' ' << entry.version.size << ' '
                       << entry.version.modified << ' ' << std::quoted(entry.name) << '\n';
            output.close();
            if (!output)
                throw std::runtime_error("Cannot write autosave media index");
        }

        void prune() const {
            // Keep the committed generation until the new one is published.
            // A recovered document can hold file references until app exit.
            std::set<std::string> retained_media;
            for (const auto& [source, entry] : sources)
                retained_media.insert(entry.name);
            for (const auto& retained : retained_generations) {
                const auto retainedSources = readSources(retained);
                if (!retainedSources)
                    return;
                for (const auto& [source, entry] : *retainedSources)
                    retained_media.insert(entry.name);
            }

            std::error_code ec;
            for (const auto& entry : std::filesystem::directory_iterator(root)) {
                if (entry.path().filename().string().starts_with("snapshot-")
                    && entry.path() != generation && !retained_generations.contains(entry.path()))
                    std::filesystem::remove_all(entry.path(), ec);
            }
            for (const auto& entry : std::filesystem::directory_iterator(root / "media")) {
                const auto name = entry.path().filename().string();
                if (name.starts_with("snapshot-") && !retained_media.contains(name))
                    std::filesystem::remove(entry.path(), ec);
            }
        }
    };
}

// Called by the Android application on the model thread. Only copying staged
// audio and maintaining the recovery store run on the I/O worker.
class AndroidSessionPersistence final : private uapmd::ProjectDocumentEventListener {
    using Clock = std::chrono::steady_clock;
    using path = std::filesystem::path;

    struct ChangeStamp {
        uint64_t history{};
        uint64_t document{};
        uint64_t plugin{};
        bool operator==(const ChangeStamp&) const = default;
    };

    AppModel& model_;
    uapmd::TimelineFacade& timeline_;
    path root_;
    path legacy_snapshot_;
    path current_generation_;
    std::set<path> recovered_generations_;
    uapmd::ProjectDocumentEventListenerToken listener_{};
    std::shared_ptr<int> lifetime_{std::make_shared<int>()};
    std::atomic<uint64_t> document_revision_{0};
    ChangeStamp checkpoint_;
    ChangeStamp pending_stamp_;
    uint64_t commit_epoch_{};
    uint64_t pending_epoch_{};
    std::shared_ptr<autosave_detail::Save> pending_;
    std::future<AppModel::ProjectResult> result_;
    Clock::time_point next_save_{};
    int interval_seconds_{30};
    bool paused_{false};
    bool watching_{false};

    static bool SDLCALL watchLifecycle(void* context, SDL_Event* event) {
        if (event->type == SDL_EVENT_WILL_ENTER_BACKGROUND && remidy::EventLoop::runningOnMainThread())
            static_cast<AndroidSessionPersistence*>(context)->flush();
        return true;
    }

    void documentChanged() { document_revision_.fetch_add(1, std::memory_order_relaxed); }
    void masterTrackChanged(const uapmd::ProjectDocumentEvent&) override { documentChanged(); }
    void trackAdded(const uapmd::ProjectDocumentEvent&) override { documentChanged(); }
    void trackRemoved(const uapmd::ProjectDocumentEvent&) override { documentChanged(); }
    void trackChanged(const uapmd::ProjectDocumentEvent&) override { documentChanged(); }
    void clipAdded(const uapmd::ProjectDocumentEvent&) override { documentChanged(); }
    void clipRemoved(const uapmd::ProjectDocumentEvent&) override { documentChanged(); }
    void clipChanged(const uapmd::ProjectDocumentEvent&) override { documentChanged(); }
    void audioSourceChanged(const uapmd::ProjectDocumentEvent&) override { documentChanged(); }
    void pluginGraphChanged(const uapmd::ProjectDocumentEvent&) override { documentChanged(); }

    ChangeStamp stamp(uint64_t history) const {
        return {history, document_revision_.load(std::memory_order_relaxed), model_.pluginStateRevision()};
    }

    void resetCheckpoint() {
        ++commit_epoch_;
        checkpoint_ = stamp(model_.historyState().currentStateId);
        schedule();
    }

    void schedule() {
        next_save_ = Clock::now() + std::chrono::seconds(interval_seconds_);
    }

    void logError(const char* action, const char* error) const {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Autosave %s: %s", action, error);
    }

    void finishSave() {
        if (!result_.valid() || result_.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            return;
        auto result = result_.get();
        auto save = std::move(pending_);
        if (!result.success) {
            logError("failed", result.error.c_str());
            return;
        }
        if (pending_epoch_ != commit_epoch_)
            return;
        try {
            autosave_detail::replaceTextFile(root_ / "current", save->generation.filename().string());
            current_generation_ = save->generation;
            checkpoint_ = pending_stamp_;
            SDL_Log("Autosaved project (%zu audio sources copied)", save->copies.size());
        } catch (const std::exception& error) {
            logError("commit failed", error.what());
        }
    }

    void beginSave() {
        if (root_.empty() || interval_seconds_ == 0 || paused_ || pending_ || timeline_.hasActiveProjectIO()
            || model_.transport().isRecording())
            return;
        const auto history = model_.historyState();
        const auto current = stamp(history.currentStateId);
        if (checkpoint_ == current || history.busy || history.compoundOpen || history.gestureOpen)
            return;

        auto save = std::make_shared<autosave_detail::Save>();
        try {
            save->root = root_;
            auto generation = std::chrono::system_clock::now().time_since_epoch().count();
            std::filesystem::create_directories(root_ / "media");
            do {
                save->generation = root_ / ("snapshot-" + std::to_string(generation++));
            } while (!std::filesystem::create_directory(save->generation));
            save->retained_generations = recovered_generations_;
            if (!current_generation_.empty())
                save->retained_generations.insert(current_generation_);
            save->previous_sources = autosave_detail::readSources(current_generation_).value_or(autosave_detail::Sources{});
        } catch (const std::exception& error) {
            logError("setup failed", error.what());
            return;
        }

        auto promise = std::make_shared<std::promise<AppModel::ProjectResult>>();
        result_ = promise->get_future();
        pending_ = save;
        pending_stamp_ = current;
        pending_epoch_ = commit_epoch_;

        uapmd::TimelineFacade::ProjectSaveOptions options;
        const auto& tracks = model_.sequencer().engine()->tracks();
        for (size_t index = 0; index < tracks.size(); ++index)
            if (model_.isTrackHidden(static_cast<int32_t>(index)))
                options.excludedTrackIndexes.push_back(static_cast<int32_t>(index));
        options.emitDocumentEvent = false;
        options.markHistorySaved = false;
        options.copy_media_files = true; // Write current MIDI data into this generation.
        options.preserve_empty_tracks = true;
        options.recovery_audio_path = [save](const path& source, std::string&) {
            return save->audioPath(source);
        };
        timeline_.saveProject(save->generation / "project.uapmd", std::move(options),
            [save, promise](uapmd::TimelineFacade::ProjectResult result) {
                if (!result.success) {
                    promise->set_value({false, std::move(result.error)});
                    return;
                }
                try {
                    std::thread([save, promise] {
                        try {
                            save->write();
                        } catch (const std::exception& error) {
                            promise->set_value({false, error.what()});
                            return;
                        }
                        try {
                            save->prune();
                        } catch (const std::exception& error) {
                            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Autosave cleanup failed: %s", error.what());
                        }
                        promise->set_value({true, {}});
                    }).detach();
                } catch (const std::exception& error) {
                    promise->set_value({false, error.what()});
                }
            });
    }

public:
    explicit AndroidSessionPersistence(AppModel& model)
        : model_(model), timeline_(model.sequencer().engine()->timeline()) {
        const auto& appDirectory = uapmd_plugin_hosting::applicationDataDirectory();
        if (appDirectory.empty())
            return;
        std::error_code ec;
        const auto directory = std::filesystem::canonical(appDirectory, ec);
        if (ec) {
            logError("cannot locate app storage", ec.message().c_str());
            return;
        }
        root_ = directory / "uapmd-autosave";
        legacy_snapshot_ = directory / "android-session.uapmdz";

        std::ifstream settings(root_ / "interval");
        int interval{};
        if (settings >> interval && interval >= 0)
            interval_seconds_ = interval;
        std::ifstream current(root_ / "current");
        std::string name;
        if (current >> name && path{name}.filename() == name && name.starts_with("snapshot-")
            && std::filesystem::is_regular_file(root_ / name / "project.uapmd", ec))
            current_generation_ = root_ / name;

        listener_ = timeline_.projectDocumentEvents().addProjectDocumentEventListener(*this);
        model_.projectLoaded.push_back([this, alive = std::weak_ptr(lifetime_)] {
            if (!alive.expired())
                resetCheckpoint();
        });
        resetCheckpoint();

        watching_ = SDL_AddEventWatch(watchLifecycle, this);
        if (!watching_)
            logError("cannot watch Android lifecycle", SDL_GetError());
    }

    ~AndroidSessionPersistence() { stop(); }

    void stop() {
        if (watching_)
            SDL_RemoveEventWatch(watchLifecycle, this);
        watching_ = false;
        lifetime_.reset();
        if (listener_)
            timeline_.projectDocumentEvents().removeProjectDocumentEventListener(listener_);
        listener_ = {};
    }

    int intervalSeconds() const { return interval_seconds_; }
    void setIntervalSeconds(int seconds) {
        if (root_.empty() || seconds < 0 || seconds == interval_seconds_)
            return;
        try {
            std::filesystem::create_directories(root_);
            autosave_detail::replaceTextFile(root_ / "interval", std::to_string(seconds));
            interval_seconds_ = seconds;
            if (seconds == 0)
                ++commit_epoch_;
            schedule();
        } catch (const std::exception& error) {
            logError("setting failed", error.what());
        }
    }

    bool canLoad() const {
        std::error_code ec;
        return !pending_ && !timeline_.hasActiveProjectIO() && !model_.transport().isRecording()
            && (!current_generation_.empty() || std::filesystem::is_regular_file(legacy_snapshot_, ec));
    }

    void setPaused(bool value) { paused_ = value; }
    void discardPendingChanges() { resetCheckpoint(); }

    void load(AppModel::ProjectSaveCallback callback) {
        if (!canLoad()) {
            callback({false, "No autosave is available to load."});
            return;
        }
        auto project = legacy_snapshot_;
        if (!current_generation_.empty()) {
            recovered_generations_.insert(current_generation_);
            project = current_generation_ / "project.uapmd";
        }
        const bool audioEnabled = model_.isAudioEngineEnabled();
        if (audioEnabled)
            model_.setAudioEngineEnabled(false);
        model_.loadProjectFromResolvedPath(project,
            [this, audioEnabled, callback = std::move(callback)](AppModel::ProjectResult result) mutable {
                // A failed project load may leave a partial document. Preserve
                // the snapshot until the user makes another edit.
                if (!result.success)
                    resetCheckpoint();
                if (audioEnabled)
                    model_.setAudioEngineEnabled(true);
                callback(std::move(result));
            }, true);
    }

    void tick() {
        finishSave();
        if (interval_seconds_ > 0 && Clock::now() >= next_save_) {
            schedule();
            beginSave();
        }
    }

    void flush() {
        finishSave();
        bool retry = static_cast<bool>(pending_);
        beginSave();
        const auto deadline = Clock::now() + std::chrono::seconds(3);
        while (pending_ && Clock::now() < deadline) {
            remidy::EventLoop::processQueuedTasks();
            finishSave();
            if (!pending_ && retry && Clock::now() < deadline) {
                retry = false;
                beginSave();
            }
            if (pending_)
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
};

} // namespace uapmd_app
